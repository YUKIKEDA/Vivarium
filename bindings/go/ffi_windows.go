//go:build windows

package vivarium

import (
	"fmt"
	"sync"
	"syscall"

	"github.com/ebitengine/purego"
)

var (
	// ffiOnce guards one-time DLL loading and symbol binding across goroutines.
	ffiOnce sync.Once
	// ffiInst holds the lazily bound purego function table after loadFFI succeeds.
	ffiInst *ffiAPI
	// ffiErr captures any failure encountered during LoadLibrary so subsequent calls return it.
	ffiErr error
)

// loadFFI loads vivarium_ffi.dll via syscall.LoadLibrary once and binds all C99 ABI
// entry points with purego under CGO_ENABLED=0.
func loadFFI() (*ffiAPI, error) {
	ffiOnce.Do(func() {
		var lib syscall.Handle
		var lastErr error
		// Try candidate paths in priority order (env override, exe dir, loader search).
		for _, cand := range candidateLibraryPaths() {
			h, err := syscall.LoadLibrary(cand)
			if err == nil {
				lib = h
				break
			}
			lastErr = err
		}
		if lib == 0 {
			ffiErr = fmt.Errorf("failed to load vivarium_ffi.dll: %w", lastErr)
			return
		}
		api := &ffiAPI{}
		// purego.RegisterLibFunc takes the module handle as uintptr on Windows.
		bind := func(fnPtr any, name string) {
			purego.RegisterLibFunc(fnPtr, uintptr(lib), name)
		}
		bind(&api.lastErrorMessage, "vivarium_last_error_message")
		bind(&api.stringFree, "vivarium_string_free")
		bind(&api.hostCreate, "vivarium_host_create")
		bind(&api.hostStart, "vivarium_host_start")
		bind(&api.hostStop, "vivarium_host_stop")
		bind(&api.hostDestroy, "vivarium_host_destroy")
		bind(&api.hostGetEndpoint, "vivarium_host_get_endpoint")
		bind(&api.hostGetAuthToken, "vivarium_host_get_auth_token")
		bind(&api.hostGetInstanceID, "vivarium_host_get_instance_id")
		bind(&api.hostGetSessionFilePath, "vivarium_host_get_session_file_path")
		bind(&api.hostGetWakeupHandle, "vivarium_host_get_wakeup_handle")
		bind(&api.hostWaitEvent, "vivarium_host_wait_event")
		bind(&api.eventFree, "vivarium_event_free")
		bind(&api.hostReplyOk, "vivarium_host_reply_ok")
		bind(&api.hostReplyErr, "vivarium_host_reply_err")
		bind(&api.hostReportProgress, "vivarium_host_report_progress")
		bind(&api.hostPublishEvent, "vivarium_host_publish_event")
		bind(&api.shmAllocBlob, "vivarium_shm_alloc_blob")
		bind(&api.shmAllocTensor, "vivarium_shm_alloc_tensor")
		bind(&api.shmPinLease, "vivarium_shm_pin_lease")
		bind(&api.shmReleaseLease, "vivarium_shm_release_lease")
		bind(&api.shmPinDestroy, "vivarium_shm_pin_destroy")
		bind(&api.hostSpawnScript, "vivarium_host_spawn_script")
		bind(&api.hostKillScript, "vivarium_host_kill_script")
		bind(&api.pythonResolve, "vivarium_python_resolve")
		bind(&api.pythonEnsureBundle, "vivarium_python_ensure_bundle")
		bind(&api.pythonExportSDK, "vivarium_python_export_sdk")
		ffiInst = api
	})
	return ffiInst, ffiErr
}
