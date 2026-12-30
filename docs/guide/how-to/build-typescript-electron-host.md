---
sidebar_position: 5
---

# TypeScript / Node.js / Electron ホストを構築・組み込む

`@vivarium/host`（`bindings/typescript`）は `koffi` を用いた順方向 FFI のみで動作する Node.js / Electron 向けバインディングです。`vivarium_host_wait_event` をワーカースレッド上で非同期実行するため、Node.js や Electron メインプロセスのイベントループをブロックしません。

## 前提条件

- Node.js 22 以上（または Electron）
- ビルド済みの `vivarium_ffi` 共有ライブラリ（`cargo build --release -p vivarium-ffi`）

## 1. ビルド・パッケージ化とネイティブライブラリ解決

```bash
cd bindings/typescript
npm ci
npm run build
# prebuilds/<platform>-<arch>/ へ vivarium_ffi を配置して tarball を作成
npm run stage:prebuild
npm pack
```

利用側の `package.json` から `@vivarium/host` をインストールすると、実行時に次の順序で `vivarium_ffi` を探索します。

1. 環境変数 `VIVARIUM_FFI_LIB`
2. 環境変数 `VIVARIUM_FFI_LIB_DIR`
3. オプションのプラットフォームパッケージ `@vivarium/ffi-<platform>-<arch>`
4. パッケージ同梱の `prebuilds/<platform>-<arch>/`
5. エントリーポイント直下およびカレントディレクトリ
6. モノレポ構成の `target/{release,debug}/`
7. OS 標準の動的ライブラリ探索パス

## 2. `VivariumContract` と `v.*` ビルダーで契約を定義する

`v.struct`・`v.union`・`v.enum`・`v.i64`（`bigint` 精度保持）・`v.bytes`（`Uint8Array` + Base64 変換）で型安全に契約を宣言し、`contract.exportPythonSdk(outDir)` で Python ゲスト SDK を出力します。

```ts
import {
  VivariumContract,
  v,
  type Infer,
  type VivariumTransactionHandler,
} from "@vivarium/host";

const NoteSchema = v.struct("Note", {
  id: v.i32(),
  text: v.string(),
});
type Note = Infer<typeof NoteSchema>;

const StudioErrorSchema = v.union("StudioError", {
  InvalidText: { reason: v.string() },
});

const contract = new VivariumContract("studio");
contract.event("note.added", NoteSchema, "Fired when a note is added.");

let nextId = 0;
let notes: Note[] = [];
let snapshot: { nextId: number; notes: Note[] } | null = null;

contract.command(
  "note.add",
  {
    params: { text: v.string() },
    returns: NoteSchema,
    throws: StudioErrorSchema,
  },
  (ctx, { text }) => {
    if (text.trim().length === 0) {
      throw contract.fault(
        StudioErrorSchema,
        { kind: "InvalidText", reason: "text must not be empty" },
        "invalid text",
      );
    }
    nextId += 1;
    const note: Note = { id: nextId, text };
    notes.push(note);
    contract.publishEvent(ctx.host, "note.added", note);
    return note;
  },
);

contract.query("note.list", { params: {}, returns: v.list(NoteSchema) }, () => [...notes]);

contract.command(
  "tensor.alloc_f32",
  { params: { count: v.i64(), fill: v.f32() }, returns: v.tensorRef() },
  (ctx, { count, fill }) => {
    const t = ctx.allocTensor("f32", [count]);
    try {
      const vals = new Float32Array(Number(count));
      vals.fill(fill);
      t.writeFloat32Array(vals);
      return t.descriptor!;
    } finally {
      t.close();
    }
  },
);

contract.exportPythonSdk("./sdk_out");
```

## 3. Electron (V8 Sandbox) での共有メモリ利用

Electron の V8 Sandbox では生ポインタを外部 `ArrayBuffer` として直接ラップできません。`@vivarium/host` の `SharedBlob` / `SharedTensor` が提供する `readBytes()`・`writeBytes()`・`readFloat32Array()`・`writeFloat32Array()` を使えば、Sandbox 制約下でも安全に読み書きできます。

## 4. 起動と終了処理

```ts
const txHandler: VivariumTransactionHandler = {
  begin: () => { snapshot = { nextId, notes: [...notes] }; },
  commit: () => { snapshot = null; },
  rollback: () => {
    if (snapshot) {
      nextId = snapshot.nextId;
      notes = snapshot.notes;
      snapshot = null;
    }
  },
};

const host = contract.createHost(
  { windowTitle: "Vivarium TypeScript App", enableSessionDiscovery: true },
  txHandler,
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
