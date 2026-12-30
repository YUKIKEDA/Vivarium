import {
  loadVivariumFfi,
  takeOwnedString,
  throwIfStatusError,
  type NativeEventStruct,
  type VivariumFfiApi,
} from "./ffi.js";
import { SharedBlob, SharedTensor } from "./shm.js";
import {
  VivariumErrorCodes,
  VivariumEventKind,
  VivariumRpcError,
  VivariumStatus,
  type BlobRef,
  type TensorRef,
  type VivariumHostOptions,
  type VivariumTransactionHandler,
} from "./types.js";

const encoder = new TextEncoder();
const decoder = new TextDecoder();
const NULL_JSON = encoder.encode("null");

/**
 * Handler callback invoked for every incoming JSON-RPC request.
 */
export type VivariumDispatcher = (
  ctx: VivariumRequestContext,
  method: string,
  payload: Uint8Array,
) => Promise<Uint8Array> | Uint8Array;

/**
 * Per-request context passed to generated TypeScript host handler methods.
 */
export class VivariumRequestContext {
  /** Owning host runtime instance. */
  readonly host: VivariumHost;
  /** Internal request token. */
  readonly reqId: bigint;
  /** Active transaction ID, or `0n` outside a transaction. */
  readonly txId: bigint;
  /** Calling guest session ID. */
  readonly sessionId: bigint;
  /** Cancellation signal triggered by `$/cancelRequest`. */
  readonly signal: AbortSignal;

  /** Creates a request context. */
  constructor(host: VivariumHost, reqId: bigint, txId: bigint, sessionId: bigint, signal: AbortSignal) {
    this.host = host;
    this.reqId = reqId;
    this.txId = txId;
    this.sessionId = sessionId;
    this.signal = signal;
  }

  /** Emits a `$/progress` notification (`0.0..1.0`) for this request. */
  reportProgress(progress: number, message?: string): void {
    this.host.reportProgress(this.reqId, progress, message);
  }

  /** Allocates a shared-memory blob owned by the calling guest session. */
  allocBlob(byteLength: number, clientReadOnly = false): SharedBlob {
    return this.host.allocBlob(byteLength, clientReadOnly, this.sessionId);
  }

  /** Allocates a shared-memory tensor owned by the calling guest session. */
  allocTensor(dtype: string, shape: number[], clientReadOnly = false): SharedTensor {
    return this.host.allocTensor(dtype, shape, clientReadOnly, this.sessionId);
  }

  /** Pins an existing shared-memory lease by ID. */
  pinLease(leaseId: string): SharedBlob {
    return this.host.pinLease(leaseId);
  }
}

/**
 * Poll-based TypeScript host runtime wrapping `vivarium_ffi` via `koffi` with zero reverse callbacks.
 */
export class VivariumHost {
  private readonly api: VivariumFfiApi;
  private handle: unknown | null;
  private readonly dispatcher: VivariumDispatcher;
  private readonly txHandler?: VivariumTransactionHandler;
  private readonly cancels = new Map<bigint, AbortController>();
  private readonly inflight = new Set<Promise<void>>();
  private stopped = false;
  private disposed = false;
  private pumpPromise: Promise<void> | null = null;

  /** Creates a new Vivarium host from normalized schema JSON. */
  constructor(
    schemaJson: string,
    dispatcher: VivariumDispatcher,
    options?: VivariumHostOptions,
    txHandler?: VivariumTransactionHandler,
  ) {
    this.api = loadVivariumFfi();
    this.dispatcher = dispatcher;
    this.txHandler = txHandler;

    const cfg = {
      schema_json: schemaJson,
      custom_endpoint: options?.customEndpoint || null,
      custom_auth_token: options?.customAuthToken || null,
      window_title: options?.windowTitle || null,
      enable_session_discovery: options?.enableSessionDiscovery ? 1 : 0,
      session_discovery_base_dir: null,
      shared_memory_dir: null,
      xdg_runtime_dir: null,
      max_frame_bytes: 0,
      max_concurrent_sessions: 0,
      max_shm_bytes_per_session: options?.maxShmBytesPerSession ?? 0,
      max_total_shm_bytes: options?.maxTotalShmBytes ?? 0,
      interactive_tx_timeout_ms: options?.interactiveTxTimeoutMs ?? 0,
      handshake_timeout_ms: options?.handshakeTimeoutMs ?? 15_000,
    };
    const outHost: [unknown] = [null];
    throwIfStatusError(this.api, this.api.hostCreate(cfg, outHost), "vivarium_host_create");
    this.handle = outHost[0];
  }

  /** Active IPC endpoint path after {@link start}. */
  get endpoint(): string {
    const out: [unknown] = [null];
    throwIfStatusError(this.api, this.api.hostGetEndpoint(this.requireHandle(), out), "vivarium_host_get_endpoint");
    return takeOwnedString(this.api, out[0]);
  }

  /** Active 256-bit authentication token. */
  get authToken(): string {
    const out: [unknown] = [null];
    throwIfStatusError(this.api, this.api.hostGetAuthToken(this.requireHandle(), out), "vivarium_host_get_auth_token");
    return takeOwnedString(this.api, out[0]);
  }

  /** OS-waitable wakeup handle (Win32 Event HANDLE or Unix read fd). */
  get wakeupHandle(): bigint {
    const out: [bigint] = [0n];
    throwIfStatusError(this.api, this.api.hostGetWakeupHandle(this.requireHandle(), out), "vivarium_host_get_wakeup_handle");
    return out[0];
  }

  /** Starts the IPC listener and asynchronous Poll event pump. */
  start(): void {
    this.stopped = false;
    throwIfStatusError(this.api, this.api.hostStart(this.requireHandle()), "vivarium_host_start");
    this.pumpPromise = this.pumpLoop();
  }

  /** Stops the IPC listener and waits for the pump loop and all in-flight handlers to finish. */
  async stop(): Promise<void> {
    if (!this.stopped) {
      this.stopped = true;
      for (const c of this.cancels.values()) c.abort();
      this.cancels.clear();
      if (this.handle) {
        this.api.hostStop(this.handle);
      }
    }
    if (this.pumpPromise) {
      await this.pumpPromise;
      this.pumpPromise = null;
    }
    if (this.inflight.size > 0) {
      await Promise.allSettled([...this.inflight]);
    }
  }

  /** Stops the host, awaits all in-flight handlers, and destroys the native handle idempotently. */
  async dispose(): Promise<void> {
    if (this.disposed) return;
    this.disposed = true;
    await this.stop();
    if (this.handle) {
      const h = this.handle;
      this.handle = null;
      this.api.hostDestroy(h);
    }
  }

  /** Emits a `$/progress` notification (`0.0..1.0`) for an in-flight request. */
  reportProgress(reqId: bigint, progress: number, message?: string): void {
    if (this.stopped || this.disposed || !this.handle) return;
    this.api.hostReportProgress(this.handle, reqId, progress, message ?? null);
  }

  /** Broadcasts a pre-serialized JSON event payload to authenticated guests. */
  publishEventJson(topic: string, payloadJson: Uint8Array): void {
    if (this.stopped || this.disposed || !this.handle) return;
    throwIfStatusError(
      this.api,
      this.api.hostPublishEvent(this.handle, topic, payloadJson.byteLength > 0 ? payloadJson : null, payloadJson.byteLength),
      "vivarium_host_publish_event",
    );
  }

  /** Allocates a pinned zero-copy shared-memory blob (`ownerSessionId = 0n` for host-owned). */
  allocBlob(byteLength: number, clientReadOnly = false, ownerSessionId = 0n): SharedBlob {
    const outDesc: [unknown] = [null];
    const outPin: [unknown] = [null];
    const outPtr: [unknown] = [null];
    throwIfStatusError(
      this.api,
      this.api.shmAllocBlob(this.requireHandle(), byteLength, clientReadOnly ? 1 : 0, ownerSessionId, outDesc, outPin, outPtr),
      "vivarium_shm_alloc_blob",
    );
    const desc = JSON.parse(takeOwnedString(this.api, outDesc[0])) as BlobRef;
    return new SharedBlob(outPin[0], outPtr[0], byteLength, clientReadOnly, desc);
  }

  /** Allocates a pinned zero-copy DLPack-aligned shared-memory tensor. */
  allocTensor(dtype: string, shape: number[], clientReadOnly = false, ownerSessionId = 0n): SharedTensor {
    const shapeArr = BigInt64Array.from(shape.map((n) => BigInt(n)));
    const outDesc: [unknown] = [null];
    const outPin: [unknown] = [null];
    const outPtr: [unknown] = [null];
    const outLen: [bigint] = [0n];
    throwIfStatusError(
      this.api,
      this.api.shmAllocTensor(
        this.requireHandle(),
        dtype,
        shapeArr,
        shapeArr.length,
        clientReadOnly ? 1 : 0,
        ownerSessionId,
        outDesc,
        outPin,
        outPtr,
        outLen,
      ),
      "vivarium_shm_alloc_tensor",
    );
    const desc = JSON.parse(takeOwnedString(this.api, outDesc[0])) as TensorRef;
    return new SharedTensor(outPin[0], outPtr[0], Number(outLen[0]), desc);
  }

  /** Pins an existing shared-memory lease by ID. */
  pinLease(leaseId: string): SharedBlob {
    const outPin: [unknown] = [null];
    const outPtr: [unknown] = [null];
    const outLen: [bigint] = [0n];
    const outRo: [number] = [0];
    throwIfStatusError(
      this.api,
      this.api.shmPinLease(this.requireHandle(), leaseId, outPin, outPtr, outLen, outRo),
      "vivarium_shm_pin_lease",
    );
    return new SharedBlob(outPin[0], outPtr[0], Number(outLen[0]), outRo[0] !== 0, null);
  }

  /** Releases a shared-memory lease by ID. */
  releaseLease(leaseId: string): void {
    throwIfStatusError(
      this.api,
      this.api.shmReleaseLease(this.requireHandle(), leaseId),
      "vivarium_shm_release_lease",
    );
  }

  private requireHandle(): unknown {
    if (!this.handle || this.disposed) throw new Error("VivariumHost has been disposed.");
    return this.handle;
  }

  private track(promise: Promise<void>): void {
    this.inflight.add(promise);
    void promise.finally(() => {
      this.inflight.delete(promise);
    });
  }

  private async pumpLoop(): Promise<void> {
    const evBuf = Buffer.alloc(this.api.eventSize);
    while (!this.stopped && this.handle) {
      evBuf.fill(0);
      const status = await this.api.hostWaitEventAsync(this.handle, 200, evBuf);
      if (status !== VivariumStatus.Ok || this.stopped) break;
      const ev = this.api.koffiMod.decode(evBuf, this.api.eventType) as NativeEventStruct;
      if (ev.kind === VivariumEventKind.None) continue;
      try {
        this.handleEvent(ev);
      } finally {
        this.api.eventFree(evBuf);
      }
    }
  }

  private handleEvent(ev: NativeEventStruct): void {
    switch (ev.kind) {
      case VivariumEventKind.Request: {
        const reqId = BigInt(ev.req_id);
        const txId = BigInt(ev.tx_id);
        const sessionId = BigInt(ev.session_id);
        const method = ev.text_utf8 ? (this.api.koffiMod.decode(ev.text_utf8, "char", -1) as string) : "";
        let payload: Uint8Array;
        if (ev.payload_ptr && ev.payload_len > 0) {
          const raw = this.api.koffiMod.decode(ev.payload_ptr, "uint8_t", ev.payload_len) as Uint8Array;
          payload = new Uint8Array(raw);
        } else {
          payload = new Uint8Array(0);
        }
        const ac = new AbortController();
        this.cancels.set(reqId, ac);
        const ctx = new VivariumRequestContext(this, reqId, txId, sessionId, ac.signal);
        this.track(this.dispatchOne(ctx, method, payload, ac));
        break;
      }
      case VivariumEventKind.Cancel: {
        const target = BigInt(ev.req_id);
        this.cancels.get(target)?.abort();
        break;
      }
      case VivariumEventKind.TxBegin: {
        const reqId = BigInt(ev.req_id);
        const txId = BigInt(ev.tx_id);
        const label = ev.text_utf8 ? (this.api.koffiMod.decode(ev.text_utf8, "char", -1) as string) : "";
        this.track(this.handleTx(reqId, () => this.txHandler?.begin(txId, label)));
        break;
      }
      case VivariumEventKind.TxCommit: {
        const reqId = BigInt(ev.req_id);
        const txId = BigInt(ev.tx_id);
        this.track(this.handleTx(reqId, () => this.txHandler?.commit(txId)));
        break;
      }
      case VivariumEventKind.TxRollback: {
        const reqId = BigInt(ev.req_id);
        const txId = BigInt(ev.tx_id);
        this.track(this.handleTx(reqId, () => this.txHandler?.rollback(txId)));
        break;
      }
      default:
        break;
    }
  }

  private async dispatchOne(
    ctx: VivariumRequestContext,
    method: string,
    payload: Uint8Array,
    ac: AbortController,
  ): Promise<void> {
    try {
      const result = await this.dispatcher(ctx, method, payload);
      this.replyOk(ctx.reqId, result.byteLength > 0 ? result : NULL_JSON);
    } catch (err) {
      if (ac.signal.aborted || (err instanceof Error && err.name === "AbortError")) {
        this.replyErr(ctx.reqId, VivariumErrorCodes.OperationCancelled, "operation cancelled");
      } else if (err instanceof VivariumRpcError) {
        this.replyErr(ctx.reqId, err.rpcCode, err.message, err.dataJson);
      } else {
        this.replyErr(ctx.reqId, VivariumErrorCodes.InternalError, err instanceof Error ? err.message : String(err));
      }
    } finally {
      this.cancels.delete(ctx.reqId);
    }
  }

  private async handleTx(reqId: bigint, fn: () => Promise<void> | void): Promise<void> {
    try {
      await fn();
      this.replyOk(reqId, NULL_JSON);
    } catch (err) {
      this.replyErr(reqId, VivariumErrorCodes.TransactionAborted, err instanceof Error ? err.message : String(err));
    }
  }

  private replyOk(reqId: bigint, jsonBytes: Uint8Array): void {
    if (this.stopped || this.disposed || !this.handle) return;
    this.api.hostReplyOk(this.handle, reqId, jsonBytes, jsonBytes.byteLength);
  }

  private replyErr(reqId: bigint, code: number, message: string, dataJson?: Uint8Array): void {
    if (this.stopped || this.disposed || !this.handle) return;
    this.api.hostReplyErr(
      this.handle,
      reqId,
      code,
      message,
      dataJson && dataJson.byteLength > 0 ? dataJson : null,
      dataJson?.byteLength ?? 0,
    );
  }
}

/**
 * Decodes a UTF-8 JSON byte array into a JavaScript value.
 *
 * @param bytes - Raw UTF-8 JSON payload bytes (empty returns `{}`).
 * @returns Parsed JavaScript value.
 */
export function decodeUtf8Json(bytes: Uint8Array): unknown {
  if (bytes.byteLength === 0) return {};
  return JSON.parse(decoder.decode(bytes));
}

/**
 * Encodes a JavaScript value as a UTF-8 JSON `Uint8Array`.
 *
 * @param value - JSON-serializable value to encode.
 * @returns UTF-8 encoded JSON bytes.
 */
export function encodeUtf8Json(value: unknown): Uint8Array {
  return encoder.encode(JSON.stringify(value));
}

/**
 * Invokes `vivarium_python_ensure_bundle` from `vivarium_ffi` to provision a portable CPython bundle.
 *
 * @param options - Provisioning configuration including destination directory and optional packages.
 * @returns Resolved Python executable path and whether an existing stamped bundle was reused.
 */
export function ensurePythonBundle(options: {
  outputDir: string;
  outputSubdir?: string;
  version?: string;
  distribution?: string;
  rid?: string;
  cacheDir?: string;
  archivePath?: string;
  archiveUrl?: string;
  archiveSha256?: string;
  packages?: string[];
  requirementsPath?: string;
  wheelhouseDir?: string;
  offline?: boolean;
}): { executablePath: string; cacheHit: boolean } {
  const api = loadVivariumFfi();
  const opts = {
    output_dir: options.outputDir,
    output_subdir: options.outputSubdir ?? null,
    version: options.version ?? null,
    distribution: options.distribution ?? null,
    rid: options.rid ?? null,
    cache_dir: options.cacheDir ?? null,
    archive_path: options.archivePath ?? null,
    archive_url: options.archiveUrl ?? null,
    archive_sha256: options.archiveSha256 ?? null,
    packages: options.packages && options.packages.length > 0 ? options.packages : null,
    package_count: options.packages?.length ?? 0,
    requirements_path: options.requirementsPath ?? null,
    wheelhouse_dir: options.wheelhouseDir ?? null,
    offline: options.offline ? 1 : 0,
  };
  const outExe: [unknown] = [null];
  const outHit: [number] = [0];
  throwIfStatusError(api, api.pythonEnsureBundle(opts, outExe, outHit), "vivarium_python_ensure_bundle");
  return {
    executablePath: takeOwnedString(api, outExe[0]),
    cacheHit: outHit[0] !== 0,
  };
}
