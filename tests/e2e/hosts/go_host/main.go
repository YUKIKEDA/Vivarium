package main

import (
	"bufio"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"math"
	"os"
	"strings"
	"sync"
	"time"

	vivarium "github.com/YUKIKEDA/vivarium/bindings/go"
	gen "github.com/YUKIKEDA/vivarium/tests/e2e/hosts/go_host/generated"
)

type sceneSnapshot struct {
	nextID   int32
	entities []gen.SceneEntity
}

type sceneState struct {
	mu       sync.Mutex
	nextID   int32
	entities []gen.SceneEntity
	snapshot *sceneSnapshot
}

func (s *sceneState) create(name string, x, y float64, kind gen.EntityKind, from string) (gen.SceneEntity, []byte, error) {
	if strings.TrimSpace(name) == "" {
		return gen.SceneEntity{}, nil, gen.NewSceneErrorError("domain error", gen.SceneErrorInvalidName{Reason: "name must not be empty"})
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	s.nextID++
	fromRaw, _ := json.Marshal(from)
	ent := gen.SceneEntity{
		Id:   s.nextID,
		Name: name,
		Kind: kind,
		Pos:  gen.Vec2{X: x, Y: y, Z: 0.0},
		Tags: []string{"created"},
		Meta: map[string]json.RawMessage{"from": fromRaw},
	}
	s.entities = append(s.entities, ent)
	evBytes, _ := json.Marshal(gen.EntityCreated{Entity: ent})
	return ent, evBytes, nil
}

func (s *sceneState) move(id int32, dx, dy float64) (gen.SceneEntity, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	for i := range s.entities {
		if s.entities[i].Id == id {
			s.entities[i].Pos.X += dx
			s.entities[i].Pos.Y += dy
			return s.entities[i], nil
		}
	}
	return gen.SceneEntity{}, gen.NewSceneErrorError("domain error", gen.SceneErrorNotFound{Id: id})
}

func (s *sceneState) list() []gen.SceneEntity {
	s.mu.Lock()
	defer s.mu.Unlock()
	out := make([]gen.SceneEntity, len(s.entities))
	copy(out, s.entities)
	return out
}

func (s *sceneState) Begin(_ uint64, _ string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	cp := make([]gen.SceneEntity, len(s.entities))
	copy(cp, s.entities)
	s.snapshot = &sceneSnapshot{nextID: s.nextID, entities: cp}
	return nil
}

func (s *sceneState) Commit(_ uint64) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.snapshot = nil
	return nil
}

func (s *sceneState) Rollback(_ uint64) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.snapshot != nil {
		s.nextID = s.snapshot.nextID
		s.entities = s.snapshot.entities
		s.snapshot = nil
	}
	return nil
}

type e2eHandler struct {
	state *sceneState
}

func (h *e2eHandler) SceneCreateEntity(ctx *vivarium.RequestContext, name string, x, y float64, kind gen.EntityKind, from string) (gen.SceneEntity, error) {
	ent, evJSON, err := h.state.create(name, x, y, kind, from)
	if err != nil {
		return gen.SceneEntity{}, err
	}
	_ = ctx.Host.PublishEventJSON(gen.EventSceneEntityCreated, evJSON)
	return ent, nil
}

func (h *e2eHandler) SceneMoveEntity(_ *vivarium.RequestContext, id int32, dx, dy float64) (gen.SceneEntity, error) {
	return h.state.move(id, dx, dy)
}

func (h *e2eHandler) SceneListEntities(_ *vivarium.RequestContext) ([]gen.SceneEntity, error) {
	return h.state.list(), nil
}

func (h *e2eHandler) SceneSlowTask(ctx *vivarium.RequestContext, steps, stepMs int32) (int32, error) {
	total := steps
	if total < 1 {
		total = 1
	}
	ms := stepMs
	if ms < 1 {
		ms = 1
	}
	for i := int32(0); i < total; i++ {
		timer := time.NewTimer(time.Duration(ms) * time.Millisecond)
		select {
		case <-ctx.Context().Done():
			timer.Stop()
			return 0, ctx.Context().Err()
		case <-timer.C:
		}
		_ = ctx.ReportProgress(float64(i+1)/float64(total), fmt.Sprintf("step %d", i+1))
	}
	return total, nil
}

func (h *e2eHandler) SceneEchoBytes(_ *vivarium.RequestContext, data []byte) ([]byte, error) {
	return data, nil
}

func (h *e2eHandler) SceneEchoPacket(_ *vivarium.RequestContext, packet gen.BinaryPacket, shape gen.ShapeSpec) (gen.BinaryPacket, error) {
	var tag string
	switch v := shape.Value.(type) {
	case gen.ShapeSpecCircle:
		tag = "circle"
	case gen.ShapeSpecBox:
		tag = "box:" + v.Note
	case gen.ShapeSpecEmpty:
		tag = "empty"
	default:
		tag = "unknown"
	}
	packet.Label = packet.Label + ":" + tag
	return packet, nil
}

func (h *e2eHandler) SceneCheckQuota(_ *vivarium.RequestContext, requested int64, tags []string) (int64, error) {
	const limit int64 = 9007199254740993 // (1 << 53) + 1
	if requested > limit {
		return 0, gen.NewQuotaErrorError("domain error", gen.QuotaError{
			Limit:     limit,
			Requested: requested,
		})
	}
	return requested + int64(len(tags)), nil
}

func (h *e2eHandler) ShmAllocMatrix(ctx *vivarium.RequestContext, rows, cols int64, fillValue float32) (vivarium.TensorRef, error) {
	tensor, err := ctx.AllocTensor("f32", []int64{rows, cols}, false)
	if err != nil {
		return vivarium.TensorRef{}, err
	}
	defer tensor.Close()
	buf := tensor.Bytes()
	bits := math.Float32bits(fillValue)
	for i := 0; i+4 <= len(buf); i += 4 {
		binary.LittleEndian.PutUint32(buf[i:i+4], bits)
	}
	return *tensor.Descriptor(), nil
}

func (h *e2eHandler) ShmAllocReadonlyMatrix(ctx *vivarium.RequestContext, rows, cols int64, fillValue float32) (vivarium.TensorRef, error) {
	tensor, err := ctx.AllocTensor("f32", []int64{rows, cols}, true)
	if err != nil {
		return vivarium.TensorRef{}, err
	}
	defer tensor.Close()
	buf := tensor.Bytes()
	bits := math.Float32bits(fillValue)
	for i := 0; i+4 <= len(buf); i += 4 {
		binary.LittleEndian.PutUint32(buf[i:i+4], bits)
	}
	return *tensor.Descriptor(), nil
}

func (h *e2eHandler) ShmSumTensor(ctx *vivarium.RequestContext, tensor vivarium.TensorRef) (float64, error) {
	blob, err := ctx.PinLease(tensor.Blob.LeaseID)
	if err != nil {
		return 0, err
	}
	defer blob.Close()
	buf := blob.Bytes()
	if tensor.Blob.ByteLength < 0 || int(tensor.Blob.ByteLength) > len(buf) {
		return 0, vivarium.NewRpcError(vivarium.ErrSharedMemoryError, "tensor ref exceeds pinned lease bounds")
	}
	buf = buf[:int(tensor.Blob.ByteLength)]
	var sum float64
	for i := 0; i+4 <= len(buf); i += 4 {
		sum += float64(math.Float32frombits(binary.LittleEndian.Uint32(buf[i : i+4])))
	}
	return sum, nil
}

func (h *e2eHandler) ShmAllocTextBlob(ctx *vivarium.RequestContext, text string) (vivarium.BlobRef, error) {
	data := []byte(text)
	blob, err := ctx.AllocBlob(len(data), false)
	if err != nil {
		return vivarium.BlobRef{}, err
	}
	defer blob.Close()
	copy(blob.Bytes(), data)
	return *blob.Descriptor(), nil
}

func (h *e2eHandler) ShmAllocHostOwnedBlob(ctx *vivarium.RequestContext, text string) (vivarium.BlobRef, error) {
	data := []byte(text)
	blob, err := ctx.Host.AllocBlob(len(data), false, 0)
	if err != nil {
		return vivarium.BlobRef{}, err
	}
	defer blob.Close()
	copy(blob.Bytes(), data)
	return *blob.Descriptor(), nil
}

func (h *e2eHandler) ShmReadTextBlob(ctx *vivarium.RequestContext, blob vivarium.BlobRef) (string, error) {
	pinned, err := ctx.PinLease(blob.LeaseID)
	if err != nil {
		return "", err
	}
	defer pinned.Close()
	buf := pinned.Bytes()
	if blob.ByteLength < 0 || int(blob.ByteLength) > len(buf) {
		return "", vivarium.NewRpcError(vivarium.ErrSharedMemoryError, "blob ref exceeds pinned lease bounds")
	}
	return string(buf[:int(blob.ByteLength)]), nil
}

func main() {
	if len(os.Args) >= 3 && os.Args[1] == "--emit-sdk" {
		if err := gen.ExportPythonSdk(os.Args[2]); err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(1)
		}
		return
	}

	state := &sceneState{}
	handler := &e2eHandler{state: state}
	host, err := vivarium.NewHost(
		gen.SchemaJSON,
		func(ctx *vivarium.RequestContext, method string, payload []byte) ([]byte, error) {
			return gen.Dispatch(handler, ctx, method, payload)
		},
		&vivarium.HostOptions{WindowTitle: "E2E Go Host"},
		state,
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
	out, _ := json.Marshal(map[string]string{"endpoint": ep, "token": tok})
	fmt.Println(string(out))
	_ = os.Stdout.Sync()

	_, _ = bufio.NewReader(os.Stdin).ReadString('\n')
	host.Stop()
}
