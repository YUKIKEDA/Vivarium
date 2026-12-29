"""Buffered single-roundtrip and interactive multi-step transaction context managers."""

from __future__ import annotations

import contextlib
from types import TracebackType
from typing import TYPE_CHECKING, Any, Self

from ._errors import VivariumTransactionError

if TYPE_CHECKING:
    from ._client import AsyncBaseVivariumClient, BaseVivariumClient


class TransactionScope:
    """Groups multiple commands into a single host Undo/Redo unit and UI refresh scope.

    * ``interactive=False`` (default): buffers void commands locally and dispatches them in a
      single ``rpc.batch_transaction`` round-trip upon clean exit of the ``with`` block.
    * ``interactive=True``: opens an interactive server-side transaction (``rpc.tx.begin``) so
      queries and result-returning commands can be interleaved before ``rpc.tx.commit``.

    Attributes:
        label: Human-readable transaction label recorded by the host.
        interactive: Whether the scope executes interactively against the host.
        executed_count: Number of commands executed when a buffered batch commits.
    """

    def __init__(
        self,
        client: BaseVivariumClient,
        label: str,
        *,
        interactive: bool = False,
    ) -> None:
        """Initializes a synchronous transaction scope.

        Args:
            client: Owning :class:`BaseVivariumClient` instance.
            label: Human-readable Undo/Redo label.
            interactive: ``True`` for an interactive transaction; ``False`` for buffered batch.
        """
        self._client = client
        self.label = label
        self.interactive = interactive
        self._buffered_commands: list[dict[str, Any]] = []
        self._tx_id: str | None = None
        self._previous_scope: TransactionScope | None = None
        self.executed_count: int = 0

    def __enter__(self) -> Self:
        self._previous_scope = self._client._active_transaction
        if self._previous_scope is not None:
            raise VivariumTransactionError(-32004, "Nested transactions are not supported.")

        if self.interactive:
            timeout, cancel_ev = self._client._resolve_call_options()
            res = self._client._transport.call(
                "rpc.tx.begin",
                {"label": self.label},
                timeout=timeout,
                cancel_event=cancel_ev,
            )
            if not isinstance(res, dict) or "txId" not in res:
                raise VivariumTransactionError(-32004, "Host did not return a valid txId.")
            self._tx_id = str(res["txId"])

        self._client._active_transaction = self
        return self

    def __exit__(
        self,
        exc_type: type[BaseException] | None,
        exc_val: BaseException | None,
        exc_tb: TracebackType | None,
    ) -> None:
        self._client._active_transaction = self._previous_scope
        timeout, cancel_ev = self._client._resolve_call_options()

        if self.interactive:
            tx_id = self._tx_id
            self._tx_id = None
            if tx_id is None:
                return
            if exc_type is None:
                self._client._transport.call(
                    "rpc.tx.commit",
                    {"txId": tx_id},
                    timeout=timeout,
                    cancel_event=cancel_ev,
                )
            else:
                with contextlib.suppress(Exception):
                    self._client._transport.call(
                        "rpc.tx.rollback",
                        {"txId": tx_id},
                        timeout=timeout,
                    )
            return

        commands = self._buffered_commands
        self._buffered_commands = []
        if exc_type is not None or not commands:
            return

        res = self._client._transport.call(
            "rpc.batch_transaction",
            {"label": self.label, "commands": commands},
            timeout=timeout,
            cancel_event=cancel_ev,
        )
        if isinstance(res, dict):
            self.executed_count = int(res.get("executedCount", len(commands)))
        else:
            self.executed_count = len(commands)

    def enqueue_void_command(self, method: str, params: dict[str, Any]) -> None:
        """Queues a void command in buffered mode.

        Args:
            method: Fully qualified command RPC method name.
            params: Serialized wire parameter dictionary.
        """
        self._buffered_commands.append({"method": method, "params": params})


class AsyncTransactionScope:
    """Async context manager mirroring :class:`TransactionScope` for ``asyncio`` callers.

    * ``interactive=False`` (default): buffers void commands locally and dispatches them in a
      single ``rpc.batch_transaction`` round-trip upon clean exit of the ``async with`` block.
    * ``interactive=True``: opens an interactive server-side transaction (``rpc.tx.begin``) so
      queries and result-returning commands can be interleaved before ``rpc.tx.commit``.

    Attributes:
        label: Human-readable transaction label recorded by the host.
        interactive: Whether the scope executes interactively against the host.
        executed_count: Number of commands executed when a buffered batch commits.
    """

    def __init__(
        self,
        client: AsyncBaseVivariumClient,
        label: str,
        *,
        interactive: bool = False,
    ) -> None:
        """Initializes an asynchronous transaction scope.

        Args:
            client: Owning :class:`AsyncBaseVivariumClient` instance.
            label: Human-readable Undo/Redo label.
            interactive: ``True`` for an interactive transaction; ``False`` for buffered batch.
        """
        self._client = client
        self.label = label
        self.interactive = interactive
        self._buffered_commands: list[dict[str, Any]] = []
        self._tx_id: str | None = None
        self._previous_scope: AsyncTransactionScope | None = None
        self.executed_count: int = 0

    async def __aenter__(self) -> Self:
        self._previous_scope = self._client._active_transaction
        if self._previous_scope is not None:
            raise VivariumTransactionError(-32004, "Nested transactions are not supported.")

        if self.interactive:
            res = await self._client._run_rpc_call("rpc.tx.begin", {"label": self.label})
            if not isinstance(res, dict) or "txId" not in res:
                raise VivariumTransactionError(-32004, "Host did not return a valid txId.")
            self._tx_id = str(res["txId"])

        self._client._active_transaction = self
        return self

    async def __aexit__(
        self,
        exc_type: type[BaseException] | None,
        exc_val: BaseException | None,
        exc_tb: TracebackType | None,
    ) -> None:
        self._client._active_transaction = self._previous_scope

        if self.interactive:
            tx_id = self._tx_id
            self._tx_id = None
            if tx_id is None:
                return
            if exc_type is None:
                await self._client._run_rpc_call("rpc.tx.commit", {"txId": tx_id})
            else:
                with contextlib.suppress(Exception):
                    await self._client._run_rpc_call("rpc.tx.rollback", {"txId": tx_id})
            return

        commands = self._buffered_commands
        self._buffered_commands = []
        if exc_type is not None or not commands:
            return

        res = await self._client._run_rpc_call(
            "rpc.batch_transaction",
            {"label": self.label, "commands": commands},
        )
        if isinstance(res, dict):
            self.executed_count = int(res.get("executedCount", len(commands)))
        else:
            self.executed_count = len(commands)

    def enqueue_void_command(self, method: str, params: dict[str, Any]) -> None:
        """Queues a void command in buffered mode.

        Args:
            method: Fully qualified command RPC method name.
            params: Serialized wire parameter dictionary.
        """
        self._buffered_commands.append({"method": method, "params": params})
