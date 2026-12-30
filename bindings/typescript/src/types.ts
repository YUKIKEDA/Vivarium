/**
 * Standard JSON-RPC 2.0 and Vivarium wire error codes.
 */
export const VivariumErrorCodes = {
  Unauthorized: -32001,
  ValidationError: -32002,
  OperationCancelled: -32003,
  TransactionAborted: -32004,
  SharedMemoryError: -32005,
  MethodNotFound: -32601,
  InvalidParams: -32602,
  InternalError: -32603,
} as const;

/**
 * Status codes returned by the `vivarium_ffi` C99 ABI.
 */
export const VivariumStatus = {
  Ok: 0,
  InvalidArgument: 1,
  InvalidState: 2,
  Unauthorized: 3,
  NotFound: 4,
  SharedMemory: 5,
  PythonNotFound: 6,
  Io: 7,
  Internal: 8,
} as const;

/**
 * Poll event kinds matching `vivarium_event_kind_t` in `vivarium_ffi.h`.
 */
export const VivariumEventKind = {
  None: 0,
  Request: 1,
  Cancel: 2,
  TxBegin: 3,
  TxCommit: 4,
  TxRollback: 5,
  SessionClosed: 6,
  ScriptOutput: 7,
  ScriptExit: 8,
} as const;

/**
 * Structured JSON-RPC error returned to Python guest callers.
 */
export class VivariumRpcError extends Error {
  /** Wire JSON-RPC error code. */
  readonly rpcCode: number;
  /** Optional UTF-8 JSON payload serialized into `error.data`. */
  readonly dataJson?: Uint8Array;

  /** Creates a new RPC error. */
  constructor(rpcCode: number, message: string, dataJson?: Uint8Array) {
    super(message);
    this.name = "VivariumRpcError";
    this.rpcCode = rpcCode;
    this.dataJson = dataJson;
  }
}

/**
 * Typed domain error corresponding to a `throws <ErrorType>` clause in `.viv`.
 */
export class VivariumDomainError<T> extends VivariumRpcError {
  /** Typed domain error payload. */
  readonly detail: T;

  /** Creates a new typed domain error. */
  constructor(message: string, detail: T, dataJson: Uint8Array) {
    super(VivariumErrorCodes.ValidationError, message, dataJson);
    this.name = "VivariumDomainError";
    this.detail = detail;
  }
}

/**
 * Error raised when a `vivarium_ffi` C ABI call returns a non-zero status code.
 */
export class VivariumNativeError extends Error {
  /** Native function name that failed. */
  readonly fnName: string;
  /** Returned `vivarium_status_t` numeric code. */
  readonly status: number;

  /** Creates a new native FFI error. */
  constructor(fnName: string, status: number, message: string) {
    super(message ? `${fnName} failed (status=${status}): ${message}` : `${fnName} failed (status=${status})`);
    this.name = "VivariumNativeError";
    this.fnName = fnName;
    this.status = status;
  }
}

/**
 * Wire descriptor for an arbitrary zero-copy shared-memory byte buffer.
 */
export interface BlobRef {
  /** Unique lease identifier managed by the host arena. */
  leaseId: string;
  /** OS backing kind (`"win_named"` or `"file"`). */
  mapKind: string;
  /** Named mapping identifier or backing file path. */
  mapPath: string;
  /** Byte offset within the backing mapping. */
  offsetBytes: number;
  /** Logical byte length of the region. */
  byteLength: number;
  /** Whether guests should treat the mapping as read-only. */
  readOnly: boolean;
  /** Whether the lease is owned by the calling guest session rather than the host. */
  sessionOwned?: boolean;
}

/**
 * Wire descriptor for a DLPack-aligned N-dimensional shared-memory tensor.
 */
export interface TensorRef {
  /** Underlying shared-memory buffer descriptor. */
  blob: BlobRef;
  /** Element dtype string (e.g. `"f32"`). */
  dtype: string;
  /** Tensor dimension extents. */
  shape: number[];
  /** Stride in bytes along each axis. */
  byteStrides: number[];
}

/**
 * Configuration options for constructing a {@link VivariumHost}.
 */
export interface VivariumHostOptions {
  /** Optional custom IPC endpoint path. */
  customEndpoint?: string;
  /** Optional explicit authentication token (256-bit random when omitted). */
  customAuthToken?: string;
  /** Window title advertised in live session discovery metadata. */
  windowTitle?: string;
  /** Enables writing live session discovery files. */
  enableSessionDiscovery?: boolean;
  /** Optional maximum shared-memory quota per session (bytes). */
  maxShmBytesPerSession?: number;
  /** Optional global shared-memory quota (bytes). */
  maxTotalShmBytes?: number;
  /** Optional idle timeout for interactive transactions (ms). */
  interactiveTxTimeoutMs?: number;
  /** Optional handshake timeout for unauthenticated connections (ms). */
  handshakeTimeoutMs?: number;
}

/**
 * Transaction lifecycle callback interface invoked by {@link VivariumHost}.
 */
export interface VivariumTransactionHandler {
  /** Begins a transaction scope. */
  begin(txId: bigint, label: string): Promise<void> | void;
  /** Commits an active transaction scope. */
  commit(txId: bigint): Promise<void> | void;
  /** Rolls back an active transaction scope. */
  rollback(txId: bigint): Promise<void> | void;
}
