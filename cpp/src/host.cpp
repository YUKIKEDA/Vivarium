/// @file host.cpp
/// @brief Implementation of VivariumHost IPC transport, session lifecycle, RPC dispatch, and transaction gating.
/// @details Implements platform-specific byte streams and listeners (overlapped Windows Named Pipes and POSIX Unix
/// domain sockets), constant-time handshake authentication, fast-path request cancellation, bounded per-session
/// request queues, batch and interactive transactions with idle watchdog rollback, shared-memory lease cleanup,
/// and host push events.

#include "vivarium/host.hpp"

#include "vivarium/discovery.hpp"
#include "vivarium/errors.hpp"
#include "vivarium/json.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>

#include "lsp_frame.hpp"
#include "platform_security.hpp"
#include "utf8_path.hpp"

#ifdef _WIN32
#    ifndef NOMINMAX
#        define NOMINMAX
#    endif
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    include <windows.h>
#else
#    include <cerrno>
#    include <csignal>
#    include <fcntl.h>
#    include <poll.h>
#    include <sys/socket.h>
#    include <sys/stat.h>
#    include <sys/un.h>
#    include <unistd.h>
#endif

namespace vivarium
{

    namespace
    {

        /// @brief Sentinel stored in `tx_owner_session_id_` while an interactive transaction is rolling back or
        /// committing.
        /// @details Prevents another request or session from acquiring the transaction gate until scope disposal
        /// completes.
        constexpr std::string_view closing_tx_owner_sentinel = "<closing-tx>";

        /// @brief Formats a JSON-RPC request identifier into a type-tagged lookup key.
        /// @details Prefixes integer IDs with `"n:"` and string IDs with `"s:"` so numeric `1` and string `"1"`
        /// never collide in the active-request map.
        /// @param[in] id_val JSON-RPC request identifier value.
        /// @return Collision-resistant string key for tracking active requests.
        std::string format_request_id_key(const JsonValue& id_val)
        {
            if (id_val.is_int64())
            {
                return "n:" + std::to_string(id_val.as_int64());
            }
            if (id_val.is_uint64())
            {
                return "n:" + std::to_string(id_val.as_uint64());
            }
            if (id_val.is_string())
            {
                return "s:" + id_val.as_string();
            }
            return to_json_string(id_val);
        }

        /// @brief Serializes a JSON-RPC 2.0 success response payload.
        /// @param[in] id_val Request identifier echoed back to the client.
        /// @param[in] result Optional RPC result value; serialized as JSON `null` when empty.
        /// @return UTF-8 JSON string for the response frame.
        std::string build_success_response_json(const JsonValue& id_val, const std::optional<JsonValue>& result)
        {
            JsonObject obj;
            obj.set("jsonrpc", "2.0");
            obj.set("id", id_val);
            obj.set("result", result.has_value() ? *result : JsonValue(nullptr));
            return to_json_string(obj);
        }

        /// @brief Serializes a JSON-RPC 2.0 error response payload.
        /// @param[in] id_val Optional request identifier; serialized as JSON `null` when unavailable (e.g., parse
        /// errors).
        /// @param[in] code Numeric JSON-RPC or Vivarium error code.
        /// @param[in] message Human-readable error message.
        /// @param[in] error_data Optional structured JSON payload written to `error.data`.
        /// @return UTF-8 JSON string for the error response frame.
        std::string build_error_response_json(
            const std::optional<JsonValue>& id_val,
            int code,
            std::string_view message,
            const std::optional<JsonValue>& error_data = std::nullopt
        )
        {
            JsonObject err;
            err.set("code", static_cast<std::int64_t>(code));
            err.set("message", std::string(message));
            if (error_data.has_value())
            {
                err.set("data", *error_data);
            }

            JsonObject obj;
            obj.set("jsonrpc", "2.0");
            obj.set("id", id_val.has_value() ? *id_val : JsonValue(nullptr));
            obj.set("error", std::move(err));
            return to_json_string(obj);
        }

        /// @brief Clamps a millisecond timeout to one year so nanosecond arithmetic never overflows `int64_t`.
        /// @param[in] duration Input timeout duration.
        /// @return Clamped positive duration (at most 365 days).
        [[nodiscard]] std::chrono::milliseconds clamp_timeout_ms(std::chrono::milliseconds duration) noexcept
        {
            constexpr std::chrono::milliseconds max_safe_timeout = std::chrono::hours(24 * 365);
            if (duration > max_safe_timeout)
            {
                return max_safe_timeout;
            }
            return duration;
        }

        /// @brief Serializes an `rpc.event` JSON-RPC 2.0 notification payload from raw validated JSON.
        /// @param[in] topic Event topic name subscribed to by clients.
        /// @param[in] raw_payload_json Validated UTF-8 JSON payload text embedded verbatim.
        /// @return UTF-8 JSON string for the notification frame.
        std::string build_raw_event_notification_json(std::string_view topic, std::string_view raw_payload_json)
        {
            std::string frame;
            frame.reserve(64u + topic.size() + raw_payload_json.size());
            frame.append(R"({"jsonrpc":"2.0","method":"rpc.event","params":{"topic":)");
            frame.append(json_escape_string(topic));
            frame.append(R"(,"payload":)");
            frame.append(raw_payload_json);
            frame.append("}}");
            return frame;
        }

        /// @brief Serializes an `rpc.event` JSON-RPC 2.0 notification payload for host push events.
        /// @param[in] topic Event topic name subscribed to by clients.
        /// @param[in] payload_json Already-serialized event payload JSON value.
        /// @return UTF-8 JSON string for the notification frame.
        std::string build_event_notification_json(std::string_view topic, const JsonValue& payload_json)
        {
            return build_raw_event_notification_json(topic, to_json_string(payload_json));
        }

#ifdef _WIN32
        /// @brief Strips an optional case-insensitive `\\.\pipe\` prefix from a custom Windows endpoint string.
        /// @param[in] custom_endpoint Optional caller-provided pipe name or full pipe path.
        /// @return Bare pipe name without the device prefix, or an empty string if unset.
        std::string extract_windows_pipe_name(const std::optional<std::string>& custom_endpoint)
        {
            if (!custom_endpoint.has_value() || custom_endpoint->empty())
            {
                return {};
            }
            const std::string& ep = *custom_endpoint;
            constexpr std::string_view pipe_prefix = R"(\\.\pipe\)";
            if (ep.size() >= pipe_prefix.size())
            {
                bool match = true;
                for (std::size_t i = 0; i < pipe_prefix.size(); ++i)
                {
                    const char a = ep[i];
                    const char b = pipe_prefix[i];
                    // ASCII case-insensitive comparison for the \\.\pipe\ prefix.
                    if (a != b && static_cast<char>(a | 0x20) != static_cast<char>(b | 0x20))
                    {
                        match = false;
                        break;
                    }
                }
                if (match)
                {
                    return ep.substr(pipe_prefix.size());
                }
            }
            return ep;
        }

        /// @brief Creates an overlapped byte-mode Windows Named Pipe restricted to the current user SID.
        /// @param[in] full_pipe_path Full UTF-16 pipe path (e.g., `\\.\pipe\vivarium_...`).
        /// @return Valid Named Pipe server handle owned by the caller.
        /// @throws std::runtime_error If `CreateNamedPipeW` fails.
        HANDLE create_current_user_named_pipe(const std::wstring& full_pipe_path)
        {
            internal::CurrentUserSecurityAttributes sa;
            HANDLE h = CreateNamedPipeW(
                full_pipe_path.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, sa.get()
            );
            if (h == INVALID_HANDLE_VALUE)
            {
                throw std::runtime_error("CreateNamedPipeW failed with error " + std::to_string(GetLastError()));
            }
            return h;
        }

        /// @brief Win32 overlapped Named Pipe implementation of `internal::IByteStream`.
        /// @details Uses dedicated manual-reset events for reads, writes, and close signaling so `close()` can
        /// promptly abort blocked I/O via `SetEvent` and `CancelIoEx`.
        class OverlappedPipeStream final : public internal::IByteStream
        {
        public:
            /// @brief Takes ownership of a connected overlapped Named Pipe handle and creates its I/O events.
            /// @param[in] pipe_handle Connected Named Pipe handle; closed on construction failure or destruction.
            /// @throws std::runtime_error If any Win32 event handle cannot be created.
            explicit OverlappedPipeStream(HANDLE pipe_handle) :
                pipe_(pipe_handle),
                close_event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
                read_event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
                write_event_(CreateEventW(nullptr, TRUE, FALSE, nullptr))
            {
                if (close_event_ == nullptr || read_event_ == nullptr || write_event_ == nullptr)
                {
                    if (close_event_)
                        CloseHandle(close_event_);
                    if (read_event_)
                        CloseHandle(read_event_);
                    if (write_event_)
                        CloseHandle(write_event_);
                    if (pipe_ != INVALID_HANDLE_VALUE)
                        CloseHandle(pipe_);
                    throw std::runtime_error("CreateEventW failed for Named Pipe stream.");
                }
            }

            /// @brief Signals cancellation and closes the pipe and all associated event handles.
            ~OverlappedPipeStream() override
            {
                close();
                if (pipe_ != INVALID_HANDLE_VALUE)
                {
                    CloseHandle(pipe_);
                    pipe_ = INVALID_HANDLE_VALUE;
                }
                if (read_event_)
                    CloseHandle(read_event_);
                if (write_event_)
                    CloseHandle(write_event_);
                if (close_event_)
                    CloseHandle(close_event_);
            }

            /// @brief Reads up to `max_bytes` from the pipe, returning `0` on EOF, close, or disconnect.
            /// @param[out] buf Destination buffer for received bytes.
            /// @param[in] max_bytes Maximum number of bytes to read into `buf`.
            /// @return Number of bytes read, or `0` if closed or disconnected.
            std::size_t read_some(std::uint8_t* buf, std::size_t max_bytes) override
            {
                if (closed_.load(std::memory_order_acquire) || max_bytes == 0)
                {
                    return 0;
                }
                const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(max_bytes, std::size_t{64} * 1024 * 1024));
                ResetEvent(read_event_);
                OVERLAPPED ov{};
                ov.hEvent = read_event_;

                DWORD transferred = 0;
                const BOOL ok = ReadFile(pipe_, buf, chunk, &transferred, &ov);
                if (ok)
                {
                    return static_cast<std::size_t>(transferred);
                }
                const DWORD err = GetLastError();
                if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED || err == ERROR_OPERATION_ABORTED)
                {
                    return 0;
                }
                if (err != ERROR_IO_PENDING)
                {
                    return 0;
                }

                // Wait until either the overlapped read finishes or close() signals shutdown.
                HANDLE events[2] = {read_event_, close_event_};
                const DWORD wait_rc = WaitForMultipleObjects(2, events, FALSE, INFINITE);
                if (wait_rc == WAIT_OBJECT_0)
                {
                    if (!GetOverlappedResult(pipe_, &ov, &transferred, FALSE))
                    {
                        return 0;
                    }
                    return static_cast<std::size_t>(transferred);
                }
                // Drain the cancelled overlapped operation before returning so stack-allocated OVERLAPPED stays valid.
                CancelIoEx(pipe_, &ov);
                (void)GetOverlappedResult(pipe_, &ov, &transferred, TRUE);
                return 0;
            }

            /// @brief Writes all `len` bytes from `buf` to the pipe in chunks up to 64 MiB.
            /// @param[in] buf Source byte buffer to transmit.
            /// @param[in] len Number of bytes to write.
            /// @throws std::runtime_error If the stream is closed, aborted, or `WriteFile` fails.
            void write_all(const std::uint8_t* buf, std::size_t len) override
            {
                std::size_t offset = 0;
                while (offset < len)
                {
                    if (closed_.load(std::memory_order_acquire))
                    {
                        throw std::runtime_error("Named Pipe stream is closed.");
                    }
                    const DWORD chunk =
                        static_cast<DWORD>(std::min<std::size_t>(len - offset, std::size_t{64} * 1024 * 1024));
                    ResetEvent(write_event_);
                    OVERLAPPED ov{};
                    ov.hEvent = write_event_;

                    DWORD written = 0;
                    const BOOL ok = WriteFile(pipe_, buf + offset, chunk, &written, &ov);
                    if (ok)
                    {
                        if (written == 0)
                        {
                            throw std::runtime_error("Named Pipe write returned 0 bytes.");
                        }
                        offset += static_cast<std::size_t>(written);
                        continue;
                    }
                    const DWORD err = GetLastError();
                    if (err != ERROR_IO_PENDING)
                    {
                        throw std::runtime_error("WriteFile failed with error " + std::to_string(err));
                    }
                    HANDLE events[2] = {write_event_, close_event_};
                    const DWORD wait_rc = WaitForMultipleObjects(2, events, FALSE, INFINITE);
                    if (wait_rc != WAIT_OBJECT_0)
                    {
                        // Wait for cancellation completion so OVERLAPPED is not destroyed while in use by the kernel.
                        CancelIoEx(pipe_, &ov);
                        (void)GetOverlappedResult(pipe_, &ov, &written, TRUE);
                        throw std::runtime_error("Named Pipe write aborted due to close.");
                    }
                    if (!GetOverlappedResult(pipe_, &ov, &written, FALSE) || written == 0)
                    {
                        throw std::runtime_error("Named Pipe overlapped write failed.");
                    }
                    offset += static_cast<std::size_t>(written);
                }
            }

            /// @brief Idempotently marks the stream closed, signals waiters, and cancels pending pipe I/O.
            void close() noexcept override
            {
                if (closed_.exchange(true, std::memory_order_acq_rel))
                {
                    return;
                }
                SetEvent(close_event_);
                CancelIoEx(pipe_, nullptr);
            }

        private:
            /// @brief Owned Win32 Named Pipe handle.
            HANDLE pipe_;
            /// @brief Manual-reset event signaled when `close()` is called.
            HANDLE close_event_;
            /// @brief Manual-reset event backing overlapped `ReadFile` calls.
            HANDLE read_event_;
            /// @brief Manual-reset event backing overlapped `WriteFile` calls.
            HANDLE write_event_;
            /// @brief Atomic latch preventing new I/O and ensuring single close signaling.
            std::atomic<bool> closed_{false};
        };
#else
        /// @brief Computes the default POSIX Unix domain socket path for a host instance.
        /// @details Prefers `$XDG_RUNTIME_DIR/vivarium` when available, otherwise falls back to `/tmp/viv-<user>`.
        /// Truncates the package name to 12 characters to stay within `sockaddr_un::sun_path` limits.
        /// @param[in] package_name Contract package name used in the socket filename.
        /// @param[in] pid Host process ID.
        /// @param[in] instance_id Unique host instance identifier.
        /// @param[in] xdg_runtime_dir_override Optional Unix `XDG_RUNTIME_DIR` override.
        /// @return Full UTF-8 filesystem path for the Unix domain socket.
        std::string build_default_unix_socket_path(
            std::string_view package_name,
            int pid,
            std::string_view instance_id,
            const std::optional<std::string>& xdg_runtime_dir_override
        )
        {
            const std::string xdg = xdg_runtime_dir_override.has_value() ? *xdg_runtime_dir_override
                                                                         : internal::get_env_utf8("XDG_RUNTIME_DIR");
            std::filesystem::path base_dir;
            if (!xdg.empty() && std::filesystem::path(xdg).is_absolute() && std::filesystem::is_directory(xdg)
                && !std::filesystem::is_symlink(xdg))
            {
                base_dir = std::filesystem::path(xdg) / "vivarium";
            }
            else
            {
                base_dir = std::filesystem::path("/tmp") / ("viv-" + internal::current_username());
            }
            const std::string short_pkg(package_name.substr(0, std::min<std::size_t>(package_name.size(), 12)));
            return (
                base_dir / ("v_" + short_pkg + "_" + std::to_string(pid) + "_" + std::string(instance_id) + ".sock")
            )
                .string();
        }

        /// @brief POSIX Unix domain socket implementation of `internal::IByteStream`.
        /// @details Suppresses `SIGPIPE` using `SO_NOSIGPIPE` (macOS/BSD) or `MSG_NOSIGNAL` (Linux) and retries
        /// interrupted `recv`/`send` calls on `EINTR`.
        class UnixSocketStream final : public internal::IByteStream
        {
        public:
            /// @brief Takes ownership of a connected Unix domain socket file descriptor.
            /// @param[in] fd Connected socket file descriptor; closed on destruction.
            explicit UnixSocketStream(int fd) : fd_(fd)
            {
#    ifdef SO_NOSIGPIPE
                int one = 1;
                (void)::setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &one, static_cast<socklen_t>(sizeof(one)));
#    endif
            }

            /// @brief Shuts down and closes the owned socket file descriptor.
            ~UnixSocketStream() override
            {
                close();
                if (fd_ >= 0)
                {
                    ::close(fd_);
                    fd_ = -1;
                }
            }

            /// @brief Receives up to `max_bytes` from the socket, retrying on `EINTR`.
            /// @param[out] buf Destination buffer for received bytes.
            /// @param[in] max_bytes Maximum number of bytes to read into `buf`.
            /// @return Number of bytes read, or `0` on EOF, close, or socket error.
            std::size_t read_some(std::uint8_t* buf, std::size_t max_bytes) override
            {
                while (!closed_.load(std::memory_order_acquire))
                {
                    const ssize_t n = ::recv(fd_, buf, max_bytes, 0);
                    if (n > 0)
                    {
                        return static_cast<std::size_t>(n);
                    }
                    if (n == 0)
                    {
                        return 0;
                    }
                    if (errno == EINTR)
                    {
                        continue;
                    }
                    return 0;
                }
                return 0;
            }

            /// @brief Sends all `len` bytes from `buf` over the socket, retrying on `EINTR`.
            /// @param[in] buf Source byte buffer to transmit.
            /// @param[in] len Number of bytes to write.
            /// @throws std::runtime_error If the stream is closed or `send()` fails with a non-`EINTR` error.
            void write_all(const std::uint8_t* buf, std::size_t len) override
            {
                std::size_t offset = 0;
                int flags = 0;
#    ifdef MSG_NOSIGNAL
                flags = MSG_NOSIGNAL;
#    endif
                while (offset < len)
                {
                    if (closed_.load(std::memory_order_acquire))
                    {
                        throw std::runtime_error("Unix socket stream is closed.");
                    }
                    const ssize_t n = ::send(fd_, buf + offset, len - offset, flags);
                    if (n > 0)
                    {
                        offset += static_cast<std::size_t>(n);
                        continue;
                    }
                    if (n < 0 && errno == EINTR)
                    {
                        continue;
                    }
                    throw std::runtime_error(std::string("send() failed: ") + std::strerror(errno));
                }
            }

            /// @brief Idempotently marks the stream closed and shuts down both directions of the socket.
            void close() noexcept override
            {
                if (closed_.exchange(true, std::memory_order_acq_rel))
                {
                    return;
                }
                if (fd_ >= 0)
                {
                    (void)::shutdown(fd_, SHUT_RDWR);
                }
            }

        private:
            /// @brief Owned Unix domain socket file descriptor (`-1` after close).
            int fd_ = -1;
            /// @brief Atomic latch preventing new I/O and ensuring single shutdown.
            std::atomic<bool> closed_{false};
        };
#endif

        /// @brief Background idle timer that rolls back an abandoned interactive transaction.
        /// @details Tracks in-flight RPC calls inside the transaction so long-running commands do not falsely trigger
        /// an idle timeout while executing.
        class InteractiveTxWatchdog
        {
        public:
            /// @brief Constructs a watchdog for a single interactive transaction (not yet started).
            /// @param[in] tx_id Identifier of the guarded interactive transaction.
            /// @param[in] idle_timeout Maximum allowed idle duration with zero in-flight requests.
            /// @param[in] on_timeout Callback invoked once with `tx_id` when the transaction expires.
            InteractiveTxWatchdog(
                std::string tx_id,
                std::chrono::milliseconds idle_timeout,
                std::function<void(const std::string&)> on_timeout
            ) :
                tx_id_(std::move(tx_id)),
                idle_timeout_(clamp_timeout_ms(idle_timeout)),
                on_timeout_(std::move(on_timeout)),
                last_activity_ns_(now_ns())
            {
            }

            /// @brief Stops and joins the watchdog thread if still running.
            ~InteractiveTxWatchdog() { stop(); }

            /// @brief Returns the transaction ID monitored by this watchdog.
            /// @return Const reference to the monitored transaction ID string.
            [[nodiscard]] const std::string& tx_id() const noexcept { return tx_id_; }

            /// @brief Spawns the background polling thread for this watchdog.
            void start()
            {
                thread_ = std::thread([this] { run(); });
            }

            /// @brief Marks the start of an in-flight RPC request inside the transaction and refreshes activity time.
            void enter_activity() noexcept
            {
                in_flight_.fetch_add(1, std::memory_order_acq_rel);
                last_activity_ns_.store(now_ns(), std::memory_order_release);
            }

            /// @brief Refreshes activity time and marks completion of an in-flight RPC request inside the transaction.
            void exit_activity() noexcept
            {
                // Refresh timestamp before decrementing in_flight_ so the watchdog never sees zero in-flight with a
                // stale timestamp.
                last_activity_ns_.store(now_ns(), std::memory_order_release);
                in_flight_.fetch_sub(1, std::memory_order_acq_rel);
            }

            /// @brief Idempotently stops the watchdog and joins its thread when called from another thread.
            void stop() noexcept
            {
                if (stopped_.exchange(true, std::memory_order_acq_rel))
                {
                    if (thread_.joinable() && std::this_thread::get_id() != thread_.get_id())
                    {
                        thread_.join();
                    }
                    return;
                }
                cv_.notify_all();
                if (thread_.joinable() && std::this_thread::get_id() != thread_.get_id())
                {
                    thread_.join();
                }
            }

        private:
            /// @brief Returns the current monotonic steady-clock timestamp in nanoseconds.
            /// @return Steady-clock nanoseconds since epoch.
            static std::int64_t now_ns() noexcept
            {
                return std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()
                )
                    .count();
            }

            /// @brief Polls idle elapsed time and invokes `on_timeout_` at most once if the transaction expires.
            void run()
            {
                const auto timeout_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(idle_timeout_).count();
                const auto poll_step = std::min<std::chrono::milliseconds>(
                    std::chrono::milliseconds(50),
                    std::max<std::chrono::milliseconds>(std::chrono::milliseconds(10), idle_timeout_ / 4)
                );

                std::unique_lock<std::mutex> lock(mutex_);
                while (!stopped_.load(std::memory_order_acquire))
                {
                    cv_.wait_for(lock, poll_step, [this] { return stopped_.load(std::memory_order_acquire); });
                    if (stopped_.load(std::memory_order_acquire))
                    {
                        return;
                    }
                    if (in_flight_.load(std::memory_order_acquire) == 0)
                    {
                        const std::int64_t elapsed = now_ns() - last_activity_ns_.load(std::memory_order_acquire);
                        if (elapsed >= timeout_ns)
                        {
                            // Claim single-shot expiration before releasing mutex_ so stop() and timeout cannot both
                            // fire.
                            if (stopped_.exchange(true, std::memory_order_acq_rel))
                            {
                                return;
                            }
                            lock.unlock();
                            try
                            {
                                on_timeout_(tx_id_);
                            }
                            catch (...)
                            {
                                // Watchdog background thread must never let exceptions escape.
                            }
                            return;
                        }
                    }
                }
            }

            /// @brief Transaction identifier passed to `on_timeout_`.
            std::string tx_id_;
            /// @brief Configured idle timeout duration.
            std::chrono::milliseconds idle_timeout_;
            /// @brief Callback executed on idle expiration.
            std::function<void(const std::string&)> on_timeout_;
            /// @brief Monotonic timestamp in nanoseconds of the last observed activity.
            std::atomic<std::int64_t> last_activity_ns_;
            /// @brief Count of currently executing RPC requests scoped to this transaction.
            std::atomic<int> in_flight_{0};
            /// @brief Atomic flag coordinating one-shot stop/expiration.
            std::atomic<bool> stopped_{false};
            /// @brief Mutex paired with `cv_` for interruptible sleep intervals.
            std::mutex mutex_;
            /// @brief Condition variable used to wake the polling thread promptly on `stop()`.
            std::condition_variable cv_;
            /// @brief Background polling thread handle.
            std::thread thread_;
        };

    }  // namespace

    /// @brief Platform-specific IPC listener handles and teardown state for `VivariumHost`.
    struct VivariumHost::PlatformListener
    {
#ifdef _WIN32
        /// @brief Full UTF-16 Named Pipe path accepted by this host.
        std::wstring full_pipe_path;
        /// @brief Manual-reset event signaled to wake `accept_loop()` during `stop()`.
        HANDLE shutdown_event = nullptr;
        /// @brief Pre-created Named Pipe instance waiting for the next client connection.
        HANDLE pending_pipe = INVALID_HANDLE_VALUE;

        /// @brief Closes the pending pipe handle and shutdown event handle if still open.
        ~PlatformListener()
        {
            if (pending_pipe != INVALID_HANDLE_VALUE)
            {
                CloseHandle(pending_pipe);
                pending_pipe = INVALID_HANDLE_VALUE;
            }
            if (shutdown_event != nullptr)
            {
                CloseHandle(shutdown_event);
                shutdown_event = nullptr;
            }
        }
#else
        /// @brief Listening Unix domain socket file descriptor (`-1` when closed).
        int listen_fd = -1;
        /// @brief Non-blocking self-pipe (`[0]` read end, `[1]` write end) used to interrupt `poll()` on `stop()`.
        int wakeup_pipe[2]{-1, -1};
        /// @brief Filesystem path of the bound Unix domain socket.
        std::string socket_path;

        /// @brief Closes the wakeup self-pipe descriptors and listening socket descriptor if open.
        ~PlatformListener()
        {
            if (wakeup_pipe[0] >= 0)
            {
                ::close(wakeup_pipe[0]);
                wakeup_pipe[0] = -1;
            }
            if (wakeup_pipe[1] >= 0)
            {
                ::close(wakeup_pipe[1]);
                wakeup_pipe[1] = -1;
            }
            if (listen_fd >= 0)
            {
                ::close(listen_fd);
                listen_fd = -1;
            }
        }
#endif
    };

    /// @brief Per-connection session state, synchronization primitives, and active transaction tracking.
    /// @details Lock ordering invariant: never hold `tx_mutex` while acquiring `tx_gate_mutex_`, and never hold
    /// `sessions_mutex_` while invoking `cleanup_session()` or writing frames.
    struct VivariumHost::ClientSession
    {
        /// @brief Random hexadecimal identifier uniquely identifying this client session.
        std::string session_id;
        /// @brief Underlying bidirectional IPC byte stream for LSP-framed JSON-RPC traffic.
        std::shared_ptr<internal::IByteStream> stream;
        /// @brief Whether `close_stream()` should close `stream` (false for caller-owned streams in
        /// `run_stream_session()`).
        bool owns_stream = true;
        /// @brief True once `rpc.handshake` succeeded (or when handshake was bypassed for embedded streams).
        std::atomic<bool> is_authenticated{false};
        /// @brief True when this session has been incremented in `authenticated_session_count_`.
        bool counted_as_authenticated = false;
        /// @brief True when the session thread exited before `register_and_run_session` emplaced its handle.
        bool thread_exited_early = false;
        /// @brief One-shot latch guaranteeing `cleanup_session()` runs at most once per session.
        std::atomic<bool> cleaned_up{false};

        /// @brief Serializes outbound frame writes onto `stream`.
        std::mutex write_mutex;

        /// @brief Guards `active_requests` for fast-path `$/cancelRequest` lookup and registration.
        std::mutex req_mutex;
        /// @brief Map from type-tagged request ID key to the cancellation source for each executing request.
        std::unordered_map<std::string, std::shared_ptr<CancellationSource>> active_requests;

        /// @brief Guards `active_transactions`, `timed_out_tx_id`, and `tx_watchdog`.
        std::mutex tx_mutex;
        /// @brief Open interactive transaction scopes owned by this session, keyed by transaction ID.
        std::unordered_map<std::string, std::unique_ptr<ITransactionScope>> active_transactions;
        /// @brief ID of the most recent interactive transaction rolled back by the idle watchdog, if any.
        std::string timed_out_tx_id;
        /// @brief Idle-timeout watchdog currently monitoring this session's interactive transaction, if active.
        std::shared_ptr<InteractiveTxWatchdog> tx_watchdog;

        /// @brief Initializes a client session wrapper around a transport stream.
        /// @param[in] id Unique session identifier.
        /// @param[in] s Byte stream used for reading requests and writing responses/events.
        /// @param[in] owns True if the session should close `s` on teardown.
        /// @param[in] authenticated Initial authentication state.
        ClientSession(std::string id, std::shared_ptr<internal::IByteStream> s, bool owns, bool authenticated) :
            session_id(std::move(id)),
            stream(std::move(s)),
            owns_stream(owns),
            is_authenticated(authenticated)
        {
        }

        /// @brief Writes a single LSP-framed UTF-8 JSON payload under `write_mutex`.
        /// @param[in] utf8_json Serialized JSON-RPC message body.
        void send_frame(std::string_view utf8_json)
        {
            std::scoped_lock lock(write_mutex);
            internal::write_lsp_frame(*stream, utf8_json);
        }

        /// @brief Closes owned streams or aborts non-owned abortable streams.
        void close_stream() const noexcept
        {
            if (stream != nullptr)
            {
                if (owns_stream)
                {
                    stream->close();
                }
                else
                {
                    stream->abort();
                }
            }
        }

        /// @brief Atomically detaches and returns the active watchdog (optionally matching `tx_id`).
        /// @param[in] tx_id Optional transaction ID filter; empty matches any active watchdog.
        /// @return Detached watchdog pointer to be stopped outside `tx_mutex`, or `nullptr` if none matched.
        std::shared_ptr<InteractiveTxWatchdog> take_watchdog(std::string_view tx_id = {})
        {
            std::scoped_lock lock(tx_mutex);
            if (!tx_watchdog)
            {
                return nullptr;
            }
            if (!tx_id.empty() && tx_watchdog->tx_id() != tx_id)
            {
                return nullptr;
            }
            auto w = std::move(tx_watchdog);
            tx_watchdog.reset();
            return w;
        }

        /// @brief Returns a copy of `timed_out_tx_id` under `tx_mutex`.
        /// @return ID of the timed-out interactive transaction, or an empty string if none.
        std::string get_timed_out_tx_id()
        {
            std::scoped_lock lock(tx_mutex);
            return timed_out_tx_id;
        }

        /// @brief Records the ID of a timed-out interactive transaction under `tx_mutex`.
        /// @param[in] tx_id Transaction ID that expired while idle.
        void set_timed_out_tx_id(std::string tx_id)
        {
            std::scoped_lock lock(tx_mutex);
            timed_out_tx_id = std::move(tx_id);
        }
    };

    /// @brief Constructs a `VivariumHost` bound to the given contract and options.
    /// @details Generates a random 6-byte instance ID and a 32-byte auth token when no custom token is provided.
    /// @param[in] contract RPC contract describing commands, queries, events, and transaction hooks.
    /// @param[in] options Host configuration options (endpoint, token, frame/queue limits, timeouts, dispatcher).
    /// @throws std::invalid_argument If `max_pending_requests_per_session` or `max_frame_bytes` is zero.
    VivariumHost::VivariumHost(Contract contract, VivariumHostOptions options) :
        contract_(std::move(contract)),
        options_(std::move(options)),
        instance_id_(internal::random_hex_bytes(6)),
        auth_token_(
            (options_.custom_auth_token.has_value() && !options_.custom_auth_token->empty())
                ? *options_.custom_auth_token
                : internal::random_hex_bytes(32)
        ),
        shared_memory_(
            options_.shared_memory_directory,
            /*prefer_windows_named_mappings=*/true,
            options_.max_shared_memory_bytes_per_session,
            options_.max_total_shared_memory_bytes,
            [this](const std::string& msg, const std::optional<std::string>& sid)
    { emit_diagnostic(DiagnosticSeverity::warning, DiagnosticCategory::quota, msg, sid); },
            options_.xdg_runtime_dir_override
        ),
        shutdown_cts_(std::make_shared<CancellationSource>())
    {
        if (options_.max_pending_requests_per_session == 0)
        {
            throw std::invalid_argument("max_pending_requests_per_session must be positive.");
        }
        if (options_.max_frame_bytes == 0)
        {
            throw std::invalid_argument("max_frame_bytes must be positive.");
        }
    }

    /// @brief Returns the number of accepted session threads currently tracked (active plus pending reap).
    /// @return Total tracked session thread count.
    std::size_t VivariumHost::tracked_session_thread_count() const noexcept
    {
        std::scoped_lock lock(sessions_mutex_);
        return active_session_threads_.size() + finished_session_threads_.size();
    }

    /// @brief Joins and removes session threads that have already exited.
    void VivariumHost::reap_finished_session_threads() noexcept
    {
        std::vector<std::thread> to_join;
        {
            std::scoped_lock lock(sessions_mutex_);
            if (finished_session_threads_.empty())
            {
                return;
            }
            to_join.swap(finished_session_threads_);
        }
        for (std::thread& t : to_join)
        {
            if (t.joinable() && std::this_thread::get_id() != t.get_id())
            {
                t.join();
            }
        }
    }

    /// @brief Invokes the configured diagnostic callback without allowing exceptions to escape.
    /// @param[in] severity Event severity level.
    /// @param[in] category Originating subsystem category.
    /// @param[in] message Human-readable diagnostic text.
    /// @param[in] session_id Optional associated session identifier.
    void VivariumHost::emit_diagnostic(
        DiagnosticSeverity severity,
        DiagnosticCategory category,
        std::string message,
        std::optional<std::string> session_id
    ) const noexcept
    {
        if (!options_.on_diagnostic)
        {
            return;
        }
        try
        {
            options_.on_diagnostic(DiagnosticEvent{severity, category, std::move(message), std::move(session_id)});
        }
        catch (...)
        {
            // Host diagnostics must never disrupt RPC processing or teardown.
        }
    }

    /// @brief Destroys the host after calling `stop()` to tear down listeners, sessions, and shared memory.
    VivariumHost::~VivariumHost()
    {
        stop();
    }

    /// @brief Binds the platform IPC listener, optionally registers session discovery metadata, and starts
    /// `accept_loop()`.
    /// @details On Windows, pre-creates an overlapped current-user Named Pipe before spawning the accept thread.
    /// On POSIX, creates a mode-`0600` Unix domain socket in a secure directory alongside a non-blocking wakeup pipe.
    /// @throws std::runtime_error If already started/stopped or if OS listener/socket setup fails.
    void VivariumHost::start()
    {
        if (stopped_.load(std::memory_order_acquire))
        {
            throw std::runtime_error("VivariumHost has already been stopped.");
        }
        if (started_.exchange(true, std::memory_order_acq_rel))
        {
            throw std::runtime_error("VivariumHost is already started.");
        }

        const int pid = internal::current_process_id();
        listener_ = std::make_unique<PlatformListener>();

        // Roll back OS listeners, socket files, and state if any later startup step throws.
        struct StartRollbackGuard
        {
            VivariumHost* self;
            bool committed = false;

            ~StartRollbackGuard() noexcept
            {
                if (!committed)
                {
#ifndef _WIN32
                    if (self->listener_ != nullptr && !self->listener_->socket_path.empty())
                    {
                        (void)::unlink(self->listener_->socket_path.c_str());
                    }
#endif
                    self->listener_.reset();
                    self->endpoint_.clear();
                    self->session_file_path_.clear();
                    self->started_.store(false, std::memory_order_release);
                }
            }
        } rollback{this, false};

#ifdef _WIN32
        std::string pipe_name = extract_windows_pipe_name(options_.custom_endpoint);
        if (pipe_name.empty())
        {
            pipe_name = "vivarium_" + contract_.package_name() + "_" + std::to_string(pid) + "_" + instance_id_;
        }
        endpoint_ = R"(\\.\pipe\)" + pipe_name;
        listener_->full_pipe_path = internal::utf8_to_wide(endpoint_);
        listener_->shutdown_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (listener_->shutdown_event == nullptr)
        {
            throw std::runtime_error("CreateEventW failed for host shutdown event.");
        }
        listener_->pending_pipe = create_current_user_named_pipe(listener_->full_pipe_path);
#else
        const bool is_custom = options_.custom_endpoint.has_value() && !options_.custom_endpoint->empty();
        const std::string sock_path = is_custom
            ? *options_.custom_endpoint
            : build_default_unix_socket_path(
                  contract_.package_name(), pid, instance_id_, options_.xdg_runtime_dir_override
              );
        const std::filesystem::path parent_dir = std::filesystem::path(sock_path).parent_path();
        if (!parent_dir.empty())
        {
            if (is_custom)
            {
                std::filesystem::create_directories(parent_dir);
            }
            else
            {
                internal::ensure_secure_directory(parent_dir.string());
            }
        }
        // Remove any stale socket file or dangling symlink left behind by a crashed host instance.
        internal::delete_socket_or_broken_symlink_if_exists(sock_path);

        if (::pipe(listener_->wakeup_pipe) != 0)
        {
            throw std::runtime_error(std::string("pipe() failed for wakeup pipe: ") + std::strerror(errno));
        }
        for (int fd : listener_->wakeup_pipe)
        {
            const int flags = ::fcntl(fd, F_GETFL, 0);
            if (flags >= 0)
            {
                (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
            }
            (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
        }

        const int listen_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (listen_fd < 0)
        {
            throw std::runtime_error(std::string("socket(AF_UNIX) failed: ") + std::strerror(errno));
        }
        // Prevent child processes spawned by ProcessSupervisor from inheriting the listening socket.
        (void)::fcntl(listen_fd, F_SETFD, FD_CLOEXEC);
        // Tighten socket permissions before bind() when supported to avoid a brief world-accessible window.
        internal::try_fchmod_socket_before_bind(listen_fd);

        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (sock_path.size() >= sizeof(addr.sun_path))
        {
            ::close(listen_fd);
            throw std::runtime_error("Unix domain socket path exceeds sun_path limit: " + sock_path);
        }
        std::memcpy(addr.sun_path, sock_path.c_str(), sock_path.size() + 1);
        if (::bind(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), static_cast<socklen_t>(sizeof(addr))) != 0)
        {
            const int err = errno;
            ::close(listen_fd);
            throw std::runtime_error(std::string("bind() failed: ") + std::strerror(err));
        }
        (void)::chmod(sock_path.c_str(), 0600);
        if (::listen(listen_fd, 64) != 0)
        {
            const int err = errno;
            ::close(listen_fd);
            (void)::unlink(sock_path.c_str());
            throw std::runtime_error(std::string("listen() failed: ") + std::strerror(err));
        }
        listener_->listen_fd = listen_fd;
        listener_->socket_path = sock_path;
        endpoint_ = sock_path;
#endif

        if (options_.enable_session_discovery)
        {
            SessionInfo info{
                pid, instance_id_, contract_.package_name(),
#ifdef _WIN32
                "named_pipe",
#else
                "unix_socket",
#endif
                endpoint_, auth_token_, options_.window_title, SessionRegistry::format_utc_now_iso8601()
            };
            session_file_path_ = SessionRegistry::register_session(
                contract_.app_folder_name(), info, options_.session_discovery_base_directory,
                options_.xdg_runtime_dir_override
            );
        }

        accept_thread_ = std::thread([this] { accept_loop(); });
        rollback.committed = true;
    }

    /// @brief Idempotently stops the host, closes active sessions, joins threads, and disposes shared memory.
    /// @details Cancels `shutdown_cts_`, unregisters discovery metadata, wakes the accept thread, closes session
    /// streams outside `sessions_mutex_`, joins all worker threads, and guarantees session cleanup.
    void VivariumHost::stop() noexcept
    {
        if (stopping_.exchange(true, std::memory_order_acq_rel))
        {
            return;
        }
        try
        {
            shutdown_cts_->cancel();

            if (!session_file_path_.empty())
            {
                std::error_code ec;
                std::filesystem::remove(internal::path_from_utf8(session_file_path_), ec);
            }

#ifdef _WIN32
            if (listener_ != nullptr && listener_->shutdown_event != nullptr)
            {
                SetEvent(listener_->shutdown_event);
            }
#else
            if (listener_ != nullptr)
            {
                if (listener_->wakeup_pipe[1] >= 0)
                {
                    const char b = 'x';
                    const ssize_t wake_rc = ::write(listener_->wakeup_pipe[1], &b, 1);
                    (void)wake_rc;
                }
                if (!listener_->socket_path.empty())
                {
                    (void)::unlink(listener_->socket_path.c_str());
                }
            }
#endif

            if (accept_thread_.joinable() && std::this_thread::get_id() != accept_thread_.get_id())
            {
                accept_thread_.join();
            }

            // Snapshot active sessions before closing streams so close() never runs while holding sessions_mutex_.
            std::vector<std::shared_ptr<ClientSession>> active_sessions;
            {
                std::scoped_lock lock(sessions_mutex_);
                for (const auto& [_, s] : sessions_)
                {
                    active_sessions.push_back(s);
                }
            }
            for (const auto& s : active_sessions)
            {
                s->close_stream();
            }

            std::vector<std::thread> threads_to_join;
            {
                std::scoped_lock lock(sessions_mutex_);
                threads_to_join.swap(finished_session_threads_);
                for (auto& [_, t] : active_session_threads_)
                {
                    threads_to_join.push_back(std::move(t));
                }
                active_session_threads_.clear();
            }
            for (std::thread& t : threads_to_join)
            {
                if (t.joinable() && std::this_thread::get_id() != t.get_id())
                {
                    t.join();
                }
            }

            // Wait for any external run_stream_session() callers to finish cleanup before disposing shared memory.
            {
                std::unique_lock<std::mutex> lock(sessions_mutex_);
                external_sessions_cv_.wait(lock, [this] { return active_external_sessions_ == 0u; });
            }

            // Ensure any session still pending cleanup (e.g., external stream sessions) is torn down.
            for (const auto& s : active_sessions)
            {
                cleanup_session(s);
            }

            stopped_.store(true, std::memory_order_release);
            shared_memory_.dispose();
            listener_.reset();
        }
        catch (...)
        {
            // Swallow errors during noexcept shutdown.
            stopped_.store(true, std::memory_order_release);
        }
    }

    /// @brief Serves a single RPC session synchronously over a caller-owned byte stream.
    /// @details Links `ct` with `shutdown_cts_` so either caller cancellation or host shutdown terminates the loop.
    /// @param[in] stream Non-null byte stream for reading requests and writing responses; not closed by the host.
    /// @param[in] require_handshake When true, requires `rpc.handshake` before dispatching other methods.
    /// @param[in] ct External cancellation token for stopping this stream session.
    /// @throws std::invalid_argument If `stream` is null.
    /// @throws std::runtime_error If the host is already stopping.
    void VivariumHost::run_stream_session(
        std::shared_ptr<internal::IByteStream> stream, bool require_handshake, const CancellationToken& ct
    )
    {
        if (!stream)
        {
            throw std::invalid_argument("stream must not be null.");
        }
        if (stopping_.load(std::memory_order_acquire))
        {
            throw std::runtime_error("VivariumHost is stopping.");
        }

        auto session = std::make_shared<ClientSession>(
            internal::random_hex_bytes(16), std::move(stream),
            /*owns=*/false,
            /*authenticated=*/!require_handshake
        );
        // Combine host shutdown cancellation with caller-supplied token cancellation.
        auto linked = CancellationSource::create_linked(shutdown_cts_->token());
        std::weak_ptr<CancellationSource> weak_linked = linked;
        const std::uint64_t ct_reg_id = ct.register_callback_token([weak_linked]
        {
            if (auto locked = weak_linked.lock())
            {
                locked->cancel();
            }
        });

        struct ExternalRegGuard
        {
            VivariumHost* host;
            std::shared_ptr<ClientSession> sess;
            CancellationToken ext_ct;
            std::uint64_t ext_reg_id;
            bool registered = false;

            ~ExternalRegGuard() noexcept
            {
                if (ext_reg_id != 0)
                {
                    ext_ct.unregister_callback(ext_reg_id);
                }
                if (registered)
                {
                    {
                        std::scoped_lock lock(host->sessions_mutex_);
                        host->sessions_.erase(sess->session_id);
                    }
                    host->cleanup_session(sess);
                    {
                        std::scoped_lock lock(host->sessions_mutex_);
                        if (host->active_external_sessions_ > 0u)
                        {
                            --host->active_external_sessions_;
                        }
                    }
                    host->external_sessions_cv_.notify_all();
                }
            }
        } guard{this, session, ct, ct_reg_id, false};

        {
            std::scoped_lock lock(sessions_mutex_);
            if (stopping_.load(std::memory_order_acquire) || stopped_.load(std::memory_order_acquire))
            {
                throw std::runtime_error("VivariumHost is stopping.");
            }
            if (!require_handshake)
            {
                if (options_.max_concurrent_sessions > 0
                    && authenticated_session_count_ >= options_.max_concurrent_sessions)
                {
                    const std::string msg = "Maximum concurrent sessions limit ("
                        + std::to_string(options_.max_concurrent_sessions) + ") reached.";
                    emit_diagnostic(DiagnosticSeverity::warning, DiagnosticCategory::quota, msg, session->session_id);
                    throw RpcException(error_codes::unauthorized, msg);
                }
                session->counted_as_authenticated = true;
                ++authenticated_session_count_;
            }
            sessions_.emplace(session->session_id, session);
            ++active_external_sessions_;
            guard.registered = true;
        }

        run_session_loop(session, linked->token());
    }

    /// @brief Launches a supervised Python plugin script configured to connect to this active host.
    /// @param[in] script_path Path to the Python script to execute.
    /// @param[in] python_executable Optional path to the Python interpreter executable.
    /// @param[in] sdk_directory Optional directory added to the script's Python module search path.
    /// @param[in] arguments Extra CLI arguments forwarded to the script.
    /// @param[in] timeout Optional wall-clock execution timeout.
    /// @param[in] on_output Optional callback invoked for captured stdout/stderr chunks.
    /// @param[in] cancel_token Cancellation token used to terminate the child process early.
    /// @return Aggregated `ProcessResult` containing exit code, captured output, and timeout/cancel flags.
    /// @throws std::runtime_error If the host has not been started yet (empty endpoint).
    ProcessResult VivariumHost::run_script(
        std::string_view script_path,
        std::string_view python_executable,
        std::string_view sdk_directory,
        std::vector<std::string> arguments,
        std::optional<std::chrono::milliseconds> timeout,
        std::function<void(const ProcessOutput&)> on_output,
        CancellationToken cancel_token
    ) const
    {
        if (endpoint_.empty())
        {
            throw std::runtime_error("VivariumHost must be started before running supervised scripts.");
        }
        ScriptRunOptions opts;
        opts.env_prefix = contract_.env_prefix();
        opts.endpoint = endpoint_;
        opts.auth_token = auth_token_;
        opts.script_path = std::string(script_path);
        opts.python_executable = std::string(python_executable);
        opts.sdk_directory = std::string(sdk_directory);
        opts.arguments = std::move(arguments);
        opts.timeout = timeout;
        opts.on_output = std::move(on_output);
        opts.cancel_token = std::move(cancel_token);
        return ProcessSupervisor::run_script(opts);
    }

    /// @brief Broadcasts a pre-serialized JSON event payload to all authenticated sessions.
    /// @param[in] topic Non-empty event topic name.
    /// @param[in] raw_payload_json UTF-8 JSON text representing the event payload.
    /// @throws std::invalid_argument If @p topic is empty.
    /// @throws JsonParseException If @p raw_payload_json is not valid JSON.
    void VivariumHost::publish_raw_event_json(std::string_view topic, std::string_view raw_payload_json)
    {
        if (stopped_.load(std::memory_order_acquire))
        {
            return;
        }
        if (topic.empty())
        {
            throw std::invalid_argument("Event topic must not be empty.");
        }
        validate_json(raw_payload_json);
        auto is_json_ws = [](char ch) noexcept
        {
            return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
        };
        while (!raw_payload_json.empty() && is_json_ws(raw_payload_json.front()))
        {
            raw_payload_json.remove_prefix(1);
        }
        while (!raw_payload_json.empty() && is_json_ws(raw_payload_json.back()))
        {
            raw_payload_json.remove_suffix(1);
        }
        const std::string frame = build_raw_event_notification_json(topic, raw_payload_json);
        broadcast_event_frame(topic, frame);
    }

    /// @brief Broadcasts a pre-serialized `rpc.event` notification frame to all authenticated sessions.
    /// @param[in] topic Event topic name.
    /// @param[in] payload_json Serialized JSON payload value.
    void VivariumHost::publish_event_json(std::string_view topic, const JsonValue& payload_json)
    {
        const std::string frame = build_event_notification_json(topic, payload_json);
        broadcast_event_frame(topic, frame);
    }

    /// @brief Delivers a pre-built JSON-RPC notification frame to all authenticated client sessions.
    /// @details Snapshots target sessions under `sessions_mutex_` and writes outside the lock so slow clients do not
    /// block session registration or teardown.
    /// @param[in] topic Event topic name used for diagnostics.
    /// @param[in] frame Complete UTF-8 JSON notification payload.
    void VivariumHost::broadcast_event_frame(std::string_view topic, const std::string& frame)
    {
        std::vector<std::shared_ptr<ClientSession>> targets;
        {
            std::scoped_lock lock(sessions_mutex_);
            targets.reserve(sessions_.size());
            for (const auto& [_, s] : sessions_)
            {
                if (s->is_authenticated.load(std::memory_order_acquire))
                {
                    targets.push_back(s);
                }
            }
        }
        for (const auto& s : targets)
        {
            try
            {
                s->send_frame(frame);
            }
            catch (const std::exception& ex)
            {
                emit_diagnostic(
                    DiagnosticSeverity::warning, DiagnosticCategory::event_delivery,
                    "Failed to deliver event '" + std::string(topic) + "' to session '" + s->session_id
                        + "': " + ex.what(),
                    s->session_id
                );
            }
            catch (...)
            {
                emit_diagnostic(
                    DiagnosticSeverity::warning, DiagnosticCategory::event_delivery,
                    "Failed to deliver event '" + std::string(topic) + "' to session '" + s->session_id + "'.",
                    s->session_id
                );
            }
        }
    }

    /// @brief Continuously accepts incoming client IPC connections until `stop()` signals shutdown.
    /// @details On Windows, uses overlapped `ConnectNamedPipe` waiting on both connect and shutdown events and
    /// immediately pre-creates the next pipe instance. On POSIX, polls `listen_fd` and `wakeup_pipe[0]`.
    void VivariumHost::accept_loop()
    {
#ifdef _WIN32
        HANDLE connect_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (connect_event == nullptr)
        {
            return;
        }

        // Ensures the reusable connect event handle is released on every exit path.
        struct EventGuard
        {
            HANDLE ev;

            ~EventGuard() { CloseHandle(ev); }
        } ev_guard{connect_event};

        while (!stopping_.load(std::memory_order_acquire))
        {
            reap_finished_session_threads();
            HANDLE pipe = listener_->pending_pipe;
            listener_->pending_pipe = INVALID_HANDLE_VALUE;
            if (pipe == INVALID_HANDLE_VALUE)
            {
                try
                {
                    pipe = create_current_user_named_pipe(listener_->full_pipe_path);
                }
                catch (...)
                {
                    if (stopping_.load(std::memory_order_acquire))
                    {
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    continue;
                }
            }

            ResetEvent(connect_event);
            OVERLAPPED ov{};
            ov.hEvent = connect_event;
            const BOOL ok = ConnectNamedPipe(pipe, &ov);
            bool connected = false;
            if (ok)
            {
                connected = true;
            }
            else
            {
                const DWORD err = GetLastError();
                if (err == ERROR_PIPE_CONNECTED)
                {
                    // Client connected between CreateNamedPipeW and ConnectNamedPipe.
                    connected = true;
                }
                else if (err == ERROR_IO_PENDING)
                {
                    HANDLE wait_handles[2] = {connect_event, listener_->shutdown_event};
                    const DWORD wait_rc = WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
                    if (wait_rc == WAIT_OBJECT_0)
                    {
                        DWORD dummy = 0;
                        connected = GetOverlappedResult(pipe, &ov, &dummy, FALSE) != FALSE;
                    }
                    else
                    {
                        // Drain cancelled ConnectNamedPipe before closing the pipe and destroying stack OVERLAPPED.
                        CancelIoEx(pipe, &ov);
                        DWORD dummy = 0;
                        (void)GetOverlappedResult(pipe, &ov, &dummy, TRUE);
                        CloseHandle(pipe);
                        break;
                    }
                }
            }

            if (!connected)
            {
                CloseHandle(pipe);
                continue;
            }

            // Pre-create the next pipe instance right away to minimize gaps where clients see pipe-not-found.
            if (!stopping_.load(std::memory_order_acquire))
            {
                try
                {
                    listener_->pending_pipe = create_current_user_named_pipe(listener_->full_pipe_path);
                }
                catch (...)
                {
                }
            }

            if (stopping_.load(std::memory_order_acquire))
            {
                CloseHandle(pipe);
                break;
            }

            auto stream = std::make_shared<OverlappedPipeStream>(pipe);
            auto session = std::make_shared<ClientSession>(
                internal::random_hex_bytes(16), std::move(stream),
                /*owns=*/true,
                /*authenticated=*/false
            );
            register_and_run_session(session);
        }
#else
        while (!stopping_.load(std::memory_order_acquire))
        {
            reap_finished_session_threads();
            struct pollfd fds[2]{};
            fds[0].fd = listener_->listen_fd;
            fds[0].events = POLLIN;
            fds[1].fd = listener_->wakeup_pipe[0];
            fds[1].events = POLLIN;

            const int prc = ::poll(fds, 2, -1);
            if (prc < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                break;
            }
            if ((fds[1].revents & POLLIN) != 0 || stopping_.load(std::memory_order_acquire))
            {
                break;
            }
            if ((fds[0].revents & POLLIN) == 0)
            {
                continue;
            }

            const int client_fd = ::accept(listener_->listen_fd, nullptr, nullptr);
            if (client_fd < 0)
            {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    continue;
                }
                if (stopping_.load(std::memory_order_acquire))
                {
                    break;
                }
                continue;
            }
            // Prevent supervised child processes from inheriting authenticated client sockets.
            (void)::fcntl(client_fd, F_SETFD, FD_CLOEXEC);

            if (stopping_.load(std::memory_order_acquire))
            {
                ::close(client_fd);
                break;
            }

            auto stream = std::make_shared<UnixSocketStream>(client_fd);
            auto session = std::make_shared<ClientSession>(
                internal::random_hex_bytes(16), std::move(stream),
                /*owns=*/true,
                /*authenticated=*/false
            );
            register_and_run_session(session);
        }
#endif
    }

    /// @brief Registers an accepted session and launches its dedicated reader/worker thread.
    /// @details Closes the stream immediately if `stop()` raced with `accept_loop()`. Moves completed threads into
    /// `finished_session_threads_` so `accept_loop()` reaps disconnected session threads promptly.
    /// @param[in] session Newly accepted, unauthenticated client session.
    void VivariumHost::register_and_run_session(const std::shared_ptr<ClientSession>& session)
    {
        std::scoped_lock lock(sessions_mutex_);
        if (stopping_.load(std::memory_order_acquire))
        {
            session->close_stream();
            return;
        }
        const std::string sid = session->session_id;
        sessions_.emplace(sid, session);
        const CancellationToken shutdown_ct = shutdown_cts_->token();
        std::thread worker([this, session, shutdown_ct]
        {
            const std::string& sid = session->session_id;
            try
            {
                run_session_loop(session, shutdown_ct);
            }
            catch (...)
            {
            }
            // Erase from sessions_ before invoking cleanup_session() to avoid holding sessions_mutex_ during teardown.
            {
                std::scoped_lock inner_lock(sessions_mutex_);
                sessions_.erase(sid);
            }
            cleanup_session(session);
            // Retire this thread handle into finished_session_threads_ for reaping outside the lock.
            {
                std::scoped_lock inner_lock(sessions_mutex_);
                auto it = active_session_threads_.find(sid);
                if (it != active_session_threads_.end())
                {
                    finished_session_threads_.push_back(std::move(it->second));
                    active_session_threads_.erase(it);
                }
                else
                {
                    session->thread_exited_early = true;
                }
            }
        });
        if (session->thread_exited_early)
        {
            finished_session_threads_.push_back(std::move(worker));
        }
        else
        {
            active_session_threads_.emplace(sid, std::move(worker));
        }
    }

    /// @brief Reads LSP-framed JSON-RPC requests for a session and executes them sequentially on a worker thread.
    /// @details Separates the reader thread from the worker thread so `$/cancelRequest` notifications can cancel an
    /// in-flight request immediately without waiting behind the bounded request queue.
    /// @param[in,out] session Client session whose stream and request maps are driven by this loop.
    /// @param[in] session_ct Cancellation token tied to host shutdown and (for embedded streams) caller cancellation.
    void VivariumHost::run_session_loop(const std::shared_ptr<ClientSession>& session, CancellationToken session_ct)
    {
        auto session_loop_cts = CancellationSource::create_linked(session_ct);
        const CancellationToken loop_ct = session_loop_cts->token();

        std::mutex q_mutex;
        std::condition_variable q_not_empty;
        std::condition_variable q_not_full;
        std::deque<JsonObject> queue;
        bool queue_closed = false;

        // Dedicated worker preserves FIFO execution order while keeping the reader thread free for cancellation.
        std::thread worker([&]
        {
            while (true)
            {
                JsonObject req_obj;
                {
                    std::unique_lock<std::mutex> lock(q_mutex);
                    q_not_empty.wait(lock, [&] { return queue_closed || !queue.empty(); });
                    if (queue.empty())
                    {
                        return;
                    }
                    req_obj = std::move(queue.front());
                    queue.pop_front();
                    q_not_full.notify_one();
                }
                if (loop_ct.is_cancelled())
                {
                    return;
                }
                try
                {
                    process_queued_request(session, req_obj, loop_ct);
                }
                catch (...)
                {
                }
            }
        });

        // Optional handshake deadline watcher cancelling the session token and aborting the stream on timeout.
        std::mutex hs_mutex;
        std::condition_variable hs_cv;
        bool hs_done = session->is_authenticated.load(std::memory_order_acquire);
        std::thread hs_timer;
        if (!hs_done && options_.handshake_timeout.has_value()
            && *options_.handshake_timeout > std::chrono::milliseconds::zero())
        {
            const auto timeout_dur = clamp_timeout_ms(*options_.handshake_timeout);
            hs_timer = std::thread([this, session, session_loop_cts, timeout_dur, &hs_mutex, &hs_cv, &hs_done]
            {
                std::unique_lock<std::mutex> lock(hs_mutex);
                const bool finished = hs_cv.wait_for(lock, timeout_dur, [&] { return hs_done; });
                if (!finished && !session->is_authenticated.load(std::memory_order_acquire))
                {
                    emit_diagnostic(
                        DiagnosticSeverity::warning, DiagnosticCategory::handshake,
                        "Handshake timed out after " + std::to_string(timeout_dur.count()) + " ms.", session->session_id
                    );
                    session_loop_cts->cancel();
                    session->close_stream();
                }
            });
        }

        struct HsTimerGuard
        {
            std::mutex& m;
            std::condition_variable& cv;
            bool& done;
            std::thread& t;

            ~HsTimerGuard()
            {
                {
                    std::scoped_lock lock(m);
                    done = true;
                }
                cv.notify_all();
                if (t.joinable())
                {
                    t.join();
                }
            }
        } hs_guard{hs_mutex, hs_cv, hs_done, hs_timer};

        internal::LspFrameReader reader;
        try
        {
            while (!loop_ct.is_cancelled())
            {
                auto frame_opt = reader.read_frame(*session->stream, options_.max_frame_bytes);
                if (!frame_opt.has_value())
                {
                    break;
                }

                JsonValue doc;
                try
                {
                    doc = parse_json(*frame_opt);
                }
                catch (const JsonParseException& ex)
                {
                    emit_diagnostic(
                        DiagnosticSeverity::warning, DiagnosticCategory::protocol,
                        std::string("JSON parse error: ") + ex.what(), session->session_id
                    );
                    session->send_frame(build_error_response_json(
                        std::nullopt, error_codes::parse_error, std::string("Parse error: ") + ex.what()
                    ));
                    continue;
                }

                if (!doc.is_object())
                {
                    emit_diagnostic(
                        DiagnosticSeverity::warning, DiagnosticCategory::protocol,
                        "Received invalid JSON-RPC 2.0 request object.", session->session_id
                    );
                    session->send_frame(build_error_response_json(
                        std::nullopt, error_codes::invalid_request, "Invalid JSON-RPC 2.0 request object."
                    ));
                    continue;
                }
                const JsonObject& root = doc.as_object();
                const JsonValue* method_val = root.find("method");
                if (method_val == nullptr || !method_val->is_string())
                {
                    std::optional<JsonValue> bad_id;
                    if (const JsonValue* id_v = root.find("id"); id_v != nullptr)
                    {
                        bad_id = *id_v;
                    }
                    emit_diagnostic(
                        DiagnosticSeverity::warning, DiagnosticCategory::protocol,
                        "Received invalid JSON-RPC 2.0 request object.", session->session_id
                    );
                    session->send_frame(build_error_response_json(
                        bad_id, error_codes::invalid_request, "Invalid JSON-RPC 2.0 request object."
                    ));
                    continue;
                }

                const std::string& method = method_val->as_string();

                // Fast-path cancellation on the reader thread.
                if (method == "$/cancelRequest" || method == "rpc.cancel")
                {
                    if (const JsonValue* params_v = root.find("params"); params_v != nullptr && params_v->is_object())
                    {
                        if (const JsonValue* id_v = params_v->as_object().find("id"); id_v != nullptr)
                        {
                            const std::string key = format_request_id_key(*id_v);
                            std::shared_ptr<CancellationSource> cts;
                            // Copy the CancellationSource handle out before invoking cancel() outside req_mutex.
                            {
                                std::scoped_lock lock(session->req_mutex);
                                if (auto it = session->active_requests.find(key); it != session->active_requests.end())
                                {
                                    cts = it->second;
                                }
                            }
                            if (cts)
                            {
                                cts->cancel();
                            }
                        }
                    }
                    continue;
                }

                // Enforce rpc.handshake before queuing any other request.
                if (!session->is_authenticated.load(std::memory_order_acquire))
                {
                    if (!handle_handshake(session, method, root))
                    {
                        break;
                    }
                    {
                        std::scoped_lock lock(hs_mutex);
                        hs_done = true;
                    }
                    hs_cv.notify_all();
                    continue;
                }

                // Apply backpressure when the per-session request queue reaches max_pending_requests_per_session.
                {
                    std::unique_lock<std::mutex> lock(q_mutex);
                    q_not_full.wait(lock, [&] {
                        return session_ct.is_cancelled() || queue_closed
                            || queue.size() < options_.max_pending_requests_per_session;
                    });
                    if (session_ct.is_cancelled() || queue_closed)
                    {
                        break;
                    }
                    queue.push_back(root);
                }
                q_not_empty.notify_one();
            }
        }
        catch (const internal::LspProtocolException& ex)
        {
            emit_diagnostic(
                DiagnosticSeverity::error, DiagnosticCategory::protocol, std::string("Invalid RPC frame: ") + ex.what(),
                session->session_id
            );
            try
            {
                session->send_frame(build_error_response_json(std::nullopt, error_codes::invalid_request, ex.what()));
            }
            catch (...)
            {
            }
        }
        catch (...)
        {
        }

        // Signal worker shutdown and wake waiters on both ends of the bounded queue before joining.
        {
            std::scoped_lock lock(q_mutex);
            queue_closed = true;
        }
        q_not_empty.notify_all();
        q_not_full.notify_all();
        if (worker.joinable())
        {
            worker.join();
        }
    }

    /// @brief Authenticates an unauthenticated session via `rpc.handshake` using constant-time token comparison.
    /// @details Rejects any method other than `rpc.handshake` or any mismatched token with
    /// `error_codes::unauthorized` and returns `false` so the reader loop closes the connection.
    /// @param[in,out] session Session being authenticated.
    /// @param[in] method JSON-RPC method name from the incoming request.
    /// @param[in] root Parsed JSON-RPC request object containing optional `id` and `params.token`.
    /// @return `true` if authentication succeeded and the session may proceed; `false` to terminate the session.
    bool VivariumHost::handle_handshake(
        const std::shared_ptr<ClientSession>& session, std::string_view method, const JsonObject& root
    )
    {
        const JsonValue* id_ptr = root.find("id");
        std::optional<JsonValue> id_val = id_ptr != nullptr ? std::optional<JsonValue>(*id_ptr) : std::nullopt;

        if (method != "rpc.handshake")
        {
            emit_diagnostic(
                DiagnosticSeverity::warning, DiagnosticCategory::handshake,
                "Unauthenticated call to '" + std::string(method) + "' rejected.", session->session_id
            );
            if (id_val.has_value())
            {
                session->send_frame(build_error_response_json(
                    id_val, error_codes::unauthorized, "Session is not authenticated. Call 'rpc.handshake' first."
                ));
            }
            return false;
        }

        std::string provided_token;
        if (const JsonValue* params_v = root.find("params"); params_v != nullptr && params_v->is_object())
        {
            if (const JsonValue* tok_v = params_v->as_object().find("token"); tok_v != nullptr && tok_v->is_string())
            {
                provided_token = tok_v->as_string();
            }
        }

        if (!internal::constant_time_token_equals(auth_token_, provided_token))
        {
            emit_diagnostic(
                DiagnosticSeverity::warning, DiagnosticCategory::handshake,
                "Invalid authentication token during rpc.handshake.", session->session_id
            );
            if (id_val.has_value())
            {
                session->send_frame(
                    build_error_response_json(id_val, error_codes::unauthorized, "Invalid authentication token.")
                );
            }
            return false;
        }

        bool quota_exceeded = false;
        {
            std::scoped_lock lock(sessions_mutex_);
            if (options_.max_concurrent_sessions > 0
                && authenticated_session_count_ >= options_.max_concurrent_sessions)
            {
                quota_exceeded = true;
            }
            else
            {
                session->counted_as_authenticated = true;
                ++authenticated_session_count_;
                session->is_authenticated.store(true, std::memory_order_release);
            }
        }
        if (quota_exceeded)
        {
            const std::string msg =
                "Maximum concurrent sessions limit (" + std::to_string(options_.max_concurrent_sessions) + ") reached.";
            emit_diagnostic(DiagnosticSeverity::warning, DiagnosticCategory::quota, msg, session->session_id);
            if (id_val.has_value())
            {
                session->send_frame(build_error_response_json(id_val, error_codes::unauthorized, msg));
            }
            return false;
        }
        if (id_val.has_value())
        {
            JsonObject result;
            result.set("protocolVersion", std::string(protocol_version));
            result.set("packageName", contract_.package_name());
            result.set("hostPid", static_cast<std::int64_t>(internal::current_process_id()));
            if (options_.window_title.has_value())
            {
                result.set("windowTitle", *options_.window_title);
            }
            session->send_frame(build_success_response_json(*id_val, JsonValue(std::move(result))));
        }
        return true;
    }

    /// @brief Registers a per-request cancellation source, dispatches one queued RPC request, and sends its response.
    /// @details Scopes `SharedMemoryArena::ScopedSessionOwner` to this call so any shared-memory leases minted during
    /// execution are attributed to `session->session_id` for automatic cleanup on disconnect.
    /// @param[in,out] session Authenticated client session executing the request.
    /// @param[in] root Parsed JSON-RPC request object.
    /// @param[in] session_ct Parent cancellation token for the session.
    void VivariumHost::process_queued_request(
        const std::shared_ptr<ClientSession>& session, const JsonObject& root, const CancellationToken& session_ct
    )
    {
        const std::string& method = root.at("method").as_string();
        const JsonValue* id_ptr = root.find("id");
        std::optional<JsonValue> id_val = id_ptr != nullptr ? std::optional<JsonValue>(*id_ptr) : std::nullopt;
        std::optional<JsonValue> params_opt;
        if (const JsonValue* p = root.find("params"); p != nullptr && !p->is_null())
        {
            params_opt = *p;
        }

        auto req_cts = CancellationSource::create_linked(session_ct);
        std::optional<std::string> req_key;
        if (id_val.has_value())
        {
            req_key = format_request_id_key(*id_val);
            std::scoped_lock lock(session->req_mutex);
            session->active_requests[*req_key] = req_cts;
        }

        // Always unregister the request ID key even if dispatch throws.
        struct ReqGuard
        {
            std::shared_ptr<ClientSession> sess;
            std::optional<std::string> key;

            ~ReqGuard()
            {
                if (key.has_value())
                {
                    std::scoped_lock lock(sess->req_mutex);
                    sess->active_requests.erase(*key);
                }
            }
        } req_guard{session, req_key};

        try
        {
            SharedMemoryArena::ScopedSessionOwner shm_scope(session->session_id);
            std::optional<JsonValue> result = execute_rpc_method(session, method, params_opt, req_cts->token());
            if (id_val.has_value())
            {
                session->send_frame(build_success_response_json(*id_val, result));
            }
        }
        catch (const OperationCancelledException&)
        {
            if (id_val.has_value() && !session_ct.is_cancelled())
            {
                session->send_frame(build_error_response_json(
                    id_val, error_codes::operation_cancelled, "Request '" + method + "' was cancelled."
                ));
            }
        }
        catch (const RpcException& rpc_ex)
        {
            if (id_val.has_value())
            {
                session->send_frame(
                    build_error_response_json(id_val, rpc_ex.error_code(), rpc_ex.what(), rpc_ex.error_data())
                );
            }
        }
        catch (const std::exception& ex)
        {
            if (id_val.has_value() && !session_ct.is_cancelled())
            {
                session->send_frame(build_error_response_json(id_val, error_codes::internal_error, ex.what()));
            }
        }
    }

    /// @brief Routes built-in `rpc.*` control methods and user contract commands/queries under transaction gating.
    /// @details Built-in metadata/control calls (`rpc.ping`, `rpc.schema`, `rpc.shm.release`) bypass the transaction
    /// gate. Interactive transactions (`rpc.tx.begin`/`commit`/`rollback`) transfer gate ownership to the session and
    /// arm an optional `InteractiveTxWatchdog`. Requests issued by the owning session refresh watchdog activity instead
    /// of re-acquiring the gate.
    /// @param[in,out] session Authenticated client session issuing the call.
    /// @param[in] method JSON-RPC method name.
    /// @param[in] params_opt Optional non-null JSON `params` payload.
    /// @param[in] ct Request-scoped cancellation token.
    /// @return Optional JSON result value (serialized as `null` when empty).
    /// @throws InvalidParamsException If required parameters such as `leaseId`, `txId`, or batch params are missing.
    /// @throws TransactionAbortedException If an interactive transaction timed out, already exists, or is unknown.
    std::optional<JsonValue> VivariumHost::execute_rpc_method(
        const std::shared_ptr<ClientSession>& session,
        std::string_view method,
        const std::optional<JsonValue>& params_opt,
        const CancellationToken& ct
    )
    {
        if (method == "rpc.ping")
        {
            JsonObject info;
            info.set("protocolVersion", std::string(protocol_version));
            info.set("packageName", contract_.package_name());
            info.set("hostPid", static_cast<std::int64_t>(internal::current_process_id()));
            if (options_.window_title.has_value())
            {
                info.set("windowTitle", *options_.window_title);
            }
            return JsonValue(std::move(info));
        }

        if (method == "rpc.schema")
        {
            return parse_json(contract_.schema_json());
        }

        if (method == "rpc.shm.release")
        {
            if (!params_opt.has_value() || !params_opt->is_object())
            {
                throw InvalidParamsException("Missing leaseId.");
            }
            const JsonValue* lease_v = params_opt->as_object().find("leaseId");
            if (lease_v == nullptr || !lease_v->is_string())
            {
                throw InvalidParamsException("Missing leaseId.");
            }
            const bool released = shared_memory_.release_for_session(lease_v->as_string(), session->session_id);
            JsonObject res;
            res.set("released", released);
            return JsonValue(std::move(res));
        }

        if (method == "rpc.batch_transaction")
        {
            if (!params_opt.has_value() || !params_opt->is_object())
            {
                throw InvalidParamsException("Missing batch_transaction parameters.");
            }
            const JsonObject batch_params = params_opt->as_object();
            auto execute = [&]() -> JsonValue
            {
                JsonValue res;
                run_on_dispatcher([&] { res = execute_batch_transaction_core(batch_params, ct); });
                return res;
            };

            const std::string timed_out_id = session->get_timed_out_tx_id();
            if (!timed_out_id.empty())
            {
                throw TransactionAbortedException(
                    "Interactive transaction '" + timed_out_id + "' timed out while idle and was rolled back."
                );
            }

            // Re-enter without waiting if this session already owns the transaction gate via rpc.tx.begin.
            bool owns_gate = false;
            {
                std::scoped_lock lock(tx_gate_mutex_);
                owns_gate = (tx_owner_session_id_ == session->session_id);
            }
            if (owns_gate)
            {
                std::shared_ptr<InteractiveTxWatchdog> wd;
                {
                    std::scoped_lock lock(session->tx_mutex);
                    wd = session->tx_watchdog;
                }
                if (wd)
                    wd->enter_activity();

                struct ActivityGuard
                {
                    std::shared_ptr<InteractiveTxWatchdog> w;

                    ~ActivityGuard()
                    {
                        if (w)
                            w->exit_activity();
                    }
                } ag{wd};

                return execute();
            }

            acquire_tx_gate(ct);

            struct GateGuard
            {
                VivariumHost* host;

                ~GateGuard() { host->release_tx_gate(); }
            } gg{this};

            return execute();
        }

        if (method == "rpc.tx.begin")
        {
            {
                std::scoped_lock lock(tx_gate_mutex_);
                if (tx_owner_session_id_ == session->session_id)
                {
                    throw TransactionAbortedException("An interactive transaction is already active for this session.");
                }
            }
            std::string label = "Interactive Transaction";
            if (params_opt.has_value() && params_opt->is_object())
            {
                if (const JsonValue* lv = params_opt->as_object().find("label"); lv != nullptr && lv->is_string())
                {
                    label = lv->as_string();
                }
            }

            // Hold the global gate across begin_transaction() and transfer ownership to session_id once created.
            acquire_tx_gate(ct);
            bool transferred = false;
            const std::string tx_id = internal::random_hex_bytes(16);
            std::unique_ptr<ITransactionScope> acquired_scope;
            try
            {
                run_on_dispatcher([&]
                {
                    acquired_scope = contract_.begin_transaction(label, ct);
                    // Update session->tx_mutex before tx_gate_mutex_ so the two locks are never nested.
                    {
                        std::scoped_lock lock(session->tx_mutex);
                        session->timed_out_tx_id.clear();
                        session->active_transactions[tx_id] = std::move(acquired_scope);
                    }
                    {
                        std::scoped_lock lock(tx_gate_mutex_);
                        tx_owner_session_id_ = session->session_id;
                    }
                    transferred = true;

                    if (options_.interactive_transaction_timeout.has_value()
                        && *options_.interactive_transaction_timeout > std::chrono::milliseconds::zero())
                    {
                        auto wd = std::make_shared<InteractiveTxWatchdog>(
                            tx_id, *options_.interactive_transaction_timeout,
                            [this, session](const std::string& timed_out_tx_id)
                        {
                            try
                            {
                                handle_interactive_tx_timeout(session, timed_out_tx_id);
                            }
                            catch (...)
                            {
                                // Watchdog background thread must never let exceptions escape.
                            }
                        }
                        );
                        std::shared_ptr<InteractiveTxWatchdog> old_wd;
                        {
                            std::scoped_lock lock(session->tx_mutex);
                            old_wd = std::exchange(session->tx_watchdog, wd);
                        }
                        if (old_wd)
                        {
                            old_wd->stop();
                        }
                        wd->start();
                    }
                });

                ct.throw_if_cancelled();
                JsonObject res;
                res.set("txId", tx_id);
                return JsonValue(std::move(res));
            }
            catch (...)
            {
                // Roll back watchdog, scope, and gate ownership on begin failure or late cancellation.
                if (auto wd = session->take_watchdog(tx_id))
                {
                    wd->stop();
                }
                std::unique_ptr<ITransactionScope> to_dispose;
                {
                    std::scoped_lock lock(session->tx_mutex);
                    if (auto it = session->active_transactions.find(tx_id); it != session->active_transactions.end())
                    {
                        to_dispose = std::move(it->second);
                        session->active_transactions.erase(it);
                    }
                }
                if (to_dispose)
                {
                    dispose_tx_scope_safely(std::move(to_dispose));
                }
                else if (acquired_scope)
                {
                    dispose_tx_scope_safely(std::move(acquired_scope));
                }
                if (transferred)
                {
                    const bool detached = try_begin_closing_tx_gate(session->session_id);
                    complete_closing_tx_gate(detached);
                }
                else
                {
                    release_tx_gate();
                }
                throw;
            }
        }

        if (method == "rpc.tx.commit")
        {
            if (!params_opt.has_value() || !params_opt->is_object())
            {
                throw InvalidParamsException("Missing txId.");
            }
            const JsonValue* tx_v = params_opt->as_object().find("txId");
            if (tx_v == nullptr || !tx_v->is_string())
            {
                throw InvalidParamsException("Missing txId.");
            }
            const std::string& tx_id = tx_v->as_string();

            std::unique_ptr<ITransactionScope> scope;
            {
                std::scoped_lock lock(session->tx_mutex);
                if (session->timed_out_tx_id == tx_id)
                {
                    session->timed_out_tx_id.clear();
                    throw TransactionAbortedException(
                        "Transaction '" + tx_id + "' timed out while idle and was rolled back."
                    );
                }
                auto it = session->active_transactions.find(tx_id);
                if (it == session->active_transactions.end())
                {
                    throw TransactionAbortedException("Unknown transaction '" + tx_id + "'.");
                }
                scope = std::move(it->second);
                session->active_transactions.erase(it);
            }

            // Stop the watchdog and transition the gate to the closing sentinel before committing on the dispatcher.
            if (auto wd = session->take_watchdog(tx_id))
            {
                wd->stop();
            }
            const bool detached = try_begin_closing_tx_gate(session->session_id);

            struct CloseGuard
            {
                VivariumHost* host;
                bool d;

                ~CloseGuard() { host->complete_closing_tx_gate(d); }
            } cg{this, detached};

            run_on_dispatcher([&]
            {
                std::unique_ptr<ITransactionScope> local_scope = std::move(scope);
                local_scope->commit(ct);
                local_scope.reset();
            });
            JsonObject res;
            res.set("ok", true);
            return JsonValue(std::move(res));
        }

        if (method == "rpc.tx.rollback")
        {
            if (!params_opt.has_value() || !params_opt->is_object())
            {
                throw InvalidParamsException("Missing txId.");
            }
            const JsonValue* tx_v = params_opt->as_object().find("txId");
            if (tx_v == nullptr || !tx_v->is_string())
            {
                throw InvalidParamsException("Missing txId.");
            }
            const std::string& tx_id = tx_v->as_string();

            std::unique_ptr<ITransactionScope> scope;
            bool was_timed_out = false;
            {
                std::scoped_lock lock(session->tx_mutex);
                if (session->timed_out_tx_id == tx_id)
                {
                    session->timed_out_tx_id.clear();
                    was_timed_out = true;
                }
                else if (auto it = session->active_transactions.find(tx_id); it != session->active_transactions.end())
                {
                    scope = std::move(it->second);
                    session->active_transactions.erase(it);
                }
            }

            if (!was_timed_out && scope)
            {
                if (auto wd = session->take_watchdog(tx_id))
                {
                    wd->stop();
                }
                const bool detached = try_begin_closing_tx_gate(session->session_id);

                struct CloseGuard
                {
                    VivariumHost* host;
                    bool d;

                    ~CloseGuard() { host->complete_closing_tx_gate(d); }
                } cg{this, detached};

                dispose_tx_scope_safely(std::move(scope));
            }

            JsonObject res;
            res.set("ok", true);
            return JsonValue(std::move(res));
        }

        // User command/query dispatch.
        const std::string timed_out_id = session->get_timed_out_tx_id();
        if (!timed_out_id.empty())
        {
            throw TransactionAbortedException(
                "Interactive transaction '" + timed_out_id + "' timed out while idle and was rolled back."
            );
        }

        auto dispatch_work = [&]() -> std::optional<JsonValue>
        {
            std::optional<JsonValue> out;
            run_on_dispatcher([&] { out = contract_.dispatch(method, params_opt, ct); });
            return out;
        };

        // Allow requests from the interactive transaction owner through without blocking on its own gate.
        bool owns_gate = false;
        {
            std::scoped_lock lock(tx_gate_mutex_);
            owns_gate = (tx_owner_session_id_ == session->session_id);
        }
        if (owns_gate)
        {
            std::shared_ptr<InteractiveTxWatchdog> wd;
            {
                std::scoped_lock lock(session->tx_mutex);
                wd = session->tx_watchdog;
            }
            if (wd)
                wd->enter_activity();

            struct ActivityGuard
            {
                std::shared_ptr<InteractiveTxWatchdog> w;

                ~ActivityGuard()
                {
                    if (w)
                        w->exit_activity();
                }
            } ag{wd};

            return dispatch_work();
        }

        const bool is_query = contract_.is_query_method(method);
        if (is_query)
        {
            acquire_read_gate(ct);

            struct ReadGateGuard
            {
                VivariumHost* host;

                ~ReadGateGuard() { host->release_read_gate(); }
            } rg{this};

            return dispatch_work();
        }

        acquire_tx_gate(ct);

        struct GateGuard
        {
            VivariumHost* host;

            ~GateGuard() { host->release_tx_gate(); }
        } gg{this};

        return dispatch_work();
    }

    /// @brief Executes a sequence of contract commands inside a single transaction scope on the dispatcher thread.
    /// @details Rolls back automatically via scope destruction if any command throws or cancellation fires before
    /// `commit()` completes.
    /// @param[in] params JSON object containing optional `label` and required `commands` array.
    /// @param[in] ct Cancellation token checked before each command and passed to the contract.
    /// @return JSON object containing `executedCount`.
    /// @throws InvalidParamsException If `commands` is missing or not an array.
    /// @throws OperationCancelledException If `ct` is cancelled during execution.
    /// @throws TransactionAbortedException If any command entry is malformed or throws an exception.
    JsonValue VivariumHost::execute_batch_transaction_core(const JsonObject& params, const CancellationToken& ct)
    {
        std::string label = "Batch Transaction";
        if (const JsonValue* lv = params.find("label"); lv != nullptr && lv->is_string())
        {
            label = lv->as_string();
        }
        const JsonValue* cmds_v = params.find("commands");
        if (cmds_v == nullptr || !cmds_v->is_array())
        {
            throw InvalidParamsException("batch_transaction requires 'commands' array.");
        }
        const JsonArray& commands = cmds_v->as_array();

        std::unique_ptr<ITransactionScope> scope = contract_.begin_transaction(label, ct);
        for (std::size_t i = 0; i < commands.size(); ++i)
        {
            ct.throw_if_cancelled();
            if (!commands[i].is_object())
            {
                throw TransactionAbortedException(
                    "Transaction '" + label + "' failed at command #" + std::to_string(i) + ": expected object."
                );
            }
            const JsonObject& item = commands[i].as_object();
            const JsonValue* mv = item.find("method");
            if (mv == nullptr || !mv->is_string())
            {
                throw TransactionAbortedException(
                    "Transaction '" + label + "' failed at command #" + std::to_string(i) + ": missing method."
                );
            }
            std::optional<JsonValue> item_params;
            if (const JsonValue* pv = item.find("params"); pv != nullptr && !pv->is_null())
            {
                item_params = *pv;
            }
            try
            {
                (void)contract_.dispatch(mv->as_string(), item_params, ct);
            }
            catch (const OperationCancelledException&)
            {
                throw;
            }
            catch (const std::exception& ex)
            {
                throw TransactionAbortedException(
                    "Transaction '" + label + "' failed at command #" + std::to_string(i) + " ('" + mv->as_string()
                    + "'): " + ex.what()
                );
            }
        }
        // Commit only after every command succeeds; otherwise scope destruction rolls back automatically.
        scope->commit(ct);

        JsonObject res;
        res.set("executedCount", static_cast<std::int64_t>(commands.size()));
        return JsonValue(std::move(res));
    }

    /// @brief Invokes a callback on the configured `dispatcher_scheduler`, or inline if none is configured.
    /// @param[in] fn Callable to execute on the dispatcher thread.
    void VivariumHost::run_on_dispatcher(const std::function<void()>& fn) const
    {
        if (options_.dispatcher_scheduler == nullptr)
        {
            fn();
            return;
        }
        options_.dispatcher_scheduler->invoke(fn);
    }

    /// @brief Safely destroys a transaction scope on the dispatcher thread when available, falling back inline.
    /// @param[in] scope Transaction scope to roll back and destroy; no-op when null.
    void VivariumHost::dispose_tx_scope_safely(std::unique_ptr<ITransactionScope> scope) const noexcept
    {
        if (!scope)
        {
            return;
        }
        if (options_.dispatcher_scheduler != nullptr && !stopped_.load(std::memory_order_acquire))
        {
            try
            {
                auto holder = std::make_shared<std::unique_ptr<ITransactionScope>>(std::move(scope));
                options_.dispatcher_scheduler->invoke([holder]() mutable { (*holder).reset(); });
                return;
            }
            catch (const std::exception& ex)
            {
                try
                {
                    emit_diagnostic(
                        DiagnosticSeverity::warning, DiagnosticCategory::transaction,
                        std::string("Dispatcher transaction disposal failed; falling back inline: ") + ex.what()
                    );
                }
                catch (...)
                {
                }
            }
            catch (...)
            {
                try
                {
                    emit_diagnostic(
                        DiagnosticSeverity::warning, DiagnosticCategory::transaction,
                        "Dispatcher transaction disposal failed; falling back inline."
                    );
                }
                catch (...)
                {
                }
            }
        }
        try
        {
            scope.reset();
        }
        catch (const std::exception& ex)
        {
            try
            {
                emit_diagnostic(
                    DiagnosticSeverity::error, DiagnosticCategory::transaction,
                    std::string("Transaction scope disposal failed: ") + ex.what()
                );
            }
            catch (...)
            {
            }
        }
        catch (...)
        {
            try
            {
                emit_diagnostic(
                    DiagnosticSeverity::error, DiagnosticCategory::transaction, "Transaction scope disposal failed."
                );
            }
            catch (...)
            {
            }
        }
    }

    /// @brief Acquires a shared reader lease on the host transaction gate (writer-preferring).
    /// @param[in] ct Cancellation token checked before waiting and between condition-variable wakeups.
    /// @throws OperationCancelledException If `ct` is cancelled while waiting for the gate.
    void VivariumHost::acquire_read_gate(const CancellationToken& ct)
    {
        std::unique_lock<std::mutex> lock(tx_gate_mutex_);
        while (tx_writer_held_ || tx_waiting_writers_ > 0u)
        {
            ct.throw_if_cancelled();
            tx_gate_cv_.wait_for(lock, std::chrono::milliseconds(15));
        }
        ++tx_active_readers_;
    }

    /// @brief Releases a shared reader lease and wakes waiting writers when the last reader exits.
    void VivariumHost::release_read_gate() noexcept
    {
        bool notify = false;
        {
            std::scoped_lock lock(tx_gate_mutex_);
            if (tx_active_readers_ > 0u)
            {
                --tx_active_readers_;
                notify = (tx_active_readers_ == 0u);
            }
        }
        if (notify)
        {
            tx_gate_cv_.notify_all();
        }
    }

    /// @brief Acquires the host-wide exclusive transaction gate, polling cancellation every 15 ms while waiting.
    /// @param[in] ct Cancellation token checked before waiting and between condition-variable wakeups.
    /// @throws OperationCancelledException If `ct` is cancelled while waiting for the gate.
    void VivariumHost::acquire_tx_gate(const CancellationToken& ct)
    {
        std::unique_lock<std::mutex> lock(tx_gate_mutex_);
        ++tx_waiting_writers_;

        struct WaiterGuard
        {
            std::size_t& waiting;

            ~WaiterGuard() { --waiting; }
        } wg{tx_waiting_writers_};

        while (tx_writer_held_ || tx_active_readers_ > 0u)
        {
            ct.throw_if_cancelled();
            tx_gate_cv_.wait_for(lock, std::chrono::milliseconds(15));
        }
        tx_writer_held_ = true;
    }

    /// @brief Releases the host-wide transaction gate and wakes waiting writers or readers.
    void VivariumHost::release_tx_gate() noexcept
    {
        {
            std::scoped_lock lock(tx_gate_mutex_);
            tx_writer_held_ = false;
            tx_owner_session_id_.clear();
        }
        tx_gate_cv_.notify_all();
    }

    /// @brief Transitions gate ownership from `session_id` to `closing_tx_owner_sentinel` during teardown/commit.
    /// @param[in] session_id Session ID attempting to detach its interactive transaction gate ownership.
    /// @return `true` if ownership transitioned to the sentinel and `complete_closing_tx_gate(true)` must follow.
    bool VivariumHost::try_begin_closing_tx_gate(const std::string& session_id) noexcept
    {
        try
        {
            std::scoped_lock lock(tx_gate_mutex_);
            if (tx_owner_session_id_ == session_id)
            {
                tx_owner_session_id_ = std::string(closing_tx_owner_sentinel);
                return true;
            }
            return false;
        }
        catch (...)
        {
            // Leave gate state unchanged if lock/allocation fails on teardown.
            return false;
        }
    }

    /// @brief Finishes releasing the transaction gate if `detached` is true and the sentinel still holds ownership.
    /// @param[in] detached Return value from the paired `try_begin_closing_tx_gate()` call.
    void VivariumHost::complete_closing_tx_gate(bool detached) noexcept
    {
        if (!detached)
        {
            return;
        }
        bool notify = false;
        {
            std::scoped_lock lock(tx_gate_mutex_);
            if (tx_owner_session_id_ == closing_tx_owner_sentinel)
            {
                tx_owner_session_id_.clear();
                tx_writer_held_ = false;
                notify = true;
            }
        }
        if (notify)
        {
            tx_gate_cv_.notify_all();
        }
    }

    /// @brief Rolls back an expired interactive transaction and marks it timed out for subsequent session requests.
    /// @details Removes the scope under `session->tx_mutex`, transitions the gate to the closing sentinel, disposes
    /// the scope outside `tx_mutex`, and finally releases the gate.
    /// @param[in,out] session Session owning the timed-out transaction.
    /// @param[in] tx_id Identifier of the expired interactive transaction.
    void VivariumHost::handle_interactive_tx_timeout(
        const std::shared_ptr<ClientSession>& session, const std::string& tx_id
    )
    {
        std::unique_ptr<ITransactionScope> scope;
        {
            std::scoped_lock lock(session->tx_mutex);
            auto it = session->active_transactions.find(tx_id);
            if (it == session->active_transactions.end())
            {
                return;
            }
            scope = std::move(it->second);
            session->active_transactions.erase(it);
            session->timed_out_tx_id = tx_id;
        }
        const bool detached = try_begin_closing_tx_gate(session->session_id);
        dispose_tx_scope_safely(std::move(scope));
        complete_closing_tx_gate(detached);
    }

    /// @brief Performs idempotent best-effort teardown for a terminated client session.
    /// @details Stops the idle watchdog, cancels all in-flight requests, disposes open interactive transaction scopes
    /// while holding the closing sentinel, releases session shared-memory leases, and closes owned streams.
    /// @param[in,out] session Client session to clean up.
    void VivariumHost::cleanup_session(const std::shared_ptr<ClientSession>& session) noexcept
    {
        if (session->cleaned_up.exchange(true, std::memory_order_acq_rel))
        {
            return;
        }
        try
        {
            {
                std::scoped_lock lock(sessions_mutex_);
                if (session->counted_as_authenticated)
                {
                    session->counted_as_authenticated = false;
                    if (authenticated_session_count_ > 0u)
                    {
                        --authenticated_session_count_;
                    }
                }
            }
            if (auto wd = session->take_watchdog())
            {
                wd->stop();
            }

            // Extract cancellation handles before calling cancel() outside session->req_mutex.
            std::vector<std::shared_ptr<CancellationSource>> reqs;
            {
                std::scoped_lock lock(session->req_mutex);
                for (auto& [_, cts] : session->active_requests)
                {
                    reqs.push_back(std::move(cts));
                }
                session->active_requests.clear();
            }
            for (auto& cts : reqs)
            {
                cts->cancel();
            }

            // Transition gate to the closing sentinel before extracting scopes so no waiter enters mid-rollback.
            const bool detached = try_begin_closing_tx_gate(session->session_id);
            std::vector<std::unique_ptr<ITransactionScope>> scopes;
            {
                std::scoped_lock lock(session->tx_mutex);
                for (auto& [_, sc] : session->active_transactions)
                {
                    scopes.push_back(std::move(sc));
                }
                session->active_transactions.clear();
            }
            for (auto& sc : scopes)
            {
                dispose_tx_scope_safely(std::move(sc));
            }
            complete_closing_tx_gate(detached);

            shared_memory_.release_session_leases(session->session_id);
            session->close_stream();
        }
        catch (...)
        {
            // Swallow errors during best-effort noexcept session cleanup.
        }
    }

}  // namespace vivarium
