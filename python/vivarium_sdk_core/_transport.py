"""LSP-framed (Content-Length) synchronous JSON-RPC 2.0 transport with push-event queuing."""

from __future__ import annotations

import collections
import contextlib
import io
import json
import os
import socket
import sys
import threading
import time
from collections.abc import Callable
from dataclasses import dataclass
from typing import Any, BinaryIO, TextIO

from ._errors import VivariumCancelledError, VivariumError, raise_for_rpc_error

if sys.platform == "win32":
    import ctypes
    import msvcrt

    _ERROR_BROKEN_PIPE = 109
    _ERROR_FILE_NOT_FOUND = 2
    _GENERIC_READ = 0x80000000
    _GENERIC_WRITE = 0x40000000
    _OPEN_EXISTING = 3
    _INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value
    _KERNEL32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _KERNEL32.CreateFileW.argtypes = [
        ctypes.c_wchar_p,
        ctypes.c_ulong,
        ctypes.c_ulong,
        ctypes.c_void_p,
        ctypes.c_ulong,
        ctypes.c_ulong,
        ctypes.c_void_p,
    ]
    _KERNEL32.CreateFileW.restype = ctypes.c_void_p
    _KERNEL32.CloseHandle.argtypes = [ctypes.c_void_p]
    _KERNEL32.CloseHandle.restype = ctypes.c_int
    _KERNEL32.PeekNamedPipe.argtypes = [
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.c_ulong,
        ctypes.POINTER(ctypes.c_ulong),
        ctypes.POINTER(ctypes.c_ulong),
        ctypes.POINTER(ctypes.c_ulong),
    ]
    _KERNEL32.PeekNamedPipe.restype = ctypes.c_int
    _KERNEL32.WaitNamedPipeW.argtypes = [ctypes.c_wchar_p, ctypes.c_ulong]
    _KERNEL32.WaitNamedPipeW.restype = ctypes.c_int
else:
    import select

_READ_CHUNK_SIZE = 65536
_WIN_PIPE_POLL_INTERVAL = 0.005
_WIN_PIPE_BUSY_TIMEOUT = 5.0
_ERROR_PIPE_BUSY = 231


def _open_windows_named_pipe(endpoint: str) -> io.RawIOBase | BinaryIO:
    """Opens a Windows Named Pipe, retrying briefly on transient ERROR_PIPE_BUSY."""
    deadline = time.monotonic() + _WIN_PIPE_BUSY_TIMEOUT
    if sys.platform == "win32":
        while True:
            ctypes.set_last_error(0)
            handle = _KERNEL32.CreateFileW(
                endpoint,
                _GENERIC_READ | _GENERIC_WRITE,
                0,
                None,
                _OPEN_EXISTING,
                0,
                None,
            )
            if handle is not None and handle != _INVALID_HANDLE_VALUE:
                try:
                    fd = msvcrt.open_osfhandle(int(handle), os.O_RDWR | os.O_BINARY)
                except OSError:
                    _KERNEL32.CloseHandle(ctypes.c_void_p(handle))
                    raise
                return os.fdopen(fd, "r+b", buffering=0)

            err = ctypes.get_last_error()
            now = time.monotonic()
            if err == _ERROR_PIPE_BUSY and now < deadline:
                wait_ms = max(1, min(50, int((deadline - now) * 1000)))
                if _KERNEL32.WaitNamedPipeW(endpoint, wait_ms) == 0:
                    time.sleep(0.001)
                continue
            if err == _ERROR_FILE_NOT_FOUND:
                raise FileNotFoundError(2, "No such file or directory", endpoint)
            raise ctypes.WinError(err)

    while True:
        try:
            return open(endpoint, "r+b", buffering=0)
        except OSError as exc:
            now = time.monotonic()
            if getattr(exc, "winerror", None) != _ERROR_PIPE_BUSY or now >= deadline:
                raise
            time.sleep(_WIN_PIPE_POLL_INTERVAL)


@dataclass(frozen=True, slots=True)
class VivariumEventMessage:
    """Represents a server-pushed event notification received from the host."""

    topic: str
    payload: Any


class SyncRpcTransport:
    """Thread-safe synchronous JSON-RPC 2.0 client over Named Pipes, Unix sockets, or stdio."""

    def __init__(
        self,
        reader: io.RawIOBase | BinaryIO,
        writer: io.RawIOBase | BinaryIO,
        *,
        owned_socket: socket.socket | None = None,
        close_streams: bool = True,
        redirected_stdout: TextIO | None = None,
    ) -> None:
        self._reader = reader
        self._writer = writer
        self._socket = owned_socket
        self._close_streams = close_streams
        self._orig_stdout = redirected_stdout
        self._rx_buf = bytearray()
        self._rx_pos = 0
        self._pending_content_length: int | None = None
        self._write_lock = threading.Lock()
        self._read_lock = threading.Lock()
        self._reader_thread_id: int | None = None
        self._events_lock = threading.Lock()
        self._next_id = 1
        self._closed = False
        self._events: collections.deque[VivariumEventMessage] = collections.deque()
        self._listeners: list[Callable[[VivariumEventMessage], None]] = []
        self.host_info: dict[str, Any] = {}

    @classmethod
    def connect_endpoint(
        cls,
        endpoint: str,
        token: str,
        *,
        client_name: str = "python-sdk",
    ) -> SyncRpcTransport:
        """Connects to a Windows Named Pipe or Unix Domain Socket and performs handshake auth."""
        if os.name == "nt" or endpoint.startswith("\\\\.\\pipe\\"):
            pipe_handle = _open_windows_named_pipe(endpoint)
            transport = cls(pipe_handle, pipe_handle, close_streams=True)
        else:
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            sock.connect(endpoint)
            reader = sock.makefile("rb", buffering=0)
            writer = sock.makefile("wb", buffering=0)
            transport = cls(reader, writer, owned_socket=sock, close_streams=True)

        try:
            info = transport.call(
                "rpc.handshake",
                {
                    "protocolVersion": "1.0",
                    "token": token,
                    "clientName": client_name,
                    "clientPid": os.getpid(),
                },
            )
            if isinstance(info, dict):
                transport.host_info = info
        except Exception:
            transport.close()
            raise

        return transport

    @classmethod
    def connect_stdio(
        cls,
        token: str | None = None,
        *,
        reader: io.RawIOBase | BinaryIO | None = None,
        writer: io.RawIOBase | BinaryIO | None = None,
        client_name: str = "python-stdio",
        redirect_stdout_to_stderr: bool = True,
    ) -> SyncRpcTransport:
        """Wraps standard input/output (or custom binary streams) as a Vivarium RPC transport."""
        if reader is not None:
            in_stream: io.RawIOBase | BinaryIO = reader
        else:
            stdin_buf = sys.stdin.buffer
            in_stream = getattr(stdin_buf, "raw", stdin_buf)

        redirected_stdout: TextIO | None = None
        if writer is not None:
            out_stream: io.RawIOBase | BinaryIO = writer
        else:
            orig_stdout = sys.stdout
            out_stream = orig_stdout.buffer
            if redirect_stdout_to_stderr:
                sys.stdout = sys.stderr
                redirected_stdout = orig_stdout

        transport = cls(
            in_stream,
            out_stream,
            close_streams=False,
            redirected_stdout=redirected_stdout,
        )
        if token is not None:
            try:
                info = transport.call(
                    "rpc.handshake",
                    {
                        "protocolVersion": "1.0",
                        "token": token,
                        "clientName": client_name,
                        "clientPid": os.getpid(),
                    },
                )
                if isinstance(info, dict):
                    transport.host_info = info
            except Exception:
                transport.close()
                raise
        return transport

    def add_event_listener(self, callback: Callable[[VivariumEventMessage], None]) -> None:
        """Registers a callback invoked synchronously whenever a host push event is received."""
        with self._events_lock:
            self._listeners.append(callback)

    def call(
        self,
        method: str,
        params: dict[str, Any] | None = None,
        *,
        timeout: float | None = None,
        cancel_event: threading.Event | None = None,
        on_request_id: Callable[[int], None] | None = None,
    ) -> Any:
        """Sends a JSON-RPC 2.0 request and blocks until the matching response arrives.

        Supports optional ``timeout`` (seconds), cross-thread ``cancel_event``, and an
        ``on_request_id`` hook fired before blocking for the response.
        """
        if cancel_event is not None and cancel_event.is_set():
            raise VivariumCancelledError(
                -32003,
                f"Request '{method}' was cancelled before dispatch.",
            )

        tid = threading.get_ident()
        if self._reader_thread_id == tid:
            raise VivariumError(
                "Re-entrant RPC call from an event listener or request hook on the "
                "active reader thread is not permitted."
            )

        with self._read_lock:
            self._reader_thread_id = tid
            try:
                with self._write_lock:
                    self._ensure_open()
                    req_id = self._next_id
                    self._next_id += 1
                    request_obj: dict[str, Any] = {
                        "jsonrpc": "2.0",
                        "id": req_id,
                        "method": method,
                        "params": params if params is not None else {},
                    }
                    self._write_message(request_obj)

                if on_request_id is not None:
                    on_request_id(req_id)

                if timeout is None and cancel_event is None:
                    while True:
                        msg = self._read_message()
                        if "id" not in msg:
                            self._handle_notification(msg)
                            continue
                        return self._unwrap_response(msg, req_id)

                prev_timeout = self._socket.gettimeout() if self._socket is not None else None
                deadline = None if timeout is None else (time.monotonic() + timeout)
                cancel_sent = False
                timed_out = False
                grace_deadline: float | None = None
                try:
                    while True:
                        now = time.monotonic()
                        if not cancel_sent:
                            ext_cancelled = cancel_event is not None and cancel_event.is_set()
                            dl_expired = deadline is not None and now >= deadline
                            if ext_cancelled or dl_expired:
                                timed_out = dl_expired and not ext_cancelled
                                with contextlib.suppress(OSError, VivariumError):
                                    self.send_cancel(req_id)
                                cancel_sent = True
                                grace_deadline = time.monotonic() + 1.0

                        if cancel_sent:
                            step_deadline = grace_deadline
                        else:
                            step_deadline = deadline
                            if cancel_event is not None:
                                poll_dl = time.monotonic() + 0.02
                                step_deadline = (
                                    poll_dl
                                    if step_deadline is None
                                    else min(step_deadline, poll_dl)
                                )

                        try:
                            msg = self._read_message(deadline=step_deadline)
                        except TimeoutError:
                            if cancel_sent:
                                self.close()
                                if timed_out:
                                    raise TimeoutError(
                                        f"RPC call '{method}' timed out after {timeout}s."
                                    ) from None
                                raise VivariumCancelledError(
                                    -32003,
                                    f"Request '{method}' was cancelled.",
                                ) from None
                            continue

                        if "id" not in msg:
                            self._handle_notification(msg)
                            continue

                        return self._unwrap_response(
                            msg,
                            req_id,
                            timeout_message=(
                                f"RPC call '{method}' timed out after {timeout}s."
                                if timed_out
                                else None
                            ),
                        )
                finally:
                    if self._socket is not None:
                        with contextlib.suppress(OSError):
                            self._socket.settimeout(prev_timeout)
            finally:
                self._reader_thread_id = None

    def notify(self, method: str, params: dict[str, Any] | None = None) -> None:
        """Sends a one-way JSON-RPC 2.0 notification without waiting for a response."""
        with self._write_lock:
            self._ensure_open()
            msg: dict[str, Any] = {
                "jsonrpc": "2.0",
                "method": method,
                "params": params if params is not None else {},
            }
            self._write_message(msg)

    def send_cancel(self, request_id: int) -> None:
        """Sends an LSP-compatible ``$/cancelRequest`` notification for ``request_id``."""
        self.notify("$/cancelRequest", {"id": request_id})

    def drain_events(self, topic: str | None = None) -> list[VivariumEventMessage]:
        """Returns and removes queued host events (optionally filtered by ``topic``)."""
        with self._events_lock:
            if topic is None:
                items = list(self._events)
                self._events.clear()
                return items

            matched: list[VivariumEventMessage] = []
            remaining: collections.deque[VivariumEventMessage] = collections.deque()
            while self._events:
                ev = self._events.popleft()
                if ev.topic == topic:
                    matched.append(ev)
                else:
                    remaining.append(ev)
            self._events = remaining
            return matched

    def wait_for_event(
        self,
        topic: str | None = None,
        *,
        timeout: float | None = 5.0,
        cancel_event: threading.Event | None = None,
    ) -> VivariumEventMessage:
        """Blocks until a matching host event arrives or ``timeout`` seconds elapse."""
        if cancel_event is not None and cancel_event.is_set():
            raise VivariumCancelledError(
                -32003,
                f"Waiting for event '{topic or '*'}' was cancelled.",
            )

        tid = threading.get_ident()
        if self._reader_thread_id == tid:
            raise VivariumError(
                "Re-entrant wait_for_event() call from an event listener or request hook "
                "on the active reader thread is not permitted."
            )

        with self._read_lock:
            self._reader_thread_id = tid
            try:
                with self._write_lock:
                    self._ensure_open()
                existing = self._pop_first_matching_event(topic)
                if existing is not None:
                    return existing

                deadline = None if timeout is None else (time.monotonic() + timeout)
                prev_timeout = self._socket.gettimeout() if self._socket is not None else None
                try:
                    while True:
                        if cancel_event is not None and cancel_event.is_set():
                            raise VivariumCancelledError(
                                -32003,
                                f"Waiting for event '{topic or '*'}' was cancelled.",
                            )

                        step_deadline = deadline
                        if cancel_event is not None:
                            poll_dl = time.monotonic() + 0.02
                            step_deadline = (
                                poll_dl if step_deadline is None else min(step_deadline, poll_dl)
                            )

                        try:
                            msg = self._read_message(deadline=step_deadline)
                        except TimeoutError as exc:
                            if cancel_event is not None and cancel_event.is_set():
                                raise VivariumCancelledError(
                                    -32003,
                                    f"Waiting for event '{topic or '*'}' was cancelled.",
                                ) from None
                            if deadline is not None and time.monotonic() >= deadline:
                                raise TimeoutError(
                                    f"Timed out waiting for event '{topic or '*'}'."
                                ) from exc
                            if cancel_event is not None:
                                continue
                            raise TimeoutError(
                                f"Timed out waiting for event '{topic or '*'}'."
                            ) from exc

                        if "id" in msg:
                            raise VivariumError(
                                f"Received unexpected JSON-RPC response frame "
                                f"(id={msg.get('id')!r}) while waiting for an event."
                            )

                        self._handle_notification(msg)
                        found = self._pop_first_matching_event(topic)
                        if found is not None:
                            return found
                finally:
                    if self._socket is not None:
                        with contextlib.suppress(OSError):
                            self._socket.settimeout(prev_timeout)
            finally:
                self._reader_thread_id = None

    def close(self) -> None:
        """Closes underlying streams and sockets."""
        with self._write_lock:
            if self._closed:
                return
            self._closed = True

            if self._orig_stdout is not None:
                sys.stdout = self._orig_stdout
                self._orig_stdout = None

            if self._close_streams:
                with contextlib.suppress(OSError):
                    self._writer.close()
                if self._reader is not self._writer:
                    with contextlib.suppress(OSError):
                        self._reader.close()

            if self._socket is not None:
                with contextlib.suppress(OSError):
                    self._socket.close()

    def _unwrap_response(
        self,
        msg: dict[str, Any],
        req_id: int,
        *,
        timeout_message: str | None = None,
    ) -> Any:
        if msg.get("id") != req_id:
            raise VivariumError(
                f"Mismatched JSON-RPC response id (expected {req_id}, got {msg.get('id')})."
            )

        if "error" in msg and msg["error"] is not None:
            err = msg["error"]
            code = int(err.get("code", -32603))
            if timeout_message is not None and code == -32003:
                raise TimeoutError(timeout_message)
            message = str(err.get("message", "Unknown RPC error"))
            raise_for_rpc_error(code, message)

        return msg.get("result")

    def _pop_first_matching_event(self, topic: str | None) -> VivariumEventMessage | None:
        with self._events_lock:
            if not self._events:
                return None
            if topic is None:
                return self._events.popleft()

            for idx, ev in enumerate(self._events):
                if ev.topic == topic:
                    del self._events[idx]
                    return ev
            return None

    def _handle_notification(self, msg: dict[str, Any]) -> None:
        if msg.get("method") == "rpc.event":
            params = msg.get("params")
            if isinstance(params, dict):
                ev = VivariumEventMessage(
                    topic=str(params.get("topic", "")),
                    payload=params.get("payload"),
                )
                with self._events_lock:
                    self._events.append(ev)
                    listeners = list(self._listeners)
                for listener in listeners:
                    listener(ev)

    def _ensure_open(self) -> None:
        if self._closed:
            raise VivariumError("Vivarium RPC transport is already closed.")

    def _write_message(self, payload_obj: dict[str, Any]) -> None:
        body = json.dumps(payload_obj, separators=(",", ":")).encode("utf-8")
        header = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii")
        frame = header + body
        view = memoryview(frame)
        offset = 0
        total = len(frame)
        while offset < total:
            written = self._writer.write(view[offset:])
            if written is None:
                raise BlockingIOError("Non-blocking RPC stream could not complete write.")
            if written <= 0:
                raise OSError("RPC transport stream returned zero bytes on write.")
            offset += written
        self._writer.flush()

    def _read_message(self, *, deadline: float | None = None) -> dict[str, Any]:
        if self._pending_content_length is None:
            content_length = self._read_content_length(deadline=deadline)
            self._pending_content_length = content_length
        else:
            content_length = self._pending_content_length

        raw_body = self._read_exact(content_length, deadline=deadline)
        self._pending_content_length = None
        parsed = json.loads(raw_body.decode("utf-8"))
        if not isinstance(parsed, dict):
            raise VivariumError("Malformed JSON-RPC frame (expected JSON object).")
        return parsed

    def _read_content_length(self, *, deadline: float | None = None) -> int:
        while True:
            crlf_end = self._rx_buf.find(b"\r\n\r\n", self._rx_pos)
            lf_end = self._rx_buf.find(b"\n\n", self._rx_pos)
            if crlf_end >= 0 and (lf_end < 0 or crlf_end < lf_end):
                header_block = bytes(self._rx_buf[self._rx_pos : crlf_end])
                next_pos = crlf_end + 4
            elif lf_end >= 0:
                header_block = bytes(self._rx_buf[self._rx_pos : lf_end])
                next_pos = lf_end + 2
            else:
                if (len(self._rx_buf) - self._rx_pos) > 16384:
                    raise VivariumError("RPC header block exceeded 16384 bytes.")
                got_data = self._fill_buffer(deadline=deadline)
                if not got_data:
                    if self._rx_pos == len(self._rx_buf):
                        raise EOFError("Vivarium host closed the RPC connection.")
                    raise EOFError("Unexpected EOF while reading frame header.")
                continue

            self._rx_pos = next_pos
            self._compact_rx_buf()
            content_length = -1
            for raw_line in header_block.split(b"\n"):
                line = raw_line[:-1] if raw_line.endswith(b"\r") else raw_line
                if len(line) > 4096:
                    raise VivariumError("RPC header line exceeded 4096 bytes.")
                if line.lower().startswith(b"content-length:"):
                    content_length = int(line.split(b":", 1)[1].strip())

            if content_length < 0:
                raise EOFError("Vivarium host closed the RPC connection.")
            return content_length

    def _read_exact(self, size: int, *, deadline: float | None = None) -> bytes:
        while (len(self._rx_buf) - self._rx_pos) < size:
            got_data = self._fill_buffer(deadline=deadline)
            if not got_data:
                raise EOFError("Unexpected EOF while reading frame payload.")
        data = bytes(self._rx_buf[self._rx_pos : self._rx_pos + size])
        self._rx_pos += size
        self._compact_rx_buf()
        return data

    def _compact_rx_buf(self) -> None:
        if self._rx_pos == len(self._rx_buf):
            self._rx_buf.clear()
            self._rx_pos = 0
        elif self._rx_pos >= _READ_CHUNK_SIZE:
            del self._rx_buf[: self._rx_pos]
            self._rx_pos = 0

    def _fill_buffer(self, *, deadline: float | None = None) -> bool:
        if self._socket is not None:
            if deadline is not None:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError("Timed out waiting for socket data.")
                self._socket.settimeout(remaining)
            chunk = self._socket.recv(_READ_CHUNK_SIZE)
            if not chunk:
                return False
            self._rx_buf.extend(chunk)
            return True

        if deadline is not None:
            fd = self._try_get_fileno()
            if fd is not None:
                return self._fill_buffer_fd_with_deadline(fd, deadline)

        chunk = self._read_once(_READ_CHUNK_SIZE)
        if not chunk:
            return False
        self._rx_buf.extend(chunk)
        return True

    def _fill_buffer_fd_with_deadline(self, fd: int, deadline: float) -> bool:
        if sys.platform == "win32":
            handle = msvcrt.get_osfhandle(fd)
            avail = ctypes.c_ulong(0)
            while True:
                ok = _KERNEL32.PeekNamedPipe(
                    ctypes.c_void_p(handle),
                    None,
                    0,
                    None,
                    ctypes.byref(avail),
                    None,
                )
                if ok == 0:
                    err = ctypes.get_last_error()
                    if err == _ERROR_BROKEN_PIPE:
                        return False
                    chunk = self._read_once(_READ_CHUNK_SIZE)
                    if not chunk:
                        return False
                    self._rx_buf.extend(chunk)
                    return True

                if avail.value > 0:
                    chunk = self._read_once(min(int(avail.value), _READ_CHUNK_SIZE))
                    if not chunk:
                        return False
                    self._rx_buf.extend(chunk)
                    return True

                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError("Timed out waiting for pipe data.")
                time.sleep(min(_WIN_PIPE_POLL_INTERVAL, remaining))
        else:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("Timed out waiting for stream data.")
            readable, _, _ = select.select([fd], [], [], remaining)
            if not readable:
                raise TimeoutError("Timed out waiting for stream data.")
            chunk = self._read_once(_READ_CHUNK_SIZE)
            if not chunk:
                return False
            self._rx_buf.extend(chunk)
            return True

    def _try_get_fileno(self) -> int | None:
        fileno_fn = getattr(self._reader, "fileno", None)
        if not callable(fileno_fn):
            return None
        try:
            fd = fileno_fn()
        except (OSError, io.UnsupportedOperation, ValueError):
            return None
        return fd if isinstance(fd, int) else None

    def _read_once(self, max_bytes: int) -> bytes:
        read1 = getattr(self._reader, "read1", None)
        data = read1(max_bytes) if callable(read1) else self._reader.read(max_bytes)
        return bytes(data) if data else b""
