"""Zero-copy shared-memory descriptors and views (`BlobRef`, `TensorRef`, DLPack)."""

from __future__ import annotations

import ctypes
import mmap
import sys
import weakref
from collections.abc import Callable
from dataclasses import dataclass
from typing import Any, Self, cast

from ._errors import VivariumSharedMemoryError

_DTYPE_INFO: dict[str, tuple[int, str, str, int, int]] = {
    # dtype: (itemsize, memoryview format, numpy typestr, dlpack code, dlpack bits)
    "bool": (1, "?", "|b1", 6, 8),
    "i8": (1, "b", "|i1", 0, 8),
    "i16": (2, "h", "<i2", 0, 16),
    "i32": (4, "i", "<i4", 0, 32),
    "i64": (8, "q", "<i8", 0, 64),
    "u8": (1, "B", "|u1", 1, 8),
    "u16": (2, "H", "<u2", 1, 16),
    "u32": (4, "I", "<u4", 1, 32),
    "u64": (8, "Q", "<u8", 1, 64),
    "f16": (2, "e", "<f2", 2, 16),
    "bf16": (2, "H", "<u2", 4, 16),
    "f32": (4, "f", "<f4", 2, 32),
    "f64": (8, "d", "<f8", 2, 64),
}


@dataclass(slots=True)
class BlobRef:
    """Wire descriptor for an arbitrary zero-copy shared-memory byte buffer."""

    lease_id: str
    map_kind: str
    map_path: str
    offset_bytes: int
    byte_length: int
    read_only: bool
    session_owned: bool = False

    def to_wire(self) -> dict[str, Any]:
        return {
            "leaseId": self.lease_id,
            "mapKind": self.map_kind,
            "mapPath": self.map_path,
            "offsetBytes": self.offset_bytes,
            "byteLength": self.byte_length,
            "readOnly": self.read_only,
            "sessionOwned": self.session_owned,
        }

    @classmethod
    def from_wire(cls, raw: dict[str, Any]) -> BlobRef:
        return cls(
            lease_id=str(raw["leaseId"]),
            map_kind=str(raw["mapKind"]),
            map_path=str(raw["mapPath"]),
            offset_bytes=int(raw["offsetBytes"]),
            byte_length=int(raw["byteLength"]),
            read_only=bool(raw["readOnly"]),
            session_owned=bool(raw.get("sessionOwned", False)),
        )


@dataclass(slots=True)
class TensorRef:
    """Wire descriptor for a DLPack-aligned N-dimensional shared-memory tensor."""

    blob: BlobRef
    dtype: str
    shape: list[int]
    byte_strides: list[int]

    def to_wire(self) -> dict[str, Any]:
        return {
            "blob": self.blob.to_wire(),
            "dtype": self.dtype,
            "shape": list(self.shape),
            "byteStrides": list(self.byte_strides),
        }

    @classmethod
    def from_wire(cls, raw: dict[str, Any]) -> TensorRef:
        return cls(
            blob=BlobRef.from_wire(raw["blob"]),
            dtype=str(raw["dtype"]),
            shape=[int(x) for x in raw["shape"]],
            byte_strides=[int(x) for x in raw["byteStrides"]],
        )


class _PyBuffer(ctypes.Structure):
    _fields_ = [
        ("buf", ctypes.c_void_p),
        ("obj", ctypes.py_object),
        ("len", ctypes.c_ssize_t),
        ("itemsize", ctypes.c_ssize_t),
        ("readonly", ctypes.c_int),
        ("ndim", ctypes.c_int),
        ("format", ctypes.c_char_p),
        ("shape", ctypes.POINTER(ctypes.c_ssize_t)),
        ("strides", ctypes.POINTER(ctypes.c_ssize_t)),
        ("suboffsets", ctypes.POINTER(ctypes.c_ssize_t)),
        ("internal", ctypes.c_void_p),
    ]


_PyObject_GetBuffer = ctypes.pythonapi.PyObject_GetBuffer
_PyObject_GetBuffer.argtypes = [ctypes.py_object, ctypes.POINTER(_PyBuffer), ctypes.c_int]
_PyObject_GetBuffer.restype = ctypes.c_int
_PyBuffer_Release = ctypes.pythonapi.PyBuffer_Release
_PyBuffer_Release.argtypes = [ctypes.POINTER(_PyBuffer)]
_PyBuffer_Release.restype = None


def _memoryview_address(mv: memoryview) -> int:
    """Returns the base address of a memoryview (works for both read-only and writable mmaps)."""
    pb = _PyBuffer()
    rc = _PyObject_GetBuffer(mv, ctypes.byref(pb), 0)
    if rc != 0:
        raise VivariumSharedMemoryError(-32005, "PyObject_GetBuffer failed on shared-memory view")
    try:
        addr = pb.buf
        if not addr:
            raise VivariumSharedMemoryError(-32005, "shared-memory buffer returned null address")
        return int(addr)
    finally:
        _PyBuffer_Release(ctypes.byref(pb))


class _DLDevice(ctypes.Structure):
    _fields_ = [("device_type", ctypes.c_int32), ("device_id", ctypes.c_int32)]


class _DLDataType(ctypes.Structure):
    _fields_ = [
        ("code", ctypes.c_uint8),
        ("bits", ctypes.c_uint8),
        ("lanes", ctypes.c_uint16),
    ]


class _DLTensor(ctypes.Structure):
    _fields_ = [
        ("data", ctypes.c_void_p),
        ("device", _DLDevice),
        ("ndim", ctypes.c_int32),
        ("dtype", _DLDataType),
        ("shape", ctypes.POINTER(ctypes.c_int64)),
        ("strides", ctypes.POINTER(ctypes.c_int64)),
        ("byte_offset", ctypes.c_uint64),
    ]


class _DLManagedTensor(ctypes.Structure):
    pass


_DeleterFn = ctypes.CFUNCTYPE(None, ctypes.POINTER(_DLManagedTensor))
_DLManagedTensor._fields_ = [
    ("dl_tensor", _DLTensor),
    ("manager_ctx", ctypes.c_void_p),
    ("deleter", _DeleterFn),
]

_PYCAPSULE_DESTRUCTOR = ctypes.CFUNCTYPE(None, ctypes.c_void_p)
_PyCapsule_New = ctypes.pythonapi.PyCapsule_New
_PyCapsule_New.argtypes = [ctypes.c_void_p, ctypes.c_char_p, _PYCAPSULE_DESTRUCTOR]
_PyCapsule_New.restype = ctypes.py_object
_PyCapsule_IsValid = ctypes.pythonapi.PyCapsule_IsValid
_PyCapsule_IsValid.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
_PyCapsule_IsValid.restype = ctypes.c_int
_PyCapsule_GetPointer = ctypes.pythonapi.PyCapsule_GetPointer
_PyCapsule_GetPointer.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
_PyCapsule_GetPointer.restype = ctypes.c_void_p

_LIVE_DLPACK_OWNERS: dict[int, tuple[Any, Any, Any, memoryview]] = {}


def _pop_dlpack_owner(addr: int) -> None:
    entry = _LIVE_DLPACK_OWNERS.pop(addr, None)
    if entry is not None:
        _managed, _shape, _strides, mv = entry
        mv.release()


@_DeleterFn
def _dlpack_deleter(ptr: Any) -> None:
    if not ptr:
        return
    addr = ctypes.cast(ptr, ctypes.c_void_p).value
    if addr is not None:
        _pop_dlpack_owner(addr)


@_PYCAPSULE_DESTRUCTOR
def _pycapsule_destructor(capsule_ptr: int | None) -> None:
    # Use c_void_p (not py_object) so ctypes never DECREFs the capsule during destruction.
    if not capsule_ptr:
        return
    if not _PyCapsule_IsValid(capsule_ptr, b"dltensor"):
        return
    ptr = _PyCapsule_GetPointer(capsule_ptr, b"dltensor")
    if ptr:
        _pop_dlpack_owner(int(ptr))


def _finalize_deferred_blob(
    file_obj: Any,
    release_fn: Callable[[str], object] | None,
    lease_id: str,
) -> None:
    if file_obj is not None:
        try:
            file_obj.close()
        except OSError:
            pass
    if release_fn is not None:
        release_fn(lease_id)


def _open_mmap(ref: BlobRef) -> tuple[mmap.mmap, Any]:
    total = max(ref.offset_bytes + ref.byte_length, 1)
    if ref.map_kind == "win_named":
        if sys.platform != "win32":
            raise VivariumSharedMemoryError(
                -32005,
                "win_named shared memory is only supported on Windows",
            )
        access = mmap.ACCESS_READ if ref.read_only else mmap.ACCESS_WRITE
        mm = mmap.mmap(-1, total, tagname=ref.map_path, access=access)
        return mm, None
    if ref.map_kind == "file":
        mode = "rb" if ref.read_only else "r+b"
        f = open(ref.map_path, mode)  # noqa: SIM115
        try:
            access = mmap.ACCESS_READ if ref.read_only else mmap.ACCESS_WRITE
            mm = mmap.mmap(f.fileno(), total, access=access)
        except Exception:
            f.close()
            raise
        return mm, f
    raise VivariumSharedMemoryError(-32005, f"unsupported mapKind '{ref.map_kind}'")


class SharedBlob:
    """Context-managed zero-copy view over a `BlobRef` OS shared-memory mapping."""

    def __init__(
        self,
        ref: BlobRef,
        release_fn: Callable[[str], object] | None = None,
    ) -> None:
        self.ref = ref
        self._release_fn = release_fn
        mm, file_obj = _open_mmap(ref)
        self._mm: mmap.mmap | None = mm
        self._file: Any = file_obj
        self._closed = False
        self._release_on_exit = release_fn is not None

    def _require_mm(self) -> mmap.mmap:
        if self._closed or self._mm is None:
            raise VivariumSharedMemoryError(-32005, "SharedBlob is closed")
        return self._mm

    def as_memoryview(self) -> memoryview:
        mm = self._require_mm()
        mv = memoryview(mm)
        start = self.ref.offset_bytes
        end = start + self.ref.byte_length
        return mv[start:end]

    def read_bytes(self) -> bytes:
        with self.as_memoryview() as mv:
            return mv.tobytes()

    def write_bytes(self, data: bytes | bytearray | memoryview) -> None:
        if self.ref.read_only:
            raise VivariumSharedMemoryError(-32005, "SharedBlob is read-only")
        raw = bytes(data)
        if len(raw) > self.ref.byte_length:
            raise VivariumSharedMemoryError(-32005, "data exceeds SharedBlob byte_length")
        with self.as_memoryview() as mv:
            mv[: len(raw)] = raw

    def flush(self) -> None:
        if not self._closed and self._mm is not None and not self.ref.read_only:
            self._mm.flush()

    def close(self, *, release: bool | None = None) -> None:
        if self._closed:
            return
        self._closed = True
        do_release = self._release_on_exit if release is None else release
        mm = self._mm
        file_obj = self._file
        release_fn = self._release_fn if do_release else None
        self._mm = None
        self._file = None
        self._release_fn = None
        if mm is None:
            if file_obj is not None:
                file_obj.close()
            if release_fn is not None:
                release_fn(self.ref.lease_id)
            return
        try:
            mm.close()
        except BufferError:
            # Exported zero-copy views (NumPy / DLPack) are still alive; defer close & release until GC.
            weakref.finalize(mm, _finalize_deferred_blob, file_obj, release_fn, self.ref.lease_id)
            return
        if file_obj is not None:
            file_obj.close()
        if release_fn is not None:
            release_fn(self.ref.lease_id)

    def __enter__(self) -> Self:
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()

    async def __aenter__(self) -> Self:
        return self

    async def __aexit__(self, *_exc: object) -> None:
        self.close()


class SharedTensor:
    """Context-managed zero-copy N-dimensional tensor view with NumPy & DLPack support."""

    def __init__(
        self,
        ref: TensorRef,
        release_fn: Callable[[str], object] | None = None,
    ) -> None:
        if ref.dtype not in _DTYPE_INFO:
            raise VivariumSharedMemoryError(-32005, f"unsupported dtype '{ref.dtype}'")
        self.ref = ref
        self._blob = SharedBlob(ref.blob, release_fn=release_fn)
        self._closed = False

    @property
    def __array_interface__(self) -> dict[str, Any]:
        if self._closed:
            raise VivariumSharedMemoryError(-32005, "SharedTensor is closed")
        _itemsize, _fmt, typestr, _dl_code, _dl_bits = _DTYPE_INFO[self.ref.dtype]
        # Passing a memoryview works for both read-only and writable mmaps and keeps
        # the underlying mapping pinned until NumPy releases the array.
        return {
            "version": 3,
            "shape": tuple(self.ref.shape),
            "strides": tuple(self.ref.byte_strides),
            "typestr": typestr,
            "data": self._blob.as_memoryview(),
        }

    def __dlpack_device__(self) -> tuple[int, int]:
        return (1, 0)  # kDLCPU, device 0

    def __dlpack__(self, *, stream: Any = None) -> Any:
        if self._closed:
            raise VivariumSharedMemoryError(-32005, "SharedTensor is closed")
        itemsize, _fmt, _typestr, dl_code, dl_bits = _DTYPE_INFO[self.ref.dtype]
        ndim = len(self.ref.shape)
        c_shape = (ctypes.c_int64 * max(ndim, 1))(*self.ref.shape)
        elem_strides = [s // itemsize for s in self.ref.byte_strides]
        c_strides = (ctypes.c_int64 * max(ndim, 1))(*elem_strides)
        mv = self._blob.as_memoryview()
        addr_data = _memoryview_address(mv)
        managed = _DLManagedTensor()
        managed.dl_tensor = _DLTensor(
            data=addr_data,
            device=_DLDevice(1, 0),
            ndim=ndim,
            dtype=_DLDataType(dl_code, dl_bits, 1),
            shape=ctypes.cast(c_shape, ctypes.POINTER(ctypes.c_int64)) if ndim > 0 else None,
            strides=ctypes.cast(c_strides, ctypes.POINTER(ctypes.c_int64)) if ndim > 0 else None,
            byte_offset=0,
        )
        managed.manager_ctx = None
        managed.deleter = _dlpack_deleter

        ptr = ctypes.byref(managed)
        addr = ctypes.addressof(managed)
        # Keep ctypes arrays and memoryview alive until consumer invokes deleter or capsule GC runs.
        _LIVE_DLPACK_OWNERS[addr] = (managed, c_shape, c_strides, mv)
        return _PyCapsule_New(ctypes.cast(ptr, ctypes.c_void_p), b"dltensor", _pycapsule_destructor)

    def as_memoryview(self) -> memoryview:
        if self._closed:
            raise VivariumSharedMemoryError(-32005, "SharedTensor is closed")
        itemsize, fmt, _typestr, _dl_code, _dl_bits = _DTYPE_INFO[self.ref.dtype]
        raw = self._blob.as_memoryview()
        if fmt == "e" and sys.version_info < (3, 12):
            # Python 3.11 memoryview.cast lacks 'e' (float16).
            return raw
        total_elems = 1
        for dim in self.ref.shape:
            total_elems *= dim
        casted: memoryview = cast(Any, raw).cast(fmt) if total_elems * itemsize == raw.nbytes else raw
        if self.ref.shape and fmt != "e":
            try:
                casted = cast(Any, casted).cast(fmt, shape=tuple(self.ref.shape))
            except TypeError:
                pass
        return casted

    def as_numpy(self) -> Any:
        import numpy as np  # type: ignore[import-not-found]

        if self._closed:
            raise VivariumSharedMemoryError(-32005, "SharedTensor is closed")
        mm = self._blob._require_mm()
        _itemsize, _fmt, typestr, _dl_code, _dl_bits = _DTYPE_INFO[self.ref.dtype]
        arr = np.frombuffer(
            mm,
            dtype=np.dtype(typestr),
            count=max(self.ref.blob.byte_length // _itemsize, 0),
            offset=self.ref.blob.offset_bytes,
        )
        arr = np.lib.stride_tricks.as_strided(
            arr,
            shape=tuple(self.ref.shape),
            strides=tuple(self.ref.byte_strides),
            writeable=not self.ref.blob.read_only,
        )
        return arr

    def flush(self) -> None:
        self._blob.flush()

    def close(self, *, release: bool | None = None) -> None:
        if self._closed:
            return
        self._closed = True
        self._blob.close(release=release)

    def __enter__(self) -> Self:
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()

    async def __aenter__(self) -> Self:
        return self

    async def __aexit__(self, *_exc: object) -> None:
        self.close()
