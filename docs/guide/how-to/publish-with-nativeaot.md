---
sidebar_position: 7
---

# NativeAOT でパブリッシュする

Vivarium は実行時リフレクションを使わず、Roslyn Source Generator で静的シリアライズコードを生成するため、`PublishAot=true` で警告ゼロのパブリッシュが可能です。`Vivarium.Runtime` は共通ネイティブコア `vivarium_core`（Windows: `vivarium_core.dll`、Linux: `libvivarium_core.so`、macOS: `libvivarium_core.dylib`）を `[LibraryImport]` で利用するため、パブリッシュ出力にはネイティブバイナリが自動で同梱されます。

## 1. 必要なビルドツール

- **Windows**: Visual Studio Build Tools（Desktop development with C++ / MSVC リンカー）
- **Linux**: `gcc` および `zlib1g-dev`

```bash
# Ubuntu / Debian の例
sudo apt-get update
sudo apt-get install -y gcc zlib1g-dev
```

ホストプロジェクトの `.csproj` には `<IsAotCompatible>true</IsAotCompatible>` を設定しておきます（`tests/Vivarium.TestHost/Vivarium.TestHost.csproj` を参照）。

## 2. パブリッシュコマンド

```bash
dotnet publish tests/Vivarium.TestHost/Vivarium.TestHost.csproj \
  -c Release \
  /p:PublishAot=true \
  -o ./artifacts/aot
```

Vivarium のコアライブラリ（`Vivarium.Abstractions` / `Vivarium.Runtime`）はどちらも `IsAotCompatible=true` および `IsTrimmable=true` が有効であり、トリミング・AOT 警告ゼロでパブリッシュできます。

## 3. AOT 環境で使える動的型（`JsonElement` / `object`）

`Vivarium.Generator` は `System.Text.Json.JsonElement` と `object` を認識し、それぞれ `VivariumWireJson.WriteJsonElement` / `VivariumWireJson.WriteAny` を生成します。

- `WriteJsonElement`: `JsonElement` をリフレクションなしで出力（`Undefined` は `null` 扱い）。
- `WriteAny`: `null`, `JsonElement`, `bool`, 整数型（`byte`/`sbyte`/`short`/`ushort`/`int`/`uint`/`long`/`ulong`）, 浮動小数・`decimal`, `string` をゼロリフレクションで出力。未対応のカスタム型を渡すと `JsonException` を送出します。

任意の複合型を送りたい場合は、専用の `record` DTO を定義して属性経由で静的に型付けしてください。

## 4. ネイティブバイナリに対する E2E 検証

`VIVARIUM_AOT_TEST_HOST_BIN` 環境変数にパブリッシュ済みバイナリを指定して `pytest` を実行すると、JIT と NativeAOT の双方に対して全 E2E テストが実行されます。

```bash
# Linux / macOS
VIVARIUM_AOT_TEST_HOST_BIN=./artifacts/aot/Vivarium.TestHost PYTHONPATH=python pytest -v tests/python_e2e
```

```powershell
# Windows (PowerShell)
$env:VIVARIUM_AOT_TEST_HOST_BIN = "./artifacts/aot/Vivarium.TestHost.exe"
$env:PYTHONPATH = "python"
pytest -v tests/python_e2e
```
