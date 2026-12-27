---
sidebar_position: 1
---

# C# API リファレンス

Vivarium の公開 C# 型は、依存ゼロの `Vivarium.Abstractions` と、ホスト・共有メモリ・監督・コード生成を含む `Vivarium.Runtime` に分かれています。

XML ドキュメントコメントから自動生成された完全なメンバー一覧は以下を参照してください:

- [Vivarium.Abstractions (自動生成)](api/csharp-abstractions.md)
- [Vivarium.Runtime (自動生成)](api/csharp-runtime.md)

## `Vivarium.Abstractions`

### 属性

| 属性 | 対象 | 主な引数・プロパティ | 説明 |
| --- | --- | --- | --- |
| `VivariumPackageAttribute` | `Assembly` | `packageName`, `envPrefix = null`, `appFolderName = null` | 生成 Python パッケージ名、環境変数接頭辞（既定: `packageName` 大文字）、セッション探索フォルダ名（既定: `packageName`）を指定。 |
| `VivariumCommandAttribute` | `Class`, `Struct` | `method`, `responseType = null` | `namespace.action` 形式のコマンド DTO を公開。`responseType` 省略時は戻り値なし（`void`）。 |
| `VivariumQueryAttribute` | `Class`, `Struct` | `method`, `responseType` | 読み取り専用クエリ DTO を公開。`responseType` は必須。 |
| `VivariumEventAttribute` | `Class`, `Struct` | `topic` | ホストから Python へプッシュ通知するイベント DTO を公開。 |

### ディスパッチャ連携インターフェース

- `IVivariumDispatcherBridge`
  - `ValueTask ExecuteCommandAsync<TCommand>(TCommand command, CancellationToken ct) where TCommand : notnull`
  - `ValueTask<TResult> ExecuteCommandAsync<TCommand, TResult>(TCommand command, CancellationToken ct) where TCommand : notnull`
  - `ValueTask<TResult> ExecuteQueryAsync<TQuery, TResult>(TQuery query, CancellationToken ct) where TQuery : notnull`
  - `ValueTask<IVivariumTransactionScope> BeginTransactionAsync(string label, CancellationToken ct)`
- `IVivariumTransactionScope : IAsyncDisposable`
  - `ValueTask CommitAsync(CancellationToken ct)`（未コミットで `DisposeAsync()` された場合はロールバック）
- `NoOpVivariumTransactionScope.Instance`: Undo/Redo を持たないホスト向けの既定 No-Op スコープ。

### 共有メモリ記述子 `TensorRef`

| メンバー | 型 | 説明 |
| --- | --- | --- |
| `KindFile` | `const string` | `"file"`（POSIX / `/dev/shm` ファイルマッピング） |
| `KindWindowsNamed` | `const string` | `"win_named"`（Windows Named ページファイルマッピング） |
| `LeaseId` | `string` | ホストアリーナ上のリース識別子 |
| `MapKind` | `string` | `file` または `win_named` |
| `MapPath` | `string` | ファイルパスまたは Windows マッピング名 |
| `OffsetBytes` | `long` | マッピング先頭からのバイトオフセット |
| `ByteLength` | `long` | テンソルデータのバイト長 |
| `Dtype` | `string` | `u8`, `u16`, `i32`, `i64`, `f32`, `f64` |
| `Shape` | `int[]` | row-major（C 連続）の次元配列 |
| `ReadOnly` | `bool` | Python 側で読み取り専用として扱うかどうか |
| `GetElementByteSize(string dtype)` | `static int` | `dtype` に対応する要素バイトサイズを返却 |
| `ComputeByteLength(string dtype, ReadOnlySpan<int> shape)` | `static long` | `checked` 演算で総バイト長を算出 |

### エラーコードと例外

- `VivariumErrorCodes`: `Unauthorized` (`-32001`), `ValidationError` (`-32002`), `OperationCancelled` (`-32003`), `TransactionAborted` (`-32004`), `SharedMemoryError` (`-32005`), `InvalidRequest` (`-32600`), `MethodNotFound` (`-32601`), `InvalidParams` (`-32602`), `InternalError` (`-32603`)
- `VivariumRpcException(int errorCode, string message, Exception? innerException = null)`
- `VivariumValidationException(string message)` → `-32002`
- `VivariumMethodNotFoundException(string method)` → `-32601`
- `VivariumSharedMemoryException(string message)` → `-32005`

## `Vivarium.Runtime`

### ホストとオプション

- `VivariumHost : IAsyncDisposable`
  - 定数: `ProtocolVersion` (`"1.0"`)
  - コンストラクタ: `VivariumHost(IVivariumRouter router, IVivariumDispatcherBridge bridge, VivariumHostOptions? options = null)`
  - プロパティ: `Router`, `Bridge`, `SharedMemory`, `InstanceId`, `AuthToken`, `Endpoint`, `SessionFilePath`
  - メソッド:
    - `Task StartAsync(CancellationToken ct = default)`
    - `Task RunStreamSessionAsync(Stream input, Stream output, bool requireHandshake = true, CancellationToken ct = default)`
    - `ValueTask PublishEventAsync<TEvent>(string topic, TEvent payload, CancellationToken ct = default) where TEvent : notnull`
    - `ValueTask DisposeAsync()`
- `VivariumHostOptions`
  - `string? CustomEndpoint`
  - `string? CustomAuthToken`
  - `string? WindowTitle`
  - `bool EnableSessionDiscovery = true`
  - `string? SessionDiscoveryBaseDirectory`
  - `string? SharedMemoryDirectory`
  - `TaskScheduler? DispatcherScheduler`
  - `int MaxFrameBytes = LspFrameCodec.DefaultMaxFrameBytes`（64 MiB）
- `IVivariumRouter`（Source Generator が `VivariumGeneratedRouter` として実装）
  - プロパティ: `PackageName`, `EnvPrefix`, `AppFolderName`, `SchemaJson`
  - メソッド: `DispatchAsync(...)`, `SerializeEvent<TEvent>(...)`
  - 生成クラス追加メソッド: `VivariumGeneratedRouter.Instance`, `ExportPythonSdk(string outputDirectory)`

### 共有メモリ（`Vivarium.Runtime.SharedMemory`）

- `VivariumSharedMemoryArena : IDisposable`
  - コンストラクタ: `VivariumSharedMemoryArena(string? backingDirectory = null, bool preferWindowsNamedMappings = true)`
  - プロパティ: `ActiveLeaseCount`
  - メソッド:
    - `Allocate(string dtype, int[] shape, bool clientReadOnly = true, string? ownerSessionId = null)`（`ownerSessionId == null` かつ RPC スコープ内なら現在セッションへ自動紐付け）
    - `CreateFromSpan<T>(ReadOnlySpan<T> source, string dtype, int[] shape, bool clientReadOnly = true, string? ownerSessionId = null) where T : unmanaged`
    - `TryGetLease(string leaseId, out VivariumMemoryLease? lease)`
    - `Release(string leaseId)`
    - `ReleaseSessionLeases(string sessionId)`
- `VivariumMemoryLease : IDisposable`
  - プロパティ: `Descriptor`, `OwnerSessionId`, `NativePointer` (`nint`)
  - メソッド: `AsByteSpan()`, `AsSpan<T>() where T : unmanaged`, `Flush()`, `Dispose()`

### セッション探索（`Vivarium.Runtime.Discovery`）

- `VivariumSessionRegistry`
  - `GetSessionDirectory(string appFolderName, string? overrideBaseDirectory = null)`
  - `RegisterSession(string appFolderName, VivariumSessionInfo info, string? overrideBaseDirectory = null)`
  - `PurgeStaleSessions(string sessionDirectory)`（死 PID・PID 再利用・Unix ソケット非存在を除去）
  - `IsProcessAlive(int pid)`
- `VivariumSessionInfo(int Pid, string InstanceId, string PackageName, string Transport, string Endpoint, string Token, string? WindowTitle, string StartedAtUtc)`

### プロセス監視・コード生成・トランスポート

- `Vivarium.Runtime.Supervision`
  - `VivariumProcessSupervisor.RunScriptAsync(host, scriptPath, pythonExecutable, sdkDirectory, arguments, timeout, onOutput, ct)`
  - `VivariumProcessOutput(bool IsError, string Line)`
  - `VivariumProcessResult(int ExitCode, bool TimedOut, bool WasCancelled, string Stdout, string Stderr)`
- `Vivarium.Runtime.Codegen`
  - `VivariumPythonSdkEmitter.EmitFromSchemaJson(string schemaJson, string outputDirectory)`
  - `VivariumPythonSdkEmitter.Emit(VivariumSchema schema, string outputDirectory)`
- `Vivarium.Runtime.Transport`
  - `LspFrameCodec`: `DefaultMaxFrameBytes`（64 MiB）, `ReadFrameAsync(...)`, `WriteFrameAsync(...)`
  - `VivariumWireJson`: `WriteToUtf8Bytes(...)`, `ReadTensorRef(...)`, `WriteTensorRef(...)`, `WriteJsonElement(...)`, `WriteAny(...)`
