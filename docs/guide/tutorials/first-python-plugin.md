---
sidebar_position: 1
---

# 最初の Python プラグインを動かす

このチュートリアルでは、ホスト言語上で型付きコントラクトを定義して Python ゲスト SDK を出力し、別プロセスの Python スクリプトからホストアプリを操作するまでを順を追って体験します。

## 前提条件

- **Rust toolchain**（`samples/rust` および `vivarium_ffi` ビルド用）
- **Python 3.11 以上**（生成される Python SDK 自体は標準ライブラリのみで動作します）
- 任意の追加ホスト環境: .NET 8 SDK（C# サンプル）、CMake 3.20+ と C++20 コンパイラ（C++20 サンプル）、Go 1.25+（Go サンプル）、Node.js 22+（TypeScript サンプル）

## 全体の流れ

```mermaid
sequenceDiagram
  participant Host as ホストアプリ (契約定義)
  participant Gen as vivarium_python_export_sdk
  participant Py as Python ゲスト

  Note over Host,Gen: 1. 契約から Python SDK を出力
  Host->>Gen: export_python_sdk(out_dir)
  Gen-->>Py: studio/__init__.py / _models.py / py.typed

  Note over Host,Py: 2. 起動時: IPC リスナー開始とゲスト起動
  Host->>Host: host.start() で Named Pipe / UDS 待機
  Host->>Py: STUDIO_PIPE / STUDIO_TOKEN / PYTHONPATH を渡して起動

  Note over Host,Py: 3. 実行時: ハンドシェイク認証と型付き RPC
  Py->>Host: studio.connect() (rpc.handshake)
  Host-->>Py: 認証完了
  Py->>Host: app.note.add(text="Hello")
  Host-->>Py: Note 型で応答
```

## 1. ホスト側でデータ型と契約を定義する

リポジトリ同梱の [`samples/rust/src/main.rs`](https://github.com/YUKIKEDA/Vivarium/blob/main/samples/rust/src/main.rs) では、マクロと `Contract<Handler>` で `studio` 契約を定義します。

```rust
use vivarium::{
    arg, vivarium_struct, vivarium_union, Contract, RequestContext, VivariumType,
};

vivarium_struct! {
    /// Note entity exposed directly from Rust.
    pub struct Note {
        /// Unique integer identifier assigned by the host.
        pub id: i32,
        /// UTF-8 note body text.
        pub text: String,
    }
}

vivarium_union! {
    /// Typed domain error returned when adding invalid notes.
    pub enum StudioError {
        /// Indicates blank or whitespace-only note text.
        InvalidText {
            /// Human-readable validation failure reason.
            reason: String,
        },
    }
}
```

## 2. ハンドラと Python SDK 出力を組み込む

`Contract<Handler>` にメソッド・イベントを登録し、`export_python_sdk` で Python ゲスト SDK を出力します。

```rust
let contract = Contract::<Handler>::new("studio")
    .event::<Note>("note.added", "Fired when a note is added.")
    .command1("note.add", (arg::<String>("text"),), |h, ctx, text| {
        h.note_add(ctx, text)
    })
    .query0("note.list", (), |h, _ctx| h.note_list());

contract.export_python_sdk(&sdk_dir)?;
```

C#・C++20・Go・TypeScript でも各言語のネイティブ API で同じ `studio` 契約を定義できます。各言語のコード例はハウツーガイドを参照してください。

## 3. Python プラグインから接続して呼び出す

生成された `studio` パッケージは環境変数（`STUDIO_PIPE` と `STUDIO_TOKEN`）または起動中セッション探索を使って自動的に接続します。

```python
import studio

with studio.connect() as app:
    with app.transaction("SeedNotes"):
        app.note.add(text="Hello from Vivarium")
        app.note.add(text="Batch transaction committed")

    notes = app.note.list()
    assert len(notes) == 2

    try:
        app.note.add(text="   ")
    except studio.StudioErrorError as exc:
        assert isinstance(exc.detail, studio.StudioErrorInvalidText)
```

## 4. サンプルを実行して動作を確認する

```bash
cargo run --manifest-path samples/rust/Cargo.toml
```

次の 1 行が表示されれば成功です。

```text
STUDIO_DEMO_OK notes=2 sum=20.0
```

他のホスト言語で試す場合は、先に `cargo build --release -p vivarium-ffi` を実行したうえで、各言語のハウツーガイドを参照してください。

## 次のステップ

- [トランザクション・イベント・共有メモリを使う](transactions-events-and-tensors.md)
- [内蔵スクリプトランナーで Python を監視実行する](../how-to/embed-python-script-runner.md)
- [起動中のアプリへ VS Code や Jupyter から接続する](../how-to/attach-from-vscode-or-jupyter.md)
