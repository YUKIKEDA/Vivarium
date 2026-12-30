---
sidebar_position: 10
---

# 型付きドメインエラー・進捗通知・協調キャンセルを実装する

Vivarium では、業務エラー・長時間処理の進捗報告・タイムアウトやキャンセル通知を型安全に扱えます。

## 1. `.viv` で型付きドメインエラーを宣言する

`throws <Type>` には `union`（複数のエラー種別）または `struct`（単一構造化エラー）を指定できます。

```text
union StudioError {
    InvalidText { reason: string },
    Locked,
}

struct QuotaError {
    limit: i64,
    requested: i64,
}

namespace note {
    command add(text: string) -> Note throws StudioError;
    query check_quota(requested: i64) -> i64 throws QuotaError;
}
```

## 2. ホスト側からドメインエラーを返す

| 言語 | 返却方法 |
| --- | --- |
| Rust | `Err(StudioError::InvalidText { reason: "...".into() })` |
| C# | `throw new VivariumDomainException<StudioError>("invalid text", err, StudioContract.EncodeJson(err, (w, v) => v.WriteJson(w)));` |
| C++20 | `return vivarium::Expected<Note, StudioError>::err(studio::StudioErrorInvalidText{"..."});` |
| Go | `return gen.Note{}, gen.NewStudioErrorError("invalid text", gen.StudioErrorInvalidText{Reason: "..."})` |
| TypeScript | `throw makeStudioErrorError("invalid text", { kind: "InvalidText", reason: "..." });` |

## 3. Python 側で捕捉する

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

## 4. 進捗通知（`$/progress`）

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

## 5. タイムアウトと協調キャンセル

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
