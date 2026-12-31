package vivarium

import (
	"errors"
	"fmt"
	"math"
	"sync"
	"unsafe"
)

// ErrShmClosed is returned when accessing a SharedBlob or SharedTensor after Close.
var ErrShmClosed = errors.New("vivarium shared memory pin is already closed")

// SharedBlob owns a vivarium_shm_pin_t keeping the backing mapping alive until Close.
type SharedBlob struct {
	// mu guards pin and ptr so Bytes and Close can race safely without double-free.
	mu sync.Mutex
	// pin is the native vivarium_shm_pin_t handle, or 0 after Close.
	pin uintptr
	// ptr points to the start of the pinned shared-memory byte region.
	ptr unsafe.Pointer
	// length is the logical byte length exposed through Bytes.
	length int
	// readOnly reports whether clients treat the mapping as read-only.
	readOnly bool
	// descriptor holds the wire BlobRef returned when allocated by the host, or nil for PinLease.
	descriptor *BlobRef
}

// Descriptor returns the wire BlobRef when newly allocated by the host.
func (b *SharedBlob) Descriptor() *BlobRef { return b.descriptor }

// ReadOnly reports whether clients treat this mapping as read-only.
func (b *SharedBlob) ReadOnly() bool { return b.readOnly }

// Length returns the logical byte length of the mapping.
func (b *SharedBlob) Length() int { return b.length }

// Bytes returns a zero-copy byte slice over the pinned mapping, or nil after Close.
func (b *SharedBlob) Bytes() []byte {
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.pin == 0 || b.length == 0 {
		return nil
	}
	// Alias the native-mapped memory directly; callers must not use the slice after Close.
	return unsafe.Slice((*byte)(b.ptr), b.length)
}

// Close releases the underlying vivarium_shm_pin_t idempotently.
func (b *SharedBlob) Close() error {
	// Detach pin under lock so only the first caller invokes shmPinDestroy, without holding mu across FFI.
	b.mu.Lock()
	pin := b.pin
	b.pin = 0
	b.ptr = nil
	b.mu.Unlock()
	if pin != 0 {
		api, err := loadFFI()
		if err != nil {
			return err
		}
		api.shmPinDestroy(pin)
	}
	return nil
}

// SharedTensor owns a vivarium_shm_pin_t for a typed DLPack-aligned tensor.
type SharedTensor struct {
	// mu guards pin and ptr so Bytes, Float32s, and Close synchronize safely.
	mu sync.Mutex
	// pin is the native vivarium_shm_pin_t handle, or 0 after Close.
	pin uintptr
	// ptr points to the start of the pinned tensor data buffer.
	ptr unsafe.Pointer
	// byteLength is the total byte length of the tensor buffer.
	byteLength int
	// descriptor holds the wire TensorRef describing shape, dtype, and strides.
	descriptor *TensorRef
}

// Descriptor returns the wire TensorRef when newly allocated by the host.
func (t *SharedTensor) Descriptor() *TensorRef { return t.descriptor }

// ByteLength returns the total byte size of the tensor buffer.
func (t *SharedTensor) ByteLength() int { return t.byteLength }

// Bytes returns a zero-copy byte slice over the pinned tensor buffer, or nil after Close.
func (t *SharedTensor) Bytes() []byte {
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.pin == 0 || t.byteLength == 0 {
		return nil
	}
	return unsafe.Slice((*byte)(t.ptr), t.byteLength)
}

// validateContiguousLocked checks pin validity, dtype match, alignment, and C-contiguous strides
// while the caller holds t.mu, returning the validated element count.
func (t *SharedTensor) validateContiguousLocked(expectedDtype string, elemSize int) (int, error) {
	if t.pin == 0 {
		return 0, ErrShmClosed
	}
	if t.byteLength == 0 {
		if t.descriptor != nil && t.descriptor.Dtype != expectedDtype {
			return 0, fmt.Errorf("shared tensor dtype is %q, expected %q", t.descriptor.Dtype, expectedDtype)
		}
		return 0, nil
	}
	if elemSize > 1 && uintptr(t.ptr)%uintptr(elemSize) != 0 {
		return 0, fmt.Errorf("shared tensor backing pointer is not %d-byte aligned", elemSize)
	}
	if t.descriptor == nil {
		if t.byteLength%elemSize != 0 {
			return 0, fmt.Errorf("shared tensor byteLength (%d) is not a multiple of %d", t.byteLength, elemSize)
		}
		return t.byteLength / elemSize, nil
	}
	if t.descriptor.Dtype != expectedDtype {
		return 0, fmt.Errorf("shared tensor dtype is %q, expected %q", t.descriptor.Dtype, expectedDtype)
	}
	if len(t.descriptor.Shape) != len(t.descriptor.ByteStrides) {
		return 0, errors.New("shared tensor shape and byteStrides lengths do not match")
	}
	// Compute total element count with overflow protection before verifying C-contiguous strides.
	elemCount := int64(1)
	for i, dim := range t.descriptor.Shape {
		if dim < 0 {
			return 0, fmt.Errorf("shared tensor shape[%d] is negative: %d", i, dim)
		}
		if dim > 0 && elemCount > math.MaxInt64/dim {
			return 0, errors.New("shared tensor element count overflows int64")
		}
		elemCount *= dim
	}
	if elemCount > int64(t.byteLength)/int64(elemSize) {
		return 0, fmt.Errorf("shared tensor elements (%d) exceed byteLength (%d)", elemCount, t.byteLength)
	}
	if elemCount == 0 {
		return 0, nil
	}
	expectedStride := int64(elemSize)
	for i := len(t.descriptor.Shape) - 1; i >= 0; i-- {
		dim := t.descriptor.Shape[i]
		stride := t.descriptor.ByteStrides[i]
		if stride < 0 || stride%int64(elemSize) != 0 {
			return 0, fmt.Errorf("shared tensor byteStrides[%d] is invalid or misaligned: %d", i, stride)
		}
		if dim > 1 && stride != expectedStride {
			return 0, fmt.Errorf("shared tensor is not C-contiguous at axis %d (stride=%d, expected=%d)", i, stride, expectedStride)
		}
		if dim > 0 && expectedStride > math.MaxInt64/dim {
			return 0, errors.New("shared tensor stride overflows int64")
		}
		expectedStride *= dim
	}
	return int(elemCount), nil
}

// tensorSlice returns a typed zero-copy slice view over a validated C-contiguous tensor buffer.
func tensorSlice[T any](t *SharedTensor, expectedDtype string, elemSize int) ([]T, error) {
	t.mu.Lock()
	defer t.mu.Unlock()
	count, err := t.validateContiguousLocked(expectedDtype, elemSize)
	if err != nil || count == 0 {
		return nil, err
	}
	return unsafe.Slice((*T)(t.ptr), count), nil
}

// Bools returns a zero-copy []bool view over a validated C-contiguous bool tensor buffer.
func (t *SharedTensor) Bools() ([]bool, error) {
	return tensorSlice[bool](t, "bool", 1)
}

// Int8s returns a zero-copy []int8 view over a validated C-contiguous i8 tensor buffer.
func (t *SharedTensor) Int8s() ([]int8, error) {
	return tensorSlice[int8](t, "i8", 1)
}

// Uint8s returns a zero-copy []uint8 view over a validated C-contiguous u8 tensor buffer.
func (t *SharedTensor) Uint8s() ([]uint8, error) {
	return tensorSlice[uint8](t, "u8", 1)
}

// Int16s returns a zero-copy []int16 view over a validated C-contiguous i16 tensor buffer.
func (t *SharedTensor) Int16s() ([]int16, error) {
	return tensorSlice[int16](t, "i16", 2)
}

// Uint16s returns a zero-copy []uint16 view over a validated C-contiguous u16 tensor buffer.
func (t *SharedTensor) Uint16s() ([]uint16, error) {
	return tensorSlice[uint16](t, "u16", 2)
}

// Float16Bits returns a zero-copy []uint16 view over a validated C-contiguous f16 tensor buffer.
func (t *SharedTensor) Float16Bits() ([]uint16, error) {
	return tensorSlice[uint16](t, "f16", 2)
}

// BFloat16Bits returns a zero-copy []uint16 view over a validated C-contiguous bf16 tensor buffer.
func (t *SharedTensor) BFloat16Bits() ([]uint16, error) {
	return tensorSlice[uint16](t, "bf16", 2)
}

// Int32s returns a zero-copy []int32 view over a validated C-contiguous i32 tensor buffer.
func (t *SharedTensor) Int32s() ([]int32, error) {
	return tensorSlice[int32](t, "i32", 4)
}

// Uint32s returns a zero-copy []uint32 view over a validated C-contiguous u32 tensor buffer.
func (t *SharedTensor) Uint32s() ([]uint32, error) {
	return tensorSlice[uint32](t, "u32", 4)
}

// Int64s returns a zero-copy []int64 view over a validated C-contiguous i64 tensor buffer.
func (t *SharedTensor) Int64s() ([]int64, error) {
	return tensorSlice[int64](t, "i64", 8)
}

// Uint64s returns a zero-copy []uint64 view over a validated C-contiguous u64 tensor buffer.
func (t *SharedTensor) Uint64s() ([]uint64, error) {
	return tensorSlice[uint64](t, "u64", 8)
}

// Float32s returns a zero-copy []float32 view over a validated C-contiguous f32 tensor buffer.
func (t *SharedTensor) Float32s() ([]float32, error) {
	return tensorSlice[float32](t, "f32", 4)
}

// Float64s returns a zero-copy []float64 view over a validated C-contiguous f64 tensor buffer.
func (t *SharedTensor) Float64s() ([]float64, error) {
	return tensorSlice[float64](t, "f64", 8)
}

// Close releases the underlying vivarium_shm_pin_t idempotently.
func (t *SharedTensor) Close() error {
	// Detach pin under lock so only the first caller invokes shmPinDestroy, without holding mu across FFI.
	t.mu.Lock()
	pin := t.pin
	t.pin = 0
	t.ptr = nil
	t.mu.Unlock()
	if pin != 0 {
		api, err := loadFFI()
		if err != nil {
			return err
		}
		api.shmPinDestroy(pin)
	}
	return nil
}
