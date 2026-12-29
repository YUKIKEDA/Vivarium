---
sidebar_position: 9
---

# C++20 ネイティブホストを構築する

`cpp/` にある `vivarium_cpp` ライブラリは、外部ライブラリ依存ゼロで Windows、Linux、macOS の 3 OS 上に Vivarium Wire Protocol v1.0 互換ホストを組み込むための C++20 実装です。C# 版と同じ `vivarium.schema.json` とバイト一致の Python SDK を出力できます。

## 1. CMake プロジェクトへ組み込む

CMake の `add_subdirectory` で `cpp/` を追加し、`vivarium::cpp` ターゲットへリンクします。

```cmake
add_subdirectory(path/to/Vivarium/cpp vivarium_cpp_build)
target_link_libraries(my_app PRIVATE vivarium::cpp)
```

`vivarium_cpp` のビルド時に `python/vivarium_sdk_core/*.py` の 6 ファイルが生バイト配列としてヘッダへ埋め込まれるため、実行時にリポジトリや外部 Python パッケージ・Python インタープリタを一切参照せずにインメモリで SDK を出力できます。

他言語ホストや動的バインディングから利用する場合は、C11 ABI 共有ライブラリ `vivarium::core`（`include/vivarium/c_api.h`）にリンクしてください。

### CMake からのポータブル Python 同梱

インストール済みまたはサブディレクトリの `VivariumBundledPython.cmake` を使うと、スタンドアロン NativeAOT CLI（`vivarium-bundled-python`）または `Vivarium.BundledPython.dll` 経由で CMake ターゲットの横にポータブル CPython を自動展開できます（`--args-file` 経由のため複数 `PACKAGES` 指定や PEP 508 バージョン制約も安全に処理されます）。

```cmake
vivarium_bundle_python(my_app
  PACKAGES numpy==2.2.1
  TOOL_EXECUTABLE /path/to/vivarium-bundled-python
)
```

## 2. Enum と DTO をコードファーストで登録する

グローバル名前空間スコープで `VIVARIUM_ENUM`、`VIVARIUM_DTO`、`VIVARIUM_EMPTY_DTO` マクロを宣言すると、静的 JSON エンコーダ・デコーダとスキーマ定義が同時に生成されます。

```cpp
#include "vivarium/vivarium.hpp"

enum class EntityKind : std::int32_t {
    Mesh = 0,
    Sensor = 1,
};

struct Vec3 {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;
};

struct CreateObjectCommand {
    std::string name;
    EntityKind kind = EntityKind::Mesh;
    std::optional<std::string> tag = std::nullopt;
};

struct GetHistoryQuery {};

VIVARIUM_ENUM(
    EntityKind,
    "Scene entity category.",
    VIVARIUM_ENUM_VALUE(EntityKind, Mesh),
    VIVARIUM_ENUM_VALUE(EntityKind, Sensor))

VIVARIUM_DTO(
    Vec3,
    "3D coordinate.",
    vivarium::field("x", &Vec3::x),
    vivarium::field("y", &Vec3::y),
    vivarium::field("z", &Vec3::z))

VIVARIUM_DTO(
    CreateObjectCommand,
    "Creates a scene object.",
    vivarium::field("name", &CreateObjectCommand::name),
    vivarium::field("kind", &CreateObjectCommand::kind, EntityKind::Mesh),
    vivarium::field("tag", &CreateObjectCommand::tag, std::nullopt))

VIVARIUM_EMPTY_DTO(GetHistoryQuery, "Returns Undo history labels.")
```

`vivarium::field("member", &Type::member, default_value)` の第 3 引数に値を渡すと、スキーマ上の `hasDefault` と `defaultPythonLiteral` が設定されます。`std::optional<T>` の場合は `std::nullopt` を渡すと Python 側の既定値が `None` になります。

## 3. コントラクトとホストを起動する

スタンドアロン登録は `ContractBuilder` を、既存 CQRS クラスへのバインドは `TypedContractBuilder<TApp>` を使用します。

```cpp
#include "vivarium/vivarium.hpp"

int main() {
    vivarium::SingleThreadDispatcherScheduler ui_scheduler;

    vivarium::ContractBuilder builder("my_cpp_app");
    builder.command<CreateObjectCommand>(
        "scene.create_object",
        [](const CreateObjectCommand& cmd, const vivarium::CancellationToken& ct) {
            ct.throw_if_cancelled();
            return Vec3{1.0, 2.0, 3.0};
        });
    builder.query<GetHistoryQuery>(
        "scene.get_history",
        [](const GetHistoryQuery&, const vivarium::CancellationToken&) {
            return std::vector<std::string>{};
        });

    vivarium::Contract contract = builder.build();
    (void)vivarium::export_python_sdk(contract, "./python_sdk");

    vivarium::VivariumHostOptions options;
    options.window_title = "ProjectA - MyCppApp";
    options.dispatcher_scheduler = &ui_scheduler;

    vivarium::VivariumHost host(std::move(contract), std::move(options));
    host.start();

    // host.endpoint() と host.auth_token()、セッション JSON が自動公開されます。
    host.stop();
    return 0;
}
```

## 4. 共有メモリ `TensorRef` とゼロコピー連携

`host.shared_memory()` から `allocate` を呼び出すと、Windows ではページファイルバックド Named Mapping（`win_named`）、Linux と macOS では `0600` 権限のファイルバックドマッピング（`file`、Linux 既定は `/dev/shm`）が確保されます。

```cpp
auto lease = host.shared_memory().allocate("f64", {rows, cols}, /*client_read_only=*/false);
{
    auto pin = lease->pin();
    std::span<double> values = pin.span<double>();
    for (double& v : values) {
        v = 1.0;
    }
    lease->flush();
}
// lease->descriptor() をそのままコマンドの戻り値 TensorRef として返します。
```

RPC 実行スレッド上での `allocate` 呼び出しは自動的に呼び出し元セッション ID に紐付けられ、セッション切断時に `release_session_leases` で解放されます。並行する解放と競合しないよう、ポインタや `std::span<T>` を扱う間は必ず `lease->pin()` を保持してください。

## 5. 内蔵 Python スクリプトを実行する

`host.run_script(...)` は `PythonLocator::resolve` でインタープリタを解決し（明示指定、アプリ同梱 `python/`、`VIRTUAL_ENV`、`PATH` の順）、タイムアウトまたはキャンセル時にプロセスツリーごと終了させます。Windows では Job Object、POSIX ではプロセスグループ（`POSIX_SPAWN_SETPGROUP` と `kill(-pid, SIGKILL)`）を使用します。

```cpp
vivarium::ProcessResult res = host.run_script(
    "plugins/demo.py",
    /*python_executable=*/{},
    /*sdk_directory=*/"./python_sdk",
    /*arguments=*/{},
    /*timeout=*/std::chrono::seconds(5));
```

## 6. ビルド・単体テスト・静的解析・E2E 検証

```bash
cmake -S cpp -B ./artifacts/cpp-build -DCMAKE_BUILD_TYPE=Release \
  -DVIVARIUM_CPP_BUILD_TESTS=ON -DVIVARIUM_CPP_WARNINGS_AS_ERRORS=ON \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build ./artifacts/cpp-build --config Release --parallel
ctest --test-dir ./artifacts/cpp-build -C Release --output-on-failure
```

フォーマット、公開ヘッダの自己完結性、Doxygen コメント網羅性、`clang-tidy` 静的解析は `tools/cpp-checks.ps1` でまとめて実行できます。設定はリポジトリルートの `.clang-format`、`.clang-tidy`、`cpp/Doxyfile` で管理します。

```powershell
pwsh ./tools/cpp-checks.ps1 -Mode format-check
pwsh ./tools/cpp-checks.ps1 -Mode header-check
pwsh ./tools/cpp-checks.ps1 -Mode doc-check
pwsh ./tools/cpp-checks.ps1 -Mode lint -BuildDir ./artifacts/cpp-build
```

`vivarium_cpp_tests` は静的ライブラリ `vivarium_cpp` を、`vivarium_c_api_tests` は共有ライブラリ `vivarium_core` のみをリンクして C11 ABI 境界・DLL import/export・ハンドシェイクタイムアウト・コールバック同期を検証します。

Linux および macOS では、`-DVIVARIUM_CPP_ENABLE_SANITIZERS=ON` を指定して AddressSanitizer と UndefinedBehaviorSanitizer を有効化したデバッグビルドを実行できます。

```bash
cmake -S cpp -B ./artifacts/cpp-build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DVIVARIUM_CPP_BUILD_TESTS=ON -DVIVARIUM_CPP_WARNINGS_AS_ERRORS=ON \
  -DVIVARIUM_CPP_ENABLE_SANITIZERS=ON
cmake --build ./artifacts/cpp-build-asan --parallel
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
  ctest --test-dir ./artifacts/cpp-build-asan --output-on-failure
```

`vivarium_cpp_test_host` をビルドすると、C# の `Vivarium.TestHost` と同じ `sample_app` 契約に対して `pytest` の E2E テストを実行できます。

```bash
VIVARIUM_CPP_TEST_HOST_BIN=./artifacts/cpp-build/vivarium_cpp_test_host \
  PYTHONPATH=python pytest -v tests/python_e2e
```

## 関連リンク

- API リファレンス: [vivarium_cpp API リファレンス](../reference/api/cpp-runtime.md)
- 3 経路のパリティ設計: [ゼロリフレクション設計と C#/Python コード生成パリティ](../explanation/reflection-free-codegen.md)
- ワイヤ仕様: [ワイヤプロトコルとエラーコード](../reference/wire-protocol-and-error-codes.md)
