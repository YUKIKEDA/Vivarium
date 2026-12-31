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
		// purego.RegisterLibFunc takes the module handle as uintptr on Windows.
		ffiInst = bindPuregoSymbols(func(fnPtr any, symbol string) {
			purego.RegisterLibFunc(fnPtr, uintptr(lib), symbol)
		})
	})
	return ffiInst, ffiErr
}
