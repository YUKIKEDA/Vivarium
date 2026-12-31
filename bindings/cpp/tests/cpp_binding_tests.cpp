/// @file cpp_binding_tests.cpp
/// @brief Unit tests for `vivarium::Json`, `RequestContext`, and `SharedBlob`/`SharedTensor` move semantics.

#include <vivarium/vivarium.hpp>

#include <cassert>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace {

struct FwdNode;
struct FwdUnionBranch;
/// @brief Empty union branch.
struct FwdUnionEmpty {};
using FwdUnion = std::variant<FwdUnionBranch, FwdUnionEmpty>;

/// @brief Struct holding a vector of a forward-declared `std::variant` union.
struct FwdNode {
    /// @brief Nested union items referencing the later-defined variant structs.
    std::vector<FwdUnion> items;
};

/// @brief Union branch containing `FwdNode` by value.
struct FwdUnionBranch {
    /// @brief Child node stored by value.
    FwdNode child;
};

/// @brief Primitive shape kind used to verify `VIVARIUM_ENUM`.
enum class CfShapeKind : int32_t {
    /// @brief Circular primitive.
    Circle = 0,
    /// @brief Rectangular primitive.
    Rectangle = 1,
};

/// @brief Contract struct carrying enum, nested bytes, and string fields.
struct CfItem {
    /// @brief Assigned item identifier.
    int32_t id = 0;
    /// @brief Display label.
    std::string name;
    /// @brief Shape kind discriminant.
    CfShapeKind kind = CfShapeKind::Circle;
    /// @brief Arbitrary binary tag encoded as Base64 on the wire.
    std::vector<uint8_t> tag;
};

/// @brief Event payload emitted when an item is added.
struct CfItemAdded {
    /// @brief Added item identifier.
    int32_t id = 0;
    /// @brief Added item name.
    std::string name;
};

/// @brief Empty struct variant verifying `VIVARIUM_STRUCT_EMPTY`.
struct CfEmptyErr {};

/// @brief Domain error variant carrying a missing item ID.
struct CfItemNotFound {
    /// @brief Missing item identifier.
    int32_t id = 0;
};

/// @brief Tagged union error returned from C++20 `vivarium::Contract` handlers.
using CfError = std::variant<CfEmptyErr, CfItemNotFound>;

}  // namespace

VIVARIUM_ENUM(CfShapeKind, Circle, Rectangle)
VIVARIUM_STRUCT(CfItem, id, name, kind, tag)
VIVARIUM_STRUCT(CfItemAdded, id, name)
VIVARIUM_STRUCT_EMPTY(CfEmptyErr)
VIVARIUM_STRUCT(CfItemNotFound, id)
VIVARIUM_UNION(CfError, CfEmptyErr, CfItemNotFound)

namespace {

/// @brief Handler class exercised by the C++20 `vivarium::Contract` unit and Python E2E tests.
struct CfHandler {
    /// @brief Stored canvas items.
    std::vector<CfItem> items;
    /// @brief Active host pointer used to broadcast events during command calls.
    vivarium::Host* host = nullptr;

    /// @brief Adds an item using default arguments and publishes `canvas.item_added`.
    /// @param[in] name Display name.
    /// @param[in] kind Shape kind.
    /// @param[in] tag Arbitrary binary tag.
    /// @return Created item snapshot.
    vivarium::Expected<CfItem, CfError> add_item(
        const std::string& name,
        CfShapeKind kind,
        const std::vector<uint8_t>& tag) {
        if (name.empty()) {
            return vivarium::Expected<CfItem, CfError>::err(CfEmptyErr{});
        }
        CfItem item{static_cast<int32_t>(items.size() + 1), name, kind, tag};
        items.push_back(item);
        if (host) {
            host->publish_event(
                "canvas.item_added",
                vivarium::detail::TypeCodec<CfItemAdded>::encode(CfItemAdded{item.id, item.name}));
        }
        return item;
    }

    /// @brief Lists stored items with an optional shape kind filter.
    /// @param[in] filter_kind Optional kind filter.
    /// @return Filtered item vector.
    std::vector<CfItem> list_items(std::optional<CfShapeKind> filter_kind) const {
        if (!filter_kind.has_value()) return items;
        std::vector<CfItem> out;
        for (const auto& it : items) {
            if (it.kind == *filter_kind) out.push_back(it);
        }
        return out;
    }

    /// @brief Looks up an item by ID or returns a typed `CfItemNotFound` error.
    /// @param[in] id Target item identifier.
    /// @return Matching item or `CfError`.
    vivarium::Expected<CfItem, CfError> get_item(int32_t id) const {
        for (const auto& it : items) {
            if (it.id == id) return it;
        }
        return vivarium::Expected<CfItem, CfError>::err(CfItemNotFound{id});
    }

    /// @brief Echoes raw bytes to verify Base64 round-tripping.
    /// @param[in] data Input byte buffer.
    /// @return Identical byte buffer.
    std::vector<uint8_t> echo_bytes(const std::vector<uint8_t>& data) const {
        return data;
    }

    /// @brief Allocates a shared-memory float32 tensor populated with `[1.5, 2.5, 3.5, 4.5]`.
    /// @param[in] ctx Active request context.
    /// @param[in] count Number of elements.
    /// @return Wire tensor descriptor.
    vivarium::TensorRef create_ramp(const vivarium::RequestContext& ctx, int32_t count) const {
        auto tensor = ctx.alloc_tensor<float>("f32", {static_cast<int64_t>(count)});
        auto sp = tensor.span();
        for (int32_t i = 0; i < count; ++i) {
            sp[static_cast<size_t>(i)] = static_cast<float>(i) + 1.5f;
        }
        return tensor.descriptor();
    }

    /// @brief Clears all stored items or returns `CfEmptyErr` when already empty.
    /// @return Void success or typed `CfError`.
    vivarium::Expected<void, CfError> clear() {
        if (items.empty()) {
            return vivarium::Expected<void, CfError>::err(CfEmptyErr{});
        }
        items.clear();
        return {};
    }

    /// @brief Returns the number of stored items (`noexcept` member registration test).
    /// @return Stored item count.
    int32_t item_count() const noexcept {
        return static_cast<int32_t>(items.size());
    }

    /// @brief Accepts a nested struct argument to test non-object and missing-field rejection.
    /// @param[in] item Required item object.
    /// @return Echoed item name.
    std::string check_struct(const CfItem& item) const {
        return item.name;
    }

    /// @brief Throws `std::invalid_argument` inside handler logic to confirm `-32603` mapping.
    void throw_logic_error() const {
        throw std::invalid_argument("business logic failure");
    }

    /// @brief Accepts a floating-point value to test finite-default enforcement.
    /// @param[in] x Floating-point input.
    /// @return Echoed value.
    double check_float(double x) const {
        return x;
    }
};

/// @brief First namespace holding a colliding DTO type name.
namespace ns_a {
/// @brief Colliding DTO in `ns_a`.
struct CollisionDto {
    /// @brief Integer field.
    int32_t a = 0;
};
}  // namespace ns_a

/// @brief Struct exercising `VIVARIUM_STRUCT_FIELDS` required and defaulted fields.
struct DefaultedDto {
    /// @brief Required name field.
    std::string name;
    /// @brief Defaulted label field.
    std::string label;
    /// @brief Defaulted empty list field.
    std::vector<std::string> tags;
    /// @brief Defaulted optional integer field.
    std::optional<int32_t> tag_num;
};

/// @brief Handler exposing `DefaultedDto` for `VIVARIUM_STRUCT_FIELDS` regression testing.
struct DefaultedHandler {
    /// @brief Echoes the decoded `DefaultedDto`.
    /// @param[in] dto Input DTO with optional defaults.
    /// @return Echoed DTO.
    DefaultedDto echo(const DefaultedDto& dto) const {
        return dto;
    }
};

/// @brief Second namespace holding the same unqualified DTO type name.
namespace ns_b {
/// @brief Colliding DTO in `ns_b`.
struct CollisionDto {
    /// @brief String field.
    std::string b;
};
}  // namespace ns_b

}  // namespace

VIVARIUM_STRUCT(ns_a::CollisionDto, a)
VIVARIUM_STRUCT(ns_b::CollisionDto, b)
VIVARIUM_STRUCT_FIELDS(
    DefaultedDto,
    VIVARIUM_FIELD(DefaultedDto, name),
    VIVARIUM_FIELD_DEFAULT(DefaultedDto, label, std::string("pkt")),
    VIVARIUM_FIELD_DEFAULT(DefaultedDto, tags, std::vector<std::string>{}),
    VIVARIUM_FIELD_DEFAULT(DefaultedDto, tag_num, 42))

/// @brief Asserts that `fn()` throws `std::runtime_error`.
/// @tparam Fn Zero-argument callable type.
/// @param[in] fn Callable expected to throw.
/// @param[in] label Descriptive assertion label.
template <typename Fn>
void expect_throws(Fn&& fn, const char* label) {
    bool threw = false;
    try {
        fn();
    } catch (const std::runtime_error&) {
        threw = true;
    }
    if (!threw) {
        std::cerr << "FAIL: expected exception for " << label << "\n";
        std::exit(1);
    }
}

/// @brief Runs all C++20 header-only binding regression tests.
/// @return `0` when every assertion passes.
int main() {
    using vivarium::Json;

    // 1. Exact 64-bit integer roundtrip and rejection of fractional doubles.
    Json jmax = Json::parse("18446744073709551615");
    assert(jmax.as_u64() == 18446744073709551615ULL);
    Json jmin = Json::parse("-9223372036854775808");
    assert(jmin.as_i64() == (-9223372036854775807LL - 1));
    expect_throws([]() { (void)Json(1.5).as_i64(); }, "fractional as_i64");
    expect_throws([]() { (void)Json(1.5).as_u64(); }, "fractional as_u64");

    // 2. Valid UTF-16 surrogate pair decodes cleanly; malformed/lone surrogates are rejected.
    Json emoji = Json::parse("\"\\uD83D\\uDE00\"");
    assert(emoji.as_string() == "\xF0\x9F\x98\x80");
    expect_throws([]() { (void)Json::parse("\"\\uD800\\u0041\""); }, "bad low surrogate");
    expect_throws([]() { (void)Json::parse("\"\\uD800\""); }, "lone high surrogate");
    expect_throws([]() { (void)Json::parse("\"\\uDC00\""); }, "lone low surrogate");

    // 3. Control characters and leading zeros rejected per RFC 8259.
    expect_throws([]() { (void)Json::parse(std::string("\"a\x01""b\"")); }, "unescaped control char");
    expect_throws([]() { (void)Json::parse("0123"); }, "leading zero");
    expect_throws([]() { (void)Json::parse("-01"); }, "negative leading zero");
    assert(Json::parse("0").as_i64() == 0);
    assert(Json::parse("0.5").as_double() == 0.5);

    // 4. Excessive nesting depth rejected instead of overflowing stack.
    std::string deep(300, '[');
    deep.append(300, ']');
    expect_throws([&]() { (void)Json::parse(deep); }, "nesting depth > 256");

    // 5. Float roundtrip invariant.
    Json flt = Json::parse("3.25");
    assert(flt.dump().find('.') != std::string::npos);

    // 6. Null RequestContext fails cleanly instead of dereferencing nullptr.
    vivarium::RequestContext empty_ctx{};
    expect_throws([&]() { (void)empty_ctx.alloc_blob(16); }, "null host alloc_blob");
    expect_throws([&]() { (void)empty_ctx.pin_lease("x"); }, "null host pin_lease");

    // 7. Move assignment compiles and empties source handles safely.
    vivarium::SharedBlob b1(nullptr, nullptr, 0, false);
    vivarium::SharedBlob b2(nullptr, nullptr, 0, true);
    b2 = std::move(b1);
    assert(b1.span().empty());

    vivarium::SharedTensor<float> t1(nullptr, nullptr, 0, vivarium::TensorRef{});
    vivarium::SharedTensor<float> t2(nullptr, nullptr, 0, vivarium::TensorRef{});
    t2 = std::move(t1);
    bool saw_moved_tensor = false;
    try {
        (void)t1.span();
    } catch (const std::logic_error&) {
        saw_moved_tensor = true;
    }
    if (!saw_moved_tensor) {
        std::cerr << "FAIL: expected std::logic_error for moved-from SharedTensor::span()\n";
        return 1;
    }

    // 8. Forward-declared union variant structs and std::variant alias inside struct containers.
    FwdNode fwd_node;
    fwd_node.items.push_back(FwdUnionEmpty{});
    fwd_node.items.push_back(FwdUnionBranch{FwdNode{}});
    assert(fwd_node.items.size() == 2);

    // 9. C++20 Contract -> SchemaIr JSON -> Python SDK export -> live Python E2E round-trip.
    vivarium::Contract<CfHandler> contract("cpp_studio");
    contract
        .command("canvas.add_item", &CfHandler::add_item,
                 vivarium::arg("name"),
                 vivarium::arg("kind", CfShapeKind::Circle),
                 vivarium::arg("tag"))
        .query("canvas.list_items", &CfHandler::list_items,
               vivarium::arg("filter_kind", std::optional<CfShapeKind>{std::nullopt}))
        .query("canvas.get_item", &CfHandler::get_item, vivarium::arg("id"))
        .query("ops.echo_bytes", &CfHandler::echo_bytes, vivarium::arg("data"))
        .command("tensor.create_ramp", &CfHandler::create_ramp, vivarium::arg("count", int32_t{4}))
        .command("canvas.clear", &CfHandler::clear)
        .event<CfItemAdded>("canvas.item_added", "Fired when an item is added.");

    std::string ir_json = contract.schema_json();
    if (ir_json.find("\"schemaVersion\":\"0.1\"") == std::string::npos ||
        ir_json.find("\"int_value\":0") == std::string::npos) {
        std::cerr << "FAIL: unexpected SchemaIr JSON: " << ir_json << "\n";
        return 1;
    }

    auto temp_dir = std::filesystem::temp_directory_path() / "vivarium_cpp_contract_test";
    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);
    std::filesystem::create_directories(temp_dir);
    contract.export_python_sdk(temp_dir);

    auto script_path = temp_dir / "guest_test.py";
    {
        std::ofstream script(script_path, std::ios::binary | std::ios::trunc);
        script << "import math\n"
                  "import cpp_studio as cf\n"
                  "from cpp_studio import CfShapeKind\n"
                  "with cf.connect() as app:\n"
                  "    item = app.canvas.add_item(name='hero', tag=b'\\x00\\xff\\x7f')\n"
                  "    assert item.id == 1 and item.kind == CfShapeKind.Circle\n"
                  "    assert item.tag == b'\\x00\\xff\\x7f'\n"
                  "    assert app.ops.echo_bytes(data=b'\\xde\\xad\\xbe\\xef') == b'\\xde\\xad\\xbe\\xef'\n"
                  "    assert len(app.canvas.list_items(filter_kind=CfShapeKind.Circle)) == 1\n"
                  "    caught = False\n"
                  "    try:\n"
                  "        app.canvas.get_item(id=999)\n"
                  "    except cf.CfErrorError as err:\n"
                  "        caught = isinstance(err.detail, cf.CfErrorCfItemNotFound) and err.detail.id == 999\n"
                  "    assert caught, 'expected CfErrorCfItemNotFound'\n"
                  "    ev = app.poll_event(timeout=1.0)\n"
                  "    assert ev is not None and ev[0] == cf.Events.CANVAS_ITEM_ADDED\n"
                  "    assert ev[1]['id'] == 1 and ev[1]['name'] == 'hero'\n"
                  "    tref = app.tensor.create_ramp(count=4)\n"
                  "    with app.open_tensor(tref) as t:\n"
                  "        vals = list(t.as_memoryview())\n"
                  "        assert all(math.isclose(a, b, rel_tol=1e-6) for a, b in zip(vals, [1.5, 2.5, 3.5, 4.5]))\n"
                  "        try:\n"
                  "            import numpy as np\n"
                  "        except ImportError:\n"
                  "            pass\n"
                  "        else:\n"
                  "            assert np.allclose(np.from_dlpack(t), np.array([1.5, 2.5, 3.5, 4.5], dtype=np.float32))\n"
                  "    app.canvas.clear()\n"
                  "    assert app.canvas.list_items() == []\n"
                  "print('CPP_CONTRACT_E2E_OK')\n";
    }

    CfHandler handler;
    auto host = contract.make_host(handler);
    handler.host = host.get();
    host->start();

    bool saw_ok = false;
    std::string captured;
    vivarium::ScriptOptions sopts;
    sopts.script_path = script_path.string();
    sopts.sdk_directory = temp_dir.string();
    sopts.timeout_ms = 30000;
#ifdef _WIN32
    char* py_env = nullptr;
    size_t py_env_len = 0;
    if (_dupenv_s(&py_env, &py_env_len, "VIVARIUM_TEST_PYTHON") == 0 && py_env && *py_env) {
        sopts.python_executable = py_env;
    }
    std::free(py_env);
#else
    if (const char* py_env = std::getenv("VIVARIUM_TEST_PYTHON"); py_env && *py_env) {
        sopts.python_executable = py_env;
    }
#endif
    sopts.on_output = [&](bool is_stderr, const std::string& line) {
        captured += (is_stderr ? "ERR: " : "OUT: ") + line + "\n";
        if (line.find("CPP_CONTRACT_E2E_OK") != std::string::npos) saw_ok = true;
    };
    auto exit_res = host->run_script(sopts);
    host->stop();
    std::filesystem::remove_all(temp_dir, ec);
    if (exit_res.exit_code != 0 || !saw_ok) {
        std::cerr << "FAIL: C++ Contract Python E2E (exit=" << exit_res.exit_code
                  << ", timed_out=" << exit_res.timed_out << ")\n" << captured;
        return 1;
    }

    // 10. Verify error-code separation (-32602 vs -32603), struct validation, noexcept, and lifetime safety.
    contract
        .query("canvas.item_count", &CfHandler::item_count)
        .query("ops.check_struct", &CfHandler::check_struct, vivarium::arg("item"))
        .command("ops.throw_logic", &CfHandler::throw_logic_error);

    auto r_bad_int = contract.dispatch(handler, empty_ctx, "canvas.get_item", Json::parse(R"({"id":"bad"})"));
    if (r_bad_int.has_value() || r_bad_int.error().code != vivarium::kErrInvalidParams) {
        std::cerr << "FAIL: expected kErrInvalidParams for bad int\n";
        return 1;
    }
    auto r_non_obj = contract.dispatch(handler, empty_ctx, "ops.check_struct", Json::parse(R"({"item":"not_an_object"})"));
    if (r_non_obj.has_value() || r_non_obj.error().code != vivarium::kErrInvalidParams) {
        std::cerr << "FAIL: expected kErrInvalidParams for non-object struct\n";
        return 1;
    }
    auto r_missing = contract.dispatch(handler, empty_ctx, "ops.check_struct", Json::parse(R"({"item":{}})"));
    if (r_missing.has_value() || r_missing.error().code != vivarium::kErrInvalidParams) {
        std::cerr << "FAIL: expected kErrInvalidParams for missing required struct field\n";
        return 1;
    }
    auto r_arr = contract.dispatch(handler, empty_ctx, "canvas.clear", Json::parse("[1,2]"));
    if (r_arr.has_value() || r_arr.error().code != vivarium::kErrInvalidParams) {
        std::cerr << "FAIL: expected kErrInvalidParams for array params on 0-arg method\n";
        return 1;
    }
    auto r_logic = contract.dispatch(handler, empty_ctx, "ops.throw_logic", Json::Object{});
    if (r_logic.has_value() || r_logic.error().code != vivarium::kErrInternal) {
        std::cerr << "FAIL: expected kErrInternal for handler std::invalid_argument\n";
        return 1;
    }
    auto r_noexcept = contract.dispatch(handler, empty_ctx, "canvas.item_count", Json::Object{});
    if (!r_noexcept.has_value() || r_noexcept.value().as_i64() != 0) {
        std::cerr << "FAIL: expected noexcept item_count == 0\n";
        return 1;
    }

    // Chained temporary Contract must not leave dangling `this` inside the returned Host.
    {
        auto temp_host = vivarium::Contract<CfHandler>("cpp_temp")
            .query("canvas.item_count", &CfHandler::item_count)
            .make_host(handler);
        temp_host->start();
        temp_host->stop();
    }

    // Cross-namespace duplicate IR type names must fail at registration time.
    bool saw_dup = false;
    try {
        vivarium::Contract<CfHandler> dup_contract("cpp_dup");
        dup_contract.event<ns_a::CollisionDto>("ev.a");
        dup_contract.event<ns_b::CollisionDto>("ev.b");
    } catch (const std::invalid_argument&) {
        saw_dup = true;
    }
    if (!saw_dup) {
        std::cerr << "FAIL: expected std::invalid_argument for cross-namespace DTO collision\n";
        return 1;
    }

    // Non-finite float defaults must fail at registration time.
    bool saw_nan = false;
    try {
        vivarium::Contract<CfHandler> nan_contract("cpp_nan");
        nan_contract.query("ops.check_float", &CfHandler::check_float,
            vivarium::arg("x", std::numeric_limits<double>::quiet_NaN()));
    } catch (const std::invalid_argument&) {
        saw_nan = true;
    }
    if (!saw_nan) {
        std::cerr << "FAIL: expected std::invalid_argument for NaN default\n";
        return 1;
    }

    // 11. Verify VIVARIUM_STRUCT_FIELDS applies omitted defaults and preserves explicit null.
    DefaultedHandler def_handler;
    vivarium::Contract<DefaultedHandler> def_contract("cpp_defaults");
    def_contract.query("ops.echo", &DefaultedHandler::echo, vivarium::arg("dto"));
    std::string def_schema = def_contract.schema_json();
    if (def_schema.find("\"empty_list\"") == std::string::npos ||
        def_schema.find("\"pkt\"") == std::string::npos) {
        std::cerr << "FAIL: missing defaults in schema JSON: " << def_schema << "\n";
        return 1;
    }
    auto r_def_omitted = def_contract.dispatch(
        def_handler, empty_ctx, "ops.echo", Json::parse(R"({"dto":{"name":"item"}})"));
    if (!r_def_omitted.has_value() ||
        r_def_omitted.value().at("label").as_string() != "pkt" ||
        !r_def_omitted.value().at("tags").as_array().empty() ||
        r_def_omitted.value().at("tag_num").as_i64() != 42) {
        std::cerr << "FAIL: unexpected omitted defaulted DTO result\n";
        return 1;
    }
    auto r_def_null = def_contract.dispatch(
        def_handler, empty_ctx, "ops.echo", Json::parse(R"({"dto":{"name":"item","tag_num":null}})"));
    if (!r_def_null.has_value() || !r_def_null.value().at("tag_num").is_null()) {
        std::cerr << "FAIL: explicit null on optional defaulted field should decode as null\n";
        return 1;
    }

    // 12. Duplicate event topics must throw std::invalid_argument at registration time.
    bool saw_dup_ev = false;
    try {
        vivarium::Contract<CfHandler> dup_ev_contract("cpp_dup_ev");
        dup_ev_contract.event<CfItem>("ev.same");
        dup_ev_contract.event<CfItem>("ev.same");
    } catch (const std::invalid_argument&) {
        saw_dup_ev = true;
    }
    if (!saw_dup_ev) {
        std::cerr << "FAIL: expected std::invalid_argument for duplicate event topic\n";
        return 1;
    }

    // 13. Verify C++20 ABI parity helpers (instance_id, session_file_path, release_lease,
    // export_dlpack, resolve_python, and SharedTensor::span validation).
    {
        vivarium::HostOptions opts;
        opts.max_frame_bytes = 1024 * 1024;
        opts.max_concurrent_sessions = 4;
        opts.handshake_timeout_ms = 5000;
        opts.on_session_closed = [](uint64_t) {};
        vivarium::Host parity_host(
            def_schema,
            [](const vivarium::RequestContext&, const std::string&, const Json&) {
                return vivarium::Expected<Json, vivarium::RpcError>(Json(nullptr));
            },
            [](const std::string&) { return false; },
            std::move(opts));
        parity_host.start();
        if (parity_host.instance_id().empty()) {
            std::cerr << "FAIL: instance_id should be non-empty\n";
            return 1;
        }
        (void)parity_host.session_file_path();
        (void)parity_host.wakeup_handle();

        auto t = parity_host.alloc_tensor<float>("f32", {2, 2}, false, 0);
        auto sp = t.span();
        if (sp.size() != 4) {
            std::cerr << "FAIL: unexpected tensor span size\n";
            return 1;
        }
        sp[0] = 3.5f;
        std::string tref_json = t.descriptor().to_json().dump();
        auto dlp = parity_host.export_dlpack(tref_json);
        if (!dlp.get() || dlp.get()->dl_tensor.ndim != 2) {
            std::cerr << "FAIL: export_dlpack returned invalid tensor\n";
            return 1;
        }
        dlp.reset();

        // Wrong dtype view must fail span() validation cleanly.
        bool saw_dtype_mismatch = false;
        try {
            auto bad_t = parity_host.alloc_tensor<double>("f32", {2}, false, 0);
            (void)bad_t.span();
        } catch (const std::logic_error&) {
            saw_dtype_mismatch = true;
        }
        if (!saw_dtype_mismatch) {
            std::cerr << "FAIL: expected std::logic_error on dtype mismatch in SharedTensor::span()\n";
            return 1;
        }

        // Negative outer dimension with zero inner dimension must still be rejected.
        {
            vivarium_host_config_t cfg{};
            cfg.schema_json = def_schema.c_str();
            vivarium_host_t* raw_h = nullptr;
            if (vivarium_host_create(&cfg, &raw_h) != VIVARIUM_OK || !raw_h) {
                std::cerr << "FAIL: vivarium_host_create for negative-dim test\n";
                return 1;
            }
            char* raw_desc = nullptr;
            vivarium_shm_pin_t* raw_pin = nullptr;
            void* raw_ptr = nullptr;
            if (vivarium_shm_alloc_blob(raw_h, 16, 0, 0, &raw_desc, &raw_pin, &raw_ptr) != VIVARIUM_OK) {
                vivarium_host_destroy(raw_h);
                std::cerr << "FAIL: vivarium_shm_alloc_blob for negative-dim test\n";
                return 1;
            }
            if (raw_desc) {
                vivarium_string_free(raw_desc);
            }
            vivarium::TensorRef neg_ref;
            neg_ref.dtype = "f32";
            neg_ref.shape = {-1, 0};
            neg_ref.byte_strides = {0, 4};
            bool saw_neg_outer = false;
            {
                vivarium::SharedTensor<float> neg_t(raw_pin, raw_ptr, 16, std::move(neg_ref));
                try {
                    (void)neg_t.span();
                } catch (const std::logic_error&) {
                    saw_neg_outer = true;
                }
            }
            vivarium_host_destroy(raw_h);
            if (!saw_neg_outer) {
                std::cerr << "FAIL: expected std::logic_error for shape {-1, 0} in SharedTensor::span()\n";
                return 1;
            }
        }

        // Float16 tensor allocation and span() view must map cleanly to dtype "f16".
        {
            auto f16_t = parity_host.alloc_tensor<vivarium::Float16>("f16", {2}, false, 0);
            auto f16_sp = f16_t.span();
            if (f16_sp.size() != 2 || f16_t.descriptor().dtype != "f16") {
                std::cerr << "FAIL: unexpected Float16 tensor shape or dtype\n";
                return 1;
            }
            f16_sp[0].bits = 0x3C00;
            f16_sp[1].bits = 0x4000;
        }

        parity_host.release_lease(t.descriptor().blob.lease_id);

        // Throwing on_output callback must not terminate pump_loop or block script exit delivery.
        {
            const std::filesystem::path script = std::filesystem::temp_directory_path() / "vivarium_cpp_throw_out.py";
            {
                std::ofstream out(script, std::ios::binary | std::ios::trunc);
                out << "print('CPP_THROW_TRIGGER', flush=True)\n";
            }
            try {
                auto py = vivarium::resolve_python();
                bool threw = false;
                vivarium::ScriptOptions throw_opts;
                throw_opts.script_path = script.string();
                throw_opts.python_executable = py.executable_path;
                throw_opts.timeout_ms = 15000;
                throw_opts.on_output = [&](bool, const std::string&) {
                    if (!threw) {
                        threw = true;
                        throw std::runtime_error("simulated on_output exception");
                    }
                };
                auto throw_res = parity_host.run_script(throw_opts);
                std::filesystem::remove(script);
                if (throw_res.exit_code != 0 || !threw) {
                    std::cerr << "FAIL: throwing on_output broke script execution (exit=" << throw_res.exit_code << ")\n";
                    return 1;
                }
            } catch (const std::runtime_error&) {
                std::filesystem::remove(script);
            }
        }

        parity_host.stop();
        // spawn_script after stop() must throw immediately instead of hanging.
        bool saw_stopped_spawn = false;
        try {
            vivarium::ScriptOptions stopped_opts;
            stopped_opts.script_path = "noop.py";
            (void)parity_host.spawn_script(stopped_opts);
        } catch (const std::runtime_error&) {
            saw_stopped_spawn = true;
        }
        if (!saw_stopped_spawn) {
            std::cerr << "FAIL: expected runtime_error when spawning script after stop()\n";
            return 1;
        }
    }

    try {
        auto py = vivarium::resolve_python();
        if (py.executable_path.empty()) {
            std::cerr << "FAIL: resolve_python returned empty path\n";
            return 1;
        }
    } catch (const std::runtime_error&) {
        // Acceptable in stripped containers without system Python.
    }

    std::cout << "CPP_BINDING_TESTS_OK\n";
    return 0;
}
