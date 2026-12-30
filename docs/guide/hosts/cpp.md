---
id: host-cpp
title: C++20 ホストガイド
sidebar_position: 7
---

# C++20 ヘッダーオンリーホストガイド

`bindings/cpp` は **外部サードパーティ依存ゼロ** (`nlohmann/json` 不要) の C++20 ヘッダーオンリーパッケージ (`Vivarium::vivarium`) です。

## 特徴

- 自前 UTF-8 JSON パーサー / ライター内蔵
- `Expected<T, E>` による例外不要の型付きエラーハンドリング
- 5 フェーズ・トポロジカルソート出力により MSVC `/W4 /WX`・Clang/GCC `-Wall -Wextra -Werror` で警告ゼロ
- `cmake --install` 対応、`VivariumTools.cmake` に `vivarium_codegen` / `vivarium_bundle_python` を同梱

## インストールとビルド

```bash
cmake -S bindings/cpp -B artifacts/cpp-pkg-build
cmake --install artifacts/cpp-pkg-build --prefix artifacts/cpp-pkg-install
cmake -S tests/e2e/hosts/cpp_host -B artifacts/cpp-e2e-build -DCMAKE_BUILD_TYPE=Release
cmake --build artifacts/cpp-e2e-build --config Release
```

サンプルは `samples/cpp/main.cpp` を参照してください。
