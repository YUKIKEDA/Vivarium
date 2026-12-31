import readline from "node:readline";
import {
  VivariumContract,
  VivariumErrorCodes,
  VivariumRpcError,
  v,
  type Infer,
  type VivariumTransactionHandler,
} from "@vivarium/host";

/**
 * Shared UTF-8 encoder for shared-memory text blobs.
 */
const enc = new TextEncoder();
/**
 * Shared UTF-8 decoder for reading shared-memory text blobs.
 */
const dec = new TextDecoder();

/**
 * Numeric entity kind enum matching the canonical `e2e_app` contract.
 */
const EntityKind = {
  Mesh: 0,
  Sensor: 1,
} as const;

/** Schema for {@link EntityKind}. */
const EntityKindSchema = v.enum("EntityKind", EntityKind);

/** Schema for 2D coordinates with defaulted `z = 0.0`. */
const Vec2Schema = v.struct("Vec2", {
  x: v.f64(),
  y: v.f64(),
  z: v.f64().default(0.0),
});

/** Schema for scene entity snapshots. */
const SceneEntitySchema = v.struct("SceneEntity", {
  id: v.i32(),
  name: v.string(),
  kind: EntityKindSchema,
  pos: Vec2Schema,
  tags: v.list(v.string()).default([]),
  meta: v.map(v.jsonValue()),
});

/** Inferred scene entity type. */
type SceneEntity = Infer<typeof SceneEntitySchema>;

/** Tagged union domain error schema for scene operations. */
const SceneErrorSchema = v.union("SceneError", {
  NotFound: { id: v.i32() },
  InvalidName: { reason: v.string() },
  Locked: {},
});

/** Broadcast event payload schema emitted when an entity is created. */
const EntityCreatedSchema = v.struct("EntityCreated", {
  entity: SceneEntitySchema,
});

/** Binary packet DTO exercising nested Base64 bytes and field defaults. */
const BinaryPacketSchema = v.struct("BinaryPacket", {
  label: v.string().default("pkt"),
  payload: v.bytes(),
  chunks: v.list(v.bytes()).default([]),
  extra: v.optional(v.bytes()).default(null),
  tag_num: v.optional(v.i32()).default(42),
});

/** Tagged union shape parameter schema. */
const ShapeSpecSchema = v.union("ShapeSpec", {
  Circle: { radius: v.f64() },
  Box: { w: v.f64(), h: v.f64(), note: v.string().default("box") },
  Empty: {},
});

/** Struct domain error exercising exact `bigint` 64-bit integer precision. */
const QuotaErrorSchema = v.struct("QuotaError", {
  limit: v.i64(),
  requested: v.i64(),
});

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
   * Creates a new entity or throws a typed `InvalidName` domain error.
   *
   * @param contract - Contract helper used to format domain faults.
   * @param name - Non-empty entity name.
   * @param x - Initial X coordinate.
   * @param y - Initial Y coordinate.
   * @param kind - Entity kind enum value.
   * @param from - Source identifier stored under `meta.from`.
   * @returns Newly created entity snapshot.
   */
  create(
    contract: VivariumContract,
    name: string,
    x: number,
    y: number,
    kind: number,
    from: string,
  ): SceneEntity {
    if (name.trim().length === 0) {
      throw contract.fault(SceneErrorSchema, { kind: "InvalidName", reason: "name must not be empty" });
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
    return entity;
  }

  /**
   * Translates an existing entity by `(dx, dy)` or throws a typed `NotFound` error.
   *
   * @param contract - Contract helper used to format domain faults.
   * @param id - Target entity identifier.
   * @param dx - Delta added to `pos.x`.
   * @param dy - Delta added to `pos.y`.
   * @returns Updated entity record.
   */
  move(contract: VivariumContract, id: number, dx: number, dy: number): SceneEntity {
    const idx = this.entities.findIndex((e) => e.id === id);
    if (idx < 0) {
      throw contract.fault(SceneErrorSchema, { kind: "NotFound", id });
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
 * Builds the canonical `e2e_app` contract directly with TypeScript schemas.
 *
 * @param state - Transactional scene state store backing RPC handlers.
 * @returns Configured {@link VivariumContract}.
 */
function buildContract(state: SceneState): VivariumContract {
  const contract = new VivariumContract("e2e_app");
  contract
    .event("scene.entity_created", EntityCreatedSchema, "Fired when an entity is created.")
    .command(
      "scene.create_entity",
      {
        params: {
          name: v.string(),
          x: v.f64(),
          y: v.f64(),
          kind: EntityKindSchema.default(EntityKind.Mesh),
          from: v.string().default("default"),
        },
        returns: SceneEntitySchema,
        throws: SceneErrorSchema,
      },
      (ctx, args) => {
        const entity = state.create(contract, args.name, args.x, args.y, args.kind, args.from);
        contract.publishEvent(ctx.host, "scene.entity_created", { entity });
        return entity;
      },
    )
    .command(
      "scene.move_entity",
      {
        params: { id: v.i32(), dx: v.f64(), dy: v.f64() },
        returns: SceneEntitySchema,
        throws: SceneErrorSchema,
      },
      (_ctx, args) => state.move(contract, args.id, args.dx, args.dy),
    )
    .query(
      "scene.list_entities",
      { params: {}, returns: v.list(SceneEntitySchema) },
      () => state.list(),
    )
    .command(
      "scene.slow_task",
      { params: { steps: v.i32(), step_ms: v.i32() }, returns: v.i32() },
      async (ctx, args) => {
        const total = Math.max(args.steps, 1);
        const ms = Math.max(args.step_ms, 1);
        for (let i = 0; i < total; i += 1) {
          await delayAbortable(ms, ctx.signal);
          ctx.reportProgress((i + 1) / total, `step ${i + 1}`);
        }
        return total;
      },
    )
    .query(
      "scene.echo_bytes",
      { params: { data: v.bytes() }, returns: v.bytes() },
      (_ctx, args) => args.data,
    )
    .query(
      "scene.echo_packet",
      {
        params: { packet: BinaryPacketSchema, shape: ShapeSpecSchema },
        returns: BinaryPacketSchema,
      },
      (_ctx, args) => {
        const tag =
          args.shape.kind === "Circle"
            ? "circle"
            : args.shape.kind === "Box"
              ? `box:${args.shape.note}`
              : "empty";
        return { ...args.packet, label: `${args.packet.label}:${tag}` };
      },
    )
    .query(
      "scene.check_quota",
      {
        params: { requested: v.i64(), tags: v.list(v.string()).default([]) },
        returns: v.i64(),
        throws: QuotaErrorSchema,
      },
      (_ctx, args) => {
        // Exceeds Number.MAX_SAFE_INTEGER (2^53 - 1) to verify lossless bigint round-tripping.
        const LIMIT = 9007199254740993n;
        if (args.requested > LIMIT) {
          throw contract.fault(QuotaErrorSchema, { limit: LIMIT, requested: args.requested });
        }
        return args.requested + BigInt(args.tags.length);
      },
    )
    .command(
      "shm.alloc_matrix",
      { params: { rows: v.i64(), cols: v.i64(), fill_value: v.f32() }, returns: v.tensorRef() },
      (ctx, args) => {
        const tensor = ctx.allocTensor("f32", [args.rows, args.cols]);
        try {
          const vals = new Float32Array(Number(args.rows * args.cols));
          vals.fill(args.fill_value);
          tensor.writeFloat32Array(vals);
          return tensor.descriptor!;
        } finally {
          tensor.close();
        }
      },
    )
    .command(
      "shm.alloc_readonly_matrix",
      { params: { rows: v.i64(), cols: v.i64(), fill_value: v.f32() }, returns: v.tensorRef() },
      (ctx, args) => {
        const tensor = ctx.allocTensor("f32", [args.rows, args.cols], true);
        try {
          const vals = new Float32Array(Number(args.rows * args.cols));
          vals.fill(args.fill_value);
          tensor.writeFloat32Array(vals);
          return tensor.descriptor!;
        } finally {
          tensor.close();
        }
      },
    )
    .query(
      "shm.sum_tensor",
      { params: { tensor: v.tensorRef() }, returns: v.f64() },
      (ctx, args) => {
        if (args.tensor.dtype !== "f32" || args.tensor.shape.length !== args.tensor.byteStrides.length) {
          throw new VivariumRpcError(
            VivariumErrorCodes.SharedMemoryError,
            "expected contiguous f32 tensor",
          );
        }
        let expectedStride = 4;
        let expectedCount = 1;
        for (let i = args.tensor.shape.length - 1; i >= 0; i -= 1) {
          const dim = args.tensor.shape[i];
          if (!Number.isInteger(dim) || dim < 0 || (dim > 1 && args.tensor.byteStrides[i] !== expectedStride)) {
            throw new VivariumRpcError(
              VivariumErrorCodes.SharedMemoryError,
              "expected contiguous f32 tensor layout",
            );
          }
          if (dim === 0) {
            expectedCount = 0;
            break;
          }
          expectedCount *= dim;
          expectedStride *= dim;
        }
        if (args.tensor.blob.byteLength !== expectedCount * 4) {
          throw new VivariumRpcError(
            VivariumErrorCodes.SharedMemoryError,
            "tensor byteLength does not match shape",
          );
        }
        const blob = ctx.pinLease(args.tensor.blob.leaseId);
        try {
          const offset = args.tensor.blob.offsetBytes;
          const byteLen = args.tensor.blob.byteLength;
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
      },
    )
    .command(
      "shm.alloc_text_blob",
      { params: { text: v.string() }, returns: v.blobRef() },
      (ctx, args) => {
        const bytes = enc.encode(args.text);
        const blob = ctx.allocBlob(bytes.byteLength);
        try {
          blob.writeBytes(bytes);
          return blob.descriptor!;
        } finally {
          blob.close();
        }
      },
    )
    .command(
      "shm.alloc_host_owned_blob",
      { params: { text: v.string() }, returns: v.blobRef() },
      (ctx, args) => {
        const bytes = enc.encode(args.text);
        // Passing ownerSessionId=0n keeps the lease alive after the guest closes its mapping.
        const blob = ctx.host.allocBlob(bytes.byteLength, false, 0n);
        try {
          blob.writeBytes(bytes);
          return blob.descriptor!;
        } finally {
          blob.close();
        }
      },
    )
    .query(
      "shm.read_text_blob",
      { params: { blob: v.blobRef() }, returns: v.string() },
      (ctx, args) => {
        const pinned = ctx.pinLease(args.blob.leaseId);
        try {
          const offset = args.blob.offsetBytes;
          const byteLen = args.blob.byteLength;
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
      },
    );
  return contract;
}

/**
 * Boots the E2E host, announces its endpoint/token as JSON on stdout, and waits for stdin EOF/newline.
 */
async function main(): Promise<void> {
  const state = new SceneState();
  const contract = buildContract(state);
  const args = process.argv.slice(2);
  if (args.length >= 2 && args[0] === "--emit-sdk") {
    contract.exportPythonSdk(args[1]);
    return;
  }

  const host = contract.createHost({ windowTitle: "E2E TypeScript Host" }, state);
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
