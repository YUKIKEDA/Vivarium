"""Cross-language E2E test suite for Vivarium v2 hosts and Python guest SDK."""

from __future__ import annotations

import asyncio
import concurrent.futures
import contextlib
import json
import os
import subprocess
import sys
import threading
import time
from collections.abc import Iterator
from pathlib import Path

import numpy as np
import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
GENERATED_PY_DIR = REPO_ROOT / "tests" / "e2e" / "generated" / "python"
if str(GENERATED_PY_DIR) not in sys.path:
    sys.path.insert(0, str(GENERATED_PY_DIR))

import e2e_app


def _resolve_hosts() -> list[tuple[str, list[str]]]:
    hosts: list[tuple[str, list[str]]] = []
    env_map = [
        ("rust", "VIVARIUM_E2E_RUST_HOST"),
        ("csharp-jit", "VIVARIUM_E2E_CSHARP_JIT_HOST"),
        ("csharp-aot", "VIVARIUM_E2E_CSHARP_AOT_HOST"),
        ("cpp", "VIVARIUM_E2E_CPP_HOST"),
        ("go", "VIVARIUM_E2E_GO_HOST"),
        ("typescript", "VIVARIUM_E2E_TS_HOST"),
    ]
    for label, env_key in env_map:
        raw = os.environ.get(env_key, "").strip()
        if raw:
            hosts.append((label, raw.split()))
    return hosts


HOST_ENTRIES = _resolve_hosts()


class RunningHost:
    def __init__(self, cmd: list[str], extra_args: list[str] | None = None) -> None:
        full_cmd = [*cmd, *(extra_args or [])]
        self.proc = subprocess.Popen(
            full_cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
        )
        assert self.proc.stdout is not None
        line = self.proc.stdout.readline().strip()
        if not line:
            stderr = self.proc.stderr.read() if self.proc.stderr else ""
            raise RuntimeError(f"Host {full_cmd} exited early. stderr={stderr}")
        info = json.loads(line)
        self.endpoint = str(info["endpoint"])
        self.token = str(info["token"])

    def stop(self) -> None:
        with contextlib.suppress(OSError, ValueError):
            if self.proc.stdin is not None:
                self.proc.stdin.write("\n")
                self.proc.stdin.flush()
                self.proc.stdin.close()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=5)


@pytest.fixture(params=HOST_ENTRIES, ids=[h[0] for h in HOST_ENTRIES])
def host(request: pytest.FixtureRequest) -> Iterator[RunningHost]:
    _label, cmd = request.param
    h = RunningHost(cmd)
    try:
        yield h
    finally:
        h.stop()


def test_crud_keyword_escape_bytes_and_typed_errors(host: RunningHost) -> None:
    with e2e_app.connect(endpoint=host.endpoint, token=host.token) as app:
        ping = app.ping()
        assert ping["packageName"] == "e2e_app"
        schema = app.schema()
        assert schema["schemaVersion"] == "2.0"

        ent = app.scene.create_entity(
            name="Cube",
            x=1.5,
            y=2.5,
            kind=e2e_app.EntityKind.Mesh,
            from_="pytest",
        )
        assert ent.id == 1
        assert ent.meta["from"] == "pytest"
        assert ent.pos.z == 0.0

        moved = app.scene.move_entity(id=ent.id, dx=10.0, dy=-0.5)
        assert moved.pos.x == 11.5 and moved.pos.y == 2.0

        raw = b"\x00\x01hello\xff"
        assert app.scene.echo_bytes(data=raw) == raw

        # Typed union error `throws SceneError`
        with pytest.raises(e2e_app.SceneErrorError) as exc_info:
            app.scene.move_entity(id=9999, dx=1.0, dy=1.0)
        assert isinstance(exc_info.value.detail, e2e_app.SceneErrorNotFound)
        assert exc_info.value.detail.id == 9999

        with pytest.raises(e2e_app.SceneErrorError) as exc_info2:
            app.scene.create_entity(name="   ", x=0.0, y=0.0)
        assert isinstance(exc_info2.value.detail, e2e_app.SceneErrorInvalidName)

        ev = app.poll_event(timeout=1.0)
        assert ev is not None
        assert ev[0] == e2e_app.Events.SCENE_ENTITY_CREATED
        assert ev[1]["entity"]["name"] == "Cube"


def test_transactions_batch_and_interactive(host: RunningHost) -> None:
    with e2e_app.connect(endpoint=host.endpoint, token=host.token) as app:
        # Batch commit
        with app.transaction("CreateTwo"):
            app.scene.create_entity(name="A", x=1.0, y=1.0)
            app.scene.create_entity(name="B", x=2.0, y=2.0)
        items = app.scene.list_entities()
        assert len(items) == 2

        # Batch rollback on mid-batch domain error
        with pytest.raises(e2e_app.VivariumTransactionError), app.transaction("FailMid"):
            app.scene.create_entity(name="Temp", x=0.0, y=0.0)
            app.scene.move_entity(id=9999, dx=1.0, dy=1.0)
        assert len(app.scene.list_entities()) == 2

        # Interactive tx supports mid-tx queries and explicit rollback
        with (
            pytest.raises(RuntimeError, match="abort"),
            app.transaction("InteractiveAbort", interactive=True),
        ):
            app.scene.create_entity(name="Ghost", x=9.0, y=9.0)
            assert len(app.scene.list_entities()) == 3
            raise RuntimeError("abort")
        assert len(app.scene.list_entities()) == 2

        # Queries inside batch tx raise immediately
        with pytest.raises(e2e_app.VivariumTransactionError), app.transaction("BadBatchQuery"):
            _ = app.scene.list_entities()


def test_progress_and_cancellation(host: RunningHost) -> None:
    with e2e_app.connect(endpoint=host.endpoint, token=host.token) as app:
        seen: list[float] = []
        done = app.scene.slow_task(steps=3, step_ms=20, on_progress=lambda p, _m: seen.append(p))
        assert done == 3
        assert len(seen) >= 1
        assert seen[-1] == pytest.approx(1.0)

        with pytest.raises((concurrent.futures.TimeoutError, e2e_app.VivariumCancelledError)):
            app.scene.slow_task(steps=50, step_ms=100, timeout=0.15)


def test_bidirectional_shared_memory_and_dlpack(host: RunningHost) -> None:
    with e2e_app.connect(endpoint=host.endpoint, token=host.token) as app:
        # Host -> Python TensorRef
        ref = app.shm.alloc_matrix(rows=2, cols=3, fill_value=2.5)
        with app.open_tensor(ref) as tensor:
            arr = tensor.as_numpy()
            assert arr.shape == (2, 3)
            assert float(arr.sum()) == pytest.approx(15.0)
            arr[0, 0] = 10.0
            tensor.flush()
            assert app.shm.sum_tensor(tensor=ref) == pytest.approx(22.5)

            # Pure-stdlib DLPack zero-copy interop with NumPy
            dl_arr = np.from_dlpack(tensor)
            assert dl_arr.shape == (2, 3)
            assert float(dl_arr[0, 0]) == pytest.approx(10.0)
            del dl_arr
            del arr

        # Python -> Host TensorRef (direct bidirectional alloc via rpc.shm.alloc)
        with app.alloc_tensor((4,), dtype="f32") as py_tensor:
            view = py_tensor.as_numpy()
            view[:] = np.array([1.0, 2.0, 3.0, 4.0], dtype=np.float32)
            del view
            py_tensor.flush()
            assert app.shm.sum_tensor(tensor=py_tensor.ref) == pytest.approx(10.0)

        # Host -> Python BlobRef and Python -> Host BlobRef
        bref = app.shm.alloc_text_blob(text="hello-vivarium")
        with app.open_blob(bref) as blob:
            assert blob.read_bytes() == b"hello-vivarium"

        payload = b"from-python-zero-copy"
        with app.alloc_blob(len(payload)) as py_blob:
            py_blob.write_bytes(payload)
            py_blob.flush()
            assert app.shm.read_text_blob(blob=py_blob.ref) == "from-python-zero-copy"


def test_cross_session_release_guard(host: RunningHost) -> None:
    with (
        e2e_app.connect(endpoint=host.endpoint, token=host.token) as app1,
        e2e_app.connect(endpoint=host.endpoint, token=host.token) as app2,
        app1.alloc_blob(64) as b1,
    ):
        with pytest.raises(e2e_app.VivariumSharedMemoryError):
            app2.release_shm(b1.ref.lease_id)
        b1.write_bytes(b"safe")
        b1.flush()
        assert app1.shm.read_text_blob(blob=b1.ref).startswith("safe")


def test_asyncio_client(host: RunningHost) -> None:
    async def _run() -> None:
        async with await e2e_app.connect_async(endpoint=host.endpoint, token=host.token) as app:
            async with app.transaction("AsyncBatch"):
                await app.scene.create_entity(name="AsyncNode", x=3.0, y=4.0)
            items = await app.scene.list_entities()
            assert len(items) == 1 and items[0].name == "AsyncNode"
            async with await app.alloc_tensor((2, 2), dtype="f32") as t:
                arr = t.as_numpy()
                arr.fill(3.0)
                del arr
                t.flush()
                assert await app.shm.sum_tensor(tensor=t.ref) == pytest.approx(12.0)

    asyncio.run(_run())


def test_parallel_queries(host: RunningHost) -> None:
    with (
        e2e_app.connect(endpoint=host.endpoint, token=host.token) as app1,
        e2e_app.connect(endpoint=host.endpoint, token=host.token) as app2,
    ):
        app1.scene.create_entity(name="Shared", x=0.0, y=0.0)
        results: list[int] = []
        errors: list[BaseException] = []

        def worker(client: e2e_app.Client) -> None:
            try:
                for _ in range(10):
                    results.append(len(client.scene.list_entities()))
            except BaseException as exc:  # noqa: BLE001
                errors.append(exc)

        t1 = threading.Thread(target=worker, args=(app1,))
        t2 = threading.Thread(target=worker, args=(app2,))
        t1.start()
        t2.start()
        t1.join(timeout=10)
        t2.join(timeout=10)
        assert not errors
        assert results == [1] * 20
        time.sleep(0.01)
