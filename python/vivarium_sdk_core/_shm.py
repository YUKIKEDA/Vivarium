"""Zero-copy OS shared-memory tensor mapping (stdlib memoryview + optional numpy.ndarray)."""

from __future__ import annotations

import contextlib
import importlib
import mmap
import os
import sys
from collections.abc import Awaitable, Callable
from dataclasses import dataclass
from types import TracebackType
from typing import IO, Any, Literal, Self, cast

from ._errors import VivariumError, VivariumSharedMemoryError

_FormatChar = Literal["?", "b", "B", "h", "H", "e", "i", "I", "f", "q", "Q", "d"]

_DTYPE_INFO: dict[str, tuple[int, _FormatChar, str]] = {
    "bool": (1, "?", "|b1"),
    "i8": (1, "b", "|i1"),
    "u8": (1, "B", "|u1"),
    "i16": (2, "h", "<i2"),
    "u16": (2, "H", "<u2"),
    "f16": (2, "e", "<f2"),
    "i32": (4, "i", "<i4"),
    "u32": (4, "I", "<u4"),
    "f32": (4, "f", "<f4"),
    "i64": (8, "q", "<i8"),
    "u64": (8, "Q", "<u8"),
    "f64": (8, "d", "<f8"),
}


@dataclass(frozen=True, slots=True)
class TensorRef:
    """Wire descriptor pointing to a pinned OS shared-memory tensor region.

    Attributes:
        lease_id: Unique lease identifier tracked by the host shared-memory arena.
        map_kind: Backing mapping mechanism (``"file"`` or ``"win_named"``).
        map_path: Filesystem path or Windows kernel section name.
        offset_bytes: Byte offset from the start of the backing mapping.
        byte_length: Total payload size in bytes matching ``dtype`` and ``shape``.
        dtype: Canonical element dtype code (``bool``, ``i8``, ``u8``, ``i16``, ``u16``,
            ``f16``, ``i32``, ``u32``, ``f32``, ``i64``, ``u64``, or ``f64``).
        shape: Row-major tensor dimensions.
        read_only: Whether clients must treat the shared-memory view as read-only.
    """

    lease_id: str
    map_kind: str
    map_path: str
    offset_bytes: int
    byte_length: int
    dtype: str
    shape: tuple[int, ...]
    read_only: bool = True

    @property
    def element_count(self) -> int:
        """Total number of tensor elements derived from ``shape``.

        Returns:
            Product of all dimensions in ``shape``, or ``0`` when ``shape`` is empty.
        """
        if not self.shape:
            return 0
        total = 1
        for dim in self.shape:
            total *= dim
        return total

    def to_wire(self) -> dict[str, Any]:
        """Serializes this descriptor into its camelCase JSON-RPC representation.

        Returns:
            Dictionary containing the wire representation of this ``TensorRef``.
        """
        return {
            "leaseId": self.lease_id,
            "mapKind": self.map_kind,
            "mapPath": self.map_path,
            "offsetBytes": self.offset_bytes,
            "byteLength": self.byte_length,
            "dtype": self.dtype,
            "shape": list(self.shape),
            "readOnly": self.read_only,
        }

    @classmethod
    def from_wire(cls, raw: dict[str, Any]) -> TensorRef:
        """Deserializes a ``TensorRef`` from a camelCase JSON-RPC dictionary.

        Args:
            raw: Raw JSON-RPC dictionary representing a ``TensorRef``.

        Returns:
            Decoded ``TensorRef`` instance.
        """
        shape_raw = raw.get("shape", [])
        shape_tuple = tuple(int(d) for d in shape_raw)
        return cls(
            lease_id=str(raw["leaseId"]),
            map_kind=str(raw["mapKind"]),
            map_path=str(raw["mapPath"]),
            offset_bytes=int(raw.get("offsetBytes", 0)),
            byte_length=int(raw["byteLength"]),
            dtype=str(raw["dtype"]),
            shape=shape_tuple,
            read_only=bool(raw.get("readOnly", True)),
        )


class SharedTensor:
    """Context manager providing zero-copy ``memoryview`` and ``numpy.ndarray`` access.

    Automatically releases the host shared-memory lease on context exit when configured.

    Attributes:
        ref: The ``TensorRef`` descriptor backing this mapping.
    """

    def __init__(
        self,
        ref: TensorRef,
        *,
        release_callback: Callable[[str], object] | None = None,
        async_release_callback: Callable[[str], Awaitable[object]] | None = None,
    ) -> None:
        """Opens the OS shared-memory mapping described by ``ref``.

        Args:
            ref: Wire descriptor of the tensor region to map.
            release_callback: Optional synchronous callback releasing ``ref.lease_id``.
            async_release_callback: Optional async callback releasing ``ref.lease_id``.

        Raises:
            VivariumSharedMemoryError: If ``ref.dtype`` is unsupported, ``ref.map_kind`` is
                invalid or unavailable on the current OS, or the backing file is too small.
        """
        if ref.dtype not in _DTYPE_INFO:
            raise VivariumSharedMemoryError(-32005, f"Unsupported TensorRef dtype '{ref.dtype}'.")

        self.ref = ref
        self._release_callback = release_callback
        self._async_release_callback = async_release_callback
        self._file: IO[bytes] | None = None
        self._mmap: mmap.mmap | None = None
        self._closed = False

        access = mmap.ACCESS_READ if ref.read_only else mmap.ACCESS_WRITE
        required_len = ref.offset_bytes + ref.byte_length

        if ref.map_kind == "win_named":
            if sys.platform != "win32":
                raise VivariumSharedMemoryError(
                    -32005,
                    "Windows named shared memory ('win_named') requires Windows.",
                )
            map_len = max(required_len, 1)
            self._mmap = mmap.mmap(-1, map_len, tagname=ref.map_path, access=access)
        elif ref.map_kind == "file":
            mode = "rb" if ref.read_only else "r+b"
            backing_file = open(ref.map_path, mode)  # noqa: SIM115
            try:
                file_size = os.fstat(backing_file.fileno()).st_size
                if file_size < required_len:
                    raise VivariumSharedMemoryError(
                        -32005,
                        f"Shared-memory file size ({file_size}) is smaller than "
                        f"required length ({required_len}).",
                    )
                map_len = required_len if required_len > 0 else min(file_size, 64)
                mm = (
                    mmap.mmap(backing_file.fileno(), map_len, access=access)
                    if map_len > 0
                    else None
                )
            except Exception:
                backing_file.close()
                raise
            self._file = backing_file
            self._mmap = mm
        else:
            raise VivariumSharedMemoryError(-32005, f"Unknown TensorRef mapKind '{ref.map_kind}'.")

    def __enter__(self) -> Self:
        return self

    def __exit__(
        self,
        exc_type: type[BaseException] | None,
        exc_val: BaseException | None,
        exc_tb: TracebackType | None,
    ) -> None:
        self.close()

    async def __aenter__(self) -> Self:
        return self

    async def __aexit__(
        self,
        exc_type: type[BaseException] | None,
        exc_val: BaseException | None,
        exc_tb: TracebackType | None,
    ) -> None:
        await self.aclose()

    def as_memoryview(self) -> memoryview[Any]:
        """Returns a zero-copy stdlib ``memoryview`` cast to the tensor format and shape.

        Release local ``memoryview`` references before exiting the ``with`` block so
        Python permits closing the underlying ``mmap``.

        Returns:
            Shaped ``memoryview`` directly referencing the shared-memory bytes.

        Raises:
            VivariumSharedMemoryError: If this ``SharedTensor`` is already closed.
        """
        if self._closed:
            raise VivariumSharedMemoryError(-32005, "SharedTensor is already closed.")
        if self.ref.byte_length == 0:
            return memoryview(b"")
        mm = self._require_mmap()
        _, fmt, _ = _DTYPE_INFO[self.ref.dtype]
        raw_view = memoryview(mm)[
            self.ref.offset_bytes : self.ref.offset_bytes + self.ref.byte_length
        ]
        if fmt == "e":
            if sys.version_info < (3, 12):
                raw_view.release()
                raise VivariumSharedMemoryError(
                    -32005,
                    "Dtype 'f16' memoryview requires Python 3.12+; use as_numpy() on Python 3.11.",
                )
            try:
                # typeshed's memoryview.cast overloads omit PEP 3118 'e' (float16), added in 3.12.
                return raw_view.cast(cast(Any, fmt), self.ref.shape)
            except BaseException:
                raw_view.release()
                raise
        try:
            return raw_view.cast(fmt, self.ref.shape)
        except BaseException:
            raw_view.release()
            raise

    def as_numpy(self) -> Any:
        """Returns a zero-copy ``numpy.ndarray`` backed directly by OS shared memory.

        Returns:
            NumPy array reshaped to ``ref.shape`` and sharing backing memory with ``mmap``.

        Raises:
            VivariumSharedMemoryError: If this ``SharedTensor`` is already closed.
            ModuleNotFoundError: If ``numpy`` is not installed in the current environment.
        """
        if self._closed:
            raise VivariumSharedMemoryError(-32005, "SharedTensor is already closed.")
        np = importlib.import_module("numpy")
        _, _, np_dtype = _DTYPE_INFO[self.ref.dtype]
        if self.ref.byte_length == 0:
            return np.empty(self.ref.shape, dtype=np_dtype)
        mm = self._require_mmap()
        arr = np.frombuffer(
            mm,
            dtype=np_dtype,
            count=self.ref.element_count,
            offset=self.ref.offset_bytes,
        ).reshape(self.ref.shape)
        arr.flags.writeable = not self.ref.read_only
        return arr

    def copy_to_numpy(self) -> Any:
        """Returns a detached ``numpy.ndarray`` copy that outlives the ``SharedTensor`` scope.

        Returns:
            Owned NumPy array containing a copy of the tensor elements.
        """
        return self.as_numpy().copy()

    def flush(self) -> None:
        """Flushes modified pages back to shared memory when writable.

        Raises:
            VivariumSharedMemoryError: If this ``SharedTensor`` is already closed.
        """
        if self._closed:
            raise VivariumSharedMemoryError(-32005, "SharedTensor is already closed.")
        if not self.ref.read_only and self._mmap is not None:
            self._mmap.flush()

    def close(self, *, release_host_lease: bool = True) -> None:
        """Closes the local ``mmap`` handle and optionally releases the host lease.

        Args:
            release_host_lease: When ``True``, invokes the configured release callback.
        """
        if self._closed:
            return
        self._closed = True
        self._close_local_handles()

        cb = self._release_callback
        self._release_callback = None
        self._async_release_callback = None
        if release_host_lease and cb is not None:
            with contextlib.suppress(OSError, EOFError, VivariumError):
                cb(self.ref.lease_id)

    async def aclose(self, *, release_host_lease: bool = True) -> None:
        """Asynchronously closes the local ``mmap`` handle and optionally releases the host lease.

        Args:
            release_host_lease: When ``True``, awaits the async release callback if configured,
                otherwise falls back to the synchronous callback.
        """
        if self._closed:
            return
        self._closed = True
        self._close_local_handles()

        async_cb = self._async_release_callback
        sync_cb = self._release_callback
        self._release_callback = None
        self._async_release_callback = None
        if not release_host_lease:
            return

        if async_cb is not None:
            with contextlib.suppress(OSError, EOFError, VivariumError):
                await async_cb(self.ref.lease_id)
        elif sync_cb is not None:
            with contextlib.suppress(OSError, EOFError, VivariumError):
                sync_cb(self.ref.lease_id)

    def _close_local_handles(self) -> None:
        if self._mmap is not None:
            if not self.ref.read_only:
                with contextlib.suppress(OSError):
                    self._mmap.flush()
            self._mmap.close()
            self._mmap = None

        if self._file is not None:
            self._file.close()
            self._file = None

    def _require_mmap(self) -> mmap.mmap:
        if self._closed or self._mmap is None:
            raise VivariumSharedMemoryError(-32005, "SharedTensor is already closed.")
        return self._mmap
