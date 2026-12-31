// Package vivarium implements a pure-Go (CGO_ENABLED=0) host runtime over the
// vivarium_ffi Poll C99 ABI with zero reverse callbacks.
package vivarium

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"runtime"
	"sync"
	"sync/atomic"
	"unsafe"
)

// Dispatcher handles decoded RPC requests routed from the Poll event loop.
type Dispatcher func(ctx *RequestContext, method string, payload []byte) ([]byte, error)

// RequestContext carries per-request metadata, cancellation, progress, and SHM helpers.
type RequestContext struct {
	// Host is the owning Vivarium host serving this request.
	Host *Host
	// ReqID uniquely identifies this RPC invocation for progress and replies.
	ReqID uint64
	// TxID is the active transaction identifier, or 0 outside a transaction.
	TxID uint64
	// SessionID identifies the authenticated client session issuing the request.
	SessionID uint64
	// ctx is cancelled when the client sends $/cancelRequest or the handler exits.
	ctx context.Context
}

// Context returns the request's cancellation context (cancelled on $/cancelRequest).
func (r *RequestContext) Context() context.Context { return r.ctx }

// ReportProgress sends a $/progress notification (0.0..1.0) to the caller.
func (r *RequestContext) ReportProgress(progress float64, message string) error {
	return r.Host.ReportProgress(r.ReqID, progress, message)
}

// AllocBlob allocates a zero-copy shared-memory blob owned by the calling session.
func (r *RequestContext) AllocBlob(byteLength int, clientReadOnly bool) (*SharedBlob, error) {
	return r.Host.AllocBlob(byteLength, clientReadOnly, r.SessionID)
}

// AllocTensor allocates a zero-copy shared-memory tensor owned by the calling session.
func (r *RequestContext) AllocTensor(dtype string, shape []int64, clientReadOnly bool) (*SharedTensor, error) {
	return r.Host.AllocTensor(dtype, shape, clientReadOnly, r.SessionID)
}

// PinLease pins an existing shared-memory lease by ID.
func (r *RequestContext) PinLease(leaseID string) (*SharedBlob, error) {
	return r.Host.PinLease(leaseID)
}

// scriptWaiter tracks buffered stdout/stderr lines and completion state for RunScript.
type scriptWaiter struct {
	// stdout buffers stdout lines emitted before ScriptExit.
	stdout []string
	// stderr buffers stderr lines emitted before ScriptExit.
	stderr []string
	// onOutput optionally streams each line as it arrives.
	onOutput func(line string, isStderr bool)
	// done receives the final ScriptResult once the process exits or the host stops.
	done chan ScriptResult
}

// Host wraps a vivarium_host_t using a goroutine Poll loop with zero reverse callbacks.
type Host struct {
	// api holds the loaded purego function pointers for vivarium_ffi.
	api *ffiAPI
	// handleMu guards handle so concurrent calls take RLock and Close takes Lock
	// before invoking vivarium_host_destroy, preventing use-after-free.
	handleMu sync.RWMutex
	// handle is the opaque native vivarium_host_t pointer, or 0 after Close.
	handle uintptr
	// dispatcher handles decoded RPC requests spawned by the Poll loop.
	dispatcher Dispatcher
	// txHandler receives optional transaction begin/commit/rollback callbacks.
	txHandler TransactionHandler

	// stopped becomes true on Stop to prevent late replies or progress calls.
	stopped atomic.Bool
	// done is closed once during Stop to signal shutdown intent.
	done chan struct{}
	// wg tracks the Poll goroutine, FIFO command goroutine, and in-flight query goroutines.
	wg sync.WaitGroup

	// cmdMu and cmdCond guard the unbounded FIFO queue serializing commands and tx lifecycle events.
	cmdMu sync.Mutex
	// cmdCond wakes cmdLoop when new work is appended or pumpLoop closes the queue.
	cmdCond *sync.Cond
	// cmdQueue holds serialized command and transaction closures in poll arrival order.
	cmdQueue []func()
	// cmdClosed becomes true when pumpLoop exits so cmdLoop drains remaining work and terminates.
	cmdClosed bool

	// scriptMu guards scriptWaiters and scriptsStopped across pumpLoop, Stop, SpawnScript, and RunScript.
	scriptMu sync.Mutex
	// scriptsStopped becomes true in Stop so late SpawnScript/RunScript calls fail instead of hanging.
	scriptsStopped bool
	// scriptWaiters maps active supervised procIDs to their output buffers and completion channels.
	scriptWaiters map[uint64]*scriptWaiter
	// onSessionClosed is optionally invoked on the serialized command lane when a guest disconnects.
	onSessionClosed func(sessionID uint64)

	// cancelMu protects cancels across the Poll loop and finishing request goroutines.
	cancelMu sync.Mutex
	// cancels maps active ReqID values to their context.CancelFunc.
	cancels map[uint64]context.CancelFunc
	// stopOnce guarantees Stop runs hostStop and wg.Wait at most once.
	stopOnce sync.Once
	// closeOnce guarantees Close calls hostDestroy at most once.
	closeOnce sync.Once
}

// NewHost creates a new Vivarium Host from normalized JSON IR.
func NewHost(schemaJSON string, dispatcher Dispatcher, options *HostOptions, txHandler TransactionHandler) (*Host, error) {
	api, err := loadFFI()
	if err != nil {
		return nil, err
	}
	var opts HostOptions
	if options != nil {
		opts = *options
	}
	if opts.DisableHandshakeTimeout {
		opts.HandshakeTimeoutMs = 0
	} else if opts.HandshakeTimeoutMs == 0 {
		opts.HandshakeTimeoutMs = 15_000
	}

	schemaC, err := cStringChecked(schemaJSON, "schemaJSON")
	if err != nil {
		return nil, err
	}
	var epC, tokC, titleC, discDirC, shmDirC, xdgDirC []byte
	cfg := nativeHostConfig{
		schemaJSON:             ptrOfBytes(schemaC),
		maxFrameBytes:          uintptr(opts.MaxFrameBytes),
		maxConcurrentSessions:  uintptr(opts.MaxConcurrentSessions),
		maxShmBytesPerSession:  uintptr(opts.MaxShmBytesPerSession),
		maxTotalShmBytes:       uintptr(opts.MaxTotalShmBytes),
		interactiveTxTimeoutMs: opts.InteractiveTxTimeoutMs,
		handshakeTimeoutMs:     opts.HandshakeTimeoutMs,
	}
	if opts.EnableSessionDiscovery {
		cfg.enableSessionDiscovery = 1
	}
	if opts.CustomEndpoint != "" {
		if epC, err = cStringChecked(opts.CustomEndpoint, "CustomEndpoint"); err != nil {
			return nil, err
		}
		cfg.customEndpoint = ptrOfBytes(epC)
	}
	if opts.CustomAuthToken != "" {
		if tokC, err = cStringChecked(opts.CustomAuthToken, "CustomAuthToken"); err != nil {
			return nil, err
		}
		cfg.customAuthToken = ptrOfBytes(tokC)
	}
	if opts.WindowTitle != "" {
		if titleC, err = cStringChecked(opts.WindowTitle, "WindowTitle"); err != nil {
			return nil, err
		}
		cfg.windowTitle = ptrOfBytes(titleC)
	}
	if opts.SessionDiscoveryBaseDir != "" {
		if discDirC, err = cStringChecked(opts.SessionDiscoveryBaseDir, "SessionDiscoveryBaseDir"); err != nil {
			return nil, err
		}
		cfg.sessionDiscoveryBase = ptrOfBytes(discDirC)
	}
	if opts.SharedMemoryDir != "" {
		if shmDirC, err = cStringChecked(opts.SharedMemoryDir, "SharedMemoryDir"); err != nil {
			return nil, err
		}
		cfg.sharedMemoryDir = ptrOfBytes(shmDirC)
	}
	if opts.XdgRuntimeDir != "" {
		if xdgDirC, err = cStringChecked(opts.XdgRuntimeDir, "XdgRuntimeDir"); err != nil {
			return nil, err
		}
		cfg.xdgRuntimeDir = ptrOfBytes(xdgDirC)
	}

	var rawHost uintptr
	err = api.callStatus("vivarium_host_create", func() int32 {
		return api.hostCreate(&cfg, &rawHost)
	})
	// Keep Go-owned NUL-terminated slices live until vivarium_host_create returns,
	// because cfg passes raw uintptr addresses rather than Go pointer types.
	runtime.KeepAlive(schemaC)
	runtime.KeepAlive(epC)
	runtime.KeepAlive(tokC)
	runtime.KeepAlive(titleC)
	runtime.KeepAlive(discDirC)
	runtime.KeepAlive(shmDirC)
	runtime.KeepAlive(xdgDirC)
	if err != nil {
		return nil, err
	}

	h := &Host{
		api:             api,
		handle:          rawHost,
		dispatcher:      dispatcher,
		txHandler:       txHandler,
		done:            make(chan struct{}),
		cancels:         make(map[uint64]context.CancelFunc),
		scriptWaiters:   make(map[uint64]*scriptWaiter),
		onSessionClosed: opts.OnSessionClosed,
	}
	h.cmdCond = sync.NewCond(&h.cmdMu)
	return h, nil
}

// Start starts the IPC listener and background Poll goroutine.
func (h *Host) Start() error {
	h.handleMu.RLock()
	handle := h.handle
	if handle == 0 {
		h.handleMu.RUnlock()
		return errors.New("vivarium host is closed")
	}
	err := h.api.callStatus("vivarium_host_start", func() int32 {
		return h.api.hostStart(handle)
	})
	h.handleMu.RUnlock()
	if err != nil {
		return err
	}
	h.wg.Add(2)
	go h.cmdLoop()
	go h.pumpLoop()
	return nil
}

// Stop stops the IPC listener and waits for the Poll loop and all in-flight handlers to exit.
func (h *Host) Stop() {
	h.stopOnce.Do(func() {
		// Mark stopped and unblock native wait before waiting on wg, so handlers
		// short-circuit replies while pumpLoop exits cleanly without deadlocking Close.
		h.stopped.Store(true)
		close(h.done)
		// Unblock any active RunScript callers and forbid late spawns so shutdown cannot hang.
		h.scriptMu.Lock()
		h.scriptsStopped = true
		for procID, w := range h.scriptWaiters {
			w.done <- ScriptResult{
				ProcID:    procID,
				ExitCode:  -1,
				Cancelled: true,
				Stdout:    w.stdout,
				Stderr:    w.stderr,
			}
			delete(h.scriptWaiters, procID)
		}
		h.scriptMu.Unlock()
		h.handleMu.RLock()
		if h.handle != 0 {
			h.api.hostStop(h.handle)
		}
		h.handleMu.RUnlock()
		h.wg.Wait()
	})
}

// Close stops and destroys the native vivarium_host_t handle idempotently.
func (h *Host) Close() {
	// Wait for all goroutines to exit before acquiring the exclusive write lock to destroy.
	h.Stop()
	h.closeOnce.Do(func() {
		h.handleMu.Lock()
		defer h.handleMu.Unlock()
		if h.handle != 0 {
			h.api.hostDestroy(h.handle)
			h.handle = 0
		}
	})
}

// Endpoint returns the active IPC endpoint path.
func (h *Host) Endpoint() (string, error) {
	h.handleMu.RLock()
	defer h.handleMu.RUnlock()
	if h.handle == 0 {
		return "", errors.New("vivarium host is closed")
	}
	// Passing &ptr (**byte) satisfies go vet's unsafeptr check; the native library
	// allocates a C-heap string freed immediately by takeOwnedString.
	var ptr *byte
	if err := h.api.callStatus("vivarium_host_get_endpoint", func() int32 {
		return h.api.hostGetEndpoint(h.handle, &ptr)
	}); err != nil {
		return "", err
	}
	return h.api.takeOwnedString(ptr), nil
}

// AuthToken returns the active 256-bit authentication token.
func (h *Host) AuthToken() (string, error) {
	h.handleMu.RLock()
	defer h.handleMu.RUnlock()
	if h.handle == 0 {
		return "", errors.New("vivarium host is closed")
	}
	// Passing &ptr (**byte) satisfies go vet; ownership transfers to takeOwnedString.
	var ptr *byte
	if err := h.api.callStatus("vivarium_host_get_auth_token", func() int32 {
		return h.api.hostGetAuthToken(h.handle, &ptr)
	}); err != nil {
		return "", err
	}
	return h.api.takeOwnedString(ptr), nil
}

// InstanceID returns the unique host instance identifier used in session discovery.
func (h *Host) InstanceID() (string, error) {
	h.handleMu.RLock()
	defer h.handleMu.RUnlock()
	if h.handle == 0 {
		return "", errors.New("vivarium host is closed")
	}
	var ptr *byte
	if err := h.api.callStatus("vivarium_host_get_instance_id", func() int32 {
		return h.api.hostGetInstanceID(h.handle, &ptr)
	}); err != nil {
		return "", err
	}
	return h.api.takeOwnedString(ptr), nil
}

// SessionFilePath returns the session discovery JSON file path, or empty when disabled.
func (h *Host) SessionFilePath() (string, error) {
	h.handleMu.RLock()
	defer h.handleMu.RUnlock()
	if h.handle == 0 {
		return "", errors.New("vivarium host is closed")
	}
	var ptr *byte
	if err := h.api.callStatus("vivarium_host_get_session_file_path", func() int32 {
		return h.api.hostGetSessionFilePath(h.handle, &ptr)
	}); err != nil {
		return "", err
	}
	return h.api.takeOwnedString(ptr), nil
}

// WakeupHandle returns the OS-waitable wakeup handle (Win32 Event HANDLE or Unix read fd).
func (h *Host) WakeupHandle() (uintptr, error) {
	h.handleMu.RLock()
	defer h.handleMu.RUnlock()
	if h.handle == 0 {
		return 0, errors.New("vivarium host is closed")
	}
	var raw uintptr
	if err := h.api.callStatus("vivarium_host_get_wakeup_handle", func() int32 {
		return h.api.hostGetWakeupHandle(h.handle, &raw)
	}); err != nil {
		return 0, err
	}
	return raw, nil
}

// ReportProgress sends a $/progress notification for an active request.
func (h *Host) ReportProgress(reqID uint64, progress float64, message string) error {
	if h.stopped.Load() {
		return nil
	}
	h.handleMu.RLock()
	defer h.handleMu.RUnlock()
	if h.handle == 0 {
		return nil
	}
	var msgPtr uintptr
	var msgC []byte
	if message != "" {
		msgC = cStringSanitized(message)
		msgPtr = ptrOfBytes(msgC)
	}
	status, err := h.api.callStatusRaw("vivarium_host_report_progress", func() int32 {
		return h.api.hostReportProgress(h.handle, reqID, progress, msgPtr)
	})
	runtime.KeepAlive(msgC)
	if err != nil && status != StatusNotFound {
		return err
	}
	return nil
}

// PublishEventJSON broadcasts a pre-serialized JSON event payload to authenticated clients.
func (h *Host) PublishEventJSON(topic string, payloadJSON []byte) error {
	if h.stopped.Load() {
		return nil
	}
	h.handleMu.RLock()
	defer h.handleMu.RUnlock()
	if h.handle == 0 {
		return nil
	}
	topicC, err := cStringChecked(topic, "topic")
	if err != nil {
		return err
	}
	var dataPtr uintptr
	if len(payloadJSON) > 0 {
		dataPtr = uintptr(unsafe.Pointer(&payloadJSON[0]))
	}
	err = h.api.callStatus("vivarium_host_publish_event", func() int32 {
		return h.api.hostPublishEvent(h.handle, ptrOfBytes(topicC), dataPtr, uintptr(len(payloadJSON)))
	})
	runtime.KeepAlive(topicC)
	runtime.KeepAlive(payloadJSON)
	return err
}

// AllocBlob allocates a pinned zero-copy shared-memory blob.
func (h *Host) AllocBlob(byteLength int, clientReadOnly bool, ownerSessionID uint64) (*SharedBlob, error) {
	if byteLength < 0 {
		return nil, &NativeError{
			Function: "vivarium_shm_alloc_blob",
			Status:   StatusInvalidArg,
			Message:  "byteLength must be non-negative",
		}
	}
	h.handleMu.RLock()
	defer h.handleMu.RUnlock()
	if h.handle == 0 {
		return nil, errors.New("vivarium host is closed")
	}
	var ro int32
	if clientReadOnly {
		ro = 1
	}
	// &descPtr (**byte) is safe under go vet; takeOwnedString frees the C-heap descriptor JSON.
	var descPtr *byte
	var pinPtr uintptr
	var dataPtr unsafe.Pointer
	if err := h.api.callStatus("vivarium_shm_alloc_blob", func() int32 {
		return h.api.shmAllocBlob(h.handle, uintptr(byteLength), ro, ownerSessionID, &descPtr, &pinPtr, &dataPtr)
	}); err != nil {
		return nil, err
	}
	descJSON := h.api.takeOwnedString(descPtr)
	var desc BlobRef
	if err := json.Unmarshal([]byte(descJSON), &desc); err != nil {
		// Release the native pin on descriptor parse failure to avoid leaking the mapping.
		h.api.shmPinDestroy(pinPtr)
		return nil, err
	}
	return &SharedBlob{
		pin:        pinPtr,
		ptr:        dataPtr,
		length:     byteLength,
		readOnly:   clientReadOnly,
		descriptor: &desc,
	}, nil
}

// AllocTensor allocates a pinned zero-copy DLPack-aligned shared-memory tensor.
func (h *Host) AllocTensor(dtype string, shape []int64, clientReadOnly bool, ownerSessionID uint64) (*SharedTensor, error) {
	h.handleMu.RLock()
	defer h.handleMu.RUnlock()
	if h.handle == 0 {
		return nil, errors.New("vivarium host is closed")
	}
	dtypeC, err := cStringChecked(dtype, "dtype")
	if err != nil {
		return nil, err
	}
	var ro int32
	if clientReadOnly {
		ro = 1
	}
	var shapePtr uintptr
	if len(shape) > 0 {
		shapePtr = uintptr(unsafe.Pointer(&shape[0]))
	}
	var descPtr *byte
	var pinPtr, byteLen uintptr
	var dataPtr unsafe.Pointer
	err = h.api.callStatus("vivarium_shm_alloc_tensor", func() int32 {
		return h.api.shmAllocTensor(
			h.handle,
			ptrOfBytes(dtypeC),
			shapePtr,
			uintptr(len(shape)),
			ro,
			ownerSessionID,
			&descPtr,
			&pinPtr,
			&dataPtr,
			&byteLen,
		)
	})
	// Pin dtypeC and shape across purego because only raw uintptr values cross the boundary.
	runtime.KeepAlive(dtypeC)
	runtime.KeepAlive(shape)
	if err != nil {
		return nil, err
	}
	descJSON := h.api.takeOwnedString(descPtr)
	var desc TensorRef
	if err := json.Unmarshal([]byte(descJSON), &desc); err != nil {
		// Release the native pin on descriptor parse failure to avoid leaking the mapping.
		h.api.shmPinDestroy(pinPtr)
		return nil, err
	}
	return &SharedTensor{
		pin:        pinPtr,
		ptr:        dataPtr,
		byteLength: int(byteLen),
		descriptor: &desc,
	}, nil
}

// PinLease pins an existing shared-memory lease by ID.
func (h *Host) PinLease(leaseID string) (*SharedBlob, error) {
	h.handleMu.RLock()
	defer h.handleMu.RUnlock()
	if h.handle == 0 {
		return nil, errors.New("vivarium host is closed")
	}
	idC, err := cStringChecked(leaseID, "leaseID")
	if err != nil {
		return nil, err
	}
	var pinPtr, byteLen uintptr
	var dataPtr unsafe.Pointer
	var ro int32
	err = h.api.callStatus("vivarium_shm_pin_lease", func() int32 {
		return h.api.shmPinLease(h.handle, ptrOfBytes(idC), &pinPtr, &dataPtr, &byteLen, &ro)
	})
	runtime.KeepAlive(idC)
	if err != nil {
		return nil, err
	}
	return &SharedBlob{
		pin:      pinPtr,
		ptr:      dataPtr,
		length:   int(byteLen),
		readOnly: ro != 0,
	}, nil
}

// ReleaseLease releases a shared-memory lease by ID.
func (h *Host) ReleaseLease(leaseID string) error {
	h.handleMu.RLock()
	defer h.handleMu.RUnlock()
	if h.handle == 0 {
		return errors.New("vivarium host is closed")
	}
	idC, err := cStringChecked(leaseID, "leaseID")
	if err != nil {
		return err
	}
	err = h.api.callStatus("vivarium_shm_release_lease", func() int32 {
		return h.api.shmReleaseLease(h.handle, ptrOfBytes(idC))
	})
	runtime.KeepAlive(idC)
	return err
}

// SpawnScript launches a supervised Python script asynchronously and returns its process ID.
func (h *Host) SpawnScript(options ScriptOptions) (uint64, error) {
	h.scriptMu.Lock()
	defer h.scriptMu.Unlock()
	return h.spawnScriptLocked(options)
}

// spawnScriptLocked launches a script while the caller holds h.scriptMu so Stop cannot race registration.
func (h *Host) spawnScriptLocked(options ScriptOptions) (uint64, error) {
	if h.scriptsStopped || h.stopped.Load() {
		return 0, errors.New("vivarium host is stopped")
	}
	h.handleMu.RLock()
	defer h.handleMu.RUnlock()
	if h.handle == 0 {
		return 0, errors.New("vivarium host is closed")
	}
	var keep [][]byte
	cstr := func(s, label string) (uintptr, error) {
		if s == "" {
			return 0, nil
		}
		b, err := cStringChecked(s, label)
		if err != nil {
			return 0, err
		}
		keep = append(keep, b)
		return ptrOfBytes(b), nil
	}
	scriptPtr, err := cstr(options.ScriptPath, "ScriptPath")
	if err != nil {
		return 0, err
	}
	pyPtr, err := cstr(options.PythonExecutable, "PythonExecutable")
	if err != nil {
		return 0, err
	}
	basePtr, err := cstr(options.AppBaseDirectory, "AppBaseDirectory")
	if err != nil {
		return 0, err
	}
	sdkPtr, err := cstr(options.SDKDirectory, "SDKDirectory")
	if err != nil {
		return 0, err
	}
	var argPtrs []uintptr
	for _, a := range options.Args {
		b, err := cStringChecked(a, "Args")
		if err != nil {
			return 0, err
		}
		keep = append(keep, b)
		argPtrs = append(argPtrs, ptrOfBytes(b))
	}
	var envKeyPtrs, envValPtrs []uintptr
	for k, v := range options.Env {
		kb, err := cStringChecked(k, "Env key")
		if err != nil {
			return 0, err
		}
		vb, err := cStringChecked(v, "Env value")
		if err != nil {
			return 0, err
		}
		keep = append(keep, kb, vb)
		envKeyPtrs = append(envKeyPtrs, ptrOfBytes(kb))
		envValPtrs = append(envValPtrs, ptrOfBytes(vb))
	}
	var argsPtr, keysPtr, valsPtr uintptr
	if len(argPtrs) > 0 {
		argsPtr = uintptr(unsafe.Pointer(&argPtrs[0]))
	}
	if len(envKeyPtrs) > 0 {
		keysPtr = uintptr(unsafe.Pointer(&envKeyPtrs[0]))
		valsPtr = uintptr(unsafe.Pointer(&envValPtrs[0]))
	}
	opts := nativeScriptOptions{
		scriptPath:             scriptPtr,
		pythonExecutable:       pyPtr,
		appBaseDirectory:       basePtr,
		sdkDirectory:           sdkPtr,
		args:                   argsPtr,
		argCount:               uintptr(len(argPtrs)),
		envKeys:                keysPtr,
		envValues:              valsPtr,
		envCount:               uintptr(len(envKeyPtrs)),
		timeoutMs:              options.TimeoutMs,
		maxCapturedOutputBytes: uintptr(options.MaxCapturedOutputBytes),
	}
	var procID uint64
	err = h.api.callStatus("vivarium_host_spawn_script", func() int32 {
		return h.api.hostSpawnScript(h.handle, &opts, &procID)
	})
	runtime.KeepAlive(keep)
	runtime.KeepAlive(argPtrs)
	runtime.KeepAlive(envKeyPtrs)
	runtime.KeepAlive(envValPtrs)
	if err != nil {
		return 0, err
	}
	return procID, nil
}

// KillScript terminates a running supervised Python script and its descendant process tree.
func (h *Host) KillScript(procID uint64) error {
	h.handleMu.RLock()
	defer h.handleMu.RUnlock()
	if h.handle == 0 {
		return nil
	}
	err := h.api.callStatus("vivarium_host_kill_script", func() int32 {
		return h.api.hostKillScript(h.handle, procID)
	})
	// Treat an already-exited script as a no-op to match C++, C#, and TypeScript bindings.
	var nativeErr *NativeError
	if errors.As(err, &nativeErr) && nativeErr.Status == StatusNotFound {
		return nil
	}
	return err
}

// RunScript spawns a supervised Python script and blocks until it exits or ctx is cancelled.
func (h *Host) RunScript(ctx context.Context, options ScriptOptions, onOutput func(line string, isStderr bool)) (*ScriptResult, error) {
	waiter := &scriptWaiter{
		onOutput: onOutput,
		done:     make(chan ScriptResult, 1),
	}
	h.scriptMu.Lock()
	procID, err := h.spawnScriptLocked(options)
	if err != nil {
		h.scriptMu.Unlock()
		return nil, err
	}
	h.scriptWaiters[procID] = waiter
	h.scriptMu.Unlock()

	select {
	case res := <-waiter.done:
		return &res, nil
	case <-ctx.Done():
		_ = h.KillScript(procID)
		res := <-waiter.done
		return &res, ctx.Err()
	}
}

// enqueueCmd appends a serialized command or transaction lifecycle closure to the FIFO queue.
func (h *Host) enqueueCmd(fn func()) {
	h.cmdMu.Lock()
	h.cmdQueue = append(h.cmdQueue, fn)
	h.cmdCond.Signal()
	h.cmdMu.Unlock()
}

// closeCmdQueue signals cmdLoop that pumpLoop has exited and no further items will be enqueued.
func (h *Host) closeCmdQueue() {
	h.cmdMu.Lock()
	h.cmdClosed = true
	h.cmdCond.Broadcast()
	h.cmdMu.Unlock()
}

// cmdLoop drains serialized command and transaction closures strictly in FIFO arrival order.
func (h *Host) cmdLoop() {
	defer h.wg.Done()
	for {
		h.cmdMu.Lock()
		for len(h.cmdQueue) == 0 && !h.cmdClosed {
			h.cmdCond.Wait()
		}
		if len(h.cmdQueue) == 0 && h.cmdClosed {
			h.cmdMu.Unlock()
			return
		}
		fn := h.cmdQueue[0]
		h.cmdQueue[0] = nil
		h.cmdQueue = h.cmdQueue[1:]
		h.cmdMu.Unlock()
		fn()
	}
}

// pumpLoop waits indefinitely on the OS wakeup handle until Stop is called or
// vivarium_host_wait_event returns a non-OK status.
func (h *Host) pumpLoop() {
	defer h.wg.Done()
	defer h.closeCmdQueue()
	for !h.stopped.Load() {
		// Hold RLock only long enough to snapshot handle so Stop/Close are not blocked during wait.
		h.handleMu.RLock()
		handle := h.handle
		h.handleMu.RUnlock()
		if handle == 0 {
			return
		}
		var ev nativeEvent
		status := h.api.hostWaitEvent(handle, -1, &ev)
		if status != StatusOk {
			return
		}
		if ev.kind == EventNone {
			continue
		}
		h.handleEvent(&ev)
	}
}

// handleEvent dispatches a single polled nativeEvent onto either the FIFO command loop
// (commands, transactional requests, and tx lifecycle events) or a concurrent query goroutine,
// and unconditionally releases native-owned event buffers before returning.
func (h *Host) handleEvent(ev *nativeEvent) {
	defer h.api.eventFree(ev)
	switch ev.kind {
	case EventRequest:
		reqID := ev.reqID
		txID := ev.txID
		sessionID := ev.sessionID
		isQuery := ev.isQuery != 0
		// Copy method string and payload bytes into Go-managed memory before eventFree runs.
		method := goStringFromPtr(ev.textUTF8)
		var payload []byte
		if ev.payloadPtr != nil && ev.payloadLen > 0 {
			src := unsafe.Slice(ev.payloadPtr, int(ev.payloadLen))
			payload = make([]byte, len(src))
			copy(payload, src)
		}
		ctx, cancel := context.WithCancel(context.Background())
		h.cancelMu.Lock()
		h.cancels[reqID] = cancel
		h.cancelMu.Unlock()
		reqCtx := &RequestContext{
			Host:      h,
			ReqID:     reqID,
			TxID:      txID,
			SessionID: sessionID,
			ctx:       ctx,
		}
		run := func() {
			defer func() {
				// Always remove the cancel entry and release context timers/resources.
				h.cancelMu.Lock()
				delete(h.cancels, reqID)
				h.cancelMu.Unlock()
				cancel()
			}()
			defer func() {
				// Isolate user handler panics as structured RPC errors so the host stays alive.
				if rec := recover(); rec != nil {
					h.replyErr(reqID, ErrInternalError, fmt.Sprintf("handler panic: %v", rec), nil)
				}
			}()
			res, err := h.dispatcher(reqCtx, method, payload)
			if err != nil {
				if errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
					h.replyErr(reqID, ErrOperationCancelled, "operation cancelled", nil)
					return
				}
				var rpcErr *RpcError
				if errors.As(err, &rpcErr) {
					h.replyErr(reqID, rpcErr.Code, rpcErr.Message, rpcErr.DataJSON)
					return
				}
				h.replyErr(reqID, ErrInternalError, err.Error(), nil)
				return
			}
			if len(res) == 0 {
				res = []byte("null")
			}
			h.replyOk(reqID, res)
		}
		// Serialize commands and transactional requests with TxBegin/Commit/Rollback to preserve order.
		if !isQuery || txID != 0 {
			h.enqueueCmd(run)
		} else {
			h.wg.Add(1)
			go func() {
				defer h.wg.Done()
				run()
			}()
		}
	case EventCancel:
		// Signal cancellation without holding cancelMu across any user callbacks.
		h.cancelMu.Lock()
		if cancel, ok := h.cancels[ev.reqID]; ok {
			cancel()
		}
		h.cancelMu.Unlock()
	case EventTxBegin:
		reqID := ev.reqID
		txID := ev.txID
		label := goStringFromPtr(ev.textUTF8)
		h.enqueueCmd(func() {
			h.handleTx(reqID, func() error {
				if h.txHandler != nil {
					return h.txHandler.Begin(txID, label)
				}
				return nil
			})
		})
	case EventTxCommit:
		reqID := ev.reqID
		txID := ev.txID
		h.enqueueCmd(func() {
			h.handleTx(reqID, func() error {
				if h.txHandler != nil {
					return h.txHandler.Commit(txID)
				}
				return nil
			})
		})
	case EventTxRollback:
		reqID := ev.reqID
		txID := ev.txID
		h.enqueueCmd(func() {
			h.handleTx(reqID, func() error {
				if h.txHandler != nil {
					return h.txHandler.Rollback(txID)
				}
				return nil
			})
		})
	case EventSessionClosed:
		sessionID := ev.sessionID
		if h.onSessionClosed != nil {
			cb := h.onSessionClosed
			h.enqueueCmd(func() {
				defer func() {
					_ = recover()
				}()
				cb(sessionID)
			})
		}
	case EventScriptOutput:
		procID := ev.procID
		line := goStringFromPtr(ev.textUTF8)
		isStderr := ev.isStderr != 0
		h.scriptMu.Lock()
		w := h.scriptWaiters[procID]
		if w != nil {
			if isStderr {
				w.stderr = append(w.stderr, line)
			} else {
				w.stdout = append(w.stdout, line)
			}
		}
		h.scriptMu.Unlock()
		if w != nil && w.onOutput != nil {
			func() {
				defer func() {
					_ = recover()
				}()
				w.onOutput(line, isStderr)
			}()
		}
	case EventScriptExit:
		procID := ev.procID
		h.scriptMu.Lock()
		w := h.scriptWaiters[procID]
		delete(h.scriptWaiters, procID)
		h.scriptMu.Unlock()
		if w != nil {
			w.done <- ScriptResult{
				ProcID:    procID,
				ExitCode:  ev.exitCode,
				TimedOut:  ev.timedOut != 0,
				Cancelled: ev.cancelled != 0,
				Stdout:    w.stdout,
				Stderr:    w.stderr,
			}
		}
	}
}

// handleTx executes a transaction lifecycle callback, recovers panics as ErrTransactionAborted,
// and sends either a null OK reply or ErrTransactionAborted if fn returns an error.
func (h *Host) handleTx(reqID uint64, fn func() error) {
	defer func() {
		if rec := recover(); rec != nil {
			h.replyErr(reqID, ErrTransactionAborted, fmt.Sprintf("transaction panic: %v", rec), nil)
		}
	}()
	if err := fn(); err != nil {
		h.replyErr(reqID, ErrTransactionAborted, err.Error(), nil)
		return
	}
	h.replyOk(reqID, []byte("null"))
}

// replyOk sends a pre-serialized JSON result for reqID unless the host is stopping or closed.
func (h *Host) replyOk(reqID uint64, jsonBytes []byte) {
	if h.stopped.Load() {
		return
	}
	h.handleMu.RLock()
	defer h.handleMu.RUnlock()
	if h.handle == 0 {
		return
	}
	var ptr uintptr
	if len(jsonBytes) > 0 {
		ptr = uintptr(unsafe.Pointer(&jsonBytes[0]))
	}
	status, err := h.api.callStatusRaw("vivarium_host_reply_ok", func() int32 {
		return h.api.hostReplyOk(h.handle, reqID, ptr, uintptr(len(jsonBytes)))
	})
	runtime.KeepAlive(jsonBytes)
	if err != nil && status != StatusNotFound {
		msgC := cStringSanitized(err.Error())
		_ = h.api.hostReplyErr(h.handle, reqID, ErrInternalError, ptrOfBytes(msgC), 0, 0)
		runtime.KeepAlive(msgC)
	}
}

// replyErr sends a JSON-RPC error response for reqID unless the host is stopping or closed.
func (h *Host) replyErr(reqID uint64, code int32, msg string, dataJSON []byte) {
	if h.stopped.Load() {
		return
	}
	h.handleMu.RLock()
	defer h.handleMu.RUnlock()
	if h.handle == 0 {
		return
	}
	msgC := cStringSanitized(msg)
	var dataPtr uintptr
	if len(dataJSON) > 0 {
		dataPtr = uintptr(unsafe.Pointer(&dataJSON[0]))
	}
	_ = h.api.hostReplyErr(h.handle, reqID, code, ptrOfBytes(msgC), dataPtr, uintptr(len(dataJSON)))
	runtime.KeepAlive(msgC)
	runtime.KeepAlive(dataJSON)
}

// ResolvePython locates a usable CPython interpreter using explicit, bundled, venv, and PATH rules.
func ResolvePython(preferredPath, appBaseDir string) (*ResolvedPython, error) {
	api, err := loadFFI()
	if err != nil {
		return nil, err
	}
	var prefC, baseC []byte
	var prefPtr, basePtr uintptr
	if preferredPath != "" {
		if prefC, err = cStringChecked(preferredPath, "preferredPath"); err != nil {
			return nil, err
		}
		prefPtr = ptrOfBytes(prefC)
	}
	if appBaseDir != "" {
		if baseC, err = cStringChecked(appBaseDir, "appBaseDir"); err != nil {
			return nil, err
		}
		basePtr = ptrOfBytes(baseC)
	}
	var exePtr *byte
	var source int32
	err = api.callStatus("vivarium_python_resolve", func() int32 {
		return api.pythonResolve(prefPtr, basePtr, &exePtr, &source)
	})
	runtime.KeepAlive(prefC)
	runtime.KeepAlive(baseC)
	if err != nil {
		return nil, err
	}
	return &ResolvedPython{
		ExecutablePath: api.takeOwnedString(exePtr),
		Source:         source,
	}, nil
}

// EnsurePythonBundle invokes vivarium_python_ensure_bundle from vivarium_ffi.
func EnsurePythonBundle(options PythonBundleOptions) (*PythonBundleResult, error) {
	api, err := loadFFI()
	if err != nil {
		return nil, err
	}
	var keep [][]byte
	cstr := func(s string) uintptr {
		if s == "" {
			return 0
		}
		b := cString(s)
		keep = append(keep, b)
		return ptrOfBytes(b)
	}
	var pkgPtrs []uintptr
	for _, p := range options.Packages {
		b := cString(p)
		keep = append(keep, b)
		pkgPtrs = append(pkgPtrs, ptrOfBytes(b))
	}
	var offline int32
	if options.Offline {
		offline = 1
	}
	var pkgsPtr uintptr
	if len(pkgPtrs) > 0 {
		pkgsPtr = uintptr(unsafe.Pointer(&pkgPtrs[0]))
	}
	opts := nativePythonBundleOptions{
		outputDir:        cstr(options.OutputDir),
		outputSubdir:     cstr(options.OutputSubdir),
		version:          cstr(options.Version),
		distribution:     cstr(options.Distribution),
		rid:              cstr(options.RID),
		cacheDir:         cstr(options.CacheDir),
		archivePath:      cstr(options.ArchivePath),
		archiveURL:       cstr(options.ArchiveURL),
		archiveSHA256:    cstr(options.ArchiveSHA256),
		packages:         pkgsPtr,
		packageCount:     uintptr(len(pkgPtrs)),
		requirementsPath: cstr(options.RequirementsPath),
		wheelhouseDir:    cstr(options.WheelhouseDir),
		offline:          offline,
	}
	var exePtr *byte
	var hit int32
	// &exePtr (**byte) satisfies go vet; keep and pkgPtrs stay pinned until the call returns.
	err = api.callStatus("vivarium_python_ensure_bundle", func() int32 {
		return api.pythonEnsureBundle(&opts, &exePtr, &hit)
	})
	runtime.KeepAlive(keep)
	runtime.KeepAlive(pkgPtrs)
	if err != nil {
		return nil, err
	}
	return &PythonBundleResult{
		ExecutablePath: api.takeOwnedString(exePtr),
		CacheHit:       hit != 0,
	}, nil
}

// ExportPythonSDK generates a zero-dependency Python guest SDK package under outDir
// directly from normalized SchemaIr JSON using vivarium_python_export_sdk.
func ExportPythonSDK(schemaJSON, outDir string) error {
	api, err := loadFFI()
	if err != nil {
		return err
	}
	schemaC, err := cStringChecked(schemaJSON, "schemaJSON")
	if err != nil {
		return err
	}
	outC, err := cStringChecked(outDir, "outDir")
	if err != nil {
		return err
	}
	// Keep both NUL-terminated buffers live across the raw uintptr FFI boundary.
	err = api.callStatus("vivarium_python_export_sdk", func() int32 {
		return api.pythonExportSDK(ptrOfBytes(schemaC), ptrOfBytes(outC))
	})
	runtime.KeepAlive(schemaC)
	runtime.KeepAlive(outC)
	return err
}
