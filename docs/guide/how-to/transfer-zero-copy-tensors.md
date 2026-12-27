---
sidebar_position: 5
---

# 共有メモリで大容量テンソルをゼロコピー転送する

画像・メッシュ頂点・数値フィールドなどの大容量配列を、JSON シリアライズやコピーを一切行わずに C# ホストと Python（`memoryview` / `numpy.ndarray`）間で共有する手順です。

## 1. C# ホスト側で共有メモリを割り当てる

RPC ハンドラ（`IVivariumDispatcherBridge`）内で `host.SharedMemory.Allocate(...)` または `CreateFromSpan(...)` を呼び、`lease.Descriptor`（`TensorRef`）を Python へ返します。

```csharp
using Vivarium.Abstractions;
using Vivarium.Runtime.SharedMemory;

// 例: 1024 x 1024 の float64 配列（読み書き可）を確保
VivariumMemoryLease lease = host.SharedMemory.Allocate(
    dtype: "f64",
    shape: [rows, cols],
    clientReadOnly: false);

Span<double> span = lease.AsSpan<double>();
span.Fill(initialValue);
lease.Flush();
return lease.Descriptor;
```

既に手元の `ReadOnlySpan<T>` をコピーして渡す場合は `CreateFromSpan` が便利です。

```csharp
ReadOnlySpan<float> vertices = GetVertices();
VivariumMemoryLease lease = host.SharedMemory.CreateFromSpan(
    vertices,
    dtype: "f32",
    shape: [vertices.Length / 3, 3],
    clientReadOnly: true);
```

- RPC ディスパッチ中に `ownerSessionId` を省略すると、`AsyncLocal` 経由で現在のクライアントセッション ID が自動記録され、クライアントが異常切断した際に自動解放されます。
- ホスト全体で共有したい場合は、`ownerSessionId` にセッション外の識別子を指定するか、`VivariumSharedMemoryArena` を直接管理します。

## 2. Python 側でゼロコピー参照する

`with app.open_tensor(ref) as tensor:` で開き、`as_numpy()`（NumPy 必須）または `as_memoryview()`（標準ライブラリのみ）を使います。

```python
with app.open_tensor(ref) as tensor:
    # 標準ライブラリ memoryview での参照
    mv = tensor.as_memoryview()
    first_val = mv[0, 0]
    del mv  # close() 前にローカル参照を解放すること

    # NumPy ndarray でのゼロコピー参照
    arr = tensor.as_numpy()
    arr *= 2.0
    tensor.flush()
    del arr
```

`with` ブロックを抜けてもデータを保持したい場合は、コピーを返す `tensor.copy_to_numpy()` を使用します。

## 3. 2 GiB 超（`byteLength > int.MaxValue`）の扱い

- `TensorRef.ByteLength` は `long` であり、`VivariumSharedMemoryArena.Allocate` は内部で 1 GiB 以下のチャンク単位でゼロクリアするため、2 GiB を超える確保でも `InvalidOperationException` を起こしません。
- C# の `Span<T>` は `int.MaxValue` バイト上限があるため、2 GiB 超のバッファへアクセスするときは `AsByteSpan()` / `AsSpan<T>()` ではなく `lease.NativePointer`（`nint`）を使用してください。
- `Allocate()` 内で例外が発生した場合、確保済みの `FileStream` / `MemoryMappedFile` / `MemoryMappedViewAccessor` / バッキングファイルはすべて自動破棄・削除されます。Python 側 `SharedTensor.__init__` でも `mmap.mmap()` 失敗時に開いたファイルを確実に閉じます。

## 4. リースの寿命と解放

```mermaid
stateDiagram-v2
  [*] --> Pinned: Allocate / CreateFromSpan (AsyncLocal で OwnerSessionId 記録)
  Pinned --> Mapped: Python open_tensor(ref) で mmap マップ
  Mapped --> Released: with 終了 (auto_release=True) で rpc.shm.release
  Mapped --> Pinned: auto_release=False でローカル mmap のみ close
  Pinned --> Released: release_tensor(lease_id) 明示呼び出し
  Pinned --> Released: クライアント切断時に ReleaseSessionLeases で自動回収
  Mapped --> Released: Python クラッシュ / タイムアウト強制終了時に自動回収
  Released --> [*]: MemoryMappedFile 破棄 & 一時ファイル削除
```

- 既定では `app.open_tensor(ref, auto_release=True)` のため、`with` ブロック終了時に自動で `rpc.shm.release` が送信されます。
- 同じ `TensorRef` を複数回開きたい場合は `auto_release=False` を指定し、使い終わったら `app.release_tensor(ref.lease_id)` を呼んでください。

## 関連リンク

- `dtype` コードと `mapKind` 仕様: [スキーマ仕様と共有メモリ TensorRef](../reference/schema-and-shared-memory.md)
- 所有権モデルの設計意図: [共有メモリの所有権モデルとトランザクション設計](../explanation/shared-memory-and-transactions.md)
