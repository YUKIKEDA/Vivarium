/// @file main.cpp
/// @brief End-to-end test host executable exercising the C++20 `vivarium.hpp` bindings.

#include "vivarium_contract.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

/// @brief In-memory scene state shared across RPC handlers and transaction callbacks.
struct SceneState {
    /// @brief Guards `next_id`, `entities`, and `snapshot` across concurrent requests.
    std::mutex mu;
    /// @brief Monotonic identifier counter for newly created entities.
    int32_t next_id = 0;
    /// @brief Current list of scene entities.
    std::vector<e2e_app::SceneEntity> entities;
    /// @brief Pre-transaction `(next_id, entities)` checkpoint restored on rollback.
    std::optional<std::pair<int32_t, std::vector<e2e_app::SceneEntity>>> snapshot;
};

/// @brief E2E implementation of the generated `e2e_app::E2eAppHandler` contract.
class E2eAppImpl final : public e2e_app::E2eAppHandler {
public:
    /// @brief Binds the handler to the caller-owned `SceneState`.
    /// @param[in,out] st Mutable state instance outliving this handler.
    explicit E2eAppImpl(SceneState& st) : st_(st) {}

    /// @brief Validates and creates a scene entity, then publishes `events::kSceneEntityCreated`.
    /// @param[in] ctx Per-request execution context providing the host handle.
    /// @param[in] name Non-blank entity name.
    /// @param[in] x Initial X coordinate.
    /// @param[in] y Initial Y coordinate.
    /// @param[in] kind Entity classification enum value.
    /// @param[in] from Origin label recorded under `entity.meta["from"]`.
    /// @return Created entity or `e2e_app::SceneErrorInvalidName`.
    vivarium::Expected<e2e_app::SceneEntity, e2e_app::SceneError> scene_create_entity(
        const vivarium::RequestContext& ctx,
        const std::string& name,
        double x,
        double y,
        e2e_app::EntityKind kind,
        const std::string& from) override {
        if (name.find_first_not_of(" \t\r\n") == std::string::npos) {
            return vivarium::Expected<e2e_app::SceneEntity, e2e_app::SceneError>::err(
                e2e_app::SceneErrorInvalidName{"name must not be empty"});
        }
        e2e_app::SceneEntity entity;
        {
            std::lock_guard lock(st_.mu);
            st_.next_id += 1;
            entity.id = st_.next_id;
            entity.name = name;
            entity.kind = kind;
            entity.pos = e2e_app::Vec2{x, y, 0.0};
            entity.tags = {"created"};
            entity.meta["from"] = vivarium::Json(from);
            st_.entities.push_back(entity);
        }
        // Broadcast outside the state lock so event delivery cannot block queries.
        e2e_app::EntityCreated ev{entity};
        ctx.host->publish_event(e2e_app::events::kSceneEntityCreated, ev.to_json());
        return entity;
    }

    /// @brief Translates the entity matching `id` by `(dx, dy)`.
    /// @param[in] ctx Per-request execution context (unused).
    /// @param[in] id Target entity identifier.
    /// @param[in] dx X displacement.
    /// @param[in] dy Y displacement.
    /// @return Updated entity or `e2e_app::SceneErrorNotFound`.
    vivarium::Expected<e2e_app::SceneEntity, e2e_app::SceneError> scene_move_entity(
        const vivarium::RequestContext& /*ctx*/,
        int32_t id,
        double dx,
        double dy) override {
        std::lock_guard lock(st_.mu);
        for (auto& e : st_.entities) {
            if (e.id == id) {
                e.pos.x += dx;
                e.pos.y += dy;
                return e;
            }
        }
        return vivarium::Expected<e2e_app::SceneEntity, e2e_app::SceneError>::err(
            e2e_app::SceneErrorNotFound{id});
    }

    /// @brief Returns a snapshot copy of all current scene entities.
    /// @param[in] ctx Per-request execution context (unused).
    /// @return Copied vector of entities.
    vivarium::Expected<std::vector<e2e_app::SceneEntity>, vivarium::RpcError> scene_list_entities(
        const vivarium::RequestContext& /*ctx*/) override {
        std::lock_guard lock(st_.mu);
        return st_.entities;
    }

    /// @brief Sleeps for `steps` intervals, reporting progress and honoring cancellation.
    /// @param[in] ctx Per-request execution context checked for cancellation each step.
    /// @param[in] steps Requested iteration count (clamped to at least 1).
    /// @param[in] step_ms Sleep duration per step in milliseconds (clamped to at least 1).
    /// @return Total steps executed, or `RpcError::cancelled()` if cancelled.
    vivarium::Expected<int32_t, vivarium::RpcError> scene_slow_task(
        const vivarium::RequestContext& ctx,
        int32_t steps,
        int32_t step_ms) override {
        int32_t total = std::max(steps, 1);
        for (int32_t i = 0; i < total; ++i) {
            if (ctx.is_cancelled()) {
                return vivarium::Expected<int32_t, vivarium::RpcError>::err(vivarium::RpcError::cancelled());
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(std::max(step_ms, 1)));
            ctx.report_progress(static_cast<double>(i + 1) / static_cast<double>(total), "step " + std::to_string(i + 1));
        }
        return total;
    }

    /// @brief Echoes raw binary bytes verbatim to test Base64 round-trip encoding.
    /// @param[in] ctx Per-request execution context (unused).
    /// @param[in] data Input byte payload.
    /// @return Exact copy of `data`.
    vivarium::Expected<std::vector<uint8_t>, vivarium::RpcError> scene_echo_bytes(
        const vivarium::RequestContext& /*ctx*/,
        const std::vector<uint8_t>& data) override {
        return data;
    }

    /// @brief Echoes `packet` with a suffix identifying the active `shape` variant.
    /// @param[in] ctx Per-request execution context (unused).
    /// @param[in] packet Input binary packet struct.
    /// @param[in] shape Discriminated union variant appended to `packet.label`.
    /// @return Modified `BinaryPacket`.
    vivarium::Expected<e2e_app::BinaryPacket, vivarium::RpcError> scene_echo_packet(
        const vivarium::RequestContext& /*ctx*/,
        const e2e_app::BinaryPacket& packet,
        const e2e_app::ShapeSpec& shape) override {
        e2e_app::BinaryPacket out = packet;
        std::string tag = std::visit([](const auto& s) -> std::string {
            using T = std::decay_t<decltype(s)>;
            if constexpr (std::is_same_v<T, e2e_app::ShapeSpecCircle>) return "circle";
            else if constexpr (std::is_same_v<T, e2e_app::ShapeSpecBox>) return "box:" + s.note;
            else return "empty";
        }, shape);
        out.label = packet.label + ":" + tag;
        return out;
    }

    /// @brief Checks `requested` against a 64-bit limit above `2^53` to verify JSON integer precision.
    /// @param[in] ctx Per-request execution context (unused).
    /// @param[in] requested Requested 64-bit quota value.
    /// @param[in] tags Tag list whose length is added when within quota.
    /// @return `requested + tags.size()`, or `e2e_app::QuotaError` when exceeding `kLimit`.
    vivarium::Expected<int64_t, e2e_app::QuotaError> scene_check_quota(
        const vivarium::RequestContext& /*ctx*/,
        int64_t requested,
        const std::vector<std::string>& tags) override {
        // Exceeds IEEE-754 double's exact integer range (2^53) to catch precision loss.
        constexpr int64_t kLimit = 9007199254740993LL;  // (1LL << 53) + 1
        if (requested > kLimit) {
            return vivarium::Expected<int64_t, e2e_app::QuotaError>::err(
                e2e_app::QuotaError{kLimit, requested});
        }
        return requested + static_cast<int64_t>(tags.size());
    }

    /// @brief Allocates a writable `rows x cols` `f32` shared tensor filled with `fill_value`.
    /// @param[in] ctx Per-request execution context owning the allocation session.
    /// @param[in] rows Matrix row count.
    /// @param[in] cols Matrix column count.
    /// @param[in] fill_value Constant fill value.
    /// @return Wire `vivarium::TensorRef` descriptor.
    vivarium::Expected<vivarium::TensorRef, vivarium::RpcError> shm_alloc_matrix(
        const vivarium::RequestContext& ctx,
        int64_t rows,
        int64_t cols,
        float fill_value) override {
        auto tensor = ctx.alloc_tensor<float>("f32", {rows, cols});
        for (float& v : tensor.span()) v = fill_value;
        return tensor.descriptor();
    }

    /// @brief Allocates a client read-only `rows x cols` `f32` shared tensor filled with `fill_value`.
    /// @param[in] ctx Per-request execution context owning the allocation session.
    /// @param[in] rows Matrix row count.
    /// @param[in] cols Matrix column count.
    /// @param[in] fill_value Constant fill value.
    /// @return Wire `vivarium::TensorRef` descriptor marked `readOnly`.
    vivarium::Expected<vivarium::TensorRef, vivarium::RpcError> shm_alloc_readonly_matrix(
        const vivarium::RequestContext& ctx,
        int64_t rows,
        int64_t cols,
        float fill_value) override {
        auto tensor = ctx.alloc_tensor<float>("f32", {rows, cols}, true);
        for (float& v : tensor.span()) v = fill_value;
        return tensor.descriptor();
    }

    /// @brief Pins `tensor`'s lease, validates `offset_bytes`/`byte_length`, and returns the `double` sum of its `float` elements.
    /// @param[in] ctx Per-request execution context used to pin the lease.
    /// @param[in] tensor Wire descriptor referencing the shared `f32` tensor.
    /// @return Element sum or `kErrSharedMemory` if the descriptor exceeds lease bounds.
    vivarium::Expected<double, vivarium::RpcError> shm_sum_tensor(
        const vivarium::RequestContext& ctx,
        const vivarium::TensorRef& tensor) override {
        auto blob = ctx.pin_lease(tensor.blob.lease_id);
        auto bytes = blob.cspan();
        if (tensor.blob.offset_bytes < 0 || tensor.blob.byte_length < 0 ||
            static_cast<size_t>(tensor.blob.byte_length) > bytes.size() ||
            static_cast<size_t>(tensor.blob.offset_bytes) > bytes.size() - static_cast<size_t>(tensor.blob.byte_length) ||
            (static_cast<size_t>(tensor.blob.byte_length) % sizeof(float)) != 0) {
            return vivarium::Expected<double, vivarium::RpcError>::err(
                vivarium::RpcError::make(vivarium::kErrSharedMemory, "tensor ref exceeds pinned lease bounds"));
        }
        const std::byte* start = bytes.data() + static_cast<size_t>(tensor.blob.offset_bytes);
        size_t count = static_cast<size_t>(tensor.blob.byte_length) / sizeof(float);
        double sum = 0.0;
        for (size_t i = 0; i < count; ++i) {
            // Use std::memcpy to avoid strict-aliasing and alignment UB over raw byte storage.
            float v = 0.0f;
            std::memcpy(&v, start + i * sizeof(float), sizeof(float));
            sum += static_cast<double>(v);
        }
        return sum;
    }

    /// @brief Allocates a session-owned shared-memory blob containing UTF-8 `text`.
    /// @param[in] ctx Per-request execution context owning the allocation session.
    /// @param[in] text UTF-8 bytes copied into the shared blob.
    /// @return Wire `vivarium::BlobRef` descriptor.
    vivarium::Expected<vivarium::BlobRef, vivarium::RpcError> shm_alloc_text_blob(
        const vivarium::RequestContext& ctx,
        const std::string& text) override {
        auto blob = ctx.alloc_blob(text.size());
        if (!text.empty()) {
            std::memcpy(blob.span().data(), text.data(), text.size());
        }
        return *blob.descriptor();
    }

    /// @brief Allocates a host-owned shared-memory blob (`owner_session_id = 0`) containing UTF-8 `text`.
    /// @param[in] ctx Per-request execution context providing the host handle.
    /// @param[in] text UTF-8 bytes copied into the shared blob.
    /// @return Wire `vivarium::BlobRef` descriptor with host lifetime.
    vivarium::Expected<vivarium::BlobRef, vivarium::RpcError> shm_alloc_host_owned_blob(
        const vivarium::RequestContext& ctx,
        const std::string& text) override {
        // owner_session_id=0 prevents automatic reclamation when the calling session closes.
        auto blob = ctx.host->alloc_blob(text.size(), false, 0);
        if (!text.empty()) {
            std::memcpy(blob.span().data(), text.data(), text.size());
        }
        return *blob.descriptor();
    }

    /// @brief Pins `blob`'s lease, validates `offset_bytes`/`byte_length`, and reads back its UTF-8 text payload.
    /// @param[in] ctx Per-request execution context used to pin the lease.
    /// @param[in] blob Wire descriptor referencing the shared blob.
    /// @return UTF-8 string contents or `kErrSharedMemory` if out of bounds.
    vivarium::Expected<std::string, vivarium::RpcError> shm_read_text_blob(
        const vivarium::RequestContext& ctx,
        const vivarium::BlobRef& blob) override {
        auto pinned = ctx.pin_lease(blob.lease_id);
        auto bytes = pinned.cspan();
        if (blob.offset_bytes < 0 || blob.byte_length < 0 ||
            static_cast<size_t>(blob.byte_length) > bytes.size() ||
            static_cast<size_t>(blob.offset_bytes) > bytes.size() - static_cast<size_t>(blob.byte_length)) {
            return vivarium::Expected<std::string, vivarium::RpcError>::err(
                vivarium::RpcError::make(vivarium::kErrSharedMemory, "blob ref exceeds pinned lease bounds"));
        }
        return std::string(
            reinterpret_cast<const char*>(bytes.data() + static_cast<size_t>(blob.offset_bytes)),
            static_cast<size_t>(blob.byte_length));
    }

private:
    /// @brief Borrowed reference to the shared scene state.
    SceneState& st_;
};

}  // namespace

/// @brief Supports `--emit-sdk <dir>` generation or runs the E2E C++20 host until stdin receives a line or EOF.
/// @param[in] argc Argument count.
/// @param[in] argv Argument vector.
/// @retval 0 Normal exit after SDK export or graceful shutdown.
/// @retval 2 Built-in JSON parser / 64-bit precision self-check failed.
int main(int argc, char** argv) {
    if (argc >= 3 && std::string(argv[1]) == "--emit-sdk") {
        e2e_app::export_python_sdk(argv[2]);
        return 0;
    }

    // Self-check strict JSON parser and exact 64-bit integer round-trip before serving traffic.
    {
        auto big_i = vivarium::Json::parse("9007199254740993");
        if (big_i.as_i64() != 9007199254740993LL || big_i.dump() != "9007199254740993") {
            std::cerr << "i64 JSON precision check failed\n";
            return 2;
        }
        auto big_u = vivarium::Json::parse("18446744073709551615");
        if (big_u.as_u64() != 18446744073709551615ULL || big_u.dump() != "18446744073709551615") {
            std::cerr << "u64 JSON precision check failed\n";
            return 2;
        }
        for (const char* bad : {"tru", "fals", "nul", "123 trailing", "-"}) {
            bool threw = false;
            try {
                (void)vivarium::Json::parse(bad);
            } catch (const std::exception&) {
                threw = true;
            }
            if (!threw) {
                std::cerr << "expected JSON parse failure for: " << bad << "\n";
                return 2;
            }
        }
    }

    SceneState state;
    E2eAppImpl handler(state);
    vivarium::HostOptions opts;
    opts.window_title = "E2E C++20 Host";
    // Default serial command thread allows cancellation without needing is_concurrent.

    // Snapshot and restore SceneState across transaction boundaries.
    vivarium::TransactionCallbacks tx;
    tx.on_begin = [&](uint64_t /*tx_id*/, const std::string& /*label*/) {
        std::lock_guard lock(state.mu);
        state.snapshot = std::make_pair(state.next_id, state.entities);
    };
    tx.on_commit = [&](uint64_t /*tx_id*/) {
        std::lock_guard lock(state.mu);
        state.snapshot.reset();
    };
    tx.on_rollback = [&](uint64_t /*tx_id*/) {
        std::lock_guard lock(state.mu);
        if (state.snapshot) {
            state.next_id = state.snapshot->first;
            state.entities = state.snapshot->second;
            state.snapshot.reset();
        }
    };

    vivarium::Host host(
        e2e_app::kSchemaJson,
        [&](const vivarium::RequestContext& ctx, const std::string& method, const vivarium::Json& params) {
            return e2e_app::dispatch_request(handler, ctx, method, params);
        },
        [](const std::string& m) { return e2e_app::is_query(m); },
        std::move(opts),
        std::move(tx));
    host.start();

    // Flush endpoint and auth token as one JSON line so the E2E runner can connect immediately.
    vivarium::Json::Object info;
    info["endpoint"] = vivarium::Json(host.endpoint());
    info["token"] = vivarium::Json(host.auth_token());
    std::cout << vivarium::Json(std::move(info)).dump() << std::endl;

    // Wait for the test harness to send a newline or close stdin before shutting down.
    std::string line;
    (void)std::getline(std::cin, line);
    host.stop();
    return 0;
}
