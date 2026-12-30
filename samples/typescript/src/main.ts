import { spawn } from "node:child_process";
import path from "node:path";
import { fileURLToPath } from "node:url";
import {
  VivariumErrorCodes,
  VivariumHost,
  VivariumRpcError,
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

/**
 * Shared UTF-8 encoder for publishing JSON event payloads.
 */
const enc = new TextEncoder();

/**
 * In-memory Studio contract handler and transaction state manager for the sample host.
 */
class SampleHandler implements StudioHandler, VivariumTransactionHandler {
  /** Monotonic note identifier counter. */
  private nextId = 0;
  /** Current list of stored notes. */
  private notes: Note[] = [];
  /** Saved state snapshot captured while a transaction is active. */
  private snapshot: { nextId: number; notes: Note[] } | null = null;

  /**
   * Appends a new note and broadcasts a `NoteAdded` event to connected guests.
   *
   * @param ctx - Active request context used to publish the broadcast event.
   * @param text - Non-empty note body text.
   * @returns Newly created note record.
   */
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

  /**
   * Returns a shallow copy of all stored notes.
   *
   * @param _ctx - Active request context (unused).
   * @returns Array snapshot of current notes.
   */
  noteList(_ctx: VivariumRequestContext): Note[] {
    return [...this.notes];
  }

  /**
   * Allocates a 1D `f32` shared-memory tensor and initializes all elements to `fill`.
   *
   * @param ctx - Active request context owning the allocated session-scoped tensor.
   * @param count - Number of 32-bit float elements to allocate (`i64`).
   * @param fill - Constant value written to every element.
   * @returns Wire descriptor passed back to the Python guest.
   */
  tensorAllocF32(ctx: VivariumRequestContext, count: bigint, fill: number): TensorRef {
    const t = ctx.allocTensor("f32", [count]);
    try {
      const vals = new Float32Array(Number(count));
      vals.fill(fill);
      t.writeFloat32Array(vals);
      return t.descriptor!;
    } finally {
      // Release only the local native pin; the guest session retains the lease.
      t.close();
    }
  }

  /**
   * Pins an existing `f32` tensor lease, validates offset/length bounds, and sums its elements.
   *
   * @param ctx - Active request context used to pin the lease.
   * @param tensor - Tensor descriptor referencing the lease slice to read.
   * @returns Double-precision sum of all `f32` elements.
   */
  tensorSumF32(ctx: VivariumRequestContext, tensor: TensorRef): number {
    const pin = ctx.pinLease(tensor.blob.leaseId);
    try {
      const offset = tensor.blob.offsetBytes;
      const byteLen = tensor.blob.byteLength;
      if (
        !Number.isInteger(offset) ||
        !Number.isInteger(byteLen) ||
        offset < 0 ||
        byteLen < 0 ||
        offset > pin.byteLength - byteLen ||
        byteLen % 4 !== 0
      ) {
        throw new VivariumRpcError(
          VivariumErrorCodes.SharedMemoryError,
          "tensor ref offset_bytes/byte_length exceeds pinned lease bounds",
        );
      }
      const bytes = pin.readBytes().subarray(offset, offset + byteLen);
      // Copy into an aligned buffer slice before constructing the Float32Array view.
      const floats = new Float32Array(bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength));
      let sum = 0;
      for (const f of floats) sum += f;
      return sum;
    } finally {
      pin.close();
    }
  }

  /**
   * Captures a rollback snapshot of notes and the ID counter.
   */
  begin(): void {
    this.snapshot = { nextId: this.nextId, notes: [...this.notes] };
  }

  /**
   * Discards the rollback snapshot after transaction commit.
   */
  commit(): void {
    this.snapshot = null;
  }

  /**
   * Restores notes and the ID counter from the active rollback snapshot.
   */
  rollback(): void {
    if (this.snapshot) {
      this.nextId = this.snapshot.nextId;
      this.notes = this.snapshot.notes;
      this.snapshot = null;
    }
  }
}

/**
 * Starts the TypeScript Vivarium sample host, spawns `demo.py`, and cleans up on exit.
 */
async function main(): Promise<void> {
  const handler = new SampleHandler();
  const host = new VivariumHost(
    SCHEMA_JSON,
    (ctx, method, payload) => dispatchRequest(handler, ctx, method, payload),
    { windowTitle: "Vivarium TypeScript Sample" },
    handler,
  );
  host.start();
  let code = 1;
  try {
    // Pass the generated pipe path, auth token, and Python SDK directory to the child guest.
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
    code = await new Promise<number>((resolve, reject) => {
      child.once("error", reject);
      child.once("exit", (c) => resolve(c ?? 1));
    });
  } finally {
    await host.dispose();
  }
  process.exit(code);
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
