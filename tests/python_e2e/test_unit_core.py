"""Unit tests for Vivarium Python SDK core modules and C++-compatible schema codegen."""

from __future__ import annotations

import importlib
import io
import json
import mmap
import os
import sys
import threading
import time
from datetime import UTC, datetime
from pathlib import Path
from typing import Any

import pytest
from vivarium_codegen import emit_python_sdk
from vivarium_sdk_core import (
    SharedTensor,
    SyncRpcTransport,
    TensorRef,
    VivariumAuthError,
    VivariumCancelledError,
    VivariumDiscoveryError,
    VivariumMethodNotFoundError,
    VivariumSharedMemoryError,
    VivariumTransactionError,
    VivariumValidationError,
    _discovery,
    discover_sessions,
    resolve_connection,
)


def _encode_frame(obj: dict[str, Any]) -> bytes:
    body = json.dumps(obj, separators=(",", ":")).encode("utf-8")
    return f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body


def test_transport_queues_interleaved_events_and_maps_errors() -> None:
    event_frame = _encode_frame(
        {
            "jsonrpc": "2.0",
            "method": "rpc.event",
            "params": {"topic": "solver.progress", "payload": {"step": 10}},
        }
    )
    ok_frame = _encode_frame({"jsonrpc": "2.0", "id": 1, "result": {"ok": True}})
    reader = io.BytesIO(event_frame + ok_frame)
    writer = io.BytesIO()

    received: list[str] = []
    transport = SyncRpcTransport.connect_stdio(reader=reader, writer=writer)
    transport.add_event_listener(lambda ev: received.append(f"{ev.topic}:{ev.payload['step']}"))

    res = transport.call("solver.status", {})
    assert res == {"ok": True}
    assert received == ["solver.progress:10"]

    drained = transport.drain_events("solver.progress")
    assert len(drained) == 1
    assert drained[0].payload == {"step": 10}


@pytest.mark.parametrize(
    ("code", "exc_cls"),
    [
        (-32001, VivariumAuthError),
        (-32002, VivariumValidationError),
        (-32003, VivariumCancelledError),
        (-32004, VivariumTransactionError),
        (-32005, VivariumSharedMemoryError),
        (-32601, VivariumMethodNotFoundError),
    ],
)
def test_transport_raises_specific_error_subclasses(
    code: int,
    exc_cls: type[Exception],
) -> None:
    err_frame = _encode_frame(
        {"jsonrpc": "2.0", "id": 1, "error": {"code": code, "message": "boom"}}
    )
    transport = SyncRpcTransport.connect_stdio(reader=io.BytesIO(err_frame), writer=io.BytesIO())
    with pytest.raises(exc_cls):
        transport.call("test.fail", {})


def test_discovery_filters_dead_pids_and_respects_window_title(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    sess_dir = tmp_path / "my_solver" / "sessions"
    sess_dir.mkdir(parents=True)

    # Dead PID record
    (sess_dir / "99999992_dead.json").write_text(
        json.dumps(
            {
                "pid": 99999992,
                "instanceId": "dead",
                "packageName": "my_solver",
                "transport": "unix_socket",
                "endpoint": "/tmp/dead.sock",
                "token": "dead_tok",
                "windowTitle": "Dead Window",
                "startedAtUtc": "2026-12-27T10:00:00Z",
            }
        ),
        encoding="utf-8",
    )

    live_pid = os.getpid()
    proc_start = _discovery.get_process_start_time_utc(live_pid)
    assert proc_start is not None
    assert abs(time.time() - proc_start) < 3600.0
    assert _discovery.get_process_start_time_utc(0) is None
    assert _discovery.get_process_start_time_utc(-1) is None
    assert _discovery.get_process_start_time_utc(99999992) is None

    now_iso = datetime.now(UTC).isoformat()
    live_sock = tmp_path / "live.sock"
    live_sock.write_text("", encoding="utf-8")

    # Stale PID-reuse record: PID is alive, but session timestamp predates this process start.
    (sess_dir / f"{live_pid}_reused.json").write_text(
        json.dumps(
            {
                "pid": live_pid,
                "instanceId": "reused",
                "packageName": "my_solver",
                "transport": "named_pipe",
                "endpoint": str(live_sock),
                "token": "reused_tok",
                "windowTitle": "Old Reused Window",
                "startedAtUtc": "2020-01-01T00:00:00Z",
            }
        ),
        encoding="utf-8",
    )

    # Live PID record (current process PID)
    (sess_dir / f"{live_pid}_live.json").write_text(
        json.dumps(
            {
                "pid": live_pid,
                "instanceId": "live1",
                "packageName": "my_solver",
                "transport": "unix_socket",
                "endpoint": str(live_sock),
                "token": "live_tok",
                "windowTitle": "Case42 - MySolver",
                "startedAtUtc": now_iso,
            }
        ),
        encoding="utf-8",
    )

    found = discover_sessions("my_solver", session_base_dir=tmp_path)
    assert len(found) == 1
    assert found[0].token == "live_tok"

    ep, tok = resolve_connection(
        "MY_SOLVER",
        "my_solver",
        window_title="Case42",
        session_base_dir=tmp_path,
    )
    assert ep == str(live_sock)
    assert tok == "live_tok"

    # On non-Windows platforms, a missing unix_socket endpoint must be filtered out.
    proc_start_now = _discovery.get_process_start_time_utc(live_pid)
    monkeypatch.setattr(_discovery, "is_pid_alive", lambda pid: pid == live_pid)
    monkeypatch.setattr(_discovery, "get_process_start_time_utc", lambda _pid: proc_start_now)
    monkeypatch.setattr(sys, "platform", "linux")
    live_sock.unlink()
    assert discover_sessions("my_solver", session_base_dir=tmp_path) == []

    with pytest.raises(VivariumDiscoveryError):
        resolve_connection(
            "MY_SOLVER",
            "my_solver",
            window_title="NonExistentProject",
            session_base_dir=tmp_path,
        )


def test_cpp_host_schema_codegen_produces_importable_typed_sdk(tmp_path: Path) -> None:
    cpp_schema: dict[str, Any] = {
        "schemaVersion": "1.0",
        "packageName": "cpp_cfd",
        "envPrefix": "CPP_CFD",
        "appFolderName": "CppCfdEngine",
        "enums": [
            {
                "name": "SolverPrecision",
                "summary": "Floating-point precision mode for the C++ CFD solver.",
                "members": [{"name": "Single", "value": 0}, {"name": "Double", "value": 1}],
            }
        ],
        "dtos": [
            {
                "name": "ResidualReport",
                "summary": "Convergence snapshot returned by the C++ core.",
                "fields": [
                    {
                        "cSharpName": "Iteration",
                        "wireName": "iteration",
                        "pythonName": "iteration",
                        "type": {"kind": "int", "nullable": False},
                        "hasDefault": False,
                    },
                    {
                        "cSharpName": "L2Norm",
                        "wireName": "l2Norm",
                        "pythonName": "l2_norm",
                        "type": {"kind": "float", "nullable": False},
                        "hasDefault": False,
                    },
                ],
            }
        ],
        "methods": [
            {
                "method": "solver.step",
                "namespace": "solver",
                "actionName": "step",
                "kind": "command",
                "summary": "Advances the C++ CFD solver by N iterations.",
                "parameters": [
                    {
                        "cSharpName": "Iterations",
                        "wireName": "iterations",
                        "pythonName": "iterations",
                        "type": {"kind": "int", "nullable": False},
                        "hasDefault": True,
                        "defaultPythonLiteral": "10",
                    },
                    {
                        "cSharpName": "Precision",
                        "wireName": "precision",
                        "pythonName": "precision",
                        "type": {
                            "kind": "enum",
                            "targetName": "SolverPrecision",
                            "nullable": False,
                        },
                        "hasDefault": True,
                        "defaultPythonLiteral": "SolverPrecision.Double",
                    },
                ],
                "returnType": {
                    "kind": "dto",
                    "targetName": "ResidualReport",
                    "nullable": False,
                },
            }
        ],
        "events": [],
    }

    pkg_dir = emit_python_sdk(cpp_schema, tmp_path)
    assert (pkg_dir / "__init__.py").is_file()
    assert (pkg_dir / "__init__.pyi").is_file()
    assert (pkg_dir / "py.typed").is_file()
    pyproject_path = tmp_path / "pyproject.toml"
    assert pyproject_path.is_file()
    pyproject_text = pyproject_path.read_text(encoding="utf-8")
    assert 'name = "cpp-cfd"' in pyproject_text
    assert 'include = ["cpp_cfd*"]' in pyproject_text

    sys.path.insert(0, str(tmp_path))
    try:
        cpp_cfd = importlib.import_module("cpp_cfd")
        rep = cpp_cfd.ResidualReport.from_wire({"iteration": 10, "l2Norm": 1.25e-4})
        assert rep.iteration == 10
        assert rep.l2_norm == pytest.approx(1.25e-4)
        assert rep.to_wire() == {"iteration": 10, "l2Norm": 1.25e-4}
    finally:
        sys.path.remove(str(tmp_path))
        sys.modules.pop("cpp_cfd", None)


def test_from_wire_uses_non_null_defaults_when_keys_are_omitted(tmp_path: Path) -> None:
    schema: dict[str, Any] = {
        "schemaVersion": "1.0",
        "packageName": "defaults_pkg",
        "envPrefix": "DEFAULTS_PKG",
        "appFolderName": "DefaultsApp",
        "enums": [
            {
                "name": "Quality",
                "members": [{"name": "Low", "value": 0}, {"name": "High", "value": 1}],
            }
        ],
        "dtos": [
            {
                "name": "OptionsDto",
                "fields": [
                    {
                        "cSharpName": "Angular",
                        "wireName": "angular",
                        "pythonName": "angular",
                        "type": {"kind": "float", "nullable": False},
                        "hasDefault": True,
                        "defaultPythonLiteral": "0.5",
                    },
                    {
                        "cSharpName": "Steps",
                        "wireName": "steps",
                        "pythonName": "steps",
                        "type": {"kind": "int", "nullable": False},
                        "hasDefault": True,
                        "defaultPythonLiteral": "16",
                    },
                    {
                        "cSharpName": "Enabled",
                        "wireName": "enabled",
                        "pythonName": "enabled",
                        "type": {"kind": "bool", "nullable": False},
                        "hasDefault": True,
                        "defaultPythonLiteral": "True",
                    },
                    {
                        "cSharpName": "Label",
                        "wireName": "label",
                        "pythonName": "label",
                        "type": {"kind": "str", "nullable": False},
                        "hasDefault": True,
                        "defaultPythonLiteral": '"default_label"',
                    },
                    {
                        "cSharpName": "Quality",
                        "wireName": "quality",
                        "pythonName": "quality",
                        "type": {"kind": "enum", "targetName": "Quality", "nullable": False},
                        "hasDefault": True,
                        "defaultPythonLiteral": "Quality.High",
                    },
                ],
            }
        ],
        "methods": [],
        "events": [],
    }

    emit_python_sdk(schema, tmp_path)
    sys.path.insert(0, str(tmp_path))
    try:
        defaults_pkg = importlib.import_module("defaults_pkg")
        omitted = defaults_pkg.OptionsDto.from_wire({})
        assert omitted.angular == pytest.approx(0.5)
        assert omitted.steps == 16
        assert omitted.enabled is True
        assert omitted.label == "default_label"
        assert omitted.quality == defaults_pkg.Quality.High

        explicit = defaults_pkg.OptionsDto.from_wire(
            {
                "angular": 1.25,
                "steps": 0,
                "enabled": False,
                "label": "",
                "quality": 0,
            }
        )
        assert explicit.angular == pytest.approx(1.25)
        assert explicit.steps == 0
        assert explicit.enabled is False
        assert explicit.label == ""
        assert explicit.quality == defaults_pkg.Quality.Low
    finally:
        sys.path.remove(str(tmp_path))
        for k in [m for m in sys.modules if m == "defaults_pkg" or m.startswith("defaults_pkg.")]:
            sys.modules.pop(k, None)


def test_codegen_escapes_python_keywords_and_preserves_wire_names(tmp_path: Path) -> None:
    schema: dict[str, Any] = {
        "schemaVersion": "1.0",
        "packageName": "kw_pkg",
        "envPrefix": "KW_PKG",
        "appFolderName": "KwApp",
        "enums": [],
        "dtos": [
            {
                "name": "ReservedDto",
                "fields": [
                    {
                        "cSharpName": "From",
                        "wireName": "from",
                        "pythonName": "from",
                        "type": {"kind": "str", "nullable": False},
                        "hasDefault": False,
                    },
                    {
                        "cSharpName": "Self",
                        "wireName": "self",
                        "pythonName": "self",
                        "type": {"kind": "int", "nullable": False},
                        "hasDefault": False,
                    },
                ],
            }
        ],
        "methods": [
            {
                "method": "global.import",
                "namespace": "global",
                "actionName": "import",
                "kind": "command",
                "parameters": [
                    {
                        "cSharpName": "From",
                        "wireName": "from",
                        "pythonName": "from",
                        "type": {"kind": "str", "nullable": False},
                        "hasDefault": False,
                    },
                    {
                        "cSharpName": "Class",
                        "wireName": "class",
                        "pythonName": "class",
                        "type": {"kind": "str", "nullable": False},
                        "hasDefault": False,
                    },
                    {
                        "cSharpName": "Async",
                        "wireName": "async",
                        "pythonName": "async",
                        "type": {"kind": "bool", "nullable": False},
                        "hasDefault": True,
                        "defaultPythonLiteral": "False",
                    },
                    {
                        "cSharpName": "Self",
                        "wireName": "self",
                        "pythonName": "self",
                        "type": {"kind": "int", "nullable": False},
                        "hasDefault": True,
                        "defaultPythonLiteral": "1",
                    },
                ],
            }
        ],
        "events": [],
    }

    emit_python_sdk(schema, tmp_path)
    sys.path.insert(0, str(tmp_path))
    try:
        kw_pkg = importlib.import_module("kw_pkg")
        dto = kw_pkg.ReservedDto.from_wire({"from": "a", "self": 7})
        assert dto.from_ == "a"
        assert dto.self_ == 7
        assert dto.to_wire() == {"from": "a", "self": 7}

        sent: list[tuple[str, dict[str, Any]]] = []

        class _FakeTransport:
            def __init__(self) -> None:
                self.host_info: dict[str, Any] = {}

            def call(
                self,
                method: str,
                params: dict[str, Any] | None = None,
                *,
                timeout: float | None = None,
                cancel_event: Any = None,
            ) -> Any:
                _ = (timeout, cancel_event)
                sent.append((method, params or {}))
                return None

        client = kw_pkg.AppClient(_FakeTransport())
        client.global_.import_(from_="src", class_="mesh", async_=True, self_=9)
        assert sent == [
            ("global.import", {"from": "src", "class": "mesh", "async": True, "self": 9})
        ]
    finally:
        sys.path.remove(str(tmp_path))
        for k in [m for m in sys.modules if m == "kw_pkg" or m.startswith("kw_pkg.")]:
            sys.modules.pop(k, None)


def test_transport_buffers_header_reads_in_chunks() -> None:
    frame = _encode_frame({"jsonrpc": "2.0", "id": 1, "result": {"ok": True}})

    class _CountingReader(io.RawIOBase):
        def __init__(self, data: bytes) -> None:
            self._buf = io.BytesIO(data)
            self.read_calls = 0

        def readable(self) -> bool:
            return True

        def read(self, size: int = -1) -> bytes:
            self.read_calls += 1
            return self._buf.read(size)

    reader = _CountingReader(frame)
    transport = SyncRpcTransport.connect_stdio(reader=reader, writer=io.BytesIO())
    assert transport.call("ping", {}) == {"ok": True}
    assert reader.read_calls <= 2


def test_transport_stdio_redirects_print_and_restores_stdout(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    class _FakeTextStream:
        def __init__(self) -> None:
            self.buffer = io.BytesIO()
            self.chunks: list[str] = []

        def write(self, s: str) -> int:
            self.chunks.append(s)
            return len(s)

        def flush(self) -> None:
            pass

    fake_stdout = _FakeTextStream()
    fake_stderr = _FakeTextStream()
    monkeypatch.setattr(sys, "stdout", fake_stdout)
    monkeypatch.setattr(sys, "stderr", fake_stderr)

    reply = _encode_frame({"jsonrpc": "2.0", "id": 1, "result": {"ok": True}})
    transport = SyncRpcTransport.connect_stdio(reader=io.BytesIO(reply))
    try:
        print("user-log-line")
        assert transport.call("ping", {}) == {"ok": True}
    finally:
        transport.close()

    assert sys.stdout is fake_stdout
    assert "user-log-line" in "".join(fake_stderr.chunks)
    assert b"user-log-line" not in fake_stdout.buffer.getvalue()
    assert b"Content-Length:" in fake_stdout.buffer.getvalue()


def test_transport_wait_for_event_times_out_on_os_pipe() -> None:
    read_fd, write_fd = os.pipe()
    reader = os.fdopen(read_fd, "rb", buffering=0)
    writer = io.BytesIO()
    transport = SyncRpcTransport.connect_stdio(reader=reader, writer=writer)
    try:
        started = time.monotonic()
        with pytest.raises(TimeoutError):
            transport.wait_for_event("never.fires", timeout=0.15)
        elapsed = time.monotonic() - started
        assert elapsed < 1.5
    finally:
        transport.close()
        reader.close()
        os.close(write_fd)


def test_shared_tensor_closes_file_if_mmap_fails(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    backing = tmp_path / "tensor.bin"
    backing.write_bytes(b"\x00" * 64)
    closed_flags: list[bool] = []
    real_open = open

    class _TrackingFile:
        def __init__(self, inner: Any) -> None:
            self._inner = inner

        def fileno(self) -> int:
            return self._inner.fileno()

        def close(self) -> None:
            closed_flags.append(True)
            self._inner.close()

    def _fake_open(path: Any, mode: str = "r", *args: Any, **kwargs: Any) -> Any:
        if Path(path) == backing:
            return _TrackingFile(real_open(path, mode, *args, **kwargs))
        return real_open(path, mode, *args, **kwargs)

    def _failing_mmap(*args: Any, **kwargs: Any) -> Any:
        raise OSError("simulated mmap failure")

    monkeypatch.setattr("builtins.open", _fake_open)
    monkeypatch.setattr(mmap, "mmap", _failing_mmap)

    ref = TensorRef(
        lease_id="lease_fail",
        map_kind="file",
        map_path=str(backing),
        offset_bytes=0,
        byte_length=64,
        dtype="u8",
        shape=(64,),
        read_only=True,
    )
    with pytest.raises(OSError, match="simulated mmap failure"):
        SharedTensor(ref)

    assert closed_flags == [True]


def test_transport_cross_thread_send_cancel_and_timeout() -> None:
    read_fd, write_fd = os.pipe()
    reader = os.fdopen(read_fd, "rb", buffering=0)
    writer_buf = io.BytesIO()
    write_ready = threading.Event()
    captured_ids: list[int] = []
    sent_payloads: list[dict[str, Any]] = []

    class _CapturingWriter(io.RawIOBase):
        def writable(self) -> bool:
            return True

        def write(self, b: Any) -> int:
            raw = bytes(b)
            writer_buf.write(raw)
            body = raw.split(b"\r\n\r\n", 1)[1]
            msg = json.loads(body.decode("utf-8"))
            sent_payloads.append(msg)
            if msg.get("method") == "$/cancelRequest":
                write_ready.set()
            return len(raw)

    transport = SyncRpcTransport.connect_stdio(reader=reader, writer=_CapturingWriter())

    def _cancel_from_other_thread(req_id: int) -> None:
        captured_ids.append(req_id)

        def _worker() -> None:
            time.sleep(0.03)
            transport.send_cancel(req_id)
            assert write_ready.wait(timeout=1.0)
            reply = _encode_frame(
                {"jsonrpc": "2.0", "id": req_id, "error": {"code": -32003, "message": "cancelled"}}
            )
            os.write(write_fd, reply)

        threading.Thread(target=_worker, daemon=True).start()

    try:
        with pytest.raises(VivariumCancelledError):
            transport.call(
                "compute.simulate_slow",
                {"durationMs": 10000},
                on_request_id=_cancel_from_other_thread,
            )
        assert captured_ids == [1]
        assert any(
            m.get("method") == "$/cancelRequest" and m["params"]["id"] == 1
            for m in sent_payloads
        )

        # Also verify cancel_event triggers $/cancelRequest automatically.
        ev = threading.Event()

        def _cancel_via_event() -> None:
            time.sleep(0.03)
            ev.set()
            time.sleep(0.05)
            reply = _encode_frame(
                {"jsonrpc": "2.0", "id": 2, "error": {"code": -32003, "message": "cancelled"}}
            )
            os.write(write_fd, reply)

        threading.Thread(target=_cancel_via_event, daemon=True).start()
        with pytest.raises(VivariumCancelledError):
            transport.call("compute.simulate_slow", {"durationMs": 10000}, cancel_event=ev)
        assert any(
            m.get("method") == "$/cancelRequest" and m["params"]["id"] == 2
            for m in sent_payloads
        )

        # Also verify call(..., timeout=...) sends $/cancelRequest and raises TimeoutError.
        def _reply_cancel_for_timeout() -> None:
            deadline = time.monotonic() + 2.0
            while time.monotonic() < deadline:
                if any(
                    m.get("method") == "$/cancelRequest" and m.get("params", {}).get("id") == 3
                    for m in sent_payloads
                ):
                    break
                time.sleep(0.005)
            reply = _encode_frame(
                {"jsonrpc": "2.0", "id": 3, "error": {"code": -32003, "message": "cancelled"}}
            )
            os.write(write_fd, reply)

        threading.Thread(target=_reply_cancel_for_timeout, daemon=True).start()
        with pytest.raises(TimeoutError):
            transport.call("compute.simulate_slow", {"durationMs": 10000}, timeout=0.05)
        assert any(
            m.get("method") == "$/cancelRequest" and m["params"]["id"] == 3
            for m in sent_payloads
        )
    finally:
        transport.close()
        reader.close()
        os.close(write_fd)


def test_shared_tensor_supports_files_smaller_than_64_bytes(tmp_path: Path) -> None:
    import numpy as np

    backing = tmp_path / "tiny.bin"
    backing.write_bytes(b"\x00" * 16)
    ref = TensorRef(
        lease_id="lease_tiny",
        map_kind="file",
        map_path=str(backing),
        offset_bytes=0,
        byte_length=16,
        dtype="f64",
        shape=(2,),
        read_only=False,
    )
    with SharedTensor(ref) as tensor:
        mv = tensor.as_memoryview()
        mv[0] = 3.5
        mv[1] = 7.25
        del mv
        arr = tensor.as_numpy()
        assert np.allclose(arr, np.array([3.5, 7.25], dtype=np.float64))
        del arr


def test_shared_tensor_close_does_not_mask_body_exception(tmp_path: Path) -> None:
    backing = tmp_path / "exc.bin"
    backing.write_bytes(b"\x00" * 16)
    ref = TensorRef(
        lease_id="lease_exc",
        map_kind="file",
        map_path=str(backing),
        offset_bytes=0,
        byte_length=16,
        dtype="f64",
        shape=(2,),
        read_only=False,
    )

    def _broken_release(_lease_id: str) -> None:
        raise EOFError("host disconnected")

    with pytest.raises(RuntimeError, match="domain failure"), SharedTensor(
        ref, release_callback=_broken_release
    ):
        raise RuntimeError("domain failure")


def test_emitter_many_long_types_and_hyphenated_docstrings_are_ruff_clean(tmp_path: Path) -> None:
    import shutil
    import subprocess

    long_names = [
        "AlphaSimulationConfigurationDto",
        "BetaSimulationConfigurationDto",
        "GammaSimulationConfigurationDto",
        "DeltaSimulationConfigurationDto",
        "EpsilonSimulationConfigurationDto",
        "ZetaSimulationConfigurationDto",
        "EtaSimulationConfigurationDto",
        "ThetaSimulationConfigurationDto",
        "IotaSimulationConfigurationDto",
        "KappaSimulationConfigurationDto",
        "LambdaSimulationConfigurationDto",
        "VeryLongBoundaryConditionConfigurationParameterDefinitionDto",
    ]
    hyphen_doc = (
        "Supports zero-copy shared-memory transfers across cross-platform-compatible "
        "desktop plugin hosts using lock-free single-writer ring-buffer IPC protocols."
    )
    schema: dict[str, Any] = {
        "schemaVersion": "1.0",
        "packageName": "large_sdk_pkg",
        "envPrefix": "LARGE_SDK_PKG",
        "appFolderName": "LargeSdkApp",
        "enums": [
            {
                "name": "WideBoundaryFlags",
                "summary": hyphen_doc,
                "members": [{"name": "Max", "value": 18446744073709551615}],
            }
        ],
        "dtos": [
            {
                "name": name,
                "summary": hyphen_doc,
                "fields": [
                    {
                        "cSharpName": "Value",
                        "wireName": "value",
                        "pythonName": "value",
                        "type": {"kind": "int", "nullable": False},
                        "hasDefault": False,
                    }
                ],
            }
            for name in long_names
        ],
        "methods": [
            {
                "method": "ops.execute_long_pipeline",
                "namespace": "ops",
                "actionName": "execute_long_pipeline",
                "kind": "query",
                "summary": hyphen_doc,
                "parameters": [
                    {
                        "cSharpName": "Config",
                        "wireName": "config",
                        "pythonName": "config",
                        "type": {
                            "kind": "dto",
                            "targetName": long_names[-1],
                            "nullable": False,
                        },
                        "hasDefault": False,
                    }
                ],
                "returnType": {
                    "kind": "dto",
                    "targetName": long_names[-1],
                    "nullable": False,
                },
            }
        ],
        "events": [],
    }

    pkg_dir = emit_python_sdk(schema, tmp_path)
    for fname in ("__init__.py", "__init__.pyi", "types.py", "types.pyi"):
        text = (pkg_dir / fname).read_text(encoding="utf-8")
        for line in text.splitlines():
            assert len(line) <= 100, f"{fname} line too long ({len(line)}): {line}"

    types_py = (pkg_dir / "types.py").read_text(encoding="utf-8")
    assert "cross-platform-compatible" in types_py
    assert "Max = 18446744073709551615" in types_py

    ruff_bin = shutil.which("ruff")
    if ruff_bin:
        config_path = Path(__file__).resolve().parents[2] / "python" / "pyproject.toml"
        res = subprocess.run(
            [ruff_bin, "check", "--config", str(config_path), str(pkg_dir)],
            capture_output=True,
            text=True,
            check=False,
        )
        assert res.returncode == 0, res.stdout + res.stderr

    ty_bin = shutil.which("ty")
    if ty_bin:
        env = dict(os.environ)
        env["PYTHONPATH"] = str(tmp_path)
        res = subprocess.run(
            [ty_bin, "check", "--error-on-warning", str(pkg_dir)],
            capture_output=True,
            text=True,
            env=env,
            check=False,
        )
        assert res.returncode == 0, res.stdout + res.stderr


def test_codegen_wraps_long_annotations_and_collection_comprehensions(tmp_path: Path) -> None:
    import shutil
    import subprocess

    long_dto = "VeryLongBoundaryConditionConfigurationParameterDefinitionDto"
    schema: dict[str, Any] = {
        "schemaVersion": "1.0",
        "packageName": "long_wrap_pkg",
        "envPrefix": "LONG_WRAP_PKG",
        "appFolderName": "LongWrapApp",
        "enums": [],
        "dtos": [
            {
                "name": long_dto,
                "fields": [
                    {
                        "cSharpName": "Value",
                        "wireName": "value",
                        "pythonName": "value",
                        "type": {"kind": "int", "nullable": False},
                        "hasDefault": False,
                    }
                ],
            },
            {
                "name": "LongCollectionContainerDto",
                "fields": [
                    {
                        "cSharpName": "RequiredBoundaryConditionDictionary",
                        "wireName": "requiredBoundaryConditionDictionary",
                        "pythonName": "required_boundary_condition_dictionary",
                        "type": {
                            "kind": "dict",
                            "elementType": {
                                "kind": "dto",
                                "targetName": long_dto,
                                "nullable": False,
                            },
                            "nullable": False,
                        },
                        "hasDefault": False,
                    },
                    {
                        "cSharpName": "OptionalBoundaryConditionItems",
                        "wireName": "optionalBoundaryConditionItems",
                        "pythonName": "optional_boundary_condition_items",
                        "type": {
                            "kind": "array",
                            "elementType": {
                                "kind": "dto",
                                "targetName": long_dto,
                                "nullable": False,
                            },
                            "nullable": True,
                        },
                        "hasDefault": True,
                        "defaultPythonLiteral": "None",
                    },
                ],
            },
        ],
        "methods": [
            {
                "method": "ops.list_long",
                "namespace": "ops",
                "actionName": "list_long",
                "kind": "query",
                "parameters": [
                    {
                        "cSharpName": "Container",
                        "wireName": "container",
                        "pythonName": "container",
                        "type": {
                            "kind": "dto",
                            "targetName": "LongCollectionContainerDto",
                            "nullable": False,
                        },
                        "hasDefault": False,
                    },
                    {
                        "cSharpName": "ExtraBoundaryConditionItems",
                        "wireName": "extraBoundaryConditionItems",
                        "pythonName": "extra_boundary_condition_items",
                        "type": {
                            "kind": "array",
                            "elementType": {
                                "kind": "dto",
                                "targetName": long_dto,
                                "nullable": False,
                            },
                            "nullable": True,
                        },
                        "hasDefault": True,
                        "defaultPythonLiteral": "None",
                    },
                ],
                "returnType": {
                    "kind": "array",
                    "elementType": {
                        "kind": "dto",
                        "targetName": long_dto,
                        "nullable": False,
                    },
                    "nullable": False,
                },
            }
        ],
        "events": [],
    }

    pkg_dir = emit_python_sdk(schema, tmp_path)
    for fname in ("__init__.py", "__init__.pyi", "types.py", "types.pyi"):
        text = (pkg_dir / fname).read_text(encoding="utf-8")
        for line in text.splitlines():
            assert len(line) <= 100, f"{fname} line too long ({len(line)}): {line}"

    sys.path.insert(0, str(tmp_path))
    try:
        mod = importlib.import_module("long_wrap_pkg")
        raw = {
            "requiredBoundaryConditionDictionary": {"a": {"value": 7}},
            "optionalBoundaryConditionItems": [{"value": 9}],
        }
        container = mod.LongCollectionContainerDto.from_wire(raw)
        assert container.to_wire() == raw
        assert mod.LongCollectionContainerDto.from_wire(
            {"requiredBoundaryConditionDictionary": {"k": {"value": 1}}}
        ).optional_boundary_condition_items is None
    finally:
        sys.path.remove(str(tmp_path))
        for k in [m for m in sys.modules if m == "long_wrap_pkg" or m.startswith("long_wrap_pkg.")]:
            sys.modules.pop(k, None)

    ruff_bin = shutil.which("ruff")
    if ruff_bin:
        config_path = Path(__file__).resolve().parents[2] / "python" / "pyproject.toml"
        res = subprocess.run(
            [ruff_bin, "check", "--config", str(config_path), str(pkg_dir)],
            capture_output=True,
            text=True,
            check=False,
        )
        assert res.returncode == 0, res.stdout + res.stderr

    ty_bin = shutil.which("ty")
    if ty_bin:
        env = dict(os.environ)
        env["PYTHONPATH"] = str(tmp_path)
        res = subprocess.run(
            [ty_bin, "check", "--error-on-warning", str(pkg_dir)],
            capture_output=True,
            text=True,
            env=env,
            check=False,
        )
        assert res.returncode == 0, res.stdout + res.stderr


def test_transport_partial_raw_write_loops_until_complete() -> None:
    class _PartialWriter(io.RawIOBase):
        def __init__(self, max_chunk: int = 7) -> None:
            self.max_chunk = max_chunk
            self.data = bytearray()
            self.calls = 0

        def writable(self) -> bool:
            return True

        def write(self, b: Any) -> int:
            chunk = bytes(b)[: self.max_chunk]
            self.data.extend(chunk)
            self.calls += 1
            return len(chunk)

    writer = _PartialWriter(max_chunk=7)
    resp_body = json.dumps({"jsonrpc": "2.0", "id": 1, "result": {"ok": True}}).encode("utf-8")
    resp_frame = f"Content-Length: {len(resp_body)}\r\n\r\n".encode("ascii") + resp_body
    transport = SyncRpcTransport(io.BytesIO(resp_frame), writer, close_streams=False)
    try:
        res = transport.call("echo.large", {"text": "A" * 256})
        assert res == {"ok": True}
        assert writer.calls > 10
        header_end = writer.data.index(b"\r\n\r\n")
        header = writer.data[:header_end].decode("ascii")
        body = writer.data[header_end + 4 :]
        content_len = int(header.split(":", 1)[1].strip())
        assert len(body) == content_len
        sent = json.loads(body.decode("utf-8"))
        assert sent["params"]["text"] == "A" * 256
    finally:
        transport.close()


def test_transport_rejects_reentrant_listener_calls_and_unexpected_event_id() -> None:
    from vivarium_sdk_core import VivariumError
    ev_body = json.dumps(
        {
            "jsonrpc": "2.0",
            "method": "rpc.event",
            "params": {"topic": "progress", "payload": {"pct": 50}},
        }
    ).encode("utf-8")
    resp_body = json.dumps({"jsonrpc": "2.0", "id": 1, "result": {"done": True}}).encode("utf-8")
    wire = (
        f"Content-Length: {len(ev_body)}\r\n\r\n".encode("ascii")
        + ev_body
        + f"Content-Length: {len(resp_body)}\r\n\r\n".encode("ascii")
        + resp_body
    )
    transport = SyncRpcTransport(io.BytesIO(wire), io.BytesIO(), close_streams=False)
    listener_errors: list[str] = []

    def _listener(_ev: Any) -> None:
        with pytest.raises(VivariumError, match="Re-entrant RPC call"):
            transport.call("inner.query", {})
        with pytest.raises(VivariumError, match="Re-entrant wait_for_event"):
            transport.wait_for_event(timeout=0.1)
        listener_errors.append("checked")

    transport.add_event_listener(_listener)
    try:
        res = transport.call("outer.cmd", {})
        assert res == {"done": True}
        assert listener_errors == ["checked"]
    finally:
        transport.close()

    # Unexpected response frame carrying "id" during wait_for_event must raise VivariumError.
    unexpected = f"Content-Length: {len(resp_body)}\r\n\r\n".encode("ascii") + resp_body
    transport2 = SyncRpcTransport(io.BytesIO(unexpected), io.BytesIO(), close_streams=False)
    try:
        with pytest.raises(VivariumError, match="unexpected JSON-RPC response frame"):
            transport2.wait_for_event(timeout=0.5)
    finally:
        transport2.close()


def test_discovery_sorts_by_parsed_utc_timestamp(tmp_path: Path) -> None:
    from datetime import UTC, datetime, timedelta, timezone

    sess_dir = tmp_path / "SortApp" / "sessions"
    sess_dir.mkdir(parents=True)
    pid = os.getpid()
    base = datetime.now(UTC).replace(microsecond=0) + timedelta(seconds=10)
    jst = timezone(timedelta(hours=9))
    entries = [
        ("older_z", base.strftime("%Y-%m-%dT%H:%M:%SZ")),
        ("newer_frac", (base + timedelta(milliseconds=500)).strftime("%Y-%m-%dT%H:%M:%S.%fZ")),
        ("oldest_jst", (base - timedelta(seconds=1)).astimezone(jst).isoformat()),
        ("newest_utc", (base + timedelta(seconds=1)).isoformat()),
    ]
    for inst_id, started in entries:
        (sess_dir / f"{pid}_{inst_id}.json").write_text(
            json.dumps(
                {
                    "pid": pid,
                    "instanceId": inst_id,
                    "packageName": "sort_app",
                    "transport": "named_pipe" if os.name == "nt" else "unix_socket",
                    "endpoint": "\\\\.\\pipe\\dummy" if os.name == "nt" else str(tmp_path),
                    "token": "tok",
                    "windowTitle": None,
                    "startedAtUtc": started,
                }
            ),
            encoding="utf-8",
        )

    found = discover_sessions("SortApp", session_base_dir=tmp_path)
    assert [r.instance_id for r in found] == [
        "newest_utc",
        "newer_frac",
        "older_z",
        "oldest_jst",
    ]


def test_transport_rx_cursor_handles_many_frames_and_eof_states() -> None:
    from vivarium_sdk_core import VivariumError
    frames = bytearray()
    count = 300
    for i in range(count):
        body = json.dumps(
            {
                "jsonrpc": "2.0",
                "method": "rpc.event",
                "params": {"topic": "tick", "payload": {"i": i}},
            }
        ).encode("utf-8")
        frames.extend(f"Content-Length: {len(body)}\r\n\r\n".encode("ascii"))
        frames.extend(body)

    transport = SyncRpcTransport(io.BytesIO(bytes(frames)), io.BytesIO(), close_streams=False)
    try:
        for expected in range(count):
            ev = transport.wait_for_event("tick", timeout=1.0)
            assert ev.payload == {"i": expected}
        with pytest.raises(EOFError, match="closed the RPC connection"):
            transport.wait_for_event("tick", timeout=0.2)
    finally:
        transport.close()

    # Oversized header after reading an initial valid frame (non-zero _rx_pos).
    ok_body = json.dumps(
        {"jsonrpc": "2.0", "method": "rpc.event", "params": {"topic": "t", "payload": {}}}
    ).encode("utf-8")
    stream_bytes = (
        f"Content-Length: {len(ok_body)}\r\n\r\n".encode("ascii")
        + ok_body
        + (b"X-Pad: " + b"A" * 17000)
    )
    transport2 = SyncRpcTransport(io.BytesIO(stream_bytes), io.BytesIO(), close_streams=False)
    try:
        assert transport2.wait_for_event("t", timeout=0.5).topic == "t"
        with pytest.raises(VivariumError, match="exceeded 16384 bytes"):
            transport2.wait_for_event("t", timeout=0.5)
    finally:
        transport2.close()


def test_discovery_ignores_nonexistent_xdg_runtime_dir(
    monkeypatch: pytest.MonkeyPatch,
    tmp_path: Path,
) -> None:
    import getpass
    import tempfile
    from types import SimpleNamespace

    missing_dir = tmp_path / "missing_xdg"
    existing_dir = tmp_path / "existing_xdg"
    existing_dir.mkdir()
    user = os.environ.get("USER") or getpass.getuser()
    expected_fallback = Path(tempfile.gettempdir()) / f"vivarium-{user}" / "MyApp" / "sessions"

    fake_os = SimpleNamespace(name="posix", environ=os.environ)
    monkeypatch.setattr(_discovery, "os", fake_os)
    monkeypatch.setenv("XDG_RUNTIME_DIR", str(missing_dir))
    assert _discovery.get_session_directory("MyApp") == expected_fallback

    monkeypatch.setenv("XDG_RUNTIME_DIR", str(existing_dir))
    assert _discovery.get_session_directory("MyApp") == existing_dir / "MyApp" / "sessions"


def test_async_client_double_cancel_holds_io_lock_until_worker_finishes() -> None:
    import asyncio
    from collections.abc import Callable

    from vivarium_sdk_core import AsyncBaseVivariumClient

    entered = threading.Event()
    state_lock = threading.Lock()
    state: dict[str, Any] = {"worker_active": False, "events": []}

    class _SlowCancelTransport(SyncRpcTransport):
        def __init__(self) -> None:
            super().__init__(io.BytesIO(), io.BytesIO(), close_streams=False)

        def call(
            self,
            method: str,
            params: dict[str, Any] | None = None,
            *,
            timeout: float | None = None,
            cancel_event: threading.Event | None = None,
            on_request_id: Callable[[int], None] | None = None,
        ) -> Any:
            _ = (params, timeout, on_request_id)
            if method == "slow.op":
                with state_lock:
                    state["worker_active"] = True
                    state["events"].append("slow_start")
                entered.set()
                assert cancel_event is not None
                assert cancel_event.wait(timeout=2.0)
                time.sleep(0.08)
                with state_lock:
                    state["events"].append("slow_end")
                    state["worker_active"] = False
                raise VivariumCancelledError(-32005, "cancelled")

            with state_lock:
                assert not state["worker_active"], "fast.op entered while slow.op was active"
                state["events"].append("fast_ok")
            return {"ok": True}

    async def _scenario() -> None:
        transport = _SlowCancelTransport()
        client = AsyncBaseVivariumClient(transport)
        try:
            t1 = asyncio.create_task(client._run_rpc_call("slow.op", {}))
            await asyncio.to_thread(entered.wait, 2.0)

            t1.cancel()
            await asyncio.sleep(0.01)
            t1.cancel()

            t2 = asyncio.create_task(client._run_rpc_call("fast.op", {}))
            with pytest.raises(asyncio.CancelledError):
                await t1

            with state_lock:
                assert not state["worker_active"]

            assert await t2 == {"ok": True}
            assert state["events"] == ["slow_start", "slow_end", "fast_ok"]
        finally:
            transport.close()

    asyncio.run(_scenario())


def test_codegen_long_identifiers_and_unordered_defaults_pass_ruff_and_ty(tmp_path: Path) -> None:
    import shutil
    import subprocess

    default_field = "defaulted_" + "d" * 54
    dict_field = "mapping_" + "m" * 50
    array_field = "items_" + "i" * 62
    nullable_dto_field = "nested_" + "n" * 63
    long_action = "execute_" + "a" * 80

    schema: dict[str, Any] = {
        "schemaVersion": "1.0",
        "packageName": "long_edge_py",
        "envPrefix": "LONG_EDGE_PY",
        "appFolderName": "LongEdgePy",
        "enums": [],
        "dtos": [
            {
                "name": "InnerDto",
                "summary": "Nested DTO.",
                "fields": [
                    {
                        "cSharpName": "Value",
                        "wireName": "value",
                        "pythonName": "value",
                        "type": {"kind": "int", "nullable": False},
                        "hasDefault": False,
                    }
                ],
            },
            {
                "name": "LongDto",
                "summary": "Stress DTO for wrapping and field ordering.",
                "fields": [
                    {
                        "cSharpName": "DefaultedFirst",
                        "wireName": default_field,
                        "pythonName": default_field,
                        "type": {"kind": "str", "nullable": False},
                        "hasDefault": True,
                        "defaultPythonLiteral": '"fallback"',
                    },
                    {
                        "cSharpName": "LongDict",
                        "wireName": dict_field,
                        "pythonName": dict_field,
                        "type": {
                            "kind": "dict",
                            "nullable": False,
                            "elementType": {"kind": "int", "nullable": False},
                        },
                        "hasDefault": False,
                    },
                    {
                        "cSharpName": "LongArray",
                        "wireName": array_field,
                        "pythonName": array_field,
                        "type": {
                            "kind": "array",
                            "nullable": False,
                            "elementType": {
                                "kind": "dto",
                                "targetName": "InnerDto",
                                "nullable": False,
                            },
                        },
                        "hasDefault": False,
                    },
                    {
                        "cSharpName": "LongNullableDto",
                        "wireName": nullable_dto_field,
                        "pythonName": nullable_dto_field,
                        "type": {"kind": "dto", "targetName": "InnerDto", "nullable": True},
                        "hasDefault": False,
                    },
                ],
            },
        ],
        "methods": [
            {
                "method": f"longApi.{long_action}",
                "namespace": "longApi",
                "actionName": long_action,
                "kind": "command",
                "summary": "Long action header test.",
                "parameters": [],
                "returnType": None,
            }
        ],
        "events": [],
    }

    pkg_dir = emit_python_sdk(schema, tmp_path)
    repo_root = Path(__file__).resolve().parents[2]
    ruff_bin = shutil.which("ruff")
    ty_bin = shutil.which("ty")
    assert ruff_bin is not None, "ruff not found on PATH"
    assert ty_bin is not None, "ty not found on PATH"

    ruff_res = subprocess.run(
        [ruff_bin, "check", "--config", str(repo_root / "python" / "pyproject.toml"), str(pkg_dir)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert ruff_res.returncode == 0, ruff_res.stdout + ruff_res.stderr

    ty_env = dict(os.environ)
    ty_env["PYTHONPATH"] = str(tmp_path)
    ty_res = subprocess.run(
        [ty_bin, "check", "--error-on-warning", str(pkg_dir)],
        capture_output=True,
        text=True,
        env=ty_env,
        check=False,
    )
    assert ty_res.returncode == 0, ty_res.stdout + ty_res.stderr

    sys.path.insert(0, str(tmp_path))
    try:
        mod = importlib.import_module("long_edge_py")
        raw = {
            dict_field: {"a": 1},
            array_field: [{"value": 2}],
            nullable_dto_field: {"value": 3},
        }
        dto = mod.LongDto.from_wire(raw)
        assert getattr(dto, default_field) == "fallback"
        assert dto.to_wire()[default_field] == "fallback"
        assert dto.to_wire()[dict_field] == {"a": 1}
    finally:
        sys.path.remove(str(tmp_path))
        for key in [m for m in sys.modules if m == "long_edge_py" or m.startswith("long_edge_py.")]:
            sys.modules.pop(key, None)


def test_cpp_test_host_sdk_parity_with_python_codegen(tmp_path: Path) -> None:
    import subprocess

    repo_root = Path(__file__).resolve().parents[2]
    cpp_bin_env = os.environ.get("VIVARIUM_CPP_TEST_HOST_BIN")
    cpp_bin: Path | None = Path(cpp_bin_env) if cpp_bin_env else None
    if cpp_bin is None:
        exe_name = "vivarium_cpp_test_host.exe" if os.name == "nt" else "vivarium_cpp_test_host"
        candidates: list[Path] = []
        for build_root in (repo_root / "artifacts" / "cpp-build", repo_root / "cpp" / "build"):
            if build_root.is_dir():
                candidates.extend(p for p in build_root.rglob(exe_name) if p.is_file())
        candidates.sort(key=lambda c: c.stat().st_mtime, reverse=True)
        cpp_bin = candidates[0] if candidates else None

    if cpp_bin is None or not cpp_bin.is_file():
        pytest.skip("vivarium_cpp_test_host binary is not built.")

    schema_path = tmp_path / "vivarium.cpp.schema.json"
    cpp_sdk = tmp_path / "sdk_cpp"
    py_sdk = tmp_path / "sdk_py"

    subprocess.run([str(cpp_bin), "--emit-schema", str(schema_path)], check=True)
    subprocess.run([str(cpp_bin), "--emit-sdk", str(cpp_sdk)], check=True)

    schema_obj = json.loads(schema_path.read_text(encoding="utf-8"))
    emit_python_sdk(schema_obj, py_sdk)

    cpp_files = sorted(p.relative_to(cpp_sdk) for p in cpp_sdk.rglob("*") if p.is_file())
    py_files = sorted(p.relative_to(py_sdk) for p in py_sdk.rglob("*") if p.is_file())
    assert cpp_files == py_files
    diffs = [
        str(rel) for rel in cpp_files if (cpp_sdk / rel).read_bytes() != (py_sdk / rel).read_bytes()
    ]
    assert not diffs, diffs


def test_google_docstrings_emitted_in_py_and_pyi(tmp_path: Path) -> None:
    schema: dict[str, Any] = {
        "schemaVersion": "1.0",
        "packageName": "doc_pkg",
        "envPrefix": "DOC_PKG",
        "appFolderName": "DocApp",
        "enums": [
            {
                "name": "Mode",
                "summary": "Operating mode.",
                "members": [
                    {"name": "Fast", "value": 0, "summary": "Low-latency mode."},
                    {"name": "Exact", "value": 1, "summary": "High-accuracy mode."},
                ],
            }
        ],
        "dtos": [
            {
                "name": "ResultDto",
                "summary": "Computation result.",
                "fields": [
                    {
                        "cSharpName": "Score",
                        "wireName": "score",
                        "pythonName": "score",
                        "type": {"kind": "float", "nullable": False},
                        "hasDefault": False,
                        "summary": "Normalized score.",
                    }
                ],
            }
        ],
        "methods": [
            {
                "method": "ops.compute",
                "namespace": "ops",
                "actionName": "compute",
                "kind": "query",
                "summary": "Computes a score.",
                "returnSummary": "Computed result payload.",
                "parameters": [
                    {
                        "cSharpName": "Factor",
                        "wireName": "factor",
                        "pythonName": "factor",
                        "type": {"kind": "float", "nullable": False},
                        "hasDefault": False,
                        "summary": "Input scaling factor.",
                    }
                ],
                "returnType": {"kind": "dto", "targetName": "ResultDto", "nullable": False},
            }
        ],
        "events": [],
    }
    pkg_dir = emit_python_sdk(schema, tmp_path)
    for rel in ("__init__.py", "__init__.pyi"):
        text = (pkg_dir / rel).read_text(encoding="utf-8")
        assert "Args:" in text
        assert "factor: Input scaling factor." in text
        assert "Returns:" in text
        assert "ResultDto: Computed result payload." in text
        assert "Raises:" in text
    for rel in ("types.py", "types.pyi"):
        text = (pkg_dir / rel).read_text(encoding="utf-8")
        assert "Attributes:" in text
        assert "Fast: Low-latency mode." in text
        assert '"""Low-latency mode."""' in text
        assert "score: Normalized score." in text
        assert '"""Normalized score."""' in text


def test_transport_bounded_queue_listener_removal_and_isolation() -> None:
    events = [
        _encode_frame(
            {
                "jsonrpc": "2.0",
                "method": "rpc.event",
                "params": {"topic": "tick", "payload": {"n": i}},
            }
        )
        for i in range(5)
    ]
    ok_frame = _encode_frame({"jsonrpc": "2.0", "id": 1, "result": True})
    transport = SyncRpcTransport.connect_stdio(
        reader=io.BytesIO(b"".join(events) + ok_frame),
        writer=io.BytesIO(),
        max_buffered_events=3,
    )

    seen_good: list[int] = []
    seen_removed: list[int] = []

    def bad_listener(_ev: Any) -> None:
        raise RuntimeError("listener bug")

    def removable_listener(ev: Any) -> None:
        seen_removed.append(int(ev.payload["n"]))

    def good_listener(ev: Any) -> None:
        seen_good.append(int(ev.payload["n"]))

    transport.add_event_listener(bad_listener)
    transport.add_event_listener(removable_listener)
    transport.add_event_listener(good_listener)
    transport.remove_event_listener(removable_listener)

    assert transport.call("ping", {}) is True
    assert seen_removed == []
    assert seen_good == [0, 1, 2, 3, 4]
    drained = transport.drain_events("tick")
    assert [int(e.payload["n"]) for e in drained] == [2, 3, 4]


@pytest.mark.parametrize(
    "raw_frame",
    [
        b"X-Header: 1\r\n\r\n{}",
        b"Content-Length: nope\r\n\r\n{}",
        b"Content-Length: -5\r\n\r\n",
        b"Content-Length: 99999\r\n\r\n{}",
        b"Content-Length: 2\r\n\r\n\xff\xfe",
        b"Content-Length: 5\r\n\r\n{bad}",
    ],
)
def test_transport_rejects_malformed_frames_with_protocol_error(raw_frame: bytes) -> None:
    from vivarium_sdk_core import VivariumProtocolError

    transport = SyncRpcTransport.connect_stdio(
        reader=io.BytesIO(raw_frame),
        writer=io.BytesIO(),
        max_frame_bytes=1024,
    )
    with pytest.raises(VivariumProtocolError):
        transport.call("ping", {})


def test_transport_propagates_error_data_field() -> None:
    err_frame = _encode_frame(
        {
            "jsonrpc": "2.0",
            "id": 1,
            "error": {
                "code": -32002,
                "message": "Name is empty.",
                "data": {"field": "name", "reason": "empty"},
            },
        }
    )
    transport = SyncRpcTransport.connect_stdio(reader=io.BytesIO(err_frame), writer=io.BytesIO())
    with pytest.raises(VivariumValidationError) as exc_info:
        transport.call("scene.create_object", {"name": ""})
    assert exc_info.value.data == {"field": "name", "reason": "empty"}


def test_client_timeout_context_is_scoped_and_async_task_isolated() -> None:
    import asyncio

    from vivarium_sdk_core import AsyncBaseVivariumClient, BaseVivariumClient

    class DummySyncClient(BaseVivariumClient):
        pass

    class DummyAsyncClient(AsyncBaseVivariumClient):
        pass

    sync_client = DummySyncClient(
        SyncRpcTransport.connect_stdio(reader=io.BytesIO(), writer=io.BytesIO()),
        default_timeout=10.0,
    )
    assert sync_client._resolve_call_options()[0] == 10.0
    with sync_client.timeout(2.5):
        assert sync_client._resolve_call_options()[0] == 2.5
        with sync_client.with_options(timeout=0.5):
            assert sync_client._resolve_call_options()[0] == 0.5
        assert sync_client._resolve_call_options()[0] == 2.5
    assert sync_client._resolve_call_options()[0] == 10.0

    async def run_async() -> tuple[float | None, float | None]:
        aclient = DummyAsyncClient(
            SyncRpcTransport.connect_stdio(reader=io.BytesIO(), writer=io.BytesIO()),
            default_timeout=8.0,
        )

        async def worker(val: float, delay: float) -> float | None:
            with aclient.timeout(val):
                await asyncio.sleep(delay)
                return aclient._resolve_call_options()[0]

        r1, r2 = await asyncio.gather(worker(1.0, 0.03), worker(3.0, 0.01))
        return r1, r2

    assert asyncio.run(run_async()) == (1.0, 3.0)


@pytest.mark.parametrize(
    ("dtype", "item_size"),
    [
        ("bool", 1),
        ("i8", 1),
        ("u8", 1),
        ("i16", 2),
        ("u16", 2),
        ("f16", 2),
        ("i32", 4),
        ("u32", 4),
        ("f32", 4),
        ("i64", 8),
        ("u64", 8),
        ("f64", 8),
    ],
)
def test_shared_tensor_supports_all_twelve_dtypes(
    tmp_path: Path, dtype: str, item_size: int
) -> None:
    buf_path = tmp_path / f"tensor_{dtype}.bin"
    byte_len = 4 * item_size
    buf_path.write_bytes(b"\x00" * byte_len)
    ref = TensorRef(
        lease_id=f"lease-{dtype}",
        map_kind="file",
        map_path=str(buf_path),
        offset_bytes=0,
        byte_length=byte_len,
        dtype=dtype,
        shape=(2, 2),
        read_only=False,
    )
    with SharedTensor(ref, release_callback=lambda _lid: None) as tensor:
        if dtype == "f16" and sys.version_info < (3, 12):
            from vivarium_sdk_core import VivariumSharedMemoryError

            with pytest.raises(VivariumSharedMemoryError, match="Python 3.12"):
                tensor.as_memoryview()
        else:
            mv = tensor.as_memoryview()
            try:
                assert mv.shape == (2, 2)
            finally:
                mv.release()
        arr = tensor.as_numpy()
        assert arr.shape == (2, 2)
        assert arr.itemsize == item_size
        del arr
