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
	return bindPuregoSymbols(func(fnPtr any, symbol string) {
		purego.RegisterLibFunc(fnPtr, lib, symbol)
	})
}
