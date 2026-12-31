package vivarium

import (
	"os"
	"path/filepath"
	"runtime"
	"unsafe"
)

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
