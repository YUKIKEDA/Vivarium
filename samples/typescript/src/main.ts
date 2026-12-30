import { spawn } from "node:child_process";
import path from "node:path";
import { fileURLToPath } from "node:url";
import {
  VivariumHost,
  type TensorRef,
  type VivariumRequestContext,
  type VivariumTransactionHandler,
} from "@vivarium/host";
import {
  ENV_PREFIX,
  Events,
  SCHEMA_JSON,
  dispatchRequest,
  makeStudioErrorError,
  type Note,
  type StudioHandler,
} from "./generated/contract.gen.js";

const enc = new TextEncoder();

class SampleHandler implements StudioHandler, VivariumTransactionHandler {
  private nextId = 0;
  private notes: Note[] = [];
  private snapshot: { nextId: number; notes: Note[] } | null = null;

  noteAdd(ctx: VivariumRequestContext, text: string): Note {
    if (text.trim().length === 0) {
      throw makeStudioErrorError("invalid text", { kind: "InvalidText", reason: "text must not be empty" });
    }
    this.nextId += 1;
    const note: Note = { id: this.nextId, text };
    this.notes.push(note);
    ctx.host.publishEventJson(Events.NoteAdded, enc.encode(JSON.stringify(note)));
    return note;
  }

  noteList(_ctx: VivariumRequestContext): Note[] {
    return [...this.notes];
  }

  tensorAllocF32(ctx: VivariumRequestContext, count: number, fill: number): TensorRef {
    const t = ctx.allocTensor("f32", [count]);
    try {
      const vals = new Float32Array(count);
      vals.fill(fill);
      t.writeFloat32Array(vals);
      return t.descriptor!;
    } finally {
      t.close();
    }
  }

  tensorSumF32(ctx: VivariumRequestContext, tensor: TensorRef): number {
    const pin = ctx.pinLease(tensor.blob.leaseId);
    try {
      const bytes = pin.readBytes();
      const floats = new Float32Array(bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength));
      let sum = 0;
      for (const f of floats) sum += f;
      return sum;
    } finally {
      pin.close();
    }
  }

  begin(): void {
    this.snapshot = { nextId: this.nextId, notes: [...this.notes] };
  }
  commit(): void {
    this.snapshot = null;
  }
  rollback(): void {
    if (this.snapshot) {
      this.nextId = this.snapshot.nextId;
      this.notes = this.snapshot.notes;
      this.snapshot = null;
    }
  }
}

async function main(): Promise<void> {
  const handler = new SampleHandler();
  const host = new VivariumHost(
    SCHEMA_JSON,
    (ctx, method, payload) => dispatchRequest(handler, ctx, method, payload),
    { windowTitle: "Vivarium TypeScript Sample" },
    handler,
  );
  host.start();

  const samplesDir = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..", "..");
  const py = process.env.PYTHON || "python";
  const child = spawn(py, [path.join(samplesDir, "plugins", "demo.py")], {
    stdio: "inherit",
    env: {
      ...process.env,
      [`${ENV_PREFIX}_PIPE`]: host.endpoint,
      [`${ENV_PREFIX}_TOKEN`]: host.authToken,
      PYTHONPATH: path.join(samplesDir, "generated", "python"),
    },
  });
  const code = await new Promise<number>((resolve) => {
    child.once("exit", (c) => resolve(c ?? 1));
  });
  await host.dispose();
  process.exit(code);
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
