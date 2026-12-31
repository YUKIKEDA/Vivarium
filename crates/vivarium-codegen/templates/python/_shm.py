"""Zero-copy shared-memory descriptors and views (`BlobRef`, `TensorRef`, DLPack)."""

from __future__ import annotations

import ctypes
import mmap
import sys
import threading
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
    """Wire descriptor for an arbitrary zero-copy shared-memory byte buffer.

    Attributes:
        lease_id: Unique host lease identifier governing lifetime and ownership.
        map_kind: OS backing mechanism (``"win_named"`` or ``"file"``).
        map_path: Named mapping identifier or filesystem path to map.
        offset_bytes: Byte offset within the backing mapping where this blob begins.
        byte_length: Logical size of the blob payload in bytes.
        read_only: Whether guests are restricted to read-only access.
        session_owned: Whether the calling guest session owns and should auto-release this lease.
    """

    lease_id: str
    map_kind: str
    map_path: str
    offset_bytes: int
    byte_length: int
    read_only: bool
    session_owned: bool = False

    def to_wire(self) -> dict[str, Any]:
        """Serializes this descriptor to its camelCase JSON wire dictionary.

        Returns:
            Dictionary suitable for passing in JSON-RPC payloads.
        """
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
        """Deserializes a ``BlobRef`` from a JSON-RPC wire dictionary.

        Args:
            raw: Wire dictionary containing ``leaseId``, ``mapKind``, ``mapPath``,
                ``offsetBytes``, ``byteLength``, and ``readOnly``.

        Returns:
            Constructed ``BlobRef`` instance.
        """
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
    """Wire descriptor for a DLPack-aligned N-dimensional shared-memory tensor.

    Attributes:
        blob: Backing shared-memory buffer descriptor.
        dtype: Canonical scalar element type name (for example ``"f32"`` or ``"i64"``).
        shape: Tensor extents along each dimension.
        byte_strides: Byte step between consecutive elements along each dimension.
    """

    blob: BlobRef
    dtype: str
    shape: list[int]
    byte_strides: list[int]

    def to_wire(self) -> dict[str, Any]:
        """Serializes this tensor descriptor to its JSON-RPC wire dictionary.

        Returns:
            Dictionary containing ``blob``, ``dtype``, ``shape``, and ``byteStrides``.
        """
        return {
            "blob": self.blob.to_wire(),
            "dtype": self.dtype,
            "shape": list(self.shape),
            "byteStrides": list(self.byte_strides),
        }

    @classmethod
    def from_wire(cls, raw: dict[str, Any]) -> TensorRef:
        """Deserializes a ``TensorRef`` from a JSON-RPC wire dictionary.

        Args:
            raw: Wire dictionary returned by the host or ``to_wire``.

        Returns:
            Constructed ``TensorRef`` instance.
        """
        return cls(
            blob=BlobRef.from_wire(raw["blob"]),
            dtype=str(raw["dtype"]),
            shape=[int(x) for x in raw["shape"]],
            byte_strides=[int(x) for x in raw["byteStrides"]],
        )


class _PyBuffer(ctypes.Structure):
    """CPython ``Py_buffer`` C struct mirror used with ``PyObject_GetBuffer``."""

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
    """Returns the base address of a memoryview (works for both read-only and writable mmaps).

    Args:
        mv: Live ``memoryview`` backed by an OS shared-memory mapping.

    Returns:
        Integer memory address of byte offset 0 of ``mv``.

    Raises:
        VivariumSharedMemoryError: If CPython cannot export a buffer or returns null.
    """
    pb = _PyBuffer()
    # PyBUF_SIMPLE (0) succeeds on read-only mmaps where ctypes.from_buffer() fails.
    rc = _PyObject_GetBuffer(mv, ctypes.byref(pb), 0)
    if rc != 0:
        raise VivariumSharedMemoryError(-32005, "PyObject_GetBuffer failed on shared-memory view")
    try:
        addr = pb.buf
        if pb.len == 0 and not addr:
            return 0
        if not addr:
            raise VivariumSharedMemoryError(-32005, "shared-memory buffer returned null address")
        return int(addr)
    finally:
        _PyBuffer_Release(ctypes.byref(pb))


class _DLDevice(ctypes.Structure):
    """DLPack ``DLDevice`` struct specifying device type and index."""

    _fields_ = [("device_type", ctypes.c_int32), ("device_id", ctypes.c_int32)]


class _DLDataType(ctypes.Structure):
    """DLPack ``DLDataType`` struct specifying scalar code, bit width, and lanes."""

    _fields_ = [
        ("code", ctypes.c_uint8),
        ("bits", ctypes.c_uint8),
        ("lanes", ctypes.c_uint16),
    ]


class _DLTensor(ctypes.Structure):
    """DLPack ``DLTensor`` descriptor referencing shared memory without copying."""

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
    """DLPack ``DLManagedTensor`` header pairing a tensor descriptor with its deleter."""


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

# Maps DLManagedTensor address -> (managed, shape, strides, memoryview) to keep backing
# ctypes buffers and mmap pins alive until the consumer deleter or capsule destructor runs.
_LIVE_DLPACK_LOCK = threading.Lock()
_LIVE_DLPACK_OWNERS: dict[int, tuple[Any, Any, Any, memoryview]] = {}


def _pop_dlpack_owner(addr: int) -> None:
    """Releases the pinned ``memoryview`` and ctypes buffers owned by ``addr``.

    Args:
        addr: Memory address of the ``_DLManagedTensor`` struct.
    """
    with _LIVE_DLPACK_LOCK:
        entry = _LIVE_DLPACK_OWNERS.pop(addr, None)
    if entry is not None:
        _managed, _shape, _strides, mv = entry
        # Release outside the lock so mmap tp_dealloc / weakref finalizers cannot deadlock.
        mv.release()


@_DeleterFn
def _dlpack_deleter(ptr: Any) -> None:
    """DLPack consumer deleter releasing ownership after the consumer finishes with the tensor.

    Args:
        ptr: Pointer to the ``_DLManagedTensor`` being released.
    """
    if not ptr:
        return
    addr = ctypes.cast(ptr, ctypes.c_void_p).value
    if addr is not None:
        _pop_dlpack_owner(addr)


@_PYCAPSULE_DESTRUCTOR
def _pycapsule_destructor(capsule_ptr: int | None) -> None:
    """PyCapsule destructor freeing unconsumed ``dltensor`` capsules on garbage collection.

    Args:
        capsule_ptr: Raw ``PyObject*`` address of the capsule being finalized.
    """
    # Use c_void_p (not py_object) so ctypes never DECREFs the capsule during destruction.
    if not capsule_ptr:
        return
    # Consumers rename consumed capsules to "used_dltensor"; ignore those so only the
    # DLPack deleter releases their backing buffers.
    if not _PyCapsule_IsValid(capsule_ptr, b"dltensor"):
        return
    ptr = _PyCapsule_GetPointer(capsule_ptr, b"dltensor")
    if ptr:
        _pop_dlpack_owner(int(ptr))


def _finalize_deferred_blob(
    mm_ref: weakref.ReferenceType[mmap.mmap],
    file_obj: Any,
    release_fn: Callable[[str], object] | None,
    lease_id: str,
) -> None:
    """Closes the backing file handle and releases the lease once exported views are collected.

    Args:
        mm_ref: Weak reference to the ``mmap.mmap`` object being finalized.
        file_obj: Optional open backing file object for ``file`` mappings.
        release_fn: Optional host release callback invoked with ``lease_id``.
        lease_id: Shared-memory lease identifier to release.
    """
    mm_obj = mm_ref()
    if mm_obj is not None:
        try:
            mm_obj.close()
        except BufferError:
            # Exported zero-copy view is still alive at exit; skip remote release so the host
            # only reclaims the lease after this process disconnects.
            return
    if file_obj is not None:
        try:
            file_obj.close()
        except OSError:
            pass
    if release_fn is not None:
        release_fn(lease_id)


def _validate_blob_ref(ref: BlobRef) -> None:
    """Validates ``BlobRef`` bounds and mapping metadata before opening shared memory.

    Args:
        ref: Wire descriptor describing the OS shared-memory object.

    Raises:
        VivariumSharedMemoryError: If offsets, length, or ``map_kind`` are invalid.
    """
    if ref.offset_bytes < 0 or ref.byte_length < 0:
        raise VivariumSharedMemoryError(
            -32005,
            f"invalid BlobRef bounds: offset_bytes={ref.offset_bytes}, byte_length={ref.byte_length}",
        )
    if ref.map_kind == "win_named":
        if sys.platform != "win32":
            raise VivariumSharedMemoryError(
                -32005,
                "win_named shared memory is only supported on Windows",
            )
    elif ref.map_kind != "file":
        raise VivariumSharedMemoryError(-32005, f"unsupported mapKind '{ref.map_kind}'")


def _validate_tensor_ref(ref: TensorRef) -> int:
    """Validates tensor dtype, shape, strides, and backing blob bounds.

    Args:
        ref: Wire descriptor for an N-dimensional tensor view.

    Returns:
        Scalar element byte size (``itemsize``) for ``ref.dtype``.

    Raises:
        VivariumSharedMemoryError: If any dimension, stride, or byte bound is invalid.
    """
    info = _DTYPE_INFO.get(ref.dtype)
    if info is None:
        raise VivariumSharedMemoryError(-32005, f"unsupported dtype '{ref.dtype}'")
    itemsize = info[0]
    _validate_blob_ref(ref.blob)
    if len(ref.byte_strides) != len(ref.shape):
        raise VivariumSharedMemoryError(
            -32005,
            f"byte_strides length ({len(ref.byte_strides)}) does not match shape rank ({len(ref.shape)})",
        )
    for dim in ref.shape:
        if dim < 0:
            raise VivariumSharedMemoryError(-32005, f"negative tensor dimension {dim}")
    for stride in ref.byte_strides:
        if stride < 0:
            raise VivariumSharedMemoryError(-32005, f"negative tensor byte_stride {stride}")
        if stride % itemsize != 0:
            raise VivariumSharedMemoryError(
                -32005,
                f"byte_stride {stride} is not a multiple of element size {itemsize}",
            )
    if 0 not in ref.shape:
        # Match vivarium-core's export_dlpack check: highest accessed element must fit in byte_length.
        max_offset = 0
        for dim, stride in zip(ref.shape, ref.byte_strides, strict=True):
            if dim > 1:
                max_offset += (dim - 1) * stride
        if max_offset + itemsize > ref.blob.byte_length:
            raise VivariumSharedMemoryError(
                -32005,
                f"tensor span ({max_offset + itemsize} bytes) exceeds blob byte_length ({ref.blob.byte_length})",
            )
    return itemsize


def _open_mmap(ref: BlobRef) -> tuple[mmap.mmap, Any]:
    """Maps the OS shared-memory backing object described by ``ref``.

    Args:
        ref: Wire descriptor specifying ``map_kind``, ``map_path``, bounds, and access mode.

    Returns:
        Tuple of ``(mmap_object, optional_file_object)``.

    Raises:
        VivariumSharedMemoryError: If ``map_kind`` is unsupported or mapping fails.
    """
    _validate_blob_ref(ref)
    total = ref.offset_bytes + ref.byte_length
    try:
        if ref.map_kind == "win_named":
            if sys.platform != "win32":
                raise VivariumSharedMemoryError(
                    -32005,
                    "win_named shared memory is only supported on Windows",
                )
            access = mmap.ACCESS_READ if ref.read_only else mmap.ACCESS_WRITE
            mm = mmap.mmap(-1, total, tagname=ref.map_path, access=access)
            return mm, None
        mode = "rb" if ref.read_only else "r+b"
        f = open(ref.map_path, mode)  # noqa: SIM115
        try:
            access = mmap.ACCESS_READ if ref.read_only else mmap.ACCESS_WRITE
            mm = mmap.mmap(f.fileno(), total, access=access)
        except Exception:
            f.close()
            raise
        return mm, f
    except VivariumSharedMemoryError:
        raise
    except (OSError, ValueError) as exc:
        raise VivariumSharedMemoryError(
            -32005,
            f"failed to map shared memory '{ref.map_path}' ({total} bytes): {exc}",
        ) from exc


def _is_c_contiguous_strides(shape: list[int], byte_strides: list[int], itemsize: int) -> bool:
    """Checks whether ``byte_strides`` describe a packed C-contiguous layout.

    Args:
        shape: Tensor dimension extents.
        byte_strides: Per-dimension strides in bytes.
        itemsize: Scalar element byte size.

    Returns:
        ``True`` if every non-trivial dimension matches C-contiguous byte strides.
    """
    expected = itemsize
    for dim, stride in zip(reversed(shape), reversed(byte_strides), strict=True):
        if dim > 1 and stride != expected:
            return False
        expected *= dim
    return True


class SharedBlob:
    """Context-managed zero-copy view over a `BlobRef` OS shared-memory mapping."""

    def __init__(
        self,
        ref: BlobRef,
        release_fn: Callable[[str], object] | None = None,
    ) -> None:
        _validate_blob_ref(ref)
        self.ref = ref
        self._release_fn = release_fn
        if ref.byte_length == 0:
            # Skip mmap for 0-byte blobs because OS mmap rejects empty backing files.
            self._mm: mmap.mmap | None = None
            self._file: Any = None
        else:
            mm, file_obj = _open_mmap(ref)
            self._mm = mm
            self._file = file_obj
        self._closed = False
        self._release_on_exit = release_fn is not None

    def _require_mm(self) -> mmap.mmap:
        """Returns the active ``mmap`` object or raises if already closed.

        Returns:
            Live ``mmap.mmap`` instance backing this blob.

        Raises:
            VivariumSharedMemoryError: If the blob has already been closed.
        """
        if self._closed or self._mm is None:
            raise VivariumSharedMemoryError(-32005, "SharedBlob is closed")
        return self._mm

    def as_memoryview(self) -> memoryview:
        """Returns a sliced ``memoryview`` spanning this blob's logical byte range.

        Returns:
            Memoryview referencing the backing mapping without copying bytes.

        Raises:
            VivariumSharedMemoryError: If the blob has already been closed.
        """
        if self._closed:
            raise VivariumSharedMemoryError(-32005, "SharedBlob is closed")
        if self.ref.byte_length == 0:
            # Writable empty bytearray avoids TypeError when write_bytes(b"") assigns mv[:0].
            return memoryview(b"") if self.ref.read_only else memoryview(bytearray())
        mm = self._require_mm()
        mv = memoryview(mm)
        start = self.ref.offset_bytes
        end = start + self.ref.byte_length
        return mv[start:end]

    def read_bytes(self) -> bytes:
        """Copies the entire logical blob payload into an immutable ``bytes`` object.

        Returns:
            Payload bytes of length ``ref.byte_length``.
        """
        with self.as_memoryview() as mv:
            return mv.tobytes()

    def write_bytes(self, data: bytes | bytearray | memoryview) -> None:
        """Writes bytes starting at offset 0 of this shared-memory blob.

        Args:
            data: Byte-like payload whose length must not exceed ``ref.byte_length``.

        Raises:
            VivariumSharedMemoryError: If the blob is read-only, closed, or ``data`` is too large.
        """
        if self.ref.read_only:
            raise VivariumSharedMemoryError(-32005, "SharedBlob is read-only")
        with self.as_memoryview() as mv, memoryview(data) as src:
            if src.nbytes > self.ref.byte_length:
                raise VivariumSharedMemoryError(-32005, "data exceeds SharedBlob byte_length")
            if src.nbytes == 0:
                return
            if src.c_contiguous:
                if src.ndim == 1 and src.format == "B":
                    mv[: src.nbytes] = src
                else:
                    with src.cast("B") as flat:
                        mv[: flat.nbytes] = flat
            else:
                raw = src.tobytes()
                mv[: len(raw)] = raw

    def flush(self) -> None:
        """Flushes pending writes in writable mappings to the backing OS object."""
        if not self._closed and self._mm is not None and not self.ref.read_only:
            self._mm.flush()

    def close(self, *, release: bool | None = None) -> None:
        """Closes the local mapping and optionally releases the remote host lease.

        If zero-copy NumPy or DLPack views remain alive, closing and lease release are
        deferred automatically via ``weakref.finalize`` until those views are collected.

        Args:
            release: Overrides the default auto-release behavior configured at open time.
        """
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
            weakref.finalize(
                mm,
                _finalize_deferred_blob,
                weakref.ref(mm),
                file_obj,
                release_fn,
                self.ref.lease_id,
            )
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
        _validate_tensor_ref(ref)
        self.ref = ref
        self._blob = SharedBlob(ref.blob, release_fn=release_fn)
        self._closed = False

    @property
    def __array_interface__(self) -> dict[str, Any]:
        """Exposes the NumPy v3 array interface backed by a pinned ``memoryview``.

        Returns:
            Dictionary describing shape, byte strides, dtype typestr, and buffer view.

        Raises:
            VivariumSharedMemoryError: If the tensor view has already been closed or is invalid.
        """
        if self._closed:
            raise VivariumSharedMemoryError(-32005, "SharedTensor is closed")
        _validate_tensor_ref(self.ref)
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
        """Returns the DLPack device tuple for CPU shared memory.

        Returns:
            Tuple ``(1, 0)`` representing ``(kDLCPU, device_0)``.
        """
        return (1, 0)  # kDLCPU, device 0

    def __dlpack__(self, *, stream: Any = None) -> Any:
        """Exports a zero-copy ``dltensor`` PyCapsule referencing the tensor mapping.

        Args:
            stream: Unused DLPack stream parameter kept for protocol compatibility.

        Returns:
            ``PyCapsule`` named ``b"dltensor"`` wrapping a ``_DLManagedTensor`` pointer.

        Raises:
            VivariumSharedMemoryError: If the tensor view has already been closed or is invalid.
        """
        if self._closed:
            raise VivariumSharedMemoryError(-32005, "SharedTensor is closed")
        itemsize = _validate_tensor_ref(self.ref)
        _itemsize, _fmt, _typestr, dl_code, dl_bits = _DTYPE_INFO[self.ref.dtype]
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
        with _LIVE_DLPACK_LOCK:
            _LIVE_DLPACK_OWNERS[addr] = (managed, c_shape, c_strides, mv)
        try:
            return _PyCapsule_New(
                ctypes.cast(ptr, ctypes.c_void_p),
                b"dltensor",
                _pycapsule_destructor,
            )
        except Exception:
            _pop_dlpack_owner(addr)
            raise

    def as_memoryview(self) -> memoryview:
        """Returns a typed ``memoryview`` over the tensor elements when layout permits.

        Returns:
            Formatted (and shaped when supported) ``memoryview`` aliasing shared memory.

        Raises:
            VivariumSharedMemoryError: If the tensor view has already been closed or is invalid.
        """
        if self._closed:
            raise VivariumSharedMemoryError(-32005, "SharedTensor is closed")
        itemsize = _validate_tensor_ref(self.ref)
        _itemsize, fmt, _typestr, _dl_code, _dl_bits = _DTYPE_INFO[self.ref.dtype]
        raw = self._blob.as_memoryview()
        if fmt == "e" and sys.version_info < (3, 12):
            # Python 3.11 memoryview.cast lacks 'e' (float16).
            return raw
        total_elems = 1
        for dim in self.ref.shape:
            total_elems *= dim
        # Cast directly from the byte view because Python forbids casting between two
        # non-byte memoryview formats (e.g. 'f' -> 'f' with shape raises TypeError).
        if total_elems * itemsize == raw.nbytes:
            is_contig = _is_c_contiguous_strides(self.ref.shape, self.ref.byte_strides, itemsize)
            if self.ref.shape and fmt != "e" and is_contig:
                try:
                    return cast(Any, raw).cast(fmt, shape=tuple(self.ref.shape))
                except TypeError:
                    pass
            return cast(Any, raw).cast(fmt)
        return raw

    def as_numpy(self) -> Any:
        """Creates a zero-copy NumPy ``ndarray`` view honoring shape, strides, and read-only mode.

        Returns:
            Strided NumPy array sharing memory directly with the underlying OS mapping.

        Raises:
            VivariumSharedMemoryError: If the tensor view has already been closed or is invalid.
        """
        import numpy as np  # type: ignore[import-not-found]

        if self._closed:
            raise VivariumSharedMemoryError(-32005, "SharedTensor is closed")
        itemsize = _validate_tensor_ref(self.ref)
        _itemsize, _fmt, typestr, _dl_code, _dl_bits = _DTYPE_INFO[self.ref.dtype]
        mv = self._blob.as_memoryview()
        arr = np.frombuffer(
            mv,
            dtype=np.dtype(typestr),
            count=len(mv) // itemsize,
        )
        # Propagate read-only protection into NumPy so guests cannot mutate read-only leases.
        return np.lib.stride_tricks.as_strided(
            arr,
            shape=tuple(self.ref.shape),
            strides=tuple(self.ref.byte_strides),
            writeable=not self.ref.blob.read_only,
        )

    def flush(self) -> None:
        """Flushes pending writes to the backing OS shared-memory mapping."""
        self._blob.flush()

    def close(self, *, release: bool | None = None) -> None:
        """Closes the underlying ``SharedBlob`` mapping and optionally releases the lease.

        Args:
            release: Overrides the default auto-release behavior configured at open time.
        """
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
