---
sidebar_position: 3
---

# C++20 ネイティブホストを CMake で構築・組み込む

`bindings/cpp` は外部サードパーティライブラリへの依存がないヘッダーオンリー C++20 パッケージ（`Vivarium::vivarium`）です。UTF-8 JSON パーサー・ライター、`Expected<T, E>`、Base64 変換、`vivarium::Contract<Handler>` ビルダーを内蔵しています。

## 前提条件

- CMake 3.20 以上
- C++20 対応コンパイラ（MSVC `/W4 /WX`・Clang・GCC `-Wall -Wextra -Werror`）
- ビルド済みの `vivarium_ffi` 共有ライブラリ（`cargo build --release -p vivarium-ffi`）

## 1. CMake パッケージをインストール／参照する

```bash
cargo build --release -p vivarium-ffi
cmake -S bindings/cpp -B artifacts/cpp-pkg-build -DCMAKE_BUILD_TYPE=Release
cmake --install artifacts/cpp-pkg-build --prefix artifacts/cpp-pkg-install
```

インストール先には `VivariumConfig.cmake`・`VivariumConfigVersion.cmake`（`SameMajorVersion`）・`vivarium_ffi` 共有ライブラリ（Windows ではインポートライブラリ含む）が配置されます。

利用側の `CMakeLists.txt` では `find_package(Vivarium 0.1.0 REQUIRED)` で `Vivarium::vivarium` にリンクします。`Vivarium::vivarium` は `Vivarium::vivarium_ffi`（`SHARED IMPORTED`）および非 Windows 環境の `Threads::Threads` を推移的にリンクします。

```cmake
find_package(Vivarium 0.1.0 REQUIRED)
target_link_libraries(my_host PRIVATE Vivarium::vivarium)
# Windows では vivarium_ffi.dll を実行ファイルと同じディレクトリへコピー
vivarium_copy_runtime_dlls(my_host)
```

## 2. DTO マクロと `vivarium::Contract<Handler>` で契約を定義する

`#include <vivarium/vivarium.hpp>` は自動的に `vivarium/contract.hpp` を読み込みます。グローバルスコープで `VIVARIUM_ENUM`・`VIVARIUM_STRUCT`・`VIVARIUM_STRUCT_FIELDS`（デフォルト値付きフィールド対応）・`VIVARIUM_STRUCT_EMPTY`・`VIVARIUM_UNION` を使って DTO を登録し、`vivarium::Contract<Handler>` にメンバ関数を登録します。

```cpp
#include <vivarium/vivarium.hpp>

enum class ShapeKind : int32_t { Circle = 0, Rectangle = 1 };
struct CanvasItem { int32_t id = 0; std::string name; ShapeKind kind = ShapeKind::Circle; };
struct ItemNotFound { int32_t id = 0; };
using StudioError = std::variant<ItemNotFound>;

VIVARIUM_ENUM(ShapeKind, Circle, Rectangle)
VIVARIUM_STRUCT(CanvasItem, id, name, kind)
VIVARIUM_STRUCT(ItemNotFound, id)
VIVARIUM_UNION(StudioError, ItemNotFound)

struct StudioHandler {
    std::vector<CanvasItem> items;

    CanvasItem add_item(const std::string& name, ShapeKind kind) {
        CanvasItem item{static_cast<int32_t>(items.size() + 1), name, kind};
        items.push_back(item);
        return item;
    }

    vivarium::Expected<CanvasItem, StudioError> get_item(int32_t id) const noexcept {
        for (const auto& it : items) {
            if (it.id == id) return it;
        }
        return vivarium::Expected<CanvasItem, StudioError>::err(ItemNotFound{id});
    }
};

vivarium::Contract<StudioHandler> contract("my_studio");
contract
    .command("canvas.add_item", &StudioHandler::add_item,
             vivarium::arg("name"),
             vivarium::arg("kind", ShapeKind::Circle))
    .query("canvas.get_item", &StudioHandler::get_item, vivarium::arg("id"));

contract.export_python_sdk("./sdk_out");
StudioHandler handler;
auto host = contract.make_host(handler);
host->start();
```

フィールド既定値を構造体側で持たせたい場合は `VIVARIUM_STRUCT_FIELDS` と `VIVARIUM_FIELD_DEFAULT` を使用します。

```cpp
struct Vec2 { double x = 0.0; double y = 0.0; double z = 0.0; };
VIVARIUM_STRUCT_FIELDS(
    Vec2,
    VIVARIUM_FIELD(x),
    VIVARIUM_FIELD(y),
    VIVARIUM_FIELD_DEFAULT(z, 0.0))
```

## 3. `make_host` で起動し、`run_script` で Python を実行する

`contract.make_host(handler, opts, tx_callbacks)` は内部ディスパッチャを `std::shared_ptr` で保持するため、一時的な `Contract` から `make_host` を呼んでも安全に動作します（`handler` 自身の寿命のみ `host` より長く保ってください）。

`host->run_script(script_opts)` を使うと、内蔵スクリプトランナーで Python スクリプトを実行して標準出力・終了コードを受け取れます。`~Host()` デストラクタは実行中ワーカーの完了を待ってからネイティブハンドルを解放します。

## サンプルのビルドと実行

```bash
cmake -S samples/cpp -B artifacts/cpp-sample-build -DCMAKE_BUILD_TYPE=Release
cmake --build artifacts/cpp-sample-build --config Release
./artifacts/cpp-sample-build/vivarium_sample_cpp
```

- サンプル全体: `samples/cpp/main.cpp`
- ユニットテスト: `bindings/cpp/tests/cpp_binding_tests.cpp`
- API 詳細: [C++20 API リファレンス](../reference/api/cpp-sdk.md)
