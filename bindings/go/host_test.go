package vivarium

import (
	"context"
	"reflect"
	"sync"
	"testing"
	"unsafe"
)

// recordingTx records transaction lifecycle callbacks and command calls in execution order.
type recordingTx struct {
	// mu guards log across assertions.
	mu sync.Mutex
	// log stores ordered event labels ("begin", "cmd:...", "commit", "rollback").
	log []string
}

// Begin records a transaction start event.
func (r *recordingTx) Begin(_ uint64, label string) error {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.log = append(r.log, "begin:"+label)
	return nil
}

// Commit records a transaction commit event.
func (r *recordingTx) Commit(_ uint64) error {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.log = append(r.log, "commit")
	return nil
}

// Rollback records a transaction rollback event.
func (r *recordingTx) Rollback(_ uint64) error {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.log = append(r.log, "rollback")
	return nil
}

// newFakeHost constructs a Host with a dummy closed handle so FIFO ordering and panic
// recovery can be tested purely in memory without loading native shared libraries.
func newFakeHost(dispatcher Dispatcher, tx TransactionHandler) *Host {
	h := &Host{
		api:           &ffiAPI{eventFree: func(*nativeEvent) {}},
		dispatcher:    dispatcher,
		txHandler:     tx,
		done:          make(chan struct{}),
		cancels:       make(map[uint64]context.CancelFunc),
		scriptWaiters: make(map[uint64]*scriptWaiter),
	}
	h.stopped.Store(true)
	h.cmdCond = sync.NewCond(&h.cmdMu)
	return h
}

// TestSharedTensorFloat32sValidation verifies dtype, stride contiguity, alignment, and bounds checks.
func TestSharedTensorFloat32sValidation(t *testing.T) {
	buf := make([]float32, 4)
	buf[0], buf[1], buf[2], buf[3] = 1.0, 2.0, 3.0, 4.0
	ptr := unsafe.Pointer(&buf[0])

	// Valid contiguous 2x2 f32 tensor succeeds and returns exact elements.
	valid := &SharedTensor{
		pin:        1,
		ptr:        ptr,
		byteLength: 16,
		descriptor: &TensorRef{
			Dtype:       "f32",
			Shape:       []int64{2, 2},
			ByteStrides: []int64{8, 4},
		},
	}
	got, err := valid.Float32s()
	if err != nil {
		t.Fatalf("expected valid tensor, got error: %v", err)
	}
	if len(got) != 4 || got[3] != 4.0 {
		t.Fatalf("unexpected tensor slice: %v", got)
	}

	// Non-f32 dtype must be rejected.
	wrongDtype := &SharedTensor{
		pin:        1,
		ptr:        ptr,
		byteLength: 16,
		descriptor: &TensorRef{Dtype: "i32", Shape: []int64{4}, ByteStrides: []int64{4}},
	}
	if _, err := wrongDtype.Float32s(); err == nil {
		t.Fatal("expected error for non-f32 dtype")
	}

	// Non-contiguous stride must be rejected.
	strided := &SharedTensor{
		pin:        1,
		ptr:        ptr,
		byteLength: 16,
		descriptor: &TensorRef{Dtype: "f32", Shape: []int64{2, 2}, ByteStrides: []int64{16, 4}},
	}
	if _, err := strided.Float32s(); err == nil {
		t.Fatal("expected error for non-contiguous strides")
	}

	// Out-of-bounds element count relative to byteLength must be rejected.
	shortBuf := &SharedTensor{
		pin:        1,
		ptr:        ptr,
		byteLength: 8,
		descriptor: &TensorRef{Dtype: "f32", Shape: []int64{4}, ByteStrides: []int64{4}},
	}
	if _, err := shortBuf.Float32s(); err == nil {
		t.Fatal("expected error for short backing buffer")
	}

	// Closed tensor returns ErrShmClosed.
	closed := &SharedTensor{}
	if _, err := closed.Float32s(); err != ErrShmClosed {
		t.Fatalf("expected ErrShmClosed, got %v", err)
	}
}

// TestHostFIFOOrderingAcrossTxAndCommands verifies TxBegin, mutation, and TxCommit execute in arrival order.
func TestHostFIFOOrderingAcrossTxAndCommands(t *testing.T) {
	tx := &recordingTx{}
	h := newFakeHost(func(_ *RequestContext, method string, _ []byte) ([]byte, error) {
		tx.mu.Lock()
		tx.log = append(tx.log, "cmd:"+method)
		tx.mu.Unlock()
		return []byte("null"), nil
	}, tx)

	h.wg.Add(1)
	go h.cmdLoop()

	// Dispatch begin, two commands, and commit using nativeEvent structs directly.
	beginEv := nativeEvent{kind: EventTxBegin, reqID: 1, txID: 7, textUTF8: &([]byte("edit\x00")[0])}
	cmd1Ev := nativeEvent{kind: EventRequest, reqID: 2, txID: 7, isQuery: 0, textUTF8: &([]byte("a.b\x00")[0])}
	cmd2Ev := nativeEvent{kind: EventRequest, reqID: 3, txID: 7, isQuery: 1, textUTF8: &([]byte("a.q\x00")[0])}
	commitEv := nativeEvent{kind: EventTxCommit, reqID: 4, txID: 7}
	h.handleEvent(&beginEv)
	h.handleEvent(&cmd1Ev)
	h.handleEvent(&cmd2Ev)
	h.handleEvent(&commitEv)

	h.closeCmdQueue()
	h.wg.Wait()

	want := []string{"begin:edit", "cmd:a.b", "cmd:a.q", "commit"}
	if !reflect.DeepEqual(tx.log, want) {
		t.Fatalf("unexpected execution order: got %v, want %v", tx.log, want)
	}
}

// TestHostPanicRecovery verifies panics inside request and transaction handlers do not crash the process.
func TestHostPanicRecovery(t *testing.T) {
	h := newFakeHost(func(_ *RequestContext, _ string, _ []byte) ([]byte, error) {
		panic("boom-dispatch")
	}, nil)

	h.wg.Add(1)
	go h.cmdLoop()

	reqEv := nativeEvent{kind: EventRequest, reqID: 10, isQuery: 0, textUTF8: &([]byte("bad.op\x00")[0])}
	h.handleEvent(&reqEv)
	h.enqueueCmd(func() {
		h.handleTx(11, func() error { panic("boom-tx") })
	})

	h.closeCmdQueue()
	h.wg.Wait()
}
