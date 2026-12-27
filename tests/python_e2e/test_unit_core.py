"""Unit tests for Vivarium Python SDK core modules and C++-compatible schema codegen."""

from __future__ import annotations

import importlib
import io
import json
import os
import sys
from pathlib import Path
from typing import Any

import pytest
from vivarium_codegen import emit_python_sdk
from vivarium_sdk_core import (
    SyncRpcTransport,
    VivariumAuthError,
    VivariumCancelledError,
    VivariumDiscoveryError,
    VivariumMethodNotFoundError,
    VivariumSharedMemoryError,
    VivariumTransactionError,
    VivariumValidationError,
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


def test_discovery_filters_dead_pids_and_respects_window_title(tmp_path: Path) -> None:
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

    # Live PID record (current process PID)
    live_pid = os.getpid()
    (sess_dir / f"{live_pid}_live.json").write_text(
        json.dumps(
            {
                "pid": live_pid,
                "instanceId": "live1",
                "packageName": "my_solver",
                "transport": "unix_socket",
                "endpoint": "/tmp/live.sock",
                "token": "live_tok",
                "windowTitle": "Case42 - MySolver",
                "startedAtUtc": "2026-12-27T11:00:00Z",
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
    assert ep == "/tmp/live.sock"
    assert tok == "live_tok"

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
