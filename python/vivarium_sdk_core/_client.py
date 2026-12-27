"""Base synchronous client powering generated Vivarium Python SDK packages."""

from __future__ import annotations

from collections.abc import Callable
from types import TracebackType
from typing import Any, Self

from ._errors import VivariumTransactionError
from ._shm import SharedTensor, TensorRef
from ._transaction import TransactionScope
from ._transport import SyncRpcTransport, VivariumEventMessage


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
