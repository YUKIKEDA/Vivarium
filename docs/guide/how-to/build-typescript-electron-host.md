---
sidebar_position: 5
---

# TypeScript / Node.js / Electron ホストを構築・組み込む

`@vivarium/host`（`bindings/typescript`）は `koffi` を用いた順方向 FFI のみで動作する Node.js / Electron 向けバインディングです。`vivarium_host_wait_event` をワーカースレッド上で非同期実行するため、Node.js や Electron メインプロセスのイベントループをブロックしません。

## 前提条件

- Node.js 22 以上（または Electron）
- ビルド済みの `vivarium_ffi` 共有ライブラリ（`cargo build --release -p vivarium-ffi`）

## 1. ビルドと依存関係

```bash
cd bindings/typescript
npm ci
npm run build
```

利用側の `package.json` から `@vivarium/host` を参照し、`vivarium.toml` に `[codegen.typescript]` を追加します。

```toml
[codegen.typescript]
out_dir = "../typescript/src/generated"
```

## 2. ハンドラを実装する

```ts
import {
  VivariumHost,
  type TensorRef,
  type VivariumRequestContext,
  type VivariumTransactionHandler,
} from "@vivarium/host";
import {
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
      throw makeStudioErrorError("invalid text", {
        kind: "InvalidText",
        reason: "text must not be empty",
      });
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

  begin(): void { this.snapshot = { nextId: this.nextId, notes: [...this.notes] }; }
  commit(): void { this.snapshot = null; }
  rollback(): void {
    if (this.snapshot) {
      this.nextId = this.snapshot.nextId;
      this.notes = this.snapshot.notes;
      this.snapshot = null;
    }
  }
}
```

## 3. Electron (V8 Sandbox) での共有メモリ利用

Electron の V8 Sandbox では生ポインタを外部 `ArrayBuffer` として直接ラップできません。`@vivarium/host` の `SharedBlob` / `SharedTensor` が提供する `readBytes()`・`writeBytes()`・`readFloat32Array()`・`writeFloat32Array()` を使えば、Sandbox 制約下でも安全に読み書きできます。

## 4. 起動と終了処理

```ts
const host = new VivariumHost(
  SCHEMA_JSON,
  (ctx, method, payload) => dispatchRequest(handler, ctx, method, payload),
  { windowTitle: "Vivarium TypeScript App", enableSessionDiscovery: true },
  handler,
);
host.start();

// アプリ終了時は進行中の Promise 完了を待ってから破棄する
await host.dispose();
```

`ctx.signal`（`AbortSignal`）は Python ゲストの `timeout=` や `$/cancelRequest` 送信時に abort されます。

## サンプルの実行

```bash
cd samples/typescript
npm ci
npm run build
node dist/main.js
```

- サンプル全体: `samples/typescript/src/main.ts`
- API 詳細: [TypeScript API リファレンス](../reference/api/typescript-sdk.md)
