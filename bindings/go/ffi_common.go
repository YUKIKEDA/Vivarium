package vivarium

import (
	"os"
	"path/filepath"
	"runtime"
	"unsafe"
)

type nativeHostConfig struct {
	schemaJSON             uintptr
	customEndpoint         uintptr
	customAuthToken        uintptr
	windowTitle            uintptr
	enableSessionDiscovery int32
	_pad0                  int32
	sessionDiscoveryBase   uintptr
	sharedMemoryDir        uintptr
	xdgRuntimeDir          uintptr
	maxFrameBytes          uintptr
	maxConcurrentSessions  uintptr
	maxShmBytesPerSession  uintptr
	maxTotalShmBytes       uintptr
	interactiveTxTimeoutMs int64
	handshakeTimeoutMs     int64
}

type nativeEvent struct {
	kind       int32
	_pad0      int32
	reqID      uint64
	txID       uint64
	sessionID  uint64
	procID     uint64
	isQuery    uint8
	isStderr   uint8
	timedOut   uint8
	cancelled  uint8
	exitCode   int32
	textUTF8   *byte
	payloadPtr *byte
	payloadLen uintptr
}

type nativePythonBundleOptions struct {
	outputDir        uintptr
	outputSubdir     uintptr
	version          uintptr
	distribution     uintptr
	rid              uintptr
	cacheDir         uintptr
	archivePath      uintptr
	archiveURL       uintptr
	archiveSHA256    uintptr
	packages         uintptr
	packageCount     uintptr
	requirementsPath uintptr
	wheelhouseDir    uintptr
	offline          int32
	_pad0            int32
}

type ffiAPI struct {
	lastErrorMessage    func() *byte
	stringFree          func(*byte)
	hostCreate          func(*nativeHostConfig, *uintptr) int32
	hostStart           func(uintptr) int32
	hostStop            func(uintptr)
	hostDestroy         func(uintptr)
	hostGetEndpoint     func(uintptr, **byte) int32
	hostGetAuthToken    func(uintptr, **byte) int32
	hostGetWakeupHandle func(uintptr, *uintptr) int32
	hostWaitEvent       func(uintptr, int64, *nativeEvent) int32
	eventFree           func(*nativeEvent)
	hostReplyOk         func(uintptr, uint64, uintptr, uintptr) int32
	hostReplyErr        func(uintptr, uint64, int32, uintptr, uintptr, uintptr) int32
	hostReportProgress  func(uintptr, uint64, float64, uintptr) int32
	hostPublishEvent    func(uintptr, uintptr, uintptr, uintptr) int32
	shmAllocBlob        func(uintptr, uintptr, int32, uint64, **byte, *uintptr, *unsafe.Pointer) int32
	shmAllocTensor      func(uintptr, uintptr, uintptr, uintptr, int32, uint64, **byte, *uintptr, *unsafe.Pointer, *uintptr) int32
	shmPinLease         func(uintptr, uintptr, *uintptr, *unsafe.Pointer, *uintptr, *int32) int32
	shmReleaseLease     func(uintptr, uintptr) int32
	shmPinDestroy       func(uintptr)
	pythonEnsureBundle  func(*nativePythonBundleOptions, **byte, *int32) int32
}

func (a *ffiAPI) statusError(fn string, status int32) error {
	ptr := a.lastErrorMessage()
	return &NativeError{
		Function: fn,
		Status:   status,
		Message:  goStringFromPtr(ptr),
	}
}

func (a *ffiAPI) takeOwnedString(ptr *byte) string {
	if ptr == nil {
		return ""
	}
	s := goStringFromPtr(ptr)
	a.stringFree(ptr)
	return s
}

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
	var out []string
	if env := os.Getenv("VIVARIUM_FFI_LIB"); env != "" {
		out = append(out, env)
	}
	if exe, err := os.Executable(); err == nil {
		dir := filepath.Dir(exe)
		for _, n := range names {
			out = append(out, filepath.Join(dir, n))
		}
	}
	out = append(out, names...)
	return out
}

func cString(s string) []byte {
	b := make([]byte, len(s)+1)
	copy(b, s)
	return b
}

func ptrOfBytes(b []byte) uintptr {
	if len(b) == 0 {
		return 0
	}
	return uintptr(unsafe.Pointer(&b[0]))
}

func goStringFromPtr(ptr *byte) string {
	if ptr == nil {
		return ""
	}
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
