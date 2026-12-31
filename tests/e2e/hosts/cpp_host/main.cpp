/// @file main.cpp
/// @brief End-to-end test host executable defined natively via `vivarium/contract.hpp`.

#include <vivarium/vivarium.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

/// @brief DTOs and handler implementing the canonical `e2e_app` contract in C++20.
namespace e2e_app {

/// @brief Entity classification enum.
enum class EntityKind : int32_t {
    /// @brief Mesh geometry.
    Mesh = 0,
    /// @brief Sensor node.
    Sensor = 1,
};

/// @brief 2D point struct with defaulted Z coordinate.
struct Vec2 {
    /// @brief Horizontal coordinate.
    double x = 0.0;
    /// @brief Vertical coordinate.
    double y = 0.0;
    /// @brief Depth coordinate defaulting to `0.0`.
    double z = 0.0;
};

/// @brief Scene entity DTO.
struct SceneEntity {
    /// @brief Unique entity identifier.
    int32_t id = 0;
    /// @brief Entity display name.
    std::string name;
    /// @brief Entity kind enum value.
    EntityKind kind = EntityKind::Mesh;
    /// @brief Entity position.
    Vec2 pos;
    /// @brief Entity tags defaulting to `[]`.
    std::vector<std::string> tags;
    /// @brief Arbitrary JSON metadata map.
    std::map<std::string, vivarium::Json> meta;
};

/// @brief Variant returned when an entity identifier does not exist.
struct NotFound {
    /// @brief Missing entity ID.
    int32_t id = 0;
};

/// @brief Variant returned when an entity name fails validation.
struct InvalidName {
    /// @brief Validation error message.
    std::string reason;
};

/// @brief Fieldless variant indicating the scene is locked.
struct Locked {};

/// @brief Tagged union domain error matching `e2e_app.SceneError`.
using SceneError = std::variant<NotFound, InvalidName, Locked>;

/// @brief Event payload broadcast on scene changes.
struct EntityCreated {
    /// @brief Newly created entity snapshot.
    SceneEntity entity;
};

/// @brief Binary DTO exercising nested `bytes`, defaults, and `Option<i32> = 42`.
struct BinaryPacket {
    /// @brief Defaulted packet label.
    std::string label;
    /// @brief Raw binary payload.
    std::vector<uint8_t> payload;
    /// @brief Defaulted empty list of binary chunks.
    std::vector<std::vector<uint8_t>> chunks;
    /// @brief Optional binary trailer defaulting to null.
    std::optional<std::vector<uint8_t>> extra;
    /// @brief Optional integer tag defaulting to `42`.
    std::optional<int32_t> tag_num;
};

/// @brief Circular shape variant.
struct Circle {
    /// @brief Circle radius.
    double radius = 0.0;
};

/// @brief Rectangular shape variant with defaulted note.
struct Box {
    /// @brief Box width.
    double w = 0.0;
    /// @brief Box height.
    double h = 0.0;
    /// @brief Defaulted note label.
    std::string note;
};

/// @brief Fieldless empty shape variant.
struct Empty {};

/// @brief Tagged union shape parameter matching `e2e_app.ShapeSpec`.
using ShapeSpec = std::variant<Circle, Box, Empty>;

/// @brief Struct (non-union) domain error exercising 64-bit integer precision.
struct QuotaError {
    /// @brief Configured quota ceiling.
    int64_t limit = 0;
    /// @brief Requested quota amount.
    int64_t requested = 0;
};

}  // namespace e2e_app

// Specialize Vivarium traits at global scope before handlers invoke `StructTraits<...>::encode`.
VIVARIUM_ENUM(e2e_app::EntityKind, Mesh, Sensor)
VIVARIUM_STRUCT_FIELDS(
    e2e_app::Vec2,
    VIVARIUM_FIELD(e2e_app::Vec2, x),
    VIVARIUM_FIELD(e2e_app::Vec2, y),
    VIVARIUM_FIELD_DEFAULT(e2e_app::Vec2, z, 0.0))
VIVARIUM_STRUCT_FIELDS(
    e2e_app::SceneEntity,
    VIVARIUM_FIELD(e2e_app::SceneEntity, id),
    VIVARIUM_FIELD(e2e_app::SceneEntity, name),
    VIVARIUM_FIELD(e2e_app::SceneEntity, kind),
    VIVARIUM_FIELD(e2e_app::SceneEntity, pos),
    VIVARIUM_FIELD_DEFAULT(e2e_app::SceneEntity, tags, std::vector<std::string>{}),
    VIVARIUM_FIELD(e2e_app::SceneEntity, meta))
VIVARIUM_STRUCT(e2e_app::NotFound, id)
VIVARIUM_STRUCT(e2e_app::InvalidName, reason)
VIVARIUM_STRUCT_EMPTY(e2e_app::Locked)
VIVARIUM_UNION(e2e_app::SceneError, e2e_app::NotFound, e2e_app::InvalidName, e2e_app::Locked)
VIVARIUM_STRUCT(e2e_app::EntityCreated, entity)
VIVARIUM_STRUCT_FIELDS(
    e2e_app::BinaryPacket,
    VIVARIUM_FIELD_DEFAULT(e2e_app::BinaryPacket, label, std::string("pkt")),
    VIVARIUM_FIELD(e2e_app::BinaryPacket, payload),
    VIVARIUM_FIELD_DEFAULT(e2e_app::BinaryPacket, chunks, std::vector<std::vector<uint8_t>>{}),
    VIVARIUM_FIELD_DEFAULT(e2e_app::BinaryPacket, extra, std::nullopt),
    VIVARIUM_FIELD_DEFAULT(e2e_app::BinaryPacket, tag_num, 42))
VIVARIUM_STRUCT(e2e_app::Circle, radius)
VIVARIUM_STRUCT_FIELDS(
    e2e_app::Box,
    VIVARIUM_FIELD(e2e_app::Box, w),
    VIVARIUM_FIELD(e2e_app::Box, h),
    VIVARIUM_FIELD_DEFAULT(e2e_app::Box, note, std::string("box")))
VIVARIUM_STRUCT_EMPTY(e2e_app::Empty)
VIVARIUM_UNION(e2e_app::ShapeSpec, e2e_app::Circle, e2e_app::Box, e2e_app::Empty)
VIVARIUM_STRUCT(e2e_app::QuotaError, limit, requested)

/// @brief Re-opens `e2e_app` for state and handler definitions after trait registration.
namespace e2e_app {

/// @brief In-memory scene state shared across RPC handlers and transaction callbacks.
struct SceneState {
    /// @brief Guards `next_id`, `entities`, and `snapshot` across concurrent requests.
    std::mutex mu;
    /// @brief Monotonic identifier counter for newly created entities.
    int32_t next_id = 0;
    /// @brief Current list of scene entities.
    std::vector<SceneEntity> entities;
    /// @brief Pre-transaction `(next_id, entities)` checkpoint restored on rollback.
    std::optional<std::pair<int32_t, std::vector<SceneEntity>>> snapshot;
};

/// @brief E2E handler bound directly to `vivarium::Contract`.
class E2eAppImpl {
public:
    /// @brief Binds the handler to the caller-owned `SceneState`.
    /// @param[in,out] st Mutable state instance outliving this handler.
    explicit E2eAppImpl(SceneState& st) : st_(st) {}

    /// @brief Validates and creates a scene entity, then publishes `scene.entity_created`.
    /// @param[in] ctx Per-request execution context providing the host handle.
    /// @param[in] name Non-blank entity name.
    /// @param[in] x Initial X coordinate.
    /// @param[in] y Initial Y coordinate.
    /// @param[in] kind Entity classification enum value.
    /// @param[in] from Origin label recorded under `entity.meta["from"]`.
    /// @return Created entity or `InvalidName`.
    vivarium::Expected<SceneEntity, SceneError> scene_create_entity(
        const vivarium::RequestContext& ctx,
        const std::string& name,
        double x,
        double y,
        EntityKind kind,
        const std::string& from) {
        if (name.find_first_not_of(" \t\r\n") == std::string::npos) {
            return vivarium::Expected<SceneEntity, SceneError>::err(
                InvalidName{"name must not be empty"});
        }
        SceneEntity entity;
        {
            std::lock_guard lock(st_.mu);
            st_.next_id += 1;
            entity.id = st_.next_id;
            entity.name = name;
            entity.kind = kind;
            entity.pos = Vec2{x, y, 0.0};
            entity.tags = {"created"};
            entity.meta["from"] = vivarium::Json(from);
            st_.entities.push_back(entity);
        }
        // Broadcast outside the state lock so event delivery cannot block queries.
        ctx.host->publish_event(
            "scene.entity_created",
            vivarium::StructTraits<EntityCreated>::encode(EntityCreated{entity}));
        return entity;
    }

    /// @brief Translates the entity matching `id` by `(dx, dy)`.
    /// @param[in] id Target entity identifier.
    /// @param[in] dx X displacement.
    /// @param[in] dy Y displacement.
    /// @return Updated entity or `NotFound`.
    vivarium::Expected<SceneEntity, SceneError> scene_move_entity(
        int32_t id,
        double dx,
        double dy) {
        std::lock_guard lock(st_.mu);
        for (auto& e : st_.entities) {
            if (e.id == id) {
                e.pos.x += dx;
                e.pos.y += dy;
                return e;
            }
        }
        return vivarium::Expected<SceneEntity, SceneError>::err(NotFound{id});
    }

    /// @brief Returns a snapshot copy of all current scene entities.
    /// @return Copied vector of entities.
    std::vector<SceneEntity> scene_list_entities() const {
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
        int32_t step_ms) const {
        int32_t total = std::max(steps, 1);
        for (int32_t i = 0; i < total; ++i) {
            if (ctx.is_cancelled()) {
                return vivarium::Expected<int32_t, vivarium::RpcError>::err(
                    vivarium::RpcError::cancelled());
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(std::max(step_ms, 1)));
            ctx.report_progress(
                static_cast<double>(i + 1) / static_cast<double>(total),
                "step " + std::to_string(i + 1));
        }
        return total;
    }

    /// @brief Echoes raw binary bytes verbatim to test Base64 round-trip encoding.
    /// @param[in] data Input byte payload.
    /// @return Exact copy of `data`.
    std::vector<uint8_t> scene_echo_bytes(const std::vector<uint8_t>& data) const {
        return data;
    }

    /// @brief Echoes `packet` with a suffix identifying the active `shape` variant.
    /// @param[in] packet Input binary packet struct.
    /// @param[in] shape Discriminated union variant appended to `packet.label`.
    /// @return Modified `BinaryPacket`.
    BinaryPacket scene_echo_packet(const BinaryPacket& packet, const ShapeSpec& shape) const {
        BinaryPacket out = packet;
        std::string tag = std::visit([](const auto& s) -> std::string {
            using T = std::decay_t<decltype(s)>;
            if constexpr (std::is_same_v<T, Circle>) return "circle";
            else if constexpr (std::is_same_v<T, Box>) return "box:" + s.note;
            else return "empty";
        }, shape);
        out.label = packet.label + ":" + tag;
        return out;
    }

    /// @brief Checks `requested` against a 64-bit limit above `2^53` to verify JSON integer precision.
    /// @param[in] requested Requested 64-bit quota value.
    /// @param[in] tags Tag list whose length is added when within quota.
    /// @return `requested + tags.size()`, or `QuotaError` when exceeding `kLimit`.
    vivarium::Expected<int64_t, QuotaError> scene_check_quota(
        int64_t requested,
        const std::vector<std::string>& tags) const {
        // Exceeds IEEE-754 double's exact integer range (2^53) to catch precision loss.
        constexpr int64_t kLimit = 9007199254740993LL;
        if (requested > kLimit) {
            return vivarium::Expected<int64_t, QuotaError>::err(QuotaError{kLimit, requested});
        }
        return requested + static_cast<int64_t>(tags.size());
    }

    /// @brief Allocates a writable `rows x cols` `f32` shared tensor filled with `fill_value`.
    /// @param[in] ctx Per-request execution context owning the allocation session.
    /// @param[in] rows Matrix row count.
    /// @param[in] cols Matrix column count.
    /// @param[in] fill_value Constant fill value.
    /// @return Wire `vivarium::TensorRef` descriptor.
    vivarium::TensorRef shm_alloc_matrix(
        const vivarium::RequestContext& ctx,
        int64_t rows,
        int64_t cols,
        float fill_value) const {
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
    vivarium::TensorRef shm_alloc_readonly_matrix(
        const vivarium::RequestContext& ctx,
        int64_t rows,
        int64_t cols,
        float fill_value) const {
        auto tensor = ctx.alloc_tensor<float>("f32", {rows, cols}, true);
        for (float& v : tensor.span()) v = fill_value;
        return tensor.descriptor();
    }

    /// @brief Pins `tensor`'s lease, validates bounds, and returns the `double` sum of its `float` elements.
    /// @param[in] ctx Per-request execution context used to pin the lease.
    /// @param[in] tensor Wire descriptor referencing the shared `f32` tensor.
    /// @return Element sum or `kErrSharedMemory` if the descriptor exceeds lease bounds.
    vivarium::Expected<double, vivarium::RpcError> shm_sum_tensor(
        const vivarium::RequestContext& ctx,
        const vivarium::TensorRef& tensor) const {
        if (tensor.dtype != "f32" || tensor.shape.size() != tensor.byte_strides.size()) {
            return vivarium::Expected<double, vivarium::RpcError>::err(
                vivarium::RpcError::make(vivarium::kErrSharedMemory, "expected contiguous f32 tensor"));
        }
        int64_t expected_stride = static_cast<int64_t>(sizeof(float));
        int64_t expected_count = 1;
        for (size_t i = tensor.shape.size(); i-- > 0;) {
            int64_t dim = tensor.shape[i];
            if (dim < 0 || (dim > 1 && tensor.byte_strides[i] != expected_stride)) {
                return vivarium::Expected<double, vivarium::RpcError>::err(
                    vivarium::RpcError::make(vivarium::kErrSharedMemory, "expected contiguous f32 tensor layout"));
            }
            if (dim == 0) {
                expected_count = 0;
                break;
            }
            if (expected_count > (std::numeric_limits<int64_t>::max)() / dim ||
                expected_stride > (std::numeric_limits<int64_t>::max)() / dim) {
                return vivarium::Expected<double, vivarium::RpcError>::err(
                    vivarium::RpcError::make(vivarium::kErrSharedMemory, "tensor shape overflow"));
            }
            expected_count *= dim;
            expected_stride *= dim;
        }
        if (tensor.blob.byte_length != expected_count * static_cast<int64_t>(sizeof(float))) {
            return vivarium::Expected<double, vivarium::RpcError>::err(
                vivarium::RpcError::make(vivarium::kErrSharedMemory, "tensor byte_length does not match shape"));
        }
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
    vivarium::BlobRef shm_alloc_text_blob(
        const vivarium::RequestContext& ctx,
        const std::string& text) const {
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
    vivarium::BlobRef shm_alloc_host_owned_blob(
        const vivarium::RequestContext& ctx,
        const std::string& text) const {
        // owner_session_id=0 prevents automatic reclamation when the calling session closes.
        auto blob = ctx.host->alloc_blob(text.size(), false, 0);
        if (!text.empty()) {
            std::memcpy(blob.span().data(), text.data(), text.size());
        }
        return *blob.descriptor();
    }

    /// @brief Pins `blob`'s lease, validates bounds, and reads back its UTF-8 text payload.
    /// @param[in] ctx Per-request execution context used to pin the lease.
    /// @param[in] blob Wire descriptor referencing the shared blob.
    /// @return UTF-8 string contents or `kErrSharedMemory` if out of bounds.
    vivarium::Expected<std::string, vivarium::RpcError> shm_read_text_blob(
        const vivarium::RequestContext& ctx,
        const vivarium::BlobRef& blob) const {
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

}  // namespace e2e_app

/// @brief Supports `--emit-sdk <dir>` generation or runs the E2E C++20 host until stdin receives a line or EOF.
/// @param[in] argc Argument count.
/// @param[in] argv Argument vector.
/// @retval 0 Normal exit after SDK export or graceful shutdown.
/// @retval 2 Built-in JSON parser / 64-bit precision self-check failed.
int main(int argc, char** argv) {
    vivarium::Contract<e2e_app::E2eAppImpl> contract("e2e_app");
    contract.event<e2e_app::EntityCreated>("scene.entity_created", "Fired when an entity is created.")
        .command("scene.create_entity", &e2e_app::E2eAppImpl::scene_create_entity,
            vivarium::arg("name"),
            vivarium::arg("x"),
            vivarium::arg("y"),
            vivarium::arg("kind", e2e_app::EntityKind::Mesh),
            vivarium::arg("from", std::string("default")))
        .command("scene.move_entity", &e2e_app::E2eAppImpl::scene_move_entity,
            vivarium::arg("id"), vivarium::arg("dx"), vivarium::arg("dy"))
        .query("scene.list_entities", &e2e_app::E2eAppImpl::scene_list_entities)
        .command("scene.slow_task", &e2e_app::E2eAppImpl::scene_slow_task,
            vivarium::arg("steps"), vivarium::arg("step_ms"))
        .query("scene.echo_bytes", &e2e_app::E2eAppImpl::scene_echo_bytes, vivarium::arg("data"))
        .query("scene.echo_packet", &e2e_app::E2eAppImpl::scene_echo_packet,
            vivarium::arg("packet"), vivarium::arg("shape"))
        .query("scene.check_quota", &e2e_app::E2eAppImpl::scene_check_quota,
            vivarium::arg("requested"), vivarium::arg("tags", std::vector<std::string>{}))
        .command("shm.alloc_matrix", &e2e_app::E2eAppImpl::shm_alloc_matrix,
            vivarium::arg("rows"), vivarium::arg("cols"), vivarium::arg("fill_value"))
        .command("shm.alloc_readonly_matrix", &e2e_app::E2eAppImpl::shm_alloc_readonly_matrix,
            vivarium::arg("rows"), vivarium::arg("cols"), vivarium::arg("fill_value"))
        .query("shm.sum_tensor", &e2e_app::E2eAppImpl::shm_sum_tensor, vivarium::arg("tensor"))
        .command("shm.alloc_text_blob", &e2e_app::E2eAppImpl::shm_alloc_text_blob, vivarium::arg("text"))
        .command("shm.alloc_host_owned_blob", &e2e_app::E2eAppImpl::shm_alloc_host_owned_blob, vivarium::arg("text"))
        .query("shm.read_text_blob", &e2e_app::E2eAppImpl::shm_read_text_blob, vivarium::arg("blob"));

    if (argc >= 3 && std::string(argv[1]) == "--emit-sdk") {
        contract.export_python_sdk(argv[2]);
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

    e2e_app::SceneState state;
    e2e_app::E2eAppImpl handler(state);
    vivarium::HostOptions opts;
    opts.window_title = "E2E C++20 Host";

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

    auto host = contract.make_host(handler, std::move(opts), std::move(tx));
    host->start();

    // Flush endpoint and auth token as one JSON line so the E2E runner can connect immediately.
    vivarium::Json::Object info;
    info["endpoint"] = vivarium::Json(host->endpoint());
    info["token"] = vivarium::Json(host->auth_token());
    std::cout << vivarium::Json(std::move(info)).dump() << std::endl;

    // Wait for the test harness to send a newline or close stdin before shutting down.
    std::string line;
    (void)std::getline(std::cin, line);
    host->stop();
    return 0;
}
