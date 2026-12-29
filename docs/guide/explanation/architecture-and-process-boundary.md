---
sidebar_position: 1
---

# アーキテクチャとプロセス・セキュリティ境界

Vivarium は、ホストアプリケーション（.NET / C++）とユーザースクリプト（CPython）を **OS プロセス境界** で明確に分離します。共通ランタイム（IPC・共有メモリ・セッション探索・プロセス監視・Python SDK 生成）は外部依存ゼロの C++20 コアと C11 ABI 共有ライブラリ（`vivarium_core`）に集約し、C# の `Vivarium.Runtime` はその上に `[LibraryImport]` と `SafeHandle` で構築した薄いラッパーを提供します。

## なぜインプロセス埋め込み（pythonnet 等）ではないのか

デスクトップ CAE / CAD / シミュレーションアプリや NativeAOT バイナリに CPython をインプロセスで埋め込むと、以下の問題が避けられません。

- **クラッシュ伝播**: ユーザースクリプトや C 拡張（NumPy / SciPy / native DLL）のセグメンテーション違反や無限ループでホストアプリ本体ごと落ちる。
- **NativeAOT との非互換**: 動的バインディングや実行時リフレクションは `PublishAot=true` のトリミングと衝突しやすい。
- **環境分離の難しさ**: ユーザーの仮想環境（venv / conda / uv）や Python バージョンをホストバイナリと切り離しにくい。

Vivarium は制御プレーンを軽量な LSP 互換 JSON-RPC 2.0（`Content-Length` フレーミング）、データプレーンを OS 共有メモリ（`TensorRef`）に分けることで、**クラッシュ隔離・NativeAOT 互換・ゼロコピー数値転送** を同時に成立させています。

## スレッド境界と実行モデル

```mermaid
flowchart TD
  Client["Python クライアント"]
  Reader["受信ループ (vivarium_core I/O スレッド)"]
  Cancel["$/cancelRequest 即時キャンセル"]
  Auth["rpc.handshake 定数時間トークン検証"]
  Queue["セッション別 FIFO キュー (バックプレッシャー付き)"]
  Gate["リーダー/ライター トランザクションゲート"]
  UI["DispatcherScheduler (UI メインスレッド等)"]
  Bridge["IVivariumDispatcherBridge (C ABI 非同期コールバック)"]
  Writer["送信ロック (write_mutex)"]

  Client --> Reader
  Reader -->|キャンセル通知| Cancel
  Reader -->|初回認証| Auth
  Reader -->|認証済みフレーム| Queue
  Queue --> Gate --> UI --> Bridge
  Bridge --> Writer --> Client
```

1. **受信ループ**: バックグラウンド I/O スレッドがフレームを読み取り、`rpc.handshake` 認証と `$/cancelRequest` キャンセル通知を即座に処理します。
2. **順序保証**: 認証済みの各セッションは有界 FIFO キューを持ち、クライアントが送信した順序通りにコマンド・クエリを処理します。
3. **UI スレッド親和性**: `VivariumHostOptions.DispatcherScheduler` を指定すると、`IVivariumDispatcherBridge` の呼び出しと対話型トランザクションの破棄がすべてそのスケジューラ上で実行されます。
4. **送信の直列化**: 各セッションの出力ストリームはミューテックスで保護され、RPC レスポンスと非同期プッシュイベント（`rpc.event`）のバイト列が混線しません。

## トランスポートとセキュリティ境界

Vivarium は同一マシンの **同一ユーザー** のみが接続できるローカル IPC を前提とし、OS レベルのアクセス制御と 256-bit 認証トークンの二層防御を採用しています。

| 環境・モード | トランスポート | OS アクセス制御と認証 |
| --- | --- | --- |
| Windows | Named Pipe（`\\.\pipe\vivarium_<pkg>_<pid>_<id>`） | 現在のログオンユーザー SID のみに `PipeAccessRights.FullControl` ACL を設定 ＋ 256-bit トークン定数時間比較（`CryptographicOperations.FixedTimeEquals`） |
| Linux / macOS | Unix Domain Socket（`$XDG_RUNTIME_DIR/vivarium/...` または `/tmp/viv-<user>/...`） | 親ディレクトリ作成時点から `0700`、ソケット `0600` ＋ 256-bit トークン定数時間比較 |
| 内蔵 `stdio` | 標準入出力ストリーム（`RunStreamSessionAsync`） | 親プロセス直結パイプ（`requireHandshake` でトークン認証の併用も可） |

### Unix ファイル作成時の TOCTOU 対策と PID 再利用耐性

- セッション探索 JSON とファイルバックド共有メモリは、Unix 上では `open(..., O_CREAT | O_EXCL | O_CLOEXEC, 0600)` と `O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC` + `fstat` / `fchmod(0700)` により、シンボリックリンク差し替えと他ユーザーからの読み取りを防ぎます。
- リスニングソケットおよび受理ソケット、監視対象パイプは POSIX では `FD_CLOEXEC`、Windows では `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` により子プロセスへの不要なハンドル継承を遮断しています。
- セッション探索（`VivariumSessionRegistry` / `vivarium_sdk_core._discovery`）は、PID 生存確認だけでなく **プロセス起動時刻の照合**（セッション記録時刻より 5 秒以上後に別プロセスが起動していれば PID 再利用と判定）および Unix 上の **ソケットファイル存在確認** を組み合わせ、異常終了後の古いセッションファイルを除外・回収します。
