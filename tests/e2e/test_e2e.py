"""Cross-language E2E test suite for Vivarium hosts and Python guest SDK."""

from __future__ import annotations

import asyncio
import concurrent.futures
import contextlib
import gc
import json
import os
import struct
import subprocess
import sys
import threading
import time
from collections.abc import Iterator
from pathlib import Path
from typing import Any, cast

import numpy as np
import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
GENERATED_PY_DIR = REPO_ROOT / "tests" / "e2e" / "generated" / "python"
if str(GENERATED_PY_DIR) not in sys.path:
    sys.path.insert(0, str(GENERATED_PY_DIR))

import e2e_app


def _resolve_hosts() -> list[tuple[str, list[str]]]:
    """Collects enabled E2E host commands from ``VIVARIUM_E2E_*_HOST`` environment variables.

    Returns:
        List of ``(host_label, argv_command)`` tuples for configured hosts.
    """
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
    """Manages a spawned E2E host subprocess and parses its endpoint/token handshake line."""

    def __init__(self, cmd: list[str], extra_args: list[str] | None = None, label: str = "") -> None:
        self.label = label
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
        # Each E2E host prints exactly one JSON line containing endpoint and token once ready.
        line = self.proc.stdout.readline().strip()
        if not line:
            stderr = self.proc.stderr.read() if self.proc.stderr else ""
            raise RuntimeError(f"Host {full_cmd} exited early. stderr={stderr}")
        info = json.loads(line)
        self.endpoint = str(info["endpoint"])
        self.token = str(info["token"])

    def stop(self) -> None:
        """Signals the host subprocess to exit via stdin and terminates it if it hangs."""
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
    """Starts one fresh host process per parameterized language target for a test case.

    Args:
        request: Pytest fixture request supplying the ``(label, cmd)`` pair.

    Yields:
        Started ``RunningHost`` instance stopped automatically during teardown.
    """
    label, cmd = request.param
    h = RunningHost(cmd, label=label)
    try:
        yield h
    finally:
        h.stop()


def test_crud_keyword_escape_bytes_and_typed_errors(host: RunningHost) -> None:
    """Verifies CRUD RPCs, keyword escaping, raw bytes, typed union errors, and events.

    Args:
        host: Running host process fixture under test.
    """
    with e2e_app.connect(endpoint=host.endpoint, token=host.token) as app:
        ping = app.ping()
        assert ping["packageName"] == "e2e_app"
        schema = app.schema()
        assert schema["schemaVersion"] == "0.1"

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
    """Verifies atomic batch commit/rollback, interactive rollback, and batch query guard.

    Args:
        host: Running host process fixture under test.
    """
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
    """Verifies incremental ``$/progress`` callbacks and timeout-triggered cancellation.

    Args:
        host: Running host process fixture under test.
    """
    with e2e_app.connect(endpoint=host.endpoint, token=host.token) as app:
        seen: list[float] = []
        done = app.scene.slow_task(steps=3, step_ms=20, on_progress=lambda p, _m: seen.append(p))
        assert done == 3
        assert len(seen) >= 1
        assert seen[-1] == pytest.approx(1.0)

        with pytest.raises((concurrent.futures.TimeoutError, e2e_app.VivariumCancelledError)):
            app.scene.slow_task(steps=50, step_ms=100, timeout=0.15)


def test_bidirectional_shared_memory_and_dlpack(host: RunningHost) -> None:
    """Verifies host-to-guest and guest-to-host tensors, blobs, and DLPack zero-copy interop.

    Args:
        host: Running host process fixture under test.
    """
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
    """Ensures one guest session cannot release a shared-memory lease owned by another session.

    Args:
        host: Running host process fixture under test.
    """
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
    """Verifies the generated asyncio client supports transactions and shared-memory tensors.

    Args:
        host: Running host process fixture under test.
    """
    async def _run() -> None:
        """Executes async transaction and tensor assertions inside ``asyncio.run``."""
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
    """Verifies concurrent read-only queries across two guest sessions succeed cleanly.

    Args:
        host: Running host process fixture under test.
    """
    with (
        e2e_app.connect(endpoint=host.endpoint, token=host.token) as app1,
        e2e_app.connect(endpoint=host.endpoint, token=host.token) as app2,
    ):
        app1.scene.create_entity(name="Shared", x=0.0, y=0.0)
        results: list[int] = []
        errors: list[BaseException] = []

        def worker(client: e2e_app.Client) -> None:
            """Issues repeated entity list queries on ``client`` and captures any exception.

            Args:
                client: Connected synchronous E2E guest client.
            """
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


def test_packet_union_defaults_and_struct_error(host: RunningHost) -> None:
    """Verifies binary struct defaults, tagged unions, raw omitted fields, and struct errors.

    Args:
        host: Running host process fixture under test.
    """
    with e2e_app.connect(endpoint=host.endpoint, token=host.token) as app:
        pkt = e2e_app.BinaryPacket(
            payload=b"\x00\xff\xfe",
            chunks=[b"\x01\x02", b"\xf0"],
            extra=b"opt-bytes",
        )
        assert pkt.label == "pkt"
        assert pkt.tag_num == 42
        echoed = app.scene.echo_packet(packet=pkt, shape=e2e_app.ShapeSpecBox(w=2.0, h=3.0))
        assert echoed.label == "pkt:box:box"
        assert echoed.payload == b"\x00\xff\xfe"
        assert echoed.chunks == [b"\x01\x02", b"\xf0"]
        assert echoed.extra == b"opt-bytes"
        assert echoed.tag_num == 42

        # Send raw wire JSON omitting defaulted fields (`label`, `tag_num`, `chunks`, `extra`, `note`).
        raw_echo = cast(Any, app)._conn.call_raw(
            "scene.echo_packet",
            {
                "packet": {"payload": "AAEC"},
                "shape": {"kind": "Box", "w": 1.0, "h": 2.0},
            },
        )
        decoded_echo = e2e_app.BinaryPacket.from_wire(raw_echo)
        assert decoded_echo.label == "pkt:box:box"
        assert decoded_echo.payload == b"\x00\x01\x02"
        assert decoded_echo.chunks == []
        assert decoded_echo.extra is None
        assert decoded_echo.tag_num == 42

        # Method List<T> = [] default + struct error `throws QuotaError`.
        # All 6 runtimes (including TypeScript via bigint lossless JSON) preserve exact i64 precision.
        assert app.scene.check_quota(requested=10, tags=["a", "b"]) == 12
        limit = (1 << 53) + 1
        assert app.scene.check_quota(requested=limit) == limit
        with pytest.raises(e2e_app.QuotaErrorError) as exc_info:
            app.scene.check_quota(requested=limit + 8)
        assert exc_info.value.detail.limit == limit
        assert exc_info.value.detail.requested == limit + 8


def test_readonly_tensor_dlpack_and_host_owned_blob(host: RunningHost) -> None:
    """Verifies deferred release of read-only views and persistence of host-owned blobs.

    Args:
        host: Running host process fixture under test.
    """
    with e2e_app.connect(endpoint=host.endpoint, token=host.token) as app:
        ro_ref = app.shm.alloc_readonly_matrix(rows=2, cols=3, fill_value=1.5)
        assert ro_ref.blob.read_only is True
        assert ro_ref.blob.session_owned is True

        with app.open_tensor(ro_ref) as ro_t:
            arr_np = np.asarray(ro_t)
            assert arr_np.flags.writeable is False
            arr_dl = np.from_dlpack(ro_t)
            assert float(arr_dl.sum()) == pytest.approx(9.0)

        # Both zero-copy views must survive exiting the `with` block without BufferError.
        assert float(arr_np.sum()) == pytest.approx(9.0)
        assert float(arr_dl.sum()) == pytest.approx(9.0)
        del arr_np
        del arr_dl
        gc.collect()
        # Session-owned read-only tensor was auto-released once views were collected.
        assert app.release_shm(ro_ref.blob.lease_id) is False

        # Host-owned writable blob must NOT trigger -32005 on exit and must stay alive.
        href = app.shm.alloc_host_owned_blob(text="host-writable")
        assert href.read_only is False
        assert href.session_owned is False
        with app.open_blob(href) as hb:
            assert hb.read_bytes() == b"host-writable"
            hb.write_bytes(b"host-updated!")
            hb.flush()
        with app.open_blob(href) as hb2:
            assert hb2.read_bytes() == b"host-updated!"


def test_shm_offset_bounds_and_multi_session_isolation(host: RunningHost) -> None:
    """Verifies non-zero/unaligned/OOB offset_bytes handling, strides, and 2-session isolation.

    Args:
        host: Running host process fixture under test.
    """
    with e2e_app.connect(endpoint=host.endpoint, token=host.token) as app1:
        # Allocate 20 bytes holding 4 f32 values at aligned offset 4 and unaligned offset 1.
        tref = app1.shm.alloc_matrix(rows=1, cols=5, fill_value=0.0)
        with app1.open_blob(tref.blob) as blob:
            with blob.as_memoryview() as mv:
                mv[:] = b"\x00" * 20
                struct.pack_into("<4f", mv, 4, 1.0, 2.0, 3.0, 4.0)
            blob.flush()

            # Valid aligned non-zero offset slice `[4..20]` sums to 10.0.
            sub_ref = e2e_app.TensorRef(
                blob=e2e_app.BlobRef(
                    lease_id=tref.blob.lease_id,
                    map_kind=tref.blob.map_kind,
                    map_path=tref.blob.map_path,
                    offset_bytes=4,
                    byte_length=16,
                    read_only=False,
                    session_owned=True,
                ),
                dtype="f32",
                shape=[4],
                byte_strides=[4],
            )
            assert app1.shm.sum_tensor(tensor=sub_ref) == pytest.approx(10.0)

            # Non-contiguous byte_strides `[8]` selects every second float `[1.0, 3.0]`.
            strided_ref = e2e_app.TensorRef(
                blob=e2e_app.BlobRef(
                    lease_id=tref.blob.lease_id,
                    map_kind=tref.blob.map_kind,
                    map_path=tref.blob.map_path,
                    offset_bytes=4,
                    byte_length=16,
                    read_only=True,
                    session_owned=False,
                ),
                dtype="f32",
                shape=[2],
                byte_strides=[8],
            )
            with app1.open_tensor(strided_ref) as st:
                assert float(np.asarray(st).sum()) == pytest.approx(4.0)
                assert float(np.from_dlpack(st).sum()) == pytest.approx(4.0)

            # Valid unaligned non-zero offset slice `[1..17]` must not trap or misread.
            with blob.as_memoryview() as mv:
                struct.pack_into("<2f", mv, 1, 2.5, 4.5)
            blob.flush()
            unaligned_ref = e2e_app.TensorRef(
                blob=e2e_app.BlobRef(
                    lease_id=tref.blob.lease_id,
                    map_kind=tref.blob.map_kind,
                    map_path=tref.blob.map_path,
                    offset_bytes=1,
                    byte_length=8,
                    read_only=False,
                    session_owned=True,
                ),
                dtype="f32",
                shape=[2],
                byte_strides=[4],
            )
            assert app1.shm.sum_tensor(tensor=unaligned_ref) == pytest.approx(7.0)

            # Out-of-bounds offset + length must be rejected with SharedMemoryError (-32005).
            oob_ref = e2e_app.TensorRef(
                blob=e2e_app.BlobRef(
                    lease_id=tref.blob.lease_id,
                    map_kind=tref.blob.map_kind,
                    map_path=tref.blob.map_path,
                    offset_bytes=16,
                    byte_length=8,
                    read_only=False,
                    session_owned=True,
                ),
                dtype="f32",
                shape=[2],
                byte_strides=[4],
            )
            with pytest.raises(e2e_app.VivariumRpcError) as exc_oob:
                app1.shm.sum_tensor(tensor=oob_ref)
            assert exc_oob.value.code == -32005

            # Non-multiple-of-4 byte_length must be rejected.
            bad_len_ref = e2e_app.TensorRef(
                blob=e2e_app.BlobRef(
                    lease_id=tref.blob.lease_id,
                    map_kind=tref.blob.map_kind,
                    map_path=tref.blob.map_path,
                    offset_bytes=0,
                    byte_length=6,
                    read_only=False,
                    session_owned=True,
                ),
                dtype="f32",
                shape=[1],
                byte_strides=[4],
            )
            with pytest.raises(e2e_app.VivariumRpcError) as exc_len:
                app1.shm.sum_tensor(tensor=bad_len_ref)
            assert exc_len.value.code == -32005

            # Non-zero offset BlobRef text read works across all hosts.
            bref = app1.shm.alloc_text_blob(text="prefix:hello-slice")
            sub_blob = e2e_app.BlobRef(
                lease_id=bref.lease_id,
                map_kind=bref.map_kind,
                map_path=bref.map_path,
                offset_bytes=7,
                byte_length=11,
                read_only=False,
                session_owned=True,
            )
            assert app1.shm.read_text_blob(blob=sub_blob) == "hello-slice"

            # Second independent session cannot release session 1's lease.
            with e2e_app.connect(endpoint=host.endpoint, token=host.token) as app2:
                with pytest.raises(e2e_app.VivariumRpcError) as exc_cross:
                    app2.release_shm(bref.lease_id)
                assert exc_cross.value.code == -32005


def _canonicalize_schema(schema: dict[str, Any]) -> dict[str, Any]:
    """Normalizes field/member ordering and strips optional doc summaries for parity checks.

    Args:
        schema: Raw ``SchemaIr`` dictionary returned by ``app.schema()``.

    Returns:
        Canonical dictionary suitable for strict cross-host structural equality checks.
    """

    def norm_field(f: dict[str, Any]) -> dict[str, Any]:
        """Normalizes a single field or parameter descriptor."""
        out: dict[str, Any] = {"name": f["name"], "type": f["type"]}
        if "default" in f:
            out["default"] = f["default"]
        return out

    enums = sorted(
        (
            {
                "name": e["name"],
                "members": sorted(
                    ({"name": m["name"], "value": m["value"]} for m in e["members"]),
                    key=lambda x: x["value"],
                ),
            }
            for e in schema.get("enums", [])
        ),
        key=lambda x: x["name"],
    )
    structs = sorted(
        (
            {
                "name": s["name"],
                "fields": sorted((norm_field(f) for f in s["fields"]), key=lambda x: x["name"]),
            }
            for s in schema.get("structs", [])
        ),
        key=lambda x: x["name"],
    )
    unions = sorted(
        (
            {
                "name": u["name"],
                "variants": sorted(
                    (
                        {
                            "name": v["name"],
                            "fields": sorted(
                                (norm_field(f) for f in v.get("fields", [])),
                                key=lambda x: x["name"],
                            ),
                        }
                        for v in u["variants"]
                    ),
                    key=lambda x: x["name"],
                ),
            }
            for u in schema.get("unions", [])
        ),
        key=lambda x: x["name"],
    )
    methods = sorted(
        (
            {
                "wireName": m["wireName"],
                "namespace": m["namespace"],
                "name": m["name"],
                "kind": m["kind"],
                "params": sorted(
                    (norm_field(p) for p in m.get("params", [])),
                    key=lambda x: x["name"],
                ),
                "returnType": m.get("returnType"),
                "errorType": m.get("errorType"),
            }
            for m in schema.get("methods", [])
        ),
        key=lambda x: x["wireName"],
    )
    events = sorted(
        (
            {
                "topic": ev["topic"],
                "namespace": ev["namespace"],
                "name": ev["name"],
                "payloadType": ev["payloadType"],
            }
            for ev in schema.get("events", [])
        ),
        key=lambda x: x["topic"],
    )
    return {
        "schemaVersion": schema["schemaVersion"],
        "packageName": schema["packageName"],
        "envPrefix": schema["envPrefix"],
        "appFolder": schema["appFolder"],
        "enums": enums,
        "structs": structs,
        "unions": unions,
        "methods": methods,
        "events": events,
    }


def test_host_schema_ir_matches_canonical_contract(host: RunningHost) -> None:
    """Asserts every host's native contract emits the exact same normalized ``SchemaIr``.

    Args:
        host: Running host process fixture under test.
    """
    with e2e_app.connect(endpoint=host.endpoint, token=host.token) as app:
        actual = _canonicalize_schema(app.schema())
        assert actual["schemaVersion"] == "0.1"
        assert actual["packageName"] == "e2e_app"
        assert actual["envPrefix"] == "E2E_APP"
        assert actual["appFolder"] == "E2eApp"
        assert {e["name"] for e in actual["enums"]} == {"EntityKind"}
        assert {s["name"] for s in actual["structs"]} == {
            "BinaryPacket",
            "EntityCreated",
            "QuotaError",
            "SceneEntity",
            "Vec2",
        }
        assert {u["name"] for u in actual["unions"]} == {"SceneError", "ShapeSpec"}
        assert len(actual["methods"]) == 13
        assert len(actual["events"]) == 1
        by_name = {s["name"]: s for s in actual["structs"]}
        bp_fields = {f["name"]: f for f in by_name["BinaryPacket"]["fields"]}
        assert bp_fields["label"]["default"] == {"kind": "string", "value": "pkt"}
        assert bp_fields["chunks"]["default"] == {"kind": "empty_list"}
        assert bp_fields["extra"]["default"] == {"kind": "none"}
        assert bp_fields["tag_num"]["default"] == {"kind": "int", "value": 42}


def test_adversarial_inputs_preauth_and_query_burst(host: RunningHost) -> None:
    """Exercises malformed inputs, pre-handshake rejections, buffer views, and query bursts.

    Args:
        host: Running host process fixture under test.
    """
    from e2e_app import _errors, _runtime

    # 1. Raw pre-handshake malformed JSON and >16 KiB header flood must be rejected and closed.
    bad_transport = _runtime._open_transport(host.endpoint)
    try:
        bad_buf = bytearray()
        raw_bad = b"{broken-json"
        bad_transport.write_all(f"Content-Length: {len(raw_bad)}\r\n\r\n".encode("ascii") + raw_bad)
        resp_bytes = _runtime._read_lsp_frame(bad_transport, bad_buf)
        assert resp_bytes is not None
        resp = json.loads(resp_bytes.decode("utf-8"))
        assert resp["error"]["code"] == -32700
        try:
            trailing = _runtime._read_lsp_frame(bad_transport, bad_buf)
            assert trailing is None
        except (OSError, _errors.VivariumConnectionError):
            pass
    finally:
        bad_transport.close()

    hdr_transport = _runtime._open_transport(host.endpoint)
    try:
        hdr_buf = bytearray()
        flood = (b"X-Junk: " + b"a" * 2000 + b"\r\n") * 12 + b"Content-Length: 2\r\n\r\n{}"
        with contextlib.suppress(OSError, _errors.VivariumConnectionError):
            hdr_transport.write_all(flood)
        try:
            hdr_resp = _runtime._read_lsp_frame(hdr_transport, hdr_buf)
            if hdr_resp is not None:
                assert json.loads(hdr_resp.decode("utf-8"))["error"]["code"] == -32700
        except (OSError, _errors.VivariumConnectionError):
            pass
    finally:
        hdr_transport.close()

    with e2e_app.connect(endpoint=host.endpoint, token=host.token) as app:
        # 2. Malformed struct/BlobRef/TensorRef and explicit null on defaulted non-Option field -> -32602.
        for method, params in (
            ("scene.echo_packet", {"packet": {"label": None, "payload": "AA=="}, "shape": {"kind": "Box", "w": 1.0, "h": 1.0}}),
            ("shm.sum_tensor", {"tensor": {"blob": None, "dtype": "f32", "shape": [1], "byteStrides": [4]}}),
            ("shm.sum_tensor", {"tensor": "not-an-object"}),
        ):
            with pytest.raises(_errors.VivariumRpcError) as exc_info:
                cast(Any, app)._conn.call_raw(method, params)
            assert exc_info.value.code == -32602

        # 3. Non-contiguous and wrong-dtype TensorRef must return an RPC error cleanly without crashing.
        tref = app.shm.alloc_matrix(rows=2, cols=2, fill_value=1.0)
        try:
            bad_dtype_ref = e2e_app.TensorRef(
                blob=tref.blob,
                dtype="i32",
                shape=[2, 2],
                byte_strides=[8, 4],
            )
            with pytest.raises(_errors.VivariumRpcError):
                app.shm.sum_tensor(tensor=bad_dtype_ref)
            bad_stride_ref = e2e_app.TensorRef(
                blob=tref.blob,
                dtype="f32",
                shape=[2, 2],
                byte_strides=[16, 4],
            )
            with pytest.raises(_errors.VivariumRpcError):
                app.shm.sum_tensor(tensor=bad_stride_ref)

            # 4. Zero-copy write_bytes accepts bytearray and memoryview cleanly.
            with app.open_blob(tref.blob, release=False) as blob:
                blob.write_bytes(bytearray(struct.pack("<4f", 1.0, 2.0, 3.0, 4.0)))
                blob.flush()
            assert app.shm.sum_tensor(tensor=tref) == pytest.approx(10.0)
            with app.open_blob(tref.blob, release=False) as blob:
                blob.write_bytes(memoryview(struct.pack("<4f", 2.0, 3.0, 4.0, 5.0)))
                blob.flush()
            assert app.shm.sum_tensor(tensor=tref) == pytest.approx(14.0)
        finally:
            app.release_shm(tref.blob.lease_id)

        # 5. Burst of 32 concurrent read-only queries completes cleanly across bounded pools.
        def _run_query(_i: int) -> int:
            return len(app.scene.list_entities())

        with concurrent.futures.ThreadPoolExecutor(max_workers=16) as pool:
            results = list(pool.map(_run_query, range(32)))
        assert len(results) == 32
