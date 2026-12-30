---
sidebar_position: 1
---

# 最初の Python プラグインを動かす

このチュートリアルでは、`.viv` スキーマから型付きコントラクトと Python ゲスト SDK を生成し、別プロセスの Python スクリプトからホストアプリを操作するまでを順を追って体験します。

## 前提条件

- **Rust toolchain**（`vivarium` CLI およびホスト実行用）
- **Python 3.11 以上**（生成される Python SDK 自体は標準ライブラリのみで動作します）
- 任意の追加ホスト環境: .NET 8 SDK（C# サンプル）、CMake 3.20+ と C++20 コンパイラ（C++20 サンプル）、Go 1.25+（Go サンプル）、Node.js 22+（TypeScript サンプル）

## 全体の流れ

Vivarium は「コード生成」と「実行時のアウトオブプロセス IPC 通信」の 2 段階で動作します。

```mermaid
sequenceDiagram
  participant CLI as vivarium codegen
  participant Host as ホストアプリ
  participant Py as Python ゲスト

  Note over CLI,Py: 1. 開発時: 単一の .viv から 6 言語の契約を生成
  CLI->>Host: 生成コントラクト (Handler / Dispatch)
  CLI->>Py: 生成 Python SDK (.py / .pyi)

  Note over Host,Py: 2. 起動時: IPC リスナー開始とゲスト起動
  Host->>Host: host.start() で Named Pipe / UDS 待機
  Host->>Py: STUDIO_PIPE / STUDIO_TOKEN / PYTHONPATH を渡して起動

  Note over Host,Py: 3. 実行時: ハンドシェイク認証と型付き RPC
  Py->>Host: studio.connect() (rpc.handshake)
  Host-->>Py: 認証完了
  Py->>Host: app.note.add(text="Hello")
  Host->>Host: StudioHandler.note_add() 実行
  Host-->>Py: Note 型で応答
```

## 1. `vivarium.toml` と `.viv` スキーマを確認する

リポジトリ同梱の [`samples/shared/vivarium.toml`](https://github.com/YUKIKEDA/Vivarium/blob/main/samples/shared/vivarium.toml) と [`samples/shared/studio.viv`](https://github.com/YUKIKEDA/Vivarium/blob/main/samples/shared/studio.viv) を使用します。

```toml
# samples/shared/vivarium.toml
[package]
name = "studio"
version = "0.1.0"
env_prefix = "STUDIO"
app_folder = "vivarium_studio_sample"
schema = "studio.viv"

[codegen.python]
out_dir = "../generated/python"

[codegen.rust]
out_dir = "../rust/src/generated"

[codegen.csharp]
out_dir = "../csharp/Generated"
namespace = "Studio.Generated"
```

```text
// samples/shared/studio.viv
/// Note entity shared across all 5 host sample implementations.
struct Note {
    id: i32,
    text: string,
}

/// Typed domain error returned when adding invalid notes.
union StudioError {
    InvalidText { reason: string },
}

/// Note management namespace.
namespace note {
    /// Adds a note and broadcasts `note.added`.
    command add(text: string) -> Note throws StudioError;

    /// Lists all notes.
    query list() -> List<Note>;

    /// Fired when a note is added.
    event added(Note);
}
```

`.viv` に記述した `///` ドキュメントコメントは、Python SDK の Google スタイル docstring や各ホスト言語の Rustdoc / XML ドキュメント / Doxygen / Go doc / TSDoc へそのまま反映されます。

## 2. スキーマを検証してコードを生成する

次のコマンドで契約の整合性チェックとコード生成を実行します。

```bash
cargo run -p vivarium-cli -- schema check --config samples/shared/vivarium.toml
cargo run -p vivarium-cli -- codegen --config samples/shared/vivarium.toml
```

これで `samples/generated/python/studio/` に Python ゲスト SDK が、`samples/rust/src/generated/mod.rs` などに各ホスト言語のコントラクトが出力されます。

## 3. ホストハンドラを実装する

生成されたハンドラインターフェースを実装し、リクエストをディスパッチします。

### Rust の例

```rust
use generated::{Note, StudioError, StudioHandler, events};
use vivarium::{RequestContext, RpcError};

impl StudioHandler for Handler {
    fn note_add(&mut self, ctx: &RequestContext<'_>, text: String) -> Result<Note, StudioError> {
        if text.trim().is_empty() {
            return Err(StudioError::InvalidText {
                reason: "text must not be empty".to_string(),
            });
        }
        let mut st = self.state.lock().unwrap();
        st.next_id += 1;
        let note = Note { id: st.next_id, text };
        st.notes.push(note.clone());
        drop(st);
        let ev = serde_json::to_vec(&note).unwrap();
        let _ = ctx.host.publish_event(events::NOTE_ADDED, &ev);
        Ok(note)
    }

    fn note_list(&mut self, _ctx: &RequestContext<'_>) -> Result<Vec<Note>, RpcError> {
        Ok(self.state.lock().unwrap().notes.clone())
    }
    // tensor_* は次のチュートリアルで扱います
}
```

### C# の例

```csharp
sealed class SampleHandler : IStudioHandler
{
    private readonly object _gate = new();
    private int _nextId;
    private readonly List<Note> _notes = [];

    public Task<Note> NoteAddAsync(VivariumRequestContext ctx, string text)
    {
        if (string.IsNullOrWhiteSpace(text))
        {
            StudioError err = new StudioError.InvalidText("text must not be empty");
            throw new VivariumDomainException<StudioError>(
                "invalid text",
                err,
                StudioContract.EncodeJson(err, (w, v) => v.WriteJson(w)));
        }
        Note note;
        lock (_gate)
        {
            _nextId++;
            note = new Note(_nextId, text);
            _notes.Add(note);
        }
        ctx.Host.PublishEventJson(
            StudioContract.Events.NoteAdded,
            StudioContract.EncodeJson(note, (w, v) => v.WriteJson(w)));
        return Task.FromResult(note);
    }

    public Task<List<Note>> NoteListAsync(VivariumRequestContext ctx)
    {
        lock (_gate) return Task.FromResult<List<Note>>([.. _notes]);
    }
}
```

## 4. Python プラグインから接続して呼び出す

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

## 5. サンプルを実行して動作を確認する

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
