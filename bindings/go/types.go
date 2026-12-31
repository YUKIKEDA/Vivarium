package vivarium

import (
	"fmt"
)

// Standard JSON-RPC 2.0 and Vivarium error codes.
const (
	// ErrUnauthorized indicates missing or invalid authentication credentials.
	ErrUnauthorized int32 = -32001
	// ErrValidationError indicates a domain or contract validation failure.
	ErrValidationError int32 = -32002
	// ErrOperationCancelled indicates the caller cancelled the in-flight request.
	ErrOperationCancelled int32 = -32003
	// ErrTransactionAborted indicates a transaction callback failed and aborted the batch.
	ErrTransactionAborted int32 = -32004
	// ErrSharedMemoryError indicates an invalid or out-of-bounds shared-memory lease reference.
	ErrSharedMemoryError int32 = -32005
	// ErrMethodNotFound indicates no handler is registered for the requested method name.
	ErrMethodNotFound int32 = -32601
	// ErrInvalidParams indicates request parameters could not be decoded against the schema.
	ErrInvalidParams int32 = -32602
	// ErrInternalError indicates an unhandled host-side failure.
	ErrInternalError int32 = -32603
)

// Status codes returned by vivarium_ffi functions.
const (
	// StatusOk indicates the native call succeeded.
	StatusOk int32 = 0
	// StatusInvalidArg indicates a null or invalid argument passed across the C ABI.
	StatusInvalidArg int32 = 1
	// StatusInvalidState indicates an operation was invoked out of lifecycle order.
	StatusInvalidState int32 = 2
	// StatusUnauthorized indicates authentication failed inside the native runtime.
	StatusUnauthorized int32 = 3
	// StatusNotFound indicates the requested lease, session, or resource does not exist.
	StatusNotFound int32 = 4
	// StatusSharedMemory indicates a shared-memory allocation, mapping, or bounds error.
	StatusSharedMemory int32 = 5
	// StatusPythonNotFound indicates no suitable Python interpreter could be resolved.
	StatusPythonNotFound int32 = 6
	// StatusIO indicates an underlying IPC or filesystem I/O failure.
	StatusIO int32 = 7
	// StatusInternal indicates an unexpected internal error in the native library.
	StatusInternal int32 = 8
)

// Event kind values matching vivarium_event_kind_t in vivarium_ffi.h.
const (
	// EventNone indicates vivarium_host_wait_event timed out with no queued event.
	EventNone int32 = 0
	// EventRequest delivers an incoming RPC request to be dispatched by the host.
	EventRequest int32 = 1
	// EventCancel signals cancellation ($/cancelRequest) for an in-flight reqID.
	EventCancel int32 = 2
	// EventTxBegin requests the start of a new host transaction.
	EventTxBegin int32 = 3
	// EventTxCommit requests committing an active host transaction.
	EventTxCommit int32 = 4
	// EventTxRollback requests rolling back an active host transaction.
	EventTxRollback int32 = 5
	// EventSessionClosed notifies that a client session disconnected.
	EventSessionClosed int32 = 6
	// EventScriptOutput delivers a captured stdout or stderr line from a supervised script.
	EventScriptOutput int32 = 7
	// EventScriptExit notifies that a supervised script process exited.
	EventScriptExit int32 = 8
)

// RpcError carries a JSON-RPC error code, message, and optional JSON data payload.
type RpcError struct {
	// Code is the JSON-RPC 2.0 or Vivarium error code.
	Code int32
	// Message is the human-readable error description returned to the client.
	Message string
	// DataJSON holds an optional pre-serialized JSON error payload.
	DataJSON []byte
}

// Error formats the RPC error code and message as a standard Go error string.
func (e *RpcError) Error() string {
	return fmt.Sprintf("vivarium rpc error (%d): %s", e.Code, e.Message)
}

// NewRpcError constructs a plain RpcError without structured data.
func NewRpcError(code int32, message string) *RpcError {
	return &RpcError{Code: code, Message: message}
}

// NewDomainError constructs a validation/domain RpcError (-32002) with pre-serialized JSON data.
func NewDomainError(message string, dataJSON []byte) *RpcError {
	return &RpcError{Code: ErrValidationError, Message: message, DataJSON: dataJSON}
}

// NativeError represents a non-zero vivarium_status_t returned by vivarium_ffi.
type NativeError struct {
	// Function is the C ABI function name that returned the non-OK status.
	Function string
	// Status is the vivarium_status_t numeric error code.
	Status int32
	// Message is the thread-local diagnostic text from vivarium_last_error_message.
	Message string
}

// Error formats the native function name, status code, and message as a Go error string.
func (e *NativeError) Error() string {
	if e.Message != "" {
		return fmt.Sprintf("%s failed (status=%d): %s", e.Function, e.Status, e.Message)
	}
	return fmt.Sprintf("%s failed (status=%d)", e.Function, e.Status)
}

// BlobRef is the wire descriptor for a shared-memory byte buffer.
type BlobRef struct {
	// LeaseID uniquely identifies the shared-memory lease on the host.
	LeaseID string `json:"leaseId"`
	// MapKind identifies the OS backing mapping kind (file mapping or named section).
	MapKind string `json:"mapKind"`
	// MapPath is the OS object name or filesystem path of the shared-memory region.
	MapPath string `json:"mapPath"`
	// OffsetBytes is the byte offset of this buffer within the backing mapping.
	OffsetBytes int64 `json:"offsetBytes"`
	// ByteLength is the logical byte length of this buffer.
	ByteLength int64 `json:"byteLength"`
	// ReadOnly indicates whether clients must map the region read-only.
	ReadOnly bool `json:"readOnly"`
	// SessionOwned reports whether the lease is automatically reclaimed when the session closes.
	SessionOwned bool `json:"sessionOwned,omitempty"`
}

// TensorRef is the wire descriptor for a DLPack-aligned shared-memory tensor.
type TensorRef struct {
	// Blob describes the backing shared-memory byte buffer.
	Blob BlobRef `json:"blob"`
	// Dtype names the element type (for example "f32").
	Dtype string `json:"dtype"`
	// Shape holds the element count along each tensor dimension.
	Shape []int64 `json:"shape"`
	// ByteStrides holds the byte step between adjacent elements along each dimension.
	ByteStrides []int64 `json:"byteStrides"`
}

// Python interpreter resolution source discriminants matching vivarium_python_resolve.
const (
	// PythonSourceExplicit indicates an explicit caller-provided executable path.
	PythonSourceExplicit int32 = 0
	// PythonSourceBundled indicates a bundled python/ runtime next to the host binary.
	PythonSourceBundled int32 = 1
	// PythonSourceVenv indicates an interpreter inside VIRTUAL_ENV.
	PythonSourceVenv int32 = 2
	// PythonSourcePath indicates an interpreter found on PATH.
	PythonSourcePath int32 = 3
)

// ResolvedPython describes the CPython executable located by ResolvePython.
type ResolvedPython struct {
	// ExecutablePath is the absolute path to the resolved Python binary.
	ExecutablePath string
	// Source identifies how the interpreter was selected (PythonSourceExplicit..PythonSourcePath).
	Source int32
}

// HostOptions configures a Vivarium Host.
type HostOptions struct {
	// CustomEndpoint overrides the auto-generated IPC endpoint path when non-empty.
	CustomEndpoint string
	// CustomAuthToken overrides the auto-generated 256-bit bearer token when non-empty.
	CustomAuthToken string
	// WindowTitle sets the optional host window title exposed to session discovery.
	WindowTitle string
	// EnableSessionDiscovery publishes the active endpoint for local client discovery.
	EnableSessionDiscovery bool
	// SessionDiscoveryBaseDir overrides the root directory used for session discovery JSON files.
	SessionDiscoveryBaseDir string
	// SharedMemoryDir overrides the directory used for Unix file-backed shared-memory mappings.
	SharedMemoryDir string
	// XdgRuntimeDir overrides XDG_RUNTIME_DIR for Unix socket placement.
	XdgRuntimeDir string
	// MaxFrameBytes limits the maximum LSP frame payload size in bytes (0 = 64 MiB default).
	MaxFrameBytes uint64
	// MaxConcurrentSessions caps simultaneous authenticated guest sessions (0 = unlimited).
	MaxConcurrentSessions uint64
	// MaxShmBytesPerSession caps shared-memory bytes allocated per session (0 = unlimited).
	MaxShmBytesPerSession uint64
	// MaxTotalShmBytes caps total shared-memory bytes allocated by the host (0 = unlimited).
	MaxTotalShmBytes uint64
	// InteractiveTxTimeoutMs sets the interactive transaction timeout in milliseconds (0 = disabled).
	InteractiveTxTimeoutMs int64
	// HandshakeTimeoutMs sets the client auth handshake timeout in milliseconds (0 = 15000 unless DisableHandshakeTimeout is true).
	HandshakeTimeoutMs int64
	// DisableHandshakeTimeout disables the pre-handshake timeout when true (passes 0 to the core).
	DisableHandshakeTimeout bool
	// OnSessionClosed is optionally invoked on the serialized command lane when a guest session disconnects.
	OnSessionClosed func(sessionID uint64)
}

// TransactionHandler handles transaction lifecycle events.
type TransactionHandler interface {
	// Begin starts a transaction identified by txID with an optional label.
	Begin(txID uint64, label string) error
	// Commit persists the changes made within txID.
	Commit(txID uint64) error
	// Rollback reverts the changes made within txID.
	Rollback(txID uint64) error
}

// PythonBundleOptions configures EnsurePythonBundle.
type PythonBundleOptions struct {
	// OutputDir specifies the root directory where the Python bundle is materialized.
	OutputDir string
	// OutputSubdir specifies an optional subdirectory under OutputDir.
	OutputSubdir string
	// Version selects the Python version to provision.
	Version string
	// Distribution selects the Python distribution flavor.
	Distribution string
	// RID selects the target runtime identifier.
	RID string
	// CacheDir overrides the download and extraction cache directory.
	CacheDir string
	// ArchivePath points to a local Python archive to install from instead of downloading.
	ArchivePath string
	// ArchiveURL overrides the remote Python archive download URL.
	ArchiveURL string
	// ArchiveSHA256 specifies the expected SHA-256 hex digest of the archive.
	ArchiveSHA256 string
	// Packages lists additional pip package specifiers to install into the bundle.
	Packages []string
	// RequirementsPath points to an optional requirements.txt file to install.
	RequirementsPath string
	// WheelhouseDir points to an optional local wheel cache directory for offline installs.
	WheelhouseDir string
	// Offline forbids network access when ensuring the Python bundle.
	Offline bool
}

// PythonBundleResult is returned by EnsurePythonBundle.
type PythonBundleResult struct {
	// ExecutablePath is the resolved path to the bundled Python interpreter executable.
	ExecutablePath string
	// CacheHit reports whether an existing valid bundle was reused without provisioning.
	CacheHit bool
}

// ScriptOptions configures Host.SpawnScript and Host.RunScript.
type ScriptOptions struct {
	// ScriptPath is the required path to the Python script file to execute.
	ScriptPath string
	// PythonExecutable overrides automatic Python interpreter discovery when non-empty.
	PythonExecutable string
	// AppBaseDirectory specifies the host application directory checked for bundled Python.
	AppBaseDirectory string
	// SDKDirectory specifies the generated Python SDK directory prepended to PYTHONPATH.
	SDKDirectory string
	// Args lists optional CLI arguments passed to the Python script.
	Args []string
	// Env specifies optional extra environment variables passed to the script process.
	Env map[string]string
	// TimeoutMs configures an optional wall-clock timeout in milliseconds (0 disables).
	TimeoutMs int64
	// MaxCapturedOutputBytes caps captured stdout/stderr bytes (0 uses runtime default).
	MaxCapturedOutputBytes uint64
}

// ScriptResult captures the outcome and buffered output of a supervised script run.
type ScriptResult struct {
	// ProcID is the unique process identifier assigned by the native runtime.
	ProcID uint64
	// ExitCode is the script process exit status code.
	ExitCode int32
	// TimedOut reports whether the script terminated because TimeoutMs elapsed.
	TimedOut bool
	// Cancelled reports whether the script terminated via KillScript or host shutdown.
	Cancelled bool
	// Stdout holds captured stdout lines in emission order.
	Stdout []string
	// Stderr holds captured stderr lines in emission order.
	Stderr []string
}
