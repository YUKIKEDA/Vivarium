"""Base synchronous and async clients powering generated Vivarium Python SDK packages."""

from __future__ import annotations

import asyncio
import contextlib
import threading
from collections.abc import Callable
from types import TracebackType
from typing import Any, Self

from ._errors import VivariumTransactionError
from ._shm import SharedTensor, TensorRef
from ._transaction import AsyncTransactionScope, TransactionScope
from ._transport import SyncRpcTransport, VivariumEventMessage


async def _drain_cancelled_worker(task: asyncio.Task[Any]) -> None:
    while not task.done():
        try:
            await asyncio.shield(task)
        except asyncio.CancelledError:
            continue
        except Exception:
            return


class BaseVivariumClient:
    """Base client providing command/query dispatch, transactions, shared memory, and events."""

    def __init__(self, transport: SyncRpcTransport) -> None:
        self._transport = transport
        self._active_transaction: TransactionScope | None = None

    @property
    def host_info(self) -> dict[str, Any]:
        """Returns host metadata negotiated during ``rpc.handshake``."""
        return self._transport.host_info

    def __enter__(self) -> Self:
        return self

    def __exit__(
        self,
        exc_type: type[BaseException] | None,
        exc_val: BaseException | None,
        exc_tb: TracebackType | None,
    ) -> None:
        self.close()

    def close(self) -> None:
        """Closes the underlying RPC connection."""
        self._transport.close()

    def ping(self) -> dict[str, Any]:
        """Pings the host and returns host process metadata."""
        res = self._transport.call("rpc.ping", {})
        return res if isinstance(res, dict) else {}

    def get_schema(self) -> dict[str, Any]:
        """Fetches the live ``vivarium.schema.json`` contract from the connected host."""
        res = self._transport.call("rpc.schema", {})
        return res if isinstance(res, dict) else {}

    def transaction(
        self,
        label: str = "Python Transaction",
        *,
        interactive: bool = False,
    ) -> TransactionScope:
        """Opens a transaction grouping commands into a single Undo/Redo step."""
        return TransactionScope(self, label, interactive=interactive)

    def open_tensor(self, ref: TensorRef, *, auto_release: bool = True) -> SharedTensor:
        """Opens a ``TensorRef`` buffer for zero-copy ``memoryview`` or ``numpy`` access."""
        release_cb: Callable[[str], object] | None = (
            self.release_tensor if auto_release else None
        )
        return SharedTensor(ref, release_callback=release_cb)

    def release_tensor(self, lease_id: str) -> bool:
        """Explicitly releases a host shared-memory lease by ``lease_id``."""
        res = self._transport.call("rpc.shm.release", {"leaseId": lease_id})
        return bool(res.get("released")) if isinstance(res, dict) else False

    def add_event_listener(self, callback: Callable[[VivariumEventMessage], None]) -> None:
        """Registers a listener callback invoked when ``rpc.event`` notifications arrive."""
        self._transport.add_event_listener(callback)

    def drain_events(self, topic: str | None = None) -> list[VivariumEventMessage]:
        """Drains any queued host events without blocking."""
        return self._transport.drain_events(topic)

    def wait_for_event(
        self,
        topic: str | None = None,
        *,
        timeout: float | None = 5.0,
    ) -> VivariumEventMessage:
        """Blocks until a host event matching ``topic`` (or any topic if ``None``) arrives."""
        return self._transport.wait_for_event(topic, timeout=timeout)

    def _call_command(
        self,
        method: str,
        params: dict[str, Any],
        *,
        has_result: bool = False,
    ) -> Any:
        active_tx = self._active_transaction
        if active_tx is not None and not active_tx.interactive:
            if has_result:
                raise VivariumTransactionError(
                    -32004,
                    f"Result-returning command '{method}' cannot be buffered; "
                    "use app.transaction(..., interactive=True).",
                )
            active_tx.enqueue_void_command(method, params)
            return None

        return self._transport.call(method, params)

    def _call_query(self, method: str, params: dict[str, Any]) -> Any:
        active_tx = self._active_transaction
        if active_tx is not None and not active_tx.interactive:
            raise VivariumTransactionError(
                -32004,
                f"Query '{method}' cannot run inside a buffered transaction; "
                "use app.transaction(..., interactive=True).",
            )
        return self._transport.call(method, params)


class AsyncBaseVivariumClient:
    """
    Async client wrapper over :class:`SyncRpcTransport` for ``asyncio`` and Jupyter environments.

    Serializes in-flight I/O via ``asyncio.Lock`` and offloads blocking pipe/socket calls via
    ``asyncio.to_thread`` so the event loop never stalls and idle clients hold zero threads.
    """

    def __init__(self, transport: SyncRpcTransport) -> None:
        self._transport = transport
        self._io_lock = asyncio.Lock()
        self._active_transaction: AsyncTransactionScope | None = None

    @property
    def host_info(self) -> dict[str, Any]:
        """Returns host metadata negotiated during ``rpc.handshake``."""
        return self._transport.host_info

    async def __aenter__(self) -> Self:
        return self

    async def __aexit__(
        self,
        exc_type: type[BaseException] | None,
        exc_val: BaseException | None,
        exc_tb: TracebackType | None,
    ) -> None:
        await self.aclose()

    def close(self) -> None:
        """Closes the underlying RPC connection synchronously."""
        self._transport.close()

    async def aclose(self) -> None:
        """Closes the underlying RPC connection without blocking the event loop."""
        await asyncio.to_thread(self._transport.close)

    async def ping(self) -> dict[str, Any]:
        """Pings the host and returns host process metadata."""
        res = await self._run_rpc_call("rpc.ping", {})
        return res if isinstance(res, dict) else {}

    async def get_schema(self) -> dict[str, Any]:
        """Fetches the live ``vivarium.schema.json`` contract from the connected host."""
        res = await self._run_rpc_call("rpc.schema", {})
        return res if isinstance(res, dict) else {}

    def transaction(
        self,
        label: str = "Python Transaction",
        *,
        interactive: bool = False,
    ) -> AsyncTransactionScope:
        """Opens an async transaction grouping commands into a single Undo/Redo step."""
        return AsyncTransactionScope(self, label, interactive=interactive)

    def open_tensor(self, ref: TensorRef, *, auto_release: bool = True) -> SharedTensor:
        """
        Opens a ``TensorRef`` buffer supporting both ``async with`` and sync ``with``.

        Prefer ``async with`` inside ``asyncio`` code so lease release runs asynchronously
        under the client I/O lock instead of blocking the event-loop thread via sync ``with``.
        """
        if not auto_release:
            return SharedTensor(ref)
        return SharedTensor(
            ref,
            release_callback=self._release_tensor_sync,
            async_release_callback=self.release_tensor,
        )

    async def release_tensor(self, lease_id: str) -> bool:
        """Explicitly releases a host shared-memory lease by ``lease_id``."""
        res = await self._run_rpc_call("rpc.shm.release", {"leaseId": lease_id})
        return bool(res.get("released")) if isinstance(res, dict) else False

    def add_event_listener(self, callback: Callable[[VivariumEventMessage], None]) -> None:
        """Registers an event listener dispatched on the active event loop thread when possible."""
        try:
            loop: asyncio.AbstractEventLoop | None = asyncio.get_running_loop()
        except RuntimeError:
            loop = None

        def _dispatch(ev: VivariumEventMessage) -> None:
            if loop is not None and not loop.is_closed():
                with contextlib.suppress(RuntimeError):
                    loop.call_soon_threadsafe(callback, ev)
                return
            callback(ev)

        self._transport.add_event_listener(_dispatch)

    def drain_events(self, topic: str | None = None) -> list[VivariumEventMessage]:
        """Drains any queued host events without blocking."""
        return self._transport.drain_events(topic)

    async def wait_for_event(
        self,
        topic: str | None = None,
        *,
        timeout: float | None = 5.0,
    ) -> VivariumEventMessage:
        """Waits asynchronously until a host event matching ``topic`` arrives."""
        async with self._io_lock:
            cancel_ev = threading.Event()
            task = asyncio.create_task(
                asyncio.to_thread(
                    self._transport.wait_for_event,
                    topic,
                    timeout=timeout,
                    cancel_event=cancel_ev,
                )
            )
            try:
                return await asyncio.shield(task)
            except asyncio.CancelledError:
                cancel_ev.set()
                await _drain_cancelled_worker(task)
                raise

    def _release_tensor_sync(self, lease_id: str) -> bool:
        res = self._transport.call("rpc.shm.release", {"leaseId": lease_id})
        return bool(res.get("released")) if isinstance(res, dict) else False

    async def _run_rpc_call(
        self,
        method: str,
        params: dict[str, Any] | None = None,
        *,
        timeout: float | None = None,
    ) -> Any:
        async with self._io_lock:
            cancel_ev = threading.Event()
            task = asyncio.create_task(
                asyncio.to_thread(
                    self._transport.call,
                    method,
                    params,
                    timeout=timeout,
                    cancel_event=cancel_ev,
                )
            )
            try:
                return await asyncio.shield(task)
            except asyncio.CancelledError:
                cancel_ev.set()
                await _drain_cancelled_worker(task)
                raise

    async def _call_command(
        self,
        method: str,
        params: dict[str, Any],
        *,
        has_result: bool = False,
    ) -> Any:
        active_tx = self._active_transaction
        if active_tx is not None and not active_tx.interactive:
            if has_result:
                raise VivariumTransactionError(
                    -32004,
                    f"Result-returning command '{method}' cannot be buffered; "
                    "use async with app.transaction(..., interactive=True).",
                )
            active_tx.enqueue_void_command(method, params)
            return None

        return await self._run_rpc_call(method, params)

    async def _call_query(self, method: str, params: dict[str, Any]) -> Any:
        active_tx = self._active_transaction
        if active_tx is not None and not active_tx.interactive:
            raise VivariumTransactionError(
                -32004,
                f"Query '{method}' cannot run inside a buffered transaction; "
                "use async with app.transaction(..., interactive=True).",
            )
        return await self._run_rpc_call(method, params)
