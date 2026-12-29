#pragma once

#include "vivarium/contract.hpp"
#include "vivarium/dispatcher.hpp"
#include "vivarium/shared_memory.hpp"
#include "vivarium/supervision.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace vivarium::internal
{
    class IByteStream;
}

namespace vivarium
{

    /// Configuration options for VivariumHost.
    struct VivariumHostOptions
    {
        std::optional<std::string> custom_endpoint;
        std::optional<std::string> custom_auth_token;
        std::optional<std::string> window_title;
        bool enable_session_discovery = true;
        std::string session_discovery_base_directory;
        std::string shared_memory_directory;
        IDispatcherScheduler* dispatcher_scheduler = nullptr;
        std::size_t max_frame_bytes = std::size_t{64} * 1024u * 1024u;
        std::size_t max_pending_requests_per_session = 128u;
        std::optional<std::chrono::milliseconds> interactive_transaction_timeout = std::chrono::seconds(30);
    };

    /// Out-of-process JSON-RPC 2.0 + Shared-Memory host bridging Python plugins and external IDEs to a C++20 Contract.
    class VivariumHost
    {
    public:
        static constexpr std::string_view protocol_version = "1.0";

        explicit VivariumHost(Contract contract, VivariumHostOptions options = {});
        ~VivariumHost();

        VivariumHost(const VivariumHost&) = delete;
        VivariumHost& operator=(const VivariumHost&) = delete;

        [[nodiscard]] const Contract& contract() const noexcept { return contract_; }

        [[nodiscard]] SharedMemoryArena& shared_memory() noexcept { return shared_memory_; }

        [[nodiscard]] const SharedMemoryArena& shared_memory() const noexcept { return shared_memory_; }

        [[nodiscard]] const std::string& instance_id() const noexcept { return instance_id_; }

        [[nodiscard]] const std::string& auth_token() const noexcept { return auth_token_; }

        [[nodiscard]] const std::string& endpoint() const noexcept { return endpoint_; }

        [[nodiscard]] const std::string& session_file_path() const noexcept { return session_file_path_; }

        /// Starts the local IPC listener (Named Pipe on Windows, Unix Domain Socket on POSIX) and publishes session
        /// discovery metadata.
        void start();

        /// Stops the IPC listener, terminates active sessions, rolls back open transactions, and releases shared
        /// memory.
        void stop() noexcept;

        /// Runs a single RPC session over an arbitrary byte stream (e.g., stdio or test stream).
        void run_stream_session(
            std::shared_ptr<internal::IByteStream> stream,
            bool require_handshake = true,
            const CancellationToken& ct = CancellationToken::none()
        );

        /// Runs a supervised Python plugin script connected to this active host.
        [[nodiscard]] ProcessResult run_script(
            std::string_view script_path,
            std::string_view python_executable = {},
            std::string_view sdk_directory = {},
            std::vector<std::string> arguments = {},
            std::optional<std::chrono::milliseconds> timeout = std::nullopt,
            std::function<void(const ProcessOutput&)> on_output = {},
            CancellationToken cancel_token = CancellationToken::none()
        ) const;

        /// Broadcasts a host push event notification (rpc.event) to all authenticated sessions.
        template <typename TEvent> void publish_event(std::string_view topic, const TEvent& payload)
        {
            if (stopped_.load(std::memory_order_acquire))
            {
                return;
            }
            if (topic.empty())
            {
                throw std::invalid_argument("Event topic must not be empty.");
            }
            JsonValue payload_json = contract_.serialize_event(topic, payload);
            publish_event_json(topic, payload_json);
        }

    private:
        struct ClientSession;
        struct PlatformListener;

        void publish_event_json(std::string_view topic, const JsonValue& payload_json);
        void accept_loop();
        void register_and_run_session(const std::shared_ptr<ClientSession>& session);
        void run_session_loop(const std::shared_ptr<ClientSession>& session, CancellationToken session_ct);
        bool handle_handshake(
            const std::shared_ptr<ClientSession>& session, std::string_view method, const JsonObject& root
        );
        void process_queued_request(
            const std::shared_ptr<ClientSession>& session, const JsonObject& root, const CancellationToken& session_ct
        );
        std::optional<JsonValue> execute_rpc_method(
            const std::shared_ptr<ClientSession>& session,
            std::string_view method,
            const std::optional<JsonValue>& params_opt,
            const CancellationToken& ct
        );
        JsonValue execute_batch_transaction_core(const JsonObject& params, const CancellationToken& ct);
        void run_on_dispatcher(const std::function<void()>& fn) const;
        void dispose_tx_scope_safely(std::unique_ptr<ITransactionScope> scope) const noexcept;
        void acquire_tx_gate(const CancellationToken& ct);
        void release_tx_gate() noexcept;
        bool try_begin_closing_tx_gate(const std::string& session_id) noexcept;
        void complete_closing_tx_gate(bool detached) noexcept;
        void handle_interactive_tx_timeout(const std::shared_ptr<ClientSession>& session, const std::string& tx_id);
        void cleanup_session(const std::shared_ptr<ClientSession>& session) noexcept;

        Contract contract_;
        VivariumHostOptions options_;
        std::string instance_id_;
        std::string auth_token_;
        SharedMemoryArena shared_memory_;
        std::string endpoint_;
        std::string session_file_path_;

        std::atomic<bool> started_{false};
        std::atomic<bool> stopping_{false};
        std::atomic<bool> stopped_{false};
        std::shared_ptr<CancellationSource> shutdown_cts_;

        std::unique_ptr<PlatformListener> listener_;
        std::thread accept_thread_;

        std::mutex sessions_mutex_;
        std::unordered_map<std::string, std::shared_ptr<ClientSession>> sessions_;
        std::vector<std::thread> session_threads_;

        std::mutex tx_gate_mutex_;
        std::condition_variable tx_gate_cv_;
        bool tx_gate_held_ = false;
        std::string tx_owner_session_id_;
    };

}  // namespace vivarium
