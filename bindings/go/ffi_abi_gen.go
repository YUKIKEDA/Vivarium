// Code generated from crates/vivarium-ffi/abi.json by tools/generate_ffi_bindings.py. DO NOT EDIT.

package vivarium

import (
	"fmt"
	"unsafe"
)

// Status codes returned by `vivarium_ffi` functions.
const (
	// StatusOk: Operation completed successfully.
	StatusOk int32 = 0
	// StatusInvalidArg: A caller-supplied argument was null, malformed UTF-8, or out of range.
	StatusInvalidArg int32 = 1
	// StatusInvalidState: The host is in a state that rejects the requested transition.
	StatusInvalidState int32 = 2
	// StatusUnauthorized: Authentication token validation or IPC security check failed.
	StatusUnauthorized int32 = 3
	// StatusNotFound: The referenced request, lease, or process ID does not exist.
	StatusNotFound int32 = 4
	// StatusSharedMemory: Shared-memory allocation, quota, ownership, or DLPack validation failed.
	StatusSharedMemory int32 = 5
	// StatusPythonNotFound: No usable CPython interpreter could be resolved.
	StatusPythonNotFound int32 = 6
	// StatusIO: Underlying OS filesystem or IPC I/O failed.
	StatusIO int32 = 7
	// StatusInternal: Unexpected internal error or panic caught at the C ABI boundary.
	StatusInternal int32 = 8
)

// Event kinds populated in `vivarium_event_t::kind`.
const (
	// EventNone: No event arrived before the wait timeout elapsed.
	EventNone int32 = 0
	// EventRequest: Incoming RPC command or query awaiting `vivarium_host_reply_ok` or `vivarium_host_reply_err`.
	EventRequest int32 = 1
	// EventCancel: Cooperative cancellation request targeting `vivarium_event_t::req_id`.
	EventCancel int32 = 2
	// EventTxBegin: Start of a batch or interactive transaction scope.
	EventTxBegin int32 = 3
	// EventTxCommit: Commit of an active transaction scope.
	EventTxCommit int32 = 4
	// EventTxRollback: Rollback of an active transaction scope (including idle timeout or disconnect).
	EventTxRollback int32 = 5
	// EventSessionClosed: Guest session disconnected; session-owned leases are released automatically.
	EventSessionClosed int32 = 6
	// EventScriptOutput: Single line of stdout or stderr emitted by a supervised Python script.
	EventScriptOutput int32 = 7
	// EventScriptExit: Termination notification for a supervised Python script.
	EventScriptExit int32 = 8
)

// nativeHostConfig mirrors vivarium_host_config_t from vivarium_ffi.h.
type nativeHostConfig struct {
	// schemaJSON: Required UTF-8 normalized `SchemaIr` JSON string.
	schemaJSON uintptr
	// customEndpoint: Optional custom Named Pipe or Unix Domain Socket path; `NULL` generates a unique endpoint.
	customEndpoint uintptr
	// customAuthToken: Optional explicit authentication token; `NULL` generates a 256-bit random token.
	customAuthToken uintptr
	// windowTitle: Optional window title published in session discovery files.
	windowTitle uintptr
	// enableSessionDiscovery: Non-zero to write session discovery metadata for external attach (Jupyter/VS Code).
	enableSessionDiscovery int32
	// _pad0 aligns sessionDiscoveryBase to a 8-byte C ABI boundary.
	_pad0 int32
	// sessionDiscoveryBase: Optional override directory for session discovery JSON files.
	sessionDiscoveryBase uintptr
	// sharedMemoryDir: Optional override directory for file-backed shared-memory mappings.
	sharedMemoryDir uintptr
	// xdgRuntimeDir: Optional override for Unix `XDG_RUNTIME_DIR` used for socket placement.
	xdgRuntimeDir uintptr
	// maxFrameBytes: Maximum LSP frame payload size in bytes (`0` uses runtime default).
	maxFrameBytes uintptr
	// maxConcurrentSessions: Maximum simultaneous authenticated guest sessions (`0` means unlimited).
	maxConcurrentSessions uintptr
	// maxShmBytesPerSession: Maximum shared-memory bytes allocated per session (`0` means unlimited / disables quota).
	maxShmBytesPerSession uintptr
	// maxTotalShmBytes: Maximum total shared-memory bytes across the host (`0` means unlimited / disables quota).
	maxTotalShmBytes uintptr
	// interactiveTxTimeoutMs: Idle timeout in milliseconds before rolling back an interactive transaction (`0` disables).
	interactiveTxTimeoutMs int64
	// handshakeTimeoutMs: Timeout in milliseconds before disconnecting an unauthenticated socket (`0` disables).
	handshakeTimeoutMs int64
}

// nativeEvent mirrors vivarium_event_t from vivarium_ffi.h.
type nativeEvent struct {
	// kind: Discriminant matching `vivarium_event_kind_t`.
	kind int32
	// _pad0 aligns reqID to a 8-byte C ABI boundary.
	_pad0 int32
	// reqID: Request token for RPC replies/cancellation or transaction acks.
	reqID uint64
	// txID: Active transaction identifier, or `0` outside a transaction.
	txID uint64
	// sessionID: Originating guest session identifier.
	sessionID uint64
	// procID: Supervised Python process ID for script events.
	procID uint64
	// isQuery: Non-zero when a `VIVARIUM_EVENT_REQUEST` targets a read-only query method.
	isQuery uint8
	// isStderr: Non-zero when a `VIVARIUM_EVENT_SCRIPT_OUTPUT` line came from stderr.
	isStderr uint8
	// timedOut: Non-zero when a `VIVARIUM_EVENT_SCRIPT_EXIT` terminated due to timeout.
	timedOut uint8
	// cancelled: Non-zero when a `VIVARIUM_EVENT_SCRIPT_EXIT` terminated due to `vivarium_host_kill_script`.
	cancelled uint8
	// exitCode: Process exit code for `VIVARIUM_EVENT_SCRIPT_EXIT`.
	exitCode int32
	// textUTF8: Owned UTF-8 text (method name, topic, tx label, or script line); freed by `vivarium_event_free`.
	textUTF8 *byte
	// payloadPtr: Owned raw UTF-8 JSON bytes for request payloads; freed by `vivarium_event_free`.
	payloadPtr *byte
	// payloadLen: Length in bytes of `payload_ptr`.
	payloadLen uintptr
}

// nativeScriptOptions mirrors vivarium_script_options_t from vivarium_ffi.h.
type nativeScriptOptions struct {
	// scriptPath: Required UTF-8 path to the Python script file.
	scriptPath uintptr
	// pythonExecutable: Optional explicit Python interpreter path; `NULL` resolves automatically.
	pythonExecutable uintptr
	// appBaseDirectory: Optional host application base directory searched for bundled Python.
	appBaseDirectory uintptr
	// sdkDirectory: Optional generated Python SDK directory prepended to `PYTHONPATH`.
	sdkDirectory uintptr
	// args: Optional array of `arg_count` UTF-8 script CLI arguments.
	args uintptr
	// argCount: Number of elements in `args`.
	argCount uintptr
	// envKeys: Optional array of `env_count` UTF-8 environment variable names.
	envKeys uintptr
	// envValues: Optional array of `env_count` UTF-8 values parallel to `env_keys`.
	envValues uintptr
	// envCount: Number of entries in `env_keys` and `env_values`.
	envCount uintptr
	// timeoutMs: Optional wall-clock execution timeout in milliseconds (`0` disables).
	timeoutMs int64
	// maxCapturedOutputBytes: Optional maximum captured stdout/stderr bytes (`0` uses 1 MiB runtime default; `SIZE_MAX` disables truncation).
	maxCapturedOutputBytes uintptr
}

// nativePythonBundleOptions mirrors vivarium_python_bundle_options_t from vivarium_ffi.h.
type nativePythonBundleOptions struct {
	// outputDir: Required destination directory where the bundle subdirectory is created.
	outputDir uintptr
	// outputSubdir: Optional subdirectory name inside `output_dir`; `NULL` uses the default (`"python"`).
	outputSubdir uintptr
	// version: Optional CPython version string (e.g. `"3.14.11"`); `NULL` uses the default.
	version uintptr
	// distribution: Optional distribution flavor (e.g. `"standalone"` or `"embed"`); `NULL` uses the platform default.
	distribution uintptr
	// rid: Optional target runtime identifier (e.g. `"win-x64"`); `NULL` detects the host platform.
	rid uintptr
	// cacheDir: Optional archive cache directory; `NULL` uses the OS user cache directory.
	cacheDir uintptr
	// archivePath: Optional local archive path to extract instead of downloading from the network.
	archivePath uintptr
	// archiveURL: Optional custom download URL overriding the built-in manifest.
	archiveURL uintptr
	// archiveSHA256: Optional expected SHA-256 hex digest for verifying `archive_path` or `archive_url`.
	archiveSHA256 uintptr
	// packages: Optional array of `package_count` UTF-8 pip requirement specifications.
	packages uintptr
	// packageCount: Number of elements in `packages`.
	packageCount uintptr
	// requirementsPath: Optional path to a `requirements.txt` file installed into the bundle.
	requirementsPath uintptr
	// wheelhouseDir: Optional local wheelhouse directory passed via `--find-links` during installation.
	wheelhouseDir uintptr
	// offline: Non-zero to disallow network access and require cached or local archives and wheels.
	offline int32
	// _pad0 pads nativePythonBundleOptions to 112 bytes matching C99 ABI rules.
	_pad0 int32
}

// ffiAPI holds purego-bound function slots for every symbol imported from vivarium_ffi.
type ffiAPI struct {
	// lastErrorMessage maps to vivarium_last_error_message.
	lastErrorMessage func() *byte
	// stringFree maps to vivarium_string_free.
	stringFree func(*byte)
	// hostCreate maps to vivarium_host_create.
	hostCreate func(*nativeHostConfig, *uintptr) int32
	// hostStart maps to vivarium_host_start.
	hostStart func(uintptr) int32
	// hostStop maps to vivarium_host_stop.
	hostStop func(uintptr)
	// hostDestroy maps to vivarium_host_destroy.
	hostDestroy func(uintptr)
	// hostGetEndpoint maps to vivarium_host_get_endpoint.
	hostGetEndpoint func(uintptr, **byte) int32
	// hostGetAuthToken maps to vivarium_host_get_auth_token.
	hostGetAuthToken func(uintptr, **byte) int32
	// hostGetInstanceID maps to vivarium_host_get_instance_id.
	hostGetInstanceID func(uintptr, **byte) int32
	// hostGetSessionFilePath maps to vivarium_host_get_session_file_path.
	hostGetSessionFilePath func(uintptr, **byte) int32
	// hostGetWakeupHandle maps to vivarium_host_get_wakeup_handle.
	hostGetWakeupHandle func(uintptr, *uintptr) int32
	// hostWaitEvent maps to vivarium_host_wait_event.
	hostWaitEvent func(uintptr, int64, *nativeEvent) int32
	// eventFree maps to vivarium_event_free.
	eventFree func(*nativeEvent)
	// hostReplyOk maps to vivarium_host_reply_ok.
	hostReplyOk func(uintptr, uint64, uintptr, uintptr) int32
	// hostReplyErr maps to vivarium_host_reply_err.
	hostReplyErr func(uintptr, uint64, int32, uintptr, uintptr, uintptr) int32
	// hostReportProgress maps to vivarium_host_report_progress.
	hostReportProgress func(uintptr, uint64, float64, uintptr) int32
	// hostPublishEvent maps to vivarium_host_publish_event.
	hostPublishEvent func(uintptr, uintptr, uintptr, uintptr) int32
	// shmAllocBlob maps to vivarium_shm_alloc_blob.
	shmAllocBlob func(uintptr, uintptr, int32, uint64, **byte, *uintptr, *unsafe.Pointer) int32
	// shmAllocTensor maps to vivarium_shm_alloc_tensor.
	shmAllocTensor func(uintptr, uintptr, uintptr, uintptr, int32, uint64, **byte, *uintptr, *unsafe.Pointer, *uintptr) int32
	// shmPinLease maps to vivarium_shm_pin_lease.
	shmPinLease func(uintptr, uintptr, *uintptr, *unsafe.Pointer, *uintptr, *int32) int32
	// shmReleaseLease maps to vivarium_shm_release_lease.
	shmReleaseLease func(uintptr, uintptr) int32
	// shmPinDestroy maps to vivarium_shm_pin_destroy.
	shmPinDestroy func(uintptr)
	// pythonResolve maps to vivarium_python_resolve.
	pythonResolve func(uintptr, uintptr, **byte, *int32) int32
	// hostSpawnScript maps to vivarium_host_spawn_script.
	hostSpawnScript func(uintptr, *nativeScriptOptions, *uint64) int32
	// hostKillScript maps to vivarium_host_kill_script.
	hostKillScript func(uintptr, uint64) int32
	// pythonEnsureBundle maps to vivarium_python_ensure_bundle.
	pythonEnsureBundle func(*nativePythonBundleOptions, **byte, *int32) int32
	// pythonExportSDK maps to vivarium_python_export_sdk.
	pythonExportSDK func(uintptr, uintptr) int32
}

// bindPuregoSymbols registers all generated vivarium_ffi symbols via the caller's loader callback.
func bindPuregoSymbols(register func(fnPtr any, symbol string)) *ffiAPI {
	api := &ffiAPI{}
	register(&api.lastErrorMessage, "vivarium_last_error_message")
	register(&api.stringFree, "vivarium_string_free")
	register(&api.hostCreate, "vivarium_host_create")
	register(&api.hostStart, "vivarium_host_start")
	register(&api.hostStop, "vivarium_host_stop")
	register(&api.hostDestroy, "vivarium_host_destroy")
	register(&api.hostGetEndpoint, "vivarium_host_get_endpoint")
	register(&api.hostGetAuthToken, "vivarium_host_get_auth_token")
	register(&api.hostGetInstanceID, "vivarium_host_get_instance_id")
	register(&api.hostGetSessionFilePath, "vivarium_host_get_session_file_path")
	register(&api.hostGetWakeupHandle, "vivarium_host_get_wakeup_handle")
	register(&api.hostWaitEvent, "vivarium_host_wait_event")
	register(&api.eventFree, "vivarium_event_free")
	register(&api.hostReplyOk, "vivarium_host_reply_ok")
	register(&api.hostReplyErr, "vivarium_host_reply_err")
	register(&api.hostReportProgress, "vivarium_host_report_progress")
	register(&api.hostPublishEvent, "vivarium_host_publish_event")
	register(&api.shmAllocBlob, "vivarium_shm_alloc_blob")
	register(&api.shmAllocTensor, "vivarium_shm_alloc_tensor")
	register(&api.shmPinLease, "vivarium_shm_pin_lease")
	register(&api.shmReleaseLease, "vivarium_shm_release_lease")
	register(&api.shmPinDestroy, "vivarium_shm_pin_destroy")
	register(&api.pythonResolve, "vivarium_python_resolve")
	register(&api.hostSpawnScript, "vivarium_host_spawn_script")
	register(&api.hostKillScript, "vivarium_host_kill_script")
	register(&api.pythonEnsureBundle, "vivarium_python_ensure_bundle")
	register(&api.pythonExportSDK, "vivarium_python_export_sdk")
	return api
}

// verifyABILayout checks 64-bit struct sizes and field byte offsets against abi.json.
func verifyABILayout() error {
	if unsafe.Sizeof(uintptr(0)) != 8 {
		return nil
	}
	var vnativeHostConfig nativeHostConfig
	if got := unsafe.Sizeof(vnativeHostConfig); got != 112 {
		return fmt.Errorf("nativeHostConfig size %d != 112", got)
	}
	if got := unsafe.Offsetof(vnativeHostConfig.schemaJSON); got != 0 {
		return fmt.Errorf("nativeHostConfig.schemaJSON offset %d != 0", got)
	}
	if got := unsafe.Offsetof(vnativeHostConfig.customEndpoint); got != 8 {
		return fmt.Errorf("nativeHostConfig.customEndpoint offset %d != 8", got)
	}
	if got := unsafe.Offsetof(vnativeHostConfig.customAuthToken); got != 16 {
		return fmt.Errorf("nativeHostConfig.customAuthToken offset %d != 16", got)
	}
	if got := unsafe.Offsetof(vnativeHostConfig.windowTitle); got != 24 {
		return fmt.Errorf("nativeHostConfig.windowTitle offset %d != 24", got)
	}
	if got := unsafe.Offsetof(vnativeHostConfig.enableSessionDiscovery); got != 32 {
		return fmt.Errorf("nativeHostConfig.enableSessionDiscovery offset %d != 32", got)
	}
	if got := unsafe.Offsetof(vnativeHostConfig.sessionDiscoveryBase); got != 40 {
		return fmt.Errorf("nativeHostConfig.sessionDiscoveryBase offset %d != 40", got)
	}
	if got := unsafe.Offsetof(vnativeHostConfig.sharedMemoryDir); got != 48 {
		return fmt.Errorf("nativeHostConfig.sharedMemoryDir offset %d != 48", got)
	}
	if got := unsafe.Offsetof(vnativeHostConfig.xdgRuntimeDir); got != 56 {
		return fmt.Errorf("nativeHostConfig.xdgRuntimeDir offset %d != 56", got)
	}
	if got := unsafe.Offsetof(vnativeHostConfig.maxFrameBytes); got != 64 {
		return fmt.Errorf("nativeHostConfig.maxFrameBytes offset %d != 64", got)
	}
	if got := unsafe.Offsetof(vnativeHostConfig.maxConcurrentSessions); got != 72 {
		return fmt.Errorf("nativeHostConfig.maxConcurrentSessions offset %d != 72", got)
	}
	if got := unsafe.Offsetof(vnativeHostConfig.maxShmBytesPerSession); got != 80 {
		return fmt.Errorf("nativeHostConfig.maxShmBytesPerSession offset %d != 80", got)
	}
	if got := unsafe.Offsetof(vnativeHostConfig.maxTotalShmBytes); got != 88 {
		return fmt.Errorf("nativeHostConfig.maxTotalShmBytes offset %d != 88", got)
	}
	if got := unsafe.Offsetof(vnativeHostConfig.interactiveTxTimeoutMs); got != 96 {
		return fmt.Errorf("nativeHostConfig.interactiveTxTimeoutMs offset %d != 96", got)
	}
	if got := unsafe.Offsetof(vnativeHostConfig.handshakeTimeoutMs); got != 104 {
		return fmt.Errorf("nativeHostConfig.handshakeTimeoutMs offset %d != 104", got)
	}
	var vnativeEvent nativeEvent
	if got := unsafe.Sizeof(vnativeEvent); got != 72 {
		return fmt.Errorf("nativeEvent size %d != 72", got)
	}
	if got := unsafe.Offsetof(vnativeEvent.kind); got != 0 {
		return fmt.Errorf("nativeEvent.kind offset %d != 0", got)
	}
	if got := unsafe.Offsetof(vnativeEvent.reqID); got != 8 {
		return fmt.Errorf("nativeEvent.reqID offset %d != 8", got)
	}
	if got := unsafe.Offsetof(vnativeEvent.txID); got != 16 {
		return fmt.Errorf("nativeEvent.txID offset %d != 16", got)
	}
	if got := unsafe.Offsetof(vnativeEvent.sessionID); got != 24 {
		return fmt.Errorf("nativeEvent.sessionID offset %d != 24", got)
	}
	if got := unsafe.Offsetof(vnativeEvent.procID); got != 32 {
		return fmt.Errorf("nativeEvent.procID offset %d != 32", got)
	}
	if got := unsafe.Offsetof(vnativeEvent.isQuery); got != 40 {
		return fmt.Errorf("nativeEvent.isQuery offset %d != 40", got)
	}
	if got := unsafe.Offsetof(vnativeEvent.isStderr); got != 41 {
		return fmt.Errorf("nativeEvent.isStderr offset %d != 41", got)
	}
	if got := unsafe.Offsetof(vnativeEvent.timedOut); got != 42 {
		return fmt.Errorf("nativeEvent.timedOut offset %d != 42", got)
	}
	if got := unsafe.Offsetof(vnativeEvent.cancelled); got != 43 {
		return fmt.Errorf("nativeEvent.cancelled offset %d != 43", got)
	}
	if got := unsafe.Offsetof(vnativeEvent.exitCode); got != 44 {
		return fmt.Errorf("nativeEvent.exitCode offset %d != 44", got)
	}
	if got := unsafe.Offsetof(vnativeEvent.textUTF8); got != 48 {
		return fmt.Errorf("nativeEvent.textUTF8 offset %d != 48", got)
	}
	if got := unsafe.Offsetof(vnativeEvent.payloadPtr); got != 56 {
		return fmt.Errorf("nativeEvent.payloadPtr offset %d != 56", got)
	}
	if got := unsafe.Offsetof(vnativeEvent.payloadLen); got != 64 {
		return fmt.Errorf("nativeEvent.payloadLen offset %d != 64", got)
	}
	var vnativeScriptOptions nativeScriptOptions
	if got := unsafe.Sizeof(vnativeScriptOptions); got != 88 {
		return fmt.Errorf("nativeScriptOptions size %d != 88", got)
	}
	if got := unsafe.Offsetof(vnativeScriptOptions.scriptPath); got != 0 {
		return fmt.Errorf("nativeScriptOptions.scriptPath offset %d != 0", got)
	}
	if got := unsafe.Offsetof(vnativeScriptOptions.pythonExecutable); got != 8 {
		return fmt.Errorf("nativeScriptOptions.pythonExecutable offset %d != 8", got)
	}
	if got := unsafe.Offsetof(vnativeScriptOptions.appBaseDirectory); got != 16 {
		return fmt.Errorf("nativeScriptOptions.appBaseDirectory offset %d != 16", got)
	}
	if got := unsafe.Offsetof(vnativeScriptOptions.sdkDirectory); got != 24 {
		return fmt.Errorf("nativeScriptOptions.sdkDirectory offset %d != 24", got)
	}
	if got := unsafe.Offsetof(vnativeScriptOptions.args); got != 32 {
		return fmt.Errorf("nativeScriptOptions.args offset %d != 32", got)
	}
	if got := unsafe.Offsetof(vnativeScriptOptions.argCount); got != 40 {
		return fmt.Errorf("nativeScriptOptions.argCount offset %d != 40", got)
	}
	if got := unsafe.Offsetof(vnativeScriptOptions.envKeys); got != 48 {
		return fmt.Errorf("nativeScriptOptions.envKeys offset %d != 48", got)
	}
	if got := unsafe.Offsetof(vnativeScriptOptions.envValues); got != 56 {
		return fmt.Errorf("nativeScriptOptions.envValues offset %d != 56", got)
	}
	if got := unsafe.Offsetof(vnativeScriptOptions.envCount); got != 64 {
		return fmt.Errorf("nativeScriptOptions.envCount offset %d != 64", got)
	}
	if got := unsafe.Offsetof(vnativeScriptOptions.timeoutMs); got != 72 {
		return fmt.Errorf("nativeScriptOptions.timeoutMs offset %d != 72", got)
	}
	if got := unsafe.Offsetof(vnativeScriptOptions.maxCapturedOutputBytes); got != 80 {
		return fmt.Errorf("nativeScriptOptions.maxCapturedOutputBytes offset %d != 80", got)
	}
	var vnativePythonBundleOptions nativePythonBundleOptions
	if got := unsafe.Sizeof(vnativePythonBundleOptions); got != 112 {
		return fmt.Errorf("nativePythonBundleOptions size %d != 112", got)
	}
	if got := unsafe.Offsetof(vnativePythonBundleOptions.outputDir); got != 0 {
		return fmt.Errorf("nativePythonBundleOptions.outputDir offset %d != 0", got)
	}
	if got := unsafe.Offsetof(vnativePythonBundleOptions.outputSubdir); got != 8 {
		return fmt.Errorf("nativePythonBundleOptions.outputSubdir offset %d != 8", got)
	}
	if got := unsafe.Offsetof(vnativePythonBundleOptions.version); got != 16 {
		return fmt.Errorf("nativePythonBundleOptions.version offset %d != 16", got)
	}
	if got := unsafe.Offsetof(vnativePythonBundleOptions.distribution); got != 24 {
		return fmt.Errorf("nativePythonBundleOptions.distribution offset %d != 24", got)
	}
	if got := unsafe.Offsetof(vnativePythonBundleOptions.rid); got != 32 {
		return fmt.Errorf("nativePythonBundleOptions.rid offset %d != 32", got)
	}
	if got := unsafe.Offsetof(vnativePythonBundleOptions.cacheDir); got != 40 {
		return fmt.Errorf("nativePythonBundleOptions.cacheDir offset %d != 40", got)
	}
	if got := unsafe.Offsetof(vnativePythonBundleOptions.archivePath); got != 48 {
		return fmt.Errorf("nativePythonBundleOptions.archivePath offset %d != 48", got)
	}
	if got := unsafe.Offsetof(vnativePythonBundleOptions.archiveURL); got != 56 {
		return fmt.Errorf("nativePythonBundleOptions.archiveURL offset %d != 56", got)
	}
	if got := unsafe.Offsetof(vnativePythonBundleOptions.archiveSHA256); got != 64 {
		return fmt.Errorf("nativePythonBundleOptions.archiveSHA256 offset %d != 64", got)
	}
	if got := unsafe.Offsetof(vnativePythonBundleOptions.packages); got != 72 {
		return fmt.Errorf("nativePythonBundleOptions.packages offset %d != 72", got)
	}
	if got := unsafe.Offsetof(vnativePythonBundleOptions.packageCount); got != 80 {
		return fmt.Errorf("nativePythonBundleOptions.packageCount offset %d != 80", got)
	}
	if got := unsafe.Offsetof(vnativePythonBundleOptions.requirementsPath); got != 88 {
		return fmt.Errorf("nativePythonBundleOptions.requirementsPath offset %d != 88", got)
	}
	if got := unsafe.Offsetof(vnativePythonBundleOptions.wheelhouseDir); got != 96 {
		return fmt.Errorf("nativePythonBundleOptions.wheelhouseDir offset %d != 96", got)
	}
	if got := unsafe.Offsetof(vnativePythonBundleOptions.offline); got != 104 {
		return fmt.Errorf("nativePythonBundleOptions.offline offset %d != 104", got)
	}
	return nil
}
