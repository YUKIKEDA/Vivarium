---
sidebar_position: 2
---

# トランザクション・イベント・共有メモリを使う

このチュートリアルでは、Vivarium の中核機能である「トランザクション」「ホストからのイベント配信」「ゼロコピー共有メモリ（`TensorRef` + DLPack）」を Python プラグイン側から順番に試します。

## 1. バッチトランザクションと対話型トランザクション

Vivarium の `app.transaction()` は 2 つのモードをサポートします。

### Batch トランザクション（既定）

`with app.transaction("label"):` ブロック内で呼ばれた `command` をクライアント側でまとめ、`__exit__` 時に 1 回の `rpc.batch_transaction` としてホストへ送信します。途中のコマンドでドメインエラーが発生すると、ホスト側へ `TX_ROLLBACK` が自動通知され、状態は開始前に戻ります。

```python
import studio

with studio.connect() as app:
    # 2 件を 1 つのトランザクションとして一括適用
    with app.transaction("CreateTwo"):
        app.scene.create_entity(name="A", x=1.0, y=1.0)
        app.scene.create_entity(name="B", x=2.0, y=2.0)

    # 途中でドメインエラーが起きると全体がロールバックされる
    try:
        with app.transaction("FailMid"):
            app.scene.create_entity(name="Temp", x=0.0, y=0.0)
            app.scene.move_entity(id=9999, dx=1.0, dy=1.0)
    except studio.VivariumTransactionError:
        pass
```

:::note Batch モード中の `query` 呼び出し
Batch モード中はコマンドがまだホストへ送信されていないため、`query` を呼ぶと即座に `VivariumTransactionError` が送出されます。途中で最新状態を読む必要がある場合は `interactive=True` を使用してください。
:::

### Interactive トランザクション

`interactive=True` を指定すると、開始時点で排他トランザクション（`rpc.tx.begin`）を取得し、ブロック内の各 `command` と `query` を逐次実行できます。例外でブロックを抜けた場合や、プロセスが異常切断した場合は、自動的に `TX_ROLLBACK` が実行されます。

```python
with app.transaction("InteractiveEdit", interactive=True):
    created = app.scene.create_entity(name="Draft", x=3.0, y=4.0)
    current = app.scene.list_entities()
    assert any(item.id == created.id for item in current)
```

## 2. ホストイベントの購読

ホストが `publish_event` でブロードキャストした通知は、`poll_event()` または `add_event_listener()` で受け取れます。トピック名は生成された `Events` クラスの定数を使用できます。

```python
# ポーリングで 1 件取得（最大 1 秒待機）
event = app.poll_event(timeout=1.0)
if event is not None:
    topic, payload = event
    if topic == studio.Events.NOTE_ADDED:
        print("note added:", payload)

# コールバックで受け取る場合
app.add_event_listener(lambda topic, payload: print(f"[{topic}] {payload}"))
```

## 3. ゼロコピー共有メモリ（`TensorRef`）と DLPack / NumPy 連携

### ホスト割り当てテンソルを Python でインプレース更新する

```python
import struct
import studio

with studio.connect() as app:
    tref = app.tensor.alloc_f32(count=4, fill=2.5)
    with app.open_blob(tref.blob) as blob:
        with blob.as_memoryview() as mv:
            vals = struct.unpack("<4f", mv)
            struct.pack_into("<4f", mv, 0, *(v * 2.0 for v in vals))
        blob.flush()
    total = app.tensor.sum_f32(tensor=tref)
    assert abs(total - 20.0) < 1e-5
```

NumPy がインストールされている環境では、`open_tensor()` と `np.from_dlpack()` / `as_numpy()` でコピーなしの多次元配列として直接操作できます。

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

### Python 側から共有メモリを確保してホストへ渡す

```python
with app.alloc_tensor((4,), dtype="f32") as py_tensor:
    view = py_tensor.as_numpy()
    view[:] = np.array([1.0, 2.0, 3.0, 4.0], dtype=np.float32)
    del view
    py_tensor.flush()
    assert app.shm.sum_tensor(tensor=py_tensor.ref) == 10.0
```

Python が `alloc_tensor` / `alloc_blob` で確保したリースは、そのセッションが所有します。`with` ブロックを抜けると自動で解放され、万が一クライアントがクラッシュしてもホスト側のセッション終了処理で回収されます。

## 4. `asyncio` クライアントで使う

Jupyter Notebook や非同期アプリでは `connect_async()` が利用できます。

```python
import asyncio
import studio

async def main() -> None:
    async with await studio.connect_async() as app:
        async with app.transaction("AsyncBatch"):
            await app.note.add(text="from asyncio")
        notes = await app.note.list()
        print(len(notes))

asyncio.run(main())
```

## 関連ガイド

- [共有メモリと DLPack で大容量データをゼロコピー転送する](../how-to/transfer-zero-copy-tensors.md)
- [型付きドメインエラー・進捗通知・キャンセルを実装する](../how-to/handle-errors-and-cancellation.md)
- [双方向共有メモリの所有権モデルとトランザクション制御](../explanation/shared-memory-and-transactions.md)
