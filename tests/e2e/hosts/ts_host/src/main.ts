import readline from "node:readline";
import {
  VivariumErrorCodes,
  VivariumHost,
  VivariumRpcError,
  encodeUtf8Json,
  type BlobRef,
  type TensorRef,
  type VivariumRequestContext,
  type VivariumTransactionHandler,
} from "@vivarium/host";
import {
  EntityKind,
  Events,
  SCHEMA_JSON,
  dispatchRequest,
  exportPythonSdk,
  makeQuotaErrorError,
  makeSceneErrorError,
  type BinaryPacket,
  type E2eAppHandler,
  type EntityCreated,
  type SceneEntity,
  type ShapeSpec,
} from "./generated/contract.gen.js";

/**
 * Shared UTF-8 encoder for event payloads and shared-memory text blobs.
 */
const enc = new TextEncoder();
/**
 * Shared UTF-8 decoder for reading shared-memory text blobs.
 */
const dec = new TextDecoder();

/**
 * Transactional in-memory scene store used by the E2E TypeScript host.
 */
class SceneState implements VivariumTransactionHandler {
  /** Monotonic entity ID counter. */
  private nextId = 0;
  /** Live list of scene entities. */
  private entities: SceneEntity[] = [];
  /** Rollback snapshot captured on transaction begin. */
  private snapshot: { nextId: number; entities: SceneEntity[] } | null = null;

  /**
   * Creates a new entity and encodes its `EntityCreated` broadcast event JSON.
   *
   * @param name - Non-empty entity name.
   * @param x - Initial X coordinate.
   * @param y - Initial Y coordinate.
   * @param kind - Entity kind enum value.
   * @param from - Source identifier stored under `meta.from`.
   * @returns Newly created entity and pre-encoded JSON bytes for the event broadcast.
   */
  create(name: string, x: number, y: number, kind: EntityKind, from: string): { entity: SceneEntity; eventJson: Uint8Array } {
    if (name.trim().length === 0) {
      throw makeSceneErrorError("domain error", { kind: "InvalidName", reason: "name must not be empty" });
    }
    this.nextId += 1;
    const entity: SceneEntity = {
      id: this.nextId,
      name,
      kind,
      pos: { x, y, z: 0.0 },
      tags: ["created"],
      meta: { from },
    };
    this.entities.push(entity);
    const ev: EntityCreated = { entity };
    return { entity, eventJson: encodeUtf8Json(ev) };
  }

  /**
   * Translates an existing entity by `(dx, dy)` or throws a typed `NotFound` error.
   *
   * @param id - Target entity identifier.
   * @param dx - Delta added to `pos.x`.
   * @param dy - Delta added to `pos.y`.
   * @returns Updated entity record.
   */
  move(id: number, dx: number, dy: number): SceneEntity {
    const idx = this.entities.findIndex((e) => e.id === id);
    if (idx < 0) {
      throw makeSceneErrorError("domain error", { kind: "NotFound", id });
    }
    const old = this.entities[idx];
    const moved: SceneEntity = { ...old, pos: { ...old.pos, x: old.pos.x + dx, y: old.pos.y + dy } };
    this.entities[idx] = moved;
    return moved;
  }

  /**
   * Returns deep-copied snapshots of all entities so rollbacks remain isolated.
   *
   * @returns Cloned array of current scene entities.
   */
  list(): SceneEntity[] {
    return this.entities.map((e) => ({ ...e, pos: { ...e.pos }, tags: [...e.tags], meta: { ...e.meta } }));
  }

  /**
   * Snapshots entity state at the start of a transaction.
   *
   * @param _txId - Transaction identifier (unused).
   * @param _label - Transaction label (unused).
   */
  begin(_txId: bigint, _label: string): void {
    this.snapshot = { nextId: this.nextId, entities: this.list() };
  }

  /**
   * Clears the saved rollback snapshot once the transaction commits.
   *
   * @param _txId - Transaction identifier (unused).
   */
  commit(_txId: bigint): void {
    this.snapshot = null;
  }

  /**
   * Restores entity state from the rollback snapshot if present.
   *
   * @param _txId - Transaction identifier (unused).
   */
  rollback(_txId: bigint): void {
    if (this.snapshot) {
      this.nextId = this.snapshot.nextId;
      this.entities = this.snapshot.entities;
      this.snapshot = null;
    }
  }
}

/**
 * Contract handler implementation exercised by the cross-language E2E suite.
 */
class E2eHandler implements E2eAppHandler {
  /**
   * Creates an E2E handler backed by `state`.
   *
   * @param state - Shared transactional scene state store.
   */
  constructor(private readonly state: SceneState) {}

  /**
   * Creates a scene entity and broadcasts `SceneEntityCreated`.
   *
   * @param ctx - Active request context.
   * @param name - Non-empty entity name.
   * @param x - Initial X coordinate.
   * @param y - Initial Y coordinate.
   * @param kind - Entity kind enum value.
   * @param from - Caller identifier recorded in `meta.from`.
   * @returns Created entity record.
   */
  sceneCreateEntity(
    ctx: VivariumRequestContext,
    name: string,
    x: number,
    y: number,
    kind: EntityKind,
    from: string,
  ): SceneEntity {
    const { entity, eventJson } = this.state.create(name, x, y, kind, from);
    ctx.host.publishEventJson(Events.SceneEntityCreated, eventJson);
    return entity;
  }

  /**
   * Moves an existing scene entity by `(dx, dy)`.
   *
   * @param _ctx - Active request context (unused).
   * @param id - Target entity identifier.
   * @param dx - Delta added to `pos.x`.
   * @param dy - Delta added to `pos.y`.
   * @returns Updated entity record.
   */
  sceneMoveEntity(_ctx: VivariumRequestContext, id: number, dx: number, dy: number): SceneEntity {
    return this.state.move(id, dx, dy);
  }

  /**
   * Lists all scene entities currently stored in host state.
   *
   * @param _ctx - Active request context (unused).
   * @returns Cloned array of entities.
   */
  sceneListEntities(_ctx: VivariumRequestContext): SceneEntity[] {
    return this.state.list();
  }

  /**
   * Executes a multi-step cancellable task reporting progress after each delay.
   *
   * @param ctx - Active request context providing progress reporting and `signal`.
   * @param steps - Number of steps to execute (clamped to at least 1).
   * @param stepMs - Delay per step in milliseconds (clamped to at least 1).
   * @returns Total number of completed steps.
   */
  async sceneSlowTask(ctx: VivariumRequestContext, steps: number, stepMs: number): Promise<number> {
    const total = Math.max(steps, 1);
    const ms = Math.max(stepMs, 1);
    for (let i = 0; i < total; i += 1) {
      await delayAbortable(ms, ctx.signal);
      ctx.reportProgress((i + 1) / total, `step ${i + 1}`);
    }
    return total;
  }

  /**
   * Echoes raw binary bytes verbatim to verify base64 wire round-tripping.
   *
   * @param _ctx - Active request context (unused).
   * @param data - Input byte array.
   * @returns Identical byte array.
   */
  sceneEchoBytes(_ctx: VivariumRequestContext, data: Uint8Array): Uint8Array {
    return data;
  }

  /**
   * Echoes a `BinaryPacket` after appending a discriminant tag from `shape`.
   *
   * @param _ctx - Active request context (unused).
   * @param packet - Input packet containing bytes and defaulted fields.
   * @param shape - Discriminated union whose variant tag is appended to `packet.label`.
   * @returns Updated packet record.
   */
  sceneEchoPacket(_ctx: VivariumRequestContext, packet: BinaryPacket, shape: ShapeSpec): BinaryPacket {
    let tag: string;
    switch (shape.kind) {
      case "Circle":
        tag = "circle";
        break;
      case "Box":
        tag = `box:${shape.note}`;
        break;
      case "Empty":
        tag = "empty";
        break;
    }
    return { ...packet, label: `${packet.label}:${tag}` };
  }

  /**
   * Validates `requested` against a 64-bit quota limit and returns `requested + BigInt(tags.length)`.
   *
   * @param _ctx - Active request context (unused).
   * @param requested - Requested exact `i64` quota amount.
   * @param tags - Optional tag list whose length is added to the accepted value.
   * @returns Exact `i64` sum of `requested` and `BigInt(tags.length)`.
   */
  sceneCheckQuota(_ctx: VivariumRequestContext, requested: bigint, tags: string[]): bigint {
    // Exceeds Number.MAX_SAFE_INTEGER (2^53 - 1) to verify lossless bigint round-tripping.
    const LIMIT = 9007199254740993n;
    if (requested > LIMIT) {
      throw makeQuotaErrorError("domain error", { limit: LIMIT, requested });
    }
    return requested + BigInt(tags.length);
  }

  /**
   * Allocates a writable session-owned 2D `f32` tensor filled with `fillValue`.
   *
   * @param ctx - Active request context owning the allocation.
   * @param rows - Row count (`i64`).
   * @param cols - Column count (`i64`).
   * @param fillValue - Constant value written to every element.
   * @returns Wire tensor descriptor returned to the guest.
   */
  shmAllocMatrix(ctx: VivariumRequestContext, rows: bigint, cols: bigint, fillValue: number): TensorRef {
    const tensor = ctx.allocTensor("f32", [rows, cols]);
    try {
      const vals = new Float32Array(Number(rows * cols));
      vals.fill(fillValue);
      tensor.writeFloat32Array(vals);
      return tensor.descriptor!;
    } finally {
      tensor.close();
    }
  }

  /**
   * Allocates a guest-read-only session-owned 2D `f32` tensor filled with `fillValue`.
   *
   * @param ctx - Active request context owning the allocation.
   * @param rows - Row count (`i64`).
   * @param cols - Column count (`i64`).
   * @param fillValue - Constant value written to every element.
   * @returns Wire tensor descriptor marked read-only for guests.
   */
  shmAllocReadonlyMatrix(ctx: VivariumRequestContext, rows: bigint, cols: bigint, fillValue: number): TensorRef {
    const tensor = ctx.allocTensor("f32", [rows, cols], true);
    try {
      const vals = new Float32Array(Number(rows * cols));
      vals.fill(fillValue);
      tensor.writeFloat32Array(vals);
      return tensor.descriptor!;
    } finally {
      tensor.close();
    }
  }

  /**
   * Pins a tensor lease, bounds-checks its declared byte length, and sums its `f32` elements.
   *
   * @param ctx - Active request context used to pin the lease.
   * @param tensor - Tensor descriptor referencing the lease to sum.
   * @returns Double-precision sum of all elements.
   */
  shmSumTensor(ctx: VivariumRequestContext, tensor: TensorRef): number {
    const blob = ctx.pinLease(tensor.blob.leaseId);
    try {
      const offset = tensor.blob.offsetBytes;
      const byteLen = tensor.blob.byteLength;
      if (
        !Number.isInteger(offset) ||
        !Number.isInteger(byteLen) ||
        offset < 0 ||
        byteLen < 0 ||
        offset > blob.byteLength - byteLen ||
        byteLen % 4 !== 0
      ) {
        throw new VivariumRpcError(
          VivariumErrorCodes.SharedMemoryError,
          "tensor ref exceeds pinned lease bounds",
        );
      }
      const bytes = blob.readBytes().subarray(offset, offset + byteLen);
      // Slice backing buffer so Float32Array starts on a 4-byte-aligned offset.
      const buf = bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength);
      const floats = new Float32Array(buf);
      let sum = 0;
      for (let i = 0; i < floats.length; i += 1) {
        sum += floats[i];
      }
      return sum;
    } finally {
      blob.close();
    }
  }

  /**
   * Allocates a session-owned UTF-8 text blob in shared memory.
   *
   * @param ctx - Active request context owning the allocation.
   * @param text - UTF-8 text stored in the blob.
   * @returns Wire descriptor referencing the allocated blob.
   */
  shmAllocTextBlob(ctx: VivariumRequestContext, text: string): BlobRef {
    const bytes = enc.encode(text);
    const blob = ctx.allocBlob(bytes.byteLength);
    try {
      blob.writeBytes(bytes);
      return blob.descriptor!;
    } finally {
      blob.close();
    }
  }

  /**
   * Allocates a host-owned writable UTF-8 text blob (`ownerSessionId = 0n`).
   *
   * @param ctx - Active request context providing access to the host runtime.
   * @param text - UTF-8 text stored in the host-owned blob.
   * @returns Wire descriptor with `sessionOwned = false`.
   */
  shmAllocHostOwnedBlob(ctx: VivariumRequestContext, text: string): BlobRef {
    const bytes = enc.encode(text);
    // Passing ownerSessionId=0n keeps the lease alive after the guest closes its mapping.
    const blob = ctx.host.allocBlob(bytes.byteLength, false, 0n);
    try {
      blob.writeBytes(bytes);
      return blob.descriptor!;
    } finally {
      blob.close();
    }
  }

  /**
   * Pins a blob lease, validates its declared length, and decodes its payload as UTF-8.
   *
   * @param ctx - Active request context used to pin the lease.
   * @param blob - Blob descriptor referencing the lease to read.
   * @returns Decoded UTF-8 string content.
   */
  shmReadTextBlob(ctx: VivariumRequestContext, blob: BlobRef): string {
    const pinned = ctx.pinLease(blob.leaseId);
    try {
      const offset = blob.offsetBytes;
      const byteLen = blob.byteLength;
      if (
        !Number.isInteger(offset) ||
        !Number.isInteger(byteLen) ||
        offset < 0 ||
        byteLen < 0 ||
        offset > pinned.byteLength - byteLen
      ) {
        throw new VivariumRpcError(
          VivariumErrorCodes.SharedMemoryError,
          "blob ref exceeds pinned lease bounds",
        );
      }
      return dec.decode(pinned.readBytes().subarray(offset, offset + byteLen));
    } finally {
      pinned.close();
    }
  }
}

/**
 * Sleeps for `ms` milliseconds while rejecting immediately with `AbortError` if `signal` fires.
 *
 * @param ms - Delay duration in milliseconds.
 * @param signal - Cooperative cancellation signal.
 * @returns Promise resolving after `ms` or rejecting on abort.
 */
function delayAbortable(ms: number, signal: AbortSignal): Promise<void> {
  if (signal.aborted) {
    const err = new Error("aborted");
    err.name = "AbortError";
    return Promise.reject(err);
  }
  return new Promise((resolve, reject) => {
    const timer = setTimeout(() => {
      signal.removeEventListener("abort", onAbort);
      resolve();
    }, ms);
    // Remove the listener on normal completion and clear the timer on abort to prevent leaks.
    const onAbort = () => {
      clearTimeout(timer);
      const err = new Error("aborted");
      err.name = "AbortError";
      reject(err);
    };
    signal.addEventListener("abort", onAbort, { once: true });
  });
}

/**
 * Boots the E2E host, announces its endpoint/token as JSON on stdout, and waits for stdin EOF/newline.
 */
async function main(): Promise<void> {
  const args = process.argv.slice(2);
  if (args.length >= 2 && args[0] === "--emit-sdk") {
    exportPythonSdk(args[1]);
    return;
  }

  const state = new SceneState();
  const handler = new E2eHandler(state);
  const host = new VivariumHost(
    SCHEMA_JSON,
    (ctx, method, payload) => dispatchRequest(handler, ctx, method, payload),
    { windowTitle: "E2E TypeScript Host" },
    state,
  );
  host.start();

  // Emit one JSON line matching the E2E pytest harness startup handshake.
  process.stdout.write(`${JSON.stringify({ endpoint: host.endpoint, token: host.authToken })}\n`);

  const rl = readline.createInterface({ input: process.stdin });
  await new Promise<void>((resolve) => {
    rl.once("line", () => resolve());
    rl.once("close", () => resolve());
  });
  rl.close();
  await host.dispose();
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
