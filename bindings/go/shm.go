package vivarium

import (
	"errors"
	"sync"
	"unsafe"
)

// ErrShmClosed is returned when accessing a SharedBlob or SharedTensor after Close.
var ErrShmClosed = errors.New("vivarium shared memory pin is already closed")

// SharedBlob owns a vivarium_shm_pin_t keeping the backing mapping alive until Close.
type SharedBlob struct {
	mu         sync.Mutex
	pin        uintptr
	ptr        unsafe.Pointer
	length     int
	readOnly   bool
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
	return unsafe.Slice((*byte)(b.ptr), b.length)
}

// Close releases the underlying vivarium_shm_pin_t idempotently.
func (b *SharedBlob) Close() error {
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
	mu         sync.Mutex
	pin        uintptr
	ptr        unsafe.Pointer
	byteLength int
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

// Float32s returns a zero-copy []float32 view over the pinned tensor buffer, or nil after Close.
func (t *SharedTensor) Float32s() []float32 {
	b := t.Bytes()
	if len(b) == 0 {
		return nil
	}
	return unsafe.Slice((*float32)(unsafe.Pointer(&b[0])), len(b)/4)
}

// Close releases the underlying vivarium_shm_pin_t idempotently.
func (t *SharedTensor) Close() error {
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
