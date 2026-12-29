/// @file c_api_unit_tests.cpp
/// @brief Standalone shared-library consumer tests exercising `vivarium_core` purely through `c_api.h`.
/// @details Links ONLY against `vivarium_core` (never static `vivarium_cpp`) to verify DLL import/export
/// visibility, zero duplicated static state, callback synchronization, error data propagation,
/// quota reclamation on direct lease disposal, stream handshake timeout aborting, and zero-Python SDK emission.

#include "vivarium/c_api.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace
{

    /// @brief Verifies @p condition and terminates with diagnostic context on failure.
    /// @param[in] condition Predicate expected to be true.
    /// @param[in] message Failure diagnostic message printed to stderr.
    void require(bool condition, std::string_view message)
    {
        if (!condition)
        {
            std::cerr << "C API TEST FAILED: " << message << "\n";
            std::exit(1);
        }
    }

    /// @brief Tests cancellation unregister blocking while a callback is actively executing and self-unregistration.
    void test_cancellation_unregister_barrier()
    {
        for (int iter = 0; iter < 50; ++iter)
        {
            vivarium_cancel_source_t* src = nullptr;
            require(vivarium_cancel_source_create(&src) == VIVARIUM_C_OK, "barrier cancel source create");
            const vivarium_cancel_token_t* tok = vivarium_cancel_source_token(src);

            struct BarrierState
            {
                std::mutex m;
                std::condition_variable cv;
                bool entered = false;
                std::atomic<bool> finished{false};
                std::atomic<bool> freed{false};
            } st;

            uint64_t reg_id = 0;
            auto cb = [](void* ud)
            {
                auto* s = static_cast<BarrierState*>(ud);
                {
                    std::scoped_lock lock(s->m);
                    s->entered = true;
                }
                s->cv.notify_all();
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                require(!s->freed.load(std::memory_order_acquire), "unregister returned before callback completed");
                s->finished.store(true, std::memory_order_release);
            };
            require(vivarium_cancel_token_register(tok, cb, &st, &reg_id) == VIVARIUM_C_OK, "barrier register");

            std::thread canceller([src] { vivarium_cancel_source_cancel(src); });
            {
                std::unique_lock<std::mutex> lock(st.m);
                st.cv.wait(lock, [&] { return st.entered; });
            }
            vivarium_cancel_token_unregister(tok, reg_id);
            st.freed.store(true, std::memory_order_release);
            require(st.finished.load(std::memory_order_acquire), "callback finished before unregister returned");
            canceller.join();
            vivarium_cancel_source_destroy(src);
        }

        // Self-unregister from inside the callback must not deadlock.
        vivarium_cancel_source_t* self_src = nullptr;
        require(vivarium_cancel_source_create(&self_src) == VIVARIUM_C_OK, "self cancel source create");
        const vivarium_cancel_token_t* self_tok = vivarium_cancel_source_token(self_src);

        struct SelfState
        {
            const vivarium_cancel_token_t* tok = nullptr;
            uint64_t reg_id = 0;
            bool called = false;
        } self_st{self_tok, 0, false};

        auto self_cb = [](void* ud)
        {
            auto* s = static_cast<SelfState*>(ud);
            s->called = true;
            vivarium_cancel_token_unregister(s->tok, s->reg_id);
        };
        require(
            vivarium_cancel_token_register(self_tok, self_cb, &self_st, &self_st.reg_id) == VIVARIUM_C_OK,
            "self cancel register"
        );
        vivarium_cancel_source_cancel(self_src);
        require(self_st.called, "self cancel callback executed");
        vivarium_cancel_source_destroy(self_src);
    }

    /// @brief Exercises shared-memory lease quota reclamation on direct disposal, lookup handles, and pinning.
    /// @param[in] tmp Temporary directory path for backing shared-memory files.
    void test_shared_memory_c_api(const std::filesystem::path& tmp)
    {
        const std::string tmp_str = tmp.string();
        vivarium_shm_arena_t* arena = nullptr;
        require(
            vivarium_shm_arena_create(tmp_str.c_str(), nullptr, 0, 64, 64, nullptr, nullptr, &arena) == VIVARIUM_C_OK,
            "c_api shm arena create"
        );
        const int32_t shape[2] = {2, 2};
        vivarium_shm_lease_t* lease = nullptr;
        require(
            vivarium_shm_arena_allocate(arena, "f64", shape, 2, 0, "sess-capi", &lease) == VIVARIUM_C_OK,
            "c_api shm allocate"
        );

        vivarium_shm_lease_info_t info{};
        require(vivarium_shm_lease_get_info(lease, &info) == VIVARIUM_C_OK, "c_api shm get info");
        require(info.byte_length == 32 && info.shape_rank == 2 && info.shape[0] == 2, "c_api shm info fields");
        require(std::string(info.owner_session_id) == "sess-capi", "c_api shm owner session id");
        const std::string lease_id = info.lease_id;
        vivarium_shm_lease_info_free(&info);

        // Destroying a temporary lookup handle must not dispose the lease owned by the arena.
        vivarium_shm_lease_t* looked_up = nullptr;
        require(
            vivarium_shm_arena_try_get_lease(arena, lease_id.c_str(), &looked_up) == VIVARIUM_C_OK
                && looked_up != nullptr,
            "c_api shm try_get_lease"
        );
        vivarium_shm_lease_destroy_handle(looked_up);
        require(vivarium_shm_lease_is_disposed(lease) == 0, "c_api destroy_handle preserves active lease");

        vivarium_shm_pin_t* pin = nullptr;
        void* pin_ptr = nullptr;
        size_t pin_bytes = 0;
        require(vivarium_shm_lease_pin(lease, &pin, &pin_ptr, &pin_bytes) == VIVARIUM_C_OK, "c_api shm pin");
        require(pin_ptr != nullptr && pin_bytes == 32, "c_api shm pin values");
        static_cast<double*>(pin_ptr)[0] = 42.5;

        // Direct lease disposal must immediately remove the lease from the arena and credit back its quota.
        vivarium_shm_lease_dispose(lease);
        size_t active_count = 99;
        size_t total_bytes = 99;
        require(vivarium_shm_arena_active_lease_count(arena, &active_count) == VIVARIUM_C_OK, "active count");
        require(vivarium_shm_arena_total_allocated_bytes(arena, &total_bytes) == VIVARIUM_C_OK, "total bytes");
        require(active_count == 0 && total_bytes == 0, "direct lease dispose reclaims arena count and quota");
        require(vivarium_shm_lease_is_disposed(lease) == 1, "c_api lease disposed after direct dispose");
        require(static_cast<double*>(pin_ptr)[0] == 42.5, "c_api pinned data survives direct dispose");
        vivarium_shm_pin_destroy(pin);

        void* after_ptr = nullptr;
        require(
            vivarium_shm_lease_get_base_ptr(lease, &after_ptr) == VIVARIUM_C_ERR_OBJECT_DISPOSED,
            "c_api disposed lease returns OBJECT_DISPOSED"
        );
        vivarium_shm_lease_destroy_handle(lease);

        // Allocate the full 64-byte quota again to prove nothing leaked.
        const int32_t full_shape[1] = {8};
        vivarium_shm_lease_t* full_lease = nullptr;
        require(
            vivarium_shm_arena_allocate(arena, "f64", full_shape, 1, 0, "sess-capi", &full_lease) == VIVARIUM_C_OK,
            "full quota reallocation succeeds after direct dispose"
        );
        vivarium_shm_lease_destroy_handle(full_lease);
        vivarium_shm_arena_destroy(arena);
    }

    /// @brief Exercises dynamic C ABI host dispatch, raw high-precision decimals, tx error.data, and handshake timeout.
    /// @param[in] tmp Temporary directory path for backing shared-memory files.
    void test_host_c_api(const std::filesystem::path& tmp)
    {
        const std::string tmp_str = tmp.string();

        struct CAbiHostState
        {
            std::atomic<int> dispatch_count{0};
            std::atomic<int> tx_begun{0};
            std::atomic<int> tx_committed{0};
            std::atomic<int> tx_disposed{0};
            std::atomic<bool> fail_tx_commit{false};
        } state;

        vivarium_host_config_t cfg{};
        cfg.package_name = "cabi_probe";
        cfg.env_prefix = "CABI_PROBE";
        cfg.app_folder_name = "cabi_probe";
        cfg.schema_json = R"({"schemaVersion":"1.0","packageName":"cabi_probe","envPrefix":"CABI_PROBE",)"
                          R"("appFolderName":"cabi_probe","enums":[],"dtos":[],"methods":[],"events":[]})";
        cfg.enable_session_discovery = 0;
        cfg.shared_memory_directory = tmp_str.c_str();
        cfg.max_frame_bytes = static_cast<size_t>(1024) * 1024u;
        cfg.max_pending_requests_per_session = 16;
        cfg.interactive_transaction_timeout_ms = std::numeric_limits<int64_t>::max() / 2;
        cfg.max_concurrent_sessions = 4;
        cfg.max_shared_memory_bytes_per_session = static_cast<size_t>(1024) * 1024u;
        cfg.max_total_shared_memory_bytes = static_cast<size_t>(2) * 1024u * 1024u;
        cfg.handshake_timeout_ms = 80;

        vivarium_host_callbacks_t cbs{};
        cbs.user_data = &state;
        cbs.on_is_query = [](void*, const char* method) -> int32_t
        {
            return std::string_view(method) == "probe.echo" ? 1 : 0;
        };
        cbs.on_dispatch_async = [](void* ud, const char* sid, const char* method, const uint8_t* params,
                                    size_t params_len, const vivarium_cancel_token_t*,
                                    vivarium_dispatch_complete_fn complete, void* complete_ctx)
        {
            auto* st = static_cast<CAbiHostState*>(ud);
            st->dispatch_count.fetch_add(1);
            require(sid != nullptr && sid[0] != '\0', "c_api dispatch receives ambient session_id");
            if (std::string_view(method) == "probe.echo")
            {
                complete(complete_ctx, VIVARIUM_C_OUTCOME_OK_VALUE, params, params_len, 0, nullptr, nullptr, 0);
            }
            else
            {
                complete(
                    complete_ctx, VIVARIUM_C_OUTCOME_RPC_ERROR, nullptr, 0, -32601, "method not found", nullptr, 0
                );
            }
        };
        cbs.on_tx_begin_async = [](void* ud, const char*, const vivarium_cancel_token_t*,
                                    vivarium_tx_begin_complete_fn complete, void* complete_ctx)
        {
            auto* st = static_cast<CAbiHostState*>(ud);
            st->tx_begun.fetch_add(1);
            complete(complete_ctx, VIVARIUM_C_OUTCOME_OK_VOID, ud, 0, nullptr, nullptr, 0);
        };
        cbs.on_tx_commit_async = [](void* ud, void*, const vivarium_cancel_token_t*,
                                     vivarium_tx_end_complete_fn complete, void* complete_ctx)
        {
            auto* st = static_cast<CAbiHostState*>(ud);
            st->tx_committed.fetch_add(1);
            if (st->fail_tx_commit.load())
            {
                static constexpr char err_data[] = R"({"field":"tx","reason":"conflict"})";
                complete(
                    complete_ctx, VIVARIUM_C_OUTCOME_RPC_ERROR, -32050, "tx commit conflict",
                    reinterpret_cast<const uint8_t*>(err_data), std::strlen(err_data)
                );
                return;
            }
            complete(complete_ctx, VIVARIUM_C_OUTCOME_OK_VOID, 0, nullptr, nullptr, 0);
        };
        cbs.on_tx_dispose_async = [](void* ud, void*, vivarium_tx_end_complete_fn complete, void* complete_ctx)
        {
            auto* st = static_cast<CAbiHostState*>(ud);
            st->tx_disposed.fetch_add(1);
            complete(complete_ctx, VIVARIUM_C_OUTCOME_OK_VOID, 0, nullptr, nullptr, 0);
        };

        vivarium_host_t* host = nullptr;
        require(vivarium_host_create(&cfg, &cbs, &host) == VIVARIUM_C_OK && host != nullptr, "c_api host create");

        const std::string req_json =
            R"({"jsonrpc":"2.0","id":1,"method":"probe.echo","params":{"v":79228162514264337593543950335}})";
        const std::string batch_json =
            R"({"jsonrpc":"2.0","id":2,"method":"rpc.batch_transaction",)"
            R"("params":{"label":"tx","commands":[{"method":"probe.echo","params":{"v":8}}]}})";
        std::string in_bytes = "Content-Length: " + std::to_string(req_json.size()) + "\r\n\r\n" + req_json
            + "Content-Length: " + std::to_string(batch_json.size()) + "\r\n\r\n" + batch_json;

        struct MemStream
        {
            std::string input;
            size_t read_pos = 0;
            std::string output;
            std::atomic<bool> closed{false};
        } mem_stream{in_bytes, 0, {}, false};

        auto read_cb = [](void* ud, uint8_t* buf, size_t max_bytes) -> size_t
        {
            auto* s = static_cast<MemStream*>(ud);
            if (s->closed.load() || s->read_pos >= s->input.size())
            {
                return 0;
            }
            const size_t n = std::min(max_bytes, s->input.size() - s->read_pos);
            std::copy_n(reinterpret_cast<const uint8_t*>(s->input.data() + s->read_pos), n, buf);
            s->read_pos += n;
            return n;
        };
        auto write_cb = [](void* ud, const uint8_t* buf, size_t len) -> int32_t
        {
            auto* s = static_cast<MemStream*>(ud);
            s->output.append(reinterpret_cast<const char*>(buf), len);
            return 0;
        };
        auto close_cb = [](void* ud)
        {
            static_cast<MemStream*>(ud)->closed.store(true);
        };

        require(
            vivarium_host_run_stream_session(host, &mem_stream, read_cb, write_cb, close_cb, 0, nullptr)
                == VIVARIUM_C_OK,
            "c_api stream session"
        );
        require(state.dispatch_count.load() == 2, "c_api dispatched echo and batch command");
        require(
            state.tx_begun.load() == 1 && state.tx_committed.load() == 1 && state.tx_disposed.load() == 1,
            "c_api batch transaction lifecycle"
        );
        require(
            mem_stream.output.find("79228162514264337593543950335") != std::string::npos,
            "c_api preserves 128-bit decimal precision verbatim"
        );
        require(mem_stream.output.find("\"executedCount\":1") != std::string::npos, "c_api batch response payload");

        // Verify transaction commit error.data propagation across C ABI.
        state.fail_tx_commit.store(true);
        const std::string fail_batch =
            R"({"jsonrpc":"2.0","id":3,"method":"rpc.batch_transaction",)"
            R"("params":{"label":"tx-fail","commands":[{"method":"probe.echo","params":{"v":1}}]}})";
        MemStream fail_stream{
            "Content-Length: " + std::to_string(fail_batch.size()) + "\r\n\r\n" + fail_batch, 0, {}, false
        };
        require(
            vivarium_host_run_stream_session(host, &fail_stream, read_cb, write_cb, close_cb, 0, nullptr)
                == VIVARIUM_C_OK,
            "c_api tx fail stream session"
        );
        require(fail_stream.output.find("\"reason\":\"conflict\"") != std::string::npos, "c_api tx error.data kept");

        // Verify handshake timeout invokes close_fn and unblocks a stalling stream session promptly.
        struct BlockingStream
        {
            std::mutex m;
            std::condition_variable cv;
            std::atomic<bool> closed{false};
        } blocking;

        auto block_read = [](void* ud, uint8_t*, size_t) -> size_t
        {
            auto* s = static_cast<BlockingStream*>(ud);
            std::unique_lock<std::mutex> lock(s->m);
            s->cv.wait_for(lock, std::chrono::seconds(5), [&] { return s->closed.load(); });
            return 0;
        };
        auto block_write = [](void*, const uint8_t*, size_t) -> int32_t
        {
            return 0;
        };
        auto block_close = [](void* ud)
        {
            auto* s = static_cast<BlockingStream*>(ud);
            s->closed.store(true);
            s->cv.notify_all();
        };
        const auto hs_start = std::chrono::steady_clock::now();
        require(
            vivarium_host_run_stream_session(host, &blocking, block_read, block_write, block_close, 1, nullptr)
                == VIVARIUM_C_OK,
            "c_api handshake timeout stream session"
        );
        const auto hs_elapsed = std::chrono::steady_clock::now() - hs_start;
        require(blocking.closed.load(), "handshake timeout invoked close_fn");
        require(hs_elapsed < std::chrono::seconds(2), "handshake timeout unblocked promptly");

        char* instance_id = nullptr;
        require(
            vivarium_host_get_instance_id(host, &instance_id) == VIVARIUM_C_OK && instance_id != nullptr,
            "c_api get_instance_id"
        );
        require(std::strlen(instance_id) > 0, "c_api instance_id non-empty");
        vivarium_c_string_free(instance_id);

        vivarium_host_destroy(host);
    }

    /// @brief Verifies zero-Python-dependency native SDK emission and path traversal rejection.
    /// @param[in] tmp Temporary directory path for emitted SDK packages.
    void test_sdk_emitter_and_python_locator_c_api(const std::filesystem::path& tmp)
    {
        const std::string valid_schema =
            R"({"schemaVersion":"1.0","packageName":"cabi_sdk_demo","envPrefix":"CABI_SDK",)"
            R"("appFolderName":"cabi_sdk_demo","enums":[],"dtos":[],"methods":[],"events":[]})";
        const auto out_dir = tmp / "sdk_out";
        char* pkg_dir = nullptr;
        require(
            vivarium_export_python_sdk_json(valid_schema.c_str(), out_dir.string().c_str(), &pkg_dir) == VIVARIUM_C_OK
                && pkg_dir != nullptr,
            "c_api export_python_sdk_json succeeds without Python"
        );
        require(std::filesystem::exists(std::filesystem::path(pkg_dir) / "__init__.py"), "emitted __init__.py");
        require(std::filesystem::exists(std::filesystem::path(pkg_dir) / "_client.py"), "emitted _client.py");
        vivarium_c_string_free(pkg_dir);

        const std::string evil_schema = R"({"schemaVersion":"1.0","packageName":"../escape","envPrefix":"EVIL",)"
                                        R"("appFolderName":"evil","enums":[],"dtos":[],"methods":[],"events":[]})";
        char* evil_dir = nullptr;
        require(
            vivarium_export_python_sdk_json(evil_schema.c_str(), out_dir.string().c_str(), &evil_dir)
                == VIVARIUM_C_ERR_INVALID_ARGUMENT,
            "c_api rejects path-traversal packageName"
        );

        // Passing empty VIRTUAL_ENV and PATH must report searched locations via vivarium_c_last_rpc_error_data_json().
        char* py_exe = nullptr;
        int32_t py_source = -1;
        require(
            vivarium_python_resolve(nullptr, tmp.string().c_str(), "", "", &py_exe, &py_source)
                == VIVARIUM_C_ERR_PYTHON_NOT_FOUND,
            "c_api python_resolve fails cleanly with empty env"
        );
        const char* searched_json = vivarium_c_last_rpc_error_data_json();
        require(searched_json != nullptr && searched_json[0] == '[', "c_api python_resolve returns searched JSON");
    }

}  // namespace

/// @brief Executes all shared-library C ABI tests against `vivarium_core`.
/// @return `0` on success, or `1` on failure.
int main()
{
    const auto tmp = std::filesystem::temp_directory_path()
        / ("viv_capi_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(tmp);
    test_cancellation_unregister_barrier();
    test_shared_memory_c_api(tmp);
    test_host_c_api(tmp);
    test_sdk_emitter_and_python_locator_c_api(tmp);
    std::filesystem::remove_all(tmp);
    std::cout << "ALL C ABI TESTS PASSED\n";
    return 0;
}
