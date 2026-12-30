import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";
import koffi from "koffi";
import { VivariumNativeError, VivariumStatus } from "./types.js";

export interface NativeEventStruct {
  kind: number;
  req_id: bigint;
  tx_id: bigint;
  session_id: bigint;
  proc_id: bigint;
  is_query: number;
  is_stderr: number;
  timed_out: number;
  cancelled: number;
  exit_code: number;
  text_utf8: unknown;
  payload_ptr: unknown;
  payload_len: number;
}

export interface VivariumFfiApi {
  koffiMod: typeof koffi;
  eventSize: number;
  eventType: koffi.IKoffiCType;
  lastErrorMessage: () => string | null;
  stringFree: (ptr: unknown) => void;
  hostCreate: (cfg: Record<string, unknown>, outHost: [unknown]) => number;
  hostStart: (host: unknown) => number;
  hostStop: (host: unknown) => void;
  hostDestroy: (host: unknown) => void;
  hostGetEndpoint: (host: unknown, outStr: [unknown]) => number;
  hostGetAuthToken: (host: unknown, outStr: [unknown]) => number;
  hostGetWakeupHandle: (host: unknown, outHandle: [bigint]) => number;
  hostWaitEventAsync: (host: unknown, timeoutMs: number, outEvent: Uint8Array) => Promise<number>;
  eventFree: (eventBuf: Uint8Array) => void;
  hostReplyOk: (host: unknown, reqId: bigint, jsonPtr: Uint8Array | null, jsonLen: number) => number;
  hostReplyErr: (
    host: unknown,
    reqId: bigint,
    code: number,
    msg: string,
    dataPtr: Uint8Array | null,
    dataLen: number,
  ) => number;
  hostReportProgress: (host: unknown, reqId: bigint, progress: number, msg: string | null) => number;
  hostPublishEvent: (host: unknown, topic: string, jsonPtr: Uint8Array | null, jsonLen: number) => number;
  shmAllocBlob: (
    host: unknown,
    byteLength: number,
    clientReadOnly: number,
    ownerSessionId: bigint,
    outDesc: [unknown],
    outPin: [unknown],
    outPtr: [unknown],
  ) => number;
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
    outByteLen: [bigint],
  ) => number;
  shmPinLease: (
    host: unknown,
    leaseId: string,
    outPin: [unknown],
    outPtr: [unknown],
    outByteLen: [bigint],
    outReadOnly: [number],
  ) => number;
  shmReleaseLease: (host: unknown, leaseId: string) => number;
  shmPinDestroy: (pin: unknown) => void;
  pythonEnsureBundle: (
    opts: Record<string, unknown>,
    outExe: [unknown],
    outCacheHit: [number],
  ) => number;
}

let cachedApi: VivariumFfiApi | null = null;

function libFileName(): string {
  if (process.platform === "win32") return "vivarium_ffi.dll";
  if (process.platform === "darwin") return "libvivarium_ffi.dylib";
  return "libvivarium_ffi.so";
}

function candidatePaths(): string[] {
  const name = libFileName();
  const out: string[] = [];
  if (process.env.VIVARIUM_FFI_LIB) {
    out.push(process.env.VIVARIUM_FFI_LIB);
  }
  const here = path.dirname(fileURLToPath(import.meta.url));
  out.push(path.join(path.dirname(process.argv[1] ?? process.cwd()), name));
  out.push(path.join(here, "..", "..", "..", "target", "release", name));
  out.push(path.join(here, "..", "..", "..", "..", "target", "release", name));
  out.push(name);
  return out;
}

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

  const lastErrorMessage = lib.func("const char* vivarium_last_error_message()");
  const stringFree = lib.func("void vivarium_string_free(void* str)");
  const hostCreate = lib.func("int32 vivarium_host_create(const vivarium_host_config_t* cfg, _Out_ void** out_host)");
  const hostStart = lib.func("int32 vivarium_host_start(void* host)");
  const hostStop = lib.func("void vivarium_host_stop(void* host)");
  const hostDestroy = lib.func("void vivarium_host_destroy(void* host)");
  const hostGetEndpoint = lib.func("int32 vivarium_host_get_endpoint(const void* host, _Out_ void** out_str)");
  const hostGetAuthToken = lib.func("int32 vivarium_host_get_auth_token(const void* host, _Out_ void** out_str)");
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
  const pythonEnsureBundle = lib.func(
    "int32 vivarium_python_ensure_bundle(const vivarium_python_bundle_options_t* opts, _Out_ void** out_exe, _Out_ int32* out_hit)",
  );

  // Keep struct references alive on module scope.
  void hostConfigType;
  void pyBundleOptsType;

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
    hostGetWakeupHandle,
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
    pythonEnsureBundle,
  };
  return cachedApi;
}

export function throwIfStatusError(api: VivariumFfiApi, status: number, fnName: string): void {
  if (status !== VivariumStatus.Ok) {
    const msg = api.lastErrorMessage() ?? "";
    throw new VivariumNativeError(fnName, status, msg);
  }
}

export function takeOwnedString(api: VivariumFfiApi, ptr: unknown): string {
  if (!ptr) return "";
  const text = api.koffiMod.decode(ptr, "char", -1) as string;
  api.stringFree(ptr);
  return text;
}
