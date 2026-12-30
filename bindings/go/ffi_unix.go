//go:build !windows

package vivarium

import (
	"fmt"
	"sync"

	"github.com/ebitengine/purego"
)

var (
	// ffiOnce guards one-time dynamic library loading and symbol binding across goroutines.
	ffiOnce sync.Once
	// ffiInst holds the lazily bound purego function table after loadFFI succeeds.
	ffiInst *ffiAPI
	// ffiErr captures any failure encountered during dlopen so subsequent calls return it.
	ffiErr error
)

// loadFFI opens the platform's vivarium_ffi shared object via purego.Dlopen once
// and registers all C99 ABI entry points without requiring cgo.
func loadFFI() (*ffiAPI, error) {
	ffiOnce.Do(func() {
		var lib uintptr
		var lastErr error
		// Try candidate paths in priority order; RTLD_NOW fails fast on missing symbols.
		for _, cand := range candidateLibraryPaths() {
			h, err := purego.Dlopen(cand, purego.RTLD_NOW|purego.RTLD_GLOBAL)
			if err == nil {
				lib = h
				break
			}
			lastErr = err
		}
		if lib == 0 {
			ffiErr = fmt.Errorf("failed to load vivarium_ffi library: %w", lastErr)
			return
		}
		ffiInst = bindPurego(lib)
	})
	return ffiInst, ffiErr
}

// bindPurego resolves every vivarium_ffi C99 symbol from the opened library handle lib
// into a newly allocated ffiAPI struct.
func bindPurego(lib uintptr) *ffiAPI {
	api := &ffiAPI{}
	purego.RegisterLibFunc(&api.lastErrorMessage, lib, "vivarium_last_error_message")
	purego.RegisterLibFunc(&api.stringFree, lib, "vivarium_string_free")
	purego.RegisterLibFunc(&api.hostCreate, lib, "vivarium_host_create")
	purego.RegisterLibFunc(&api.hostStart, lib, "vivarium_host_start")
	purego.RegisterLibFunc(&api.hostStop, lib, "vivarium_host_stop")
	purego.RegisterLibFunc(&api.hostDestroy, lib, "vivarium_host_destroy")
	purego.RegisterLibFunc(&api.hostGetEndpoint, lib, "vivarium_host_get_endpoint")
	purego.RegisterLibFunc(&api.hostGetAuthToken, lib, "vivarium_host_get_auth_token")
	purego.RegisterLibFunc(&api.hostGetInstanceID, lib, "vivarium_host_get_instance_id")
	purego.RegisterLibFunc(&api.hostGetSessionFilePath, lib, "vivarium_host_get_session_file_path")
	purego.RegisterLibFunc(&api.hostGetWakeupHandle, lib, "vivarium_host_get_wakeup_handle")
	purego.RegisterLibFunc(&api.hostWaitEvent, lib, "vivarium_host_wait_event")
	purego.RegisterLibFunc(&api.eventFree, lib, "vivarium_event_free")
	purego.RegisterLibFunc(&api.hostReplyOk, lib, "vivarium_host_reply_ok")
	purego.RegisterLibFunc(&api.hostReplyErr, lib, "vivarium_host_reply_err")
	purego.RegisterLibFunc(&api.hostReportProgress, lib, "vivarium_host_report_progress")
	purego.RegisterLibFunc(&api.hostPublishEvent, lib, "vivarium_host_publish_event")
	purego.RegisterLibFunc(&api.shmAllocBlob, lib, "vivarium_shm_alloc_blob")
	purego.RegisterLibFunc(&api.shmAllocTensor, lib, "vivarium_shm_alloc_tensor")
	purego.RegisterLibFunc(&api.shmPinLease, lib, "vivarium_shm_pin_lease")
	purego.RegisterLibFunc(&api.shmReleaseLease, lib, "vivarium_shm_release_lease")
	purego.RegisterLibFunc(&api.shmPinDestroy, lib, "vivarium_shm_pin_destroy")
	purego.RegisterLibFunc(&api.hostSpawnScript, lib, "vivarium_host_spawn_script")
	purego.RegisterLibFunc(&api.hostKillScript, lib, "vivarium_host_kill_script")
	purego.RegisterLibFunc(&api.pythonResolve, lib, "vivarium_python_resolve")
	purego.RegisterLibFunc(&api.pythonEnsureBundle, lib, "vivarium_python_ensure_bundle")
	purego.RegisterLibFunc(&api.pythonExportSDK, lib, "vivarium_python_export_sdk")
	return api
}
