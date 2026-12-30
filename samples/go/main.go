package main

import (
	"encoding/binary"
	"fmt"
	"math"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"

	vivarium "github.com/YUKIKEDA/Vivarium/bindings/go"
)

// Note represents a single note entity exposed from Go.
type Note struct {
	// ID is the unique integer identifier assigned by the host.
	ID int32 `json:"id"`
	// Text is the note body text.
	Text string `json:"text"`
}

// StudioError marks tagged union domain errors for note validation.
type StudioError interface {
	// isStudioError seals the union interface to this package.
	isStudioError()
}

// InvalidText indicates blank or whitespace-only note text.
type InvalidText struct {
	// Reason describes the validation failure.
	Reason string `json:"reason"`
}

// isStudioError implements StudioError.
func (InvalidText) isStudioError() {}

// sampleHandler holds note state and implements TransactionHandler.
type sampleHandler struct {
	// mu protects nextID, notes, and snapshot across concurrent RPC goroutines.
	mu sync.Mutex
	// nextID monotonically assigns identifiers to newly created notes.
	nextID int32
	// notes stores the committed and in-flight note records in insertion order.
	notes []Note
	// snapshot holds the pre-transaction state for rollback during an active transaction.
	snapshot *struct {
		// nextID captures the note ID counter before Begin.
		nextID int32
		// notes captures a shallow copy of the notes slice before Begin.
		notes []Note
	}
}

// Begin snapshots nextID and notes so Rollback can restore the pre-transaction state.
func (h *sampleHandler) Begin(_ uint64, _ string) error {
	h.mu.Lock()
	defer h.mu.Unlock()
	cp := make([]Note, len(h.notes))
	copy(cp, h.notes)
	h.snapshot = &struct {
		// nextID captures the note ID counter before Begin.
		nextID int32
		// notes captures a shallow copy of the notes slice before Begin.
		notes []Note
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

// main exports the Python SDK from the Go-native contract, runs plugins/demo.py, and exits.
func main() {
	handler := &sampleHandler{}
	contract := vivarium.NewContract("studio")
	vivarium.RegisterUnion[StudioError](contract, "StudioError", vivarium.Variant[InvalidText]("InvalidText"))
	vivarium.RegisterEvent[Note](contract, "note.added", "Fired when a note is added.")

	contract.Command("note.add", func(ctx *vivarium.RequestContext, text string) (Note, error) {
		if strings.TrimSpace(text) == "" {
			return Note{}, contract.Fault(InvalidText{Reason: "text must not be empty"}, "invalid text")
		}
		handler.mu.Lock()
		handler.nextID++
		note := Note{ID: handler.nextID, Text: text}
		handler.notes = append(handler.notes, note)
		handler.mu.Unlock()
		// Publish outside the state mutex so slow event broadcasts cannot block other handlers.
		_ = contract.PublishEvent(ctx.Host, "note.added", note)
		return note, nil
	}, vivarium.Arg("text"), vivarium.WithThrows[StudioError]())

	contract.Query("note.list", func(_ *vivarium.RequestContext) []Note {
		handler.mu.Lock()
		defer handler.mu.Unlock()
		out := make([]Note, len(handler.notes))
		copy(out, handler.notes)
		return out
	})

	contract.Command("tensor.alloc_f32", func(ctx *vivarium.RequestContext, count int64, fill float32) (vivarium.TensorRef, error) {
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
	}, vivarium.Arg("count"), vivarium.Arg("fill"))

	contract.Query("tensor.sum_f32", func(ctx *vivarium.RequestContext, tensor vivarium.TensorRef) (float64, error) {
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
	}, vivarium.Arg("tensor"))

	sdkDir, err := os.MkdirTemp("", "vivarium_go_sdk_*")
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	defer os.RemoveAll(sdkDir)
	if err := contract.ExportPythonSDK(sdkDir); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}

	host, err := contract.NewHost(&vivarium.HostOptions{WindowTitle: "Vivarium Go Sample"}, handler)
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
	cmd := exec.Command(py, script)
	cmd.Stdout = os.Stdout
	cmd.Stderr = os.Stderr
	// Pass IPC endpoint, auth token, and exported Python SDK location to the child plugin.
	cmd.Env = append(os.Environ(),
		fmt.Sprintf("STUDIO_PIPE=%s", ep),
		fmt.Sprintf("STUDIO_TOKEN=%s", tok),
		fmt.Sprintf("PYTHONPATH=%s", sdkDir),
	)
	err = cmd.Run()
	host.Stop()
	if err != nil {
		os.Exit(1)
	}
}
