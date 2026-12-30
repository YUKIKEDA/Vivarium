"""Zero-dependency LSP/JSON-RPC 2.0 transport with sync and asyncio clients."""

from __future__ import annotations

import asyncio
import concurrent.futures
import ctypes
import json
import os
import queue
import socket
import sys
import threading
import time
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

PROTOCOL_VERSION = "2.0"
ProgressCallback = Callable[[float, str], None]
EventCallback = Callable[[str, Any], None]


def _is_process_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    if sys.platform == "win32":
        kernel32 = ctypes.windll.kernel32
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
        os.kill(pid, 0)
        return True
    except PermissionError:
        return True
    except OSError:
        return False


def _session_dir(app_folder: str) -> Path:
    if sys.platform == "win32":
        base = Path(os.environ.get("LOCALAPPDATA") or os.environ.get("TEMP") or ".")
        return base / "Vivarium" / "sessions" / app_folder
    xdg = os.environ.get("XDG_RUNTIME_DIR", "")
    if xdg:
        return Path(xdg) / "vivarium" / "sessions" / app_folder
    return Path(f"/tmp/vivarium-{os.geteuid()}") / "sessions" / app_folder


def discover_sessions(app_folder: str, package_name: str) -> list[dict[str, Any]]:
    """Returns live session metadata dictionaries for the given app folder and package."""
    sdir = _session_dir(app_folder)
    if not sdir.is_dir():
        return []
    found: list[dict[str, Any]] = []
    for path in sorted(sdir.glob("*.json")):
        try:
            info = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError, ValueError):
            continue
        if info.get("packageName") != package_name:
            continue
        if _is_process_alive(int(info.get("pid", 0))):
            found.append(info)
    return found


def resolve_connection(
    env_prefix: str,
    app_folder: str,
    package_name: str,
    endpoint: str | None = None,
    token: str | None = None,
) -> tuple[str, str]:
    if endpoint and token:
        return endpoint, token
    env_ep = os.environ.get(f"{env_prefix}_PIPE")
    env_tok = os.environ.get(f"{env_prefix}_TOKEN")
    if env_ep and env_tok:
        return env_ep, env_tok
    sessions = discover_sessions(app_folder, package_name)
    if not sessions:
        raise VivariumConnectionError(
            f"No running '{package_name}' Vivarium host found (checked env {env_prefix}_PIPE and {_session_dir(app_folder)})"
        )
    chosen = sessions[0]
    return str(chosen["endpoint"]), str(chosen["authToken"])


class _Overlapped(ctypes.Structure):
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
    _write_lock: threading.Lock
    _buf: bytearray

    def __init__(self, endpoint: str) -> None:
        if sys.platform != "win32":
            raise VivariumConnectionError("Windows pipe transport used on non-Windows platform")
        kernel32 = ctypes.windll.kernel32
        GENERIC_READ = 0x80000000
        GENERIC_WRITE = 0x40000000
        OPEN_EXISTING = 3
        FILE_FLAG_OVERLAPPED = 0x40000000
        INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value
        ERROR_PIPE_BUSY = 231

        kernel32.CreateFileW.argtypes = [
            ctypes.c_wchar_p,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_void_p,
        ]
        kernel32.CreateFileW.restype = ctypes.c_void_p
        kernel32.CreateEventW.argtypes = [
            ctypes.c_void_p,
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_wchar_p,
        ]
        kernel32.CreateEventW.restype = ctypes.c_void_p
        kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
        kernel32.SetEvent.argtypes = [ctypes.c_void_p]
        kernel32.ResetEvent.argtypes = [ctypes.c_void_p]
        kernel32.CancelIoEx.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        kernel32.WaitForMultipleObjects.argtypes = [
            ctypes.c_uint32,
            ctypes.POINTER(ctypes.c_void_p),
            ctypes.c_int,
            ctypes.c_uint32,
        ]
        kernel32.WaitForMultipleObjects.restype = ctypes.c_uint32
        kernel32.ReadFile.argtypes = [
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.POINTER(_Overlapped),
        ]
        kernel32.WriteFile.argtypes = [
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.POINTER(_Overlapped),
        ]
        kernel32.GetOverlappedResult.argtypes = [
            ctypes.c_void_p,
            ctypes.POINTER(_Overlapped),
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.c_int,
        ]
        kernel32.WaitNamedPipeW.argtypes = [ctypes.c_wchar_p, ctypes.c_uint32]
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
            err = ctypes.get_last_error() or kernel32.GetLastError()
            if err == ERROR_PIPE_BUSY and time.monotonic() < deadline:
                kernel32.WaitNamedPipeW(endpoint, 50)
                continue
            raise VivariumConnectionError(f"Failed to open Named Pipe '{endpoint}' (Win32 error {err})")

        self._handle: int | None = int(handle)
        self._cancel_ev = int(kernel32.CreateEventW(None, True, False, None))
        self._read_ev = int(kernel32.CreateEventW(None, True, False, None))
        self._write_ev = int(kernel32.CreateEventW(None, True, False, None))
        self._closed = False
        self._write_lock = threading.Lock()
        self._buf = bytearray()

    def read_some(self, max_bytes: int = 65536) -> bytes:
        if self._closed or self._handle is None:
            return b""
        ERROR_IO_PENDING = 997
        ERROR_BROKEN_PIPE = 109
        ERROR_OPERATION_ABORTED = 995
        WAIT_OBJECT_0 = 0
        INFINITE = 0xFFFFFFFF

        raw = (ctypes.c_char * max_bytes)()
        ov = _Overlapped()
        ov.hEvent = self._read_ev
        self._k32.ResetEvent(self._read_ev)
        read_n = ctypes.c_uint32(0)
        ok = self._k32.ReadFile(self._handle, raw, max_bytes, ctypes.byref(read_n), ctypes.byref(ov))
        if ok:
            return bytes(raw[: read_n.value])
        err = self._k32.GetLastError()
        if err in (ERROR_BROKEN_PIPE, ERROR_OPERATION_ABORTED):
            return b""
        if err != ERROR_IO_PENDING:
            raise VivariumConnectionError(f"Named Pipe ReadFile failed ({err})")

        handles = (ctypes.c_void_p * 2)(self._read_ev, self._cancel_ev)
        wait = self._k32.WaitForMultipleObjects(2, handles, False, INFINITE)
        if wait == WAIT_OBJECT_0 + 1 or self._closed:
            self._k32.CancelIoEx(self._handle, ctypes.byref(ov))
            self._k32.GetOverlappedResult(self._handle, ctypes.byref(ov), ctypes.byref(read_n), True)
            return b""
        if wait != WAIT_OBJECT_0:
            return b""
        if not self._k32.GetOverlappedResult(self._handle, ctypes.byref(ov), ctypes.byref(read_n), False):
            ov_err = self._k32.GetLastError()
            if ov_err in (ERROR_BROKEN_PIPE, ERROR_OPERATION_ABORTED):
                return b""
            raise VivariumConnectionError(f"Named Pipe GetOverlappedResult failed ({ov_err})")
        return bytes(raw[: read_n.value])

    def write_all(self, data: bytes) -> None:
        ERROR_IO_PENDING = 997
        WAIT_OBJECT_0 = 0
        INFINITE = 0xFFFFFFFF
        with self._write_lock:
            if self._closed or self._handle is None:
                raise VivariumConnectionError("Pipe is closed")
            offset = 0
            total = len(data)
            while offset < total:
                chunk = data[offset:]
                raw = ctypes.create_string_buffer(chunk, len(chunk))
                ov = _Overlapped()
                ov.hEvent = self._write_ev
                self._k32.ResetEvent(self._write_ev)
                written = ctypes.c_uint32(0)
                ok = self._k32.WriteFile(
                    self._handle, raw, len(chunk), ctypes.byref(written), ctypes.byref(ov)
                )
                if not ok:
                    err = self._k32.GetLastError()
                    if err != ERROR_IO_PENDING:
                        raise VivariumConnectionError(f"Named Pipe WriteFile failed ({err})")
                    handles = (ctypes.c_void_p * 2)(self._write_ev, self._cancel_ev)
                    wait = self._k32.WaitForMultipleObjects(2, handles, False, INFINITE)
                    if wait == WAIT_OBJECT_0 + 1 or self._closed:
                        self._k32.CancelIoEx(self._handle, ctypes.byref(ov))
                        self._k32.GetOverlappedResult(
                            self._handle, ctypes.byref(ov), ctypes.byref(written), True
                        )
                        raise VivariumConnectionError("Pipe closed while writing")
                    if not self._k32.GetOverlappedResult(
                        self._handle, ctypes.byref(ov), ctypes.byref(written), False
                    ):
                        raise VivariumConnectionError(
                            f"Named Pipe write failed ({self._k32.GetLastError()})"
                        )
                offset += written.value

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        self._k32.SetEvent(self._cancel_ev)
        if self._handle is not None:
            self._k32.CancelIoEx(self._handle, None)
            self._k32.CloseHandle(self._handle)
            self._handle = None
        self._k32.CloseHandle(self._cancel_ev)
        self._k32.CloseHandle(self._read_ev)
        self._k32.CloseHandle(self._write_ev)


class _UnixSocketTransport:
    _sock: socket.socket
    _write_lock: threading.Lock
    _closed: bool

    def __init__(self, endpoint: str) -> None:
        if not hasattr(socket, "AF_UNIX"):
            raise VivariumConnectionError("AF_UNIX not supported on this platform")
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.connect(endpoint)
        self._sock = sock
        self._write_lock = threading.Lock()
        self._closed = False

    def read_some(self, max_bytes: int = 65536) -> bytes:
        try:
            return self._sock.recv(max_bytes)
        except OSError:
            return b""

    def write_all(self, data: bytes) -> None:
        with self._write_lock:
            if self._closed:
                raise VivariumConnectionError("Socket is closed")
            self._sock.sendall(data)

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        try:
            self._sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self._sock.close()


def _open_transport(endpoint: str) -> _WinOverlappedPipe | _UnixSocketTransport:
    if sys.platform == "win32":
        return _WinOverlappedPipe(endpoint)
    return _UnixSocketTransport(endpoint)


def _read_lsp_frame(transport: _WinOverlappedPipe | _UnixSocketTransport, buf: bytearray) -> bytes | None:
    while True:
        sep = buf.find(b"\r\n\r\n")
        if sep != -1:
            header_bytes = bytes(buf[:sep])
            del buf[: sep + 4]
            length = -1
            for line in header_bytes.decode("ascii").split("\r\n"):
                if ":" in line:
                    k, v = line.split(":", 1)
                    if k.strip().lower() == "content-length":
                        length = int(v.strip())
            if length < 0:
                raise VivariumConnectionError("Missing Content-Length header")
            while len(buf) < length:
                chunk = transport.read_some(max(65536, length - len(buf)))
                if not chunk:
                    return None
                buf.extend(chunk)
            body = bytes(buf[:length])
            del buf[:length]
            return body
        chunk = transport.read_some(65536)
        if not chunk:
            return None
        buf.extend(chunk)


class _PendingCall:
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
    ) -> None:
        self.endpoint = endpoint
        self.package_name = package_name
        self._transport = _open_transport(endpoint)
        self._lock = threading.Lock()
        self._next_id = 1
        self._pending: dict[int, _PendingCall] = {}
        self._event_listeners: list[EventCallback] = []
        self._event_queue: queue.Queue[tuple[str, Any]] = queue.Queue()
        self._closed = False
        self._tx_active = False
        self._tx_interactive = False
        self._batch_commands: list[dict[str, Any]] = []
        self._batch_label = ""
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
        body = json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
        frame = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body
        self._transport.write_all(frame)

    def _read_loop(self) -> None:
        buf = bytearray()
        try:
            while not self._closed:
                raw = _read_lsp_frame(self._transport, buf)
                if raw is None:
                    break
                msg = json.loads(raw.decode("utf-8"))
                method = msg.get("method")
                if method == "$/progress":
                    params = msg.get("params") or {}
                    req_id = params.get("id")
                    with self._lock:
                        pending = self._pending.get(req_id) if isinstance(req_id, int) else None
                    if pending is not None and pending.on_progress is not None:
                        pending.on_progress(
                            float(params.get("progress", 0.0)),
                            str(params.get("message", "")),
                        )
                    continue
                if method == "rpc.event":
                    params = msg.get("params") or {}
                    topic = str(params.get("topic", ""))
                    payload = params.get("payload")
                    self._event_queue.put((topic, payload))
                    with self._lock:
                        listeners = list(self._event_listeners)
                    for cb in listeners:
                        cb(topic, payload)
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
                        if code == -32002 and pending.error_decoder is not None and data is not None:
                            pending.fut.set_exception(pending.error_decoder(em, data))
                        else:
                            pending.fut.set_exception(raise_for_rpc_error(code, em, data))
                    else:
                        pending.fut.set_result(msg.get("result"))
        except Exception as exc:  # noqa: BLE001
            self._fail_all(VivariumConnectionError(str(exc)))
        finally:
            self._fail_all(VivariumConnectionError("Connection closed"))

    def _fail_all(self, exc: Exception) -> None:
        with self._lock:
            items = list(self._pending.values())
            self._pending.clear()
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
        if self._closed:
            raise VivariumConnectionError("Connection is closed")
        fut: concurrent.futures.Future[Any] = concurrent.futures.Future()
        with self._lock:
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
        req_id, fut = self.submit_raw(
            method,
            params,
            on_progress=on_progress,
            error_decoder=error_decoder,
        )
        try:
            return fut.result(timeout=timeout)
        except concurrent.futures.TimeoutError:
            self.send_cancel(req_id)
            raise

    def invoke_command(
        self,
        method: str,
        params: dict[str, Any],
        *,
        timeout: float | None = None,
        on_progress: ProgressCallback | None = None,
        error_decoder: Callable[[str, Any], Exception] | None = None,
    ) -> Any:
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
        if self._tx_active:
            raise VivariumTransactionError(-32004, "Nested transactions are not allowed")
        self._tx_active = True
        self._tx_interactive = interactive
        self._batch_label = label
        self._batch_commands = []
        if interactive:
            try:
                self.call_raw("rpc.tx.begin", {"label": label})
            except Exception:
                self._tx_active = False
                raise

    def end_tx(self, *, commit: bool) -> Any:
        if not self._tx_active:
            return None
        interactive = self._tx_interactive
        label = self._batch_label
        cmds = self._batch_commands
        self._tx_active = False
        self._tx_interactive = False
        self._batch_label = ""
        self._batch_commands = []
        if interactive:
            if commit:
                return self.call_raw("rpc.tx.commit", {})
            return self.call_raw("rpc.tx.rollback", {})
        if commit and cmds:
            return self.call_raw("rpc.batch_transaction", {"label": label, "commands": cmds})
        return None

    def alloc_blob(self, byte_length: int, *, read_only: bool = False) -> SharedBlob:
        raw = self.call_raw(
            "rpc.shm.alloc",
            {"kind": "blob", "byteLength": int(byte_length), "readOnly": read_only},
        )
        return SharedBlob(BlobRef.from_wire(raw), release_fn=self._auto_release_shm)

    def alloc_tensor(
        self,
        shape: list[int] | tuple[int, ...],
        dtype: str = "f32",
        *,
        read_only: bool = False,
    ) -> SharedTensor:
        raw = self.call_raw(
            "rpc.shm.alloc",
            {
                "kind": "tensor",
                "dtype": dtype,
                "shape": [int(d) for d in shape],
                "readOnly": read_only,
            },
        )
        return SharedTensor(TensorRef.from_wire(raw), release_fn=self._auto_release_shm)

    def open_blob(self, ref: BlobRef, *, release: bool | None = None) -> SharedBlob:
        should_release = ref.session_owned if release is None else release
        return SharedBlob(ref, release_fn=self._auto_release_shm if should_release else None)

    def open_tensor(self, ref: TensorRef, *, release: bool | None = None) -> SharedTensor:
        should_release = ref.blob.session_owned if release is None else release
        return SharedTensor(ref, release_fn=self._auto_release_shm if should_release else None)

    def _auto_release_shm(self, lease_id: str) -> bool:
        try:
            return self.release_shm(lease_id)
        except (OSError, VivariumConnectionError, VivariumSharedMemoryError, RuntimeError):
            return False

    def release_shm(self, lease_id: str) -> bool:
        raw = self.call_raw("rpc.shm.release", {"leaseId": lease_id})
        return bool(raw.get("released", False)) if isinstance(raw, dict) else False

    def add_event_listener(self, cb: EventCallback) -> None:
        with self._lock:
            self._event_listeners.append(cb)

    def poll_event(self, timeout: float | None = 0.0) -> tuple[str, Any] | None:
        try:
            if timeout is None:
                return self._event_queue.get()
            if timeout <= 0:
                return self._event_queue.get_nowait()
            return self._event_queue.get(timeout=timeout)
        except queue.Empty:
            return None

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        self._transport.close()
        self._fail_all(VivariumConnectionError("Connection closed"))


class TransactionContext:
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
