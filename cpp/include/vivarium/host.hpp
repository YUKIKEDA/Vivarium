/// @file host.hpp
/// @brief Out-of-process JSON-RPC 2.0 and shared-memory host runtime.
/// @details Declares `VivariumHostOptions` and `VivariumHost`, which manage local IPC listeners,
/// authenticated client sessions, request dispatching, batch and interactive transactions,
/// event broadcasting, shared-memory arenas, and supervised Python script execution.

#pragma once

#include "vivarium/contract.hpp"
#include "vivarium/dispatcher.hpp"
#include "vivarium/shared_memory.hpp"
#include "vivarium/supervision.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

/// @brief Internal transport abstractions used by the Vivarium host runtime.
namespace vivarium::internal
{
    /// @brief Forward declaration of the abstract bidirectional byte stream used for RPC framing.
    class IByteStream;
}  // namespace vivarium::internal

/// @brief Root namespace for the Vivarium C++20 SDK.
namespace vivarium
{

    /// @brief Severity levels reported by `VivariumHostOptions::on_diagnostic`.
    enum class DiagnosticSeverity : std::uint8_t
    {
        /// @brief Informational lifecycle or diagnostic notice.
        information,
        /// @brief Recoverable anomaly such as a rejected handshake or failed event delivery.
        warning,
        /// @brief Protocol violation, quota breach, or unhandled teardown failure.
        error
    };

    /// @brief Subsystem categories reported by `VivariumHostOptions::on_diagnostic`.
    enum class DiagnosticCategory : std::uint8_t
    {
        /// @brief Authentication handshake failure or timeout.
        handshake,
        /// @brief LSP frame or JSON-RPC protocol error.
        protocol,
        /// @brief Push event broadcast delivery failure.
        event_delivery,
        /// @brief Transaction rollback or disposal failure.
        transaction,
        /// @brief Session count or shared-memory quota rejection.
        quota
    };

    /// @brief Zero-dependency diagnostic payload emitted by `VivariumHost`.
    struct DiagnosticEvent
    {
        /// @brief Severity level of the diagnostic event.
        DiagnosticSeverity severity = DiagnosticSeverity::information;
        /// @brief Originating host subsystem category.
        DiagnosticCategory category = DiagnosticCategory::protocol;
        /// @brief Human-readable diagnostic description.
        std::string message;
        /// @brief Associated RPC session identifier, if known.
        std::optional<std::string> session_id;
    };

    /// @brief Configuration options for `VivariumHost`.
    struct VivariumHostOptions
    {
        /// @brief Optional explicit Named Pipe or Unix Domain Socket endpoint path.
        std::optional<std::string> custom_endpoint;
        /// @brief Optional explicit authentication token; generated randomly when unset.
        std::optional<std::string> custom_auth_token;
        /// @brief Optional host window title published in session discovery metadata.
        std::optional<std::string> window_title;
        /// @brief Whether to publish and clean up a session discovery file on disk.
        bool enable_session_discovery = true;
        /// @brief Optional base directory overriding the default session discovery location.
        std::string session_discovery_base_directory;
        /// @brief Optional directory used to store file-backed shared-memory mappings.
        std::string shared_memory_directory;
        /// @brief Optional dispatcher scheduler onto which handler and transaction work is marshaled.
        IDispatcherScheduler* dispatcher_scheduler = nullptr;
        /// @brief Maximum accepted length of a single framed JSON-RPC message in bytes.
        std::size_t max_frame_bytes = static_cast<std::size_t>(64) * 1024u * 1024u;
        /// @brief Maximum number of queued in-flight requests allowed per client session.
        std::size_t max_pending_requests_per_session = 128u;
        /// @brief Optional inactivity timeout before an open interactive transaction is rolled back.
        std::optional<std::chrono::milliseconds> interactive_transaction_timeout = std::chrono::seconds(30);
        /// @brief Maximum number of concurrent authenticated client sessions (0 disables).
        std::size_t max_concurrent_sessions = 64u;
        /// @brief Maximum total active shared-memory bytes allowed per session (0 disables).
        std::size_t max_shared_memory_bytes_per_session = static_cast<std::size_t>(512) * 1024u * 1024u;
        /// @brief Maximum total active shared-memory bytes allowed across the entire host arena (0 disables).
        std::size_t max_total_shared_memory_bytes = static_cast<std::size_t>(1024) * 1024u * 1024u;
        /// @brief Optional timeout for completing the initial `rpc.handshake` authentication.
        std::optional<std::chrono::milliseconds> handshake_timeout = std::chrono::seconds(10);
        /// @brief Optional Unix `XDG_RUNTIME_DIR` override (`std::nullopt` reads env, empty forces `/tmp` fallback).
        std::optional<std::string> xdg_runtime_dir_override;
        /// @brief Optional zero-dependency callback notified of host diagnostics.
        std::function<void(const DiagnosticEvent&)> on_diagnostic;
    };

    /// @brief Out-of-process JSON-RPC 2.0 and shared-memory host bridging Python clients to a C++20 `Contract`.
    /// @details Manages IPC accept loops, per-session request queues, handshake authentication,
    /// serialized batch and interactive transactions, shared-memory leases, and push event delivery.
    class VivariumHost
    {
    public:
        /// @brief Wire protocol version advertised during session handshake.
        static constexpr std::string_view protocol_version = "1.0";

        /// @brief Constructs a host bound to the specified contract and runtime options.
        /// @param[in] contract Registered command, query, event, and transaction contract.
        /// @param[in] options Optional transport, authentication, discovery, and limit settings.
        explicit VivariumHost(Contract contract, VivariumHostOptions options = {});

        /// @brief Stops the host if still running and releases all owned IPC and shared-memory resources.
        ~VivariumHost();

        /// @brief Copy construction is disabled because the host owns live threads and OS handles.
        VivariumHost(const VivariumHost&) = delete;

        /// @brief Copy assignment is disabled because the host owns live threads and OS handles.
        VivariumHost& operator=(const VivariumHost&) = delete;

        /// @brief Returns the contract exposed by this host.
        /// @return Immutable reference to the bound `Contract`.
        [[nodiscard]] const Contract& contract() const noexcept { return contract_; }

        /// @brief Returns the mutable shared-memory arena owned by this host.
        /// @return Reference to the host `SharedMemoryArena`.
        [[nodiscard]] SharedMemoryArena& shared_memory() noexcept { return shared_memory_; }

        /// @brief Returns the read-only shared-memory arena owned by this host.
        /// @return Immutable reference to the host `SharedMemoryArena`.
        [[nodiscard]] const SharedMemoryArena& shared_memory() const noexcept { return shared_memory_; }

        /// @brief Returns the unique instance identifier generated for this host.
        /// @return Immutable reference to the instance ID string.
        [[nodiscard]] const std::string& instance_id() const noexcept { return instance_id_; }

        /// @brief Returns the authentication token required from connecting clients.
        /// @return Immutable reference to the auth token string.
        [[nodiscard]] const std::string& auth_token() const noexcept { return auth_token_; }

        /// @brief Returns the active IPC endpoint path (Named Pipe or Unix Domain Socket).
        /// @return Immutable reference to the endpoint path string.
        [[nodiscard]] const std::string& endpoint() const noexcept { return endpoint_; }

        /// @brief Returns the path to the published session discovery file, if enabled.
        /// @return Immutable reference to the session file path string.
        [[nodiscard]] const std::string& session_file_path() const noexcept { return session_file_path_; }

        /// @brief Returns the number of accepted session threads currently tracked (active plus pending reap).
        /// @return Total tracked session thread count.
        [[nodiscard]] std::size_t tracked_session_thread_count() const noexcept;

        /// @brief Starts the local IPC listener and publishes session discovery metadata.
        /// @details Opens a Named Pipe listener on Windows or a Unix Domain Socket listener on POSIX,
        /// starts the background accept thread, and writes the discovery file when enabled.
        void start();

        /// @brief Stops the IPC listener, terminates active sessions, rolls back open transactions, and releases
        /// shared memory.
        /// @details Safe to call multiple times; subsequent calls are no-ops once shutdown completes.
        void stop() noexcept;

        /// @brief Runs a single RPC session over an arbitrary byte stream (such as stdio or a test pipe).
        /// @param[in] stream Bidirectional framed byte stream connected to a client.
        /// @param[in] require_handshake When `true`, requires `rpc.hello` authentication before dispatching calls.
        /// @param[in] ct Optional cancellation token to terminate the session loop early.
        void run_stream_session(
            std::shared_ptr<internal::IByteStream> stream,
            bool require_handshake = true,
            const CancellationToken& ct = CancellationToken::none()
        );

        /// @brief Runs a supervised Python plugin script connected to this active host.
        /// @param[in] script_path Filesystem path to the Python script to execute.
        /// @param[in] python_executable Optional explicit Python interpreter path.
        /// @param[in] sdk_directory Optional directory containing the generated Python SDK package.
        /// @param[in] arguments Command-line arguments forwarded to the script.
        /// @param[in] timeout Optional wall-clock timeout before terminating the child process tree.
        /// @param[in] on_output Optional streaming callback invoked per stdout/stderr line.
        /// @param[in] cancel_token Optional cooperative cancellation token for stopping the script.
        /// @return Captured process output, exit code, and timeout/cancellation flags.
        [[nodiscard]] ProcessResult run_script(
            std::string_view script_path,
            std::string_view python_executable = {},
            std::string_view sdk_directory = {},
            std::vector<std::string> arguments = {},
            std::optional<std::chrono::milliseconds> timeout = std::nullopt,
            std::function<void(const ProcessOutput&)> on_output = {},
            CancellationToken cancel_token = CancellationToken::none()
        ) const;

        /// @brief Broadcasts a pre-serialized JSON event payload (`rpc.event`) to all authenticated sessions.
        /// @details Does nothing if the host has already stopped. Parses @p raw_payload_json before forwarding to
        /// `publish_event_json()`.
        /// @param[in] topic Non-empty event topic name.
        /// @param[in] raw_payload_json UTF-8 JSON representation of the event payload.
        /// @throws std::invalid_argument If @p topic is empty.
        /// @throws JsonParseException If @p raw_payload_json is not valid JSON.
        void publish_raw_event_json(std::string_view topic, std::string_view raw_payload_json);

        /// @brief Broadcasts a host push event notification (`rpc.event`) to all authenticated sessions.
        /// @details Does nothing if the host has already stopped. Serializes @p payload using the
        /// registered event serializer on `contract_`.
        /// @tparam TEvent Payload C++ type matching the event registration for @p topic.
        /// @param[in] topic Non-empty registered event topic name.
        /// @param[in] payload Event payload instance to serialize and broadcast.
        /// @throws std::invalid_argument If @p topic is empty.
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
        /// @brief Forward declaration of per-connection client session state.
        struct ClientSession;
        /// @brief Forward declaration of platform-specific IPC listener state.
        struct PlatformListener;

        /// @brief Broadcasts a pre-serialized event notification frame to all authenticated client sessions.
        /// @param[in] topic Registered event topic name.
        /// @param[in] frame Complete serialized `rpc.event` JSON-RPC notification body.
        void broadcast_event_frame(std::string_view topic, const std::string& frame);

        /// @brief Broadcasts a pre-serialized event payload to all authenticated client sessions.
        /// @param[in] topic Registered event topic name.
        /// @param[in] payload_json Serialized JSON event payload.
        void publish_event_json(std::string_view topic, const JsonValue& payload_json);

        /// @brief Background loop accepting incoming IPC client connections until shutdown.
        void accept_loop();

        /// @brief Registers a client session in the active map and runs its read/dispatch lifecycle.
        /// @param[in] session Session instance to track and execute.
        void register_and_run_session(const std::shared_ptr<ClientSession>& session);

        /// @brief Reads framed JSON-RPC messages for a session and queues or dispatches them.
        /// @param[in] session Target client session.
        /// @param[in] session_ct Cancellation token linked to host shutdown and session teardown.
        void run_session_loop(const std::shared_ptr<ClientSession>& session, CancellationToken session_ct);

        /// @brief Handles the `rpc.hello` authentication handshake for an unauthenticated session.
        /// @param[in] session Target client session.
        /// @param[in] method Incoming JSON-RPC method name.
        /// @param[in] root Parsed JSON-RPC request object.
        /// @return `true` if authentication succeeded and the session is now ready for RPC calls.
        bool handle_handshake(
            const std::shared_ptr<ClientSession>& session, std::string_view method, const JsonObject& root
        );

        /// @brief Executes a single queued JSON-RPC request and writes its response or error frame.
        /// @param[in] session Owning client session.
        /// @param[in] root Parsed JSON-RPC request envelope.
        /// @param[in] session_ct Cancellation token for the owning session.
        void process_queued_request(
            const std::shared_ptr<ClientSession>& session, const JsonObject& root, const CancellationToken& session_ct
        );

        /// @brief Dispatches a built-in protocol method or contract command/query.
        /// @param[in] session Owning client session.
        /// @param[in] method Requested RPC method name.
        /// @param[in] params_opt Optional JSON params payload.
        /// @param[in] ct Cancellation token for this invocation.
        /// @return JSON result value, or `std::nullopt` for void responses.
        std::optional<JsonValue> execute_rpc_method(
            const std::shared_ptr<ClientSession>& session,
            std::string_view method,
            const std::optional<JsonValue>& params_opt,
            const CancellationToken& ct
        );

        /// @brief Runs a multi-operation batch transaction atomically under the transaction gate.
        /// @param[in] params JSON object describing the batch operations and label.
        /// @param[in] ct Cancellation token checked during execution.
        /// @return JSON object containing the ordered batch operation results.
        JsonValue execute_batch_transaction_core(const JsonObject& params, const CancellationToken& ct);

        /// @brief Executes @p fn on the configured dispatcher scheduler, or inline if none is set.
        /// @param[in] fn Callable to invoke on the target scheduler.
        void run_on_dispatcher(const std::function<void()>& fn) const;

        /// @brief Destroys a transaction scope on the dispatcher without allowing exceptions to escape.
        /// @param[in] scope Transaction scope to roll back and dispose.
        void dispose_tx_scope_safely(std::unique_ptr<ITransactionScope> scope) const noexcept;

        /// @brief Joins and removes session threads that have already exited.
        void reap_finished_session_threads() noexcept;

        /// @brief Invokes the configured diagnostic callback without allowing exceptions to escape.
        /// @param[in] severity Event severity level.
        /// @param[in] category Originating subsystem category.
        /// @param[in] message Human-readable diagnostic text.
        /// @param[in] session_id Optional associated session identifier.
        void emit_diagnostic(
            DiagnosticSeverity severity,
            DiagnosticCategory category,
            std::string message,
            std::optional<std::string> session_id = std::nullopt
        ) const noexcept;

        /// @brief Waits until a shared reader lease on the host transaction gate is acquired.
        /// @param[in] ct Cancellation token checked while waiting on the gate.
        void acquire_read_gate(const CancellationToken& ct);

        /// @brief Releases a shared reader lease on the host transaction gate.
        void release_read_gate() noexcept;

        /// @brief Waits until the exclusive host transaction gate is available and acquires it.
        /// @param[in] ct Cancellation token checked while waiting on the gate.
        void acquire_tx_gate(const CancellationToken& ct);

        /// @brief Releases the exclusive host transaction gate and wakes waiting callers.
        void release_tx_gate() noexcept;

        /// @brief Marks the transaction gate as closing if owned by @p session_id or unowned.
        /// @param[in] session_id Identifier of the session attempting to close its transaction.
        /// @return `true` if this call detached an active transaction gate owned by the session.
        bool try_begin_closing_tx_gate(const std::string& session_id) noexcept;

        /// @brief Completes transaction gate teardown after rollback/disposal finishes.
        /// @param[in] detached `true` when `try_begin_closing_tx_gate()` returned `true`.
        void complete_closing_tx_gate(bool detached) noexcept;

        /// @brief Rolls back an interactive transaction whose inactivity timeout elapsed.
        /// @param[in] session Session owning the timed-out transaction.
        /// @param[in] tx_id Identifier of the interactive transaction to abort.
        void handle_interactive_tx_timeout(const std::shared_ptr<ClientSession>& session, const std::string& tx_id);

        /// @brief Releases session resources, rolls back any open transaction, and removes the session entry.
        /// @param[in] session Session undergoing teardown.
        void cleanup_session(const std::shared_ptr<ClientSession>& session) noexcept;

        /// @brief Bound Vivarium contract defining RPC handlers, events, and transaction factory.
        Contract contract_;
        /// @brief Runtime options copied at construction time.
        VivariumHostOptions options_;
        /// @brief Unique host instance identifier string.
        std::string instance_id_;
        /// @brief Authentication token checked during `rpc.hello`.
        std::string auth_token_;
        /// @brief Shared-memory arena managing leased tensor buffers for this host.
        SharedMemoryArena shared_memory_;
        /// @brief Bound IPC endpoint path.
        std::string endpoint_;
        /// @brief Path to the session discovery file created by `start()`.
        std::string session_file_path_;

        /// @brief Guards one-shot transition into the started state.
        std::atomic<bool> started_{false};
        /// @brief Signals accept and session loops that shutdown is in progress.
        std::atomic<bool> stopping_{false};
        /// @brief Indicates that shutdown has finished and new events should be ignored.
        std::atomic<bool> stopped_{false};
        /// @brief Root cancellation source triggered when `stop()` runs.
        std::shared_ptr<CancellationSource> shutdown_cts_;

        /// @brief Platform-specific IPC listener handle wrapper.
        std::unique_ptr<PlatformListener> listener_;
        /// @brief Background thread running `accept_loop()`.
        std::thread accept_thread_;

        /// @brief Protects `sessions_`, `active_session_threads_`, `finished_session_threads_`, and session count.
        mutable std::mutex sessions_mutex_;
        /// @brief Active sessions keyed by session ID.
        std::unordered_map<std::string, std::shared_ptr<ClientSession>> sessions_;
        /// @brief Active worker threads serving accepted IPC client sessions keyed by session ID.
        std::unordered_map<std::string, std::thread> active_session_threads_;
        /// @brief Completed session threads waiting to be joined and reclaimed.
        std::vector<std::thread> finished_session_threads_;
        /// @brief Number of currently counted authenticated sessions for quota enforcement.
        std::size_t authenticated_session_count_ = 0u;
        /// @brief Number of active external `run_stream_session()` calls executing inside this host.
        std::size_t active_external_sessions_ = 0u;
        /// @brief Signaled when `active_external_sessions_` drops to zero during `stop()`.
        std::condition_variable external_sessions_cv_;

        /// @brief Protects `tx_writer_held_`, `tx_active_readers_`, `tx_waiting_writers_`, and `tx_owner_session_id_`.
        std::mutex tx_gate_mutex_;
        /// @brief Condition variable signaled when reader/writer gate state changes.
        std::condition_variable tx_gate_cv_;
        /// @brief `true` while a command, batch transaction, or interactive transaction holds the exclusive gate.
        bool tx_writer_held_ = false;
        /// @brief Count of read-only queries currently holding the shared reader gate.
        std::size_t tx_active_readers_ = 0u;
        /// @brief Count of writers waiting for exclusive gate ownership (writer-preferring policy).
        std::size_t tx_waiting_writers_ = 0u;
        /// @brief Session ID currently holding an interactive transaction, or empty for batch/none.
        std::string tx_owner_session_id_;
    };

}  // namespace vivarium
