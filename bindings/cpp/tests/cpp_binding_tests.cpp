/// @file cpp_binding_tests.cpp
/// @brief Unit tests for `vivarium::Json`, `RequestContext`, and `SharedBlob`/`SharedTensor` move semantics.

#include <vivarium/vivarium.hpp>

#include <cassert>
#include <iostream>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace {

struct FwdNode;
struct FwdUnionBranch;
struct FwdUnionEmpty;
using FwdUnion = std::variant<FwdUnionBranch, FwdUnionEmpty>;

/// @brief Struct holding a vector of a forward-declared `std::variant` union.
struct FwdNode {
    /// @brief Nested union items referencing the later-defined variant structs.
    std::vector<FwdUnion> items = {};
};

/// @brief Union branch containing `FwdNode` by value.
struct FwdUnionBranch {
    /// @brief Child node stored by value.
    FwdNode child{};
};

/// @brief Empty union branch.
struct FwdUnionEmpty {};

}  // namespace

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
    assert(t1.span().empty());

    // 8. Forward-declared union variant structs and std::variant alias inside struct containers.
    FwdNode fwd_node;
    fwd_node.items.push_back(FwdUnionEmpty{});
    fwd_node.items.push_back(FwdUnionBranch{FwdNode{}});
    assert(fwd_node.items.size() == 2);

    std::cout << "CPP_BINDING_TESTS_OK\n";
    return 0;
}
