---
id: architecture
title: アーキテクチャ詳細
sidebar_position: 3
---

# アーキテクチャ詳細

## IPC と LSP フレーミング

すべての制御メッセージは JSON-RPC 2.0 を `Content-Length: <n>\r\n\r\n<UTF-8 JSON>` でフレーミングして送信します。

- Windows: Named Pipe (`\\.\pipe\vivarium-<pkg>-<pid>-<rand>`)。`IpcListener` は常に次インスタンスを事前作成し、同時接続時の `ERROR_FILE_NOT_FOUND` 競合を防止します。
- Linux / macOS: Unix Domain Socket (`$XDG_RUNTIME_DIR` または権限 `0700` の専用ディレクトリ)。

## Poll C99 ABI (逆方向コールバックゼロ)

ホストは `vivarium_host_wait_event` または `vivarium_host_try_pop_event` で単一キューからイベントを取り出します。GUI スレッドと統合する場合は `vivarium_host_get_wakeup_handle` が返す Win32 Event `HANDLE` / Unix pipe `fd` を待機します。

```mermaid
sequenceDiagram
    participant Py as "Python Guest"
    participant Core as "vivarium-core"
    participant Host as "Host Binding"
    Py->>Core: "JSON-RPC Request (req_id)"
    Core->>Core: "R/W Gate (Query=parallel, Command=exclusive)"
    Core-->>Host: "Signal wakeup handle + enqueue event"
    Host->>Core: "vivarium_host_wait_event()"
    Host->>Core: "vivarium_host_report_progress()"
    Core-->>Py: "$/progress notification"
    Host->>Core: "vivarium_host_reply_ok() / reply_err()"
    Core-->>Py: "JSON-RPC Response (out-of-order OK)"
```

## R/W ゲートとトランザクション正規化

- **`query`**: 複数セッションから同時に実行可能 (Reader 共有ロック)。
- **`command`**: 単独実行 (Writer 排他ロック)。
- **Batch トランザクション (`rpc.batch_transaction`)**: 途中でエラーが発生した場合、`vivarium-core` が `TX_ROLLBACK` を自動発行し、状態の一貫性を保ちます。Batch 内の `query` は即座に拒否されます。
- **Interactive トランザクション**: 中間の `query` を許可し、クライアント切断時には自動で `TX_ROLLBACK` を実行します。

## 2 層双方向ゼロコピー共有メモリ (SHM) と DLPack

- **第 1 層 (`BlobRef`)**: 128-bit ケイパビリティ Lease ID・オーナーセッション ID・クォータ管理付きの生バイトバッファ。Windows Named Mapping (Owner DACL) / Linux `/dev/shm` (`0700`) / macOS private `0700` `mmap`。
- **第 2 層 (`TensorRef`)**: `BlobRef` + `dtype` + `shape` + `byteStrides`。Python 側は外部パッケージゼロの `ctypes.CFUNCTYPE` + `PyCapsule_IsValid` デストラクタによる DLPack カプセル (`__dlpack__` / `__dlpack_device__`) を実装し、NumPy / PyTorch とゼロコピー連携します。
- **UAF 防止 (`ShmPin`)**: ホスト側が `vivarium_shm_pin_lease` でピンしている間は、クライアントが解放してもマッピングは破棄されません。
- **クロスセッション保護**: 他セッションが所有する `lease_id` の解放要求は `VIVARIUM_ERR_SHARED_MEMORY` (`-32005`) で拒否されます。
