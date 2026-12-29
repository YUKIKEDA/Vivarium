/// @file cpp_unit_tests.cpp
/// @brief Standalone C++ unit tests covering Vivarium's core runtime layers.
/// @details Exercises JSON parsing/formatting, LSP framing, `TensorRef` serialization, contract reflection and SDK
/// emission, dispatcher thread affinity, shared-memory lease ownership, session discovery, and Python resolution.

#include "vivarium/contract.hpp"
#include "vivarium/discovery.hpp"
#include "vivarium/dispatcher.hpp"
#include "vivarium/errors.hpp"
#include "vivarium/json.hpp"
#include "vivarium/schema.hpp"
#include "vivarium/sdk_emitter.hpp"
#include "vivarium/shared_memory.hpp"
#include "vivarium/supervision.hpp"
#include "vivarium/tensor_ref.hpp"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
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
