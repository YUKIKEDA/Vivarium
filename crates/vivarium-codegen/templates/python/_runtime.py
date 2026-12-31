"""Zero-dependency LSP/JSON-RPC 2.0 transport with sync and asyncio clients."""

from __future__ import annotations

import asyncio
import concurrent.futures
import contextlib
import ctypes
import json
import os
import queue
import socket
import sys
import threading
import time
import weakref
from collections.abc import Callable
from pathlib import Path
from types import TracebackType
from typing import Any, Self

from ._errors import (
    VivariumConnectionError,
    VivariumSharedMemoryError,
    VivariumTransactionError,
    raise_for_rpc_error,
)
from ._shm import BlobRef, SharedBlob, SharedTensor, TensorRef

PROTOCOL_VERSION = "0.1"
DEFAULT_MAX_FRAME_BYTES = 64 * 1024 * 1024
MAX_HEADER_BYTES = 16 * 1024
DEFAULT_MAX_BUFFERED_EVENTS = 4096
ProgressCallback = Callable[[float, str], None]
EventCallback = Callable[[str, Any], None]
_WIN32_KERNEL32_CACHE: Any = None
_WIN32_KERNEL32_LOCK = threading.Lock()


def _get_win32_kernel32() -> Any:
    """Returns a private ``WinDLL('kernel32', use_last_error=True)`` instance.

    Returns:
        Configured private ``ctypes.WinDLL`` handle for ``kernel32.dll``.

    Raises:
        VivariumConnectionError: If invoked on a non-Windows platform.
    """
    global _WIN32_KERNEL32_CACHE
    if sys.platform != "win32":
        raise VivariumConnectionError("Windows kernel32 API used on non-Windows platform")
    with _WIN32_KERNEL32_LOCK:
        if _WIN32_KERNEL32_CACHE is not None:
            return _WIN32_KERNEL32_CACHE
        # Use a dedicated WinDLL instance so we never mutate ctypes.windll.kernel32 globally
        # and so ctypes.get_last_error() captures the exact thread-local Win32 error code.
        k32 = ctypes.WinDLL("kernel32", use_last_error=True)
        k32.OpenProcess.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_uint32]
        k32.OpenProcess.restype = ctypes.c_void_p
        k32.GetExitCodeProcess.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint32)]
        k32.GetExitCodeProcess.restype = ctypes.c_int
        k32.CreateFileW.argtypes = [
            ctypes.c_wchar_p,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_void_p,
        ]
        k32.CreateFileW.restype = ctypes.c_void_p
        k32.CreateEventW.argtypes = [
            ctypes.c_void_p,
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_wchar_p,
        ]
        k32.CreateEventW.restype = ctypes.c_void_p
        k32.CloseHandle.argtypes = [ctypes.c_void_p]
        k32.CloseHandle.restype = ctypes.c_int
        k32.SetEvent.argtypes = [ctypes.c_void_p]
        k32.SetEvent.restype = ctypes.c_int
        k32.ResetEvent.argtypes = [ctypes.c_void_p]
        k32.ResetEvent.restype = ctypes.c_int
        k32.CancelIoEx.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        k32.CancelIoEx.restype = ctypes.c_int
        k32.WaitForMultipleObjects.argtypes = [
            ctypes.c_uint32,
            ctypes.POINTER(ctypes.c_void_p),
            ctypes.c_int,
            ctypes.c_uint32,
        ]
        k32.WaitForMultipleObjects.restype = ctypes.c_uint32
        k32.ReadFile.argtypes = [
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.POINTER(_Overlapped),
        ]
        k32.ReadFile.restype = ctypes.c_int
        k32.WriteFile.argtypes = [
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.POINTER(_Overlapped),
        ]
        k32.WriteFile.restype = ctypes.c_int
        k32.GetOverlappedResult.argtypes = [
            ctypes.c_void_p,
            ctypes.POINTER(_Overlapped),
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.c_int,
        ]
        k32.GetOverlappedResult.restype = ctypes.c_int
        k32.WaitNamedPipeW.argtypes = [ctypes.c_wchar_p, ctypes.c_uint32]
        k32.WaitNamedPipeW.restype = ctypes.c_int
        _WIN32_KERNEL32_CACHE = k32
        return k32


def _is_process_alive(pid: int) -> bool:
    """Checks whether an OS process with the given PID is still running.

    Args:
        pid: Process identifier recorded in a session discovery file.

    Returns:
        ``True`` if the process appears alive, ``False`` if exited or invalid.
    """
    if pid <= 0:
        return False
    if sys.platform == "win32":
        # Open with limited query rights and compare exit code against STILL_ACTIVE (259)
        # because a handle can briefly remain valid after process termination.
        kernel32 = _get_win32_kernel32()
        PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
        STILL_ACTIVE = 259
        handle = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
        if not handle:
            return False
        try:
            code = ctypes.c_uint32(0)
            ok = kernel32.GetExitCodeProcess(handle, ctypes.byref(code))
            return bool(ok and code.value == STILL_ACTIVE)
        finally:
            kernel32.CloseHandle(handle)
    try:
        # Signal 0 performs existence/permission checks without affecting the target process.
        os.kill(pid, 0)
        return True
    except PermissionError:
        # EPERM indicates the process exists but belongs to another user.
        return True
    except OSError:
        return False


def _process_start_time(pid: int) -> int | None:
    """Returns a platform process start timestamp token matching host discovery metadata.

    Args:
        pid: Target operating system process identifier.

    Returns:
        Positive OS start timestamp integer, or ``None`` if unavailable on this platform.
    """
    if pid <= 0:
        return None
    if sys.platform == "win32":
        import ctypes
        from ctypes import wintypes

        PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        kernel32.OpenProcess.restype = wintypes.HANDLE
        kernel32.GetProcessTimes.argtypes = [
            wintypes.HANDLE,
            ctypes.POINTER(wintypes.FILETIME),
            ctypes.POINTER(wintypes.FILETIME),
            ctypes.POINTER(wintypes.FILETIME),
            ctypes.POINTER(wintypes.FILETIME),
        ]
        kernel32.GetProcessTimes.restype = wintypes.BOOL
        kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
        handle = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
        if not handle:
            return None
        try:
            creation = wintypes.FILETIME()
            exit_ft = wintypes.FILETIME()
            kernel_ft = wintypes.FILETIME()
            user_ft = wintypes.FILETIME()
            ok = kernel32.GetProcessTimes(
                handle,
                ctypes.byref(creation),
                ctypes.byref(exit_ft),
                ctypes.byref(kernel_ft),
                ctypes.byref(user_ft),
            )
            if not ok:
                return None
            return (int(creation.dwHighDateTime) << 32) | int(creation.dwLowDateTime)
        finally:
            kernel32.CloseHandle(handle)
    if sys.platform.startswith("linux"):
        try:
            stat = Path(f"/proc/{pid}/stat").read_text(encoding="ascii", errors="ignore")
            rparen = stat.rfind(")")
            if rparen < 0:
                return None
            fields = stat[rparen + 2 :].split()
            return int(fields[19]) if len(fields) > 19 else None
        except (OSError, ValueError):
            return None
    return None


def _sanitize_segment(raw: str) -> str:
    """Replaces path-unsafe characters with ``_`` to match host discovery layout.

    Args:
        raw: Raw application folder or identifier segment.

    Returns:
        Sanitized ASCII-safe directory segment string.
    """
    return "".join(
        ch if (ch.isascii() and (ch.isalnum() or ch in "-_.")) else "_"
        for ch in raw
    )


def _session_dir(
    app_folder: str,
    session_base_dir: str | os.PathLike[str] | None = None,
) -> Path:
    """Computes the per-user session discovery directory for an application.

    Args:
        app_folder: Application subfolder name configured by the host contract.
        session_base_dir: Optional root directory overriding the OS default location.

    Returns:
        Directory path containing live session JSON metadata files.
    """
    safe_folder = _sanitize_segment(app_folder)
    if session_base_dir is not None:
        return Path(session_base_dir) / "sessions" / safe_folder
    if sys.platform == "win32":
        base = Path(os.environ.get("LOCALAPPDATA") or os.environ.get("TEMP") or ".")
        return base / "Vivarium" / "sessions" / safe_folder
    xdg = os.environ.get("XDG_RUNTIME_DIR", "")
    if xdg:
        return Path(xdg) / "vivarium" / "sessions" / safe_folder
    return Path(f"/tmp/vivarium-{os.geteuid()}") / "sessions" / safe_folder


def discover_sessions(
    app_folder: str,
    package_name: str,
    *,
    pid: int | None = None,
    window_title: str | None = None,
    session_base_dir: str | os.PathLike[str] | None = None,
) -> list[dict[str, Any]]:
    """Returns live session metadata dictionaries for the given app folder and package.

    Args:
        app_folder: Host application subfolder under the OS session discovery directory.
        package_name: Expected Vivarium contract package name to match.
        pid: Optional host process ID filter.
        window_title: Optional substring filter matched against ``windowTitle``.
        session_base_dir: Optional root directory overriding the OS default location.

    Returns:
        List of parsed session metadata dictionaries whose host PIDs are still running.
    """
    sdir = _session_dir(app_folder, session_base_dir=session_base_dir)
    if not sdir.is_dir():
        return []
    found: list[dict[str, Any]] = []
    for path in sorted(sdir.glob("*.json")):
        try:
            info = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError, ValueError):
            # Ignore partially written or corrupt discovery files during concurrent startup.
            continue
        if info.get("packageName") != package_name:
            continue
        rec_pid = int(info.get("pid", 0))
        if pid is not None and rec_pid != pid:
            continue
        if window_title is not None and window_title not in str(info.get("windowTitle") or ""):
            continue
        if not _is_process_alive(rec_pid):
            continue
        rec_start = int(info.get("processStartTime") or 0)
        if rec_start > 0:
            cur_start = _process_start_time(rec_pid)
            if cur_start is not None and cur_start > 0 and cur_start != rec_start:
                continue
        found.append(info)
    return found


def resolve_connection(
    env_prefix: str,
    app_folder: str,
    package_name: str,
    endpoint: str | None = None,
    token: str | None = None,
    *,
    pid: int | None = None,
    window_title: str | None = None,
    session_base_dir: str | os.PathLike[str] | None = None,
) -> tuple[str, str]:
    """Resolves the IPC endpoint and authentication token for a Vivarium host.

    Checks explicit arguments first, then ``<env_prefix>_PIPE``/``<env_prefix>_TOKEN``
    environment variables (only when no discovery filter is specified), and finally
    live session discovery files.

    Args:
        env_prefix: Prefix for endpoint/token environment variable lookup.
        app_folder: Host application subfolder for session discovery files.
        package_name: Contract package name matched during discovery.
        endpoint: Optional explicit Named Pipe or Unix Domain Socket path.
        token: Optional explicit authentication token.
        pid: Optional host process ID filter for session discovery.
        window_title: Optional substring filter matched against ``windowTitle``.
        session_base_dir: Optional root directory overriding the OS default location.

    Returns:
        Tuple of ``(endpoint, auth_token)``.

    Raises:
        VivariumConnectionError: If no matching running host can be located.
    """
    if endpoint and token:
        return endpoint, token
    # Explicit discovery filters bypass inherited pipe/token env vars so external
    # scripts can reliably attach to a specific window or isolated test directory.
    if pid is None and window_title is None and session_base_dir is None:
        env_ep = os.environ.get(f"{env_prefix}_PIPE")
        env_tok = os.environ.get(f"{env_prefix}_TOKEN")
        if env_ep and env_tok:
            return env_ep, env_tok
    sessions = discover_sessions(
        app_folder,
        package_name,
        pid=pid,
        window_title=window_title,
        session_base_dir=session_base_dir,
    )
    if not sessions:
        filters: list[str] = []
        if pid is not None:
            filters.append(f"pid={pid}")
        if window_title is not None:
            filters.append(f"window_title={window_title!r}")
        if session_base_dir is not None:
            filters.append(f"session_base_dir={str(session_base_dir)!r}")
        filter_suffix = f" matching ({', '.join(filters)})" if filters else ""
        sdir = _session_dir(app_folder, session_base_dir=session_base_dir)
        raise VivariumConnectionError(
            f"No running '{package_name}' Vivarium host found{filter_suffix} "
            f"(checked env {env_prefix}_PIPE and {sdir})"
        )
    chosen = sessions[0]
    return str(chosen["endpoint"]), str(chosen["authToken"])


class _Overlapped(ctypes.Structure):
    """Win32 ``OVERLAPPED`` structure backing asynchronous Named Pipe I/O."""

    _fields_ = [
        ("Internal", ctypes.c_size_t),
        ("InternalHigh", ctypes.c_size_t),
        ("Offset", ctypes.c_uint32),
        ("OffsetHigh", ctypes.c_uint32),
        ("hEvent", ctypes.c_void_p),
    ]


class _WinOverlappedPipe:
    """Full-duplex overlapped Windows Named Pipe client avoiding ReadFile/WriteFile serialization."""

    _k32: Any
    _handle: int | None
    _cancel_ev: int
    _read_ev: int
    _write_ev: int
    _closed: bool
    _active_io: int
    _io_cond: threading.Condition
    _write_lock: threading.Lock
    _buf: bytearray

    def __init__(self, endpoint: str) -> None:
        r"""Opens a Named Pipe client handle configured with ``FILE_FLAG_OVERLAPPED``.

        Args:
            endpoint: Windows Named Pipe path (for example ``\\\\.\\pipe\\vivarium-...``).

        Raises:
            VivariumConnectionError: If called off Windows or the pipe cannot be opened.
        """
        if sys.platform != "win32":
            raise VivariumConnectionError("Windows pipe transport used on non-Windows platform")
        kernel32 = _get_win32_kernel32()
        GENERIC_READ = 0x80000000
        GENERIC_WRITE = 0x40000000
        OPEN_EXISTING = 3
        FILE_FLAG_OVERLAPPED = 0x40000000
        INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value
        ERROR_PIPE_BUSY = 231
        self._k32 = kernel32

        deadline = time.monotonic() + 3.0
        handle = None
        while True:
            h = kernel32.CreateFileW(
                endpoint,
                GENERIC_READ | GENERIC_WRITE,
                0,
                None,
                OPEN_EXISTING,
                FILE_FLAG_OVERLAPPED,
                None,
            )
            if h and h != INVALID_HANDLE_VALUE:
                handle = h
                break
            err = ctypes.get_last_error()
            if err == ERROR_PIPE_BUSY and time.monotonic() < deadline:
                kernel32.WaitNamedPipeW(endpoint, 50)
                continue
            raise VivariumConnectionError(f"Failed to open Named Pipe '{endpoint}' (Win32 error {err})")

        # Separate manual-reset events let read and write proceed concurrently while
        # `_cancel_ev` unblocks both waits immediately when `close()` is called.
        cancel_ev = kernel32.CreateEventW(None, True, False, None)
        read_ev = kernel32.CreateEventW(None, True, False, None)
        write_ev = kernel32.CreateEventW(None, True, False, None)
        if not cancel_ev or not read_ev or not write_ev:
            err = ctypes.get_last_error()
            if cancel_ev:
                kernel32.CloseHandle(cancel_ev)
            if read_ev:
                kernel32.CloseHandle(read_ev)
            if write_ev:
                kernel32.CloseHandle(write_ev)
            kernel32.CloseHandle(handle)
            raise VivariumConnectionError(f"Failed to create Win32 pipe events (error {err})")

        self._handle: int | None = int(handle)
        self._cancel_ev = int(cancel_ev)
        self._read_ev = int(read_ev)
        self._write_ev = int(write_ev)
        self._closed = False
        self._active_io = 0
        self._io_cond = threading.Condition()
        self._write_lock = threading.Lock()
        self._buf = bytearray()

    def read_some(self, max_bytes: int = 65536) -> bytes:
        """Reads up to ``max_bytes`` from the pipe using overlapped I/O.

        Args:
            max_bytes: Maximum buffer size for this read operation.

        Returns:
            Bytes read from the pipe, or ``b""`` on EOF, broken pipe, or cancellation.

        Raises:
            VivariumConnectionError: If Win32 reports an unexpected read error.
        """
        if sys.platform != "win32":
            return b""
        with self._io_cond:
            if self._closed or self._handle is None:
                return b""
            handle = self._handle
            self._active_io += 1
        ERROR_IO_PENDING = 997
        ERROR_BROKEN_PIPE = 109
        ERROR_OPERATION_ABORTED = 995
        WAIT_OBJECT_0 = 0
        INFINITE = 0xFFFFFFFF

        try:
            raw = (ctypes.c_char * max_bytes)()
            ov = _Overlapped()
            ov.hEvent = self._read_ev
            self._k32.ResetEvent(self._read_ev)
            read_n = ctypes.c_uint32(0)
            ok = self._k32.ReadFile(handle, raw, max_bytes, ctypes.byref(read_n), ctypes.byref(ov))
            if ok:
                return bytes(raw[: read_n.value])
            err = ctypes.get_last_error()
            if err in (ERROR_BROKEN_PIPE, ERROR_OPERATION_ABORTED):
                return b""
            if err != ERROR_IO_PENDING:
                raise VivariumConnectionError(f"Named Pipe ReadFile failed ({err})")

            handles = (ctypes.c_void_p * 2)(self._read_ev, self._cancel_ev)
            wait = self._k32.WaitForMultipleObjects(2, handles, False, INFINITE)
            if wait != WAIT_OBJECT_0 or self._closed:
                # Cancel and synchronously drain GetOverlappedResult on every non-success wait
                # (including WAIT_FAILED) so the kernel releases `ov` and `raw` before return.
                self._k32.CancelIoEx(handle, ctypes.byref(ov))
                self._k32.GetOverlappedResult(handle, ctypes.byref(ov), ctypes.byref(read_n), True)
                return b""
            if not self._k32.GetOverlappedResult(handle, ctypes.byref(ov), ctypes.byref(read_n), False):
                ov_err = ctypes.get_last_error()
                if ov_err in (ERROR_BROKEN_PIPE, ERROR_OPERATION_ABORTED):
                    return b""
                raise VivariumConnectionError(f"Named Pipe GetOverlappedResult failed ({ov_err})")
            return bytes(raw[: read_n.value])
        finally:
            with self._io_cond:
                self._active_io -= 1
                if self._active_io == 0:
                    self._io_cond.notify_all()

    def write_all(self, data: bytes) -> None:
        """Writes all bytes in ``data`` to the pipe, serialized under ``_write_lock``.

        Args:
            data: Framed bytes to send to the host.

        Raises:
            VivariumConnectionError: If the pipe is closed or Win32 write fails.
        """
        if sys.platform != "win32":
            raise VivariumConnectionError("Windows pipe transport used on non-Windows platform")
        ERROR_IO_PENDING = 997
        WAIT_OBJECT_0 = 0
        INFINITE = 0xFFFFFFFF
        # Always acquire _write_lock before _io_cond; close() never takes _write_lock.
        with self._write_lock:
            with self._io_cond:
                if self._closed or self._handle is None:
                    raise VivariumConnectionError("Pipe is closed")
                handle = self._handle
                self._active_io += 1
            try:
                offset = 0
                total = len(data)
                while offset < total:
                    if self._closed:
                        raise VivariumConnectionError("Pipe closed while writing")
                    chunk = data[offset:]
                    raw = ctypes.create_string_buffer(chunk, len(chunk))
                    ov = _Overlapped()
                    ov.hEvent = self._write_ev
                    self._k32.ResetEvent(self._write_ev)
                    written = ctypes.c_uint32(0)
                    ok = self._k32.WriteFile(
                        handle, raw, len(chunk), ctypes.byref(written), ctypes.byref(ov)
                    )
                    if not ok:
                        err = ctypes.get_last_error()
                        if err != ERROR_IO_PENDING:
                            raise VivariumConnectionError(f"Named Pipe WriteFile failed ({err})")
                        handles = (ctypes.c_void_p * 2)(self._write_ev, self._cancel_ev)
                        wait = self._k32.WaitForMultipleObjects(2, handles, False, INFINITE)
                        if wait == WAIT_OBJECT_0 + 1 or self._closed:
                            # Drain the cancelled write before releasing `ov` and `raw`.
                            self._k32.CancelIoEx(handle, ctypes.byref(ov))
                            self._k32.GetOverlappedResult(
                                handle, ctypes.byref(ov), ctypes.byref(written), True
                            )
                            raise VivariumConnectionError("Pipe closed while writing")
                        if not self._k32.GetOverlappedResult(
                            handle, ctypes.byref(ov), ctypes.byref(written), False
                        ):
                            raise VivariumConnectionError(
                                f"Named Pipe write failed ({ctypes.get_last_error()})"
                            )
                    offset += written.value
            finally:
                with self._io_cond:
                    self._active_io -= 1
                    if self._active_io == 0:
                        self._io_cond.notify_all()

    def close(self) -> None:
        """Closes the underlying IPC transport after draining in-flight I/O operations."""
        with self._io_cond:
            if self._closed:
                return
            self._closed = True
            handle = self._handle
        self._k32.SetEvent(self._cancel_ev)
        if handle is not None:
            self._k32.CancelIoEx(handle, None)
        with self._io_cond:
            # Wait until every active read/write leaves Win32 calls before closing handles
            # so the OS cannot recycle a handle number under a still-running thread.
            while self._active_io > 0:
                self._io_cond.wait()
            self._handle = None
        if handle is not None:
            self._k32.CloseHandle(handle)
        self._k32.CloseHandle(self._cancel_ev)
        self._k32.CloseHandle(self._read_ev)
        self._k32.CloseHandle(self._write_ev)


class _UnixSocketTransport:
    """POSIX ``AF_UNIX`` stream socket transport matching the Windows pipe interface."""

    _sock: socket.socket
    _write_lock: threading.Lock
    _closed: bool

    def __init__(self, endpoint: str) -> None:
        """Connects to a host Unix Domain Socket endpoint.

        Args:
            endpoint: Filesystem path to the host's ``AF_UNIX`` socket.

        Raises:
            VivariumConnectionError: If the platform lacks ``AF_UNIX`` support.
        """
        if not hasattr(socket, "AF_UNIX"):
            raise VivariumConnectionError("AF_UNIX not supported on this platform")
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.connect(endpoint)
        self._sock = sock
        self._write_lock = threading.Lock()
        self._closed = False

    def read_some(self, max_bytes: int = 65536) -> bytes:
        """Reads up to ``max_bytes`` from the socket, returning ``b""`` on close or error.

        Args:
            max_bytes: Maximum chunk size passed to ``recv``.

        Returns:
            Bytes received, or ``b""`` on EOF or socket error.
        """
        try:
            return self._sock.recv(max_bytes)
        except OSError:
            return b""

    def write_all(self, data: bytes) -> None:
        """Sends all bytes in ``data`` under ``_write_lock`` to prevent frame interleaving.

        Args:
            data: Framed bytes to write to the socket.

        Raises:
            VivariumConnectionError: If the socket has already been closed.
        """
        with self._write_lock:
            if self._closed:
                raise VivariumConnectionError("Socket is closed")
            self._sock.sendall(data)

    def close(self) -> None:
        """Closes the underlying IPC transport and fails any in-flight futures."""
        if self._closed:
            return
        self._closed = True
        try:
            # shutdown(SHUT_RDWR) wakes the reader thread blocked in recv() immediately.
            self._sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self._sock.close()


def _open_transport(endpoint: str) -> _WinOverlappedPipe | _UnixSocketTransport:
    """Selects and opens the platform-native IPC transport for ``endpoint``.

    Args:
        endpoint: Named Pipe path on Windows or Unix Domain Socket path on POSIX.

    Returns:
        Opened full-duplex transport object.
    """
    if sys.platform == "win32":
        return _WinOverlappedPipe(endpoint)
    return _UnixSocketTransport(endpoint)


def _read_lsp_frame(
    transport: _WinOverlappedPipe | _UnixSocketTransport,
    buf: bytearray,
    max_frame_bytes: int = DEFAULT_MAX_FRAME_BYTES,
) -> bytes | None:
    """Reads a single ``Content-Length``-framed LSP/JSON-RPC message body.

    Args:
        transport: Underlying byte stream transport.
        buf: Persistent receive buffer holding unread bytes across calls.
        max_frame_bytes: Maximum allowed body size in bytes.

    Returns:
        Raw UTF-8 JSON message payload bytes, or ``None`` when the stream hits clean EOF.

    Raises:
        VivariumConnectionError: If framing headers are malformed, oversized, or truncated.
    """
    if max_frame_bytes <= 0:
        raise ValueError("max_frame_bytes must be positive")
    while True:
        # LSP framing separates ASCII headers from the JSON body with CRLF CRLF.
        sep = buf.find(b"\r\n\r\n")
        if sep != -1:
            if sep > MAX_HEADER_BYTES:
                raise VivariumConnectionError(
                    f"LSP frame header ({sep} bytes) exceeds maximum ({MAX_HEADER_BYTES})"
                )
            header_bytes = bytes(buf[:sep])
            del buf[: sep + 4]
            try:
                header_text = header_bytes.decode("ascii")
            except UnicodeDecodeError as exc:
                raise VivariumConnectionError("Invalid non-ASCII LSP frame header") from exc
            length: int | None = None
            for line in header_text.split("\r\n"):
                if ":" in line:
                    k, v = line.split(":", 1)
                    if k.strip().lower() == "content-length":
                        if length is not None:
                            raise VivariumConnectionError("Duplicate Content-Length header")
                        raw_len = v.strip()
                        if not raw_len or not raw_len.isascii() or not raw_len.isdigit():
                            raise VivariumConnectionError(
                                f"Invalid Content-Length header: {raw_len!r}"
                            )
                        length = int(raw_len)
            if length is None:
                raise VivariumConnectionError("Missing Content-Length header")
            if length > max_frame_bytes:
                raise VivariumConnectionError(
                    f"LSP frame length {length} exceeds max_frame_bytes ({max_frame_bytes})"
                )
            while len(buf) < length:
                read_size = min(max(65536, length - len(buf)), 1024 * 1024)
                chunk = transport.read_some(read_size)
                if not chunk:
                    raise VivariumConnectionError("Unexpected EOF while reading LSP frame body")
                buf.extend(chunk)
            body = bytes(buf[:length])
            del buf[:length]
            return body
        if len(buf) > MAX_HEADER_BYTES:
            raise VivariumConnectionError(
                f"LSP frame header exceeded maximum ({MAX_HEADER_BYTES} bytes)"
            )
        chunk = transport.read_some(65536)
        if not chunk:
            if buf:
                raise VivariumConnectionError("Unexpected EOF while reading LSP frame header")
            return None
        buf.extend(chunk)


class _PendingCall:
    """Tracks callbacks and completion future for a single in-flight RPC request."""

    def __init__(
        self,
        fut: concurrent.futures.Future[Any],
        on_progress: ProgressCallback | None,
        error_decoder: Callable[[str, Any], Exception] | None,
    ) -> None:
        self.fut = fut
        self.on_progress = on_progress
        self.error_decoder = error_decoder


class RpcConnection:
    """Thread-safe multiplexed LSP/JSON-RPC 2.0 connection backing sync and asyncio clients."""

    def __init__(
        self,
        endpoint: str,
        token: str,
        package_name: str,
        *,
        max_frame_bytes: int = DEFAULT_MAX_FRAME_BYTES,
        max_buffered_events: int = DEFAULT_MAX_BUFFERED_EVENTS,
    ) -> None:
        if max_frame_bytes <= 0:
            raise ValueError("max_frame_bytes must be positive")
        if max_buffered_events <= 0:
            raise ValueError("max_buffered_events must be positive")
        self.endpoint = endpoint
        self.package_name = package_name
        self._max_frame_bytes = max_frame_bytes
        self._transport = _open_transport(endpoint)
        self._lock = threading.Lock()
        self._tx_cond = threading.Condition()
        self._next_id = 1
        self._pending: dict[int, _PendingCall] = {}
        self._event_listeners: list[EventCallback] = []
        self._event_queue: queue.Queue[tuple[str, Any]] = queue.Queue(maxsize=max_buffered_events)
        # Execute user callbacks off `_reader_thread` so synchronous RPC calls inside
        # `on_progress` or event listeners cannot deadlock the receive loop.
        self._cb_cond = threading.Condition()
        self._cb_next_seq = 0
        self._cb_active_seqs: set[int] = set()
        self._cb_closed = False
        self._callback_queue: queue.Queue[tuple[int, Callable[[], None]] | None] = queue.Queue(
            maxsize=max(max_buffered_events, 256)
        )
        self._callback_sentinel_sent = False
        self._closed = False
        self._tx_active = False
        self._tx_starting = False
        self._tx_interactive = False
        self._batch_commands: list[dict[str, Any]] = []
        self._batch_label = ""
        self._callback_thread = threading.Thread(target=self._callback_loop, daemon=True)
        self._callback_thread.start()
        self._reader_thread = threading.Thread(target=self._read_loop, daemon=True)
        self._reader_thread.start()
        try:
            self.call_raw(
                "rpc.handshake",
                {
                    "protocolVersion": PROTOCOL_VERSION,
                    "token": token,
                    "clientName": f"vivarium-python/{package_name}",
                    "clientPid": os.getpid(),
                },
            )
        except Exception:
            self.close()
            raise

    def _send_json(self, obj: dict[str, Any]) -> None:
        """Serializes ``obj`` as a compact UTF-8 LSP frame and writes it to the transport.

        Args:
            obj: JSON-RPC request or notification dictionary.
        """
        body = json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
        frame = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body
        self._transport.write_all(frame)

    def _enqueue_callback(self, fn: Callable[[], None] | None) -> int:
        """Queues a user callback (or shutdown sentinel) with drop-oldest backpressure.

        Args:
            fn: Callback executed on ``_callback_thread``, or ``None`` to stop the worker.

        Returns:
            Monotonic sequence number assigned to ``fn``, or ``0`` for sentinels/inline mode.
        """
        cb_q = getattr(self, "_callback_queue", None)
        if cb_q is None:
            # Support unit tests constructing RpcConnection via object.__new__ without __init__.
            if fn is not None:
                with contextlib.suppress(Exception):
                    fn()
            return 0
        cb_cond = self._cb_cond
        if fn is None:
            while True:
                try:
                    cb_q.put_nowait(None)
                    return 0
                except queue.Full:
                    with contextlib.suppress(queue.Empty):
                        evicted = cb_q.get_nowait()
                        if evicted is not None:
                            with cb_cond:
                                self._cb_active_seqs.discard(evicted[0])
                                cb_cond.notify_all()
        with cb_cond:
            self._cb_next_seq += 1
            seq = self._cb_next_seq
            self._cb_active_seqs.add(seq)
        item: tuple[int, Callable[[], None]] = (seq, fn)
        while True:
            try:
                cb_q.put_nowait(item)
                return seq
            except queue.Full:
                with contextlib.suppress(queue.Empty):
                    evicted = cb_q.get_nowait()
                    if evicted is not None:
                        with cb_cond:
                            self._cb_active_seqs.discard(evicted[0])
                            cb_cond.notify_all()

    def _drain_enqueued_callbacks(self) -> None:
        """Waits until all callbacks queued before returning from ``call_raw`` finish running."""
        if getattr(self, "_callback_queue", None) is None:
            return
        if threading.current_thread() is getattr(self, "_callback_thread", None):
            return
        cb_cond = self._cb_cond
        with cb_cond:
            target = self._cb_next_seq
            # Wait on the exact active sequence set so evicting newer queued callbacks never
            # overtakes an older callback that is still executing on `_callback_thread`.
            while (
                not self._cb_closed
                and self._cb_active_seqs
                and min(self._cb_active_seqs) <= target
            ):
                cb_cond.wait()

    def _callback_loop(self) -> None:
        """Drains user progress and event callbacks sequentially off the reader thread."""
        cb_cond = self._cb_cond
        while True:
            item = self._callback_queue.get()
            if item is None:
                with cb_cond:
                    self._cb_closed = True
                    cb_cond.notify_all()
                return
            seq, task = item
            try:
                with contextlib.suppress(Exception):
                    task()
            finally:
                with cb_cond:
                    self._cb_active_seqs.discard(seq)
                    cb_cond.notify_all()

    def _read_loop(self) -> None:
        """Background daemon loop demuxing progress, events, and RPC responses."""
        buf = bytearray()
        try:
            while not self._closed:
                raw = _read_lsp_frame(self._transport, buf, max_frame_bytes=self._max_frame_bytes)
                if raw is None:
                    break
                msg = json.loads(raw.decode("utf-8"))
                method = msg.get("method")
                if method == "$/progress":
                    # Dispatch progress callbacks onto `_callback_thread` to avoid self-deadlock.
                    params = msg.get("params") or {}
                    req_id = params.get("id")
                    with self._lock:
                        pending = self._pending.get(req_id) if isinstance(req_id, int) else None
                    if pending is not None and pending.on_progress is not None:
                        cb = pending.on_progress
                        prog = float(params.get("progress", 0.0))
                        msg_text = str(params.get("message", ""))
                        self._enqueue_callback(lambda cb=cb, p=prog, m=msg_text: cb(p, m))
                    continue
                if method == "rpc.event":
                    # Enqueue with drop-oldest bound for poll_event(), then fan out off-thread.
                    params = msg.get("params") or {}
                    topic = str(params.get("topic", ""))
                    payload = params.get("payload")
                    item = (topic, payload)
                    while True:
                        try:
                            self._event_queue.put_nowait(item)
                            break
                        except queue.Full:
                            with contextlib.suppress(queue.Empty):
                                self._event_queue.get_nowait()
                    with self._lock:
                        listeners = list(self._event_listeners)
                    for cb in listeners:
                        self._enqueue_callback(lambda cb=cb, t=topic, p=payload: cb(t, p))
                    continue
                msg_id = msg.get("id")
                if isinstance(msg_id, int):
                    with self._lock:
                        pending = self._pending.pop(msg_id, None)
                    if pending is None or pending.fut.done():
                        continue
                    if "error" in msg and msg["error"] is not None:
                        err = msg["error"]
                        code = int(err.get("code", -32603))
                        em = str(err.get("message", "RPC error"))
                        data = err.get("data")
                        # Decode typed domain errors only when wire code is -32002 with structured data.
                        if code == -32002 and pending.error_decoder is not None and data is not None:
                            try:
                                decoded_exc = pending.error_decoder(em, data)
                            except Exception:  # noqa: BLE001
                                decoded_exc = raise_for_rpc_error(code, em, data)
                            pending.fut.set_exception(decoded_exc)
                        else:
                            pending.fut.set_exception(raise_for_rpc_error(code, em, data))
                    else:
                        pending.fut.set_result(msg.get("result"))
        except Exception as exc:  # noqa: BLE001
            self._fail_all(VivariumConnectionError(str(exc)))
        finally:
            self._fail_all(VivariumConnectionError("Connection closed"))

    def _fail_all(self, exc: Exception) -> None:
        """Marks the connection closed and resolves every pending future with ``exc``.

        Args:
            exc: Connection error delivered to all blocked callers.
        """
        with self._lock:
            self._closed = True
            sent = getattr(self, "_callback_sentinel_sent", False)
            self._callback_sentinel_sent = True
            items = list(self._pending.values())
            self._pending.clear()
        if not sent and getattr(self, "_callback_queue", None) is not None:
            self._enqueue_callback(None)
        for pending in items:
            if not pending.fut.done():
                pending.fut.set_exception(exc)

    def submit_raw(
        self,
        method: str,
        params: dict[str, Any],
        *,
        on_progress: ProgressCallback | None = None,
        error_decoder: Callable[[str, Any], Exception] | None = None,
    ) -> tuple[int, concurrent.futures.Future[Any]]:
        """Queues a JSON-RPC request frame and returns its ID and completion future.

        Args:
            method: Fully qualified JSON-RPC method name.
            params: JSON-serializable parameter dictionary.
            on_progress: Optional callback invoked for ``$/progress`` notifications.
            error_decoder: Optional hook converting typed domain errors to exceptions.

        Returns:
            Tuple of ``(request_id, result_future)``.

        Raises:
            VivariumConnectionError: If the connection is already closed or send fails.
        """
        fut: concurrent.futures.Future[Any] = concurrent.futures.Future()
        with self._lock:
            if self._closed:
                raise VivariumConnectionError("Connection is closed")
            req_id = self._next_id
            self._next_id += 1
            self._pending[req_id] = _PendingCall(fut, on_progress, error_decoder)
        try:
            self._send_json(
                {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "method": method,
                    "params": params,
                }
            )
        except Exception:
            with self._lock:
                self._pending.pop(req_id, None)
            raise
        return req_id, fut

    def send_cancel(self, req_id: int) -> None:
        """Sends a best-effort cooperative cancellation notification for ``req_id``.

        Args:
            req_id: Request identifier returned by ``submit_raw``.
        """
        if not self._closed:
            try:
                self._send_json(
                    {
                        "jsonrpc": "2.0",
                        "method": "$/cancelRequest",
                        "params": {"id": req_id},
                    }
                )
            except (OSError, VivariumConnectionError):
                return

    def call_raw(
        self,
        method: str,
        params: dict[str, Any],
        *,
        timeout: float | None = None,
        on_progress: ProgressCallback | None = None,
        error_decoder: Callable[[str, Any], Exception] | None = None,
    ) -> Any:
        """Invokes a JSON-RPC method synchronously and cancels on timeout.

        Args:
            method: Fully qualified JSON-RPC method name.
            params: JSON-serializable parameter dictionary.
            timeout: Optional wait timeout in seconds before sending ``$/cancelRequest``.
            on_progress: Optional callback invoked for ``$/progress`` notifications.
            error_decoder: Optional hook converting typed domain errors to exceptions.

        Returns:
            Decoded ``result`` value returned by the host.

        Raises:
            concurrent.futures.TimeoutError: If the host does not reply before ``timeout``.
            VivariumRpcError: If the host returns a JSON-RPC error response.
        """
        req_id, fut = self.submit_raw(
            method,
            params,
            on_progress=on_progress,
            error_decoder=error_decoder,
        )
        try:
            res = fut.result(timeout=timeout)
        except concurrent.futures.TimeoutError:
            self.send_cancel(req_id)
            raise
        if on_progress is not None:
            # Wait for all progress callbacks enqueued prior to the RPC response so callers
            # observe the final progress notification (for example 1.0) on return.
            self._drain_enqueued_callbacks()
        return res

    def invoke_command(
        self,
        method: str,
        params: dict[str, Any],
        *,
        timeout: float | None = None,
        on_progress: ProgressCallback | None = None,
        error_decoder: Callable[[str, Any], Exception] | None = None,
    ) -> Any:
        """Executes a write command immediately or records it in an active batch transaction.

        Args:
            method: Fully qualified JSON-RPC command name.
            params: JSON-serializable parameter dictionary.
            timeout: Optional wait timeout in seconds for immediate execution.
            on_progress: Optional callback invoked for ``$/progress`` notifications.
            error_decoder: Optional hook converting typed domain errors to exceptions.

        Returns:
            Decoded ``result`` value, or ``None`` when buffered inside a batch transaction.
        """
        with self._tx_cond:
            while self._tx_starting:
                self._tx_cond.wait()
            if self._tx_active and not self._tx_interactive:
                self._batch_commands.append({"method": method, "params": params})
                return None
        return self.call_raw(
            method,
            params,
            timeout=timeout,
            on_progress=on_progress,
            error_decoder=error_decoder,
        )

    def invoke_query(
        self,
        method: str,
        params: dict[str, Any],
        *,
        timeout: float | None = None,
        on_progress: ProgressCallback | None = None,
        error_decoder: Callable[[str, Any], Exception] | None = None,
    ) -> Any:
        """Executes a read-only query method outside batch-transaction mode.

        Args:
            method: Fully qualified JSON-RPC query name.
            params: JSON-serializable parameter dictionary.
            timeout: Optional wait timeout in seconds.
            on_progress: Optional callback invoked for ``$/progress`` notifications.
            error_decoder: Optional hook converting typed domain errors to exceptions.

        Returns:
            Decoded ``result`` value returned by the host.

        Raises:
            VivariumTransactionError: If called inside a non-interactive batch transaction.
        """
        with self._tx_cond:
            while self._tx_starting:
                self._tx_cond.wait()
            if self._tx_active and not self._tx_interactive:
                raise VivariumTransactionError(
                    -32004,
                    "Queries are not allowed inside a batch transaction; use interactive=True",
                )
        return self.call_raw(
            method,
            params,
            timeout=timeout,
            on_progress=on_progress,
            error_decoder=error_decoder,
        )

    def begin_tx(self, label: str, *, interactive: bool) -> None:
        """Starts a batch or interactive transaction scope on this connection.

        Args:
            label: Human-readable transaction label forwarded to the host.
            interactive: When ``True``, executes commands live and allows mid-tx queries.

        Raises:
            VivariumTransactionError: If a transaction is already active.
        """
        with self._tx_cond:
            if self._tx_active:
                raise VivariumTransactionError(-32004, "Nested transactions are not allowed")
            self._tx_active = True
            self._tx_interactive = interactive
            self._tx_starting = interactive
            self._batch_label = label
            self._batch_commands = []
        if interactive:
            try:
                self.call_raw("rpc.tx.begin", {"label": label})
            except Exception:
                with self._tx_cond:
                    self._tx_active = False
                    self._tx_interactive = False
                    self._tx_starting = False
                    self._batch_label = ""
                    self._batch_commands = []
                    self._tx_cond.notify_all()
                raise
            with self._tx_cond:
                self._tx_starting = False
                self._tx_cond.notify_all()

    def end_tx(self, *, commit: bool) -> Any:
        """Commits or rolls back the active transaction scope.

        Args:
            commit: When ``True``, commits the transaction; otherwise rolls it back.

        Returns:
            Host response dictionary when sent, or ``None`` if nothing was flushed.
        """
        with self._tx_cond:
            while self._tx_starting:
                self._tx_cond.wait()
            if not self._tx_active:
                return None
            # Clear local transaction state before sending commit/rollback/batch RPCs so an
            # exception during flush does not strand the connection in an active tx state.
            interactive = self._tx_interactive
            label = self._batch_label
            cmds = list(self._batch_commands)
            self._tx_active = False
            self._tx_interactive = False
            self._batch_label = ""
            self._batch_commands = []
        if interactive:
            if commit:
                return self.call_raw("rpc.tx.commit", {})
            return self.call_raw("rpc.tx.rollback", {})
        # Batch mode submits queued commands atomically in one RPC; rollback just drops the buffer.
        if commit and cmds:
            return self.call_raw("rpc.batch_transaction", {"label": label, "commands": cmds})
        return None

    def _make_shm_releaser(self) -> Callable[[str], bool]:
        """Builds a weak-referenced lease-release callback that never pins ``self`` alive.

        Returns:
            Callable invoking ``release_shm`` only if this connection is still alive.
        """
        conn_ref = weakref.ref(self)

        def _release(lease_id: str) -> bool:
            conn = conn_ref()
            if conn is None:
                return False
            return conn._auto_release_shm(lease_id)

        return _release

    def alloc_blob(self, byte_length: int, *, read_only: bool = False) -> SharedBlob:
        """Allocates a session-owned shared-memory byte buffer on the host.

        Args:
            byte_length: Requested buffer size in bytes.
            read_only: Whether the guest mapping should be marked read-only.

        Returns:
            Opened ``SharedBlob`` configured to release its lease on close.
        """
        raw = self.call_raw(
            "rpc.shm.alloc",
            {"kind": "blob", "byteLength": int(byte_length), "readOnly": read_only},
        )
        return SharedBlob(BlobRef.from_wire(raw), release_fn=self._make_shm_releaser())

    def alloc_tensor(
        self,
        shape: list[int] | tuple[int, ...],
        dtype: str = "f32",
        *,
        read_only: bool = False,
    ) -> SharedTensor:
        """Allocates a session-owned DLPack-aligned tensor in shared memory.

        Args:
            shape: Dimension extents of the tensor.
            dtype: Canonical element dtype string (for example ``"f32"`` or ``"i64"``).
            read_only: Whether the guest mapping should be marked read-only.

        Returns:
            Opened ``SharedTensor`` configured to release its lease on close.
        """
        raw = self.call_raw(
            "rpc.shm.alloc",
            {
                "kind": "tensor",
                "dtype": dtype,
                "shape": [int(d) for d in shape],
                "readOnly": read_only,
            },
        )
        return SharedTensor(TensorRef.from_wire(raw), release_fn=self._make_shm_releaser())

    def open_blob(self, ref: BlobRef, *, release: bool | None = None) -> SharedBlob:
        """Opens an existing ``BlobRef`` returned by the host without copying data.

        Args:
            ref: Wire descriptor referencing the host shared-memory lease.
            release: Overrides whether closing releases the lease (defaults to ``ref.session_owned``).

        Returns:
            Context-managed ``SharedBlob`` view over the mapping.
        """
        should_release = ref.session_owned if release is None else release
        return SharedBlob(ref, release_fn=self._make_shm_releaser() if should_release else None)

    def open_tensor(self, ref: TensorRef, *, release: bool | None = None) -> SharedTensor:
        """Opens an existing ``TensorRef`` returned by the host for zero-copy access.

        Args:
            ref: Wire descriptor referencing the host tensor lease.
            release: Overrides whether closing releases the lease (defaults to ``ref.blob.session_owned``).

        Returns:
            Context-managed ``SharedTensor`` view over the mapping.
        """
        should_release = ref.blob.session_owned if release is None else release
        return SharedTensor(ref, release_fn=self._make_shm_releaser() if should_release else None)

    def _auto_release_shm(self, lease_id: str) -> bool:
        """Best-effort lease release hook used by ``SharedBlob`` / ``weakref.finalize``.

        Args:
            lease_id: Lease identifier to release if the connection is still open.

        Returns:
            ``True`` if the host released the lease, ``False`` on absence or teardown errors.
        """
        try:
            return self.release_shm(lease_id)
        except (OSError, VivariumConnectionError, VivariumSharedMemoryError, RuntimeError):
            # Suppress transport errors because finalizers can run after connection shutdown.
            return False

    def release_shm(self, lease_id: str) -> bool:
        """Requests release of a session-owned shared-memory lease on the host.

        Args:
            lease_id: Lease identifier from a ``BlobRef`` or ``TensorRef``.

        Returns:
            ``True`` if the host released the lease, ``False`` if it was already absent.
        """
        raw = self.call_raw("rpc.shm.release", {"leaseId": lease_id})
        return bool(raw.get("released", False)) if isinstance(raw, dict) else False

    def add_event_listener(self, cb: EventCallback) -> Callable[[], None]:
        """Registers a callback invoked on the dedicated callback worker for broadcast events.

        Args:
            cb: Callable receiving ``(topic, payload)`` for each host notification.

        Returns:
            Idempotent unsubscribe callable removing ``cb`` from this connection.
        """
        with self._lock:
            self._event_listeners.append(cb)

        def _unsubscribe() -> None:
            self.remove_event_listener(cb)

        return _unsubscribe

    def remove_event_listener(self, cb: EventCallback) -> bool:
        """Removes a previously registered broadcast event callback.

        Args:
            cb: Callback originally passed to ``add_event_listener``.

        Returns:
            ``True`` if a matching callback was removed, ``False`` otherwise.
        """
        with self._lock:
            try:
                self._event_listeners.remove(cb)
                return True
            except ValueError:
                return False

    def poll_event(self, timeout: float | None = 0.0) -> tuple[str, Any] | None:
        """Dequeues the next broadcast event received from the host.

        Args:
            timeout: Wait duration in seconds; ``0`` is non-blocking and ``None`` waits forever.

        Returns:
            Tuple of ``(topic, payload)``, or ``None`` if no event arrived before timeout.
        """
        try:
            if timeout is None:
                return self._event_queue.get()
            if timeout <= 0:
                return self._event_queue.get_nowait()
            return self._event_queue.get(timeout=timeout)
        except queue.Empty:
            return None

    def close(self) -> None:
        """Closes the underlying IPC transport and fails any in-flight futures."""
        with self._lock:
            self._closed = True
        # Always invoke idempotent transport close even if `_read_loop` already set `_closed`.
        self._transport.close()
        self._fail_all(VivariumConnectionError("Connection closed"))


class TransactionContext:
    """Synchronous context manager wrapping a batch or interactive transaction."""
    def __init__(self, conn: RpcConnection, label: str, *, interactive: bool) -> None:
        self._conn = conn
        self._label = label
        self._interactive = interactive

    def __enter__(self) -> Self:
        self._conn.begin_tx(self._label, interactive=self._interactive)
        return self

    def __exit__(
        self,
        exc_type: type[BaseException] | None,
        _exc: BaseException | None,
        _tb: TracebackType | None,
    ) -> None:
        self._conn.end_tx(commit=exc_type is None)


class AsyncTransactionContext:
    """Asynchronous context manager wrapping a batch or interactive transaction."""
    def __init__(self, conn: RpcConnection, label: str, *, interactive: bool) -> None:
        self._conn = conn
        self._label = label
        self._interactive = interactive

    async def __aenter__(self) -> Self:
        await asyncio.to_thread(self._conn.begin_tx, self._label, interactive=self._interactive)
        return self

    async def __aexit__(
        self,
        exc_type: type[BaseException] | None,
        _exc: BaseException | None,
        _tb: TracebackType | None,
    ) -> None:
        await asyncio.to_thread(self._conn.end_tx, commit=exc_type is None)
