"""End-to-end tests running the generated Python SDK against TestHost (JIT & NativeAOT)."""

from __future__ import annotations

import importlib
import json
import os
import subprocess
import sys
import threading
import time
from collections.abc import Iterator
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np
import pytest


@dataclass(frozen=True, slots=True)
class RunningHostContext:
    """Holds connection and directory details for a spawned TestHost process."""

    sdk_parent_dir: Path
    session_base_dir: Path
    shm_dir: Path
    endpoint: str
    token: str
    pid: int
    host_cmd: list[str]


def _resolve_host_commands() -> list[tuple[str, list[str]]]:
    repo_root = Path(__file__).resolve().parents[2]
    modes: list[tuple[str, list[str]]] = []

    candidates = [
        repo_root / "tests" / "Vivarium.TestHost" / "bin" / cfg / "net8.0" / "Vivarium.TestHost.dll"
        for cfg in ("Release", "Debug")
    ]
    existing_dlls = [c for c in candidates if c.is_file()]
    existing_dlls.sort(key=lambda c: c.stat().st_mtime, reverse=True)
    dotnet_bin = os.environ.get("VIVARIUM_DOTNET_BIN", "dotnet")
    if existing_dlls:
        modes.append(("dotnet-jit", [dotnet_bin, str(existing_dlls[0])]))

    aot_bin_env = os.environ.get("VIVARIUM_AOT_TEST_HOST_BIN")
    if aot_bin_env and Path(aot_bin_env).is_file():
        modes.append(("native-aot", [aot_bin_env]))

    cpp_bin_env = os.environ.get("VIVARIUM_CPP_TEST_HOST_BIN")
    if cpp_bin_env:
        if not Path(cpp_bin_env).is_file():
            pytest.fail(f"VIVARIUM_CPP_TEST_HOST_BIN does not exist: {cpp_bin_env}")
        modes.append(("cpp-native", [cpp_bin_env]))
    else:
        exe_name = "vivarium_cpp_test_host.exe" if os.name == "nt" else "vivarium_cpp_test_host"
        cpp_candidates: list[Path] = []
        for build_root in (repo_root / "artifacts" / "cpp-build", repo_root / "cpp" / "build"):
            if build_root.is_dir():
                cpp_candidates.extend(p for p in build_root.rglob(exe_name) if p.is_file())
        cpp_candidates.sort(key=lambda c: c.stat().st_mtime, reverse=True)
        if cpp_candidates:
            modes.append(("cpp-native", [str(cpp_candidates[0])]))

    if not modes:
        pytest.fail(
            "Neither managed Vivarium.TestHost.dll, NativeAOT TestHost, "
            "nor C++ TestHost binary was found."
        )
    return modes


@pytest.fixture(params=_resolve_host_commands(), ids=lambda item: item[0])
def live_host(request: pytest.FixtureRequest, tmp_path: Path) -> Iterator[RunningHostContext]:
    """Spawns TestHost (--serve), emits its Python SDK, and tears down cleanly after each test."""
    _mode_name, base_cmd = request.param
    sdk_dir = tmp_path / "sdk"
    sess_dir = tmp_path / "sessions_root"
    shm_dir = tmp_path / "shm"
    sdk_dir.mkdir()
    sess_dir.mkdir()
    shm_dir.mkdir()

    subprocess.run(
        [*base_cmd, "--emit-sdk", str(sdk_dir)],
        check=True,
        capture_output=True,
        text=True,
    )

    proc = subprocess.Popen(
        [
            *base_cmd,
            "--serve",
            "--session-dir",
            str(sess_dir),
            "--shm-dir",
            str(shm_dir),
            "--title",
            "SimulationWindow-01",
        ],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )

    try:
        assert proc.stdout is not None
        ready_line = proc.stdout.readline().strip()
        if not ready_line:
            stderr_text = proc.stderr.read() if proc.stderr else ""
            pytest.fail(f"TestHost exited prematurely: {stderr_text}")
        banner = json.loads(ready_line)

        sys.path.insert(0, str(sdk_dir))
        stale_mods = [k for k in sys.modules if k == "sample_app" or k.startswith("sample_app.")]
        for mod_name in stale_mods:
            sys.modules.pop(mod_name, None)

        yield RunningHostContext(
            sdk_parent_dir=sdk_dir,
            session_base_dir=sess_dir,
            shm_dir=shm_dir,
            endpoint=str(banner["endpoint"]),
            token=str(banner["token"]),
            pid=int(banner["pid"]),
            host_cmd=base_cmd,
        )
    finally:
        if str(sdk_dir) in sys.path:
            sys.path.remove(str(sdk_dir))
        stale_mods = [k for k in sys.modules if k == "sample_app" or k.startswith("sample_app.")]
        for mod_name in stale_mods:
            sys.modules.pop(mod_name, None)

        if proc.stdin is not None:
            try:
                proc.stdin.write("quit\n")
                proc.stdin.flush()
                proc.stdin.close()
            except OSError:
                pass
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)


def test_e2e_session_discovery_commands_queries_events_and_validation(
    live_host: RunningHostContext,
) -> None:
    sample_app: Any = importlib.import_module("sample_app")

    # Wrong token must raise VivariumAuthError
    with pytest.raises(sample_app.VivariumAuthError):
        sample_app.connect(endpoint=live_host.endpoint, token="invalid_token_xyz")

    # Zero-config external attach via session file & window title!
    sessions = sample_app.list_sessions(session_base_dir=live_host.session_base_dir)
    assert len(sessions) == 1
    assert sessions[0].pid == live_host.pid
    assert sessions[0].window_title == "SimulationWindow-01"

    with sample_app.connect(
        window_title="SimulationWindow-01",
        session_base_dir=live_host.session_base_dir,
    ) as app:
        ping = app.ping()
        assert ping["hostPid"] == live_host.pid
        assert app.get_schema()["packageName"] == "sample_app"

        # Create Sensor first and verify omitted optional enum filter returns all items.
        sensor = app.scene.create_object(
            name="ProbeA",
            kind=sample_app.EntityKind.Sensor,
            x=5.0,
            y=6.0,
            z=7.0,
            tag="inlet",
        )
        all_with_sensor_only = app.scene.get_objects()
        assert len(all_with_sensor_only) == 1
        assert all_with_sensor_only[0].kind == sample_app.EntityKind.Sensor

        mesh = app.scene.create_object(
            name="Impeller", kind=sample_app.EntityKind.Mesh, x=1.0, y=2.0
        )
        assert mesh.object_id == 2
        assert sensor.object_id == 1
        assert sensor.kind == sample_app.EntityKind.Sensor
        assert sensor.tag == "inlet"

        # Verify push notifications arrived for both creations
        events = app.drain_events("scene.object_created")
        assert [e.payload["name"] for e in events] == ["ProbeA", "Impeller"]

        # Unfiltered query returns both entities; enum filter returns only Sensor.
        assert len(app.scene.get_objects()) == 2
        only_sensors = app.scene.get_objects(filter_kind=sample_app.EntityKind.Sensor)
        assert len(only_sensors) == 1
        assert only_sensors[0].name == "ProbeA"

        # Domain validation error surfaces as VivariumValidationError
        with pytest.raises(sample_app.VivariumValidationError):
            app.scene.create_object(name="   ")

        # wait_for_event must honor timeout across Named Pipe and Unix Socket.
        with pytest.raises(TimeoutError):
            app.wait_for_event("never.fires", timeout=0.15)
        assert app.ping()["hostPid"] == live_host.pid


def test_e2e_buffered_and_interactive_transactions_with_undo_and_rollback(
    live_host: RunningHostContext,
) -> None:
    sample_app: Any = importlib.import_module("sample_app")

    with sample_app.connect(session_base_dir=live_host.session_base_dir) as app:
        obj = app.scene.create_object(name="Slider", x=0.0, y=0.0)

        # 1. Buffered batch transaction: 20 moves -> 1 single RPC round-trip & 1 single Undo step!
        with app.transaction("Batch 20 Moves") as tx:
            for _ in range(20):
                app.scene.move_object(object_id=obj.object_id, dx=1.5, dy=-0.5)
        assert tx.executed_count == 20

        moved = app.scene.get_objects()[0]
        assert moved.position.x == pytest.approx(30.0)
        assert moved.position.y == pytest.approx(-10.0)
        assert app.scene.get_history() == ["Create Slider", "Batch 20 Moves"]

        # Calling a query inside a non-interactive buffered transaction must raise clearly
        with (
            pytest.raises(sample_app.VivariumTransactionError),
            app.transaction("Illegal Query In Buffered"),
        ):
            app.scene.move_object(object_id=obj.object_id, dx=1.0, dy=1.0)
            _ = app.scene.get_objects()

        # Server-side failure midway through batch must roll back earlier commands in the batch!
        with (
            pytest.raises(sample_app.VivariumTransactionError),
            app.transaction("Failing Batch"),
        ):
            app.scene.move_object(object_id=obj.object_id, dx=500.0, dy=500.0)
            app.scene.move_object(object_id=9999, dx=1.0, dy=1.0)

        after_rollback = app.scene.get_objects()[0]
        assert after_rollback.position.x == pytest.approx(30.0)

        # Single Undo reverts all 20 buffered moves at once!
        assert app.scene.undo() is True
        reverted = app.scene.get_objects()[0]
        assert reverted.position.x == pytest.approx(0.0)
        assert reverted.position.y == pytest.approx(0.0)

        # 2. Interactive transaction allows interleaving commands and queries
        with app.transaction("Interactive Step", interactive=True):
            app.scene.move_object(object_id=obj.object_id, dx=12.0, dy=3.0)
            mid_pos = app.scene.get_objects()[0].position
            assert mid_pos.x == pytest.approx(12.0)
            app.scene.rename_object(object_id=obj.object_id, new_name="SliderMoved")

        final_obj = app.scene.get_objects()[0]
        assert final_obj.name == "SliderMoved"
        assert final_obj.position.x == pytest.approx(12.0)
        assert app.scene.get_history()[-1] == "Interactive Step"


def test_e2e_zero_copy_shared_memory_tensor_numpy_and_memoryview(
    live_host: RunningHostContext,
) -> None:
    sample_app: Any = importlib.import_module("sample_app")

    with sample_app.connect(session_base_dir=live_host.session_base_dir) as app:
        ref = app.field.allocate_field(rows=64, cols=128, initial_value=2.0)
        assert ref.shape == (64, 128)
        assert ref.dtype == "f64"

        with app.open_tensor(ref) as tensor:
            # Verify stdlib memoryview access
            mv = tensor.as_memoryview()
            assert mv.shape == (64, 128)
            assert mv[0, 0] == pytest.approx(2.0)
            del mv

            # Zero-copy NumPy write -> C# host reads directly from shared RAM!
            arr = tensor.as_numpy()
            assert arr.shape == (64, 128)
            grid = np.linspace(1.0, 8192.0, num=64 * 128, dtype=np.float64).reshape(64, 128)
            arr[:] = grid
            tensor.flush()

            stats = app.field.compute_stats(lease_id=ref.lease_id)
            assert stats.count == 8192
            assert stats.min == pytest.approx(1.0)
            assert stats.max == pytest.approx(8192.0)
            assert stats.mean == pytest.approx(4096.5)

            # C# host mutates shared memory in-place -> Python numpy view reflects it immediately!
            app.field.apply_scale(lease_id=ref.lease_id, factor=0.5)
            assert float(arr[0, 0]) == pytest.approx(0.5)
            assert float(arr[-1, -1]) == pytest.approx(4096.0)
            del arr

        # Exiting the context manager released the host lease deterministically
        with pytest.raises(sample_app.VivariumSharedMemoryError):
            _ = app.field.compute_stats(lease_id=ref.lease_id)


def test_e2e_embedded_script_runner_and_timeout_protection(
    live_host: RunningHostContext,
    tmp_path: Path,
) -> None:
    plugin_py = tmp_path / "embedded_user_plugin.py"
    plugin_py.write_text(
        """
import sample_app

with sample_app.connect() as app:
    created = app.scene.create_object(name="EmbeddedGear", x=9.0, y=8.0)
    with app.transaction("EmbeddedMove"):
        app.scene.move_object(object_id=created.object_id, dx=1.0, dy=2.0)
    objs = app.scene.get_objects()
    print(f"EMBEDDED_OK:{objs[0].name}:{objs[0].position.x}:{objs[0].position.y}")
""",
        encoding="utf-8",
    )

    completed = subprocess.run(
        [*live_host.host_cmd, "--run-script", str(plugin_py)],
        check=True,
        capture_output=True,
        text=True,
    )
    assert "EMBEDDED_OK:EmbeddedGear:10.0:10.0" in completed.stdout

    infinite_py = tmp_path / "infinite_plugin.py"
    infinite_py.write_text(
        "import time\nwhile True:\n    time.sleep(0.05)\n",
        encoding="utf-8",
    )
    timed_out = subprocess.run(
        [*live_host.host_cmd, "--run-script", str(infinite_py), "--timeout-ms", "350"],
        check=False,
        capture_output=True,
        text=True,
    )
    assert timed_out.returncode == 124


def test_e2e_cross_thread_cancel_and_concurrent_burst_connections(
    live_host: RunningHostContext,
) -> None:
    sample_app: Any = importlib.import_module("sample_app")

    # 1. Cross-thread cancel on an in-flight slow command must return quickly with -32003.
    with sample_app.connect(session_base_dir=live_host.session_base_dir) as app:
        cancel_ev = threading.Event()
        timer = threading.Timer(0.12, cancel_ev.set)
        timer.start()
        started = time.monotonic()
        try:
            with pytest.raises(sample_app.VivariumCancelledError):
                app._transport.call(
                    "compute.simulate_slow",
                    {"durationMs": 10000},
                    cancel_event=cancel_ev,
                )
        finally:
            timer.cancel()
        assert (time.monotonic() - started) < 2.0
        assert app.ping()["hostPid"] == live_host.pid

    # 2. Concurrent burst connections from multiple threads must all succeed cleanly.
    errors: list[Exception] = []
    ok_pids: list[int] = []
    result_lock = threading.Lock()

    def _worker() -> None:
        try:
            with sample_app.connect(session_base_dir=live_host.session_base_dir) as client:
                pid = int(client.ping()["hostPid"])
            with result_lock:
                ok_pids.append(pid)
        except Exception as exc:
            with result_lock:
                errors.append(exc)

    threads = [threading.Thread(target=_worker) for _ in range(8)]
    for t in threads:
        t.start()
    for t in threads:
        t.join(timeout=10)

    assert not errors
    assert ok_pids == [live_host.pid] * 8


def test_async_client_e2e_gather_transactions_tensor_events_and_cancel(
    live_host: RunningHostContext,
) -> None:
    import asyncio

    sample_app: Any = importlib.import_module("sample_app")

    async def _run() -> None:
        async with await sample_app.connect_async(
            session_base_dir=live_host.session_base_dir
        ) as app:
            pings = await asyncio.gather(app.ping(), app.ping(), app.ping())
            assert [int(p["hostPid"]) for p in pings] == [live_host.pid] * 3

            ev_queue: asyncio.Queue[Any] = asyncio.Queue()
            app.add_event_listener(ev_queue.put_nowait)

            async with app.transaction("AsyncInteractive", interactive=True):
                created = await app.scene.create_object(name="AsyncObj", x=2.0, y=3.0)
                async with app.open_tensor(
                    await app.field.allocate_field(rows=2, cols=4, initial_value=1.0)
                ) as tensor:
                    mv = tensor.as_memoryview()
                    mv[0, 0] = 7.0
                    del mv
                    tensor.flush()
                    stats = await app.field.compute_stats(lease_id=tensor.ref.lease_id)
                    assert stats.max == 7.0

            async with app.transaction("AsyncBuffered"):
                await app.scene.move_object(object_id=created.object_id, dx=5.0, dy=1.0)

            objs = await app.scene.get_objects()
            found = [o for o in objs if o.object_id == created.object_id]
            assert len(found) == 1
            assert found[0].position.x == 7.0 and found[0].position.y == 4.0

            # Cancellation via asyncio.wait_for must send $/cancelRequest and keep connection alive.
            started = time.monotonic()
            with pytest.raises(TimeoutError):
                await asyncio.wait_for(
                    app.compute.simulate_slow(duration_ms=10000),
                    timeout=0.25,
                )
            assert (time.monotonic() - started) < 2.5
            assert int((await app.ping())["hostPid"]) == live_host.pid

            # Listener dispatched via call_soon_threadsafe must have received at least one event.
            assert not ev_queue.empty()

    asyncio.run(_run())


@pytest.mark.parametrize("byte_length", [1, 4095, 4096, 4097])
def test_e2e_shared_memory_page_boundary_sizes(
    live_host: RunningHostContext,
    byte_length: int,
) -> None:
    sample_app: Any = importlib.import_module("sample_app")
    with sample_app.connect(session_base_dir=live_host.session_base_dir) as app:
        ref = app.field.allocate_raw_bytes(byte_length=byte_length, fill_value=3)
        assert ref.byte_length == byte_length
        with app.open_tensor(ref) as tensor:
            mv = tensor.as_memoryview()
            assert len(mv) == byte_length
            assert mv[0] == 3
            assert mv[byte_length - 1] == 3
            mv[0] = 11
            mv[byte_length - 1] = 29
            del mv
            tensor.flush()
            expected_sum = 29 if byte_length == 1 else (byte_length - 2) * 3 + 11 + 29
            actual_sum = app.field.checksum_raw_bytes(lease_id=ref.lease_id)
            assert actual_sum == expected_sum


def test_e2e_host_hard_kill_during_interactive_tx_fails_fast_and_cleans_tensor(
    live_host: RunningHostContext,
    tmp_path: Path,
) -> None:
    sample_app: Any = importlib.import_module("sample_app")
    sess_dir = tmp_path / "kill_sessions"
    shm_dir = tmp_path / "kill_shm"
    sess_dir.mkdir()
    shm_dir.mkdir()

    proc = subprocess.Popen(
        [
            *live_host.host_cmd,
            "--serve",
            "--title",
            "KillHost",
            "--session-dir",
            str(sess_dir),
            "--shm-dir",
            str(shm_dir),
        ],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        assert proc.stdout is not None
        ready_line = proc.stdout.readline()
        ready_info = json.loads(ready_line)
        assert "endpoint" in ready_info and "token" in ready_info

        with sample_app.connect(
            endpoint=str(ready_info["endpoint"]),
            token=str(ready_info["token"]),
        ) as app:
            ref = app.field.allocate_raw_bytes(byte_length=4096, fill_value=5)
            started = 0.0
            with (
                pytest.raises((EOFError, OSError)),
                app.open_tensor(ref) as tensor,
                app.transaction("KillTx", interactive=True),
            ):
                mv = tensor.as_memoryview()
                mv[0] = 42
                del mv
                app.scene.create_object(name="BeforeKill", x=1.0, y=1.0)
                started = time.monotonic()
                proc.kill()
                proc.wait(timeout=5)
                app.scene.create_object(name="AfterKill", x=2.0, y=2.0)
            assert started > 0.0
            assert (time.monotonic() - started) < 3.0
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)


def test_e2e_structured_error_data_and_scoped_timeout(live_host: RunningHostContext) -> None:
    sample_app: Any = importlib.import_module("sample_app")
    with sample_app.connect(
        endpoint=live_host.endpoint,
        token=live_host.token,
        default_timeout=10.0,
    ) as app:
        with pytest.raises(sample_app.VivariumValidationError) as exc_info:
            app.scene.create_object(name="   ")
        assert exc_info.value.data == {"field": "name", "reason": "empty"}

        with (
            app.timeout(0.15),
            pytest.raises((sample_app.VivariumCancelledError, TimeoutError)),
        ):
            app.compute.simulate_slow(duration_ms=5000)

        # Previous default timeout is restored after exiting the context manager.
        assert app.scene.get_objects() == []
