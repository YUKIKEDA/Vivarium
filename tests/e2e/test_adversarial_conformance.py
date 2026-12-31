"""Adversarial cross-language conformance tests exercising core invariants on all 6 E2E hosts."""

from __future__ import annotations

import concurrent.futures
import json
import queue
import sys
import threading
import time
from pathlib import Path
from typing import Any

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
GENERATED_PY_DIR = REPO_ROOT / "tests" / "e2e" / "generated" / "python"
if str(GENERATED_PY_DIR) not in sys.path:
    sys.path.insert(0, str(GENERATED_PY_DIR))

import e2e_app
from e2e_app import _runtime
from test_e2e import RunningHost, host  # noqa: F401  # pytest fixture re-export


def _encode_lsp_frame(obj: dict[str, Any]) -> bytes:
    """Serializes a JSON-RPC object as an LSP Content-Length frame.

    Args:
        obj: JSON-serializable RPC message dictionary.

    Returns:
        Framed UTF-8 bytes ready for raw transport transmission.
    """
    body = json.dumps(obj).encode("utf-8")
    return f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body


def _raw_handshake(endpoint: str, token: str) -> tuple[Any, bytearray]:
    """Opens and authenticates a raw IPC transport bypassing ``RpcConnection``'s reader thread.

    Args:
        endpoint: Active host Named Pipe or Unix Domain Socket path.
        token: Host 256-bit authentication token.

    Returns:
        Tuple of ``(transport, receive_buffer)``.
    """
    transport = _runtime._open_transport(endpoint)
    buf = bytearray()
    transport.write_all(
        _encode_lsp_frame(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "rpc.handshake",
                "params": {
                    "protocolVersion": _runtime.PROTOCOL_VERSION,
                    "token": token,
                    "clientName": "adversarial-conformance",
                },
            }
        )
    )
    raw = _runtime._read_lsp_frame(transport, buf, _runtime.DEFAULT_MAX_FRAME_BYTES)
    assert raw is not None
    resp = json.loads(raw.decode("utf-8"))
    assert "result" in resp, resp
    return transport, buf


def test_interactive_tx_pipelined_serialization(host: RunningHost) -> None:  # noqa: F811
    """Verifies raw pipelined commands, queries, and commit inside an interactive tx stay ordered.

    Args:
        host: Running host process fixture under test.
    """
    transport, buf = _raw_handshake(host.endpoint, host.token)
    try:
        # Begin interactive transaction synchronously first so the core assigns tx ownership.
        transport.write_all(
            _encode_lsp_frame(
                {
                    "jsonrpc": "2.0",
                    "id": 10,
                    "method": "rpc.tx.begin",
                    "params": {"label": "PipelinedTx"},
                }
            )
        )
        begin_raw = _runtime._read_lsp_frame(transport, buf, _runtime.DEFAULT_MAX_FRAME_BYTES)
        assert begin_raw is not None
        assert "result" in json.loads(begin_raw.decode("utf-8"))

        # Burst 5 LSP frames without awaiting intermediate replies; the core gate must execute
        # them strictly in arrival order ahead of rpc.tx.commit across all 6 host runtimes.
        burst = b"".join(
            [
                _encode_lsp_frame(
                    {
                        "jsonrpc": "2.0",
                        "id": 11,
                        "method": "scene.create_entity",
                        "params": {"name": "P1", "x": 1.0, "y": 0.0},
                    }
                ),
                _encode_lsp_frame(
                    {"jsonrpc": "2.0", "id": 12, "method": "scene.list_entities", "params": {}}
                ),
                _encode_lsp_frame(
                    {
                        "jsonrpc": "2.0",
                        "id": 13,
                        "method": "scene.create_entity",
                        "params": {"name": "P2", "x": 2.0, "y": 0.0},
                    }
                ),
                _encode_lsp_frame(
                    {"jsonrpc": "2.0", "id": 14, "method": "scene.list_entities", "params": {}}
                ),
                _encode_lsp_frame(
                    {"jsonrpc": "2.0", "id": 15, "method": "rpc.tx.commit", "params": {}}
                ),
            ]
        )
        transport.write_all(burst)

        replies: dict[int, dict[str, Any]] = {}
        frames: queue.Queue[dict[str, Any] | None] = queue.Queue()

        def _reader() -> None:
            """Reads framed messages off the raw pipe until closed."""
            try:
                while True:
                    raw = _runtime._read_lsp_frame(transport, buf, _runtime.DEFAULT_MAX_FRAME_BYTES)
                    if raw is None:
                        frames.put(None)
                        return
                    frames.put(json.loads(raw.decode("utf-8")))
            except Exception:  # noqa: BLE001
                frames.put(None)

        threading.Thread(target=_reader, daemon=True).start()
        deadline = time.monotonic() + 10.0
        while len(replies) < 5:
            rem = deadline - time.monotonic()
            assert rem > 0, f"timed out waiting for pipelined tx replies: {sorted(replies)}"
            msg = frames.get(timeout=rem)
            assert msg is not None, f"unexpected EOF waiting for pipelined tx replies: {sorted(replies)}"
            msg_id = msg.get("id")
            if isinstance(msg_id, int) and msg_id in {11, 12, 13, 14, 15}:
                replies[msg_id] = msg

        assert "result" in replies[11]
        assert [e["name"] for e in replies[12]["result"]] == ["P1"]
        assert "result" in replies[13]
        assert [e["name"] for e in replies[14]["result"]] == ["P1", "P2"]
        assert "result" in replies[15]
    finally:
        transport.close()

    with e2e_app.connect(endpoint=host.endpoint, token=host.token) as app:
        assert [e.name for e in app.scene.list_entities()] == ["P1", "P2"]


def test_concurrent_completion_and_cancel_storm(host: RunningHost) -> None:  # noqa: F811
    """Verifies multi-threaded completion-vs-cancel collisions never crash or hang the host.

    Args:
        host: Running host process fixture under test.
    """
    with e2e_app.connect(endpoint=host.endpoint, token=host.token) as app:
        def _worker(idx: int) -> None:
            """Executes one call tuned to collide completion with ``$/cancelRequest``."""
            mode = idx % 3
            try:
                if mode == 0:
                    _ = app.scene.slow_task(steps=1, step_ms=15, timeout=0.015)
                elif mode == 1:
                    _ = app.scene.slow_task(steps=2, step_ms=8, timeout=0.016)
                else:
                    _ = app.scene.slow_task(steps=1, step_ms=4)
            except (concurrent.futures.TimeoutError, e2e_app.VivariumCancelledError):
                return

        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            futs = [pool.submit(_worker, i) for i in range(48)]
            for fut in futs:
                fut.result(timeout=15.0)
        assert app.ping()["packageName"] == "e2e_app"
        assert app.scene.list_entities() == []


def test_duplicate_inflight_wire_id_rejected(host: RunningHost) -> None:  # noqa: F811
    """Verifies duplicate in-flight JSON-RPC IDs return ``-32600`` without aborting the original call.

    Args:
        host: Running host process fixture under test.
    """
    transport, buf = _raw_handshake(host.endpoint, host.token)
    try:
        # Start a slow request under id=99, then immediately send another request with id=99.
        transport.write_all(
            _encode_lsp_frame(
                {
                    "jsonrpc": "2.0",
                    "id": 99,
                    "method": "scene.slow_task",
                    "params": {"steps": 40, "step_ms": 25},
                }
            )
        )
        time.sleep(0.05)
        transport.write_all(
            _encode_lsp_frame(
                {
                    "jsonrpc": "2.0",
                    "id": 99,
                    "method": "scene.list_entities",
                    "params": {},
                }
            )
        )
        transport.write_all(
            _encode_lsp_frame(
                {
                    "jsonrpc": "2.0",
                    "method": "$/cancelRequest",
                    "params": {"id": 99},
                }
            )
        )

        dup_error_seen = False
        orig_done = False
        frames: queue.Queue[dict[str, Any] | None] = queue.Queue()

        def _reader() -> None:
            """Reads framed JSON-RPC messages onto a queue so the test never hangs on EOF/mismatch."""
            try:
                while True:
                    raw = _runtime._read_lsp_frame(transport, buf, _runtime.DEFAULT_MAX_FRAME_BYTES)
                    if raw is None:
                        frames.put(None)
                        return
                    frames.put(json.loads(raw.decode("utf-8")))
            except Exception:  # noqa: BLE001
                frames.put(None)

        threading.Thread(target=_reader, daemon=True).start()
        deadline = time.monotonic() + 10.0
        while not (dup_error_seen and orig_done):
            rem = deadline - time.monotonic()
            assert rem > 0, f"timed out waiting for id=99 replies (dup={dup_error_seen}, orig={orig_done})"
            msg = frames.get(timeout=rem)
            assert msg is not None, f"unexpected EOF (dup={dup_error_seen}, orig={orig_done})"
            if msg.get("id") == 99 and "error" in msg:
                code = msg["error"]["code"]
                if code == -32600:
                    dup_error_seen = True
                elif code == -32003:
                    orig_done = True
            elif msg.get("id") == 99 and "result" in msg:
                orig_done = True
        assert dup_error_seen, "expected -32600 duplicate in-flight wire id rejection"
        assert orig_done, "expected original id=99 call to finish cleanly"
    finally:
        transport.close()


def test_wedged_event_subscriber_does_not_stall_broadcasts(host: RunningHost) -> None:  # noqa: F811
    """Ensures a silent authenticated subscriber cannot block broadcasts to healthy guests.

    Args:
        host: Running host process fixture under test.
    """
    wedged, _buf = _raw_handshake(host.endpoint, host.token)
    try:
        with e2e_app.connect(endpoint=host.endpoint, token=host.token) as healthy:
            received = 0
            ev_lock = threading.Lock()

            def _on_event(topic: str, _payload: Any) -> None:
                """Counts received ``scene.entity_created`` events."""
                nonlocal received
                if topic == e2e_app.Events.SCENE_ENTITY_CREATED:
                    with ev_lock:
                        received += 1

            healthy.add_event_listener(_on_event)
            start = time.monotonic()
            for i in range(200):
                healthy.scene.create_entity(name=f"E{i}", x=float(i), y=0.0)
            elapsed = time.monotonic() - start
            assert elapsed < 15.0, f"broadcasts stalled ({elapsed:.2f}s) with wedged subscriber"
            deadline = time.monotonic() + 5.0
            while time.monotonic() < deadline:
                with ev_lock:
                    if received >= 200:
                        break
                time.sleep(0.02)
            assert received >= 200, f"expected >=200 delivered events, got {received}"
    finally:
        wedged.close()


def test_sync_rpc_inside_progress_and_event_callbacks(host: RunningHost) -> None:  # noqa: F811
    """Verifies synchronous RPCs invoked inside Python callbacks do not deadlock ``_reader_thread``.

    Args:
        host: Running host process fixture under test.
    """
    with e2e_app.connect(endpoint=host.endpoint, token=host.token) as app:
        event_ping_ok: list[str] = []
        progress_list_ok: list[int] = []
        done_event = threading.Event()

        def _on_event(topic: str, _payload: Any) -> None:
            """Issues a synchronous ``rpc.ping`` from inside an event listener callback."""
            if topic == e2e_app.Events.SCENE_ENTITY_CREATED:
                event_ping_ok.append(str(app.ping()["packageName"]))
                done_event.set()

        app.add_event_listener(_on_event)
        app.scene.create_entity(name="CbItem", x=0.0, y=0.0)
        assert done_event.wait(timeout=5.0), "event callback RPC deadlocked or did not fire"
        assert event_ping_ok == ["e2e_app"]

        def _on_progress(_p: float, _m: str) -> None:
            """Issues a synchronous query from inside a progress callback."""
            progress_list_ok.append(len(app.scene.list_entities()))

        assert app.scene.slow_task(steps=2, step_ms=20, on_progress=_on_progress) == 2
        assert progress_list_ok and all(n == 1 for n in progress_list_ok)


def test_zero_byte_shm_lease_cap_and_recovery(host: RunningHost) -> None:  # noqa: F811
    """Verifies 0-byte SHM allocations enforce ``MAX_LEASES_PER_SESSION`` and recover after release.

    Args:
        host: Running host process fixture under test.
    """
    with e2e_app.connect(endpoint=host.endpoint, token=host.token) as app:
        # Hold the exact per-session 0-byte lease cap (MAX_LEASES_PER_SESSION = 1024), confirm
        # the 1025th fails with quota error -32005, then release a slice and reallocate cleanly.
        blobs = [app.alloc_blob(0) for _ in range(1024)]
        try:
            with pytest.raises(e2e_app.VivariumSharedMemoryError) as exc_info:
                _ = app.alloc_blob(0)
            assert exc_info.value.code == -32005
        finally:
            for b in blobs[:16]:
                b.close()
        reallocated = app.alloc_blob(0)
        try:
            assert reallocated.ref.byte_length == 0
        finally:
            reallocated.close()
            for b in blobs[16:]:
                b.close()
