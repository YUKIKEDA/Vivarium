---
sidebar_position: 2
---

# デスクトップアプリでの Python 環境と SDK の配布設計

Vivarium を使ってデスクトップアプリ（WPF / WinForms / Avalonia 等）に Python プラグイン基盤を組み込む **アプリケーション配布側** に向けた構成ガイドです。エンドユーザーの Python 環境の扱い方と、生成した SDK の配布・取り込み方法を整理します。

## 全体構成

```mermaid
flowchart TB
  App["デスクトップアプリ (.exe)"]
  Export["ExportPythonSdk(sdkRoot)"]
  SdkRoot["python_sdk/"]
  PyProj["pyproject.toml (pip / uv インストール対応)"]
  Pkg["vivarium_studio/ (__init__.py, .pyi, py.typed, コア)"]

  Locator["PythonEnvironmentLocator (解決優先順位)"]
  UserVenv["1. アプリ設定でユーザーが指定した python.exe"]
  Bundled["2. アプリ同梱のポータブル Python"]
  ActiveVenv["3. VIRTUAL_ENV 環境変数"]
  SysPath["4. システム PATH 上の python / python3"]

  UseBuiltIn["内蔵ランナー (RunScriptAsync -> PYTHONPATH 自動注入)"]
  UseVsCode["VS Code (.vscode/settings.json の extraPaths 生成)"]
  UsePip["pip install -e / uv pip install -e"]

  App --> Export --> SdkRoot
  SdkRoot --> PyProj
  SdkRoot --> Pkg
  App --> Locator
  Locator --> UserVenv --> Bundled --> ActiveVenv --> SysPath
  SdkRoot --> UseBuiltIn
  SdkRoot --> UseVsCode
  PyProj --> UsePip
```

## 1. Python 実行環境の選び方（2 パターン）

| 運用パターン | 向いているケース | アプリ側の実装 |
| --- | --- | --- |
| **ユーザー環境を利用する** | 開発者・研究者向けツール。ユーザーが既に NumPy / SciPy / pandas / uv / conda 環境を持っている。 | 設定画面で `python.exe` パスを指定可能にし、`VivariumProcessSupervisor.RunScriptAsync(..., pythonExecutable: path)` へ渡す。 |
| **ポータブル Python を同梱する** | 一般ユーザー向けアプリ。PC に Python を事前インストールさせたくない。 | インストーラに Windows Embeddable Python や `python-build-standalone` を同梱し、`<AppBase>/python/python.exe` を優先解決する。 |

`samples/Vivarium.DesktopSample/PythonEnvironmentLocator.cs` では、以下の優先順位で実行ファイルを解決する実装例を示しています。

1. アプリ設定でユーザーが指定した `python.exe`
2. アプリ同梱のポータブル Python（`<AppBaseDirectory>/python/python.exe` / `bin/python3`）
3. `VIRTUAL_ENV` 環境変数が指す仮想環境
4. `PATH` 上の `python`（Windows）/ `python3`（Unix）

## 2. 生成された Python SDK の配布と取り込み方

`router.ExportPythonSdk(sdkRoot)` を呼ぶと、`<sdkRoot>/` 以下に **依存ゼロの Python パッケージ** と **`pyproject.toml`** が同時に生成されます。

```text
python_sdk/
├── pyproject.toml
└── <package_name>/
    ├── __init__.py
    ├── __init__.pyi
    ├── types.py
    ├── types.pyi
    ├── py.typed
    ├── _client.py
    ├── _discovery.py
    ├── _errors.py
    ├── _shm.py
    ├── _transaction.py
    └── _transport.py
```

用途に応じて以下の 3 通りの取り込み方をエンドユーザーへ提供できます。

1. **アプリ内蔵ランナーで動かす（ユーザー作業ゼロ）**
   - `VivariumProcessSupervisor.RunScriptAsync(..., sdkDirectory: sdkRoot)` を呼ぶだけで `PYTHONPATH` の先頭に自動注入されます。
2. **VS Code ワークスペースを自動生成する（インストール不要・補完あり）**
   - アプリのメニュー等に「VS Code 用フォルダを出力」ボタンを用意し、`.vscode/settings.json`（`python.analysis.extraPaths` とターミナル用 `PYTHONPATH`）を書き出します。
   - 実装例: `samples/Vivarium.DesktopSample/WorkspaceBootstrapper.cs`
3. **`pip` / `uv` で仮想環境へインストールする**
   - 生成された `pyproject.toml` を使って以下を実行すると、`PYTHONPATH` や `sys.path` の設定なしで `import <package_name>` できます。

```bash
pip install -e "<sdkRoot>"
# または
uv pip install -e "<sdkRoot>"
```

## 3. WPF デスクトップ統合サンプル（`Vivarium.DesktopSample`）

リポジトリ同梱の `samples/Vivarium.DesktopSample` は、実際のデスクトップアプリへの組み込み方を示すサンプルです。

- **UI スレッド親和性**: WPF `Dispatcher` 上の `TaskScheduler.FromCurrentSynchronizationContext()` を `VivariumHostOptions.DispatcherScheduler` に渡して `StudioDocument` を安全に更新します。
- **トランザクションと Undo/Redo**: `StudioDispatcherBridge` と `StudioTransactionScope` により、複数コマンドを 1 つの Undo 履歴と 1 回の再描画にまとめます。
- **ゼロコピー共有メモリ**: `WriteableBitmap` に描画する `128x128` の float32 ヒートマップを OS 共有メモリ経由で更新します。
- **VS Code ワークスペース出力**: 画面右上の「VS Code 用フォルダ出力」ボタンから、`.vscode/settings.json`・サンプルスクリプト・`README.md` を一式生成します。

### 同梱プラグイン（`samples/Vivarium.DesktopSample/Plugins/`）

| ファイル | 内容 |
| --- | --- |
| `01_spiral_layout.py` | 対話型トランザクションで 24 個の図形を 1 つの Undo 履歴として配置 |
| `02_numpy_heatmap.py` | 共有メモリ `TensorRef` に 2D 波動ヒートマップをゼロコピー書き込み（NumPy 利用、未導入時は `memoryview` フォールバック） |
| `03_external_attach_demo.py` | 環境変数なしで起動中アプリをセッション探索し、外部プロセスから操作 |

### 実行とヘッドレス検証

```bash
# GUI を起動する（Windows）
dotnet run --project samples/Vivarium.DesktopSample -c Release

# SDK (+ pyproject.toml) だけ出力する
dotnet run --project samples/Vivarium.DesktopSample -c Release -- --emit-sdk ./artifacts/studio_sdk

# 実 WPF Dispatcher 上で内蔵実行・Undo/Redo・共有メモリ・外部アタッチを自動検証する（Windows）
dotnet run --project samples/Vivarium.DesktopSample -c Release -- --headless-smoke
```

## 関連リンク

- [内蔵スクリプトランナーを組み込む](embed-python-script-runner.md)
- [VS Code や Jupyter から接続する](attach-from-vscode-or-jupyter.md)
- [UI スレッド同期と対話型トランザクションを制御する](marshal-to-ui-thread.md)
- [共有メモリで大容量テンソルをゼロコピー転送する](transfer-zero-copy-tensors.md)
