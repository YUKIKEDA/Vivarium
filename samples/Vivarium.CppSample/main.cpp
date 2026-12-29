/// @file main.cpp
/// @brief Standalone C++20 sample host demonstrating SDK emission, zero-copy shared memory, and plugin supervision.
/// @details Exposes a minimal waveform CQRS contract, emits its typed Python SDK package, starts `VivariumHost`
/// with session discovery enabled, and executes `plugins/demo_plugin.py` via `VivariumHost::run_script`.

#include "vivarium/contract.hpp"
#include "vivarium/host.hpp"
#include "vivarium/sdk_emitter.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

/// @brief Sample waveform types exposed by `vivarium_cpp_sample`.
namespace cpp_sample
{

    /// @brief Supported synthetic waveform generator shapes.
    enum class WaveformKind : std::int32_t
    {
        /// @brief Sine wave oscillating between `-1` and `+1`.
        Sine = 0,
        /// @brief Linear ramp rising from `0` to `1`.
        Ramp = 1,
    };

    /// @brief Command allocating a float32 waveform buffer in OS shared memory.
    struct GenerateWaveformCommand
    {
        /// @brief Number of float32 samples to generate.
        std::int32_t sample_count = 64;
        /// @brief Waveform shape to synthesize.
        WaveformKind kind = WaveformKind::Sine;
    };

    /// @brief Query returning the peak absolute amplitude of a shared-memory waveform lease.
    struct MeasurePeakQuery
    {
        /// @brief Active shared-memory lease ID returned by `waveform.generate`.
        std::string lease_id;
    };

    /// @brief Summary metrics describing a generated waveform buffer.
    struct WaveformStatsDto
    {
        /// @brief Total number of samples inspected.
        std::int32_t count = 0;
        /// @brief Maximum absolute sample value.
        double peak = 0.0;
    };

    /// @brief Push event broadcast after a new waveform lease is generated.
    struct WaveformGeneratedEvent
    {
        /// @brief Lease identifier of the generated waveform.
        std::string lease_id;
        /// @brief Number of samples stored in the waveform.
        std::int32_t sample_count = 0;
    };

    /// @brief Holds parsed command-line options for the sample executable.
    struct SampleOptions
    {
        /// @brief Optional Python interpreter path used for running `plugins/demo_plugin.py`.
        std::string python_executable;
        /// @brief Optional path to `plugins/demo_plugin.py`.
        std::string script_path;
        /// @brief Optional output directory for the emitted Python SDK package.
        std::string sdk_out_dir;
        /// @brief When `true`, keeps the host running until interrupted for external attachment.
        bool wait_mode = false;
    };

}  // namespace cpp_sample

/// @brief Re-export `GenerateWaveformCommand` for global reflection macros.
using cpp_sample::GenerateWaveformCommand;
/// @brief Re-export `MeasurePeakQuery` for global reflection macros.
using cpp_sample::MeasurePeakQuery;
/// @brief Re-export `WaveformGeneratedEvent` for global reflection macros.
using cpp_sample::WaveformGeneratedEvent;
/// @brief Re-export `WaveformKind` for global reflection macros.
using cpp_sample::WaveformKind;
/// @brief Re-export `WaveformStatsDto` for global reflection macros.
using cpp_sample::WaveformStatsDto;

VIVARIUM_ENUM(
    WaveformKind,
    "Synthetic waveform shapes.",
    VIVARIUM_ENUM_VALUE(WaveformKind, Sine, "Sine wave oscillating between -1 and +1."),
    VIVARIUM_ENUM_VALUE(WaveformKind, Ramp, "Linear ramp rising from 0 to 1.")
)

VIVARIUM_DTO(
    GenerateWaveformCommand,
    "Generates a synthetic float32 waveform in OS shared memory.",
    vivarium::field("SampleCount", &GenerateWaveformCommand::sample_count, 64, "Number of float32 samples."),
    vivarium::field("Kind", &GenerateWaveformCommand::kind, WaveformKind::Sine, "Waveform shape.")
)

VIVARIUM_DTO(
    MeasurePeakQuery,
    "Measures the peak absolute amplitude of a waveform lease.",
    vivarium::field("LeaseId", &MeasurePeakQuery::lease_id, "Shared-memory lease identifier.")
)

VIVARIUM_DTO(
    WaveformStatsDto,
    "Peak statistics computed over a waveform buffer.",
    vivarium::field("Count", &WaveformStatsDto::count, "Sample count."),
    vivarium::field("Peak", &WaveformStatsDto::peak, "Maximum absolute amplitude.")
)

VIVARIUM_DTO(
    WaveformGeneratedEvent,
    "Broadcast when a new waveform buffer is generated.",
    vivarium::field("LeaseId", &WaveformGeneratedEvent::lease_id, "Generated lease identifier."),
    vivarium::field("SampleCount", &WaveformGeneratedEvent::sample_count, "Sample count.")
)

namespace
{

    /// @brief Parses CLI flags controlling Python executable, plugin script path, SDK output, and wait mode.
    /// @param[in] argc Number of command-line arguments.
    /// @param[in] argv Array of argument strings.
    /// @return Populated `SampleOptions` struct.
    cpp_sample::SampleOptions parse_args(int argc, char** argv)
    {
        cpp_sample::SampleOptions opts;
        for (int i = 1; i < argc; ++i)
        {
            const std::string_view arg(argv[i]);
            if (arg == "--python" && i + 1 < argc)
            {
                opts.python_executable = argv[++i];
            }
            else if (arg == "--script" && i + 1 < argc)
            {
                opts.script_path = argv[++i];
            }
            else if (arg == "--sdk-out" && i + 1 < argc)
            {
                opts.sdk_out_dir = argv[++i];
            }
            else if (arg == "--wait")
            {
                opts.wait_mode = true;
            }
        }
        return opts;
    }

    /// @brief Resolves the default `plugins/demo_plugin.py` path relative to the source file or working directory.
    /// @param[in] override_path Explicit script path from CLI, if provided.
    /// @return Resolved path to the demo plugin script.
    std::filesystem::path resolve_script_path(const std::string& override_path)
    {
        if (!override_path.empty())
        {
            return std::filesystem::path(override_path);
        }
        const auto beside_source = std::filesystem::path(__FILE__).parent_path() / "plugins" / "demo_plugin.py";
        if (std::filesystem::exists(beside_source))
        {
            return beside_source;
        }
        return std::filesystem::path("plugins") / "demo_plugin.py";
    }

}  // namespace

/// @brief Entry point for the standalone C++20 Vivarium sample host.
/// @param[in] argc Number of command-line arguments.
/// @param[in] argv Array of argument strings.
/// @return `0` on success, or non-zero if plugin execution or host setup fails.
int main(int argc, char** argv)
{
    const cpp_sample::SampleOptions opts = parse_args(argc, argv);
    const std::filesystem::path sdk_out = opts.sdk_out_dir.empty()
        ? (std::filesystem::temp_directory_path() / "vivarium_cpp_sample_sdk")
        : std::filesystem::path(opts.sdk_out_dir);
    const std::filesystem::path script_path = resolve_script_path(opts.script_path);

    vivarium::VivariumHost* host_ptr = nullptr;
    vivarium::ContractBuilder builder("cpp_sample_app", "CPP_SAMPLE_APP", "VivariumCppSample");
    builder.command<GenerateWaveformCommand>(
        "waveform.generate",
        [&host_ptr](const GenerateWaveformCommand& cmd, const vivarium::CancellationToken& ct) -> vivarium::TensorRef
    {
        ct.throw_if_cancelled();
        if (cmd.sample_count <= 0)
        {
            throw vivarium::ValidationException("sample_count must be positive.");
        }

        // Populate a float32 shared-memory buffer without copying over JSON-RPC.
        auto lease = host_ptr->shared_memory().allocate(
            vivarium::TensorRef::dtype_f32, {cmd.sample_count}, /*client_read_only=*/true
        );
        {
            auto pin = lease->pin();
            auto samples = pin.span<float>();
            for (std::size_t i = 0; i < samples.size(); ++i)
            {
                const double t = static_cast<double>(i) / static_cast<double>(cmd.sample_count);
                samples[i] = cmd.kind == WaveformKind::Sine
                    ? static_cast<float>(std::sin(2.0 * 3.14159265358979323846 * t))
                    : static_cast<float>(t);
            }
        }
        lease->flush();

        const vivarium::TensorRef ref = lease->descriptor();
        host_ptr->publish_event("waveform.generated", WaveformGeneratedEvent{ref.lease_id, cmd.sample_count});
        return ref;
    }, "Generates a synthetic float32 waveform in OS shared memory.",
        "Shared-memory TensorRef describing the generated float32 waveform."
    );
    builder.query<MeasurePeakQuery>(
        "waveform.measure_peak",
        [&host_ptr](const MeasurePeakQuery& q, const vivarium::CancellationToken& ct) -> WaveformStatsDto
    {
        ct.throw_if_cancelled();
        auto lease = host_ptr->shared_memory().try_get_lease(q.lease_id);
        if (!lease)
        {
            throw vivarium::ValidationException("Unknown waveform lease ID: " + q.lease_id);
        }
        auto pin = lease->pin();
        auto samples = pin.span<const float>();
        double peak = 0.0;
        for (float s : samples)
        {
            const double abs_val = std::fabs(static_cast<double>(s));
            if (abs_val > peak)
            {
                peak = abs_val;
            }
        }
        return WaveformStatsDto{static_cast<std::int32_t>(samples.size()), peak};
    }, "Computes the peak absolute amplitude of a shared-memory waveform.",
        "Sample count and maximum absolute amplitude."
    );
    builder.event<WaveformGeneratedEvent>("waveform.generated", "Emitted after a waveform buffer is allocated.");

    vivarium::Contract contract = builder.build();
    const std::string pkg_dir = vivarium::export_python_sdk(contract, sdk_out.string(), opts.python_executable);
    std::cout << "Emitted Python SDK to: " << pkg_dir << "\n";

    vivarium::VivariumHostOptions host_opts;
    host_opts.enable_session_discovery = true;
    host_opts.window_title = "Vivarium C++ Sample";
    host_opts.on_diagnostic = [](const vivarium::DiagnosticEvent& ev)
    {
        std::cerr << "[diagnostic] " << ev.message << "\n";
    };

    vivarium::VivariumHost host(std::move(contract), std::move(host_opts));
    host_ptr = &host;
    host.start();
    std::cout << "Host listening at: " << host.endpoint() << "\n";

    if (opts.wait_mode)
    {
        std::cout << "Waiting for external Python/Jupyter clients. Press Ctrl+C to stop.\n";
        std::atomic<bool> keep_running{true};
        while (keep_running.load())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }

    const vivarium::ProcessResult res = host.run_script(
        script_path.string(), opts.python_executable, sdk_out.string(),
        /*arguments=*/{},
        /*timeout=*/std::chrono::seconds(30),
        [](const vivarium::ProcessOutput& out) { std::cout << "[plugin] " << out.line << "\n"; }
    );
    host.stop();

    if (res.exit_code != 0)
    {
        std::cerr << "Plugin exited with code " << res.exit_code << "\n" << res.stderr_text << "\n";
        return 1;
    }
    return 0;
}
