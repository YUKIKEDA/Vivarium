---
sidebar_position: 3
---

# 双方向共有メモリの所有権モデルとトランザクション制御

## 2 層共有メモリ設計（`BlobRef` / `TensorRef`）

JSON-RPC のテキストフレームは制御メッセージには適していますが、数十〜数百 MB の画像・メッシュ・数値配列を Base64 化して送るとシリアライズコストとメモリコピーが支配的になります。

Vivarium では共有メモリを 2 つの層に分けています。

1. **第 1 層: `BlobRef`** — 任意の生バイト列に対する OS 共有メモリ領域。128-bit ケイパビリティ Lease ID・`offsetBytes`・`byteLength`・`readOnly`・`sessionOwned` を持ち、バイト単位のクォータ管理を行います。
2. **第 2 層: `TensorRef`** — `BlobRef` の上に `dtype`・`shape`・`byteStrides` を載せた多次元テンソル記述子。DLPack 互換のため、Python 側で NumPy や PyTorch へコピーなしで渡せます。

### UAF 防止と遅延クローズ

- **ホスト側 (`ShmPin`)**: `alloc_blob` / `alloc_tensor` / `pin_lease` が返すピンハンドルは参照カウントを持ちます。ピンが生きている間は、ゲスト側が `rpc.shm.release` を呼んだり切断したりしても OS マッピングは破棄されません。
- **Python 側 (`weakref.finalize`)**: `with app.open_tensor(ref) as t:` の中で作成した NumPy 配列や DLPack ビューが `with` ブロックの外まで生存している場合、即座に `mmap.close()` すると `BufferError` になります。Vivarium の `SharedBlob` / `SharedTensor` は `weakref.finalize` によりビューの参照が切れて GC されるまでクローズとリース解放を遅延します。
- **DLPack 境界検証**: `vivarium_shm_export_dlpack` は `byte_strides` の長さ・負値・`elem_size` 整合性・各次元の最大到達オフセットが `blob.byte_length` 内に収まるかを検証してからエクスポートします。

### クロスセッション保護と `session_owned`

| 所有者 | `sessionOwned` | Python `open_*` 終了時 | セッション切断時 |
| --- | --- | --- | --- |
| ホスト所有（`owner_session_id = 0`） | `false` | ローカル `mmap` のみクローズ（リモート解放しない） | 維持される |
| ゲストセッション所有（`app.alloc_*` や `ctx.alloc_*`） | `true` | マッピング解放後にリモートリースも自動解放 | ホストが自動回収 |

他セッションが所有する `lease_id` に対する `rpc.shm.release` は `-32005`（`VIVARIUM_ERR_SHARED_MEMORY`）で拒否されます。

### Electron (V8 Sandbox) 対応

Electron などの V8 Sandbox 環境では、任意の外部ネイティブ `mmap` ポインタを V8 の `ArrayBuffer` で直接ラップするとクラッシュします。TypeScript バインディング（`@vivarium/host`）は `readBytes` / `writeBytes` / `readFloat32Array` / `writeFloat32Array` による安全なコピーヘルパーを提供し、V8 Sandbox の境界を守ります。

## Read/Write ゲートとトランザクション制御

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle --> Reading: "query 開始 (複数同時 OK)"
    Reading --> Reading: "別セッションの query 参加"
    Reading --> Idle: "全 query 完了"
    Idle --> Writing: "command / Batch / Interactive Tx 開始"
    Writing --> Writing: "同一 tx_id の再入 (Interactive)"
    Writing --> Idle: "完了 / TX_COMMIT / TX_ROLLBACK"
```

- **Read/Write ゲート**: スキーマで `query` として宣言された読み取りメソッドは複数セッションから並列実行できます。`command` は排他実行され、状態破壊や読み取り中の部分更新を防ぎます。
- **Batch トランザクション**: コマンド列を 1 回の RPC で受信し、`TX_BEGIN` → 各コマンド → `TX_COMMIT` の順で適用します。途中失敗時は即座に `TX_ROLLBACK` を発行して状態を戻します。
- **Interactive トランザクション**: ゲート取得とリクエスト登録を同一ロック下で制御し、`interactive_tx_timeout_ms` 超過やクライアント切断時には自動で `TX_ROLLBACK` を発火します。
