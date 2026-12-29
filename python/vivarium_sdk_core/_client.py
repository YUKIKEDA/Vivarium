"""Base synchronous and async clients powering generated Vivarium Python SDK packages."""

from __future__ import annotations

import asyncio
import contextlib
import contextvars
import threading
from collections.abc import Callable, Generator
from types import TracebackType
from typing import Any, Self

from ._errors import VivariumTransactionError
from ._shm import SharedTensor, TensorRef
from ._transaction import AsyncTransactionScope, TransactionScope
from ._transport import SyncRpcTransport, VivariumEventMessage

_UNSET: Any = object()


def _validate_timeout(timeout: float | None) -> None:
    if timeout is not None and timeout < 0:
        raise ValueError("timeout must be non-negative or None.")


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

    def __init__(
        self,
        transport: SyncRpcTransport,
        *,
        default_timeout: float | None = None,
    ) -> None:
        """Initializes the synchronous client wrapper.

        Args:
            transport: Connected :class:`SyncRpcTransport` instance.
            default_timeout: Optional default RPC call timeout in seconds applied when no
                scoped :meth:`timeout` or :meth:`with_options` override is active.

        Raises:
            ValueError: If ``default_timeout`` is negative.
        """
        _validate_timeout(default_timeout)
        self._transport = transport
        self._default_timeout = default_timeout
        self._active_transaction: TransactionScope | None = None
        self._call_timeout_var: contextvars.ContextVar[Any] = contextvars.ContextVar(
            "vivarium_sync_call_timeout",
            default=_UNSET,
        )
        self._cancel_event_var: contextvars.ContextVar[threading.Event | None] = (
            contextvars.ContextVar("vivarium_sync_cancel_event", default=None)
        )

    @property
    def host_info(self) -> dict[str, Any]:
        """Host metadata negotiated during ``rpc.handshake``."""
        return self._transport.host_info

    @property
    def default_timeout(self) -> float | None:
        """Default RPC timeout in seconds, or ``None`` for no timeout."""
        return self._default_timeout

    @default_timeout.setter
    def default_timeout(self, value: float | None) -> None:
        _validate_timeout(value)
        self._default_timeout = value

    def __enter__(self) -> Self:
        return self

    def __exit__(
        self,
        exc_type: type[BaseException] | None,
        exc_val: BaseException | None,
        exc_tb: TracebackType | None,
    ) -> None:
        self.close()

    @contextlib.contextmanager
    def timeout(self, seconds: float | None) -> Generator[None, None, None]:
        """Temporarily overrides the RPC timeout for calls within the ``with`` block.

        Args:
            seconds: Timeout in seconds for calls inside this scope, or ``None`` to disable
                :attr:`default_timeout` within the scope.

        Yields:
            ``None`` while the scoped timeout override is active.

        Raises:
            ValueError: If ``seconds`` is negative.
        """
        _validate_timeout(seconds)
        tok = self._call_timeout_var.set(seconds)
        try:
            yield
        finally:
            self._call_timeout_var.reset(tok)

    @contextlib.contextmanager
    def with_options(
        self,
        *,
        timeout: float | None = _UNSET,
        cancel_event: threading.Event | None = _UNSET,
    ) -> Generator[None, None, None]:
        """Temporarily overrides per-call RPC options for calls within the ``with`` block.

        Args:
            timeout: Optional timeout override in seconds (``None`` disables the default).
            cancel_event: Optional ``threading.Event`` enabling cooperative cancellation.

        Yields:
            ``None`` while the scoped options are active.

        Raises:
            ValueError: If ``timeout`` is negative.
        """
        timeout_tok: contextvars.Token[Any] | None = None
        cancel_tok: contextvars.Token[threading.Event | None] | None = None
        if timeout is not _UNSET:
            _validate_timeout(timeout)
            timeout_tok = self._call_timeout_var.set(timeout)
        if cancel_event is not _UNSET:
            cancel_tok = self._cancel_event_var.set(cancel_event)
        try:
            yield
        finally:
            if cancel_tok is not None:
                self._cancel_event_var.reset(cancel_tok)
            if timeout_tok is not None:
                self._call_timeout_var.reset(timeout_tok)

    def _resolve_call_options(self) -> tuple[float | None, threading.Event | None]:
        scoped_timeout = self._call_timeout_var.get()
        effective_timeout: float | None = (
            self._default_timeout if scoped_timeout is _UNSET else scoped_timeout
        )
        return effective_timeout, self._cancel_event_var.get()

    def close(self) -> None:
        """Closes the underlying RPC connection."""
        self._transport.close()

    def ping(self) -> dict[str, Any]:
        """Pings the host and returns host process metadata.

        Returns:
            Dictionary containing host liveness and process metadata.
        """
        timeout, cancel_ev = self._resolve_call_options()
        res = self._transport.call("rpc.ping", {}, timeout=timeout, cancel_event=cancel_ev)
        return res if isinstance(res, dict) else {}

    def get_schema(self) -> dict[str, Any]:
        """Fetches the live ``vivarium.schema.json`` contract from the connected host.

        Returns:
            Decoded intermediate schema dictionary reported by the host.
        """
        timeout, cancel_ev = self._resolve_call_options()
        res = self._transport.call("rpc.schema", {}, timeout=timeout, cancel_event=cancel_ev)
        return res if isinstance(res, dict) else {}

    def transaction(
        self,
        label: str = "Python Transaction",
        *,
        interactive: bool = False,
    ) -> TransactionScope:
        """Opens a transaction grouping commands into a single Undo/Redo step.

        Args:
            label: Human-readable label shown in the host Undo/Redo history.
            interactive: When ``False``, buffers void commands and executes them in a single
                batch round-trip. When ``True``, opens an interactive server-side transaction.

        Returns:
            A :class:`TransactionScope` context manager.
        """
        return TransactionScope(self, label, interactive=interactive)

    def open_tensor(self, ref: TensorRef, *, auto_release: bool = True) -> SharedTensor:
        """Opens a ``TensorRef`` buffer for zero-copy ``memoryview`` or ``numpy`` access.

        Args:
            ref: Shared-memory descriptor returned by a host command or query.
            auto_release: When ``True``, releases the host lease when the context exits.

        Returns:
            A :class:`SharedTensor` context manager backed by OS shared memory.
        """
        release_cb: Callable[[str], object] | None = self.release_tensor if auto_release else None
        return SharedTensor(ref, release_callback=release_cb)

    def release_tensor(self, lease_id: str) -> bool:
        """Explicitly releases a host shared-memory lease by ``lease_id``.

        Args:
            lease_id: Lease identifier from ``TensorRef.lease_id``.

        Returns:
            ``True`` if the host found and released the lease, ``False`` otherwise.
        """
        timeout, cancel_ev = self._resolve_call_options()
        res = self._transport.call(
            "rpc.shm.release",
            {"leaseId": lease_id},
            timeout=timeout,
            cancel_event=cancel_ev,
        )
        return bool(res.get("released")) if isinstance(res, dict) else False

    def add_event_listener(self, callback: Callable[[VivariumEventMessage], None]) -> None:
        """Registers a listener callback invoked when ``rpc.event`` notifications arrive.

        Args:
            callback: Callable receiving each incoming :class:`VivariumEventMessage`.
        """
        self._transport.add_event_listener(callback)

    def remove_event_listener(self, callback: Callable[[VivariumEventMessage], None]) -> bool:
        """Unregisters a previously added event listener callback.

        Args:
            callback: Callable previously passed to :meth:`add_event_listener`.

        Returns:
            ``True`` if the callback was removed, ``False`` if it was not registered.
        """
        return self._transport.remove_event_listener(callback)

    def drain_events(self, topic: str | None = None) -> list[VivariumEventMessage]:
        """Drains any queued host events without blocking.

        Args:
            topic: Optional event topic filter; ``None`` drains all queued events.

        Returns:
            List of queued :class:`VivariumEventMessage` instances in arrival order.
        """
        return self._transport.drain_events(topic)

    def wait_for_event(
        self,
        topic: str | None = None,
        *,
        timeout: float | None = 5.0,
    ) -> VivariumEventMessage:
        """Blocks until a host event matching ``topic`` (or any topic if ``None``) arrives.

        Args:
            topic: Optional event topic filter; ``None`` matches the next event of any topic.
            timeout: Optional timeout in seconds; ``None`` waits indefinitely.

        Returns:
            The first matching :class:`VivariumEventMessage`.

        Raises:
            TimeoutError: If ``timeout`` elapses before a matching event arrives.
            VivariumCancelledError: If an active scoped ``cancel_event`` is set.
        """
        _, cancel_ev = self._resolve_call_options()
        return self._transport.wait_for_event(topic, timeout=timeout, cancel_event=cancel_ev)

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

        timeout, cancel_ev = self._resolve_call_options()
        return self._transport.call(method, params, timeout=timeout, cancel_event=cancel_ev)

    def _call_query(self, method: str, params: dict[str, Any]) -> Any:
        active_tx = self._active_transaction
        if active_tx is not None and not active_tx.interactive:
            raise VivariumTransactionError(
                -32004,
                f"Query '{method}' cannot run inside a buffered transaction; "
                "use app.transaction(..., interactive=True).",
            )
        timeout, cancel_ev = self._resolve_call_options()
        return self._transport.call(method, params, timeout=timeout, cancel_event=cancel_ev)


class AsyncBaseVivariumClient:
    """Async client wrapper over :class:`SyncRpcTransport` for ``asyncio`` and Jupyter.

    Serializes in-flight I/O via ``asyncio.Lock`` and offloads blocking pipe/socket calls via
    ``asyncio.to_thread`` so the event loop never stalls and idle clients hold zero threads.
    """

    def __init__(
        self,
        transport: SyncRpcTransport,
        *,
        default_timeout: float | None = None,
    ) -> None:
        """Initializes the asynchronous client wrapper.

        Args:
            transport: Connected :class:`SyncRpcTransport` instance.
            default_timeout: Optional default RPC call timeout in seconds applied when no
                scoped :meth:`timeout` or :meth:`with_options` override is active.

        Raises:
            ValueError: If ``default_timeout`` is negative.
        """
        _validate_timeout(default_timeout)
        self._transport = transport
        self._default_timeout = default_timeout
        self._io_lock = asyncio.Lock()
        self._active_transaction: AsyncTransactionScope | None = None
        self._call_timeout_var: contextvars.ContextVar[Any] = contextvars.ContextVar(
            "vivarium_async_call_timeout",
            default=_UNSET,
        )
        self._cancel_event_var: contextvars.ContextVar[threading.Event | None] = (
            contextvars.ContextVar("vivarium_async_cancel_event", default=None)
        )
        self._listener_map: dict[
            Callable[[VivariumEventMessage], None],
            list[Callable[[VivariumEventMessage], None]],
        ] = {}

    @property
    def host_info(self) -> dict[str, Any]:
        """Host metadata negotiated during ``rpc.handshake``."""
        return self._transport.host_info

    @property
    def default_timeout(self) -> float | None:
        """Default RPC timeout in seconds, or ``None`` for no timeout."""
        return self._default_timeout

    @default_timeout.setter
    def default_timeout(self, value: float | None) -> None:
        _validate_timeout(value)
        self._default_timeout = value

    async def __aenter__(self) -> Self:
        return self

    async def __aexit__(
        self,
        exc_type: type[BaseException] | None,
        exc_val: BaseException | None,
        exc_tb: TracebackType | None,
    ) -> None:
        await self.aclose()

    @contextlib.contextmanager
    def timeout(self, seconds: float | None) -> Generator[None, None, None]:
        """Temporarily overrides the RPC timeout for calls within the ``with`` block.

        Args:
            seconds: Timeout in seconds for calls inside this scope, or ``None`` to disable
                :attr:`default_timeout` within the scope.

        Yields:
            ``None`` while the scoped timeout override is active.

        Raises:
            ValueError: If ``seconds`` is negative.
        """
        _validate_timeout(seconds)
        tok = self._call_timeout_var.set(seconds)
        try:
            yield
        finally:
            self._call_timeout_var.reset(tok)

    @contextlib.contextmanager
    def with_options(
        self,
        *,
        timeout: float | None = _UNSET,
        cancel_event: threading.Event | None = _UNSET,
    ) -> Generator[None, None, None]:
        """Temporarily overrides per-call RPC options for calls within the ``with`` block.

        Args:
            timeout: Optional timeout override in seconds (``None`` disables the default).
            cancel_event: Optional ``threading.Event`` enabling cooperative cancellation.

        Yields:
            ``None`` while the scoped options are active.

        Raises:
            ValueError: If ``timeout`` is negative.
        """
        timeout_tok: contextvars.Token[Any] | None = None
        cancel_tok: contextvars.Token[threading.Event | None] | None = None
        if timeout is not _UNSET:
            _validate_timeout(timeout)
            timeout_tok = self._call_timeout_var.set(timeout)
        if cancel_event is not _UNSET:
            cancel_tok = self._cancel_event_var.set(cancel_event)
        try:
            yield
        finally:
            if cancel_tok is not None:
                self._cancel_event_var.reset(cancel_tok)
            if timeout_tok is not None:
                self._call_timeout_var.reset(timeout_tok)

    def _resolve_call_options(
        self,
        explicit_timeout: float | None = _UNSET,
    ) -> tuple[float | None, threading.Event | None]:
        if explicit_timeout is not _UNSET:
            effective_timeout: float | None = explicit_timeout
        else:
            scoped_timeout = self._call_timeout_var.get()
            effective_timeout = (
                self._default_timeout if scoped_timeout is _UNSET else scoped_timeout
            )
        return effective_timeout, self._cancel_event_var.get()

    def close(self) -> None:
        """Closes the underlying RPC connection synchronously."""
        self._transport.close()

    async def aclose(self) -> None:
        """Closes the underlying RPC connection without blocking the event loop."""
        await asyncio.to_thread(self._transport.close)

    async def ping(self) -> dict[str, Any]:
        """Pings the host and returns host process metadata.

        Returns:
            Dictionary containing host liveness and process metadata.
        """
        res = await self._run_rpc_call("rpc.ping", {})
        return res if isinstance(res, dict) else {}

    async def get_schema(self) -> dict[str, Any]:
        """Fetches the live ``vivarium.schema.json`` contract from the connected host.

        Returns:
            Decoded intermediate schema dictionary reported by the host.
        """
        res = await self._run_rpc_call("rpc.schema", {})
        return res if isinstance(res, dict) else {}

    def transaction(
        self,
        label: str = "Python Transaction",
        *,
        interactive: bool = False,
    ) -> AsyncTransactionScope:
        """Opens an async transaction grouping commands into a single Undo/Redo step.

        Args:
            label: Human-readable label shown in the host Undo/Redo history.
            interactive: When ``False``, buffers void commands and executes them in a single
                batch round-trip. When ``True``, opens an interactive server-side transaction.

        Returns:
            An :class:`AsyncTransactionScope` async context manager.
        """
        return AsyncTransactionScope(self, label, interactive=interactive)

    def open_tensor(self, ref: TensorRef, *, auto_release: bool = True) -> SharedTensor:
        """Opens a ``TensorRef`` buffer supporting both ``async with`` and sync ``with``.

        Prefer ``async with`` inside ``asyncio`` code so lease release runs asynchronously
        under the client I/O lock instead of blocking the event-loop thread via sync ``with``.

        Args:
            ref: Shared-memory descriptor returned by a host command or query.
            auto_release: When ``True``, releases the host lease when the context exits.

        Returns:
            A :class:`SharedTensor` context manager backed by OS shared memory.
        """
        if not auto_release:
            return SharedTensor(ref)
        return SharedTensor(
            ref,
            release_callback=self._release_tensor_sync,
            async_release_callback=self.release_tensor,
        )

    async def release_tensor(self, lease_id: str) -> bool:
        """Explicitly releases a host shared-memory lease by ``lease_id``.

        Args:
            lease_id: Lease identifier from ``TensorRef.lease_id``.

        Returns:
            ``True`` if the host found and released the lease, ``False`` otherwise.
        """
        res = await self._run_rpc_call("rpc.shm.release", {"leaseId": lease_id})
        return bool(res.get("released")) if isinstance(res, dict) else False

    def add_event_listener(self, callback: Callable[[VivariumEventMessage], None]) -> None:
        """Registers an event listener dispatched on the active event loop thread when possible.

        Args:
            callback: Callable receiving each incoming :class:`VivariumEventMessage`.
        """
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

        self._listener_map.setdefault(callback, []).append(_dispatch)
        self._transport.add_event_listener(_dispatch)

    def remove_event_listener(self, callback: Callable[[VivariumEventMessage], None]) -> bool:
        """Unregisters a previously added event listener callback.

        Args:
            callback: Callable previously passed to :meth:`add_event_listener`.

        Returns:
            ``True`` if a matching wrapper was removed, ``False`` otherwise.
        """
        wrappers = self._listener_map.get(callback)
        if not wrappers:
            return False
        dispatch_fn = wrappers.pop(0)
        if not wrappers:
            del self._listener_map[callback]
        return self._transport.remove_event_listener(dispatch_fn)

    def drain_events(self, topic: str | None = None) -> list[VivariumEventMessage]:
        """Drains any queued host events without blocking.

        Args:
            topic: Optional event topic filter; ``None`` drains all queued events.

        Returns:
            List of queued :class:`VivariumEventMessage` instances in arrival order.
        """
        return self._transport.drain_events(topic)

    async def wait_for_event(
        self,
        topic: str | None = None,
        *,
        timeout: float | None = 5.0,
    ) -> VivariumEventMessage:
        """Waits asynchronously until a host event matching ``topic`` arrives.

        Args:
            topic: Optional event topic filter; ``None`` matches the next event of any topic.
            timeout: Optional timeout in seconds; ``None`` waits indefinitely.

        Returns:
            The first matching :class:`VivariumEventMessage`.

        Raises:
            TimeoutError: If ``timeout`` elapses before a matching event arrives.
            VivariumCancelledError: If the awaiting task or scoped ``cancel_event`` is cancelled.
        """
        _, external_cancel = self._resolve_call_options()
        async with self._io_lock:
            cancel_ev = threading.Event()
            if external_cancel is not None and external_cancel.is_set():
                cancel_ev.set()

            def _wait_with_bridge() -> VivariumEventMessage:
                if external_cancel is None:
                    return self._transport.wait_for_event(
                        topic,
                        timeout=timeout,
                        cancel_event=cancel_ev,
                    )
                stop_bridge = threading.Event()

                def _forward() -> None:
                    while not stop_bridge.is_set():
                        if external_cancel.wait(0.02):
                            cancel_ev.set()
                            return

                t = threading.Thread(target=_forward, daemon=True)
                t.start()
                try:
                    return self._transport.wait_for_event(
                        topic,
                        timeout=timeout,
                        cancel_event=cancel_ev,
                    )
                finally:
                    stop_bridge.set()
                    t.join(timeout=0.5)

            task = asyncio.create_task(asyncio.to_thread(_wait_with_bridge))
            try:
                return await asyncio.shield(task)
            except asyncio.CancelledError:
                cancel_ev.set()
                await _drain_cancelled_worker(task)
                raise

    def _release_tensor_sync(self, lease_id: str) -> bool:
        timeout, cancel_ev = self._resolve_call_options()
        res = self._transport.call(
            "rpc.shm.release",
            {"leaseId": lease_id},
            timeout=timeout,
            cancel_event=cancel_ev,
        )
        return bool(res.get("released")) if isinstance(res, dict) else False

    async def _run_rpc_call(
        self,
        method: str,
        params: dict[str, Any] | None = None,
        *,
        timeout: float | None = _UNSET,
    ) -> Any:
        effective_timeout, external_cancel = self._resolve_call_options(timeout)
        async with self._io_lock:
            cancel_ev = threading.Event()
            if external_cancel is not None and external_cancel.is_set():
                cancel_ev.set()

            def _call_with_bridge() -> Any:
                if external_cancel is None:
                    return self._transport.call(
                        method,
                        params,
                        timeout=effective_timeout,
                        cancel_event=cancel_ev,
                    )
                stop_bridge = threading.Event()

                def _forward() -> None:
                    while not stop_bridge.is_set():
                        if external_cancel.wait(0.02):
                            cancel_ev.set()
                            return

                t = threading.Thread(target=_forward, daemon=True)
                t.start()
                try:
                    return self._transport.call(
                        method,
                        params,
                        timeout=effective_timeout,
                        cancel_event=cancel_ev,
                    )
                finally:
                    stop_bridge.set()
                    t.join(timeout=0.5)

            task = asyncio.create_task(asyncio.to_thread(_call_with_bridge))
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
