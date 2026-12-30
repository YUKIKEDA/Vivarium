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
)

// EntityKind classifies scene entities.
type EntityKind int32

const (
	// EntityKindMesh identifies mesh geometry.
	EntityKindMesh EntityKind = 0
	// EntityKindSensor identifies a sensor node.
	EntityKindSensor EntityKind = 1
)

// Vec2 represents a 2D point with a defaulted Z coordinate.
type Vec2 struct {
	// X is the horizontal coordinate.
	X float64 `json:"x"`
	// Y is the vertical coordinate.
	Y float64 `json:"y"`
	// Z defaults to 0.0 when omitted on the wire.
	Z float64 `json:"z" vivarium:"default=0.0"`
}

// SceneEntity describes a scene item exposed over RPC.
type SceneEntity struct {
	// ID is the unique entity identifier.
	ID int32 `json:"id"`
	// Name is the entity display name.
	Name string `json:"name"`
	// Kind classifies the entity.
	Kind EntityKind `json:"kind"`
	// Pos stores entity coordinates.
	Pos Vec2 `json:"pos"`
	// Tags defaults to an empty list when omitted on the wire.
	Tags []string `json:"tags" vivarium:"default=[]"`
	// Meta stores arbitrary JSON metadata.
	Meta map[string]json.RawMessage `json:"meta"`
}

// SceneError marks tagged union domain errors for scene mutations.
type SceneError interface {
	// isSceneError seals the union interface to this package.
	isSceneError()
}

// SceneErrorNotFound reports a missing entity ID.
type SceneErrorNotFound struct {
	// ID is the missing entity identifier.
	ID int32 `json:"id"`
}

// isSceneError implements SceneError.
func (SceneErrorNotFound) isSceneError() {}

// SceneErrorInvalidName reports a validation error on an entity name.
type SceneErrorInvalidName struct {
	// Reason describes the validation failure.
	Reason string `json:"reason"`
}

// isSceneError implements SceneError.
func (SceneErrorInvalidName) isSceneError() {}

// SceneErrorLocked reports a mutation attempted on a locked scene.
type SceneErrorLocked struct{}

// isSceneError implements SceneError.
func (SceneErrorLocked) isSceneError() {}

// EntityCreated carries the broadcast event payload for scene.entity_created.
type EntityCreated struct {
	// Entity is the newly created entity snapshot.
	Entity SceneEntity `json:"entity"`
}

// BinaryPacket exercises nested Base64 bytes, empty-list defaults, and optional integer defaults.
type BinaryPacket struct {
	// Label defaults to "pkt" when omitted.
	Label string `json:"label" vivarium:"default=pkt"`
	// Payload carries raw binary data encoded as Base64.
	Payload []byte `json:"payload"`
	// Chunks defaults to [] when omitted.
	Chunks [][]byte `json:"chunks" vivarium:"default=[]"`
	// Extra defaults to null when omitted.
	Extra *[]byte `json:"extra" vivarium:"default=none"`
	// TagNum defaults to 42 when omitted.
	TagNum *int32 `json:"tag_num" vivarium:"default=42"`
}

// ShapeSpec marks tagged union shape parameter variants.
type ShapeSpec interface {
	// isShapeSpec seals the union interface to this package.
	isShapeSpec()
}

// ShapeSpecCircle describes a circle variant.
type ShapeSpecCircle struct {
	// Radius is the circle radius.
	Radius float64 `json:"radius"`
}

// isShapeSpec implements ShapeSpec.
func (ShapeSpecCircle) isShapeSpec() {}

// ShapeSpecBox describes a rectangular box variant with a defaulted note.
type ShapeSpecBox struct {
	// W is the box width.
	W float64 `json:"w"`
	// H is the box height.
	H float64 `json:"h"`
	// Note defaults to "box" when omitted.
	Note string `json:"note" vivarium:"default=box"`
}

// isShapeSpec implements ShapeSpec.
func (ShapeSpecBox) isShapeSpec() {}

// ShapeSpecEmpty describes a fieldless empty variant.
type ShapeSpecEmpty struct{}

// isShapeSpec implements ShapeSpec.
func (ShapeSpecEmpty) isShapeSpec() {}

// QuotaError reports a 64-bit quota limit violation.
type QuotaError struct {
	// Limit is the maximum permitted quota.
	Limit int64 `json:"limit"`
	// Requested is the rejected quota request.
	Requested int64 `json:"requested"`
}

// sceneSnapshot captures sceneState before a transaction so Rollback can restore it.
type sceneSnapshot struct {
	// nextID records the entity ID counter at transaction begin.
	nextID int32
	// entities holds a copy of the entity slice at transaction begin.
	entities []SceneEntity
}

// sceneState holds the mutable in-memory scene entities and implements TransactionHandler.
type sceneState struct {
	// mu serializes reads, mutations, and transaction snapshot transitions.
	mu sync.Mutex
	// nextID monotonically assigns IDs to newly created entities.
	nextID int32
	// entities stores the current scene entities.
	entities []SceneEntity
	// snapshot stores the active transaction's rollback checkpoint, or nil outside a transaction.
	snapshot *sceneSnapshot
	// contract encodes typed domain errors and broadcast events.
	contract *vivarium.Contract
}

// create validates name, appends a new SceneEntity, and broadcasts scene.entity_created.
func (s *sceneState) create(name string, x, y float64, kind EntityKind, from string) (SceneEntity, error) {
	if strings.TrimSpace(name) == "" {
		return SceneEntity{}, s.contract.Fault(SceneErrorInvalidName{Reason: "name must not be empty"}, "domain error")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	s.nextID++
	fromRaw, _ := json.Marshal(from)
	ent := SceneEntity{
		ID:   s.nextID,
		Name: name,
		Kind: kind,
		Pos:  Vec2{X: x, Y: y, Z: 0.0},
		Tags: []string{"created"},
		Meta: map[string]json.RawMessage{"from": fromRaw},
	}
	s.entities = append(s.entities, ent)
	return ent, nil
}

// move offsets the entity with the given id by (dx, dy), or returns a NotFound fault.
func (s *sceneState) move(id int32, dx, dy float64) (SceneEntity, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	for i := range s.entities {
		if s.entities[i].ID == id {
			s.entities[i].Pos.X += dx
			s.entities[i].Pos.Y += dy
			return s.entities[i], nil
		}
	}
	return SceneEntity{}, s.contract.Fault(SceneErrorNotFound{ID: id}, "domain error")
}

// list returns a copied slice of all current scene entities.
func (s *sceneState) list() []SceneEntity {
	s.mu.Lock()
	defer s.mu.Unlock()
	out := make([]SceneEntity, len(s.entities))
	copy(out, s.entities)
	return out
}

// Begin checkpoints nextID and entities for potential rollback.
func (s *sceneState) Begin(_ uint64, _ string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	cp := make([]SceneEntity, len(s.entities))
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

// buildContract registers the canonical e2e_app contract using Go-native generics and reflection.
func buildContract(state *sceneState) *vivarium.Contract {
	c := vivarium.NewContract("e2e_app")
	state.contract = c
	vivarium.RegisterEnum(c, "EntityKind",
		vivarium.EnumMember[EntityKind]{Name: "Mesh", Value: EntityKindMesh},
		vivarium.EnumMember[EntityKind]{Name: "Sensor", Value: EntityKindSensor},
	)
	vivarium.RegisterUnion[SceneError](c, "SceneError",
		vivarium.Variant[SceneErrorNotFound]("NotFound"),
		vivarium.Variant[SceneErrorInvalidName]("InvalidName"),
		vivarium.Variant[SceneErrorLocked]("Locked"),
	)
	vivarium.RegisterUnion[ShapeSpec](c, "ShapeSpec",
		vivarium.Variant[ShapeSpecCircle]("Circle"),
		vivarium.Variant[ShapeSpecBox]("Box"),
		vivarium.Variant[ShapeSpecEmpty]("Empty"),
	)
	vivarium.RegisterEvent[EntityCreated](c, "scene.entity_created", "Fired when an entity is created.")

	c.Command("scene.create_entity",
		func(ctx *vivarium.RequestContext, name string, x, y float64, kind EntityKind, from string) (SceneEntity, error) {
			ent, err := state.create(name, x, y, kind, from)
			if err != nil {
				return SceneEntity{}, err
			}
			// state.create already released the mutex before broadcasting.
			_ = c.PublishEvent(ctx.Host, "scene.entity_created", EntityCreated{Entity: ent})
			return ent, nil
		},
		vivarium.Arg("name"),
		vivarium.Arg("x"),
		vivarium.Arg("y"),
		vivarium.ArgDefault("kind", EntityKindMesh),
		vivarium.ArgDefault("from", "default"),
		vivarium.WithThrows[SceneError](),
	)

	c.Command("scene.move_entity",
		func(_ *vivarium.RequestContext, id int32, dx, dy float64) (SceneEntity, error) {
			return state.move(id, dx, dy)
		},
		vivarium.Arg("id"),
		vivarium.Arg("dx"),
		vivarium.Arg("dy"),
		vivarium.WithThrows[SceneError](),
	)

	c.Query("scene.list_entities", func(_ *vivarium.RequestContext) []SceneEntity {
		return state.list()
	})

	c.Command("scene.slow_task",
		func(ctx *vivarium.RequestContext, steps, stepMs int32) (int32, error) {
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
		},
		vivarium.Arg("steps"),
		vivarium.Arg("step_ms"),
	)

	c.Query("scene.echo_bytes", func(_ *vivarium.RequestContext, data []byte) []byte {
		return data
	}, vivarium.Arg("data"))

	c.Query("scene.echo_packet", func(_ *vivarium.RequestContext, packet BinaryPacket, shape ShapeSpec) BinaryPacket {
		tag := "unknown"
		switch v := shape.(type) {
		case ShapeSpecCircle:
			tag = "circle"
		case ShapeSpecBox:
			tag = "box:" + v.Note
		case ShapeSpecEmpty:
			tag = "empty"
		}
		packet.Label = packet.Label + ":" + tag
		return packet
	}, vivarium.Arg("packet"), vivarium.Arg("shape"))

	c.Query("scene.check_quota", func(_ *vivarium.RequestContext, requested int64, tags []string) (int64, error) {
		// Exceeds IEEE-754 double's exact integer range (2^53) to catch float64 truncation bugs.
		const limit int64 = 9007199254740993
		if requested > limit {
			return 0, c.Fault(QuotaError{Limit: limit, Requested: requested}, "domain error")
		}
		return requested + int64(len(tags)), nil
	}, vivarium.Arg("requested"), vivarium.ArgDefault("tags", []string{}), vivarium.WithThrows[QuotaError]())

	allocMatrix := func(ctx *vivarium.RequestContext, rows, cols int64, fillValue float32, readOnly bool) (vivarium.TensorRef, error) {
		tensor, err := ctx.AllocTensor("f32", []int64{rows, cols}, readOnly)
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

	c.Command("shm.alloc_matrix", func(ctx *vivarium.RequestContext, rows, cols int64, fillValue float32) (vivarium.TensorRef, error) {
		return allocMatrix(ctx, rows, cols, fillValue, false)
	}, vivarium.Arg("rows"), vivarium.Arg("cols"), vivarium.Arg("fill_value"))

	c.Command("shm.alloc_readonly_matrix", func(ctx *vivarium.RequestContext, rows, cols int64, fillValue float32) (vivarium.TensorRef, error) {
		return allocMatrix(ctx, rows, cols, fillValue, true)
	}, vivarium.Arg("rows"), vivarium.Arg("cols"), vivarium.Arg("fill_value"))

	c.Query("shm.sum_tensor", func(ctx *vivarium.RequestContext, tensor vivarium.TensorRef) (float64, error) {
		if tensor.Dtype != "f32" || len(tensor.Shape) != len(tensor.ByteStrides) {
			return 0, vivarium.NewRpcError(vivarium.ErrSharedMemoryError, "expected contiguous f32 tensor")
		}
		expectedStride := int64(4)
		expectedCount := int64(1)
		for i := len(tensor.Shape) - 1; i >= 0; i-- {
			dim := tensor.Shape[i]
			if dim < 0 || (dim > 1 && tensor.ByteStrides[i] != expectedStride) {
				return 0, vivarium.NewRpcError(vivarium.ErrSharedMemoryError, "expected contiguous f32 tensor layout")
			}
			if dim == 0 {
				expectedCount = 0
				break
			}
			if expectedCount > (math.MaxInt64 / dim) || expectedStride > (math.MaxInt64 / dim) {
				return 0, vivarium.NewRpcError(vivarium.ErrSharedMemoryError, "tensor shape overflow")
			}
			expectedCount *= dim
			expectedStride *= dim
		}
		if expectedCount > math.MaxInt64/4 || tensor.Blob.ByteLength != expectedCount*4 {
			return 0, vivarium.NewRpcError(vivarium.ErrSharedMemoryError, "tensor byteLength does not match shape")
		}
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
	}, vivarium.Arg("tensor"))

	c.Command("shm.alloc_text_blob", func(ctx *vivarium.RequestContext, text string) (vivarium.BlobRef, error) {
		data := []byte(text)
		blob, err := ctx.AllocBlob(len(data), false)
		if err != nil {
			return vivarium.BlobRef{}, err
		}
		defer blob.Close()
		copy(blob.Bytes(), data)
		return *blob.Descriptor(), nil
	}, vivarium.Arg("text"))

	c.Command("shm.alloc_host_owned_blob", func(ctx *vivarium.RequestContext, text string) (vivarium.BlobRef, error) {
		data := []byte(text)
		// Passing ownerSessionID=0 ties lifetime to the host instead of the calling session.
		blob, err := ctx.Host.AllocBlob(len(data), false, 0)
		if err != nil {
			return vivarium.BlobRef{}, err
		}
		defer blob.Close()
		copy(blob.Bytes(), data)
		return *blob.Descriptor(), nil
	}, vivarium.Arg("text"))

	c.Query("shm.read_text_blob", func(ctx *vivarium.RequestContext, blob vivarium.BlobRef) (string, error) {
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
	}, vivarium.Arg("blob"))

	return c
}

// main either emits the Python SDK (--emit-sdk <dir>) or starts the E2E host until stdin closes.
func main() {
	state := &sceneState{}
	contract := buildContract(state)
	if len(os.Args) >= 3 && os.Args[1] == "--emit-sdk" {
		if err := contract.ExportPythonSDK(os.Args[2]); err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(1)
		}
		return
	}

	host, err := contract.NewHost(&vivarium.HostOptions{WindowTitle: "E2E Go Host"}, state)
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
