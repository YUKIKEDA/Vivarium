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

	vivarium "github.com/YUKIKEDA/Vivarium/bindings/go"
	gen "github.com/YUKIKEDA/Vivarium/tests/e2e/hosts/go_host/generated"
)

// sceneSnapshot captures sceneState before a transaction so Rollback can restore it.
type sceneSnapshot struct {
	// nextID records the entity ID counter at transaction begin.
	nextID int32
	// entities holds a copy of the entity slice at transaction begin.
	entities []gen.SceneEntity
}

// sceneState holds the mutable in-memory scene entities and implements TransactionHandler.
type sceneState struct {
	// mu serializes reads, mutations, and transaction snapshot transitions.
	mu sync.Mutex
	// nextID monotonically assigns IDs to newly created entities.
	nextID int32
	// entities stores the current scene entities.
	entities []gen.SceneEntity
	// snapshot stores the active transaction's rollback checkpoint, or nil outside a transaction.
	snapshot *sceneSnapshot
}

// create validates name, appends a new SceneEntity, and returns both the entity and
// its serialized EntityCreated event payload.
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

// move offsets the entity with the given id by (dx, dy), or returns SceneErrorNotFound.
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

// list returns a copied slice of all current scene entities.
func (s *sceneState) list() []gen.SceneEntity {
	s.mu.Lock()
	defer s.mu.Unlock()
	out := make([]gen.SceneEntity, len(s.entities))
	copy(out, s.entities)
	return out
}

// Begin checkpoints nextID and entities for potential rollback.
func (s *sceneState) Begin(_ uint64, _ string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	cp := make([]gen.SceneEntity, len(s.entities))
	copy(cp, s.entities)
	s.snapshot = &sceneSnapshot{nextID: s.nextID, entities: cp}
	return nil
}

// Commit finalizes the active transaction by clearing its snapshot.
func (s *sceneState) Commit(_ uint64) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.snapshot = nil
	return nil
}

// Rollback restores nextID and entities from the saved snapshot, if present.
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

// e2eHandler implements the generated E2E app RPC contract against sceneState.
type e2eHandler struct {
	// state holds the shared scene entities and transaction checkpoint.
	state *sceneState
}

// SceneCreateEntity creates a scene entity and broadcasts EventSceneEntityCreated.
func (h *e2eHandler) SceneCreateEntity(ctx *vivarium.RequestContext, name string, x, y float64, kind gen.EntityKind, from string) (gen.SceneEntity, error) {
	ent, evJSON, err := h.state.create(name, x, y, kind, from)
	if err != nil {
		return gen.SceneEntity{}, err
	}
	// state.create already released the mutex before we publish the event.
	_ = ctx.Host.PublishEventJSON(gen.EventSceneEntityCreated, evJSON)
	return ent, nil
}

// SceneMoveEntity translates an existing entity by (dx, dy).
func (h *e2eHandler) SceneMoveEntity(_ *vivarium.RequestContext, id int32, dx, dy float64) (gen.SceneEntity, error) {
	return h.state.move(id, dx, dy)
}

// SceneListEntities returns all currently stored scene entities.
func (h *e2eHandler) SceneListEntities(_ *vivarium.RequestContext) ([]gen.SceneEntity, error) {
	return h.state.list(), nil
}

// SceneSlowTask runs steps timed waits, reporting progress after each step and
// aborting promptly when ctx is cancelled.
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
		// Use an explicit timer stopped on cancellation to avoid leaking timers in the loop.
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

// SceneEchoBytes echoes raw binary bytes unchanged to verify Base64 wire encoding.
func (h *e2eHandler) SceneEchoBytes(_ *vivarium.RequestContext, data []byte) ([]byte, error) {
	return data, nil
}

// SceneEchoPacket appends a tag identifying the active ShapeSpec union variant to packet.Label.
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

// SceneCheckQuota verifies exact 64-bit integer precision across the JSON boundary
// by comparing requested against (1 << 53) + 1.
func (h *e2eHandler) SceneCheckQuota(_ *vivarium.RequestContext, requested int64, tags []string) (int64, error) {
	// Exceeds IEEE-754 double's exact integer range (2^53) to catch float64 truncation bugs.
	const limit int64 = 9007199254740993 // (1 << 53) + 1
	if requested > limit {
		return 0, gen.NewQuotaErrorError("domain error", gen.QuotaError{
			Limit:     limit,
			Requested: requested,
		})
	}
	return requested + int64(len(tags)), nil
}

// ShmAllocMatrix allocates a writable rows x cols float32 shared tensor filled with fillValue.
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

// ShmAllocReadonlyMatrix allocates a client read-only rows x cols float32 shared tensor filled with fillValue.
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

// ShmSumTensor pins tensor's shared-memory lease, validates offset/length bounds, and sums its float32 elements.
func (h *e2eHandler) ShmSumTensor(ctx *vivarium.RequestContext, tensor vivarium.TensorRef) (float64, error) {
	blob, err := ctx.PinLease(tensor.Blob.LeaseID)
	if err != nil {
		return 0, err
	}
	defer blob.Close()
	buf := blob.Bytes()
	// Guard overflow-safely against forged or stale wire descriptors exceeding the pinned mapping.
	offset := tensor.Blob.OffsetBytes
	length := tensor.Blob.ByteLength
	if offset < 0 || length < 0 || offset > int64(len(buf))-length || length%4 != 0 {
		return 0, vivarium.NewRpcError(vivarium.ErrSharedMemoryError, "tensor ref exceeds pinned lease bounds")
	}
	slice := buf[int(offset) : int(offset+length)]
	var sum float64
	for i := 0; i+4 <= len(slice); i += 4 {
		sum += float64(math.Float32frombits(binary.LittleEndian.Uint32(slice[i : i+4])))
	}
	return sum, nil
}

// ShmAllocTextBlob allocates a session-owned shared-memory blob containing UTF-8 text.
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

// ShmAllocHostOwnedBlob allocates a host-owned blob (ownerSessionID = 0) that outlives client sessions.
func (h *e2eHandler) ShmAllocHostOwnedBlob(ctx *vivarium.RequestContext, text string) (vivarium.BlobRef, error) {
	data := []byte(text)
	// Passing ownerSessionID=0 ties lifetime to the host instead of the calling session.
	blob, err := ctx.Host.AllocBlob(len(data), false, 0)
	if err != nil {
		return vivarium.BlobRef{}, err
	}
	defer blob.Close()
	copy(blob.Bytes(), data)
	return *blob.Descriptor(), nil
}

// ShmReadTextBlob pins blob's lease, validates offset/length bounds, and returns its UTF-8 text contents.
func (h *e2eHandler) ShmReadTextBlob(ctx *vivarium.RequestContext, blob vivarium.BlobRef) (string, error) {
	pinned, err := ctx.PinLease(blob.LeaseID)
	if err != nil {
		return "", err
	}
	defer pinned.Close()
	buf := pinned.Bytes()
	// Guard overflow-safely against forged or stale wire descriptors exceeding the pinned mapping.
	offset := blob.OffsetBytes
	length := blob.ByteLength
	if offset < 0 || length < 0 || offset > int64(len(buf))-length {
		return "", vivarium.NewRpcError(vivarium.ErrSharedMemoryError, "blob ref exceeds pinned lease bounds")
	}
	return string(buf[int(offset) : int(offset+length)]), nil
}

// main either emits the generated Python SDK (--emit-sdk <dir>) or starts the E2E host,
// prints its JSON handshake descriptor on stdout, and runs until stdin receives a newline or EOF.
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
	// Flush endpoint and auth token as a single JSON line so the E2E runner can connect immediately.
	ep, _ := host.Endpoint()
	tok, _ := host.AuthToken()
	out, _ := json.Marshal(map[string]string{"endpoint": ep, "token": tok})
	fmt.Println(string(out))
	_ = os.Stdout.Sync()

	// Block until the test harness sends a newline or closes stdin to initiate graceful shutdown.
	_, _ = bufio.NewReader(os.Stdin).ReadString('\n')
	host.Stop()
}
