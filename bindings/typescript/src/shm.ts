import { loadVivariumFfi } from "./ffi.js";
import type { BlobRef, TensorRef } from "./types.js";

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
    if (offset < 0 || offset + data.byteLength > this.byteLength) {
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
      // Clear local references after destroying the native pin to prevent use-after-free.
      api.shmPinDestroy(this.pin);
      this.pin = null;
      this.ptr = null;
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
   * Copies the tensor buffer into an aligned `Float32Array`.
   *
   * @returns Newly allocated `Float32Array` containing the tensor elements.
   */
  readFloat32Array(): Float32Array {
    const bytes = this.inner.readBytes();
    // Slice the backing ArrayBuffer to guarantee a 4-byte-aligned start offset.
    const aligned = bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength);
    return new Float32Array(aligned);
  }

  /**
   * Writes a `Float32Array` into the tensor buffer.
   *
   * @param values - Source 32-bit float values laid out contiguously.
   */
  writeFloat32Array(values: Float32Array): void {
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
