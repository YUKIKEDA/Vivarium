/// @file main.cpp
/// @brief Sample C++20 host defining the `studio` contract directly via `vivarium/contract.hpp` without a `.viv` schema file.

#include <vivarium/vivarium.hpp>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

/// @brief DTOs and handler implementing the `studio` contract without a `.viv` schema file.
namespace sample_contract {

/// @brief Note entity exposed directly from C++20 without a `.viv` schema file.
struct Note {
    /// @brief Unique integer identifier assigned by the host.
    int32_t id = 0;
    /// @brief UTF-8 note body text.
    std::string text;
};

/// @brief Variant returned when note text validation fails.
struct InvalidText {
    /// @brief Human-readable validation failure reason.
    std::string reason;
};

/// @brief Tagged domain error union matching `studio.StudioError` in `samples/plugins/demo.py`.
using StudioError = std::variant<InvalidText>;

}  // namespace sample_contract

// Specialize Vivarium DTO traits before SampleHandler invokes `StructTraits<Note>::encode`.
VIVARIUM_STRUCT(sample_contract::Note, id, text)
VIVARIUM_STRUCT(sample_contract::InvalidText, reason)
VIVARIUM_UNION(sample_contract::StudioError, sample_contract::InvalidText)

/// @brief Re-opens `sample_contract` after global-scope trait specializations are complete.
namespace sample_contract {

/// @brief In-memory state shared across sample RPC handlers and transaction callbacks.
struct SampleState {
    /// @brief Guards `next_id`, `notes`, and `snapshot` against concurrent query/command access.
    std::mutex mu;
    /// @brief Monotonic identifier counter for newly added notes.
    int32_t next_id = 0;
    /// @brief Current ordered list of notes.
    std::vector<Note> notes;
    /// @brief Pre-transaction `(next_id, notes)` checkpoint used by rollback.
    std::optional<std::pair<int32_t, std::vector<Note>>> snapshot;
};

/// @brief Studio contract handler bound directly to `vivarium::Contract`.
class SampleHandler {
public:
    /// @brief Binds the handler to the caller-owned `SampleState`.
    /// @param[in,out] st Mutable state instance outliving this handler.
    explicit SampleHandler(SampleState& st) : st_(st) {}

    /// @brief Validates and appends a new note, then broadcasts `note.added`.
    /// @param[in] ctx Per-request execution context providing the active host handle.
    /// @param[in] text Non-blank UTF-8 note text.
    /// @return Created `Note` or `InvalidText` if `text` is blank.
    vivarium::Expected<Note, StudioError> note_add(
        const vivarium::RequestContext& ctx,
        const std::string& text) {
        if (text.find_first_not_of(" \t\r\n") == std::string::npos) {
            return vivarium::Expected<Note, StudioError>::err(
                InvalidText{"text must not be empty"});
        }
        Note note;
        {
            std::lock_guard lock(st_.mu);
            note.id = ++st_.next_id;
            note.text = text;
            st_.notes.push_back(note);
        }
        // Publish after unlocking so IPC broadcasting cannot stall concurrent queries.
        ctx.host->publish_event("note.added", vivarium::StructTraits<Note>::encode(note));
        return note;
    }

    /// @brief Returns a copy of all currently stored notes.
    /// @return Copied vector of `Note` values.
    std::vector<Note> note_list() const {
        std::lock_guard lock(st_.mu);
        return st_.notes;
    }

    /// @brief Allocates a session-owned 1D `f32` shared tensor filled with `fill`.
    /// @param[in] ctx Per-request execution context owning the allocation session.
    /// @param[in] count Number of `float` elements to allocate.
    /// @param[in] fill Constant value written to every element.
    /// @return Wire `vivarium::TensorRef` descriptor for the allocated tensor.
    vivarium::TensorRef tensor_alloc_f32(
        const vivarium::RequestContext& ctx,
        int64_t count,
        float fill) const {
        auto tensor = ctx.alloc_tensor<float>("f32", {count});
        for (float& v : tensor.span()) v = fill;
        return tensor.descriptor();
    }

    /// @brief Pins a referenced shared tensor, validates bounds, and returns the `double` sum of its `float` elements.
    /// @param[in] ctx Per-request execution context used to pin the lease.
    /// @param[in] tensor Wire descriptor referencing the shared `f32` tensor.
    /// @return Sum of elements or `kErrSharedMemory` if `offset_bytes`/`byte_length` exceeds the pinned lease.
    vivarium::Expected<double, vivarium::RpcError> tensor_sum_f32(
        const vivarium::RequestContext& ctx,
        const vivarium::TensorRef& tensor) const {
        auto pin = ctx.pin_lease(tensor.blob.lease_id);
        auto bytes = pin.cspan();
        if (tensor.blob.offset_bytes < 0 || tensor.blob.byte_length < 0 ||
            static_cast<size_t>(tensor.blob.byte_length) > bytes.size() ||
            static_cast<size_t>(tensor.blob.offset_bytes) > bytes.size() - static_cast<size_t>(tensor.blob.byte_length) ||
            (static_cast<size_t>(tensor.blob.byte_length) % sizeof(float)) != 0) {
            return vivarium::Expected<double, vivarium::RpcError>::err(
                vivarium::RpcError::make(
                    vivarium::kErrSharedMemory,
                    "tensor ref offset_bytes/byte_length exceeds pinned lease bounds"));
        }
        const std::byte* start = bytes.data() + static_cast<size_t>(tensor.blob.offset_bytes);
        size_t n = static_cast<size_t>(tensor.blob.byte_length) / sizeof(float);
        double sum = 0.0;
        for (size_t i = 0; i < n; ++i) {
            // Read via std::memcpy to avoid strict-aliasing and alignment UB over raw byte spans.
            float v = 0.0f;
            std::memcpy(&v, start + i * sizeof(float), sizeof(float));
            sum += static_cast<double>(v);
        }
        return sum;
    }

private:
    /// @brief Borrowed reference to the shared sample state.
    SampleState& st_;
};

}  // namespace sample_contract

namespace {

/// @brief Resolves the Python interpreter path from `PYTHON`, `vivarium_python_resolve`, or PATH fallback.
/// @return Interpreter executable path string.
std::string resolve_python_exe() {
#ifdef _MSC_VER
    // Use _dupenv_s under MSVC to avoid C4996 deprecation warnings on std::getenv.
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

/// @brief Creates a unique temporary directory path for exporting the generated Python SDK.
/// @return Filesystem path under the OS temporary directory.
std::filesystem::path make_temp_sdk_dir() {
    auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
#ifdef _WIN32
    auto pid = static_cast<long long>(_getpid());
#else
    auto pid = static_cast<long long>(getpid());
#endif
    return std::filesystem::temp_directory_path() /
           ("vivarium_cpp_contract_sdk_" + std::to_string(pid) + "_" + std::to_string(ticks));
}

/// @brief Removes the temporary SDK directory automatically when leaving scope.
struct TempDirGuard {
    /// @brief Target directory removed on destruction.
    std::filesystem::path path;

    /// @brief Destroys the temporary directory while ignoring OS cleanup errors.
    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

}  // namespace

/// @brief Exports the Python SDK from `vivarium::Contract`, runs `plugins/demo.py`, and propagates its exit code.
/// @retval 0 The sample plugin exited cleanly.
/// @retval non-zero The plugin failed, timed out, or was cancelled.
int main() {
    sample_contract::SampleState state;
    sample_contract::SampleHandler handler(state);

    // Declare the entire RPC surface directly in C++20 without any .viv schema file.
    vivarium::Contract<sample_contract::SampleHandler> contract("studio");
    contract.event<sample_contract::Note>("note.added", "Fired when a note is added.")
        .command("note.add", &sample_contract::SampleHandler::note_add, vivarium::arg("text"))
        .query("note.list", &sample_contract::SampleHandler::note_list)
        .command(
            "tensor.alloc_f32",
            &sample_contract::SampleHandler::tensor_alloc_f32,
            vivarium::arg("count"),
            vivarium::arg("fill"))
        .query("tensor.sum_f32", &sample_contract::SampleHandler::tensor_sum_f32, vivarium::arg("tensor"));

    TempDirGuard sdk_guard{make_temp_sdk_dir()};
    std::filesystem::create_directories(sdk_guard.path);
    contract.export_python_sdk(sdk_guard.path);

    vivarium::HostOptions opts;
    opts.window_title = "Vivarium C++20 Contract Sample";

    // Snapshot and restore SampleState across transaction boundaries.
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

    auto host = contract.make_host(handler, std::move(opts), std::move(tx));
    host->start();

#ifdef VIVARIUM_SAMPLES_ROOT
    std::filesystem::path samples_root(VIVARIUM_SAMPLES_ROOT);
#else
    std::filesystem::path samples_root("..");
#endif
    vivarium::ScriptOptions script;
    script.script_path = (samples_root / "plugins" / "demo.py").string();
    script.python_executable = resolve_python_exe();
    script.sdk_directory = sdk_guard.path.string();
    script.timeout_ms = 60000;
    script.on_output = [](bool is_stderr, const std::string& line) {
        if (is_stderr) {
            std::cerr << line << '\n';
        } else {
            std::cout << line << '\n';
        }
    };

    auto res = host->run_script(script);
    std::cout << std::flush;
    // Stop explicitly before stack unwinding destroys state/handler referenced by lambdas.
    host->stop();
    if (res.timed_out || res.cancelled || res.exit_code != 0) {
        std::cerr << "demo.py failed (exit_code=" << res.exit_code
                  << ", timed_out=" << res.timed_out
                  << ", cancelled=" << res.cancelled << ")\n";
        return res.exit_code != 0 ? res.exit_code : 1;
    }
    return 0;
}
