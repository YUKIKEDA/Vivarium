/**
 * Standard JSON-RPC 2.0 and Vivarium wire error codes.
 */
export const VivariumErrorCodes = {
  /** Handshake authentication failed or token was invalid. */
  Unauthorized: -32001,
  /** Request failed schema or domain-level validation. */
  ValidationError: -32002,
  /** Request was cooperatively cancelled via `$/cancelRequest`. */
  OperationCancelled: -32003,
  /** Batch or interactive transaction was aborted or rolled back. */
  TransactionAborted: -32004,
  /** Shared-memory allocation, quota, or lease error occurred. */
  SharedMemoryError: -32005,
  /** Requested JSON-RPC method is not registered on this host. */
  MethodNotFound: -32601,
  /** Supplied JSON-RPC parameters failed deserialization or contract checks. */
  InvalidParams: -32602,
  /** Unhandled internal host failure. */
  InternalError: -32603,
} as const;

/**
 * Status codes returned by the `vivarium_ffi` C99 ABI.
 */
export const VivariumStatus = {
  /** Native call succeeded. */
  Ok: 0,
  /** One or more arguments were null or out of range. */
  InvalidArgument: 1,
  /** Host or handle is not in a valid lifecycle state for the call. */
  InvalidState: 2,
  /** Caller failed authorization or session ownership checks. */
  Unauthorized: 3,
  /** Requested lease, request, or resource could not be found. */
  NotFound: 4,
  /** Shared-memory mapping, quota, or descriptor error. */
  SharedMemory: 5,
  /** Portable Python runtime could not be located or provisioned. */
  PythonNotFound: 6,
  /** Underlying OS I/O operation failed. */
  Io: 7,
  /** Unclassified internal error inside the Rust FFI crate. */
  Internal: 8,
} as const;

/**
 * Poll event kinds matching `vivarium_event_kind_t` in `vivarium_ffi.h`.
 */
export const VivariumEventKind = {
  /** Poll timeout elapsed with no queued event. */
  None: 0,
  /** Incoming JSON-RPC request awaiting host dispatch and reply. */
  Request: 1,
  /** Cooperative cancellation notification for an active request. */
  Cancel: 2,
  /** Begin notification for an interactive or batch transaction. */
  TxBegin: 3,
  /** Commit notification for an active transaction. */
  TxCommit: 4,
  /** Rollback notification for an active transaction. */
  TxRollback: 5,
  /** Guest IPC session disconnected. */
  SessionClosed: 6,
  /** Stdout or stderr chunk emitted by a managed script process. */
  ScriptOutput: 7,
  /** Managed script process terminated. */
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

  /**
   * Creates a new RPC error.
   *
   * @param rpcCode - Numeric JSON-RPC 2.0 error code.
   * @param message - Human-readable error message.
   * @param dataJson - Optional pre-encoded UTF-8 JSON bytes for `error.data`.
   */
  constructor(rpcCode: number, message: string, dataJson?: Uint8Array) {
    super(message);
    this.name = "VivariumRpcError";
    this.rpcCode = rpcCode;
    this.dataJson = dataJson;
  }
}

/**
 * Typed domain error carrying structured payload data declared by the host contract.
 */
export class VivariumDomainError<T> extends VivariumRpcError {
  /** Typed domain error payload. */
  readonly detail: T;

  /**
   * Creates a new typed domain error mapped to `VivariumErrorCodes.ValidationError`.
   *
   * @param message - Human-readable summary message.
   * @param detail - Typed domain error object.
   * @param dataJson - Pre-encoded UTF-8 JSON representation of `detail`.
   */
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

  /**
   * Creates a new native FFI error.
   *
   * @param fnName - Name of the failing `vivarium_ffi` export.
   * @param status - Non-zero `vivarium_status_t` value returned by the call.
   * @param message - Thread-local diagnostic string from native code, if available.
   */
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
  /** Optional override directory for session discovery JSON files. */
  sessionDiscoveryBaseDir?: string;
  /** Optional override directory for file-backed shared-memory mappings. */
  sharedMemoryDir?: string;
  /** Optional override for Unix `XDG_RUNTIME_DIR` socket placement. */
  xdgRuntimeDir?: string;
  /** Maximum LSP frame payload size in bytes (`0` uses 64 MiB default). */
  maxFrameBytes?: number;
  /** Maximum simultaneous authenticated guest sessions (`0` means unlimited). */
  maxConcurrentSessions?: number;
  /** Optional maximum shared-memory quota per session (bytes, `0` means unlimited). */
  maxShmBytesPerSession?: number;
  /** Optional global shared-memory quota (bytes, `0` means unlimited). */
  maxTotalShmBytes?: number;
  /** Optional idle timeout for interactive transactions (ms, `0` disables). */
  interactiveTxTimeoutMs?: number;
  /** Optional handshake timeout for unauthenticated connections (ms, `0` disables). */
  handshakeTimeoutMs?: number;
  /** Optional callback invoked on the serial command lane when a guest session disconnects. */
  onSessionClosed?: (sessionId: bigint) => void;
}

/**
 * Result returned by `resolvePython`.
 */
export interface VivariumResolvedPython {
  /** Absolute path to the resolved CPython executable. */
  executablePath: string;
  /** Numeric `PythonSource` discriminant (`0`=explicit, `1`=bundled, `2`=venv, `3`=PATH). */
  source: number;
}

/**
 * Transaction lifecycle callback interface invoked by {@link VivariumHost}.
 */
export interface VivariumTransactionHandler {
  /**
   * Begins a transaction scope.
   *
   * @param txId - Unique transaction identifier assigned by the host runtime.
   * @param label - Human-readable transaction label supplied by the guest.
   */
  begin(txId: bigint, label: string): Promise<void> | void;
  /**
   * Commits an active transaction scope.
   *
   * @param txId - Identifier of the transaction being committed.
   */
  commit(txId: bigint): Promise<void> | void;
  /**
   * Rolls back an active transaction scope.
   *
   * @param txId - Identifier of the transaction being reverted.
   */
  rollback(txId: bigint): Promise<void> | void;
}

/**
 * Configuration options passed to {@link VivariumHost.spawnScript} and {@link VivariumHost.runScript}.
 */
export interface VivariumScriptOptions {
  /** Path to the Python script file to execute. */
  scriptPath: string;
  /** Optional explicit Python interpreter path. */
  pythonExecutable?: string;
  /** Optional host application base directory searched for bundled Python. */
  appBaseDirectory?: string;
  /** Optional generated Python SDK directory prepended to `PYTHONPATH`. */
  sdkDirectory?: string;
  /** Optional CLI arguments forwarded to the script. */
  args?: string[];
  /** Optional extra environment variables passed to the script process. */
  env?: Record<string, string>;
  /** Optional wall-clock execution timeout in milliseconds (`0` disables). */
  timeoutMs?: number;
  /** Optional maximum captured stdout/stderr bytes (`0` uses runtime default). */
  maxCapturedOutputBytes?: number;
}

/**
 * Outcome returned by {@link VivariumHost.runScript} after a supervised script exits.
 */
export interface VivariumScriptResult {
  /** Supervised process identifier assigned by the native runtime. */
  procId: bigint;
  /** Process exit status code. */
  exitCode: number;
  /** Whether execution terminated because `timeoutMs` elapsed. */
  timedOut: boolean;
  /** Whether execution terminated due to `killScript` or host shutdown. */
  cancelled: boolean;
  /** Captured stdout lines emitted during execution. */
  stdout: string[];
  /** Captured stderr lines emitted during execution. */
  stderr: string[];
}
