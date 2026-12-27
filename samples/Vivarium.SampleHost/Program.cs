using System.Text;
using System.Text.Json;
using System.Text.Json.Serialization;
using Vivarium.Runtime;
using Vivarium.Runtime.Supervision;

namespace Vivarium.SampleHost;

internal sealed record ReadyBanner(
    string Endpoint,
    string Token,
    int Pid,
    string? SessionFile);

[JsonSerializable(typeof(ReadyBanner))]
[JsonSourceGenerationOptions(PropertyNamingPolicy = JsonKnownNamingPolicy.CamelCase)]
internal sealed partial class SampleBannerJsonContext : JsonSerializerContext
{
}

/// <summary>
/// Command-line entry point for the Vivarium SampleHost application.
/// </summary>
public static class Program
{
    /// <summary>
    /// Entry point supporting <c>--emit-sdk</c>, <c>--emit-schema</c>, <c>--run-script</c>, and <c>--serve</c>.
    /// </summary>
    public static async Task<int> Main(string[] args)
    {
        var router = VivariumGeneratedRouter.Instance;

        for (int i = 0; i < args.Length; i++)
        {
            if (args[i] == "--emit-sdk" && i + 1 < args.Length)
            {
                string pkgPath = router.ExportPythonSdk(args[i + 1]);
                Console.WriteLine(pkgPath);
                return 0;
            }

            if (args[i] == "--emit-schema" && i + 1 < args.Length)
            {
                await File.WriteAllTextAsync(args[i + 1], router.SchemaJson, new UTF8Encoding(false)).ConfigureAwait(false);
                Console.WriteLine(args[i + 1]);
                return 0;
            }
        }

        string? sessionDir = GetOption(args, "--session-dir");
        string? shmDir = GetOption(args, "--shm-dir");
        string? title = GetOption(args, "--title") ?? "SampleHost - Vivarium";
        string? runScript = GetOption(args, "--run-script");
        string? sdkDir = GetOption(args, "--sdk-dir");
        string? timeoutMsStr = GetOption(args, "--timeout-ms");

        using var uiScheduler = new SingleThreadDispatcherScheduler();
        var app = new SampleCqrsApplication(expectedDispatcherThreadId: uiScheduler.ThreadId);

        var options = new VivariumHostOptions
        {
            WindowTitle = title,
            SessionDiscoveryBaseDirectory = sessionDir,
            SharedMemoryDirectory = shmDir,
            DispatcherScheduler = uiScheduler,
            EnableSessionDiscovery = true,
        };

        await using var host = new VivariumHost(router, app, options);
        app.Host = host;
        await host.StartAsync().ConfigureAwait(false);

        if (!string.IsNullOrWhiteSpace(runScript))
        {
            string tempSdkDir = sdkDir ?? Path.Combine(Path.GetTempPath(), $"vivarium_sdk_{Guid.NewGuid():N}");
            bool createdTempSdk = sdkDir is null;
            if (createdTempSdk)
            {
                router.ExportPythonSdk(tempSdkDir);
            }

            try
            {
                TimeSpan? timeout = int.TryParse(timeoutMsStr, out int ms) && ms > 0
                    ? TimeSpan.FromMilliseconds(ms)
                    : null;

                VivariumProcessResult res = await VivariumProcessSupervisor.RunScriptAsync(
                    host,
                    runScript,
                    sdkDirectory: tempSdkDir,
                    timeout: timeout,
                    onOutput: static line =>
                    {
                        if (line.IsError)
                        {
                            Console.Error.WriteLine(line.Line);
                        }
                        else
                        {
                            Console.WriteLine(line.Line);
                        }
                    }).ConfigureAwait(false);

                return res.TimedOut ? 124 : res.ExitCode;
            }
            finally
            {
                if (createdTempSdk && Directory.Exists(tempSdkDir))
                {
                    try
                    {
                        Directory.Delete(tempSdkDir, recursive: true);
                    }
                    catch (IOException)
                    {
                    }
                }
            }
        }

        // Default / --serve mode: print JSON ready banner and run until stdin closes or SIGINT.
        var banner = new ReadyBanner(
            Endpoint: host.Endpoint!,
            Token: host.AuthToken,
            Pid: Environment.ProcessId,
            SessionFile: host.SessionFilePath);
        Console.WriteLine(JsonSerializer.Serialize(banner, SampleBannerJsonContext.Default.ReadyBanner));
        await Console.Out.FlushAsync().ConfigureAwait(false);

        using var stopCts = new CancellationTokenSource();
        Console.CancelKeyPress += (_, e) =>
        {
            e.Cancel = true;
            stopCts.Cancel();
        };

        try
        {
            while (!stopCts.Token.IsCancellationRequested)
            {
                string? line = await Console.In.ReadLineAsync(stopCts.Token).ConfigureAwait(false);
                if (line is null || string.Equals(line.Trim(), "quit", StringComparison.OrdinalIgnoreCase))
                {
                    break;
                }
            }
        }
        catch (OperationCanceledException)
        {
        }

        return 0;
    }

    private static string? GetOption(string[] args, string flag)
    {
        for (int i = 0; i < args.Length - 1; i++)
        {
            if (string.Equals(args[i], flag, StringComparison.Ordinal))
            {
                return args[i + 1];
            }
        }

        return null;
    }
}
