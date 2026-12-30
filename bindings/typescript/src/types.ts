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

export class VivariumRpcError extends Error {
  readonly rpcCode: number;
  readonly dataJson?: Uint8Array;

  constructor(rpcCode: number, message: string, dataJson?: Uint8Array) {
    super(message);
    this.name = "VivariumRpcError";
    this.rpcCode = rpcCode;
    this.dataJson = dataJson;
  }
}

export class VivariumDomainError<T> extends VivariumRpcError {
  readonly detail: T;

  constructor(message: string, detail: T, dataJson: Uint8Array) {
    super(VivariumErrorCodes.ValidationError, message, dataJson);
    this.name = "VivariumDomainError";
    this.detail = detail;
  }
}

export class VivariumNativeError extends Error {
  readonly fnName: string;
  readonly status: number;

  constructor(fnName: string, status: number, message: string) {
    super(message ? `${fnName} failed (status=${status}): ${message}` : `${fnName} failed (status=${status})`);
    this.name = "VivariumNativeError";
    this.fnName = fnName;
    this.status = status;
  }
}

export interface BlobRef {
  leaseId: string;
  mapKind: string;
  mapPath: string;
  offsetBytes: number;
  byteLength: number;
  readOnly: boolean;
}

export interface TensorRef {
  blob: BlobRef;
  dtype: string;
  shape: number[];
  byteStrides: number[];
}

export interface VivariumHostOptions {
  customEndpoint?: string;
  customAuthToken?: string;
  windowTitle?: string;
  enableSessionDiscovery?: boolean;
  maxShmBytesPerSession?: number;
  maxTotalShmBytes?: number;
  interactiveTxTimeoutMs?: number;
  handshakeTimeoutMs?: number;
}

export interface VivariumTransactionHandler {
  begin(txId: bigint, label: string): Promise<void> | void;
  commit(txId: bigint): Promise<void> | void;
  rollback(txId: bigint): Promise<void> | void;
}
