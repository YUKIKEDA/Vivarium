import fs from "node:fs";
import { createRequire } from "node:module";
import path from "node:path";
import { fileURLToPath } from "node:url";
import koffi from "koffi";
import { VivariumNativeError, VivariumStatus } from "./types.js";

/**
 * Raw decoded layout of `vivarium_event_t` returned by `vivarium_host_wait_event`.
 *
 * String and payload pointers remain owned by native memory until
 * `vivarium_event_free` is called for the enclosing event buffer.
 */
export interface NativeEventStruct {
  /** Event discriminator matching `VivariumEventKind`. */
  kind: number;
  /** Unique host request identifier for request, cancel, and tx events. */
  req_id: bigint;
  /** Active transaction identifier, or `0n` outside a transaction. */
  tx_id: bigint;
  /** Guest session identifier associated with this event. */
  session_id: bigint;
  /** Script subprocess identifier for script lifecycle events. */
  proc_id: bigint;
  /** Non-zero when a request represents a read-only query method. */
  is_query: number;
  /** Non-zero when script output originated from stderr. */
  is_stderr: number;
  /** Non-zero when a script execution terminated due to timeout. */
  timed_out: number;
  /** Non-zero when a script execution terminated due to cancellation. */
  cancelled: number;
  /** Process exit status reported on script exit events. */
  exit_code: number;
  /** Borrowed NUL-terminated UTF-8 string pointer (method name, tx label, or text). */
  text_utf8: unknown;
  /** Borrowed pointer to raw request or event payload bytes. */
  payload_ptr: unknown;
  /** Length in bytes of the buffer addressed by `payload_ptr`. */
  payload_len: number | bigint;
}

/**
 * Bound C99 ABI entry points and metadata loaded from the `vivarium_ffi` native library.
 */
export interface VivariumFfiApi {
  /** Loaded `koffi` module instance used for struct encoding, decoding, and buffer copies. */
  koffiMod: typeof koffi;
  /** Native byte size of `vivarium_event_t` used to size poll output buffers. */
  eventSize: number;
  /** Registered `koffi` struct descriptor for `vivarium_event_t`. */
  eventType: koffi.IKoffiCType;
  /** Returns the thread-local error message from the most recent failing FFI call. */
  lastErrorMessage: () => string | null;
  /** Releases an owned UTF-8 string previously returned by `vivarium_ffi`. */
  stringFree: (ptr: unknown) => void;
  /** Allocates a native host handle from a `vivarium_host_config_t` object. */
  hostCreate: (cfg: Record<string, unknown>, outHost: [unknown]) => number;
  /** Starts the IPC listener and background event pump for a host handle. */
  hostStart: (host: unknown) => number;
  /** Signals the host IPC listener to stop accepting work and unblock pending waits. */
  hostStop: (host: unknown) => void;
  /** Frees all native resources owned by a stopped host handle. */
  hostDestroy: (host: unknown) => void;
  /** Retrieves the active IPC endpoint path as a native-owned UTF-8 string. */
  hostGetEndpoint: (host: unknown, outStr: [unknown]) => number;
  /** Retrieves the active 256-bit authentication token as a native-owned UTF-8 string. */
  hostGetAuthToken: (host: unknown, outStr: [unknown]) => number;
  /** Retrieves the unique host instance identifier as a native-owned UTF-8 string. */
  hostGetInstanceId: (host: unknown, outStr: [unknown]) => number;
  /** Retrieves the session discovery JSON file path, or empty string when disabled. */
  hostGetSessionFilePath: (host: unknown, outStr: [unknown]) => number;
  /** Retrieves the OS-waitable wakeup handle or read fd for the event queue. */
  hostGetWakeupHandle: (host: unknown, outHandle: [bigint]) => number;
  /** Asynchronously waits for the next host event on a libuv worker thread. */
  hostWaitEventAsync: (host: unknown, timeoutMs: number, outEvent: Uint8Array) => Promise<number>;
  /** Releases native allocations embedded inside a polled `vivarium_event_t` buffer. */
  eventFree: (eventBuf: Uint8Array) => void;
  /** Sends a successful JSON-RPC response payload for `reqId`. */
  hostReplyOk: (host: unknown, reqId: bigint, jsonPtr: Uint8Array | null, jsonLen: number) => number;
  /** Sends a JSON-RPC error response with optional structured `data` JSON for `reqId`. */
  hostReplyErr: (
    host: unknown,
    reqId: bigint,
    code: number,
    msg: string,
    dataPtr: Uint8Array | null,
    dataLen: number,
  ) => number;
  /** Emits a `$/progress` notification for an in-flight request. */
  hostReportProgress: (host: unknown, reqId: bigint, progress: number, msg: string | null) => number;
  /** Broadcasts a JSON-encoded event payload on `topic` to authenticated guests. */
  hostPublishEvent: (host: unknown, topic: string, jsonPtr: Uint8Array | null, jsonLen: number) => number;
  /** Allocates and pins a zero-copy shared-memory blob inside the host arena. */
  shmAllocBlob: (
    host: unknown,
    byteLength: number,
    clientReadOnly: number,
    ownerSessionId: bigint,
    outDesc: [unknown],
    outPin: [unknown],
    outPtr: [unknown],
  ) => number;
  /** Allocates and pins a DLPack-aligned zero-copy shared-memory tensor. */
  shmAllocTensor: (
    host: unknown,
    dtype: string,
    shape: BigInt64Array,
    rank: number,
    clientReadOnly: number,
    ownerSessionId: bigint,
    outDesc: [unknown],
    outPin: [unknown],
    outPtr: [unknown],
    outByteLen: [number | bigint],
  ) => number;
  /** Pins an existing shared-memory lease by ID so its mapping stays live while accessed. */
  shmPinLease: (
    host: unknown,
    leaseId: string,
    outPin: [unknown],
    outPtr: [unknown],
    outByteLen: [number | bigint],
    outReadOnly: [number],
  ) => number;
  /** Releases a shared-memory lease tracked by the host arena. */
  shmReleaseLease: (host: unknown, leaseId: string) => number;
  /** Releases a native shared-memory pin handle previously returned by alloc or pin calls. */
  shmPinDestroy: (pin: unknown) => void;
  /** Spawns a supervised Python script asynchronously and returns its process ID. */
  hostSpawnScript: (host: unknown, opts: Record<string, unknown>, outProcId: [bigint]) => number;
  /** Terminates a supervised Python script and its descendant process tree. */
  hostKillScript: (host: unknown, procId: bigint) => number;
  /** Resolves a usable CPython interpreter path and origin discriminant. */
  pythonResolve: (
    preferredPath: string | null,
    appBaseDir: string | null,
    outExe: [unknown],
    outSource: [number],
  ) => number;
  /** Provisions or reuses a portable CPython bundle matching the supplied options. */
  pythonEnsureBundle: (
    opts: Record<string, unknown>,
    outExe: [unknown],
    outCacheHit: [number],
  ) => number;
  /** Exports the zero-dependency Python guest SDK from normalized `SchemaIr` JSON. */
  pythonExportSdk: (schemaJson: string, outDir: string) => number;
}

/**
 * Memoized singleton holding the loaded native library bindings.
 */
let cachedApi: VivariumFfiApi | null = null;

/**
 * Resolves the platform-specific shared library filename for `vivarium_ffi`.
 *
 * @returns Shared library basename for the current OS.
 */
function libFileName(): string {
  if (process.platform === "win32") return "vivarium_ffi.dll";
  if (process.platform === "darwin") return "libvivarium_ffi.dylib";
  return "libvivarium_ffi.so";
}

/**
 * Builds the ordered list of search paths probed when loading `vivarium_ffi`.
 *
 * @returns Candidate absolute paths followed by the bare library filename for loader search.
 */
function candidatePaths(): string[] {
  const name = libFileName();
  const out: string[] = [];
  if (process.env.VIVARIUM_FFI_LIB) {
    out.push(process.env.VIVARIUM_FFI_LIB);
  }
  if (process.env.VIVARIUM_FFI_LIB_DIR) {
    out.push(path.join(process.env.VIVARIUM_FFI_LIB_DIR, name));
  }
  const here = path.dirname(fileURLToPath(import.meta.url));
  const platKey = `${process.platform}-${process.arch}`;
  // Probe optional platform package before bundled prebuilds and local dev paths.
  try {
    const req = createRequire(import.meta.url);
    const pkgName = `@vivarium/ffi-${platKey}`;
    const resolved = req.resolve(pkgName);
    out.push(resolved);
    out.push(path.join(path.dirname(resolved), name));
  } catch {
    // Optional platform package is not installed; continue probing local paths.
  }
  out.push(path.join(here, "..", "prebuilds", platKey, name));
  if (process.argv[1]) {
    out.push(path.join(path.dirname(process.argv[1]), name));
  }
  out.push(path.join(process.cwd(), name));
  out.push(path.join(here, "..", "..", "..", "target", "release", name));
  out.push(path.join(here, "..", "..", "..", "target", "debug", name));
  out.push(path.join(here, "..", "..", "..", "..", "target", "release", name));
  out.push(path.join(here, "..", "..", "..", "..", "target", "debug", name));
  // Fall back to the OS dynamic loader search path (PATH / LD_LIBRARY_PATH / rpath).
  out.push(name);
  return out;
}

/**
 * Loads the `vivarium_ffi` native library once and binds its C99 ABI via `koffi`.
 *
 * @returns Cached FFI binding table for the current process.
 */
export function loadVivariumFfi(): VivariumFfiApi {
  if (cachedApi) return cachedApi;

  let lib: koffi.IKoffiLib | null = null;
  let lastErr: unknown;
  for (const cand of candidatePaths()) {
    if (cand.includes(path.sep) && !fs.existsSync(cand)) continue;
    try {
      lib = koffi.load(cand);
      break;
    } catch (err) {
      lastErr = err;
    }
  }
  if (!lib) {
    throw new Error(`Failed to load vivarium_ffi library: ${String(lastErr)}`);
  }

  // Register C99 structs so koffi computes exact platform alignment and padding.
  // Output pointers on vivarium_event_t use opaque `void*` so koffi does not copy
  // or auto-free Rust-allocated buffers before `vivarium_event_free` runs.
  const hostConfigType = koffi.struct("vivarium_host_config_t", {
    schema_json: "const char*",
    custom_endpoint: "const char*",
    custom_auth_token: "const char*",
    window_title: "const char*",
    enable_session_discovery: "int32",
    session_discovery_base_dir: "const char*",
    shared_memory_dir: "const char*",
    xdg_runtime_dir: "const char*",
    max_frame_bytes: "size_t",
    max_concurrent_sessions: "size_t",
    max_shm_bytes_per_session: "size_t",
    max_total_shm_bytes: "size_t",
    interactive_tx_timeout_ms: "int64",
    handshake_timeout_ms: "int64",
  });

  const eventType = koffi.struct("vivarium_event_t", {
    kind: "int32",
    req_id: "uint64",
    tx_id: "uint64",
    session_id: "uint64",
    proc_id: "uint64",
    is_query: "uint8",
    is_stderr: "uint8",
    timed_out: "uint8",
    cancelled: "uint8",
    exit_code: "int32",
    text_utf8: "void*",
    payload_ptr: "void*",
    payload_len: "size_t",
  });

  const pyBundleOptsType = koffi.struct("vivarium_python_bundle_options_t", {
    output_dir: "const char*",
    output_subdir: "const char*",
    version: "const char*",
    distribution: "const char*",
    rid: "const char*",
    cache_dir: "const char*",
    archive_path: "const char*",
    archive_url: "const char*",
    archive_sha256: "const char*",
    packages: "const char**",
    package_count: "size_t",
    requirements_path: "const char*",
    wheelhouse_dir: "const char*",
    offline: "int32",
  });

  const scriptOptsType = koffi.struct("vivarium_script_options_t", {
    script_path: "const char*",
    python_executable: "const char*",
    app_base_directory: "const char*",
    sdk_directory: "const char*",
    args: "const char**",
    arg_count: "size_t",
    env_keys: "const char**",
    env_values: "const char**",
    env_count: "size_t",
    timeout_ms: "int64",
    max_captured_output_bytes: "size_t",
  });

  // `_Out_` marks single-element JS tuple arguments as out-parameters so koffi
  // writes returned opaque pointers/scalars back into index 0 after the call.
  const lastErrorMessage = lib.func("const char* vivarium_last_error_message()");
  const stringFree = lib.func("void vivarium_string_free(void* str)");
  const hostCreate = lib.func("int32 vivarium_host_create(const vivarium_host_config_t* cfg, _Out_ void** out_host)");
  const hostStart = lib.func("int32 vivarium_host_start(void* host)");
  const hostStop = lib.func("void vivarium_host_stop(void* host)");
  const hostDestroy = lib.func("void vivarium_host_destroy(void* host)");
  const hostGetEndpoint = lib.func("int32 vivarium_host_get_endpoint(const void* host, _Out_ void** out_str)");
  const hostGetAuthToken = lib.func("int32 vivarium_host_get_auth_token(const void* host, _Out_ void** out_str)");
  const hostGetInstanceId = lib.func("int32 vivarium_host_get_instance_id(const void* host, _Out_ void** out_str)");
  const hostGetSessionFilePath = lib.func("int32 vivarium_host_get_session_file_path(const void* host, _Out_ void** out_str)");
  const hostGetWakeupHandle = lib.func("int32 vivarium_host_get_wakeup_handle(const void* host, _Out_ uintptr_t* out_h)");
  const hostWaitEvent = lib.func("int32 vivarium_host_wait_event(void* host, int64 timeout_ms, void* out_event)");
  const eventFree = lib.func("void vivarium_event_free(void* event)");
  const hostReplyOk = lib.func("int32 vivarium_host_reply_ok(void* host, uint64 req_id, const uint8_t* ptr, size_t len)");
  const hostReplyErr = lib.func(
    "int32 vivarium_host_reply_err(void* host, uint64 req_id, int32 code, const char* msg, const uint8_t* data_ptr, size_t data_len)",
  );
  const hostReportProgress = lib.func("int32 vivarium_host_report_progress(void* host, uint64 req_id, double progress, const char* msg)");
  const hostPublishEvent = lib.func("int32 vivarium_host_publish_event(void* host, const char* topic, const uint8_t* ptr, size_t len)");
  const shmAllocBlob = lib.func(
    "int32 vivarium_shm_alloc_blob(void* host, size_t byte_len, int32 ro, uint64 owner_session, _Out_ void** out_desc, _Out_ void** out_pin, _Out_ void** out_ptr)",
  );
  const shmAllocTensor = lib.func(
    "int32 vivarium_shm_alloc_tensor(void* host, const char* dtype, const int64_t* shape, size_t rank, int32 ro, uint64 owner_session, _Out_ void** out_desc, _Out_ void** out_pin, _Out_ void** out_ptr, _Out_ size_t* out_byte_len)",
  );
  const shmPinLease = lib.func(
    "int32 vivarium_shm_pin_lease(void* host, const char* lease_id, _Out_ void** out_pin, _Out_ void** out_ptr, _Out_ size_t* out_byte_len, _Out_ int32* out_ro)",
  );
  const shmReleaseLease = lib.func("int32 vivarium_shm_release_lease(void* host, const char* lease_id)");
  const shmPinDestroy = lib.func("void vivarium_shm_pin_destroy(void* pin)");
  const hostSpawnScript = lib.func(
    "int32 vivarium_host_spawn_script(void* host, const vivarium_script_options_t* opts, _Out_ uint64* out_proc_id)",
  );
  const hostKillScript = lib.func("int32 vivarium_host_kill_script(void* host, uint64 proc_id)");
  const pythonResolve = lib.func(
    "int32 vivarium_python_resolve(const char* preferred_path, const char* app_base_dir, _Out_ void** out_exe, _Out_ int32* out_source)",
  );
  const pythonEnsureBundle = lib.func(
    "int32 vivarium_python_ensure_bundle(const vivarium_python_bundle_options_t* opts, _Out_ void** out_exe, _Out_ int32* out_hit)",
  );
  const pythonExportSdk = lib.func(
    "int32 vivarium_python_export_sdk(const char* schema_json, const char* out_dir)",
  );

  // Retain references to named struct definitions so koffi keeps them registered.
  void hostConfigType;
  void pyBundleOptsType;
  void scriptOptsType;

  cachedApi = {
    koffiMod: koffi,
    eventSize: koffi.sizeof(eventType),
    eventType,
    lastErrorMessage: () => lastErrorMessage() as string | null,
    stringFree,
    hostCreate,
    hostStart,
    hostStop,
    hostDestroy,
    hostGetEndpoint,
    hostGetAuthToken,
    hostGetInstanceId,
    hostGetSessionFilePath,
    hostGetWakeupHandle,
    // Offload blocking poll waits onto koffi's libuv worker pool so the Node.js
    // event loop stays responsive without registering reverse C->JS callbacks.
    hostWaitEventAsync: (host, timeoutMs, outEvent) =>
      new Promise<number>((resolve, reject) => {
        hostWaitEvent.async(host, timeoutMs, outEvent, (err: Error | null, res: number) => {
          if (err) reject(err);
          else resolve(res);
        });
      }),
    eventFree,
    hostReplyOk,
    hostReplyErr,
    hostReportProgress,
    hostPublishEvent,
    shmAllocBlob,
    shmAllocTensor,
    shmPinLease,
    shmReleaseLease,
    shmPinDestroy,
    hostSpawnScript,
    hostKillScript,
    pythonResolve,
    pythonEnsureBundle,
    pythonExportSdk,
  };
  return cachedApi;
}

/**
 * Throws a {@link VivariumNativeError} when a C ABI function returns a non-zero status.
 *
 * @param api - Loaded FFI API used to read the thread-local native error message.
 * @param status - Numeric `vivarium_status_t` return code.
 * @param fnName - Native function name included in the thrown error message.
 */
export function throwIfStatusError(api: VivariumFfiApi, status: number, fnName: string): void {
  if (status !== VivariumStatus.Ok) {
    const msg = api.lastErrorMessage() ?? "";
    throw new VivariumNativeError(fnName, status, msg);
  }
}

/**
 * Decodes a native-owned NUL-terminated UTF-8 string pointer and frees it even on decode failure.
 *
 * @param api - Loaded FFI API providing `koffi.decode` and `vivarium_string_free`.
 * @param ptr - Opaque pointer returned by an `_Out_ void**` string parameter.
 * @returns Decoded JavaScript string, or `""` when `ptr` is null.
 */
export function takeOwnedString(api: VivariumFfiApi, ptr: unknown): string {
  if (!ptr) return "";
  try {
    // Copy the C string into a JS string before releasing the Rust-owned allocation.
    return api.koffiMod.decode(ptr, "char", -1) as string;
  } finally {
    api.stringFree(ptr);
  }
}

/**
 * Converts a `koffi`-decoded `size_t` value (`number | bigint`) into a safe non-negative JS number.
 *
 * @param value - Unsigned byte length returned from native memory.
 * @param label - Context label included in range errors.
 * @returns Exact non-negative safe integer byte length.
 */
export function toSafeByteLength(value: number | bigint, label: string): number {
  if (typeof value === "bigint") {
    if (value < 0n || value > BigInt(Number.MAX_SAFE_INTEGER)) {
      throw new RangeError(`${label} exceeds Number.MAX_SAFE_INTEGER: ${value.toString()}`);
    }
    return Number(value);
  }
  if (!Number.isSafeInteger(value) || value < 0) {
    throw new RangeError(`${label} must be a non-negative safe integer: ${String(value)}`);
  }
  return value;
}

/**
 * Throws a `RangeError` if a C string argument contains an embedded NUL byte.
 *
 * @param value - String passed across the C ABI.
 * @param label - Parameter label reported in the error message.
 * @returns The validated string unchanged.
 */
export function assertNoNul(value: string, label: string): string {
  if (value.includes("\0")) {
    throw new RangeError(`${label} must not contain embedded NUL characters.`);
  }
  return value;
}

/**
 * Replaces embedded NUL bytes with spaces so diagnostic messages are never silently truncated.
 *
 * @param value - Diagnostic message string.
 * @returns Copy with `'\0'` replaced by `' '`.
 */
export function sanitizeNul(value: string): string {
  return value.includes("\0") ? value.replaceAll("\0", " ") : value;
}
