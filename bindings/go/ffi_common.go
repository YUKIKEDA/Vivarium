package vivarium

import (
	"os"
	"path/filepath"
	"runtime"
	"unsafe"
)

// nativeHostConfig mirrors vivarium_host_config_t in vivarium_ffi.h.
// Field order and explicit padding must match the C99 ABI layout verbatim.
type nativeHostConfig struct {
	// schemaJSON points to a NUL-terminated UTF-8 normalized schema IR string.
	schemaJSON uintptr
	// customEndpoint points to an optional NUL-terminated IPC endpoint override.
	customEndpoint uintptr
	// customAuthToken points to an optional NUL-terminated bearer token override.
	customAuthToken uintptr
	// windowTitle points to an optional NUL-terminated title used for discovery.
	windowTitle uintptr
	// enableSessionDiscovery enables filesystem session discovery when non-zero.
	enableSessionDiscovery int32
	// _pad0 aligns sessionDiscoveryBase to an 8-byte boundary matching C99 ABI rules.
	_pad0 int32
	// sessionDiscoveryBase points to an optional NUL-terminated discovery directory.
	sessionDiscoveryBase uintptr
	// sharedMemoryDir points to an optional NUL-terminated shared-memory directory.
	sharedMemoryDir uintptr
	// xdgRuntimeDir points to an optional NUL-terminated XDG runtime directory override.
	xdgRuntimeDir uintptr
	// maxFrameBytes limits the maximum IPC frame payload size in bytes (0 = default).
	maxFrameBytes uintptr
	// maxConcurrentSessions limits concurrent client sessions (0 = default).
	maxConcurrentSessions uintptr
	// maxShmBytesPerSession limits shared-memory bytes allocated per session (0 = default).
	maxShmBytesPerSession uintptr
	// maxTotalShmBytes limits total shared-memory bytes across the host (0 = default).
	maxTotalShmBytes uintptr
	// interactiveTxTimeoutMs configures the interactive transaction timeout in milliseconds.
	interactiveTxTimeoutMs int64
	// handshakeTimeoutMs configures the client authentication handshake timeout in milliseconds.
	handshakeTimeoutMs int64
}

// nativeEvent mirrors vivarium_event_t populated by vivarium_host_wait_event.
// Owned pointers (textUTF8, payloadPtr) are released via vivarium_event_free.
type nativeEvent struct {
	// kind identifies the event variant (EventNone..EventScriptExit).
	kind int32
	// _pad0 aligns reqID to an 8-byte boundary matching C99 ABI rules.
	_pad0 int32
	// reqID is the IPC request identifier associated with this event, if any.
	reqID uint64
	// txID is the transaction identifier for transactional requests and lifecycle events.
	txID uint64
	// sessionID identifies the authenticated client session that triggered the event.
	sessionID uint64
	// procID identifies the supervised script process for script output/exit events.
	procID uint64
	// isQuery is non-zero when an EventRequest targets a read-only query method.
	isQuery uint8
	// isStderr is non-zero when an EventScriptOutput line originated from stderr.
	isStderr uint8
	// timedOut is non-zero when an EventScriptExit occurred due to timeout.
	timedOut uint8
	// cancelled is non-zero when an EventScriptExit occurred due to cancellation.
	cancelled uint8
	// exitCode holds the child process exit code for EventScriptExit.
	exitCode int32
	// textUTF8 points to a native-owned NUL-terminated string (method, label, or output line).
	textUTF8 *byte
	// payloadPtr points to native-owned raw payload bytes (for example JSON request params).
	payloadPtr *byte
	// payloadLen is the valid byte length of payloadPtr.
	payloadLen uintptr
}

// nativePythonBundleOptions mirrors vivarium_python_bundle_options_t in vivarium_ffi.h.
type nativePythonBundleOptions struct {
	// outputDir points to the optional target root directory for the Python bundle.
	outputDir uintptr
	// outputSubdir points to the optional subdirectory name under outputDir.
	outputSubdir uintptr
	// version points to the optional Python version selector string.
	version uintptr
	// distribution points to the optional distribution identifier string.
	distribution uintptr
	// rid points to the optional target runtime identifier string.
	rid uintptr
	// cacheDir points to the optional download/extraction cache directory.
	cacheDir uintptr
	// archivePath points to an optional local Python archive path.
	archivePath uintptr
	// archiveURL points to an optional download URL for the Python archive.
	archiveURL uintptr
	// archiveSHA256 points to an optional hex-encoded SHA-256 digest for archive verification.
	archiveSHA256 uintptr
	// packages points to a contiguous array of NUL-terminated package spec pointers.
	packages uintptr
	// packageCount is the number of entries in the packages array.
	packageCount uintptr
	// requirementsPath points to an optional requirements.txt path.
	requirementsPath uintptr
	// wheelhouseDir points to an optional offline wheelhouse directory path.
	wheelhouseDir uintptr
	// offline disables network access when non-zero.
	offline int32
	// _pad0 trails the struct to match C99 8-byte alignment.
	_pad0 int32
}

// nativeScriptOptions mirrors vivarium_script_options_t in vivarium_ffi.h.
type nativeScriptOptions struct {
	// scriptPath points to the required NUL-terminated UTF-8 script path.
	scriptPath uintptr
	// pythonExecutable points to an optional explicit Python interpreter path.
	pythonExecutable uintptr
	// appBaseDirectory points to an optional host base directory for bundled Python discovery.
	appBaseDirectory uintptr
	// sdkDirectory points to an optional generated Python SDK directory prepended to PYTHONPATH.
	sdkDirectory uintptr
	// args points to an array of argCount NUL-terminated CLI argument pointers.
	args uintptr
	// argCount is the number of entries in args.
	argCount uintptr
	// envKeys points to an array of envCount NUL-terminated environment variable names.
	envKeys uintptr
	// envValues points to an array of envCount NUL-terminated environment variable values.
	envValues uintptr
	// envCount is the number of entries in envKeys and envValues.
	envCount uintptr
	// timeoutMs configures the wall-clock execution timeout in milliseconds (0 disables).
	timeoutMs int64
	// maxCapturedOutputBytes caps captured stdout/stderr bytes (0 uses runtime default).
	maxCapturedOutputBytes uintptr
}

// ffiAPI holds purego-bound function slots for every symbol imported from vivarium_ffi.
// String out-parameters stay typed as **byte rather than uintptr so go vet's unsafeptr
// check remains clean under CGO_ENABLED=0; native code allocates those C-heap buffers
// and takeOwnedString frees them via vivarium_string_free.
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
	// hostSpawnScript maps to vivarium_host_spawn_script.
	hostSpawnScript func(uintptr, *nativeScriptOptions, *uint64) int32
	// hostKillScript maps to vivarium_host_kill_script.
	hostKillScript func(uintptr, uint64) int32
	// pythonResolve maps to vivarium_python_resolve.
	pythonResolve func(uintptr, uintptr, **byte, *int32) int32
	// pythonEnsureBundle maps to vivarium_python_ensure_bundle.
	pythonEnsureBundle func(*nativePythonBundleOptions, **byte, *int32) int32
	// pythonExportSDK maps to vivarium_python_export_sdk.
	pythonExportSDK func(uintptr, uintptr) int32
}

// statusError captures the calling OS thread's last native error message into a NativeError.
// Callers must hold runtime.LockOSThread across both the FFI call and this method.
func (a *ffiAPI) statusError(fn string, status int32) error {
	ptr := a.lastErrorMessage()
	return &NativeError{
		Function: fn,
		Status:   status,
		Message:  goStringFromPtr(ptr),
	}
}

// callStatus pins the calling goroutine to one OS thread across call and TLS error extraction
// so purego exitsyscall scheduling cannot read an unrelated thread's or freed CString pointer.
func (a *ffiAPI) callStatus(fn string, call func() int32) error {
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	if status := call(); status != StatusOk {
		return a.statusError(fn, status)
	}
	return nil
}

// callStatusRaw pins the calling goroutine to one OS thread and returns both the raw status code
// and any formatted NativeError when status != StatusOk.
func (a *ffiAPI) callStatusRaw(fn string, call func() int32) (int32, error) {
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	status := call()
	if status != StatusOk {
		return status, a.statusError(fn, status)
	}
	return status, nil
}

// takeOwnedString copies a native-allocated NUL-terminated UTF-8 string into Go memory
// and releases the native allocation with vivarium_string_free.
func (a *ffiAPI) takeOwnedString(ptr *byte) string {
	if ptr == nil {
		return ""
	}
	s := goStringFromPtr(ptr)
	a.stringFree(ptr)
	return s
}

// candidateLibraryPaths returns ordered search paths for the platform's vivarium_ffi
// shared library: VIVARIUM_FFI_LIB, VIVARIUM_FFI_LIB_DIR, executable directory and lib/,
// working-directory ancestors (including Cargo target/release and target/debug),
// standard install prefixes, and finally the bare dynamic loader name.
func candidateLibraryPaths() []string {
	var names []string
	switch runtime.GOOS {
	case "windows":
		names = []string{"vivarium_ffi.dll"}
	case "darwin":
		names = []string{"libvivarium_ffi.dylib"}
	default:
		names = []string{"libvivarium_ffi.so"}
	}
	seen := make(map[string]struct{})
	var out []string
	addIfExists := func(p string) {
		if p == "" {
			return
		}
		if _, dup := seen[p]; dup {
			return
		}
		if info, err := os.Stat(p); err == nil && !info.IsDir() {
			seen[p] = struct{}{}
			out = append(out, p)
		}
	}

	if env := os.Getenv("VIVARIUM_FFI_LIB"); env != "" {
		seen[env] = struct{}{}
		out = append(out, env)
	}
	if dir := os.Getenv("VIVARIUM_FFI_LIB_DIR"); dir != "" {
		for _, n := range names {
			addIfExists(filepath.Join(dir, n))
		}
	}
	if exe, err := os.Executable(); err == nil {
		dir := filepath.Dir(exe)
		for _, n := range names {
			addIfExists(filepath.Join(dir, n))
			addIfExists(filepath.Join(dir, "lib", n))
		}
	}
	if runtime.GOOS == "windows" {
		if localApp := os.Getenv("LOCALAPPDATA"); localApp != "" {
			for _, n := range names {
				addIfExists(filepath.Join(localApp, "Vivarium", "bin", n))
			}
		}
	} else {
		if home, err := os.UserHomeDir(); err == nil {
			for _, n := range names {
				addIfExists(filepath.Join(home, ".local", "lib", n))
			}
		}
		for _, prefix := range []string{"/usr/local/lib", "/opt/homebrew/lib"} {
			for _, n := range names {
				addIfExists(filepath.Join(prefix, n))
			}
		}
	}
	// Restrict ancestor probing to Cargo workspaces after standard prefixes so untrusted
	// working directories (for example /tmp or Downloads) can never hijack library loading.
	if wd, err := os.Getwd(); err == nil {
		cur := wd
		for depth := 0; depth <= 5; depth++ {
			if info, err := os.Stat(filepath.Join(cur, "Cargo.toml")); err == nil && !info.IsDir() {
				for _, n := range names {
					addIfExists(filepath.Join(cur, "target", "release", n))
					addIfExists(filepath.Join(cur, "target", "debug", n))
				}
			}
			parent := filepath.Dir(cur)
			if parent == cur {
				break
			}
			cur = parent
		}
	}
	out = append(out, names...)
	return out
}

// cString copies s into a newly allocated NUL-terminated byte slice.
// Callers passing ptrOfBytes(b) to purego must retain b with runtime.KeepAlive.
func cString(s string) []byte {
	b := make([]byte, len(s)+1)
	copy(b, s)
	return b
}

// cStringChecked copies s into a NUL-terminated byte slice and rejects embedded NUL bytes.
func cStringChecked(s, label string) ([]byte, error) {
	for i := 0; i < len(s); i++ {
		if s[i] == 0 {
			return nil, &NativeError{
				Function: label,
				Status:   StatusInvalidArg,
				Message:  label + " must not contain embedded NUL bytes",
			}
		}
	}
	return cString(s), nil
}

// cStringSanitized copies s into a NUL-terminated slice, replacing embedded NUL bytes with spaces
// so diagnostic error or progress messages are never silently truncated.
func cStringSanitized(s string) []byte {
	b := make([]byte, len(s)+1)
	for i := 0; i < len(s); i++ {
		if s[i] == 0 {
			b[i] = ' '
		} else {
			b[i] = s[i]
		}
	}
	return b
}

// ptrOfBytes returns the address of b[0] as uintptr, or 0 for an empty slice.
func ptrOfBytes(b []byte) uintptr {
	if len(b) == 0 {
		return 0
	}
	return uintptr(unsafe.Pointer(&b[0]))
}

// goStringFromPtr copies a NUL-terminated C string at ptr into a Go string.
// Returns an empty string when ptr is nil or points immediately to NUL.
func goStringFromPtr(ptr *byte) string {
	if ptr == nil {
		return ""
	}
	// Walk forward byte by byte until the terminating NUL, then copy out via unsafe.Slice.
	p := unsafe.Pointer(ptr)
	n := 0
	for *(*byte)(unsafe.Add(p, n)) != 0 {
		n++
	}
	if n == 0 {
		return ""
	}
	return string(unsafe.Slice(ptr, n))
}
