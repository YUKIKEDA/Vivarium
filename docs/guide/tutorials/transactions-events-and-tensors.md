---
sidebar_position: 2
---

# トランザクション・イベント・共有メモリを使う

このチュートリアルでは、クロスプラットフォームのテストホスト `tests/Vivarium.TestHost` を使い、Vivarium の 3 つの実践機能（バッチ／対話型トランザクション、ホストからのプッシュイベント、ゼロコピー共有メモリ `TensorRef`）をまとめて動かします（Windows GUI サンプルは `samples/Vivarium.DesktopSample` を参照してください）。

## 1. TestHost をビルドして Python SDK を出力する

リポジトリルートでビルド・SDK 出力を行います。

```bash
dotnet build Vivarium.sln -c Release
dotnet run --project tests/Vivarium.TestHost -c Release --no-build -- --emit-sdk ./artifacts/generated_sdk
```

別のターミナルで `TestHost` を常駐起動します。起動すると接続先エンドポイントと PID を含む JSON バナーが標準出力に表示されます。

```bash
dotnet run --project tests/Vivarium.TestHost -c Release --no-build -- --serve --title "TutorialWindow"
```

## 2. バッチトランザクションと対話型トランザクションを使う

`PYTHONPATH=./artifacts/generated_sdk` を指定して以下の Python スクリプトを実行します。

- `with app.transaction("...")`（既定 `interactive=False`）は、ブロック内の戻り値なしコマンドをクライアント側でまとめ、終了時に `rpc.batch_transaction` の **1 回の RPC 往復** で送信します。
- 途中でクエリや戻り値ありコマンドを挟みたい場合は `interactive=True` を指定します。

```python
import sample_app

with sample_app.connect(window_title="TutorialWindow") as app:
    obj = app.scene.create_object(name="Slider", x=0.0, y=0.0)

    # 1. バッチトランザクション: 20 回の移動を 1 往復・1 つの Undo 履歴にまとめる
    with app.transaction("Batch 20 Moves") as tx:
        for _ in range(20):
            app.scene.move_object(object_id=obj.object_id, dx=1.5, dy=-0.5)
    print("executed_count:", tx.executed_count)
    print("history:", app.scene.get_history())

    # 1 回の Undo で 20 回分の移動がまとめて戻る
    app.scene.undo()

    # 2. 対話型トランザクション: 途中で Query を挟みつつ 1 つのトランザクションにまとめる
    with app.transaction("Interactive Step", interactive=True):
        app.scene.move_object(object_id=obj.object_id, dx=12.0, dy=3.0)
        mid = app.scene.get_objects()[0]
        print("mid position:", mid.position)
        app.scene.rename_object(object_id=obj.object_id, new_name="SliderMoved")
```

```mermaid
sequenceDiagram
  participant Py as Python SDK
  participant Host as VivariumHost
  participant App as CQRS Bridge

  Note over Py,App: バッチモード (interactive=False)
  Py->>Py: move_object x 20 をローカルバッファに積む
  Py->>Host: rpc.batch_transaction (1 往復)
  Host->>App: BeginTransactionAsync -> Command x 20 -> CommitAsync
  Host-->>Py: executedCount: 20

  Note over Py,App: 対話型モード (interactive=True)
  Py->>Host: rpc.tx.begin
  Host->>App: BeginTransactionAsync (排他ゲート取得)
  Py->>Host: scene.move_object / scene.get_objects / scene.rename_object
  Py->>Host: rpc.tx.commit
  Host->>App: CommitAsync (排他ゲート解放)
```

## 3. ホストからのプッシュイベントを受け取る

`TestHost` はオブジェクト作成時に `scene.object_created` イベントを配信します。コールバック登録（`add_event_listener`）、非ブロック取り出し（`drain_events`）、タイムアウト付き待機（`wait_for_event`）のいずれでも受信できます。

```python
import sample_app

with sample_app.connect(window_title="TutorialWindow") as app:
    app.add_event_listener(lambda ev: print(f"[event] {ev.topic}: {ev.payload}"))
    app.scene.create_object(name="ProbeA", kind=sample_app.EntityKind.Sensor)

    # 既に到着しているイベントを取り出す
    for ev in app.drain_events("scene.object_created"):
        print("drained:", ev.payload["name"])
```

## 4. 共有メモリ `TensorRef` でゼロコピー NumPy 配列を操作する

大容量の数値配列は JSON ではなく OS 共有メモリ（Windows Named Mapping / Linux `/dev/shm`）上の `TensorRef` で受け渡します。

```mermaid
sequenceDiagram
  participant Py as Python (SharedTensor / NumPy)
  participant Shm as OS 共有メモリ
  participant Host as VivariumHost / CQRS Bridge

  Py->>Host: field.allocate_field(rows=64, cols=128)
  Host->>Shm: SharedMemory.Allocate("f64", [64, 128])
  Host-->>Py: TensorRef (leaseId, mapPath, shape, dtype のみ JSON で返却)
  Py->>Shm: open_tensor(ref) -> as_numpy() で直接書き込み & flush()
  Py->>Host: field.compute_stats(lease_id) / apply_scale(lease_id)
  Host->>Shm: Span<double> で同じメモリを直接読み書き (コピーなし)
  Host-->>Py: 統計結果
  Py->>Host: with 終了時に rpc.shm.release でリース解放
```

```python
import numpy as np
import sample_app

with sample_app.connect(window_title="TutorialWindow") as app:
    ref = app.field.allocate_field(rows=64, cols=128, initial_value=2.0)

    with app.open_tensor(ref) as tensor:
        # OS 共有メモリを直接参照する NumPy ビュー（コピーなし）
        arr = tensor.as_numpy()
        arr[:] = np.linspace(1.0, 8192.0, num=64 * 128, dtype=np.float64).reshape(64, 128)
        tensor.flush()

        # ホスト側が同じメモリを直接読み取って統計計算・インプレース変換
        stats = app.field.compute_stats(lease_id=ref.lease_id)
        print(f"min={stats.min}, max={stats.max}, mean={stats.mean}")

        app.field.apply_scale(lease_id=ref.lease_id, factor=0.5)
        print("scaled[0,0]:", float(arr[0, 0]))
        del arr
    # with ブロックを抜けると自動で rpc.shm.release が呼ばれリースが解放される
```

## 次のステップ

- 共有メモリのメモリ管理・例外時クリーンアップ・2 GiB 超の扱い: [共有メモリで大容量テンソルをゼロコピー転送する](../how-to/transfer-zero-copy-tensors.md)
- UI スレッド同期と複数クライアント同時接続の挙動: [UI スレッド同期と対話型トランザクションを制御する](../how-to/marshal-to-ui-thread.md)
