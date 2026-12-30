---
sidebar_position: 7
---

# スタンドアロン CPython 環境と SDK を同梱・配布する

エンドユーザー環境に Python がインストールされていなくても動作するよう、隔離済みの CPython ランタイムと必要な pip パッケージをアプリに同梱・配布できます。

## 1. ビルド時に CLI でバンドルする（推奨）

`vivarium python bundle` は SHA-256 固定マニフェスト（CPython `3.14.11` / `3.15.3` の 16 エントリ）からアーカイブを取得・検証・展開します。

```bash
# 最小構成（Windows では既定で embed、macOS / Linux では standalone）
cargo run -p vivarium-cli -- python bundle \
  --output-dir ./dist/app \
  --cache-dir ./cache/python

# NumPy などの追加パッケージを含める場合（standalone が自動選択されます）
cargo run -p vivarium-cli -- python bundle \
  --output-dir ./dist/app \
  --version 3.14.11 \
  --distribution standalone \
  --package "numpy>=2.0" \
  --cache-dir ./cache/python
```

オフライン CI 環境や社内ミラーでは `--wheelhouse` と `--offline` を併用します。

```bash
cargo run -p vivarium-cli -- python bundle \
  --output-dir ./dist/app \
  --requirements requirements.txt \
  --wheelhouse ./wheels \
  --offline
```

出力先の `.vivarium-stamp.json` にバージョン・ディストリビューション・RID・アーカイブ SHA-256・依存一覧を記録するため、2 回目以降は一致すれば数ミリ秒でスキップされます。

## 2. 実行時に C ABI / TypeScript からプロビジョニングする

配布サイズを抑えたい場合は、アプリ初回起動時に `vivarium_python_ensure_bundle`（TypeScript: `ensurePythonBundle`）を呼び出してユーザーディレクトリへ配置できます。

```ts
import { ensurePythonBundle } from "@vivarium/host";

const { executablePath, cacheHit } = ensurePythonBundle({
  outputDir: appDataRuntimeDir,
  version: "3.14.11",
  packages: ["numpy>=2.0"],
});
```

`vivarium-ffi` を最小バイナリにしたい場合は、ビルド時に `--no-default-features` を付けて `python-provisioner` 機能を無効化できます。

## 3. 配置レイアウトと隔離動作

```text
<app_base_directory>/
├── MyApp.exe
├── vivarium_ffi.dll
└── python/
    ├── python.exe           # POSIX では bin/python3
    ├── sitecustomize.py     # Windows embed で PYTHONPATH を安全に中継
    └── .vivarium-stamp.json
```

`embed` 配布では `python*._pth` ファイルを自動パッチして `import site` を有効にし、`sitecustomize.py` を通じて `PYTHONPATH` 上の生成 SDK を読み込めるようにします。ユーザーのシステム `PYTHONHOME` や `site-packages` には影響しません。

## 4. 安全性とプラットフォーム対応

- `fs2` ファイルロックにより並列ビルド時のキャッシュ破損を防止
- tar / zip 展開時のパストラバーサル（`..` や絶対パス）を拒否
- Windows 非管理者環境での symlink コピーフォールバック
- `__pycache__` と `test` ディレクトリを自動除去して配布サイズを削減
