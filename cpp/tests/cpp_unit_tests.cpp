/// @file cpp_unit_tests.cpp
/// @brief Standalone C++ unit tests covering Vivarium's core runtime layers.
/// @details Exercises JSON parsing/formatting, LSP framing, `TensorRef` serialization, contract reflection and SDK
/// emission, dispatcher thread affinity, shared-memory lease ownership, session discovery, and Python resolution.

#include "vivarium/c_api.h"
#include "vivarium/contract.hpp"
#include "vivarium/discovery.hpp"
#include "vivarium/dispatcher.hpp"
#include "vivarium/errors.hpp"
#include "vivarium/host.hpp"
#include "vivarium/json.hpp"
#include "vivarium/schema.hpp"
#include "vivarium/sdk_emitter.hpp"
#include "vivarium/shared_memory.hpp"
#include "vivarium/supervision.hpp"
#include "vivarium/tensor_ref.hpp"

#include <array>
#include <atomic>
#include <barrier>
#include <cassert>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "lsp_frame.hpp"
#include "platform_security.hpp"
#include "utf8_path.hpp"

namespace
{

    /// @brief Sample enum registered via `VIVARIUM_ENUM` to test schema reflection and defaults.
    enum class TestMode : std::uint8_t
    {
        /// @brief Lower-precision fast solver mode.
        Fast = 0,
        /// @brief Higher-precision accurate solver mode.
        Accurate = 1,
    };

    /// @brief Sample nested 3D vector DTO used inside `TestResultDto`.
    struct TestVec3
    {
        /// @brief X coordinate.
        double x = 0.0;
        /// @brief Y coordinate.
        double y = 0.0;
        /// @brief Z coordinate.
        double z = 0.0;
    };

    /// @brief Sample command DTO exercising enum defaults, optional fields, and Python keyword escaping (`class`).
    struct TestAddCommand
    {
        /// @brief Required item name.
        std::string name;
        /// @brief Optional solver mode defaulting to `TestMode::Fast`.
        TestMode mode = TestMode::Fast;
        /// @brief Optional descriptive note defaulting to `std::nullopt`.
        std::optional<std::string> note = std::nullopt;
        /// @brief Field mapped to wire name `"class"` to verify keyword handling in SDK emission.
        std::string class_name = "default";
    };

    /// @brief Sample parameterless query DTO registered via `VIVARIUM_EMPTY_DTO`.
    struct TestEmptyQuery
    {
    };

    /// @brief Sample result DTO returned by the `scene.add` unit-test command.
    struct TestResultDto
    {
        /// @brief Numeric identifier returned to the caller.
        std::int32_t id = 0;
        /// @brief Nested position vector.
        TestVec3 pos{};
        /// @brief Sample array of floating-point values.
        std::vector<double> values;
    };

}  // namespace

VIVARIUM_ENUM(
    TestMode, "Solver accuracy mode.", VIVARIUM_ENUM_VALUE(TestMode, Fast), VIVARIUM_ENUM_VALUE(TestMode, Accurate)
)

VIVARIUM_DTO(
    TestVec3,
    "3D vector.",
    vivarium::field("x", &TestVec3::x),
    vivarium::field("y", &TestVec3::y),
    vivarium::field("z", &TestVec3::z)
)

VIVARIUM_DTO(
    TestResultDto,
    "Returned DTO.",
    vivarium::field("id", &TestResultDto::id),
    vivarium::field("pos", &TestResultDto::pos),
    vivarium::field("values", &TestResultDto::values)
)

VIVARIUM_DTO(
    TestAddCommand,
    "Adds an item.",
    vivarium::field("name", &TestAddCommand::name),
    vivarium::field("mode", &TestAddCommand::mode, TestMode::Fast),
    vivarium::field("note", &TestAddCommand::note, std::nullopt),
    vivarium::field("class", &TestAddCommand::class_name, std::string("default"))
)

VIVARIUM_EMPTY_DTO(TestEmptyQuery, "Empty query.")

namespace
{

    /// @brief Aborts the test process with a diagnostic message if `cond` is `false`.
    /// @param[in] cond Assertion predicate expected to hold.
    /// @param[in] msg Null-terminated failure message printed to stderr.
    void require(bool cond, const char* msg)
    {
        if (!cond)
        {
            std::cerr << "FAIL: " << msg << "\n";
            std::abort();
        }
    }

    /// @brief Verifies that invoking `fn` throws an exception of type `ExT`, aborting otherwise.
    /// @tparam ExT Expected exception type.
    /// @tparam Fn Zero-argument callable type.
    /// @param[in] fn Callable expected to throw `ExT`.
    /// @param[in] msg Null-terminated diagnostic message printed if the expected exception is not raised.
    template <typename ExT, typename Fn> void require_throws(Fn&& fn, const char* msg)
    {
        try
        {
            fn();
        }
        catch (const ExT&)
        {
            return;
        }
        catch (const std::exception& ex)
        {
            std::cerr << "FAIL: " << msg << " (unexpected exception: " << ex.what() << ")\n";
            std::abort();
        }
        std::cerr << "FAIL: " << msg << " (did not throw)\n";
        std::abort();
    }

    /// @brief In-memory `IByteStream` double used to test LSP framing without OS pipes or sockets.
    class MemoryStream final : public vivarium::internal::IByteStream
    {
    public:
        /// @brief Buffered bytes served to `read_some()`.
        std::string input;
        /// @brief Current read cursor within `input`.
        std::size_t pos = 0;
        /// @brief Accumulated bytes written through `write_all()`.
        std::string output;

        /// @brief Copies up to `max_bytes` unread bytes from `input` into `buf`.
        /// @param[out] buf Destination buffer receiving read bytes.
        /// @param[in] max_bytes Maximum number of bytes to copy.
        /// @return Number of bytes copied, or `0` at end of input.
        std::size_t read_some(std::uint8_t* buf, std::size_t max_bytes) override
        {
            if (pos >= input.size())
            {
                return 0;
            }
            const std::size_t n = std::min(max_bytes, input.size() - pos);
            std::memcpy(buf, input.data() + pos, n);
            pos += n;
            return n;
        }

        /// @brief Appends `len` bytes from `buf` onto `output`.
        /// @param[in] buf Source byte buffer to write.
        /// @param[in] len Number of bytes to append.
        void write_all(const std::uint8_t* buf, std::size_t len) override
        {
            output.append(reinterpret_cast<const char*>(buf), len);
        }

        /// @brief No-op close hook for the in-memory stream.
        void close() noexcept override {}
    };

    /// @brief Verifies JSON round-trip decoding, double formatting, and strict parse error rejection.
    void test_json_roundtrip_and_errors()
    {
        // Phase 1: valid JSON covering integers, doubles, Unicode surrogate pairs, booleans, null, and arrays.
        auto v = vivarium::parse_json(
            R"({"a":1,"b":-42,"c":3.5,"d":"hello\n\u3042\uD83D\uDE00","e":true,"f":null,"g":[1,2,3]})"
        );
        require(v.is_object(), "root is object");
        require(v.as_object().at("a").as_int64() == 1, "a == 1");
        require(v.as_object().at("b").as_int64() == -42, "b == -42");
        require(std::abs(v.as_object().at("c").as_double() - 3.5) < 1e-12, "c == 3.5");
        require(v.as_object().at("d").as_string() == "hello\n\xE3\x81\x82\xF0\x9F\x98\x80", "unicode surrogate pair");
        require(v.as_object().at("e").as_bool() == true, "e == true");
        require(v.as_object().at("f").is_null(), "f == null");
        require(v.as_object().at("g").as_array().size() == 3, "g len == 3");

        require(vivarium::format_json_double(0.0) == "0", "0.0 formats as 0");
        require(vivarium::format_json_double(1.5) == "1.5", "1.5 formats as 1.5");

        // Phase 2: malformed syntax, lone surrogates, control characters, and nesting depth > 64 must fail.
        require_throws<vivarium::JsonParseException>([] { (void)vivarium::parse_json("{bad}"); }, "bad json throws");
        require_throws<vivarium::JsonParseException>([] {
            (void)vivarium::parse_json("123 trailing");
        }, "trailing throws");
        require_throws<vivarium::JsonParseException>([] {
            (void)vivarium::parse_json(R"("\uD800")");
        }, "lone high surrogate");
        require_throws<vivarium::JsonParseException>([] {
            (void)vivarium::parse_json(R"("\uDC00")");
        }, "lone low surrogate");
        require_throws<vivarium::JsonParseException>([] {
            (void)vivarium::parse_json(std::string("\"\x01\"", 3));
        }, "raw control char");

        std::string deep(70, '[');
        deep.append(70, ']');
        require_throws<vivarium::JsonParseException>([&] { (void)vivarium::parse_json(deep); }, "depth > 64 throws");
    }

    /// @brief Verifies LSP `Content-Length` frame round-tripping, clean EOF, and framing error handling.
    void test_lsp_framing()
    {
        // Phase 1: write two back-to-back frames and verify sequential reads followed by clean EOF.
        MemoryStream stream;
        vivarium::internal::write_lsp_frame(stream, R"({"ping":1})");
        vivarium::internal::write_lsp_frame(stream, R"({"pong":2})");

        MemoryStream reader_stream;
        reader_stream.input = stream.output;
        vivarium::internal::LspFrameReader reader;
        auto f1 = reader.read_frame(reader_stream);
        auto f2 = reader.read_frame(reader_stream);
        auto f3 = reader.read_frame(reader_stream);
        require(f1.has_value() && *f1 == R"({"ping":1})", "frame 1");
        require(f2.has_value() && *f2 == R"({"pong":2})", "frame 2");
        require(!f3.has_value(), "clean EOF");

        // Phase 2: reject non-numeric Content-Length, oversized headers, and truncated payloads.
        MemoryStream bad_header;
        bad_header.input = "Content-Length: abc\r\n\r\n";
        require_throws<vivarium::internal::LspProtocolException>([&] {
            (void)reader.read_frame(bad_header);
        }, "malformed Content-Length throws");

        MemoryStream too_big;
        too_big.input = "Content-Length: 999\r\n\r\n";
        require_throws<vivarium::internal::LspProtocolException>([&] {
            (void)reader.read_frame(too_big, 100);
        }, "oversized Content-Length throws");

        MemoryStream truncated;
        truncated.input = "Content-Length: 10\r\n\r\n123";
        require_throws<vivarium::internal::LspEofException>([&] {
            (void)reader.read_frame(truncated);
        }, "truncated payload throws EOF");
    }

    /// @brief Verifies `TensorRef` JSON round-tripping and integer-overflow checks in byte-length calculation.
    void test_tensor_ref()
    {
        vivarium::TensorRef ref{
            "lease1", std::string(vivarium::TensorRef::kind_file), "/tmp/t.bin", 0, std::int64_t{4}
                * 8 * 8, "f64",
            {4, 8},
                false
        };
        auto round = vivarium::TensorRef::from_json(ref.to_json());
        require(round.byte_length == 256, "tensor_ref byte length");
        require(round.shape.size() == 2 && round.shape[0] == 4 && round.shape[1] == 8, "tensor_ref shape");
        require(!round.read_only, "tensor_ref writable");

        // Ensure pathological shapes fail with SharedMemoryException instead of wrapping int64_t.
        require_throws<vivarium::SharedMemoryException>([] {
            (void)vivarium::TensorRef::compute_byte_length("f64", {2000000000, 2000000000});
        }, "overflow checked");
    }

    /// @brief Verifies contract schema reflection, JSON-RPC dispatch, Python SDK emission, and dispatcher affinity.
    void test_contract_schema_dispatch_and_sdk_emit()
    {
        // Phase 1: build contract and check package metadata, env prefix, enum/DTO deduplication, and method count.
        vivarium::ContractBuilder builder("unit_pkg");
        builder.command<TestAddCommand>(
            "scene.add", [](const TestAddCommand& cmd, const vivarium::CancellationToken&)
        {
            require(cmd.mode == TestMode::Fast, "default enum applied");
            require(!cmd.note.has_value(), "default null applied");
            return TestResultDto{
                7, TestVec3{1.0, 2.0, 3.0},
                 {4.0, 5.0}
            };
        }, "Adds a test entity."
        );
        builder.query<TestEmptyQuery>("scene.empty", [](const TestEmptyQuery&, const vivarium::CancellationToken&) {
            return std::vector<std::string>{"alpha", "beta"};
        }, "Returns strings.");

        vivarium::Contract c = builder.build();
        const auto& s = c.schema();
        require(s.package_name == "unit_pkg", "pkg name");
        require(s.env_prefix == "UNIT_PKG", "env prefix");
        require(s.enums.size() == 1 && s.enums[0].name == "TestMode", "enum collected");
        require(s.dtos.size() == 2, "only TestResultDto and TestVec3 in dtos");
        require(s.methods.size() == 2, "two methods");

        // Phase 2: dispatch success and error paths (-32602 missing param, -32601 unknown method).
        auto res = c.dispatch(
            "scene.add",
            vivarium::JsonValue(
                vivarium::JsonObject{
                    {"name", "hello"}
        }
            ),
            vivarium::CancellationToken::none()
        );
        require(res.has_value() && res->as_object().at("id").as_int64() == 7, "dispatch result id");

        require_throws<vivarium::InvalidParamsException>([&] {
            (void)c.dispatch(
                "scene.add", vivarium::JsonValue(vivarium::JsonObject{}), vivarium::CancellationToken::none()
            );
        }, "missing required param throws -32602");

        require_throws<vivarium::MethodNotFoundException>([&] {
            (void)c.dispatch("scene.missing", std::nullopt, vivarium::CancellationToken::none());
        }, "missing method throws -32601");

        // Phase 3: emit Python SDK package into a scratch folder and verify core generated files exist.
        const std::filesystem::path tmp = std::filesystem::temp_directory_path() / "vivarium_cpp_unit_sdk";
        std::filesystem::remove_all(tmp);
        const std::string pkg_dir = vivarium::export_python_sdk(c, tmp.string());
        require(std::filesystem::exists(std::filesystem::path(pkg_dir) / "__init__.py"), "emitted __init__.py");
        require(std::filesystem::exists(std::filesystem::path(pkg_dir) / "types.py"), "emitted types.py");
        require(std::filesystem::exists(std::filesystem::path(pkg_dir) / "_transport.py"), "emitted _transport.py");
        std::filesystem::remove_all(tmp);

        // Dispatcher scheduler affinity check.
        vivarium::SingleThreadDispatcherScheduler sched;
        const auto runner_id = sched.invoke([] { return std::this_thread::get_id(); });
        require(runner_id == sched.thread_id(), "scheduler runs on dedicated thread");
        require(sched.invoke([&] { return sched.invoke([] { return 42; }); }) == 42, "re-entrant inline invoke");
    }

    /// @brief Verifies file-backed shared-memory allocation, pinning, persistence, and session-scoped lease release.
    void test_shared_memory_arena()
    {
        const auto tmp = std::filesystem::temp_directory_path() / "vivarium_cpp_unit_shm";
        std::filesystem::remove_all(tmp);
        vivarium::SharedMemoryArena arena(
            vivarium::internal::path_to_utf8(tmp), /*prefer_windows_named_mappings=*/false
        );

        // Phase 1: ScopedSessionOwner binds the allocation to "sess-a" and rejects release from "sess-b".
        {
            vivarium::SharedMemoryArena::ScopedSessionOwner owner("sess-a");
            auto lease = arena.allocate("f64", {2, 4}, /*client_read_only=*/false);
            require(arena.active_lease_count() == 1, "active lease count 1");
            require(
                lease->owner_session_id().has_value() && *lease->owner_session_id() == "sess-a", "owner session bound"
            );
            {
                auto pin = lease->pin();
                auto s = pin.span<double>();
                require(s.size() == 8, "span size 8");
                s[0] = 3.25;
                s[7] = -9.5;
                lease->flush();
            }
            auto fetched = arena.try_get_lease(lease->descriptor().lease_id);
            require(fetched != nullptr, "try_get_lease finds lease");
            {
                auto pin = fetched->pin();
                auto s = pin.span<double>();
                require(std::abs(s[0] - 3.25) < 1e-12 && std::abs(s[7] + 9.5) < 1e-12, "persisted values");
            }
            require_throws<vivarium::SharedMemoryException>([&] {
                (void)arena.release_for_session(lease->descriptor().lease_id, "sess-b");
            }, "cross-session release rejected");
            require(arena.release_for_session(lease->descriptor().lease_id, "sess-a"), "owner release succeeds");
            require(arena.active_lease_count() == 0, "active lease count 0");
        }

        // Phase 2: bulk cleanup releases all remaining leases owned by the disconnected session.
        auto lease2 = arena.allocate("u8", {16}, false, "sess-cleanup");
        require(arena.release_session_leases("sess-cleanup") == 1, "session cleanup releases lease");
        require(arena.try_get_lease(lease2->descriptor().lease_id) == nullptr, "lease gone after cleanup");

        std::filesystem::remove_all(tmp);
    }

    /// @brief Verifies constant-time token comparison, live/stale session discovery, and bundled Python resolution.
    void test_discovery_and_python_locator()
    {
        require(vivarium::internal::constant_time_token_equals("abc123", "abc123"), "token equal");
        require(!vivarium::internal::constant_time_token_equals("abc123", "abc124"), "token mismatch");
        require(!vivarium::internal::constant_time_token_equals("", ""), "empty token false");

        const auto tmp = std::filesystem::temp_directory_path() / "vivarium_cpp_unit_disc";
        std::filesystem::remove_all(tmp);
        const std::string base_dir = vivarium::internal::path_to_utf8(tmp);

        // Phase 1: register the current process as a live session and verify liveness/start-time queries.
        const int pid = vivarium::internal::current_process_id();
        require(vivarium::SessionRegistry::is_process_alive(pid), "current pid alive");
        require(
            vivarium::SessionRegistry::get_process_start_time_utc_seconds(pid).has_value(), "current pid start time"
        );

        const auto now_iso = vivarium::SessionRegistry::format_utc_now_iso8601();
        vivarium::SessionInfo live{
            pid, "live1", "demo_app",
#ifdef _WIN32
            "named_pipe", R"(\\.\pipe\demo_live)",
#else
            "unix_socket", vivarium::internal::path_to_utf8(tmp / "live.sock"),
#endif
            "tok-live", "Live Window", now_iso
        };

#ifndef _WIN32
        std::filesystem::create_directories(tmp);
        std::ofstream(tmp / "live.sock") << "";
#endif

        const std::string reg_path = vivarium::SessionRegistry::register_session("demo_app", live, base_dir);
        require(std::filesystem::exists(vivarium::internal::path_from_utf8(reg_path)), "session file created");

        // Write a stale PID-reuse record with an ancient timestamp.
        vivarium::SessionInfo stale = live;
        stale.instance_id = "stale1";
        stale.started_at_utc = "2020-01-01T00:00:00Z";
        const std::string sess_dir = vivarium::SessionRegistry::get_session_directory("demo_app", base_dir);
        {
            std::ofstream ofs(vivarium::internal::path_from_utf8(sess_dir) / "9999999_stale.json");
            ofs << vivarium::to_json_string(stale.to_json());
        }
        const std::size_t purged = vivarium::SessionRegistry::purge_stale_sessions(sess_dir);
        require(purged == 1, "stale record purged");

        const auto found = vivarium::SessionRegistry::discover_sessions("demo_app", base_dir);
        require(found.size() == 1 && found[0].instance_id == "live1", "only live session discovered");

        // Bundled Python locator priority test with dummy non-empty executable.
        const auto fake_app = tmp / "fake_app";
#ifdef _WIN32
        const auto fake_py = fake_app / "python" / "python.exe";
#else
        const auto fake_py = fake_app / "python" / "bin" / "python3";
#endif
        std::filesystem::create_directories(fake_py.parent_path());
        {
            std::ofstream ofs(fake_py, std::ios::binary);
            ofs << "dummy-bytes";
        }
#ifndef _WIN32
        std::filesystem::permissions(fake_py, std::filesystem::perms::owner_exec | std::filesystem::perms::owner_read);
#endif
        const auto res = vivarium::PythonLocator::resolve("", vivarium::internal::path_to_utf8(fake_app));
        require(res.source == vivarium::PythonSource::BundledAppDirectory, "bundled python prioritized");
        require(
            vivarium::PythonLocator::is_bundled_executable_path(
                res.executable_path, vivarium::internal::path_to_utf8(fake_app)
            ),
            "is_bundled_executable_path true"
        );

        // Provisioning marker suppresses bundled resolution.
        {
            std::ofstream ofs(fake_app / "python" / ".vivarium-provisioning");
            ofs << "in-progress";
        }
        const auto after_marker = vivarium::PythonLocator::try_resolve("", vivarium::internal::path_to_utf8(fake_app));
        require(
            !after_marker.has_value() || after_marker->source != vivarium::PythonSource::BundledAppDirectory,
            "marker suppresses bundled python"
        );

        std::filesystem::remove_all(tmp);
    }

    /// @brief Thread-safe in-memory duplex stream pair for driving `VivariumHost::run_stream_session` in unit tests.
    struct DuplexChannel
    {
        /// @brief Guards `buffer` and `closed`.
        std::mutex mutex;
        /// @brief Notifies blocked readers when bytes arrive or the channel closes.
        std::condition_variable cv;
        /// @brief Pending unread byte stream payload.
        std::string buffer;
        /// @brief True once the writer or peer has closed the channel.
        bool closed = false;

        /// @brief Appends bytes to the channel and wakes waiting readers.
        /// @param[in] data Bytes to enqueue.
        void push(std::string_view data)
        {
            {
                std::scoped_lock lock(mutex);
                buffer.append(data);
            }
            cv.notify_all();
        }

        /// @brief Closes the channel and unblocks any waiting readers with EOF.
        void close() noexcept
        {
            {
                std::scoped_lock lock(mutex);
                closed = true;
            }
            cv.notify_all();
        }

        /// @brief Waits until bytes are available or the channel closes and copies up to `max_bytes`.
        /// @param[out] dst Destination byte buffer.
        /// @param[in] max_bytes Maximum number of bytes to read.
        /// @return Number of bytes copied, or `0` on EOF.
        std::size_t read_some(std::uint8_t* dst, std::size_t max_bytes)
        {
            std::unique_lock lock(mutex);
            cv.wait(lock, [this] { return !buffer.empty() || closed; });
            if (buffer.empty())
            {
                return 0;
            }
            const std::size_t n = std::min(max_bytes, buffer.size());
            std::memcpy(dst, buffer.data(), n);
            buffer.erase(0, n);
            return n;
        }
    };

    /// @brief `IByteStream` adapter backed by a pair of `DuplexChannel` endpoints.
    class DuplexStream final : public vivarium::internal::IByteStream
    {
    public:
        /// @brief Constructs a duplex stream reading from @p rx and writing to @p tx.
        /// @param[in] rx Inbound byte channel.
        /// @param[in] tx Outbound byte channel.
        DuplexStream(std::shared_ptr<DuplexChannel> rx, std::shared_ptr<DuplexChannel> tx) :
            rx_(std::move(rx)),
            tx_(std::move(tx))
        {
        }

        /// @brief Reads available bytes from `rx_`.
        /// @param[out] buf Destination buffer.
        /// @param[in] max_bytes Maximum byte count to read.
        /// @return Number of bytes copied, or `0` on EOF.
        std::size_t read_some(std::uint8_t* buf, std::size_t max_bytes) override
        {
            return rx_->read_some(buf, max_bytes);
        }

        /// @brief Writes all @p len bytes from @p buf into `tx_`.
        /// @param[in] buf Source buffer.
        /// @param[in] len Number of bytes to write.
        void write_all(const std::uint8_t* buf, std::size_t len) override
        {
            tx_->push(std::string_view(reinterpret_cast<const char*>(buf), len));
        }

        /// @brief Closes both underlying channels.
        void close() noexcept override
        {
            rx_->close();
            tx_->close();
        }

    private:
        /// @brief Inbound channel.
        std::shared_ptr<DuplexChannel> rx_;
        /// @brief Outbound channel.
        std::shared_ptr<DuplexChannel> tx_;
    };

    /// @brief Sample DTO exercising standard-library `TypeCodec` specializations.
    struct CodecSampleDto  // NOLINT(bugprone-exception-escape)
    {
        /// @brief Filesystem path supporting Unicode UTF-8 characters.
        std::filesystem::path file_path;
        /// @brief Fixed-size 3-element integer array.
        std::array<std::int32_t, 3> triple{};
        /// @brief Double-ended queue of strings.
        std::deque<std::string> history;
        /// @brief Ordered unique integer set.
        std::set<std::int32_t> sorted_ids;
        /// @brief Unordered unique string set.
        std::unordered_set<std::string> tags;
        /// @brief Duration serialized as seconds.
        std::chrono::milliseconds delay{0};
        /// @brief UTC timestamp serialized as ISO-8601 string.
        std::chrono::system_clock::time_point created_at;
    };

    /// @brief Sample DTO testing explicit JSON `null` rejection on non-nullable defaulted fields.
    struct DefaultedNonNullDto
    {
        /// @brief Non-nullable integer defaulting to 7.
        std::int32_t count = 7;
        /// @brief Non-nullable string defaulting to `"abc"`.
        std::string label = "abc";
    };

}  // namespace

/// @brief First namespace used to test qualified macro names and short-name collision detection.
namespace ns_alpha
{
    /// @brief Enum sharing its unqualified name with `ns_beta::DupItem`.
    enum class DupItem : std::uint8_t
    {
        /// @brief First enumerator value.
        One = 0
    };

    /// @brief DTO sharing its unqualified name with `ns_beta::DupDto`.
    struct DupDto
    {
        /// @brief Sample coordinate.
        std::int32_t x = 0;
    };

    /// @brief Empty DTO inside `ns_alpha`.
    struct EmptyItem
    {
    };
}  // namespace ns_alpha

/// @brief Second namespace used to test short-name collision detection against `ns_alpha`.
namespace ns_beta
{
    /// @brief DTO colliding with `ns_alpha::DupDto`.
    struct DupDto
    {
        /// @brief Sample coordinate.
        std::int32_t y = 0;
    };

    /// @brief DTO colliding with enum `ns_alpha::DupItem`.
    struct DupItem
    {
        /// @brief Sample integer field.
        std::int32_t z = 0;
    };
}  // namespace ns_beta

VIVARIUM_ENUM(ns_alpha::DupItem, "Alpha enum.", VIVARIUM_ENUM_VALUE(ns_alpha::DupItem, One, "First alpha value."))
VIVARIUM_DTO(ns_alpha::DupDto, "Alpha DTO.", vivarium::field("X", &ns_alpha::DupDto::x, "X coordinate."))
VIVARIUM_EMPTY_DTO(ns_alpha::EmptyItem, "Empty alpha DTO.")
VIVARIUM_DTO(ns_beta::DupDto, "Beta DTO.", vivarium::field("Y", &ns_beta::DupDto::y, "Y coordinate."))
VIVARIUM_DTO(ns_beta::DupItem, "Beta DTO colliding with enum.", vivarium::field("Z", &ns_beta::DupItem::z))

VIVARIUM_DTO(
    CodecSampleDto,
    "Exercises stdlib TypeCode specializations.",
    vivarium::field("FilePath", &CodecSampleDto::file_path, "Unicode filesystem path."),
    vivarium::field("Triple", &CodecSampleDto::triple, "Fixed-size array."),
    vivarium::field("History", &CodecSampleDto::history, "Double-ended queue."),
    vivarium::field("SortedIds", &CodecSampleDto::sorted_ids, "Ordered set."),
    vivarium::field("Tags", &CodecSampleDto::tags, "Unordered set."),
    vivarium::field("Delay", &CodecSampleDto::delay, "Duration in seconds."),
    vivarium::field("CreatedAt", &CodecSampleDto::created_at, "UTC timestamp.")
)

VIVARIUM_DTO(
    DefaultedNonNullDto,
    "Tests explicit null rejection on non-nullable defaulted fields.",
    vivarium::field("Count", &DefaultedNonNullDto::count, 7, "Defaulted count."),
    vivarium::field("Label", &DefaultedNonNullDto::label, "abc", "Defaulted label.")
)

namespace
{

    /// @brief Verifies docstrings, collision checks, null rejection, stdlib codecs, and all 12 tensor dtypes.
    void test_stdlib_codecs_docstrings_and_schema_collisions()
    {
        // Namespace-qualified macro registrations produce clean short names.
        require(vivarium::TypeCodec<ns_alpha::DupItem>::type_name == "DupItem", "enum short name");
        require(vivarium::TypeCodec<ns_alpha::DupDto>::type_name == "DupDto", "dto short name");
        require(vivarium::TypeCodec<ns_alpha::EmptyItem>::type_name == "EmptyItem", "empty dto short name");

        // Same-kind DTO collision throws std::invalid_argument.
        require_throws<std::invalid_argument>(
            []
        {
            vivarium::ContractBuilder b("collision_dto");
            b.event<ns_alpha::DupDto>("a.ev");
            b.event<ns_beta::DupDto>("b.ev");
            (void)b.build();
        }, "DTO short-name collision throws"
        );

        // Cross-kind enum-vs-DTO collision throws std::invalid_argument.
        require_throws<std::invalid_argument>(
            []
        {
            vivarium::ContractBuilder b("collision_cross");
            b.event<ns_beta::DupItem>("x.ev");
            b.query<ns_alpha::EmptyItem>(
                "x.q", [](const ns_alpha::EmptyItem&, const vivarium::CancellationToken&) -> ns_alpha::DupItem
            { return ns_alpha::DupItem::One; }
            );
            (void)b.build();
        }, "enum vs DTO short-name collision throws"
        );

        // Explicit JSON null on non-nullable defaulted fields must be rejected, omitted applies default.
        {
            const auto omitted =
                vivarium::TypeCodec<DefaultedNonNullDto>::from_json(vivarium::parse_json("{}"), "DefaultedNonNullDto");
            require(omitted.count == 7 && omitted.label == "abc", "omitted defaults applied");

            require_throws<vivarium::InvalidParamsException>(
                []
            {
                (void)vivarium::TypeCodec<DefaultedNonNullDto>::from_json(
                    vivarium::parse_json(R"({"count":null})"), "DefaultedNonNullDto"
                );
            }, "explicit null on non-nullable defaulted int rejected"
            );

            require_throws<vivarium::InvalidParamsException>(
                []
            {
                (void)vivarium::TypeCodec<DefaultedNonNullDto>::from_json(
                    vivarium::parse_json(R"({"label":null})"), "DefaultedNonNullDto"
                );
            }, "explicit null on non-nullable defaulted string rejected"
            );
        }

        // serialize_event rejects mismatched payload type.
        {
            vivarium::ContractBuilder b("ev_check");
            b.event<TestVec3>("vec.created", "Vector created.");
            auto c = b.build();
            const auto ok = c.serialize_event("vec.created", TestVec3{1.0, 2.0, 3.0});
            require(ok.is_object(), "matching event serializes");
            require_throws<std::invalid_argument>([&] {
                (void)c.serialize_event("vec.created", DefaultedNonNullDto{});
            }, "mismatched event type throws");
        }

        // 3-arg VIVARIUM_ENUM_VALUE + return_summary + Google docstrings in .py/.pyi.
        {
            const auto tmp = std::filesystem::temp_directory_path()
                / vivarium::internal::path_from_utf8("viv_doc_cpp_" + vivarium::internal::random_hex_bytes(6));
            vivarium::ContractBuilder b("cpp_doc_test");
            b.query<ns_alpha::EmptyItem>(
                "demo.pick", [](const ns_alpha::EmptyItem&, const vivarium::CancellationToken&) -> ns_alpha::DupItem
            { return ns_alpha::DupItem::One; }, "Picks an item.", "Selected alpha item."
            );
            auto c = b.build();
            const std::string pkg_dir = vivarium::export_python_sdk(c, vivarium::internal::path_to_utf8(tmp));
            auto read_text = [](const std::filesystem::path& p)
            {
                std::ifstream ifs(p, std::ios::binary);
                return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
            };
            const auto init_py = read_text(vivarium::internal::path_from_utf8(pkg_dir) / "__init__.py");
            const auto init_pyi = read_text(vivarium::internal::path_from_utf8(pkg_dir) / "__init__.pyi");
            const auto types_py = read_text(vivarium::internal::path_from_utf8(pkg_dir) / "types.py");
            const auto types_pyi = read_text(vivarium::internal::path_from_utf8(pkg_dir) / "types.pyi");
            for (const auto& s : {init_py, init_pyi})
            {
                require(s.find("Returns:") != std::string::npos, "Returns section in init");
                require(s.find("DupItem: Selected alpha item.") != std::string::npos, "return_summary emitted");
            }
            for (const auto& s : {types_py, types_pyi})
            {
                require(s.find("One: First alpha value.") != std::string::npos, "enum member summary in Attributes");
                require(s.find(R"("""First alpha value.""")") != std::string::npos, "enum member docstring");
            }
            std::filesystem::remove_all(tmp);
        }

        // Stdlib TypeCodec roundtrips (Unicode path, array, deque, set, unordered_set, duration, time_point).
        {
            CodecSampleDto src;
            src.file_path =
                vivarium::internal::path_from_utf8("dir/\xE3\x83\x95\xE3\x82\xA1\xE3\x82\xA4\xE3\x83\xAB.bin");
            src.triple = {10, 20, 30};
            src.history = {"first", "second"};
            src.sorted_ids = {3, 1, 2};
            src.tags = {"alpha", "beta"};
            src.delay = std::chrono::milliseconds(1500);
            src.created_at = vivarium::TypeCodec<std::chrono::system_clock::time_point>::from_json(
                vivarium::JsonValue("2026-12-29T10:20:30+02:00"), "createdAt"
            );

            const auto encoded = vivarium::TypeCodec<CodecSampleDto>::to_json(src);
            const auto decoded = vivarium::TypeCodec<CodecSampleDto>::from_json(encoded, "CodecSampleDto");
            require(
                vivarium::internal::path_to_utf8(decoded.file_path) == vivarium::internal::path_to_utf8(src.file_path),
                "path unicode roundtrip"
            );
            require(decoded.triple == src.triple, "array roundtrip");
            require(decoded.history == src.history, "deque roundtrip");
            require(decoded.sorted_ids == src.sorted_ids, "set roundtrip");
            require(decoded.tags == src.tags, "unordered_set roundtrip");
            require(decoded.delay == src.delay, "duration roundtrip");
            require(decoded.created_at == src.created_at, "time_point roundtrip");

            const std::string created_iso = encoded.as_object().at("createdAt").as_string();
            require(created_iso == "2026-12-29T08:20:30Z", "offset normalized to UTC Z");
            require_throws<vivarium::InvalidParamsException>(
                []
            {
                (void)vivarium::TypeCodec<std::chrono::system_clock::time_point>::from_json(
                    vivarium::JsonValue("not-a-timestamp"), "createdAt"
                );
            }, "invalid ISO-8601 rejected"
            );
        }

        // All 12 TensorRef dtypes.
        {
            const std::pair<const char*, int> dtypes[] = {
                {"bool", 1},
                {  "i8", 1},
                {  "u8", 1},
                { "i16", 2},
                { "u16", 2},
                { "f16", 2},
                { "i32", 4},
                { "u32", 4},
                { "f32", 4},
                { "i64", 8},
                { "u64", 8},
                { "f64", 8},
            };
            for (const auto& [dtype, size] : dtypes)
            {
                require(vivarium::TensorRef::get_element_byte_size(dtype) == size, "tensor dtype element size");
            }
        }
    }

    /// @brief Verifies parallel read-only queries, error.data, rpc.cancel, diagnostics, quotas, and thread reaping.
    void test_host_query_concurrency_quotas_and_diagnostics()
    {
        auto send_json = [](const std::shared_ptr<DuplexChannel>& c2s, std::string_view json)
        {
            std::string frame = "Content-Length: " + std::to_string(json.size()) + "\r\n\r\n";
            frame.append(json);
            c2s->push(frame);
        };
        auto read_json = [](const std::shared_ptr<DuplexChannel>& s2c)
        {
            DuplexStream reader_stream(s2c, std::make_shared<DuplexChannel>());
            vivarium::internal::LspFrameReader reader;
            auto f = reader.read_frame(reader_stream);
            require(f.has_value(), "expected RPC frame");
            return vivarium::parse_json(*f);
        };

        std::mutex diag_mutex;
        std::vector<vivarium::DiagnosticEvent> diagnostics;
        std::barrier query_barrier(2);

        vivarium::ContractBuilder builder("host_rt_test");
        builder.query<ns_alpha::EmptyItem>(
            "probe.read", [&query_barrier](const ns_alpha::EmptyItem&, const vivarium::CancellationToken&) -> bool
        {
            query_barrier.arrive_and_wait();
            return true;
        }, "Barrier-synchronized read-only query."
        );
        builder.command<ns_alpha::EmptyItem>(
            "probe.fail_with_data", [](const ns_alpha::EmptyItem&, const vivarium::CancellationToken&)
        {
            vivarium::JsonObject data;
            data.set("field", "name");
            data.set("reason", "empty");
            throw vivarium::ValidationException("Invalid name.", vivarium::JsonValue(std::move(data)));
        }, "Throws validation error with structured data."
        );
        builder.command<ns_alpha::EmptyItem>(
            "probe.slow", [](const ns_alpha::EmptyItem&, const vivarium::CancellationToken& ct)
        {
            if (!ct.wait_for(std::chrono::seconds(10)))
            {
                throw vivarium::OperationCancelledException();
            }
        }, "Cancellable slow command."
        );

        const auto tmp = std::filesystem::temp_directory_path()
            / vivarium::internal::path_from_utf8("viv_host_rt_" + vivarium::internal::random_hex_bytes(6));
        vivarium::VivariumHostOptions opts;
        opts.custom_auth_token = "tok-rt";
        opts.enable_session_discovery = false;
        opts.shared_memory_directory = vivarium::internal::path_to_utf8(tmp);
        opts.max_concurrent_sessions = 4;
        opts.max_shared_memory_bytes_per_session = 64;
        opts.max_total_shared_memory_bytes = 96;
        opts.on_diagnostic = [&](const vivarium::DiagnosticEvent& ev)
        {
            std::scoped_lock lock(diag_mutex);
            diagnostics.push_back(ev);
        };

        vivarium::VivariumHost host(builder.build(), std::move(opts));

        // 1. Parallel Read-Only queries pass the 2-party barrier concurrently.
        auto a_c2s = std::make_shared<DuplexChannel>();
        auto a_s2c = std::make_shared<DuplexChannel>();
        auto b_c2s = std::make_shared<DuplexChannel>();
        auto b_s2c = std::make_shared<DuplexChannel>();
        std::thread ta([&] { host.run_stream_session(std::make_shared<DuplexStream>(a_c2s, a_s2c), true); });
        std::thread tb([&] { host.run_stream_session(std::make_shared<DuplexStream>(b_c2s, b_s2c), true); });

        send_json(
            a_c2s,
            R"({"jsonrpc":"2.0","id":1,"method":"rpc.handshake","params":{"protocolVersion":"1.0","token":"tok-rt"}})"
        );
        send_json(
            b_c2s,
            R"({"jsonrpc":"2.0","id":1,"method":"rpc.handshake","params":{"protocolVersion":"1.0","token":"tok-rt"}})"
        );
        (void)read_json(a_s2c);
        (void)read_json(b_s2c);

        send_json(a_c2s, R"({"jsonrpc":"2.0","id":2,"method":"probe.read","params":{}})");
        send_json(b_c2s, R"({"jsonrpc":"2.0","id":2,"method":"probe.read","params":{}})");
        const auto ra = read_json(a_s2c);
        const auto rb = read_json(b_s2c);
        require(ra.as_object().at("result").as_bool() && rb.as_object().at("result").as_bool(), "parallel queries");

        // 2. error.data wire emission + rpc.cancel alias.
        send_json(a_c2s, R"({"jsonrpc":"2.0","id":3,"method":"probe.fail_with_data","params":{}})");
        const auto err_resp = read_json(a_s2c);
        const auto& err_obj = err_resp.as_object().at("error").as_object();
        require(err_obj.at("code").as_int64() == vivarium::error_codes::validation_error, "validation code");
        const auto& err_data = err_obj.at("data").as_object();
        require(err_data.at("field").as_string() == "name", "error.data.field");
        require(err_data.at("reason").as_string() == "empty", "error.data.reason");

        send_json(a_c2s, R"({"jsonrpc":"2.0","id":4,"method":"probe.slow","params":{}})");
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        send_json(a_c2s, R"({"jsonrpc":"2.0","method":"rpc.cancel","params":{"id":4}})");
        const auto cancel_resp = read_json(a_s2c);
        require(
            cancel_resp.as_object().at("error").as_object().at("code").as_int64()
                == vivarium::error_codes::operation_cancelled,
            "rpc.cancel cancels request"
        );

        // 3. Malformed JSON triggers diagnostic callback.
        send_json(a_c2s, "{invalid-json");
        (void)read_json(a_s2c);

        a_c2s->close();
        b_c2s->close();
        ta.join();
        tb.join();
        require(host.tracked_session_thread_count() == 0, "no leaked session threads");

        {
            std::scoped_lock lock(diag_mutex);
            bool saw_protocol = false;
            for (const auto& d : diagnostics)
            {
                if (d.category == vivarium::DiagnosticCategory::protocol)
                {
                    saw_protocol = true;
                }
            }
            require(saw_protocol, "protocol diagnostic emitted");
        }

        // 4. Shared-memory per-session and total byte quotas.
        {
            vivarium::SharedMemoryArena::ScopedSessionOwner s1("sess-1");
            auto l1 = host.shared_memory().allocate("u8", {64});
            require_throws<vivarium::SharedMemoryException>([&] {
                (void)host.shared_memory().allocate("u8", {1});
            }, "per-session shm quota enforced");
            {
                vivarium::SharedMemoryArena::ScopedSessionOwner s2("sess-2");
                require_throws<vivarium::SharedMemoryException>([&] {
                    (void)host.shared_memory().allocate("u8", {40});
                }, "total shm quota enforced");
                auto l2 = host.shared_memory().allocate("u8", {32});
                l2->dispose();
            }
            l1->dispose();
        }

        host.stop();
        require(host.tracked_session_thread_count() == 0, "tracked_session_thread_count == 0 after stop");
        std::filesystem::remove_all(tmp);
    }

    /// @brief Exercises the `vivarium_core` C ABI for cancellation, shared memory, session discovery, and dynamic
    /// hosts.
    void test_c_api_runtime()
    {
        // 1. Cancellation source and callback registration/unregistration.
        vivarium_cancel_source_t* cancel_src = nullptr;
        require(vivarium_cancel_source_create(&cancel_src) == VIVARIUM_C_OK, "c_api cancel source create");
        const vivarium_cancel_token_t* cancel_tok = vivarium_cancel_source_token(cancel_src);
        require(cancel_tok != nullptr, "c_api cancel token non-null");
        require(vivarium_cancel_token_is_cancelled(cancel_tok) == 0, "c_api token starts uncancelled");

        int fired_count = 0;
        uint64_t reg_removed = 0;
        uint64_t reg_kept = 0;
        auto on_cancel = [](void* ctx)
        {
            ++(*static_cast<int*>(ctx));
        };
        require(
            vivarium_cancel_token_register(cancel_tok, on_cancel, &fired_count, &reg_removed) == VIVARIUM_C_OK,
            "c_api cancel register removed"
        );
        require(
            vivarium_cancel_token_register(cancel_tok, on_cancel, &fired_count, &reg_kept) == VIVARIUM_C_OK,
            "c_api cancel register kept"
        );
        require(reg_removed != 0 && reg_kept != 0, "c_api cancel reg IDs non-zero");
        vivarium_cancel_token_unregister(cancel_tok, reg_removed);
        vivarium_cancel_source_cancel(cancel_src);
        require(vivarium_cancel_token_is_cancelled(cancel_tok) == 1, "c_api token cancelled");
        require(fired_count == 1, "c_api only unregistered-skipped callback fired");
        vivarium_cancel_source_destroy(cancel_src);

        // 2. Shared-memory arena, lease info, pinning, disposal, and handle lifetime separation.
        const auto tmp = std::filesystem::temp_directory_path()
            / ("viv_capi_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(tmp);
        const std::string tmp_str = vivarium::internal::path_to_utf8(tmp);

        vivarium_shm_arena_t* arena = nullptr;
        require(
            vivarium_shm_arena_create(tmp_str.c_str(), 0, 1024, 2048, nullptr, nullptr, &arena) == VIVARIUM_C_OK,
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
        int32_t released = 0;
        require(vivarium_shm_arena_release(arena, lease_id.c_str(), &released) == VIVARIUM_C_OK, "c_api shm release");
        require(released == 1, "c_api shm released == 1");
        require(vivarium_shm_lease_is_disposed(lease) == 1, "c_api lease disposed after release");
        require(static_cast<double*>(pin_ptr)[0] == 42.5, "c_api pinned data survives release");
        vivarium_shm_pin_destroy(pin);
        void* after_ptr = nullptr;
        require(
            vivarium_shm_lease_get_base_ptr(lease, &after_ptr) == VIVARIUM_C_ERR_OBJECT_DISPOSED,
            "c_api disposed lease returns OBJECT_DISPOSED"
        );
        vivarium_shm_lease_destroy_handle(lease);
        vivarium_shm_arena_destroy(arena);

        // 3. Dynamic C ABI host lifecycle and stream session dispatch.
        struct CAbiHostState
        {
            std::atomic<int> dispatch_count{0};
            std::atomic<int> tx_begun{0};
            std::atomic<int> tx_committed{0};
            std::atomic<int> tx_disposed{0};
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
        cfg.interactive_transaction_timeout_ms = 5000;
        cfg.max_concurrent_sessions = 4;
        cfg.max_shared_memory_bytes_per_session = static_cast<size_t>(1024) * 1024u;
        cfg.max_total_shared_memory_bytes = static_cast<size_t>(2) * 1024u * 1024u;
        cfg.handshake_timeout_ms = 5000;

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
                const char* err_msg = "method not found";
                complete(
                    complete_ctx, VIVARIUM_C_OUTCOME_RPC_ERROR, nullptr, 0, vivarium::error_codes::method_not_found,
                    err_msg, nullptr, 0
                );
            }
        };
        cbs.on_tx_begin_async = [](void* ud, const char*, const vivarium_cancel_token_t*,
                                    vivarium_tx_begin_complete_fn complete, void* complete_ctx)
        {
            auto* st = static_cast<CAbiHostState*>(ud);
            st->tx_begun.fetch_add(1);
            complete(complete_ctx, VIVARIUM_C_OUTCOME_OK_VOID, ud, 0, nullptr);
        };
        cbs.on_tx_commit_async = [](void* ud, void*, const vivarium_cancel_token_t*,
                                     vivarium_tx_end_complete_fn complete, void* complete_ctx)
        {
            auto* st = static_cast<CAbiHostState*>(ud);
            st->tx_committed.fetch_add(1);
            complete(complete_ctx, VIVARIUM_C_OUTCOME_OK_VOID, 0, nullptr);
        };
        cbs.on_tx_dispose_async = [](void* ud, void*, vivarium_tx_end_complete_fn complete, void* complete_ctx)
        {
            auto* st = static_cast<CAbiHostState*>(ud);
            st->tx_disposed.fetch_add(1);
            complete(complete_ctx, VIVARIUM_C_OUTCOME_OK_VOID, 0, nullptr);
        };

        vivarium_host_t* host = nullptr;
        require(vivarium_host_create(&cfg, &cbs, &host) == VIVARIUM_C_OK && host != nullptr, "c_api host create");

        const std::string req_json = R"({"jsonrpc":"2.0","id":1,"method":"probe.echo","params":{"v":7}})";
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
        require(mem_stream.output.find("\"v\":7") != std::string::npos, "c_api echo response payload");
        require(mem_stream.output.find("\"executedCount\":1") != std::string::npos, "c_api batch response payload");

        char* instance_id = nullptr;
        require(
            vivarium_host_get_instance_id(host, &instance_id) == VIVARIUM_C_OK && instance_id != nullptr,
            "c_api get_instance_id"
        );
        require(std::strlen(instance_id) > 0, "c_api instance_id non-empty");
        vivarium_c_string_free(instance_id);

        vivarium_host_destroy(host);
        std::filesystem::remove_all(tmp);
    }

}  // namespace

/// @brief Executes all standalone C++ unit test suites and reports completion.
/// @return `0` if every test suite passes, or `1` if an unhandled exception escapes.
int main()
{
    try
    {
        test_json_roundtrip_and_errors();
        test_lsp_framing();
        test_tensor_ref();
        test_contract_schema_dispatch_and_sdk_emit();
        test_shared_memory_arena();
        test_discovery_and_python_locator();
        test_stdlib_codecs_docstrings_and_schema_collisions();
        test_host_query_concurrency_quotas_and_diagnostics();
        test_c_api_runtime();
        std::cout << "ALL UNIT 1-3 TESTS PASSED\n";
        return 0;
    }
    catch (const std::exception& ex)
    {
        (void)std::fputs("Unhandled test exception: ", stderr);
        (void)std::fputs(ex.what(), stderr);
        (void)std::fputs("\n", stderr);
        (void)std::fflush(stderr);
        return 1;
    }
    catch (...)
    {
        (void)std::fputs("Unhandled unknown test exception.\n", stderr);
        (void)std::fflush(stderr);
        return 1;
    }
}
