# Vivarium

**Vivarium** は、CQRS（コマンドディスパッチャ）構成の C# (.NET) / C++ アプリケーションに対し、既存の設計や DI を乗っ取らずに **型安全な Python プラグイン実行基盤と外部 IDE / Jupyter 連携** を追加する、アウトオブプロセス・NativeAOT 対応のブリッジライブラリです。

- **ドキュメントサイト**: https://yukikeda.github.io/Vivarium/ （GitHub 上で直接読む場合は [docs/guide/README.md](docs/guide/README.md)）

## 主な特徴 (Key Features)

1. **Single Source of Truth（二重管理ゼロの SDK 自動生成）**
   C# の Command / Query DTO に `[VivariumCommand]` / `[VivariumQuery]` 属性を付けるだけで、Roslyn Incremental Source Generator が **リフレクションゼロの C# ルーター** と **型補完（`.pyi` / `py.typed`）・docstring 付きのゼロ依存 Python SDK** を生成します。
2. **Reflection-Free & NativeAOT 完全対応**
   実行時リフレクションを使用せず、`JsonElement` / `Utf8JsonWriter` ベースの静的シリアライズコードを生成するため、`PublishAot=true` の単一バイナリでも警告ゼロで動作します。
3. **Dual-Mode 接続（アプリ内蔵ランナー ＆ 外部 VS Code / Jupyter アタッチ）**
   * **内蔵実行 (`VivariumProcessSupervisor`)**: アプリが子プロセスを起動し、環境変数でエンドポイントと認証トークンを自動注入します。無限ループ時はタイムアウトでプロセスツリーごと強制終了（`entireProcessTree: true`）して本体を保護します。
   * **外部アタッチ (`connect()`)**: セッション JSON と OS の生存 PID 検証により、VS Code や Jupyter Notebook からパイプ名を意識せず `connect()` 一発で起動中のアプリに接続できます。
4. **First-Class Transaction & Undo 統合**
   `with app.transaction("Batch Move"):` により、ループ内のコマンド群を **1回の RPC 往復** でバッチ送信し、ホスト側の **1つの Undo/Redo 履歴・1回の UI 再描画スコープ** にまとめます（途中の Query を挟める `interactive=True` モードもサポート）。
5. **ゼロコピー共有メモリ転送 (`TensorRef`)**
   制御は軽量な LSP 互換フレーミング（`Content-Length` + JSON-RPC 2.0）で行い、大容量の数値配列・画像・メッシュは OS 共有メモリ（Windows: Named `MemoryMappedFile` / Unix: `/dev/shm` `mmap`）上の参照（`TensorRef`）のみを受け渡すことで、C# / C++ の `Span<T>`・ネイティブポインタと Python の `numpy.ndarray` / `memoryview` 間でゼロコピー共有を実現します。
6. **C++ 単体ホストへの拡張性 (`vivarium.schema.json`)**
   中間スキーマ JSON と言語中立の Python コード生成器（`python/vivarium_codegen`）を分離しているため、将来ヘッドレス C++ エンジン（`vivarium-cpp`）から同じスキーマを出力しても同一の Python スクリプトが無変更で動作します。

## リポジトリ構成

```text
Vivarium/
├── Vivarium.sln
├── Directory.Build.props
├── LICENSE                          # MIT License
├── docs/
│   ├── ARCHITECTURE.md              # ガイド統合先の案内
│   └── guide/                       # 日本語ユーザードキュメント (Diátaxis / CommonMark)
├── website/                         # Docusaurus 3 ドキュメントサイト・Mermaid 検証
├── tools/
│   └── build-docs.ps1               # ドキュメントビルド & オフライン ZIP 生成スクリプト
├── src/
│   ├── Vivarium.Abstractions/       # 依存ゼロ: 属性・IVivariumDispatcherBridge・TensorRef
│   ├── Vivarium.Generator/          # Roslyn Incremental Source Generator (AOT Router & Schema 生成)
│   ├── Vivarium.Runtime/            # IPC ホスト・認証・共有メモリアリーナ・プロセス監視・SDK 出力
│   └── Vivarium.BundledPython/      # 任意: MSBuild によるポータブル CPython 自動同梱拡張（ランタイム依存ゼロ）
├── python/
│   ├── pyproject.toml
│   ├── vivarium_sdk_core/           # 標準ライブラリのみの Python SDK 基底ランタイム
│   └── vivarium_codegen/            # vivarium.schema.json -> Python SDK 生成 CLI (C++ 等向け)
├── samples/
│   └── Vivarium.DesktopSample/      # WPF デスクトップ統合サンプル（Python 環境解決・VS Code 出力・同梱プラグイン）
└── tests/
    ├── Vivarium.TestHost/           # Undo/Redo・イベント・共有メモリ検証用のクロスプラットフォーム NativeAOT テストホスト
    ├── Vivarium.Tests/              # C# 単体・結合・Generator テスト (xUnit)
    └── python_e2e/                  # Python 単体 & JIT/NativeAOT 実プロセス E2E テスト (pytest)
```

## クイックスタート

### 1. C# 側：DTO への属性付与とホスト起動

```csharp
using Vivarium.Abstractions;
using Vivarium.Runtime;

[assembly: VivariumPackage("my_app")]

/// <summary>指定したオブジェクトを移動します。</summary>
[VivariumCommand("scene.move_object")]
public sealed record MoveObjectCommand(int ObjectId, double Dx, double Dy, double Dz = 0.0);

/// <summary>シーン内のオブジェクト一覧を取得します。</summary>
[VivariumQuery("scene.get_objects", typeof(SceneObjectDto[]))]
public sealed record GetObjectsQuery;
```

既存の CQRS ディスパッチャを `IVivariumDispatcherBridge` でラップして `VivariumHost` を起動します。

```csharp
var router = VivariumGeneratedRouter.Instance;
router.ExportPythonSdk("./python_sdk"); // Python SDK パッケージを出力

await using var host = new VivariumHost(
    router,
    myCqrsBridge,
    new VivariumHostOptions
    {
        WindowTitle = "ProjectA - MyApp",
        DispatcherScheduler = TaskScheduler.FromCurrentSynchronizationContext(), // UIスレッド同期
    });
await host.StartAsync();
```

### 2. Python 側：自動生成された SDK からの操作

```python
import my_app
import numpy as np

# 環境変数（内蔵実行時）またはセッションファイル（外部 VS Code / Jupyter 時）から自動接続
with my_app.connect() as app:
    # 複数コマンドを 1 回の IPC 往復 & 1 つの Undo 単位でバッチ実行
    with app.transaction("一括移動"):
        for obj in app.scene.get_objects():
            app.scene.move_object(object_id=obj.object_id, dx=10.0, dy=0.0)

    # 共有メモリ TensorRef によるゼロコピー NumPy 配列操作
    ref = app.field.allocate_field(rows=1024, cols=1024, initial_value=0.0)
    with app.open_tensor(ref) as tensor:
        arr = tensor.as_numpy()       # OS共有メモリを直接参照する ndarray
        arr[:] = np.eye(1024)
        tensor.flush()
        stats = app.field.compute_stats(lease_id=ref.lease_id)
```

### 3. Python 未導入環境向けのポータブル CPython 同梱（任意）

エンドユーザーの PC に Python がない環境へ配布する場合は、`Vivarium.BundledPython` パッケージ（ランタイム依存ゼロの MSBuild 拡張）を追加すると、ビルド／パブリッシュ時に `<OutputDir>/python/` へポータブル CPython（Windows 既定は最小の `embed`、`pip`/wheel 事前導入や Unix は `standalone`）を SHA-256 検証付きで自動展開し、`VivariumPythonLocator` が最優先で解決します。詳細は [デスクトップアプリでの Python 環境と SDK の配布設計](docs/guide/how-to/distribute-python-env-and-sdk.md) を参照してください。

## ビルドとテスト実行方法

必要なツールチェーン：**.NET 8.0 SDK 以上**、**Python 3.11 以上**（E2E テスト実行時は `pytest`、`numpy`）。

```bash
# 1. C# ビルド & xUnit テスト（警告ゼロ検証）
dotnet test Vivarium.sln

# 2. TestHost の NativeAOT ネイティブバイナリ生成（任意）
dotnet publish tests/Vivarium.TestHost/Vivarium.TestHost.csproj -c Release /p:PublishAot=true -o ./artifacts/aot

# 3. Python コードの静的解析 & E2E テスト
ruff check python tests/python_e2e
PYTHONPATH=python ty check --error-on-warning python tests/python_e2e
VIVARIUM_AOT_TEST_HOST_BIN=./artifacts/aot/Vivarium.TestHost PYTHONPATH=python pytest -v tests/python_e2e
```
