"""Unit and regression tests for the generated Python guest runtime templates."""

from __future__ import annotations

import concurrent.futures
import ctypes
import gc
import json
import sys
import threading
import weakref
from pathlib import Path
from typing import Any, cast

import numpy as np
import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent / "generated" / "python"))

from e2e_app import _runtime, _shm
from e2e_app._errors import VivariumConnectionError, VivariumSharedMemoryError


class _FakeTransport:
    """In-memory byte transport feeding pre-queued chunks to ``_read_lsp_frame``."""

    def __init__(self, payload: bytes) -> None:
        """Initializes the transport with a single byte payload.

        Args:
            payload: Raw bytes returned on successive ``read_some`` calls.
        """
        self._payload = payload
        self._pos = 0
        self.sent: list[bytes] = []

    def read_some(self, max_bytes: int = 65536) -> bytes:
        """Returns up to ``max_bytes`` from the queued payload.

        Args:
            max_bytes: Maximum chunk length requested by the caller.

        Returns:
            Next slice of bytes, or ``b""`` once exhausted.
        """
        if self._pos >= len(self._payload):
            return b""
        end = min(self._pos + max_bytes, len(self._payload))
        chunk = self._payload[self._pos : end]
        self._pos = end
        return chunk

    def write_all(self, data: bytes) -> None:
        """Records outgoing bytes written to this fake transport.

        Args:
            data: Framed payload bytes.
        """
        self.sent.append(data)

    def close(self) -> None:
        """No-op close hook matching the real transport interface."""
        return


def _make_frame(obj: dict[str, Any]) -> bytes:
    """Encodes a JSON dictionary as an LSP Content-Length frame.

    Args:
        obj: JSON-serializable payload dictionary.

    Returns:
        UTF-8 LSP-framed bytes.
    """
    body = json.dumps(obj).encode("utf-8")
    return f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body


def test_zero_byte_blob_and_empty_tensor(tmp_path: Path) -> None:
    """Ensures 0-byte BlobRef and 0-extent SharedTensor avoid empty-file mmap errors."""
    empty_file = tmp_path / "empty.bin"
    empty_file.write_bytes(b"")

    for read_only in (True, False):
        ref = _shm.BlobRef(
            lease_id="lease-zero",
            map_kind="file",
            map_path=str(empty_file),
            offset_bytes=0,
            byte_length=0,
            read_only=read_only,
            session_owned=False,
        )
        with _shm.SharedBlob(ref) as blob:
            assert blob.read_bytes() == b""
            if not read_only:
                # Writable empty blobs must accept write_bytes(b"") without TypeError.
                blob.write_bytes(b"")
        tref = _shm.TensorRef(
            blob=ref,
            dtype="f32",
            shape=[0, 3],
            byte_strides=[12, 4],
        )
        with _shm.SharedTensor(tref) as tensor:
            arr = tensor.as_numpy()
            assert arr.shape == (0, 3)
            assert arr.dtype == np.float32
            assert arr.flags.writeable is (not read_only)
            assert tensor.as_memoryview().nbytes == 0


def test_shared_tensor_rejects_invalid_strides_and_oob(tmp_path: Path) -> None:
    """Ensures negative, unaligned, rank-mismatched, and OOB strides raise -32005."""
    backing = tmp_path / "data.bin"
    backing.write_bytes(bytes(16))
    blob = _shm.BlobRef(
        lease_id="lease-16",
        map_kind="file",
        map_path=str(backing),
        offset_bytes=0,
        byte_length=16,
        read_only=False,
        session_owned=False,
    )
    bad_cases = [
        _shm.TensorRef(blob=blob, dtype="f32", shape=[2, 2], byte_strides=[8]),
        _shm.TensorRef(blob=blob, dtype="f32", shape=[2], byte_strides=[-4]),
        _shm.TensorRef(blob=blob, dtype="f32", shape=[2], byte_strides=[6]),
        _shm.TensorRef(blob=blob, dtype="f32", shape=[5], byte_strides=[4]),
        _shm.TensorRef(blob=blob, dtype="f32", shape=[-1], byte_strides=[4]),
    ]
    for tref in bad_cases:
        with pytest.raises(VivariumSharedMemoryError):
            _shm.SharedTensor(tref)

    # Also catch post-construction mutation of mutable TensorRef lists.
    valid = _shm.TensorRef(blob=blob, dtype="f32", shape=[4], byte_strides=[4])
    with _shm.SharedTensor(valid) as tensor:
        valid.byte_strides[0] = 64
        with pytest.raises(VivariumSharedMemoryError):
            _ = tensor.as_numpy()


def test_dlpack_concurrent_and_deferred_unmap_before_release(tmp_path: Path) -> None:
    """Verifies thread-safe DLPack owners and mmap close occurring before release_fn."""
    backing = tmp_path / "tensor.bin"
    backing.write_bytes(np.arange(8, dtype=np.float32).tobytes())
    blob = _shm.BlobRef(
        lease_id="lease-dl",
        map_kind="file",
        map_path=str(backing),
        offset_bytes=0,
        byte_length=32,
        read_only=False,
        session_owned=True,
    )
    tref = _shm.TensorRef(blob=blob, dtype="f32", shape=[8], byte_strides=[4])

    release_events: list[tuple[str, bool]] = []

    def _on_release(lease_id: str) -> None:
        release_events.append((lease_id, True))

    tensor = _shm.SharedTensor(tref, release_fn=_on_release)
    # Keep a live NumPy view across close() so deferred finalization runs later.
    arr = tensor.as_numpy()
    tensor.close()
    assert release_events == []
    del arr
    gc.collect()
    assert release_events == [("lease-dl", True)]

    def _dlpack_roundtrip(_idx: int) -> float:
        with _shm.SharedTensor(tref) as local_t:
            view = np.from_dlpack(local_t)
            return float(view.sum())

    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        results = list(pool.map(_dlpack_roundtrip, range(16)))
    assert all(r == pytest.approx(28.0) for r in results)
    assert not _shm._LIVE_DLPACK_OWNERS


def test_read_lsp_frame_validation() -> None:
    """Ensures malformed, duplicate, negative, and oversize LSP headers raise cleanly."""
    bad_payloads = [
        b"X-Test: 1\r\n\r\n{}",
        b"Content-Length: abc\r\n\r\n{}",
        b"Content-Length: -5\r\n\r\n{}",
        b"Content-Length: 2\r\nContent-Length: 2\r\n\r\n{}",
        b"Content-Length: 9999\r\n\r\n{}",
        b"A" * (_runtime.MAX_HEADER_BYTES + 16),
        b"Content-Length: 10\r\n\r\n{}",
    ]
    for raw in bad_payloads:
        buf = bytearray()
        with pytest.raises(VivariumConnectionError):
            _runtime._read_lsp_frame(cast(Any, _FakeTransport(raw)), buf, max_frame_bytes=64)


def test_event_queue_bounds_unsubscribe_and_callback_isolation() -> None:
    """Tests drop-oldest queue bounding, unsubscribe, and exception isolation."""
    raw_frames = bytearray()
    for i in range(5):
        raw_frames.extend(
            _make_frame(
                {
                    "jsonrpc": "2.0",
                    "method": "rpc.event",
                    "params": {"topic": "demo.tick", "payload": i},
                }
            )
        )
    raw_frames.extend(
        _make_frame(
            {
                "jsonrpc": "2.0",
                "method": "$/progress",
                "params": {"id": 1, "progress": 0.5, "message": "half"},
            }
        )
    )
    raw_frames.extend(_make_frame({"jsonrpc": "2.0", "id": 1, "result": "ok"}))

    conn = object.__new__(_runtime.RpcConnection)
    conn.endpoint = "fake"
    conn.package_name = "test"
    conn._max_frame_bytes = 64 * 1024
    conn._transport = cast(Any, _FakeTransport(bytes(raw_frames)))
    conn._lock = threading.Lock()
    conn._tx_cond = threading.Condition()
    conn._next_id = 2
    fut: concurrent.futures.Future[Any] = concurrent.futures.Future()
    progress_seen: list[float] = []

    def _boom_progress(pct: float, _msg: str) -> None:
        progress_seen.append(pct)
        raise RuntimeError("progress callback error")

    conn._pending = {1: _runtime._PendingCall(fut, _boom_progress, None)}
    conn._event_listeners = []
    conn._event_queue = _runtime.queue.Queue(maxsize=2)
    conn._closed = False
    conn._tx_active = False
    conn._tx_starting = False
    conn._tx_interactive = False
    conn._batch_commands = []
    conn._batch_label = ""

    seen: list[Any] = []

    def _boom_listener(_topic: str, _payload: Any) -> None:
        raise RuntimeError("listener failure")

    def _good_listener(_topic: str, payload: Any) -> None:
        seen.append(payload)

    unsub = conn.add_event_listener(_boom_listener)
    conn.add_event_listener(_good_listener)
    assert conn.remove_event_listener(_good_listener) is True
    assert conn.remove_event_listener(_good_listener) is False
    conn.add_event_listener(_good_listener)

    conn._read_loop()
    assert fut.result() == "ok"
    assert progress_seen == [0.5]
    assert seen == [0, 1, 2, 3, 4]
    # Queue maxsize=2 retains only the two newest events via drop-oldest.
    assert conn.poll_event(0.0) == ("demo.tick", 3)
    assert conn.poll_event(0.0) == ("demo.tick", 4)
    assert conn.poll_event(0.0) is None
    unsub()
    assert conn._event_listeners == [_good_listener]


def test_shm_releaser_does_not_pin_connection(tmp_path: Path) -> None:
    """Ensures SharedBlob release callback holds only a weakref to RpcConnection."""
    backing = tmp_path / "weak.bin"
    backing.write_bytes(b"1234")
    conn = object.__new__(_runtime.RpcConnection)
    releaser = conn._make_shm_releaser()
    conn_ref = weakref.ref(conn)
    ref = _shm.BlobRef(
        lease_id="lease-w",
        map_kind="file",
        map_path=str(backing),
        offset_bytes=0,
        byte_length=4,
        read_only=False,
        session_owned=True,
    )
    blob = _shm.SharedBlob(ref, release_fn=releaser)
    del conn
    gc.collect()
    assert conn_ref() is None
    blob.close()


def test_multithreaded_batch_transaction_and_win32_dll() -> None:
    """Verifies synchronized batch accumulation and private kernel32 WinDLL isolation."""
    conn = object.__new__(_runtime.RpcConnection)
    conn._tx_cond = threading.Condition()
    conn._tx_active = False
    conn._tx_starting = False
    conn._tx_interactive = False
    conn._batch_commands = []
    conn._batch_label = ""
    submitted: list[tuple[str, dict[str, Any]]] = []

    def _fake_call_raw(method: str, params: dict[str, Any], **_kw: Any) -> Any:
        submitted.append((method, params))
        return {"ok": True}

    conn.call_raw = _fake_call_raw  # type: ignore[method-assign]
    conn.begin_tx("mt", interactive=False)
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        futs = [pool.submit(conn.invoke_command, "demo.op", {"i": i}) for i in range(40)]
        for f in futs:
            assert f.result() is None
    conn.end_tx(commit=True)
    assert len(submitted) == 1
    assert submitted[0][0] == "rpc.batch_transaction"
    assert len(submitted[0][1]["commands"]) == 40

    if sys.platform == "win32":
        # Private WinDLL must remain distinct from the global ctypes.windll.kernel32 singleton.
        k32 = _runtime._get_win32_kernel32()
        assert k32 is not ctypes.windll.kernel32


def test_submit_raw_rejects_after_fail_all_and_write_bytes_accepts_views(tmp_path: Path) -> None:
    """Verifies closed-state race fix on RpcConnection and zero-copy write_bytes buffer support."""
    conn = object.__new__(_runtime.RpcConnection)
    conn._lock = threading.Lock()
    conn._closed = False
    conn._next_id = 1
    conn._pending = {}
    closed_calls = 0

    class _DummyTransport:
        """Minimal idempotent transport stub recording close invocations."""

        def close(self) -> None:
            nonlocal closed_calls
            closed_calls += 1

    conn._transport = cast(Any, _DummyTransport())
    # Simulate _read_loop exiting on EOF via _fail_all without calling close().
    conn._fail_all(_runtime.VivariumConnectionError("eof"))
    assert conn._closed is True
    with pytest.raises(_runtime.VivariumConnectionError):
        conn.submit_raw("demo.ping", {})
    # Calling close() afterward must still invoke transport.close() to release OS handles.
    conn.close()
    assert closed_calls == 1

    backing = tmp_path / "views.bin"
    backing.write_bytes(b"\x00" * 16)
    ref = _shm.BlobRef(
        lease_id="lease-v",
        map_kind="file",
        map_path=str(backing),
        offset_bytes=0,
        byte_length=16,
        read_only=False,
        session_owned=True,
    )
    with _shm.SharedBlob(ref) as blob:
        blob.write_bytes(bytearray(b"abcdef"))
        assert blob.read_bytes()[:6] == b"abcdef"
        src_mv = memoryview(b"0123456789")
        blob.write_bytes(src_mv)
        assert blob.read_bytes()[:10] == b"0123456789"
        blob.write_bytes(b"")
        with pytest.raises(_shm.VivariumSharedMemoryError):
            blob.write_bytes(b"x" * 17)


def test_progress_drain_waits_when_event_burst_evicts_callback_queue() -> None:
    """Ensures evicting newer queued callbacks never lets drain overtake an executing callback."""
    conn = object.__new__(_runtime.RpcConnection)
    conn._cb_cond = threading.Condition()
    conn._cb_next_seq = 0
    conn._cb_active_seqs = set()
    conn._cb_closed = False
    conn._callback_queue = _runtime.queue.Queue(maxsize=4)
    conn._callback_thread = threading.Thread(target=conn._callback_loop, daemon=True)
    conn._callback_thread.start()

    started = threading.Event()
    slow_done = False

    def _slow_progress() -> None:
        nonlocal slow_done
        started.set()
        threading.Event().wait(0.08)
        slow_done = True

    try:
        conn._enqueue_callback(_slow_progress)
        assert started.wait(timeout=2.0)
        # Flood far beyond queue maxsize=4 so newer entries get evicted while seq=1 is running.
        for _ in range(20):
            conn._enqueue_callback(lambda: None)
        conn._drain_enqueued_callbacks()
        assert slow_done is True, "drain returned before executing callback seq=1 finished"
    finally:
        conn._enqueue_callback(None)
        conn._callback_thread.join(timeout=2.0)
