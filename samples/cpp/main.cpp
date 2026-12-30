#include "vivarium_contract.hpp"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace {

struct SampleState {
    std::mutex mu;
    int32_t next_id = 0;
    std::vector<studio::Note> notes;
    std::optional<std::pair<int32_t, std::vector<studio::Note>>> snapshot;
};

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

    vivarium::Expected<std::vector<studio::Note>, vivarium::RpcError> note_list(
        const vivarium::RequestContext& /*ctx*/) override {
        std::lock_guard lock(st_.mu);
        return st_.notes;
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

std::string resolve_python_exe() {
#ifdef _MSC_VER
    char* env_val = nullptr;
    size_t env_len = 0;
    if (_dupenv_s(&env_val, &env_len, "PYTHON") == 0 && env_val != nullptr) {
        std::string py(env_val);
        std::free(env_val);
        if (!py.empty()) return py;
    }
#else
    if (const char* env_py = std::getenv("PYTHON"); env_py && *env_py) {
        return std::string(env_py);
    }
#endif
    char* resolved = nullptr;
    int32_t source = 0;
    if (vivarium_python_resolve(nullptr, nullptr, &resolved, &source) == VIVARIUM_OK && resolved) {
        return vivarium::take_c_string(resolved);
    }
    return "python";
}

}  // namespace

int main() {
    SampleState state;
    SampleHandler handler(state);
    vivarium::HostOptions opts;
    opts.window_title = "Vivarium C++20 Sample";

    vivarium::TransactionCallbacks tx;
    tx.on_begin = [&](uint64_t /*tx_id*/, const std::string& /*label*/) {
        std::lock_guard lock(state.mu);
        state.snapshot = std::make_pair(state.next_id, state.notes);
    };
    tx.on_commit = [&](uint64_t /*tx_id*/) {
        std::lock_guard lock(state.mu);
        state.snapshot.reset();
    };
    tx.on_rollback = [&](uint64_t /*tx_id*/) {
        std::lock_guard lock(state.mu);
        if (state.snapshot) {
            state.next_id = state.snapshot->first;
            state.notes = state.snapshot->second;
            state.snapshot.reset();
        }
    };

    vivarium::Host host(
        studio::kSchemaJson,
        [&](const vivarium::RequestContext& ctx, const std::string& method, const vivarium::Json& params) {
            return studio::dispatch_request(handler, ctx, method, params);
        },
        [](const std::string& m) { return studio::is_query(m); },
        std::move(opts),
        std::move(tx));
    host.start();

#ifdef VIVARIUM_SAMPLES_ROOT
    std::filesystem::path samples_root(VIVARIUM_SAMPLES_ROOT);
#else
    std::filesystem::path samples_root("..");
#endif
    vivarium::ScriptOptions script;
    script.script_path = (samples_root / "plugins" / "demo.py").string();
    script.python_executable = resolve_python_exe();
    script.sdk_directory = (samples_root / "generated" / "python").string();
    script.timeout_ms = 60000;
    script.on_output = [](bool is_stderr, const std::string& line) {
        if (is_stderr) {
            std::cerr << line << '\n';
        } else {
            std::cout << line << '\n';
        }
    };

    auto res = host.run_script(script);
    std::cout << std::flush;
    host.stop();
    if (res.timed_out || res.cancelled || res.exit_code != 0) {
        std::cerr << "demo.py failed (exit_code=" << res.exit_code
                  << ", timed_out=" << res.timed_out
                  << ", cancelled=" << res.cancelled << ")\n";
        return res.exit_code != 0 ? res.exit_code : 1;
    }
    return 0;
}
