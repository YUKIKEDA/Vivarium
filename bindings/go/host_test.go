package vivarium

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"reflect"
	"strings"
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

// TestHostKillScriptNotFoundIsNoOp verifies KillScript treats an already-exited script as nil
// while still surfacing unexpected native errors.
func TestHostKillScriptNotFoundIsNoOp(t *testing.T) {
	status := StatusNotFound
	h := &Host{
		handle: 1,
		api: &ffiAPI{
			hostKillScript:   func(uintptr, uint64) int32 { return status },
			lastErrorMessage: func() *byte { return nil },
		},
	}
	if err := h.KillScript(42); err != nil {
		t.Fatalf("expected nil for StatusNotFound, got %v", err)
	}
	// Non-NotFound status codes must still propagate as *NativeError.
	status = StatusInvalidArg
	err := h.KillScript(42)
	var nativeErr *NativeError
	if !errors.As(err, &nativeErr) || nativeErr.Status != StatusInvalidArg {
		t.Fatalf("expected NativeError(StatusInvalidArg), got %v", err)
	}
}

// testKind is a sample enum exercised by TestContractSchemaAndDispatch.
type testKind int32

const (
	// testKindA is the first enum discriminant.
	testKindA testKind = 0
	// testKindB is the second enum discriminant.
	testKindB testKind = 1
)

// testPacket exercises JSON names, Base64 bytes, empty-list defaults, and optional int defaults.
type testPacket struct {
	// Label defaults to "pkt" when omitted.
	Label string `json:"label" vivarium:"default=pkt"`
	// Payload carries raw binary data encoded as Base64 on the wire.
	Payload []byte `json:"payload"`
	// Chunks defaults to an empty list when omitted.
	Chunks [][]byte `json:"chunks" vivarium:"default=[]"`
	// TagNum defaults to 42 when omitted, yet preserves explicit null.
	TagNum *int32 `json:"tag_num" vivarium:"default=42"`
	// Big preserves exact int64 precision beyond 2^53.
	Big int64 `json:"big" vivarium:"default=9007199254740993"`
}

// testUnion marks sample tagged union variants.
type testUnion interface {
	// isTestUnion seals the union interface to this package.
	isTestUnion()
}

// testUnionBox carries a defaulted note field.
type testUnionBox struct {
	// Note defaults to "box" when omitted.
	Note string `json:"note" vivarium:"default=box"`
}

// isTestUnion implements testUnion.
func (testUnionBox) isTestUnion() {}

// testUnionEmpty represents a fieldless union variant.
type testUnionEmpty struct{}

// isTestUnion implements testUnion.
func (testUnionEmpty) isTestUnion() {}

// TestContractSchemaAndDispatch verifies Go-native contract schema generation, lossless int64
// decoding, Base64 bytes, struct/union defaults, and -32602 error mapping.
func TestContractSchemaAndDispatch(t *testing.T) {
	c := NewContract("go_contract_demo")
	RegisterEnum(c, "TestKind", EnumMember[testKind]{Name: "A", Value: testKindA}, EnumMember[testKind]{Name: "B", Value: testKindB})
	RegisterUnion[testUnion](c, "TestUnion", Variant[testUnionBox]("Box"), Variant[testUnionEmpty]("Empty"))
	c.Query("ops.echo", func(_ *RequestContext, pkt testPacket, shape testUnion, kind testKind) (testPacket, error) {
		if b, ok := shape.(testUnionBox); ok {
			pkt.Label = pkt.Label + ":" + b.Note
		}
		if kind == testKindB {
			pkt.Label += ":B"
		}
		return pkt, nil
	}, Arg("pkt"), Arg("shape"), ArgDefault("kind", testKindB))

	schemaJSON, err := c.SchemaJSON()
	if err != nil {
		t.Fatalf("SchemaJSON failed: %v", err)
	}
	if !strings.Contains(schemaJSON, `"envPrefix":"GO_CONTRACT_DEMO"`) ||
		!strings.Contains(schemaJSON, `"appFolder":"GoContractDemo"`) ||
		!strings.Contains(schemaJSON, `"empty_list"`) {
		t.Fatalf("unexpected schema JSON: %s", schemaJSON)
	}

	out, err := c.Dispatch(nil, "ops.echo", []byte(`{"pkt":{"payload":"AAEC"},"shape":{"kind":"Box"},"kind":null}`))
	if err != nil {
		t.Fatalf("Dispatch failed: %v", err)
	}
	var got map[string]any
	dec := json.NewDecoder(bytes.NewReader(out))
	dec.UseNumber()
	if err := dec.Decode(&got); err != nil {
		t.Fatalf("decode reply failed: %v", err)
	}
	if got["label"] != "pkt:box:B" || got["payload"] != "AAEC" || got["big"].(json.Number).String() != "9007199254740993" {
		t.Fatalf("unexpected decoded reply: %#v", got)
	}

	// Non-object params must return ErrInvalidParams (-32602).
	_, err = c.Dispatch(nil, "ops.echo", []byte(`[1,2]`))
	var rpcErr *RpcError
	if !errors.As(err, &rpcErr) || rpcErr.Code != ErrInvalidParams {
		t.Fatalf("expected ErrInvalidParams for array params, got %v", err)
	}

	// Fault on a concrete union variant struct must include its "kind" discriminator.
	fault := c.Fault(testUnionBox{Note: "err"}, "domain error")
	var faultData map[string]any
	if err := json.Unmarshal(fault.DataJSON, &faultData); err != nil {
		t.Fatalf("decode fault data failed: %v", err)
	}
	if faultData["kind"] != "Box" || faultData["note"] != "err" {
		t.Fatalf("expected fault kind=Box note=err, got %#v", faultData)
	}

	// Typed generic Fault[testUnion] also emits "kind" unconditionally.
	typedFault := Fault[testUnion](c, testUnionBox{Note: "typed"}, "domain error")
	var typedData map[string]any
	if err := json.Unmarshal(typedFault.DataJSON, &typedData); err != nil {
		t.Fatalf("decode typed fault data failed: %v", err)
	}
	if typedData["kind"] != "Box" || typedData["note"] != "typed" {
		t.Fatalf("expected typed fault kind=Box note=typed, got %#v", typedData)
	}
}

// TestContractUnionStructIsolationAndDuplicateEvent verifies union variants never pollute standalone
// structs, ambiguous c.Fault calls are rejected, and duplicate event topics fail schema serialization.
func TestContractUnionStructIsolationAndDuplicateEvent(t *testing.T) {
	// Case 1: RegisterUnion BEFORE using testUnionBox as a standalone struct return value.
	c1 := NewContract("union_then_struct")
	RegisterUnion[testUnion](c1, "TestUnion", Variant[testUnionBox]("Box"), Variant[testUnionEmpty]("Empty"))
	c1.Query("box.get", func(_ *RequestContext, in testUnionBox) testUnionBox { return in }, Arg("in"))
	schema1, err := c1.SchemaJSON()
	if err != nil {
		t.Fatalf("SchemaJSON failed: %v", err)
	}
	if !strings.Contains(schema1, `"structs":[{"name":"testUnionBox"`) {
		t.Fatalf("expected standalone struct testUnionBox in schema JSON: %s", schema1)
	}
	raw1, err := c1.Dispatch(nil, "box.get", []byte(`{"in":{"note":"plain"}}`))
	if err != nil {
		t.Fatalf("Dispatch box.get failed: %v", err)
	}
	var obj1 map[string]any
	if err := json.Unmarshal(raw1, &obj1); err != nil {
		t.Fatalf("unmarshal box.get reply failed: %v", err)
	}
	if _, hasKind := obj1["kind"]; hasKind {
		t.Fatalf("standalone struct must not contain injected 'kind' field: %#v", obj1)
	}
	// Shared struct/union variant must be rejected by untyped c.Fault, yet succeed with Fault[E].
	if amb := c1.Fault(testUnionBox{Note: "x"}, "err"); amb.Code != ErrInternalError {
		t.Fatalf("expected ErrInternalError for ambiguous c.Fault, got %+v", amb)
	}
	if sf := Fault(c1, testUnionBox{Note: "s"}, "err"); sf.Code != ErrValidationError || strings.Contains(string(sf.DataJSON), `"kind"`) {
		t.Fatalf("expected standalone struct fault without kind, got code=%d data=%s", sf.Code, sf.DataJSON)
	}
	if uf := Fault[testUnion](c1, testUnionBox{Note: "u"}, "err"); uf.Code != ErrValidationError || !strings.Contains(string(uf.DataJSON), `"kind":"Box"`) {
		t.Fatalf("expected union fault with kind=Box, got code=%d data=%s", uf.Code, uf.DataJSON)
	}

	// Case 2: Standalone struct registered BEFORE RegisterUnion must still stay clean.
	c2 := NewContract("struct_then_union")
	c2.Query("box.get", func(_ *RequestContext, in testUnionBox) testUnionBox { return in }, Arg("in"))
	RegisterUnion[testUnion](c2, "TestUnion", Variant[testUnionBox]("Box"), Variant[testUnionEmpty]("Empty"))
	raw2, err := c2.Dispatch(nil, "box.get", []byte(`{"in":{"note":"clean"}}`))
	if err != nil {
		t.Fatalf("Dispatch box.get failed: %v", err)
	}
	if strings.Contains(string(raw2), `"kind"`) {
		t.Fatalf("standalone struct gained 'kind' after RegisterUnion: %s", raw2)
	}

	// Case 3: Duplicate event topic registration must fail SchemaJSON().
	c3 := NewContract("dup_event")
	RegisterEvent[testUnionBox](c3, "box.changed", "first")
	RegisterEvent[testUnionBox](c3, "box.changed", "second")
	if _, err := c3.SchemaJSON(); err == nil || !strings.Contains(err.Error(), "duplicate event topic") {
		t.Fatalf("expected duplicate event topic error, got %v", err)
	}
}

// TestConcurrencySafetyOptionsAndParity verifies LockOSThread TLS error capture,
// negative AllocBlob rejection, embedded NUL checks, RunScript after Stop, and ABI helpers.
func TestConcurrencySafetyOptionsAndParity(t *testing.T) {
	if _, err := cStringChecked("bad\x00input", "test"); err == nil {
		t.Fatal("expected embedded NUL byte rejection")
	}
	if sanitized := string(cStringSanitized("a\x00b")); sanitized != "a b\x00" {
		t.Fatalf("unexpected sanitized C string: %q", sanitized)
	}

	c := NewContract("go_parity_test")
	schema, err := c.SchemaJSON()
	if err != nil {
		t.Fatalf("SchemaJSON failed: %v", err)
	}

	closedCh := make(chan uint64, 1)
	h, err := NewHost(schema, func(_ *RequestContext, _ string, _ []byte) ([]byte, error) {
		return []byte("null"), nil
	}, &HostOptions{
		DisableHandshakeTimeout: true,
		MaxFrameBytes:           1 << 20,
		MaxConcurrentSessions:   4,
		OnSessionClosed: func(sid uint64) {
			closedCh <- sid
		},
	}, nil)
	if err != nil {
		t.Skipf("native library unavailable in standalone test run: %v", err)
	}
	defer h.Close()

	if _, err := h.AllocBlob(-1, false, 0); err == nil {
		t.Fatal("expected negative byteLength rejection")
	}
	if err := h.Start(); err != nil {
		t.Fatalf("Start failed: %v", err)
	}
	instID, err := h.InstanceID()
	if err != nil || instID == "" {
		t.Fatalf("expected non-empty InstanceID, got %q err=%v", instID, err)
	}
	if _, err := h.SessionFilePath(); err != nil {
		t.Fatalf("SessionFilePath failed: %v", err)
	}

	// Trigger concurrent FFI errors across 16 goroutines and confirm each receives its own message.
	var wg sync.WaitGroup
	errs := make([]error, 16)
	for i := 0; i < 16; i++ {
		wg.Add(1)
		go func(idx int) {
			defer wg.Done()
			_, errs[idx] = h.PinLease("missing-lease-id")
		}(i)
	}
	wg.Wait()
	for i, e := range errs {
		var ne *NativeError
		if !errors.As(e, &ne) || ne.Message == "" {
			t.Fatalf("goroutine %d expected populated NativeError, got %v", i, e)
		}
	}

	h.Stop()
	if _, err := h.RunScript(context.Background(), ScriptOptions{ScriptPath: "noop.py"}, nil); err == nil {
		t.Fatal("expected RunScript after Stop to return an error immediately")
	}
}

// TestGeneratedABILayout verifies Go C ABI struct sizes, field offsets, and status constants against abi.json.
func TestGeneratedABILayout(t *testing.T) {
	if err := verifyABILayout(); err != nil {
		t.Fatalf("ABI layout mismatch: %v", err)
	}
	if StatusUnauthorized != 3 || StatusNotFound != 4 {
		t.Fatalf("unexpected status constants: unauthorized=%d notFound=%d", StatusUnauthorized, StatusNotFound)
	}
}

// TestSharedTensorTypedViewsAndPanickingOnOutput verifies typed slice views and panic isolation in onOutput.
func TestSharedTensorTypedViewsAndPanickingOnOutput(t *testing.T) {
	i32Buf := []int32{10, 20}
	tI32 := &SharedTensor{
		pin: 1, ptr: unsafe.Pointer(&i32Buf[0]), byteLength: 8,
		descriptor: &TensorRef{Dtype: "i32", Shape: []int64{2}, ByteStrides: []int64{4}},
	}
	if got, err := tI32.Int32s(); err != nil || len(got) != 2 || got[1] != 20 {
		t.Fatalf("Int32s failed: got=%v err=%v", got, err)
	}

	f64Buf := []float64{1.25, 2.5}
	tF64 := &SharedTensor{
		pin: 1, ptr: unsafe.Pointer(&f64Buf[0]), byteLength: 16,
		descriptor: &TensorRef{Dtype: "f64", Shape: []int64{2}, ByteStrides: []int64{8}},
	}
	if got, err := tF64.Float64s(); err != nil || len(got) != 2 || got[0] != 1.25 {
		t.Fatalf("Float64s failed: got=%v err=%v", got, err)
	}

	f16Buf := []uint16{0x3C00, 0x4000}
	tF16 := &SharedTensor{
		pin: 1, ptr: unsafe.Pointer(&f16Buf[0]), byteLength: 4,
		descriptor: &TensorRef{Dtype: "f16", Shape: []int64{2}, ByteStrides: []int64{2}},
	}
	if got, err := tF16.Float16Bits(); err != nil || len(got) != 2 || got[0] != 0x3C00 {
		t.Fatalf("Float16Bits failed: got=%v err=%v", got, err)
	}

	boolBuf := []bool{true, false}
	tBool := &SharedTensor{
		pin: 1, ptr: unsafe.Pointer(&boolBuf[0]), byteLength: 2,
		descriptor: &TensorRef{Dtype: "bool", Shape: []int64{2}, ByteStrides: []int64{1}},
	}
	if got, err := tBool.Bools(); err != nil || len(got) != 2 || !got[0] || got[1] {
		t.Fatalf("Bools failed: got=%v err=%v", got, err)
	}

	// Panicking onOutput callback must be recovered inside handleEvent without crashing the pump.
	h := newFakeHost(nil, nil)
	panicked := false
	h.scriptWaiters[77] = &scriptWaiter{
		onOutput: func(string, bool) {
			panicked = true
			panic("boom-on-output")
		},
		done: make(chan ScriptResult, 1),
	}
	ev := nativeEvent{kind: EventScriptOutput, procID: 77, textUTF8: &([]byte("hi\x00")[0])}
	h.handleEvent(&ev)
	if !panicked {
		t.Fatal("expected onOutput callback to run and panic safely")
	}
}
