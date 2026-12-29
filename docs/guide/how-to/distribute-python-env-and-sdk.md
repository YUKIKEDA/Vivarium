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

  Locator["VivariumPythonLocator (解決優先順位)"]
  UserVenv["1. 明示指定 preferredPath（未存在時は即例外）"]
  Bundled["2. アプリ同梱 python/（Vivarium.BundledPython）"]
  ActiveVenv["3. VIRTUAL_ENV 環境変数"]
  SysPath["4. PATH（WindowsApps / 0 バイト除外）"]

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
| **ポータブル Python を同梱する** | 一般ユーザー向けアプリ。PC に Python を事前インストールさせたくない。 | `Vivarium.BundledPython` パッケージを参照すると、ビルド／パブリッシュ時に `<OutputDir>/python/` へ自動展開され、`VivariumPythonLocator` が優先解決する。 |

`Vivarium.Runtime.Supervision.VivariumPythonLocator` は、以下の優先順位で実行ファイルを解決します（`VivariumProcessSupervisor.RunScriptAsync` で `pythonExecutable` を省略した場合にも自動使用されます）。

1. 明示指定の `preferredPath`（存在しない・無効なエイリアスの場合は下位へフォールバックせず `VivariumPythonNotFoundException` を送出）
2. アプリ同梱のポータブル Python（`<AppBaseDirectory>/python/python.exe`、Unix は `bin/python3` → `bin/python`）
3. `VIRTUAL_ENV` 環境変数が指す仮想環境（Windows は `Scripts\python.exe`、Unix は `bin/python3` → `bin/python`）
4. `PATH` 上の `python.exe`（Windows）/ `python3` → `python`（Unix）。Windows では `\Microsoft\WindowsApps\` 配下・0 バイトダミー・未解決 App Execution Alias を自動除外します。

## 2. `Vivarium.BundledPython` による自動同梱

`Vivarium.BundledPython` は `Vivarium.Abstractions` / `Vivarium.Runtime` の軽量さ（バイナリ非同梱・NativeAOT 対応）を保ったまま、プロジェクトへ 1 パッケージ追加するだけでポータブル CPython の取得・SHA-256 検証・展開・設定パッチ・ライセンス保持を自動化するビルド時専用（`DevelopmentDependency=true`）MSBuild 拡張です。

```xml
<ItemGroup>
  <PackageReference Include="Vivarium.BundledPython" Version="0.1.0" PrivateAssets="all" />
</ItemGroup>
```

### プロファイル（`VivariumPythonDistribution`）の選び方

既定バージョンは **`3.14.11`** です。3.12 / 3.13 系は python.org 側がソース配布のみのセキュリティ修正フェーズに入っており Windows Embeddable の更新が止まるため、現役バグ修正フェーズかつ `embed` / `standalone` を同一パッチ版で統一できる `3.14.11` を既定としています。最新系統の **`3.15.3`** も内蔵マニフェストに含まれており、`<VivariumPythonVersion>3.15</VivariumPythonVersion>`（または `3.15.3`）で切り替えられます。

| プロファイル | 対象 RID | 取得元（既定 `3.14.11` / 内蔵 `3.15.3`） | 用途・特徴 |
| --- | --- | --- | --- |
| `embed` | `win-x64`, `win-arm64` | python.org 公式 Windows Embeddable Package (`.zip`) | **Windows 既定**（追加パッケージ未指定時）。最小構成で、標準ライブラリのみの生成 SDK（`memoryview` 共有メモリ含む）に最適。展開時に `python*._pth` の `import site` 有効化と `PYTHONPATH` 転送用 `sitecustomize.py` を自動適用します。 |
| `standalone` | 全 6 RID（`win-x64`, `win-arm64`, `linux-x64`, `linux-arm64`, `osx-x64`, `osx-arm64`） | Astral `python-build-standalone` `install_only_stripped.tar.gz` (`20261215`) | **Linux / macOS 既定**、および `VivariumPythonPackages` 指定時の全 OS 自動切替先。`pip` と C 拡張ローダを含み、`numpy` 等の事前同梱に対応します。 |

### 主な MSBuild プロパティ

| プロパティ名 | 既定値 | 説明 |
| --- | --- | --- |
| `VivariumBundlePython` | `true` | 自動展開を有効化するマスタースイッチ |
| `VivariumPythonVersion` | `3.14.11` | 内蔵マニフェストで検証済みの CPython バージョン（`3.14` → `3.14.11`、`3.15` → `3.15.3`）。カスタムアーカイブ指定時は任意のバージョン文字列を指定できます。 |
| `VivariumPythonDistribution` | Windows は `embed`（パッケージ指定時は `standalone`）、Unix は `standalone` | `embed` または `standalone` |
| `VivariumPythonRid` | `$(RuntimeIdentifier)`（空ならビルドホスト RID） | 展開対象の RID（6 種対応） |
| `VivariumPythonOutputSubdir` | `python` | `$(OutDir)` および `$(PublishDir)` 配下の展開先サブディレクトリ名 |
| `VivariumBundleOnBuild` | `true` | 通常ビルド（`dotnet build` / `dotnet run` / F5）時に展開するか |
| `VivariumBundleOnPublish` | `true` | `dotnet publish`（NativeAOT 含む）時に展開するか |
| `VivariumPythonPackages` | 空 | 事前インストールする追加パッケージ（セミコロンまたは空白区切り。例: `numpy==2.2.1`）。クロス RID 指定時は `VIVPY003` で停止します。 |
| `VivariumPythonCacheDir` | OS 標準ユーザーキャッシュ配下の `Vivarium/python-cache` | ダウンロード済みアーカイブの永続キャッシュ先 |
| `VivariumPythonArchivePath` | 空 | オフライン・社内ミラー用のローカルアーカイブ明示パス（指定時はダウンロードしません） |
| `VivariumPythonArchiveSha256` | 内蔵マニフェスト値 | 期待する SHA-256 ハッシュ（16 進 64 文字）。不一致時は `VIVPY001` エラーになります。 |

### 運用上の必須事項（高速化・オフライン・ライセンス）

- **インクリメンタルスキップ**: 展開先 `<OutputDir>/python/.vivarium-stamp.json` に構成ハッシュを記録するため、設定変更や欠損がない 2 回目以降のビルドでは展開・パッチ・`pip` 実行をスキップします。
- **ホスト環境変数からの隔離**: `VivariumProcessSupervisor` は同梱 Python を起動する際、`PYTHONHOME` を削除し `PYTHONNOUSERSITE=1` を自動設定してホスト側の Python 環境混入を防ぎます。
- **商用再配布と PSF ライセンス**: 展開後の `<OutputDir>/python/` 直下に CPython の `LICENSE.txt`（または `LICENSE`）が必ず保持されます（`python-build-standalone` でサブディレクトリにある場合は直下へコピーして検証）。アプリ配布時もこのファイルを削除しないでください。
- **オフライン／エアギャップビルド**: 閉域網 CI では事前取得したアーカイブを `VivariumPythonArchivePath` と `VivariumPythonArchiveSha256` で指定してください。同一パスのローカルアーカイブを古いタイムスタンプ（`mtime`）のファイルで差し替える場合も、`VivariumPythonArchiveSha256` を併用すると `.rsp` が更新されて MSBuild の再展開とハッシュ検証が確実に行われます。

## 3. 生成された Python SDK の配布と取り込み方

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

## 4. WPF デスクトップ統合サンプル（`Vivarium.DesktopSample`）

リポジトリ同梱の `samples/Vivarium.DesktopSample` は、実際のデスクトップアプリへの組み込み方を示すサンプルです。

- **標準ロケータ利用**: `Vivarium.Runtime.Supervision.VivariumPythonLocator` を直接使用し、同梱 Python 検証ビルド（`-p:TestBundledPython=true`）に対応します。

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

# ポータブル CPython を自動同梱してスモークテストする（Windows）
dotnet build samples/Vivarium.DesktopSample/Vivarium.DesktopSample.csproj -c Release -p:TestBundledPython=true
dotnet run --project samples/Vivarium.DesktopSample -c Release -p:TestBundledPython=true --no-build -- --headless-smoke --require-bundled-python
```

## 関連リンク

- [内蔵スクリプトランナーを組み込む](embed-python-script-runner.md)
- [VS Code や Jupyter から接続する](attach-from-vscode-or-jupyter.md)
- [UI スレッド同期と対話型トランザクションを制御する](marshal-to-ui-thread.md)
- [共有メモリで大容量テンソルをゼロコピー転送する](transfer-zero-copy-tensors.md)
