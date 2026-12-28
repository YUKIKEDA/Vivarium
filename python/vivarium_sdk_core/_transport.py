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

from ._errors import VivariumError, raise_for_rpc_error

if sys.platform == "win32":
    import ctypes
    import msvcrt

    _ERROR_BROKEN_PIPE = 109
    _KERNEL32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _KERNEL32.PeekNamedPipe.argtypes = [
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.c_ulong,
        ctypes.POINTER(ctypes.c_ulong),
        ctypes.POINTER(ctypes.c_ulong),
        ctypes.POINTER(ctypes.c_ulong),
    ]
    _KERNEL32.PeekNamedPipe.restype = ctypes.c_int
else:
    import select

_READ_CHUNK_SIZE = 65536
_WIN_PIPE_POLL_INTERVAL = 0.005
_WIN_PIPE_BUSY_TIMEOUT = 2.0
_ERROR_PIPE_BUSY = 231


def _open_windows_named_pipe(endpoint: str) -> io.RawIOBase | BinaryIO:
    """Opens a Windows Named Pipe, retrying briefly on transient ERROR_PIPE_BUSY."""
    deadline = time.monotonic() + _WIN_PIPE_BUSY_TIMEOUT
    while True:
        try:
            return open(endpoint, "r+b", buffering=0)
        except OSError as exc:
            if getattr(exc, "winerror", None) != _ERROR_PIPE_BUSY or time.monotonic() >= deadline:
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
        self._lock = threading.RLock()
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
        with self._lock:
            self._listeners.append(callback)

    def call(self, method: str, params: dict[str, Any] | None = None) -> Any:
        """Sends a JSON-RPC 2.0 request and blocks until the matching response arrives."""
        with self._lock:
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

            while True:
                msg = self._read_message()
                if "id" not in msg:
                    self._handle_notification(msg)
                    continue

                if msg.get("id") != req_id:
                    raise VivariumError(
                        f"Mismatched JSON-RPC response id (expected {req_id}, got {msg.get('id')})."
                    )

                if "error" in msg and msg["error"] is not None:
                    err = msg["error"]
                    code = int(err.get("code", -32603))
                    message = str(err.get("message", "Unknown RPC error"))
                    raise_for_rpc_error(code, message)

                return msg.get("result")

    def notify(self, method: str, params: dict[str, Any] | None = None) -> None:
        """Sends a one-way JSON-RPC 2.0 notification without waiting for a response."""
        with self._lock:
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
        with self._lock:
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
    ) -> VivariumEventMessage:
        """Blocks until a matching host event arrives or ``timeout`` seconds elapse."""
        with self._lock:
            self._ensure_open()
            existing = self._pop_first_matching_event(topic)
            if existing is not None:
                return existing

            deadline = None if timeout is None else (time.monotonic() + timeout)
            prev_timeout = self._socket.gettimeout() if self._socket is not None else None
            try:
                while True:
                    try:
                        msg = self._read_message(deadline=deadline)
                    except TimeoutError as exc:
                        raise TimeoutError(
                            f"Timed out waiting for event '{topic or '*'}'."
                        ) from exc

                    if "id" not in msg:
                        self._handle_notification(msg)
                        found = self._pop_first_matching_event(topic)
                        if found is not None:
                            return found
            finally:
                if self._socket is not None:
                    self._socket.settimeout(prev_timeout)

    def close(self) -> None:
        """Closes underlying streams and sockets."""
        with self._lock:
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

    def _pop_first_matching_event(self, topic: str | None) -> VivariumEventMessage | None:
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
                self._events.append(ev)
                for listener in list(self._listeners):
                    listener(ev)

    def _ensure_open(self) -> None:
        if self._closed:
            raise VivariumError("Vivarium RPC transport is already closed.")

    def _write_message(self, payload_obj: dict[str, Any]) -> None:
        body = json.dumps(payload_obj, separators=(",", ":")).encode("utf-8")
        header = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii")
        self._writer.write(header + body)
        self._writer.flush()

    def _read_message(self, *, deadline: float | None = None) -> dict[str, Any]:
        content_length = -1
        while True:
            line = self._read_header_line(deadline=deadline)
            if not line:
                break
            lower = line.lower()
            if lower.startswith(b"content-length:"):
                content_length = int(line.split(b":", 1)[1].strip())

        if content_length < 0:
            raise EOFError("Vivarium host closed the RPC connection.")

        raw_body = self._read_exact(content_length, deadline=deadline)
        parsed = json.loads(raw_body.decode("utf-8"))
        if not isinstance(parsed, dict):
            raise VivariumError("Malformed JSON-RPC frame (expected JSON object).")
        return parsed

    def _read_header_line(self, *, deadline: float | None = None) -> bytes:
        while True:
            nl_idx = self._rx_buf.find(b"\n")
            if nl_idx >= 0:
                if nl_idx > 4096:
                    raise VivariumError("RPC header line exceeded 4096 bytes.")
                raw_line = bytes(self._rx_buf[:nl_idx])
                del self._rx_buf[: nl_idx + 1]
                if raw_line.endswith(b"\r"):
                    raw_line = raw_line[:-1]
                return raw_line

            if len(self._rx_buf) > 4096:
                raise VivariumError("RPC header line exceeded 4096 bytes.")

            got_data = self._fill_buffer(deadline=deadline)
            if not got_data:
                if not self._rx_buf:
                    return b""
                raise EOFError("Unexpected EOF while reading frame header.")

    def _read_exact(self, size: int, *, deadline: float | None = None) -> bytes:
        while len(self._rx_buf) < size:
            got_data = self._fill_buffer(deadline=deadline)
            if not got_data:
                raise EOFError("Unexpected EOF while reading frame payload.")
        data = bytes(self._rx_buf[:size])
        del self._rx_buf[:size]
        return data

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
