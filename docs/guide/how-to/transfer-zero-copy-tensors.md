---
sidebar_position: 9
---

# 共有メモリと DLPack で大容量データをゼロコピー転送する

大きなバイナリバッファや数値配列（画像・点群・行列など）は、JSON-RPC 本文ではなく `BlobRef` / `TensorRef` を使って OS 共有メモリ経由で受け渡します。

## `BlobRef` と `TensorRef` の使い分け

- **`BlobRef`**: 任意長の生バイト列（画像エンコード前のフレーム、シリアライズ済みバイナリなど）
- **`TensorRef`**: `BlobRef` に `dtype`・`shape`・`byteStrides` を付与した N 次元テンソル（NumPy / PyTorch と DLPack ゼロコピー連携）

対応 `dtype` 一覧は [ワイヤプロトコルと共有メモリ記述子](../reference/wire-protocol-and-error-codes.md#サポート-dtype-一覧dlpack-対応) を参照してください。

## 1. ホスト → Python 転送

### 読み書き可能なテンソル

```python
import numpy as np

ref = app.shm.alloc_matrix(rows=2, cols=3, fill_value=2.5)
with app.open_tensor(ref) as tensor:
    arr = np.from_dlpack(tensor)
    arr[0, 0] = 10.0
    del arr
    tensor.flush()
    assert app.shm.sum_tensor(tensor=ref) == 22.5
```

### 読み取り専用テンソル（`read_only=True`）

`read_only=True` の `TensorRef` も `np.asarray(tensor)` および `np.from_dlpack(tensor)` でコピーなしに開けます。得られた配列は `writeable=False` になり、`with` ブロックを抜けた後もビューが GC されるまでマッピングが保持されます。

```python
ro_ref = app.shm.alloc_readonly_matrix(rows=2, cols=3, fill_value=1.5)
with app.open_tensor(ro_ref) as tensor:
    arr = np.from_dlpack(tensor)
# with を抜けた後も arr は有効（GC 時に自動クローズ・自動解放）
assert float(arr.sum()) == 9.0
```

## 2. Python → ホスト転送

Python 側から `app.alloc_blob()` / `app.alloc_tensor()` を呼ぶと、そのセッション所有（`sessionOwned = true`）の共有メモリ領域を確保してホストメソッドへ渡せます。

```python
# テンソル
with app.alloc_tensor((1024, 1024), dtype="f32") as t:
    view = t.as_numpy()
    view.fill(1.0)
    del view
    t.flush()
    total = app.shm.sum_tensor(tensor=t.ref)

# 生バイト列
payload = b"binary-frame-data"
with app.alloc_blob(len(payload)) as b:
    b.write_bytes(payload)
    b.flush()
    app.shm.process_blob(blob=b.ref)
```

## 3. 所有権と解放ルール

- **`sessionOwned = true`**（`app.alloc_*` や `ctx.alloc_*` で確保）: `open_blob` / `open_tensor` の `with` 終了時に自動解放されます。明示的に保持したい場合は `open_blob(ref, release=False)` を指定します。
- **`sessionOwned = false`**（ホスト所有, `owner_session_id = 0`）: `with` を抜けてもマッピングを閉じるだけでリモートリースは解放されません。
- 他セッションが所有する `lease_id` を `app.release_shm()` で解放しようとすると `VivariumSharedMemoryError`（`-32005`）になります。

## 4. クォータ上限の設定

暴走プラグインからホストメモリを保護するため、`HostConfig` / `VivariumHostOptions` で上限を設定できます。

- `max_shm_bytes_per_session`: 1 セッションあたりの共有メモリ上限（バイト）
- `max_total_shm_bytes`: ホスト全体の共有メモリ上限（バイト）
- `max_concurrent_sessions`: 同時認証セッション数上限
