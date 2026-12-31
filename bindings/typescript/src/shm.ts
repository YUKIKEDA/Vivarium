import { loadVivariumFfi } from "./ffi.js";
import type { BlobRef, TensorRef } from "./types.js";

/**
 * Fallback GC finalizer releasing native SHM pins when callers forget to call `close()`.
 */
const shmPinRegistry = new FinalizationRegistry<unknown>((pin) => {
  try {
    loadVivariumFfi().shmPinDestroy(pin);
  } catch {
    // Ignore errors during interpreter shutdown.
  }
});

/**
 * V8-Sandbox-safe handle to a pinned shared-memory blob.
 *
 * Copies bytes via `koffi.decode` and `koffi.encode` instead of exposing raw mmap
 * memory as an external V8 ArrayBuffer, which Electron/Node V8 pointer compression forbids.
 */
export class SharedBlob {
  /** Native pin handle keeping the shared-memory mapping alive, or `null` after close. */
  private pin: unknown | null;
  /** Raw mapped base address for this blob slice, or `null` after close. */
  private ptr: unknown | null;
  /** Logical byte length of the pinned region. */
  readonly byteLength: number;
  /** Whether guests treat the mapping as read-only. */
  readonly readOnly: boolean;
  /** Wire descriptor when newly allocated by the host, or `null` when pinned by lease ID. */
  readonly descriptor: BlobRef | null;

  /**
   * Creates a pinned shared-memory blob wrapper.
   *
   * @param pin - Native pin handle released when `close` is called.
   * @param ptr - Base address of the pinned shared-memory region.
   * @param byteLength - Logical length of the region in bytes.
   * @param readOnly - Whether guests treat the mapping as read-only.
   * @param descriptor - Wire descriptor for host-allocated blobs, or `null` for lease pins.
   */
  constructor(pin: unknown, ptr: unknown, byteLength: number, readOnly: boolean, descriptor: BlobRef | null) {
    this.pin = pin;
    this.ptr = ptr;
    this.byteLength = byteLength;
    this.readOnly = readOnly;
    this.descriptor = descriptor;
    if (pin) {
      shmPinRegistry.register(this, pin, this);
    }
  }

  /**
   * Copies the entire pinned region into a new `Uint8Array`.
   *
   * @returns Detached byte copy owned by the V8 heap.
   */
  readBytes(): Uint8Array {
    if (!this.pin || !this.ptr) throw new Error("SharedBlob is already closed.");
    if (this.byteLength === 0) return new Uint8Array(0);
    const api = loadVivariumFfi();
    // Clone the view returned by koffi.decode so the caller owns V8-managed memory
    // that remains valid after the native pin is released.
    const raw = api.koffiMod.decode(this.ptr, "uint8_t", this.byteLength) as Uint8Array;
    return new Uint8Array(raw);
  }

  /**
   * Copies `data` into the pinned region starting at `offset`.
   *
   * @param data - Source bytes to copy into shared memory.
   * @param offset - Non-negative byte offset within the blob.
   */
  writeBytes(data: Uint8Array, offset = 0): void {
    if (!this.pin || !this.ptr) throw new Error("SharedBlob is already closed.");
    if (!Number.isSafeInteger(offset) || offset < 0 || offset + data.byteLength > this.byteLength) {
      throw new RangeError("writeBytes exceeds SharedBlob bounds.");
    }
    if (data.byteLength === 0) return;
    const api = loadVivariumFfi();
    // koffi.encode accepts an optional byte offset as the second parameter.
    if (offset === 0) {
      api.koffiMod.encode(this.ptr, "uint8_t", data, data.byteLength);
    } else {
      api.koffiMod.encode(this.ptr, offset, "uint8_t", data, data.byteLength);
    }
  }

  /**
   * Releases the underlying native pin idempotently.
   */
  close(): void {
    if (this.pin) {
      const api = loadVivariumFfi();
      const pin = this.pin;
      this.pin = null;
      this.ptr = null;
      shmPinRegistry.unregister(this);
      // Release the native pin after clearing local state to prevent double-free or use-after-free.
      api.shmPinDestroy(pin);
    }
  }

  /**
   * Disposes the pin when used with explicit resource management (`using`).
   */
  [Symbol.dispose](): void {
    this.close();
  }
}

/**
 * V8-Sandbox-safe handle to a pinned DLPack-aligned shared-memory tensor.
 */
export class SharedTensor {
  /** Backing blob handle owning the native pin and raw byte accessors. */
  private readonly inner: SharedBlob;
  /** Wire descriptor when newly allocated by the host, or `null` when pinned by lease ID. */
  readonly descriptor: TensorRef | null;

  /**
   * Creates a pinned shared-memory tensor wrapper.
   *
   * @param pin - Native pin handle released when `close` is called.
   * @param ptr - Base address of the aligned tensor buffer.
   * @param byteLength - Total byte length of the tensor buffer.
   * @param descriptor - Wire descriptor for host-allocated tensors, or `null` for lease pins.
   */
  constructor(pin: unknown, ptr: unknown, byteLength: number, descriptor: TensorRef | null) {
    this.inner = new SharedBlob(pin, ptr, byteLength, descriptor?.blob.readOnly ?? false, descriptor?.blob ?? null);
    this.descriptor = descriptor;
  }

  /**
   * Total byte size of the pinned tensor buffer.
   */
  get byteLength(): number {
    return this.inner.byteLength;
  }

  /**
   * Copies the raw tensor bytes into a new `Uint8Array`.
   *
   * @returns Detached copy of the tensor payload bytes.
   */
  readBytes(): Uint8Array {
    return this.inner.readBytes();
  }

  /**
   * Writes raw bytes into the tensor buffer starting at `offset`.
   *
   * @param data - Source bytes to copy into shared memory.
   * @param offset - Non-negative byte offset within the tensor buffer.
   */
  writeBytes(data: Uint8Array, offset = 0): void {
    this.inner.writeBytes(data, offset);
  }

  /**
   * Validates that this tensor holds C-contiguous `f32` elements and returns the element count.
   *
   * @returns Number of contiguous 32-bit float elements backed by this buffer.
   */
  private validateContiguousF32(): number {
    if (!this.descriptor) {
      if (this.inner.byteLength % 4 !== 0) {
        throw new RangeError(`SharedTensor byteLength (${this.inner.byteLength}) is not a multiple of 4`);
      }
      return this.inner.byteLength / 4;
    }
    if (this.descriptor.dtype !== "f32") {
      throw new TypeError(`SharedTensor dtype is '${this.descriptor.dtype}', expected 'f32'`);
    }
    const { shape, byteStrides } = this.descriptor;
    if (shape.length !== byteStrides.length) {
      throw new RangeError("SharedTensor shape and byteStrides lengths do not match");
    }
    let elemCount = 1;
    for (let i = 0; i < shape.length; i += 1) {
      const dim = shape[i];
      if (!Number.isInteger(dim) || dim < 0) {
        throw new RangeError(`SharedTensor shape[${i}] is invalid: ${dim}`);
      }
      elemCount *= dim;
    }
    if (!Number.isSafeInteger(elemCount) || elemCount * 4 > this.inner.byteLength) {
      throw new RangeError("SharedTensor element count exceeds backing buffer byteLength");
    }
    if (elemCount === 0) {
      return 0;
    }
    // Check C-contiguous 4-byte-aligned strides from the innermost dimension outward.
    let expectedStride = 4;
    for (let i = shape.length - 1; i >= 0; i -= 1) {
      const dim = shape[i];
      const stride = byteStrides[i];
      if (!Number.isInteger(stride) || stride < 0 || stride % 4 !== 0) {
        throw new RangeError(`SharedTensor byteStrides[${i}] is invalid or misaligned: ${stride}`);
      }
      if (dim > 1 && stride !== expectedStride) {
        throw new RangeError(`SharedTensor is not C-contiguous at axis ${i} (stride=${stride}, expected=${expectedStride})`);
      }
      expectedStride *= dim;
    }
    return elemCount;
  }

  /**
   * Copies the tensor buffer into an aligned `Float32Array` of exact element count.
   *
   * @returns Newly allocated `Float32Array` containing the contiguous `f32` elements.
   */
  readFloat32Array(): Float32Array {
    const elemCount = this.validateContiguousF32();
    if (elemCount === 0) {
      return new Float32Array(0);
    }
    const pin = this.inner["pin"];
    const ptr = this.inner["ptr"];
    if (!pin || !ptr) throw new Error("SharedBlob is already closed.");
    const api = loadVivariumFfi();
    // Decode floats directly into a typed view and clone once into V8-managed memory.
    const raw = api.koffiMod.decode(ptr, "float", elemCount) as Float32Array;
    return new Float32Array(raw);
  }

  /**
   * Writes a `Float32Array` into the contiguous `f32` tensor buffer after validating bounds.
   *
   * @param values - Source 32-bit float values laid out contiguously.
   */
  writeFloat32Array(values: Float32Array): void {
    const elemCount = this.validateContiguousF32();
    if (values.length > elemCount) {
      throw new RangeError(`writeFloat32Array length (${values.length}) exceeds tensor capacity (${elemCount})`);
    }
    // Reinterpret the typed array view as bytes without copying before koffi.encode.
    const bytes = new Uint8Array(values.buffer, values.byteOffset, values.byteLength);
    this.inner.writeBytes(bytes);
  }

  /**
   * Releases the underlying native pin idempotently.
   */
  close(): void {
    this.inner.close();
  }

  /**
   * Disposes the pin when used with explicit resource management (`using`).
   */
  [Symbol.dispose](): void {
    this.close();
  }
}
