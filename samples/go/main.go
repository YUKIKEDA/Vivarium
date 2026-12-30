package main

import (
	"encoding/binary"
	"encoding/json"
	"fmt"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"

	vivarium "github.com/YUKIKEDA/Vivarium/bindings/go"
	gen "github.com/YUKIKEDA/Vivarium/samples/go/generated"
)

// sampleHandler implements the generated Studio contract and TransactionHandler
// over an in-memory list of notes protected by a mutex.
type sampleHandler struct {
	// mu protects nextID, notes, and snapshot across concurrent RPC goroutines.
	mu sync.Mutex
	// nextID monotonically assigns identifiers to newly created notes.
	nextID int32
	// notes stores the committed and in-flight note records in insertion order.
	notes []gen.Note
	// snapshot holds the pre-transaction state for rollback during an active transaction.
	snapshot *struct {
		// nextID captures the note ID counter before Begin.
		nextID int32
		// notes captures a shallow copy of the notes slice before Begin.
		notes []gen.Note
	}
}

// NoteAdd validates and appends a new note, then broadcasts EventNoteAdded to clients.
func (h *sampleHandler) NoteAdd(ctx *vivarium.RequestContext, text string) (gen.Note, error) {
	if strings.TrimSpace(text) == "" {
		return gen.Note{}, gen.NewStudioErrorError("invalid text", gen.StudioErrorInvalidText{Reason: "text must not be empty"})
	}
	h.mu.Lock()
	h.nextID++
	note := gen.Note{Id: h.nextID, Text: text}
	h.notes = append(h.notes, note)
	h.mu.Unlock()
	// Publish outside the state mutex so slow event broadcasts cannot block other handlers.
	if b, err := json.Marshal(note); err == nil {
		_ = ctx.Host.PublishEventJSON(gen.EventNoteAdded, b)
	}
	return note, nil
}

// NoteList returns a snapshot copy of all current notes.
func (h *sampleHandler) NoteList(_ *vivarium.RequestContext) ([]gen.Note, error) {
	h.mu.Lock()
	defer h.mu.Unlock()
	out := make([]gen.Note, len(h.notes))
	copy(out, h.notes)
	return out, nil
}

// TensorAllocF32 allocates a shared-memory float32 tensor and fills every element with fill.
func (h *sampleHandler) TensorAllocF32(ctx *vivarium.RequestContext, count int64, fill float32) (vivarium.TensorRef, error) {
	t, err := ctx.AllocTensor("f32", []int64{count}, false)
	if err != nil {
		return vivarium.TensorRef{}, err
	}
	defer t.Close()
	buf := t.Bytes()
	// Encode IEEE-754 little-endian bit patterns to match the DLPack wire layout.
	bits := math.Float32bits(fill)
	for i := 0; i+4 <= len(buf); i += 4 {
		binary.LittleEndian.PutUint32(buf[i:i+4], bits)
	}
	return *t.Descriptor(), nil
}

// TensorSumF32 pins the referenced shared-memory tensor and returns the float64 sum of its elements.
func (h *sampleHandler) TensorSumF32(ctx *vivarium.RequestContext, tensor vivarium.TensorRef) (float64, error) {
	pin, err := ctx.PinLease(tensor.Blob.LeaseID)
	if err != nil {
		return 0, err
	}
	defer pin.Close()
	buf := pin.Bytes()
	// Validate offset_bytes and byte_length overflow-safely against the pinned mapping.
	offset := tensor.Blob.OffsetBytes
	length := tensor.Blob.ByteLength
	if offset < 0 || length < 0 || offset > int64(len(buf))-length || length%4 != 0 {
		return 0, vivarium.NewRpcError(vivarium.ErrSharedMemoryError, "tensor ref offset_bytes/byte_length exceeds pinned lease bounds")
	}
	slice := buf[int(offset) : int(offset+length)]
	var sum float64
	for i := 0; i+4 <= len(slice); i += 4 {
		sum += float64(math.Float32frombits(binary.LittleEndian.Uint32(slice[i : i+4])))
	}
	return sum, nil
}

// Begin snapshots nextID and notes so Rollback can restore the pre-transaction state.
func (h *sampleHandler) Begin(_ uint64, _ string) error {
	h.mu.Lock()
	defer h.mu.Unlock()
	cp := make([]gen.Note, len(h.notes))
	copy(cp, h.notes)
	h.snapshot = &struct {
		// nextID captures the note ID counter before Begin.
		nextID int32
		// notes captures a shallow copy of the notes slice before Begin.
		notes []gen.Note
	}{nextID: h.nextID, notes: cp}
	return nil
}

// Commit finalizes the active transaction by discarding its rollback snapshot.
func (h *sampleHandler) Commit(_ uint64) error {
	h.mu.Lock()
	defer h.mu.Unlock()
	h.snapshot = nil
	return nil
}

// Rollback restores nextID and notes from the snapshot captured in Begin, if any.
func (h *sampleHandler) Rollback(_ uint64) error {
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.snapshot != nil {
		h.nextID = h.snapshot.nextID
		h.notes = h.snapshot.notes
		h.snapshot = nil
	}
	return nil
}

// main starts the sample Go host, runs plugins/demo.py with endpoint credentials injected
// via environment variables, and exits with the script's outcome.
func main() {
	handler := &sampleHandler{}
	host, err := vivarium.NewHost(
		gen.SchemaJSON,
		func(ctx *vivarium.RequestContext, method string, payload []byte) ([]byte, error) {
			return gen.Dispatch(handler, ctx, method, payload)
		},
		&vivarium.HostOptions{WindowTitle: "Vivarium Go Sample"},
		handler,
	)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	defer host.Close()
	if err := host.Start(); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	ep, _ := host.Endpoint()
	tok, _ := host.AuthToken()
	py := os.Getenv("PYTHON")
	if py == "" {
		py = "python"
	}
	script := filepath.Join("..", "plugins", "demo.py")
	sdk, _ := filepath.Abs(filepath.Join("..", "generated", "python"))
	cmd := exec.Command(py, script)
	cmd.Stdout = os.Stdout
	cmd.Stderr = os.Stderr
	// Pass IPC endpoint, auth token, and generated Python SDK location to the child plugin.
	cmd.Env = append(os.Environ(),
		fmt.Sprintf("%s_PIPE=%s", gen.EnvPrefix, ep),
		fmt.Sprintf("%s_TOKEN=%s", gen.EnvPrefix, tok),
		fmt.Sprintf("PYTHONPATH=%s", sdk),
	)
	err = cmd.Run()
	host.Stop()
	if err != nil {
		os.Exit(1)
	}
}
