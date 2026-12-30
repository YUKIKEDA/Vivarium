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

	vivarium "github.com/YUKIKEDA/vivarium/bindings/go"
	gen "github.com/YUKIKEDA/vivarium/samples/go/generated"
)

type sampleHandler struct {
	mu       sync.Mutex
	nextID   int32
	notes    []gen.Note
	snapshot *struct {
		nextID int32
		notes  []gen.Note
	}
}

func (h *sampleHandler) NoteAdd(ctx *vivarium.RequestContext, text string) (gen.Note, error) {
	if strings.TrimSpace(text) == "" {
		return gen.Note{}, gen.NewStudioErrorError("invalid text", gen.StudioErrorInvalidText{Reason: "text must not be empty"})
	}
	h.mu.Lock()
	h.nextID++
	note := gen.Note{Id: h.nextID, Text: text}
	h.notes = append(h.notes, note)
	h.mu.Unlock()
	if b, err := json.Marshal(note); err == nil {
		_ = ctx.Host.PublishEventJSON(gen.EventNoteAdded, b)
	}
	return note, nil
}

func (h *sampleHandler) NoteList(_ *vivarium.RequestContext) ([]gen.Note, error) {
	h.mu.Lock()
	defer h.mu.Unlock()
	out := make([]gen.Note, len(h.notes))
	copy(out, h.notes)
	return out, nil
}

func (h *sampleHandler) TensorAllocF32(ctx *vivarium.RequestContext, count int64, fill float32) (vivarium.TensorRef, error) {
	t, err := ctx.AllocTensor("f32", []int64{count}, false)
	if err != nil {
		return vivarium.TensorRef{}, err
	}
	defer t.Close()
	buf := t.Bytes()
	bits := math.Float32bits(fill)
	for i := 0; i+4 <= len(buf); i += 4 {
		binary.LittleEndian.PutUint32(buf[i:i+4], bits)
	}
	return *t.Descriptor(), nil
}

func (h *sampleHandler) TensorSumF32(ctx *vivarium.RequestContext, tensor vivarium.TensorRef) (float64, error) {
	pin, err := ctx.PinLease(tensor.Blob.LeaseID)
	if err != nil {
		return 0, err
	}
	defer pin.Close()
	buf := pin.Bytes()
	var sum float64
	for i := 0; i+4 <= len(buf); i += 4 {
		sum += float64(math.Float32frombits(binary.LittleEndian.Uint32(buf[i : i+4])))
	}
	return sum, nil
}

func (h *sampleHandler) Begin(_ uint64, _ string) error {
	h.mu.Lock()
	defer h.mu.Unlock()
	cp := make([]gen.Note, len(h.notes))
	copy(cp, h.notes)
	h.snapshot = &struct {
		nextID int32
		notes  []gen.Note
	}{nextID: h.nextID, notes: cp}
	return nil
}

func (h *sampleHandler) Commit(_ uint64) error {
	h.mu.Lock()
	defer h.mu.Unlock()
	h.snapshot = nil
	return nil
}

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
