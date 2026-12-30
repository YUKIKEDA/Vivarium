---
sidebar_position: 3
---

# C++20 ネイティブホストを CMake で構築・組み込む

`bindings/cpp` は外部サードパーティライブラリへの依存がないヘッダーオンリー C++20 パッケージ（`Vivarium::vivarium`）です。UTF-8 JSON パーサー・ライター、`Expected<T, E>`、Base64 変換を内蔵しています。

## 前提条件

- CMake 3.20 以上
- C++20 対応コンパイラ（MSVC `/W4 /WX`・Clang・GCC `-Wall -Wextra -Werror`）
- ビルド済みの `vivarium_ffi` 共有ライブラリ（`cargo build --release -p vivarium-ffi`）

## 1. CMake パッケージをインストール／参照する

```bash
cmake -S bindings/cpp -B artifacts/cpp-pkg-build
cmake --install artifacts/cpp-pkg-build --prefix artifacts/cpp-pkg-install
```

利用側の `CMakeLists.txt` では `find_package(Vivarium)` またはサブディレクトリ参照で `Vivarium::vivarium` にリンクします。`VivariumTools.cmake` に含まれるヘルパー関数でコード生成や Python バンドル同梱を CMake から呼び出せます。

```cmake
find_package(Vivarium REQUIRED)
target_link_libraries(my_host PRIVATE Vivarium::vivarium)
```

## 契約定義の方法: `vivarium::Contract` と `.viv` スキーマ

C++20 単体のアプリに組み込む場合は、`.viv` やビルド時コード生成ステップが不要な **`vivarium::Contract`（`vivarium/contract.hpp`）** を利用できます。複数言語で契約を共有する場合は **`.viv` スキーマ** を選択してください。

### `vivarium::Contract` と DTO マクロで定義する（`.viv` 不要・ヘッダーオンリー）

`#include <vivarium/vivarium.hpp>` は自動的に `vivarium/contract.hpp` を読み込みます。グローバルスコープで `VIVARIUM_ENUM`・`VIVARIUM_STRUCT`・`VIVARIUM_STRUCT_EMPTY`・`VIVARIUM_UNION` を使って DTO を登録し、`vivarium::Contract<Handler>` にメンバ関数を登録します。`vivarium::Expected<T, E>`（または `Expected<void, E>`）を返すと、型付きドメインエラー（`throws`）と Python ゲスト SDK 生成が自動で連携します。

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

    vivarium::Expected<CanvasItem, StudioError> get_item(int32_t id) const {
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

contract.export_python_sdk("./sdk_out");  // Rust コアの同一生成器を使用
StudioHandler handler;
auto host = contract.make_host(handler);
host->start();
```

完全なテスト例は `bindings/cpp/tests/cpp_binding_tests.cpp` を参照してください。

### `.viv` スキーマで定義する（複数言語共有）

## 2. ハンドラを実装する

生成された `vivarium_contract.hpp` の `<Pkg>Handler` を継承し、`vivarium::Expected<T, E>` で成功値または型付きエラーを返します。

```cpp
#include "vivarium_contract.hpp"
#include <cstring>
#include <mutex>

class SampleHandler final : public studio::StudioHandler {
public:
    explicit SampleHandler(SampleState& st) : st_(st) {}

    vivarium::Expected<studio::Note, studio::StudioError> note_add(
        const vivarium::RequestContext& ctx,
        const std::string& text) override {
        if (text.find_first_not_of(" \t\r\n") == std::string::npos) {
            return vivarium::Expected<studio::Note, studio::StudioError>::err(
                studio::StudioErrorInvalidText{"text must not be empty"});
        }
        studio::Note note;
        {
            std::lock_guard lock(st_.mu);
            note.id = ++st_.next_id;
            note.text = text;
            st_.notes.push_back(note);
        }
        ctx.host->publish_event(studio::events::kNoteAdded, note.to_json());
        return note;
    }

    vivarium::Expected<vivarium::TensorRef, vivarium::RpcError> tensor_alloc_f32(
        const vivarium::RequestContext& ctx,
        int64_t count,
        float fill) override {
        auto tensor = ctx.alloc_tensor<float>("f32", {count});
        for (float& v : tensor.span()) v = fill;
        return tensor.descriptor();
    }

    vivarium::Expected<double, vivarium::RpcError> tensor_sum_f32(
        const vivarium::RequestContext& ctx,
        const vivarium::TensorRef& tensor) override {
        auto pin = ctx.pin_lease(tensor.blob.lease_id);
        auto bytes = pin.cspan();
        if (tensor.blob.byte_length < 0 || static_cast<size_t>(tensor.blob.byte_length) > bytes.size()) {
            return vivarium::Expected<double, vivarium::RpcError>::err(
                vivarium::RpcError::make(vivarium::kErrSharedMemory, "tensor ref exceeds pinned lease bounds"));
        }
        size_t n = static_cast<size_t>(tensor.blob.byte_length) / sizeof(float);
        double sum = 0.0;
        for (size_t i = 0; i < n; ++i) {
            float v = 0.0f;
            std::memcpy(&v, bytes.data() + i * sizeof(float), sizeof(float));
            sum += static_cast<double>(v);
        }
        return sum;
    }

private:
    SampleState& st_;
};
```

## 3. `vivarium::Host` を起動する

```cpp
vivarium::HostOptions opts;
opts.window_title = "My C++20 App";
opts.enable_session_discovery = true;

vivarium::Host host(
    studio::kSchemaJson,
    [&](const vivarium::RequestContext& ctx, const std::string& method, const vivarium::Json& params) {
        return studio::dispatch_request(handler, ctx, method, params);
    },
    studio::is_query,
    opts,
    tx_callbacks);

host.start();
```

`host.run_script(script_opts)` を使うと、内蔵スクリプトランナーで Python スクリプトを実行して標準出力・終了コードを受け取れます。`~Host()` デストラクタは実行中ワーカーの完了を待ってからネイティブハンドルを解放します。

## サンプルのビルドと実行

```bash
# .viv スキーマ方式
cmake -S samples/cpp -B artifacts/cpp-sample-build -DCMAKE_BUILD_TYPE=Release
cmake --build artifacts/cpp-sample-build --config Release
./artifacts/cpp-sample-build/vivarium_sample_cpp

# vivarium/contract.hpp 直接定義方式（.viv 不要）
cmake -S samples/cpp-contract -B artifacts/cpp-contract-sample-build -DCMAKE_BUILD_TYPE=Release
cmake --build artifacts/cpp-contract-sample-build --config Release
./artifacts/cpp-contract-sample-build/vivarium_sample_cpp_contract
```

- サンプル全体（`.viv` 方式）: `samples/cpp/main.cpp`
- サンプル全体（`vivarium/contract.hpp` 方式）: `samples/cpp-contract/main.cpp`
- API 詳細: [C++20 API リファレンス](../reference/api/cpp-sdk.md)
