"""Zero-dependency runtime core bundled into generated Vivarium Python SDKs."""

from ._client import AsyncBaseVivariumClient, BaseVivariumClient
from ._discovery import SessionRecord, discover_sessions, resolve_connection
from ._errors import (
    VivariumAuthError,
    VivariumCancelledError,
    VivariumDiscoveryError,
    VivariumError,
    VivariumHostError,
    VivariumInvalidParamsError,
    VivariumMethodNotFoundError,
    VivariumProtocolError,
    VivariumRpcError,
    VivariumSharedMemoryError,
    VivariumTransactionError,
    VivariumValidationError,
)
from ._shm import SharedTensor, TensorRef
from ._transaction import AsyncTransactionScope, TransactionScope
from ._transport import SyncRpcTransport, VivariumEventMessage

__all__ = [
    "AsyncBaseVivariumClient",
    "AsyncTransactionScope",
    "BaseVivariumClient",
    "SessionRecord",
    "SharedTensor",
    "SyncRpcTransport",
    "TensorRef",
    "TransactionScope",
    "VivariumAuthError",
    "VivariumCancelledError",
    "VivariumDiscoveryError",
    "VivariumError",
    "VivariumEventMessage",
    "VivariumHostError",
    "VivariumInvalidParamsError",
    "VivariumMethodNotFoundError",
    "VivariumProtocolError",
    "VivariumRpcError",
    "VivariumSharedMemoryError",
    "VivariumTransactionError",
    "VivariumValidationError",
    "discover_sessions",
    "resolve_connection",
]
