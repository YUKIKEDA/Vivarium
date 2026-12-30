---
id: host-csharp
title: C# (.NET 8 NativeAOT) ホストガイド
sidebar_position: 6
---

# C# (.NET 8+ / NativeAOT) ホストガイド

`bindings/csharp/Vivarium` は `[LibraryImport("vivarium_ffi")]` ベースの **リフレクションゼロ・NativeAOT / Trim 警告ゼロ** パッケージです。

## 特徴

- 生成コード (`VivariumContract.g.cs`) は `Utf8JsonReader` / `Utf8JsonWriter` のみを使用
- `DispatchAsync` は同期パース後に `Invoke_*` 非同期ヘルパーを呼び出し、C# 12 (`net8.0`) で `CS9202` を回避
- `VivariumHostOptions.CommandScheduler` で WPF / WinUI / Avalonia などの UI スレッドにコマンドを配送可能
- `SharedBlob.AsSpan()` / `SharedTensor<T>.AsSpan()` でゼロコピーアクセス

## ビルドと発行

```bash
dotnet build bindings/csharp/Vivarium/Vivarium.csproj -c Release
dotnet pack bindings/csharp/Vivarium/Vivarium.csproj -c Release -o artifacts/nuget
dotnet publish tests/e2e/hosts/csharp_host/csharp_host.csproj -c Release -p:PublishAot=true -o artifacts/csharp-aot
```

サンプルは `samples/csharp/Program.cs` を参照してください。
