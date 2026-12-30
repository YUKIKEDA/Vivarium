---
sidebar_position: 10
---

# 型付きドメインエラー・進捗通知・協調キャンセルを実装する

Vivarium では、業務エラー・長時間処理の進捗報告・タイムアウトやキャンセル通知を型安全に扱えます。

## 1. ホスト言語で型付きドメインエラーを宣言・返却する

`union`（複数のエラー種別）または `struct`（単一構造化エラー）をメソッドのエラー型として宣言し、コード `-32002` と構造化 `error.data` JSON で返します。

| 言語 | 宣言方法 | 返却方法 |
| --- | --- | --- |
| Rust | `vivarium_union!` / `Result<T, StudioError>` | `Err(StudioError::InvalidText { reason: "...".into() })` |
| C# | `[VivariumUnion]` / `Throws = typeof(StudioError)` | `throw Fault(new StudioError.InvalidText("..."));` |
| C++20 | `VIVARIUM_UNION` / `Expected<T, StudioError>` | `return vivarium::Expected<Note, StudioError>::err(InvalidText{"..."});` |
| Go | `RegisterUnion` / `WithThrows[StudioError]()` | `return Note{}, contract.Fault(InvalidText{Reason: "..."}, "invalid text")` |
| TypeScript | `v.union(...)` / `throws: StudioErrorSchema` | `throw contract.fault(StudioErrorSchema, { kind: "InvalidText", reason: "..." });` |

## 2. Python 側で捕捉する

生成された `<ErrorType>Error` 例外クラスの `.detail` 属性に、デコード済みの型付きエラー値が入ります。

```python
try:
    app.note.add(text="   ")
except studio.StudioErrorError as exc:
    if isinstance(exc.detail, studio.StudioErrorInvalidText):
        print("入力エラー:", exc.detail.reason)
    elif isinstance(exc.detail, studio.StudioErrorLocked):
        print("ロックされています")
```

## 3. 進捗通知（`$/progress`）

### ホスト側

```rust
for i in 1..=steps {
    if ctx.is_cancelled() {
        return Err(RpcError::cancelled());
    }
    ctx.report_progress(i as f64 / steps as f64, Some(&format!("step {i}/{steps}")));
    // 重い処理...
}
```

### Python 側

```python
result = app.scene.slow_task(
    steps=5,
    step_ms=50,
    on_progress=lambda p, msg: print(f"{p:.0%} {msg}"),
)
```

## 4. タイムアウトと協調キャンセル

Python 側で `timeout=`（秒）を指定してタイムアウトすると、SDK は自動的に `$/cancelRequest` 通知をホストへ送信し、`TimeoutError` または `VivariumCancelledError` を送出します。

```python
import concurrent.futures

try:
    app.scene.slow_task(steps=50, step_ms=100, timeout=0.5)
except (concurrent.futures.TimeoutError, studio.VivariumCancelledError):
    print("タイムアウトによりキャンセルされました")
```

ホスト側のハンドラは言語ごとのキャンセルトークンを定期確認して早期終了します。

- Rust: `ctx.is_cancelled()`
- C#: `ctx.CancellationToken.ThrowIfCancellationRequested()`
- C++20: `ctx.is_cancelled()`
- Go: `ctx.Context().Err() != nil`
- TypeScript: `ctx.signal.aborted`
