---
id: python-guest
title: Python ゲスト SDK
sidebar_position: 10
---

# Python ゲスト SDK

生成される Python パッケージは **PyPI 外部依存ゼロ**・自己完結型です。`ruff` と `ty` (Linux / Windows / macOS) に対応し、`py.typed` を同梱します。

## Sync / `asyncio` 接続

```python
import studio

# 同期クライアント
with studio.connect() as app:
    with app.transaction("Seed"):
        app.note.add(text="hello")
    print(app.note.list())

# 非同期クライアント
async with await studio.connect_async() as app:
    await app.note.add(text="async hello")
```

Windows では `CreateFileW` + `FILE_FLAG_OVERLAPPED` を用い、読み取り・書き込み・キャンセルの各 `OVERLAPPED` イベントを分離してデッドロックを回避しています。

## 共有メモリと DLPack ゼロコピー連携

```python
import numpy as np

# ホスト割り当ての TensorRef を DLPack 経由で NumPy 化
ref = app.shm.alloc_matrix(rows=2, cols=3, fill_value=2.5)
with app.open_tensor(ref) as tensor:
    arr = np.from_dlpack(tensor)
    arr[0, 0] = 10.0
    del arr
    tensor.flush()

# Python 側から双方向割り当て (rpc.shm.alloc)
with app.alloc_tensor((4,), dtype="f32") as py_tensor:
    view = py_tensor.as_numpy()
    view[:] = np.array([1.0, 2.0, 3.0, 4.0], dtype=np.float32)
    del view
    py_tensor.flush()
    total = app.shm.sum_tensor(tensor=py_tensor.ref)
```

`mmap` をクローズする前に NumPy ビュー (`arr`, `view`) を `del` してください。

## 進捗とキャンセル

```python
app.scene.slow_task(
    steps=5,
    step_ms=50,
    on_progress=lambda p, msg: print(f"{p:.0%} {msg}"),
    timeout=2.0,
)
```

`timeout` 超過時は `$/cancelRequest` を送信し、`TimeoutError` または `VivariumCancelledError` を送出します。
