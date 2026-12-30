// Package vivarium implements a pure-Go (CGO_ENABLED=0) host runtime over the
// vivarium_ffi Poll C99 ABI with zero reverse callbacks.
package vivarium

import (
	"context"
	"encoding/json"
	"errors"
	"runtime"
	"sync"
	"sync/atomic"
	"unsafe"
)

// Dispatcher handles decoded RPC requests routed from the Poll event loop.
type Dispatcher func(ctx *RequestContext, method string, payload []byte) ([]byte, error)

// RequestContext carries per-request metadata, cancellation, progress, and SHM helpers.
type RequestContext struct {
	Host      *Host
	ReqID     uint64
	TxID      uint64
	SessionID uint64
	ctx       context.Context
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

// Host wraps a vivarium_host_t using a goroutine Poll loop with zero reverse callbacks.
type Host struct {
	api        *ffiAPI
	handleMu   sync.RWMutex
	handle     uintptr
	dispatcher Dispatcher
	txHandler  TransactionHandler

	stopped atomic.Bool
	done    chan struct{}
	wg      sync.WaitGroup

	cancelMu  sync.Mutex
	cancels   map[uint64]context.CancelFunc
	stopOnce  sync.Once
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
	if opts.HandshakeTimeoutMs == 0 {
		opts.HandshakeTimeoutMs = 15_000
	}

	schemaC := cString(schemaJSON)
	var epC, tokC, titleC []byte
	cfg := nativeHostConfig{
		schemaJSON:             ptrOfBytes(schemaC),
		maxShmBytesPerSession:  uintptr(opts.MaxShmBytesPerSession),
		maxTotalShmBytes:       uintptr(opts.MaxTotalShmBytes),
		interactiveTxTimeoutMs: opts.InteractiveTxTimeoutMs,
		handshakeTimeoutMs:     opts.HandshakeTimeoutMs,
	}
	if opts.EnableSessionDiscovery {
		cfg.enableSessionDiscovery = 1
	}
	if opts.CustomEndpoint != "" {
		epC = cString(opts.CustomEndpoint)
		cfg.customEndpoint = ptrOfBytes(epC)
	}
	if opts.CustomAuthToken != "" {
		tokC = cString(opts.CustomAuthToken)
		cfg.customAuthToken = ptrOfBytes(tokC)
	}
	if opts.WindowTitle != "" {
		titleC = cString(opts.WindowTitle)
		cfg.windowTitle = ptrOfBytes(titleC)
	}

	var rawHost uintptr
	status := api.hostCreate(&cfg, &rawHost)
	runtime.KeepAlive(schemaC)
	runtime.KeepAlive(epC)
	runtime.KeepAlive(tokC)
	runtime.KeepAlive(titleC)
	if status != StatusOk {
		return nil, api.statusError("vivarium_host_create", status)
	}

	return &Host{
		api:        api,
		handle:     rawHost,
		dispatcher: dispatcher,
		txHandler:  txHandler,
		done:       make(chan struct{}),
		cancels:    make(map[uint64]context.CancelFunc),
	}, nil
}

// Start starts the IPC listener and background Poll goroutine.
func (h *Host) Start() error {
	h.handleMu.RLock()
	handle := h.handle
	if handle == 0 {
		h.handleMu.RUnlock()
		return errors.New("vivarium host is closed")
	}
	status := h.api.hostStart(handle)
	h.handleMu.RUnlock()
	if status != StatusOk {
		return h.api.statusError("vivarium_host_start", status)
	}
	h.wg.Add(1)
	go h.pumpLoop()
	return nil
}

// Stop stops the IPC listener and waits for the Poll loop and all in-flight handlers to exit.
func (h *Host) Stop() {
	h.stopOnce.Do(func() {
		h.stopped.Store(true)
		close(h.done)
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
	var ptr *byte
	if status := h.api.hostGetEndpoint(h.handle, &ptr); status != StatusOk {
		return "", h.api.statusError("vivarium_host_get_endpoint", status)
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
	var ptr *byte
	if status := h.api.hostGetAuthToken(h.handle, &ptr); status != StatusOk {
		return "", h.api.statusError("vivarium_host_get_auth_token", status)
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
	if status := h.api.hostGetWakeupHandle(h.handle, &raw); status != StatusOk {
		return 0, h.api.statusError("vivarium_host_get_wakeup_handle", status)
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
		msgC = cString(message)
		msgPtr = ptrOfBytes(msgC)
	}
	status := h.api.hostReportProgress(h.handle, reqID, progress, msgPtr)
	runtime.KeepAlive(msgC)
	if status != StatusOk {
		return h.api.statusError("vivarium_host_report_progress", status)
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
	topicC := cString(topic)
	var dataPtr uintptr
	if len(payloadJSON) > 0 {
		dataPtr = uintptr(unsafe.Pointer(&payloadJSON[0]))
	}
	status := h.api.hostPublishEvent(h.handle, ptrOfBytes(topicC), dataPtr, uintptr(len(payloadJSON)))
	runtime.KeepAlive(topicC)
	runtime.KeepAlive(payloadJSON)
	if status != StatusOk {
		return h.api.statusError("vivarium_host_publish_event", status)
	}
	return nil
}

// AllocBlob allocates a pinned zero-copy shared-memory blob.
func (h *Host) AllocBlob(byteLength int, clientReadOnly bool, ownerSessionID uint64) (*SharedBlob, error) {
	h.handleMu.RLock()
	defer h.handleMu.RUnlock()
	if h.handle == 0 {
		return nil, errors.New("vivarium host is closed")
	}
	var ro int32
	if clientReadOnly {
		ro = 1
	}
	var descPtr *byte
	var pinPtr uintptr
	var dataPtr unsafe.Pointer
	status := h.api.shmAllocBlob(h.handle, uintptr(byteLength), ro, ownerSessionID, &descPtr, &pinPtr, &dataPtr)
	if status != StatusOk {
		return nil, h.api.statusError("vivarium_shm_alloc_blob", status)
	}
	descJSON := h.api.takeOwnedString(descPtr)
	var desc BlobRef
	if err := json.Unmarshal([]byte(descJSON), &desc); err != nil {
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
	dtypeC := cString(dtype)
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
	status := h.api.shmAllocTensor(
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
	runtime.KeepAlive(dtypeC)
	runtime.KeepAlive(shape)
	if status != StatusOk {
		return nil, h.api.statusError("vivarium_shm_alloc_tensor", status)
	}
	descJSON := h.api.takeOwnedString(descPtr)
	var desc TensorRef
	if err := json.Unmarshal([]byte(descJSON), &desc); err != nil {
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
	idC := cString(leaseID)
	var pinPtr, byteLen uintptr
	var dataPtr unsafe.Pointer
	var ro int32
	status := h.api.shmPinLease(h.handle, ptrOfBytes(idC), &pinPtr, &dataPtr, &byteLen, &ro)
	runtime.KeepAlive(idC)
	if status != StatusOk {
		return nil, h.api.statusError("vivarium_shm_pin_lease", status)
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
	idC := cString(leaseID)
	status := h.api.shmReleaseLease(h.handle, ptrOfBytes(idC))
	runtime.KeepAlive(idC)
	if status != StatusOk {
		return h.api.statusError("vivarium_shm_release_lease", status)
	}
	return nil
}

func (h *Host) pumpLoop() {
	defer h.wg.Done()
	for !h.stopped.Load() {
		h.handleMu.RLock()
		handle := h.handle
		h.handleMu.RUnlock()
		if handle == 0 {
			return
		}
		var ev nativeEvent
		status := h.api.hostWaitEvent(handle, 200, &ev)
		if status != StatusOk {
			return
		}
		if ev.kind == EventNone {
			continue
		}
		h.handleEvent(&ev)
	}
}

func (h *Host) handleEvent(ev *nativeEvent) {
	defer h.api.eventFree(ev)
	switch ev.kind {
	case EventRequest:
		reqID := ev.reqID
		txID := ev.txID
		sessionID := ev.sessionID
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
		h.wg.Add(1)
		go func() {
			defer h.wg.Done()
			defer func() {
				h.cancelMu.Lock()
				delete(h.cancels, reqID)
				h.cancelMu.Unlock()
				cancel()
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
		}()
	case EventCancel:
		h.cancelMu.Lock()
		if cancel, ok := h.cancels[ev.reqID]; ok {
			cancel()
		}
		h.cancelMu.Unlock()
	case EventTxBegin:
		reqID := ev.reqID
		txID := ev.txID
		label := goStringFromPtr(ev.textUTF8)
		h.wg.Add(1)
		go h.handleTx(reqID, func() error {
			if h.txHandler != nil {
				return h.txHandler.Begin(txID, label)
			}
			return nil
		})
	case EventTxCommit:
		reqID := ev.reqID
		txID := ev.txID
		h.wg.Add(1)
		go h.handleTx(reqID, func() error {
			if h.txHandler != nil {
				return h.txHandler.Commit(txID)
			}
			return nil
		})
	case EventTxRollback:
		reqID := ev.reqID
		txID := ev.txID
		h.wg.Add(1)
		go h.handleTx(reqID, func() error {
			if h.txHandler != nil {
				return h.txHandler.Rollback(txID)
			}
			return nil
		})
	}
}

func (h *Host) handleTx(reqID uint64, fn func() error) {
	defer h.wg.Done()
	if err := fn(); err != nil {
		h.replyErr(reqID, ErrTransactionAborted, err.Error(), nil)
		return
	}
	h.replyOk(reqID, []byte("null"))
}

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
	_ = h.api.hostReplyOk(h.handle, reqID, ptr, uintptr(len(jsonBytes)))
	runtime.KeepAlive(jsonBytes)
}

func (h *Host) replyErr(reqID uint64, code int32, msg string, dataJSON []byte) {
	if h.stopped.Load() {
		return
	}
	h.handleMu.RLock()
	defer h.handleMu.RUnlock()
	if h.handle == 0 {
		return
	}
	msgC := cString(msg)
	var dataPtr uintptr
	if len(dataJSON) > 0 {
		dataPtr = uintptr(unsafe.Pointer(&dataJSON[0]))
	}
	_ = h.api.hostReplyErr(h.handle, reqID, code, ptrOfBytes(msgC), dataPtr, uintptr(len(dataJSON)))
	runtime.KeepAlive(msgC)
	runtime.KeepAlive(dataJSON)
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
	status := api.pythonEnsureBundle(&opts, &exePtr, &hit)
	runtime.KeepAlive(keep)
	runtime.KeepAlive(pkgPtrs)
	if status != StatusOk {
		return nil, api.statusError("vivarium_python_ensure_bundle", status)
	}
	return &PythonBundleResult{
		ExecutablePath: api.takeOwnedString(exePtr),
		CacheHit:       hit != 0,
	}, nil
}
