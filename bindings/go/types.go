package vivarium

import (
	"fmt"
)

// Standard JSON-RPC 2.0 and Vivarium error codes.
const (
	ErrUnauthorized      int32 = -32001
	ErrValidationError   int32 = -32002
	ErrOperationCancelled int32 = -32003
	ErrTransactionAborted int32 = -32004
	ErrSharedMemoryError int32 = -32005
	ErrMethodNotFound    int32 = -32601
	ErrInvalidParams     int32 = -32602
	ErrInternalError     int32 = -32603
)

// Status codes returned by vivarium_ffi functions.
const (
	StatusOk             int32 = 0
	StatusInvalidArg     int32 = 1
	StatusInvalidState   int32 = 2
	StatusUnauthorized   int32 = 3
	StatusNotFound       int32 = 4
	StatusSharedMemory   int32 = 5
	StatusPythonNotFound int32 = 6
	StatusIO             int32 = 7
	StatusInternal       int32 = 8
)

// Event kind values matching vivarium_event_kind_t in vivarium_ffi.h.
const (
	EventNone          int32 = 0
	EventRequest       int32 = 1
	EventCancel        int32 = 2
	EventTxBegin       int32 = 3
	EventTxCommit      int32 = 4
	EventTxRollback    int32 = 5
	EventSessionClosed int32 = 6
	EventScriptOutput  int32 = 7
	EventScriptExit    int32 = 8
)

// RpcError carries a JSON-RPC error code, message, and optional JSON data payload.
type RpcError struct {
	Code     int32
	Message  string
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
	Function string
	Status   int32
	Message  string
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
	LeaseID      string `json:"leaseId"`
	MapKind      string `json:"mapKind"`
	MapPath      string `json:"mapPath"`
	OffsetBytes  int64  `json:"offsetBytes"`
	ByteLength   int64  `json:"byteLength"`
	ReadOnly     bool   `json:"readOnly"`
	SessionOwned bool   `json:"sessionOwned,omitempty"`
}

// TensorRef is the wire descriptor for a DLPack-aligned shared-memory tensor.
type TensorRef struct {
	Blob        BlobRef `json:"blob"`
	Dtype       string  `json:"dtype"`
	Shape       []int64 `json:"shape"`
	ByteStrides []int64 `json:"byteStrides"`
}

// HostOptions configures a Vivarium Host.
type HostOptions struct {
	CustomEndpoint        string
	CustomAuthToken       string
	WindowTitle           string
	EnableSessionDiscovery bool
	MaxShmBytesPerSession uint64
	MaxTotalShmBytes      uint64
	InteractiveTxTimeoutMs int64
	HandshakeTimeoutMs    int64
}

// TransactionHandler handles transaction lifecycle events.
type TransactionHandler interface {
	Begin(txID uint64, label string) error
	Commit(txID uint64) error
	Rollback(txID uint64) error
}

// PythonBundleOptions configures EnsurePythonBundle.
type PythonBundleOptions struct {
	OutputDir        string
	OutputSubdir     string
	Version          string
	Distribution     string
	RID              string
	CacheDir         string
	ArchivePath      string
	ArchiveURL       string
	ArchiveSHA256    string
	Packages         []string
	RequirementsPath string
	WheelhouseDir    string
	Offline          bool
}

// PythonBundleResult is returned by EnsurePythonBundle.
type PythonBundleResult struct {
	ExecutablePath string
	CacheHit       bool
}
