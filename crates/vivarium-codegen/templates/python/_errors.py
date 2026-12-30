"""Error hierarchy for Vivarium Python guest SDK."""

from __future__ import annotations

from typing import Any


class VivariumError(Exception):
    """Base class for all Vivarium client exceptions."""


class VivariumRpcError(VivariumError):
    """Structured JSON-RPC 2.0 error returned by a Vivarium host.

    Attributes:
        code: Numeric JSON-RPC 2.0 error code returned by the host.
        message: Human-readable error message text.
        data: Optional structured payload from ``error.data``.
    """

    def __init__(self, code: int, message: str, data: Any = None) -> None:
        super().__init__(f"[{code}] {message}")
        self.code = code
        self.message = message
        self.data = data


class VivariumAuthError(VivariumRpcError):
    """Raised when handshake authentication fails (`-32001`)."""


class VivariumValidationError(VivariumRpcError):
    """Raised when host validation fails (`-32002`)."""


class VivariumCancelledError(VivariumRpcError):
    """Raised when a request is cooperatively cancelled (`-32003`)."""


class VivariumTransactionError(VivariumRpcError):
    """Raised when a batch or interactive transaction aborts (`-32004`)."""


class VivariumSharedMemoryError(VivariumRpcError):
    """Raised on shared-memory allocation, quota, or permission failures (`-32005`)."""


class VivariumMethodNotFoundError(VivariumRpcError):
    """Raised when invoking an unknown method (`-32601`)."""


class VivariumInvalidParamsError(VivariumRpcError):
    """Raised when parameters fail validation on the host (`-32602`)."""


class VivariumHostError(VivariumRpcError):
    """Raised on unhandled internal host errors (`-32603`)."""


class VivariumConnectionError(VivariumError):
    """Raised when IPC connection or discovery fails."""


class VivariumDomainError(VivariumValidationError):
    """Base class for typed errors declared with `throws <ErrorType>` in `.viv`.

    Attributes:
        detail: Deserialized domain-specific error object from ``error.data``.
    """

    def __init__(self, message: str, detail: Any, data: Any = None) -> None:
        # Domain errors ride on -32002 so generic validators and typed decoders share one code.
        super().__init__(-32002, message, data)
        self.detail = detail


def raise_for_rpc_error(code: int, message: str, data: Any = None) -> VivariumRpcError:
    """Maps a JSON-RPC error code to the matching Vivarium exception instance.

    Args:
        code: Numeric JSON-RPC 2.0 error code returned by the host.
        message: Human-readable error message from the host.
        data: Optional structured error payload from ``error.data``.

    Returns:
        A specialized ``VivariumRpcError`` subclass instance matching ``code``.
    """
    if code == -32001:
        return VivariumAuthError(code, message, data)
    if code == -32002:
        return VivariumValidationError(code, message, data)
    if code == -32003:
        return VivariumCancelledError(code, message, data)
    if code == -32004:
        return VivariumTransactionError(code, message, data)
    if code == -32005:
        return VivariumSharedMemoryError(code, message, data)
    if code == -32601:
        return VivariumMethodNotFoundError(code, message, data)
    if code == -32602:
        return VivariumInvalidParamsError(code, message, data)
    if code == -32603:
        return VivariumHostError(code, message, data)
    # Fall back to the base class for host-defined or future JSON-RPC error codes.
    return VivariumRpcError(code, message, data)
