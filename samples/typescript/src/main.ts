import { spawn } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";
import {
  VivariumContract,
  VivariumErrorCodes,
  VivariumRpcError,
  v,
  type Infer,
  type VivariumTransactionHandler,
} from "@vivarium/host";

/** Note DTO schema exposed directly from TypeScript. */
const NoteSchema = v.struct("Note", {
  id: v.i32(),
  text: v.string(),
});

/** Inferred note type. */
type Note = Infer<typeof NoteSchema>;

/** Tagged union domain error schema returned when adding invalid notes. */
const StudioErrorSchema = v.union("StudioError", {
  InvalidText: { reason: v.string() },
});

/**
 * In-memory Studio note store implementing transaction lifecycle hooks.
 */
class SampleState implements VivariumTransactionHandler {
  /** Monotonic note identifier counter. */
  nextId = 0;
  /** Current list of stored notes. */
  notes: Note[] = [];
  /** Saved state snapshot captured while a transaction is active. */
  private snapshot: { nextId: number; notes: Note[] } | null = null;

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
 * Starts the TypeScript Vivarium sample host, exports the Python SDK, spawns `demo.py`, and cleans up.
 */
async function main(): Promise<void> {
  const state = new SampleState();
  const contract = new VivariumContract("studio");
  contract
    .event("note.added", NoteSchema, "Fired when a note is added.")
    .command(
      "note.add",
      { params: { text: v.string() }, returns: NoteSchema, throws: StudioErrorSchema },
      (ctx, args) => {
        if (args.text.trim().length === 0) {
          throw contract.fault(
            StudioErrorSchema,
            { kind: "InvalidText", reason: "text must not be empty" },
            "invalid text",
          );
        }
        state.nextId += 1;
        const note: Note = { id: state.nextId, text: args.text };
        state.notes.push(note);
        contract.publishEvent(ctx.host, "note.added", note);
        return note;
      },
    )
    .query("note.list", { params: {}, returns: v.list(NoteSchema) }, () => [...state.notes])
    .command(
      "tensor.alloc_f32",
      { params: { count: v.i64(), fill: v.f32() }, returns: v.tensorRef() },
      (ctx, args) => {
        const t = ctx.allocTensor("f32", [args.count]);
        try {
          const vals = new Float32Array(Number(args.count));
          vals.fill(args.fill);
          t.writeFloat32Array(vals);
          return t.descriptor!;
        } finally {
          // Release only the local native pin; the guest session retains the lease.
          t.close();
        }
      },
    )
    .query(
      "tensor.sum_f32",
      { params: { tensor: v.tensorRef() }, returns: v.f64() },
      (ctx, args) => {
        const pin = ctx.pinLease(args.tensor.blob.leaseId);
        try {
          const offset = args.tensor.blob.offsetBytes;
          const byteLen = args.tensor.blob.byteLength;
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
      },
    );

  const sdkDir = fs.mkdtempSync(path.join(os.tmpdir(), "vivarium_ts_sdk_"));
  let code = 1;
  let host: ReturnType<VivariumContract["createHost"]> | null = null;
  try {
    contract.exportPythonSdk(sdkDir);
    host = contract.createHost({ windowTitle: "Vivarium TypeScript Sample" }, state);
    host.start();
    // Pass the live pipe path, auth token, and exported Python SDK directory to the child guest.
    const samplesDir = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..", "..");
    const py = process.env.PYTHON || "python";
    const child = spawn(py, [path.join(samplesDir, "plugins", "demo.py")], {
      stdio: "inherit",
      env: {
        ...process.env,
        STUDIO_PIPE: host.endpoint,
        STUDIO_TOKEN: host.authToken,
        PYTHONPATH: sdkDir,
      },
    });
    code = await new Promise<number>((resolve, reject) => {
      child.once("error", reject);
      child.once("exit", (c) => resolve(c ?? 1));
    });
  } finally {
    if (host) {
      await host.dispose();
    }
    fs.rmSync(sdkDir, { recursive: true, force: true });
  }
  process.exit(code);
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
