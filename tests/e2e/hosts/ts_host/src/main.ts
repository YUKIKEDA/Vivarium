import readline from "node:readline";
import {
  VivariumHost,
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

const enc = new TextEncoder();
const dec = new TextDecoder();

class SceneState implements VivariumTransactionHandler {
  private nextId = 0;
  private entities: SceneEntity[] = [];
  private snapshot: { nextId: number; entities: SceneEntity[] } | null = null;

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
    return { entity, eventJson: enc.encode(JSON.stringify(ev)) };
  }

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

  list(): SceneEntity[] {
    return this.entities.map((e) => ({ ...e, pos: { ...e.pos }, tags: [...e.tags], meta: { ...e.meta } }));
  }

  begin(_txId: bigint, _label: string): void {
    this.snapshot = { nextId: this.nextId, entities: this.list() };
  }

  commit(_txId: bigint): void {
    this.snapshot = null;
  }

  rollback(_txId: bigint): void {
    if (this.snapshot) {
      this.nextId = this.snapshot.nextId;
      this.entities = this.snapshot.entities;
      this.snapshot = null;
    }
  }
}

class E2eHandler implements E2eAppHandler {
  constructor(private readonly state: SceneState) {}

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

  sceneMoveEntity(_ctx: VivariumRequestContext, id: number, dx: number, dy: number): SceneEntity {
    return this.state.move(id, dx, dy);
  }

  sceneListEntities(_ctx: VivariumRequestContext): SceneEntity[] {
    return this.state.list();
  }

  async sceneSlowTask(ctx: VivariumRequestContext, steps: number, stepMs: number): Promise<number> {
    const total = Math.max(steps, 1);
    const ms = Math.max(stepMs, 1);
    for (let i = 0; i < total; i += 1) {
      await delayAbortable(ms, ctx.signal);
      ctx.reportProgress((i + 1) / total, `step ${i + 1}`);
    }
    return total;
  }

  sceneEchoBytes(_ctx: VivariumRequestContext, data: Uint8Array): Uint8Array {
    return data;
  }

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

  sceneCheckQuota(_ctx: VivariumRequestContext, requested: number, tags: string[]): number {
    const LIMIT = 9007199254740993;
    if (requested > LIMIT) {
      throw makeQuotaErrorError("domain error", { limit: LIMIT, requested });
    }
    return requested + tags.length;
  }

  shmAllocMatrix(ctx: VivariumRequestContext, rows: number, cols: number, fillValue: number): TensorRef {
    const tensor = ctx.allocTensor("f32", [rows, cols]);
    try {
      const vals = new Float32Array(rows * cols);
      vals.fill(fillValue);
      tensor.writeFloat32Array(vals);
      return tensor.descriptor!;
    } finally {
      tensor.close();
    }
  }

  shmAllocReadonlyMatrix(ctx: VivariumRequestContext, rows: number, cols: number, fillValue: number): TensorRef {
    const tensor = ctx.allocTensor("f32", [rows, cols], true);
    try {
      const vals = new Float32Array(rows * cols);
      vals.fill(fillValue);
      tensor.writeFloat32Array(vals);
      return tensor.descriptor!;
    } finally {
      tensor.close();
    }
  }

  shmSumTensor(ctx: VivariumRequestContext, tensor: TensorRef): number {
    const blob = ctx.pinLease(tensor.blob.leaseId);
    try {
      if (tensor.blob.byteLength < 0 || tensor.blob.byteLength > blob.byteLength) {
        throw new Error("tensor ref exceeds pinned lease bounds");
      }
      const bytes = blob.readBytes().subarray(0, tensor.blob.byteLength);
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

  shmAllocHostOwnedBlob(ctx: VivariumRequestContext, text: string): BlobRef {
    const bytes = enc.encode(text);
    const blob = ctx.host.allocBlob(bytes.byteLength, false, 0n);
    try {
      blob.writeBytes(bytes);
      return blob.descriptor!;
    } finally {
      blob.close();
    }
  }

  shmReadTextBlob(ctx: VivariumRequestContext, blob: BlobRef): string {
    const pinned = ctx.pinLease(blob.leaseId);
    try {
      if (blob.byteLength < 0 || blob.byteLength > pinned.byteLength) {
        throw new Error("blob ref exceeds pinned lease bounds");
      }
      return dec.decode(pinned.readBytes().subarray(0, blob.byteLength));
    } finally {
      pinned.close();
    }
  }
}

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
    const onAbort = () => {
      clearTimeout(timer);
      const err = new Error("aborted");
      err.name = "AbortError";
      reject(err);
    };
    signal.addEventListener("abort", onAbort, { once: true });
  });
}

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
