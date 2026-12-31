import {
  assertNoNul,
  loadVivariumFfi,
  sanitizeNul,
  takeOwnedString,
  throwIfStatusError,
  toSafeByteLength,
  type NativeEventStruct,
  type VivariumFfiApi,
} from "./ffi.js";
import { parseLosslessJson, stringifyLosslessJson } from "./json.js";
import { SharedBlob, SharedTensor } from "./shm.js";
import {
  VivariumErrorCodes,
  VivariumEventKind,
  VivariumRpcError,
  VivariumStatus,
  type BlobRef,
  type TensorRef,
  type VivariumHostOptions,
  type VivariumResolvedPython,
  type VivariumScriptOptions,
  type VivariumScriptResult,
  type VivariumTransactionHandler,
} from "./types.js";

/**
 * Shared UTF-8 encoder used for serializing JSON-RPC response payloads.
 */
const encoder = new TextEncoder();
/**
 * Shared UTF-8 decoder used for deserializing incoming JSON-RPC payloads.
 */
const decoder = new TextDecoder();
/**
 * Pre-encoded UTF-8 bytes for JSON `null`, returned for void or empty replies.
 */
const NULL_JSON = encoder.encode("null");

/**
 * Handler callback invoked for every incoming JSON-RPC request.
 *
 * @param ctx - Request-scoped context exposing progress, cancellation, and shared-memory helpers.
 * @param method - Fully qualified JSON-RPC method name.
 * @param payload - Raw UTF-8 JSON parameter bytes.
 * @returns Serialized UTF-8 JSON result bytes (or an empty array for `null`).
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

  /**
   * Creates a request context for a single incoming RPC call.
   *
   * @param host - Owning host runtime instance.
   * @param reqId - Unique native request identifier for replying and progress updates.
   * @param txId - Active transaction ID, or `0n` outside a transaction.
   * @param sessionId - Calling guest session ID used for session-owned SHM allocations.
   * @param signal - Abort signal fired if the guest sends `$/cancelRequest` or host stops.
   */
  constructor(host: VivariumHost, reqId: bigint, txId: bigint, sessionId: bigint, signal: AbortSignal) {
    this.host = host;
    this.reqId = reqId;
    this.txId = txId;
    this.sessionId = sessionId;
    this.signal = signal;
  }

  /**
   * Emits a `$/progress` notification (`0.0..1.0`) for this request.
   *
   * @param progress - Normalized completion fraction in `0.0..1.0`.
   * @param message - Optional human-readable progress text.
   */
  reportProgress(progress: number, message?: string): void {
    this.host.reportProgress(this.reqId, progress, message);
  }

  /**
   * Allocates a shared-memory blob owned by the calling guest session.
   *
   * @param byteLength - Requested logical buffer size in bytes.
   * @param clientReadOnly - When `true`, guests receive a read-only mapping descriptor.
   * @returns Pinned blob wrapper whose `descriptor` can be returned to the guest.
   */
  allocBlob(byteLength: number, clientReadOnly = false): SharedBlob {
    return this.host.allocBlob(byteLength, clientReadOnly, this.sessionId);
  }

  /**
   * Allocates a shared-memory tensor owned by the calling guest session.
   *
   * @param dtype - Canonical element dtype string such as `"f32"`.
   * @param shape - Tensor dimension extents (`number` or `bigint`).
   * @param clientReadOnly - When `true`, guests receive a read-only mapping descriptor.
   * @returns Pinned tensor wrapper whose `descriptor` can be returned to the guest.
   */
  allocTensor(dtype: string, shape: ReadonlyArray<number | bigint>, clientReadOnly = false): SharedTensor {
    return this.host.allocTensor(dtype, shape, clientReadOnly, this.sessionId);
  }

  /**
   * Pins an existing shared-memory lease by ID.
   *
   * @param leaseId - Lease identifier received from a `BlobRef` or `TensorRef`.
   * @returns Pinned blob view protecting the backing mapping until `close` is called.
   */
  pinLease(leaseId: string): SharedBlob {
    return this.host.pinLease(leaseId);
  }
}

/**
 * Poll-based TypeScript host runtime wrapping `vivarium_ffi` via `koffi` with zero reverse callbacks.
 */
export class VivariumHost {
  /** Loaded native FFI binding table. */
  private readonly api: VivariumFfiApi;
  /** Opaque native host handle, cleared to `null` once destroyed. */
  private handle: unknown | null;
  /** User-supplied request dispatcher invoked for `Request` events. */
  private readonly dispatcher: VivariumDispatcher;
  /** Optional transaction lifecycle handler invoked for `TxBegin`/`TxCommit`/`TxRollback`. */
  private readonly txHandler?: VivariumTransactionHandler;
  /** Optional callback invoked on the serial command lane when a guest session disconnects. */
  private readonly onSessionClosed?: (sessionId: bigint) => void;
  /** Active per-request `AbortController` map keyed by native `reqId`. */
  private readonly cancels = new Map<bigint, AbortController>();
  /** Pending script execution waiters keyed by native `procId`. */
  private readonly scriptWaiters = new Map<
    bigint,
    {
      stdout: string[];
      stderr: string[];
      onOutput?: (line: string, isStderr: boolean) => void;
      resolve: (res: VivariumScriptResult) => void;
    }
  >();
  /** Set of all running request and transaction handler promises awaited during `stop`/`dispose`. */
  private readonly inflight = new Set<Promise<void>>();
  /** FIFO promise chain serializing commands, transactional requests, and tx lifecycle events. */
  private serialChain: Promise<void> = Promise.resolve();
  /** Signals the poll pump loop to exit and suppresses late native replies. */
  private stopped = false;
  /** Guards `dispose` so the native handle is destroyed at most once. */
  private disposed = false;
  /** Promise representing the running asynchronous event pump loop, or `null` when stopped. */
  private pumpPromise: Promise<void> | null = null;

  /**
   * Creates a new Vivarium host from normalized schema JSON.
   *
   * @param schemaJson - Normalized `SchemaIr` JSON string (`schemaVersion: "0.1"`).
   * @param dispatcher - Callback handling incoming JSON-RPC method requests.
   * @param options - Optional endpoint, auth, discovery, quota, and timeout configuration.
   * @param txHandler - Optional callback handling transaction begin, commit, and rollback events.
   */
  constructor(
    schemaJson: string,
    dispatcher: VivariumDispatcher,
    options?: VivariumHostOptions,
    txHandler?: VivariumTransactionHandler,
  ) {
    this.api = loadVivariumFfi();
    this.dispatcher = dispatcher;
    this.txHandler = txHandler;
    this.onSessionClosed = options?.onSessionClosed;

    // Validate string config options against embedded NUL bytes before crossing koffi.
    assertNoNul(schemaJson, "schemaJson");
    if (options?.customEndpoint) assertNoNul(options.customEndpoint, "customEndpoint");
    if (options?.customAuthToken) assertNoNul(options.customAuthToken, "customAuthToken");
    if (options?.windowTitle) assertNoNul(options.windowTitle, "windowTitle");
    if (options?.sessionDiscoveryBaseDir) assertNoNul(options.sessionDiscoveryBaseDir, "sessionDiscoveryBaseDir");
    if (options?.sharedMemoryDir) assertNoNul(options.sharedMemoryDir, "sharedMemoryDir");
    if (options?.xdgRuntimeDir) assertNoNul(options.xdgRuntimeDir, "xdgRuntimeDir");

    // Zero values let the Rust runtime apply its built-in defaults for limits and timeouts.
    const cfg = {
      schema_json: schemaJson,
      custom_endpoint: options?.customEndpoint || null,
      custom_auth_token: options?.customAuthToken || null,
      window_title: options?.windowTitle || null,
      enable_session_discovery: options?.enableSessionDiscovery ? 1 : 0,
      session_discovery_base_dir: options?.sessionDiscoveryBaseDir || null,
      shared_memory_dir: options?.sharedMemoryDir || null,
      xdg_runtime_dir: options?.xdgRuntimeDir || null,
      max_frame_bytes: options?.maxFrameBytes ?? 0,
      max_concurrent_sessions: options?.maxConcurrentSessions ?? 0,
      max_shm_bytes_per_session: options?.maxShmBytesPerSession ?? 0,
      max_total_shm_bytes: options?.maxTotalShmBytes ?? 0,
      interactive_tx_timeout_ms: options?.interactiveTxTimeoutMs ?? 0,
      handshake_timeout_ms: options?.handshakeTimeoutMs ?? 15_000,
    };
    const outHost: [unknown] = [null];
    throwIfStatusError(this.api, this.api.hostCreate(cfg, outHost), "vivarium_host_create");
    this.handle = outHost[0];
  }

  /**
   * Active IPC endpoint path after {@link start}.
   */
  get endpoint(): string {
    const out: [unknown] = [null];
    throwIfStatusError(this.api, this.api.hostGetEndpoint(this.requireHandle(), out), "vivarium_host_get_endpoint");
    return takeOwnedString(this.api, out[0]);
  }

  /**
   * Active 256-bit authentication token.
   */
  get authToken(): string {
    const out: [unknown] = [null];
    throwIfStatusError(this.api, this.api.hostGetAuthToken(this.requireHandle(), out), "vivarium_host_get_auth_token");
    return takeOwnedString(this.api, out[0]);
  }

  /**
   * Unique host instance identifier used in session discovery metadata.
   */
  get instanceId(): string {
    const out: [unknown] = [null];
    throwIfStatusError(this.api, this.api.hostGetInstanceId(this.requireHandle(), out), "vivarium_host_get_instance_id");
    return takeOwnedString(this.api, out[0]);
  }

  /**
   * Session discovery JSON file path, or `""` when discovery is disabled.
   */
  get sessionFilePath(): string {
    const out: [unknown] = [null];
    throwIfStatusError(
      this.api,
      this.api.hostGetSessionFilePath(this.requireHandle(), out),
      "vivarium_host_get_session_file_path",
    );
    return takeOwnedString(this.api, out[0]);
  }

  /**
   * OS-waitable wakeup handle (Win32 Event HANDLE or Unix read fd).
   */
  get wakeupHandle(): bigint {
    const out: [bigint] = [0n];
    throwIfStatusError(this.api, this.api.hostGetWakeupHandle(this.requireHandle(), out), "vivarium_host_get_wakeup_handle");
    return out[0];
  }

  /**
   * Starts the IPC listener and asynchronous Poll event pump.
   */
  start(): void {
    this.stopped = false;
    throwIfStatusError(this.api, this.api.hostStart(this.requireHandle()), "vivarium_host_start");
    this.pumpPromise = this.pumpLoop();
  }

  /**
   * Stops the IPC listener and waits for the pump loop and all in-flight handlers to finish.
   */
  async stop(): Promise<void> {
    if (!this.stopped) {
      this.stopped = true;
      // Abort every active request signal before stopping native I/O so async handlers unblock.
      for (const c of this.cancels.values()) c.abort();
      this.cancels.clear();
      // Resolve any pending runScript waiters as cancelled so shutdown cannot hang forever.
      for (const [procId, waiter] of this.scriptWaiters.entries()) {
        waiter.resolve({
          procId,
          exitCode: -1,
          timedOut: false,
          cancelled: true,
          stdout: waiter.stdout,
          stderr: waiter.stderr,
        });
      }
      this.scriptWaiters.clear();
      if (this.handle) {
        this.api.hostStop(this.handle);
      }
    }
    if (this.pumpPromise) {
      await this.pumpPromise;
      this.pumpPromise = null;
    }
    // Wait for detached handler promises to settle so no task touches `this.handle` after destroy.
    if (this.inflight.size > 0) {
      await Promise.allSettled([...this.inflight]);
    }
  }

  /**
   * Stops the host, awaits all in-flight handlers, and destroys the native handle idempotently.
   */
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

  /**
   * Emits a `$/progress` notification (`0.0..1.0`) for an in-flight request.
   *
   * @param reqId - Native request identifier being updated.
   * @param progress - Normalized completion fraction in `0.0..1.0`.
   * @param message - Optional human-readable progress text.
   */
  reportProgress(reqId: bigint, progress: number, message?: string): void {
    if (this.stopped || this.disposed || !this.handle) return;
    const clean = message !== undefined ? sanitizeNul(message) : null;
    const status = this.api.hostReportProgress(this.handle, reqId, progress, clean);
    if (status !== VivariumStatus.Ok && status !== VivariumStatus.NotFound) {
      throwIfStatusError(this.api, status, "vivarium_host_report_progress");
    }
  }

  /**
   * Broadcasts a pre-serialized JSON event payload to authenticated guests.
   *
   * @param topic - Event topic name defined by the contract.
   * @param payloadJson - Pre-encoded UTF-8 JSON bytes for the event payload.
   */
  publishEventJson(topic: string, payloadJson: Uint8Array): void {
    if (this.stopped || this.disposed || !this.handle) return;
    assertNoNul(topic, "topic");
    throwIfStatusError(
      this.api,
      this.api.hostPublishEvent(this.handle, topic, payloadJson.byteLength > 0 ? payloadJson : null, payloadJson.byteLength),
      "vivarium_host_publish_event",
    );
  }

  /**
   * Allocates a pinned zero-copy shared-memory blob (`ownerSessionId = 0n` for host-owned).
   *
   * @param byteLength - Requested logical size in bytes.
   * @param clientReadOnly - When `true`, guests receive a read-only descriptor.
   * @param ownerSessionId - Owning guest session ID, or `0n` for host-owned lifetime.
   * @returns Pinned blob wrapper with populated wire descriptor.
   */
  allocBlob(byteLength: number, clientReadOnly = false, ownerSessionId = 0n): SharedBlob {
    if (!Number.isSafeInteger(byteLength) || byteLength < 0) {
      throw new RangeError(`byteLength must be a non-negative safe integer: ${String(byteLength)}`);
    }
    const outDesc: [unknown] = [null];
    const outPin: [unknown] = [null];
    const outPtr: [unknown] = [null];
    throwIfStatusError(
      this.api,
      this.api.shmAllocBlob(this.requireHandle(), byteLength, clientReadOnly ? 1 : 0, ownerSessionId, outDesc, outPin, outPtr),
      "vivarium_shm_alloc_blob",
    );
    try {
      const desc = JSON.parse(takeOwnedString(this.api, outDesc[0])) as BlobRef;
      return new SharedBlob(outPin[0], outPtr[0], byteLength, clientReadOnly, desc);
    } catch (err) {
      // Release the native pin immediately if descriptor decoding fails.
      if (outPin[0]) this.api.shmPinDestroy(outPin[0]);
      throw err;
    }
  }

  /**
   * Allocates a pinned zero-copy DLPack-aligned shared-memory tensor.
   *
   * @param dtype - Canonical scalar dtype string such as `"f32"`.
   * @param shape - Tensor dimension extents (`number` or `bigint`).
   * @param clientReadOnly - When `true`, guests receive a read-only descriptor.
   * @param ownerSessionId - Owning guest session ID, or `0n` for host-owned lifetime.
   * @returns Pinned tensor wrapper with populated wire descriptor.
   */
  allocTensor(
    dtype: string,
    shape: ReadonlyArray<number | bigint>,
    clientReadOnly = false,
    ownerSessionId = 0n,
  ): SharedTensor {
    assertNoNul(dtype, "dtype");
    const shapeArr = BigInt64Array.from(
      shape.map((n) => {
        if (typeof n === "bigint") {
          if (n < 0n) throw new RangeError(`shape dimension must be non-negative: ${n.toString()}`);
          return n;
        }
        if (!Number.isSafeInteger(n) || n < 0) {
          throw new RangeError(`shape dimension must be a non-negative safe integer: ${String(n)}`);
        }
        return BigInt(n);
      }),
    );
    const outDesc: [unknown] = [null];
    const outPin: [unknown] = [null];
    const outPtr: [unknown] = [null];
    const outLen: [number | bigint] = [0n];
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
    try {
      const desc = JSON.parse(takeOwnedString(this.api, outDesc[0])) as TensorRef;
      const safeLen = toSafeByteLength(outLen[0], "allocTensor byteLength");
      return new SharedTensor(outPin[0], outPtr[0], safeLen, desc);
    } catch (err) {
      // Release the native pin immediately if descriptor decoding or length validation fails.
      if (outPin[0]) this.api.shmPinDestroy(outPin[0]);
      throw err;
    }
  }

  /**
   * Pins an existing shared-memory lease by ID.
   *
   * @param leaseId - Unique lease identifier managed by the host arena.
   * @returns Pinned blob view for accessing the mapping safely.
   */
  pinLease(leaseId: string): SharedBlob {
    assertNoNul(leaseId, "leaseId");
    const outPin: [unknown] = [null];
    const outPtr: [unknown] = [null];
    const outLen: [number | bigint] = [0n];
    const outRo: [number] = [0];
    throwIfStatusError(
      this.api,
      this.api.shmPinLease(this.requireHandle(), leaseId, outPin, outPtr, outLen, outRo),
      "vivarium_shm_pin_lease",
    );
    try {
      const safeLen = toSafeByteLength(outLen[0], "pinLease byteLength");
      return new SharedBlob(outPin[0], outPtr[0], safeLen, outRo[0] !== 0, null);
    } catch (err) {
      if (outPin[0]) this.api.shmPinDestroy(outPin[0]);
      throw err;
    }
  }

  /**
   * Releases a shared-memory lease by ID.
   *
   * @param leaseId - Lease identifier to release in the host arena.
   */
  releaseLease(leaseId: string): void {
    assertNoNul(leaseId, "leaseId");
    throwIfStatusError(
      this.api,
      this.api.shmReleaseLease(this.requireHandle(), leaseId),
      "vivarium_shm_release_lease",
    );
  }

  /**
   * Spawns a supervised Python script asynchronously and returns its process ID.
   *
   * @param options - Script path, runtime overrides, CLI args, env vars, and limits.
   * @returns Unique supervised process identifier emitted in script events.
   */
  spawnScript(options: VivariumScriptOptions): bigint {
    if (this.stopped) {
      throw new Error("Cannot spawn script after VivariumHost.stop() has been called.");
    }
    assertNoNul(options.scriptPath, "scriptPath");
    if (options.pythonExecutable) assertNoNul(options.pythonExecutable, "pythonExecutable");
    if (options.appBaseDirectory) assertNoNul(options.appBaseDirectory, "appBaseDirectory");
    if (options.sdkDirectory) assertNoNul(options.sdkDirectory, "sdkDirectory");
    if (options.args) {
      for (const a of options.args) assertNoNul(a, "args[i]");
    }
    const envEntries = options.env ? Object.entries(options.env) : [];
    for (const [k, v] of envEntries) {
      assertNoNul(k, "env key");
      assertNoNul(v, "env value");
    }
    const envKeys = envEntries.length > 0 ? envEntries.map(([k]) => k) : null;
    const envValues = envEntries.length > 0 ? envEntries.map(([, v]) => v) : null;
    const opts = {
      script_path: options.scriptPath,
      python_executable: options.pythonExecutable ?? null,
      app_base_directory: options.appBaseDirectory ?? null,
      sdk_directory: options.sdkDirectory ?? null,
      args: options.args && options.args.length > 0 ? options.args : null,
      arg_count: options.args?.length ?? 0,
      env_keys: envKeys,
      env_values: envValues,
      env_count: envEntries.length,
      timeout_ms: options.timeoutMs ?? 0,
      max_captured_output_bytes: options.maxCapturedOutputBytes ?? 0,
    };
    const outProcId: [bigint] = [0n];
    throwIfStatusError(
      this.api,
      this.api.hostSpawnScript(this.requireHandle(), opts, outProcId),
      "vivarium_host_spawn_script",
    );
    return BigInt(outProcId[0]);
  }

  /**
   * Terminates a running supervised Python script and its descendant process tree.
   *
   * @param procId - Process identifier previously returned by {@link spawnScript}.
   */
  killScript(procId: bigint): void {
    if (this.disposed || !this.handle) return;
    const status = this.api.hostKillScript(this.handle, procId);
    if (status !== VivariumStatus.Ok && status !== VivariumStatus.NotFound) {
      throwIfStatusError(this.api, status, "vivarium_host_kill_script");
    }
  }

  /**
   * Spawns a supervised Python script and resolves once it exits with captured output lines.
   *
   * @param options - Script execution options.
   * @param onOutput - Optional streaming callback invoked for each stdout/stderr line.
   * @returns Completion result including exit status, flags, and captured output lines.
   */
  runScript(
    options: VivariumScriptOptions,
    onOutput?: (line: string, isStderr: boolean) => void,
  ): Promise<VivariumScriptResult> {
    if (this.stopped) {
      return Promise.reject(new Error("Cannot run script after VivariumHost.stop() has been called."));
    }
    return new Promise<VivariumScriptResult>((resolve, reject) => {
      try {
        const stdout: string[] = [];
        const stderr: string[] = [];
        const procId = this.spawnScript(options);
        this.scriptWaiters.set(procId, { stdout, stderr, onOutput, resolve });
      } catch (err) {
        reject(err);
      }
    });
  }

  /**
   * Returns the live native host handle or throws if already disposed.
   *
   * @returns Non-null opaque native host pointer.
   */
  private requireHandle(): unknown {
    if (!this.handle || this.disposed) throw new Error("VivariumHost has been disposed.");
    return this.handle;
  }

  /**
   * Registers an async handler promise so {@link stop} and {@link dispose} wait for completion.
   *
   * @param promise - Handler execution promise to track until settled.
   */
  private track(promise: Promise<void>): void {
    this.inflight.add(promise);
    void promise.finally(() => {
      this.inflight.delete(promise);
    });
  }

  /**
   * Appends a task onto the FIFO serial chain so commands and transaction boundaries keep order.
   *
   * @param fn - Asynchronous operation to run after all prior serialized operations settle.
   */
  private enqueueSerial(fn: () => Promise<void>): void {
    // Catch errors on the chain tail so one failing operation never stalls subsequent tasks.
    const next = this.serialChain.then(fn, fn);
    this.serialChain = next.catch(() => {});
    this.track(next);
  }

  /**
   * Continuously polls native host events on a libuv worker thread and dispatches them.
   */
  private async pumpLoop(): Promise<void> {
    // Reuse a single scratch struct buffer across polls; each non-empty event is freed
    // synchronously in `finally` after strings and payload bytes are copied into JS memory.
    const evBuf = Buffer.alloc(this.api.eventSize);
    while (!this.stopped && this.handle) {
      evBuf.fill(0);
      const status = await this.api.hostWaitEventAsync(this.handle, -1, evBuf);
      if (status !== VivariumStatus.Ok) break;
      const ev = this.api.koffiMod.decode(evBuf, this.api.eventType) as NativeEventStruct;
      if (ev.kind === VivariumEventKind.None) continue;
      if (this.stopped) {
        this.api.eventFree(evBuf);
        break;
      }
      try {
        this.handleEvent(ev);
      } finally {
        this.api.eventFree(evBuf);
      }
    }
  }

  /**
   * Copies fields out of a decoded native event and schedules the corresponding handler work.
   *
   * @param ev - Decoded `vivarium_event_t` valid only for the duration of this call.
   */
  private handleEvent(ev: NativeEventStruct): void {
    switch (ev.kind) {
      case VivariumEventKind.Request: {
        const reqId = BigInt(ev.req_id);
        const txId = BigInt(ev.tx_id);
        const sessionId = BigInt(ev.session_id);
        // Copy method string and payload bytes before `pumpLoop` calls `eventFree(evBuf)`.
        const method = ev.text_utf8 ? (this.api.koffiMod.decode(ev.text_utf8, "char", -1) as string) : "";
        let payload: Uint8Array;
        if (ev.payload_ptr && ev.payload_len > 0) {
          const payloadLen = toSafeByteLength(ev.payload_len, "event payload_len");
          const raw = this.api.koffiMod.decode(ev.payload_ptr, "uint8_t", payloadLen) as Uint8Array;
          payload = new Uint8Array(raw);
        } else {
          payload = new Uint8Array(0);
        }
        const ac = new AbortController();
        this.cancels.set(reqId, ac);
        const ctx = new VivariumRequestContext(this, reqId, txId, sessionId, ac.signal);
        // Serialize commands and transactional requests with TxBegin/Commit/Rollback to preserve order;
        // non-transactional read-only queries execute concurrently.
        if (ev.is_query === 0 || txId !== 0n) {
          this.enqueueSerial(() => this.dispatchOne(ctx, method, payload, ac));
        } else {
          this.track(this.dispatchOne(ctx, method, payload, ac));
        }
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
        this.enqueueSerial(() => this.handleTx(reqId, () => this.txHandler?.begin(txId, label)));
        break;
      }
      case VivariumEventKind.TxCommit: {
        const reqId = BigInt(ev.req_id);
        const txId = BigInt(ev.tx_id);
        this.enqueueSerial(() => this.handleTx(reqId, () => this.txHandler?.commit(txId)));
        break;
      }
      case VivariumEventKind.TxRollback: {
        const reqId = BigInt(ev.req_id);
        const txId = BigInt(ev.tx_id);
        this.enqueueSerial(() => this.handleTx(reqId, () => this.txHandler?.rollback(txId)));
        break;
      }
      case VivariumEventKind.SessionClosed: {
        if (this.onSessionClosed) {
          const cb = this.onSessionClosed;
          const sid = BigInt(ev.session_id);
          this.enqueueSerial(async () => {
            try {
              cb(sid);
            } catch {
              // Keep host pump alive if user disconnect hook throws.
            }
          });
        }
        break;
      }
      case VivariumEventKind.ScriptOutput: {
        const procId = BigInt(ev.proc_id);
        const line = ev.text_utf8 ? (this.api.koffiMod.decode(ev.text_utf8, "char", -1) as string) : "";
        const isStderr = ev.is_stderr !== 0;
        const waiter = this.scriptWaiters.get(procId);
        if (waiter) {
          if (isStderr) waiter.stderr.push(line);
          else waiter.stdout.push(line);
          try {
            waiter.onOutput?.(line, isStderr);
          } catch {
            // Keep pumpLoop alive if a user output callback throws.
          }
        }
        break;
      }
      case VivariumEventKind.ScriptExit: {
        const procId = BigInt(ev.proc_id);
        const waiter = this.scriptWaiters.get(procId);
        if (waiter) {
          this.scriptWaiters.delete(procId);
          waiter.resolve({
            procId,
            exitCode: ev.exit_code,
            timedOut: ev.timed_out !== 0,
            cancelled: ev.cancelled !== 0,
            stdout: waiter.stdout,
            stderr: waiter.stderr,
          });
        }
        break;
      }
      default:
        break;
    }
  }

  /**
   * Executes a single RPC request handler and maps completion or thrown errors to wire replies.
   *
   * @param ctx - Request context passed to the user dispatcher.
   * @param method - Fully qualified JSON-RPC method name.
   * @param payload - Detached UTF-8 JSON parameter bytes.
   * @param ac - Abort controller tracking cooperative cancellation for this request.
   */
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
      // Translate both abort signals and AbortError rejections into Vivarium's cancellation code.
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

  /**
   * Runs a transaction lifecycle callback and replies with `null` or `TransactionAborted`.
   *
   * @param reqId - Native request identifier for the transaction control message.
   * @param fn - Transaction hook invocation (`begin`, `commit`, or `rollback`).
   */
  private async handleTx(reqId: bigint, fn: () => Promise<void> | void): Promise<void> {
    try {
      await fn();
      this.replyOk(reqId, NULL_JSON);
    } catch (err) {
      this.replyErr(reqId, VivariumErrorCodes.TransactionAborted, err instanceof Error ? err.message : String(err));
    }
  }

  /**
   * Sends a successful raw JSON reply if the host is still active.
   *
   * @param reqId - Native request identifier to complete.
   * @param jsonBytes - Pre-encoded UTF-8 JSON result bytes.
   */
  private replyOk(reqId: bigint, jsonBytes: Uint8Array): void {
    if (this.stopped || this.disposed || !this.handle) return;
    const status = this.api.hostReplyOk(this.handle, reqId, jsonBytes, jsonBytes.byteLength);
    if (status !== VivariumStatus.Ok && status !== VivariumStatus.NotFound) {
      this.replyErr(reqId, VivariumErrorCodes.InternalError, `reply_ok failed with status ${status}`);
    }
  }

  /**
   * Sends a structured JSON-RPC error reply if the host is still active.
   *
   * @param reqId - Native request identifier to fail.
   * @param code - Numeric JSON-RPC error code.
   * @param message - Human-readable error message.
   * @param dataJson - Optional pre-encoded UTF-8 JSON payload for `error.data`.
   */
  private replyErr(reqId: bigint, code: number, message: string, dataJson?: Uint8Array): void {
    if (this.stopped || this.disposed || !this.handle) return;
    this.api.hostReplyErr(
      this.handle,
      reqId,
      code,
      sanitizeNul(message),
      dataJson && dataJson.byteLength > 0 ? dataJson : null,
      dataJson?.byteLength ?? 0,
    );
  }
}

/**
 * Decodes a UTF-8 JSON byte array using the lossless 64-bit integer parser.
 *
 * @param bytes - Raw UTF-8 JSON payload bytes (empty returns `{}`).
 * @returns Parsed JavaScript value with out-of-safe-range integers as `bigint`.
 */
export function decodeUtf8Json(bytes: Uint8Array): unknown {
  if (bytes.byteLength === 0) return {};
  return parseLosslessJson(decoder.decode(bytes));
}

/**
 * Encodes a JavaScript value as a UTF-8 JSON `Uint8Array`, preserving `bigint` values exactly.
 *
 * @param value - JSON-serializable value to encode (supports `bigint`).
 * @returns UTF-8 encoded JSON bytes.
 */
export function encodeUtf8Json(value: unknown): Uint8Array {
  return encoder.encode(stringifyLosslessJson(value));
}

/**
 * Resolves a CPython interpreter using explicit, bundled, virtual environment, and `PATH` lookup.
 *
 * @param options - Optional explicit executable path and host base directory.
 * @returns Resolved executable path and numeric `PythonSource` discriminant.
 */
export function resolvePython(options?: {
  preferredPath?: string;
  appBaseDir?: string;
}): VivariumResolvedPython {
  const api = loadVivariumFfi();
  const preferred = options?.preferredPath ? assertNoNul(options.preferredPath, "preferredPath") : null;
  const appBase = options?.appBaseDir ? assertNoNul(options.appBaseDir, "appBaseDir") : null;
  const outExe: [unknown] = [null];
  const outSource: [number] = [0];
  throwIfStatusError(api, api.pythonResolve(preferred, appBase, outExe, outSource), "vivarium_python_resolve");
  return {
    executablePath: takeOwnedString(api, outExe[0]),
    source: outSource[0],
  };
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
  assertNoNul(options.outputDir, "outputDir");
  if (options.outputSubdir) assertNoNul(options.outputSubdir, "outputSubdir");
  if (options.version) assertNoNul(options.version, "version");
  if (options.distribution) assertNoNul(options.distribution, "distribution");
  if (options.rid) assertNoNul(options.rid, "rid");
  if (options.cacheDir) assertNoNul(options.cacheDir, "cacheDir");
  if (options.archivePath) assertNoNul(options.archivePath, "archivePath");
  if (options.archiveUrl) assertNoNul(options.archiveUrl, "archiveUrl");
  if (options.archiveSha256) assertNoNul(options.archiveSha256, "archiveSha256");
  if (options.requirementsPath) assertNoNul(options.requirementsPath, "requirementsPath");
  if (options.wheelhouseDir) assertNoNul(options.wheelhouseDir, "wheelhouseDir");
  if (options.packages) {
    for (let i = 0; i < options.packages.length; i += 1) {
      assertNoNul(options.packages[i], `packages[${i}]`);
    }
  }
  // Pass `null` when empty so native code skips marshaling a zero-length `const char**`.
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

/**
 * Generates a zero-dependency Python guest SDK package from normalized `SchemaIr` JSON.
 *
 * @param schemaIrJson - UTF-8 `SchemaIr` JSON string (`schemaVersion: "0.1"`).
 * @param outputDir - Destination directory receiving `<package_name>/` and `pyproject.toml`.
 */
export function exportPythonSdk(schemaIrJson: string, outputDir: string): void {
  const api = loadVivariumFfi();
  assertNoNul(schemaIrJson, "schemaIrJson");
  assertNoNul(outputDir, "outputDir");
  throwIfStatusError(api, api.pythonExportSdk(schemaIrJson, outputDir), "vivarium_python_export_sdk");
}
