"""Structured exception hierarchy for Vivarium Python SDKs."""

from __future__ import annotations


class VivariumError(RuntimeError):
    """Base exception for all Vivarium client, transport, and domain errors."""


class VivariumDiscoveryError(VivariumError):
    """Raised when automatic host session discovery fails to find a live application instance."""


class VivariumRpcError(VivariumError):
    """Base exception raised when the host returns a JSON-RPC 2.0 error response."""

    def __init__(self, code: int, message: str) -> None:
        super().__init__(f"[{code}] {message}")
        self.code = code
        self.rpc_message = message


class VivariumAuthError(VivariumRpcError):
    """Raised on authentication failure or missing handshake (-32001)."""


class VivariumValidationError(VivariumRpcError):
    """Raised when a CQRS command or query fails domain validation (-32002)."""


class VivariumCancelledError(VivariumRpcError):
    """Raised when an in-flight RPC call is cancelled (-32003)."""


class VivariumTransactionError(VivariumRpcError):
    """Raised when a batch or interactive transaction fails and rolls back (-32004)."""


class VivariumSharedMemoryError(VivariumRpcError):
    """Raised when a shared-memory lease operation fails (-32005)."""


class VivariumMethodNotFoundError(VivariumRpcError):
    """Raised when an unexposed or unknown RPC method is called (-32601)."""


class VivariumInvalidParamsError(VivariumRpcError):
    """Raised when wire parameters fail host deserialization (-32602)."""


class VivariumHostError(VivariumRpcError):
    """Raised on unhandled host-side exceptions (-32603)."""


_CODE_TO_ERROR: dict[int, type[VivariumRpcError]] = {
    -32001: VivariumAuthError,
    -32002: VivariumValidationError,
    -32003: VivariumCancelledError,
    -32004: VivariumTransactionError,
    -32005: VivariumSharedMemoryError,
    -32601: VivariumMethodNotFoundError,
    -32602: VivariumInvalidParamsError,
    -32603: VivariumHostError,
}


def raise_for_rpc_error(code: int, message: str) -> None:
    """Instantiates and raises the typed VivariumRpcError subclass matching ``code``."""
    cls = _CODE_TO_ERROR.get(code, VivariumRpcError)
    raise cls(code, message)
