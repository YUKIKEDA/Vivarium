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

struct SceneState {
    std::mutex mu;
    int32_t next_id = 0;
    std::vector<e2e_app::SceneEntity> entities;
    std::optional<std::pair<int32_t, std::vector<e2e_app::SceneEntity>>> snapshot;
};

class E2eAppImpl final : public e2e_app::E2eAppHandler {
public:
    explicit E2eAppImpl(SceneState& st) : st_(st) {}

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
        e2e_app::EntityCreated ev{entity};
        ctx.host->publish_event(e2e_app::events::kSceneEntityCreated, ev.to_json());
        return entity;
    }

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

    vivarium::Expected<std::vector<e2e_app::SceneEntity>, vivarium::RpcError> scene_list_entities(
        const vivarium::RequestContext& /*ctx*/) override {
        std::lock_guard lock(st_.mu);
        return st_.entities;
    }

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

    vivarium::Expected<std::string, vivarium::RpcError> scene_echo_bytes(
        const vivarium::RequestContext& /*ctx*/,
        const std::string& data) override {
        return data;
    }

    vivarium::Expected<vivarium::TensorRef, vivarium::RpcError> shm_alloc_matrix(
        const vivarium::RequestContext& ctx,
        int64_t rows,
        int64_t cols,
        float fill_value) override {
        auto tensor = ctx.alloc_tensor<float>("f32", {rows, cols});
        for (float& v : tensor.span()) v = fill_value;
        return tensor.descriptor();
    }

    vivarium::Expected<double, vivarium::RpcError> shm_sum_tensor(
        const vivarium::RequestContext& ctx,
        const vivarium::TensorRef& tensor) override {
        auto blob = ctx.pin_lease(tensor.blob.lease_id);
        auto bytes = blob.cspan();
        size_t count = bytes.size() / sizeof(float);
        double sum = 0.0;
        for (size_t i = 0; i < count; ++i) {
            float v = 0.0f;
            std::memcpy(&v, bytes.data() + i * sizeof(float), sizeof(float));
            sum += static_cast<double>(v);
        }
        return sum;
    }

    vivarium::Expected<vivarium::BlobRef, vivarium::RpcError> shm_alloc_text_blob(
        const vivarium::RequestContext& ctx,
        const std::string& text) override {
        auto blob = ctx.alloc_blob(text.size());
        if (!text.empty()) {
            std::memcpy(blob.span().data(), text.data(), text.size());
        }
        return *blob.descriptor();
    }

    vivarium::Expected<std::string, vivarium::RpcError> shm_read_text_blob(
        const vivarium::RequestContext& ctx,
        const vivarium::BlobRef& blob) override {
        auto pinned = ctx.pin_lease(blob.lease_id);
        auto bytes = pinned.cspan();
        return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }

private:
    SceneState& st_;
};

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && std::string(argv[1]) == "--emit-sdk") {
        e2e_app::export_python_sdk(argv[2]);
        return 0;
    }

    SceneState state;
    E2eAppImpl handler(state);
    vivarium::HostOptions opts;
    opts.window_title = "E2E C++20 Host";
    opts.is_concurrent = [](const std::string& m) { return m == "scene.slow_task"; };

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

    vivarium::Json::Object info;
    info["endpoint"] = vivarium::Json(host.endpoint());
    info["token"] = vivarium::Json(host.auth_token());
    std::cout << vivarium::Json(std::move(info)).dump() << std::endl;

    std::string line;
    (void)std::getline(std::cin, line);
    host.stop();
    return 0;
}
