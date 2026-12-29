/// @file main.cpp
/// @brief Entry point for the Vivarium C++ integration test host executable.
/// @details Supports `--emit-sdk`, `--emit-schema`, `--run-script`, and default `--serve` CLI modes while hosting
/// `TestCqrsApplication` on a dedicated single-thread dispatcher scheduler.

#include "vivarium/vivarium.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "test_cqrs_app.hpp"
#include "utf8_path.hpp"

#ifdef _WIN32
#    ifndef NOMINMAX
#        define NOMINMAX
#    endif
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
// clang-format off
#    include <windows.h>
#    include <shellapi.h>
// clang-format on
#endif

namespace
{

    /// @brief Flag set by `handle_sigint()` to break the `--serve` stdin loop cleanly.
    std::atomic<bool> g_stop_requested{false};

    /// @brief Signal handler for `SIGINT` that requests graceful host shutdown.
    void handle_sigint(int)
    {
        g_stop_requested.store(true, std::memory_order_release);
    }

    /// @brief Retrieves process command-line arguments encoded as UTF-8 strings.
    /// @param[in] argc Standard C argument count (used on non-Windows platforms).
    /// @param[in] argv Standard C argument vector (used on non-Windows platforms).
    /// @return Vector of UTF-8 argument strings including the executable name at index 0.
    std::vector<std::string> get_utf8_args(int argc, char** argv)
    {
#ifdef _WIN32
        (void)argc;
        (void)argv;
        int wargc = 0;
        // Read the native UTF-16 command line so non-ASCII paths survive regardless of ACP.
        LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
        std::vector<std::string> out;
        if (wargv != nullptr)
        {
            out.reserve(static_cast<std::size_t>(wargc));
            for (int i = 0; i < wargc; ++i)
            {
                out.push_back(vivarium::internal::wide_to_utf8(wargv[i]));
            }
            LocalFree(static_cast<HLOCAL>(wargv));
        }
        return out;
#else
        std::vector<std::string> out;
        out.reserve(static_cast<std::size_t>(argc));
        for (int i = 0; i < argc; ++i)
        {
            out.emplace_back(argv[i]);
        }
        return out;
#endif
    }

    /// @brief Looks up the value following a `--flag <value>` CLI argument pair.
    /// @param[in] args Full UTF-8 argument vector.
    /// @param[in] flag Option flag name to search for.
    /// @return The following argument string if found, or `std::nullopt`.
    std::optional<std::string> get_option(const std::vector<std::string>& args, std::string_view flag)
    {
        for (std::size_t i = 1; i + 1 < args.size(); ++i)
        {
            if (args[i] == flag)
            {
                return args[i + 1];
            }
        }
        return std::nullopt;
    }

    /// @brief Strips leading and trailing spaces, tabs, and line-ending characters from a line.
    /// @param[in] s Input line read from stdin.
    /// @return Trimmed line text.
    std::string trim_line(std::string s)
    {
        while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t'))
        {
            s.pop_back();
        }
        std::size_t b = 0;
        while (b < s.size() && (s[b] == ' ' || s[b] == '\t'))
        {
            ++b;
        }
        return s.substr(b);
    }

    /// @brief Compares two strings for ASCII case-insensitive equality.
    /// @param[in] a First string view.
    /// @param[in] b Second string view.
    /// @return `true` if both views have equal length and match under ASCII case folding.
    bool equals_ci_ascii(std::string_view a, std::string_view b) noexcept
    {
        if (a.size() != b.size())
        {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i)
        {
            unsigned char ca = static_cast<unsigned char>(a[i]);
            unsigned char cb = static_cast<unsigned char>(b[i]);
            if (ca != cb && (ca | 0x20u) != (cb | 0x20u))
            {
                return false;
            }
        }
        return true;
    }

}  // namespace

/// @brief Runs the Vivarium C++ test host in `--emit-sdk`, `--emit-schema`, `--run-script`, or `--serve` mode.
/// @param[in] argc Command-line argument count.
/// @param[in] argv Command-line argument vector.
/// @return `0` on success, child exit code (or `124` on timeout) in `--run-script` mode, or `1` on fatal error.
int main(int argc, char** argv)
{
    try
    {
        const auto args = get_utf8_args(argc, argv);

        vivarium::SingleThreadDispatcherScheduler ui_scheduler;
        vivarium_test_host::TestCqrsApplication app(ui_scheduler.thread_id());
        vivarium::Contract contract = app.build_contract();

        // Offline artifact generation modes: exit immediately without starting IPC or session discovery.
        for (std::size_t i = 1; i + 1 < args.size(); ++i)
        {
            if (args[i] == "--emit-sdk")
            {
                const std::string pkg_dir = vivarium::export_python_sdk(contract, args[i + 1]);
                std::cout << pkg_dir << "\n" << std::flush;
                return 0;
            }
            if (args[i] == "--emit-schema")
            {
                const auto out_path = vivarium::internal::path_from_utf8(args[i + 1]);
                if (out_path.has_parent_path())
                {
                    std::filesystem::create_directories(out_path.parent_path());
                }
                std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
                ofs << contract.schema_json();
                ofs.close();
                std::cout << args[i + 1] << "\n" << std::flush;
                return 0;
            }
        }

        const auto session_dir = get_option(args, "--session-dir");
        const auto shm_dir = get_option(args, "--shm-dir");
        const auto title = get_option(args, "--title").value_or("TestHost - Vivarium");
        const auto run_script = get_option(args, "--run-script");
        const auto sdk_dir = get_option(args, "--sdk-dir");
        const auto timeout_ms_str = get_option(args, "--timeout-ms");

        vivarium::VivariumHostOptions options;
        options.window_title = title;
        if (session_dir.has_value())
        {
            options.session_discovery_base_directory = *session_dir;
        }
        if (shm_dir.has_value())
        {
            options.shared_memory_directory = *shm_dir;
        }
        options.dispatcher_scheduler = &ui_scheduler;
        options.enable_session_discovery = true;

        vivarium::VivariumHost host(std::move(contract), std::move(options));
        app.set_host(&host);
        host.start();

        // --run-script mode: optionally materialize a temporary SDK, execute the Python script, and forward output.
        if (run_script.has_value() && !run_script->empty())
        {
            std::filesystem::path temp_sdk_dir;
            bool created_temp_sdk = false;
            std::string effective_sdk_dir;
            if (sdk_dir.has_value() && !sdk_dir->empty())
            {
                effective_sdk_dir = *sdk_dir;
            }
            else
            {
                temp_sdk_dir = std::filesystem::temp_directory_path()
                    / vivarium::internal::path_from_utf8("vivarium_cpp_sdk_" + vivarium::internal::random_hex_bytes(8));
                effective_sdk_dir = vivarium::internal::path_to_utf8(temp_sdk_dir);
                (void)vivarium::export_python_sdk(host.contract(), effective_sdk_dir);
                created_temp_sdk = true;
            }

            std::optional<std::chrono::milliseconds> timeout;
            if (timeout_ms_str.has_value())
            {
                try
                {
                    const int ms = std::stoi(*timeout_ms_str);
                    if (ms > 0)
                    {
                        timeout = std::chrono::milliseconds(ms);
                    }
                }
                catch (...)
                {
                }
            }

            const vivarium::ProcessResult res = host.run_script(
                *run_script, {}, effective_sdk_dir, {}, timeout, [](const vivarium::ProcessOutput& out)
            {
                if (out.is_error)
                {
                    std::cerr << out.line << "\n" << std::flush;
                }
                else
                {
                    std::cout << out.line << "\n" << std::flush;
                }
            }
            );

            // Remove the ephemeral SDK directory after the script exits, ignoring best-effort cleanup errors.
            if (created_temp_sdk)
            {
                std::error_code ec;
                std::filesystem::remove_all(temp_sdk_dir, ec);
            }
            host.stop();
            return res.timed_out ? 124 : res.exit_code;
        }

        // Default / --serve mode: print compact JSON ready banner and flush stdout immediately.
        vivarium::JsonObject banner;
        banner.set("endpoint", host.endpoint());
        banner.set("token", host.auth_token());
        banner.set("pid", static_cast<std::int64_t>(vivarium::internal::current_process_id()));
        if (!host.session_file_path().empty())
        {
            banner.set("sessionFile", host.session_file_path());
        }
        else
        {
            banner.set("sessionFile", nullptr);
        }
        const std::string banner_line = vivarium::to_json_string(banner) + "\n";
        std::cout << banner_line << std::flush;

        // Wait until SIGINT arrives, stdin closes, or the caller sends "quit".
        std::signal(SIGINT, handle_sigint);
        std::string line;
        while (!g_stop_requested.load(std::memory_order_acquire) && std::getline(std::cin, line))
        {
            if (equals_ci_ascii(trim_line(line), "quit"))
            {
                break;
            }
        }

        host.stop();
        return 0;
    }
    catch (const std::exception& ex)
    {
        (void)std::fputs("Fatal error: ", stderr);
        (void)std::fputs(ex.what(), stderr);
        (void)std::fputs("\n", stderr);
        (void)std::fflush(stderr);
        return 1;
    }
    catch (...)
    {
        (void)std::fputs("Fatal unknown error.\n", stderr);
        (void)std::fflush(stderr);
        return 1;
    }
}
