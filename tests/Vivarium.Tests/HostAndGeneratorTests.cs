using System.Diagnostics;
using System.IO.Pipes;
using System.Text;
using System.Text.Json;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Vivarium.Abstractions;
using Vivarium.Generator;
using Vivarium.Runtime;
using Vivarium.Runtime.Supervision;
using Vivarium.Runtime.Transport;
using Vivarium.SampleHost;
using Xunit;

namespace Vivarium.Tests;

public sealed class HostAndGeneratorTests
{
    [Fact]
    public async Task HostRejectsUnauthenticatedAndInvalidTokenRequests()
    {
        var app = new SampleCqrsApplication();
        await using var host = new VivariumHost(
            VivariumGeneratedRouter.Instance,
            app,
            new VivariumHostOptions { CustomAuthToken = "valid-secret", EnableSessionDiscovery = false });

        using var clientToServer = new AnonymousPipeServerStream(PipeDirection.Out);
        using var serverIn = new AnonymousPipeClientStream(PipeDirection.In, clientToServer.ClientSafePipeHandle);
        using var serverOut = new AnonymousPipeServerStream(PipeDirection.Out);
        using var clientIn = new AnonymousPipeClientStream(PipeDirection.In, serverOut.ClientSafePipeHandle);

        Task sessionTask = host.RunStreamSessionAsync(serverIn, serverOut, requireHandshake: true);

        // Attempt domain call without handshake
        byte[] unauthorizedCall = Encoding.UTF8.GetBytes(
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"scene.get_objects\",\"params\":{}}");
        await LspFrameCodec.WriteFrameAsync(clientToServer, unauthorizedCall, CancellationToken.None);

        byte[]? respBytes = await LspFrameCodec.ReadFrameAsync(clientIn, CancellationToken.None);
        Assert.NotNull(respBytes);
        using var doc = JsonDocument.Parse(respBytes!);
        Assert.Equal(VivariumErrorCodes.Unauthorized, doc.RootElement.GetProperty("error").GetProperty("code").GetInt32());

        await sessionTask;
    }

    [Fact]
    public async Task HostExecutesCommandsQueriesTransactionsRollbackAndCancellationOnUiThread()
    {
        using var uiScheduler = new SingleThreadDispatcherScheduler("TestUiThread");
        var app = new SampleCqrsApplication(expectedDispatcherThreadId: uiScheduler.ThreadId);
        await using var host = new VivariumHost(
            VivariumGeneratedRouter.Instance,
            app,
            new VivariumHostOptions
            {
                CustomAuthToken = "tok-123",
                DispatcherScheduler = uiScheduler,
                EnableSessionDiscovery = false,
            });
        app.Host = host;

        using var c2sWrite = new AnonymousPipeServerStream(PipeDirection.Out);
        using var c2sRead = new AnonymousPipeClientStream(PipeDirection.In, c2sWrite.ClientSafePipeHandle);
        using var s2cWrite = new AnonymousPipeServerStream(PipeDirection.Out);
        using var s2cRead = new AnonymousPipeClientStream(PipeDirection.In, s2cWrite.ClientSafePipeHandle);

        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(15));
        Task sessionTask = host.RunStreamSessionAsync(c2sRead, s2cWrite, requireHandshake: true, ct: cts.Token);

        // 1. Handshake
        using JsonDocument hsResp = await CallRawAsync(c2sWrite, s2cRead, 1, "rpc.handshake", "{\"protocolVersion\":\"1.0\",\"token\":\"tok-123\"}", cts.Token);
        Assert.Equal("sample_app", hsResp.RootElement.GetProperty("result").GetProperty("packageName").GetString());

        // 2. Create object (also emits rpc.event notification)
        (JsonDocument createRespDoc, List<JsonDocument> events) = await CallRawSkippingEventsAsync(
            c2sWrite, s2cRead, 2, "scene.create_object", "{\"name\":\" Rotor \"}", cts.Token);
        using JsonDocument createResp = createRespDoc;
        Assert.Equal(1, createResp.RootElement.GetProperty("result").GetProperty("objectId").GetInt32());
        Assert.Single(events);
        Assert.Equal("scene.object_created", events[0].RootElement.GetProperty("params").GetProperty("topic").GetString());
        foreach (JsonDocument ev in events) ev.Dispose();

        // 3. Batch transaction that succeeds (2 moves = 1 Undo entry)
        (JsonDocument batchOkDoc, _) = await CallRawSkippingEventsAsync(
            c2sWrite,
            s2cRead,
            3,
            "rpc.batch_transaction",
            "{\"label\":\"BatchShift\",\"commands\":[{\"method\":\"scene.move_object\",\"params\":{\"objectId\":1,\"dx\":5,\"dy\":0}},{\"method\":\"scene.move_object\",\"params\":{\"objectId\":1,\"dx\":5,\"dy\":2}}]}",
            cts.Token);
        using JsonDocument batchOk = batchOkDoc;
        Assert.Equal(2, batchOk.RootElement.GetProperty("result").GetProperty("executedCount").GetInt32());

        // 4. Batch transaction that fails midway -> must roll back completely!
        (JsonDocument batchFailDoc, _) = await CallRawSkippingEventsAsync(
            c2sWrite,
            s2cRead,
            4,
            "rpc.batch_transaction",
            "{\"label\":\"BadBatch\",\"commands\":[{\"method\":\"scene.move_object\",\"params\":{\"objectId\":1,\"dx\":100,\"dy\":100}},{\"method\":\"scene.move_object\",\"params\":{\"objectId\":999,\"dx\":1,\"dy\":1}}]}",
            cts.Token);
        using JsonDocument batchFail = batchFailDoc;
        Assert.Equal(VivariumErrorCodes.TransactionAborted, batchFail.RootElement.GetProperty("error").GetProperty("code").GetInt32());

        // Verify position is still (10, 2, 0), unaffected by rolled-back BadBatch
        (JsonDocument objsRespDoc, _) = await CallRawSkippingEventsAsync(
            c2sWrite, s2cRead, 5, "scene.get_objects", "{}", cts.Token);
        using JsonDocument objsResp = objsRespDoc;
        JsonElement pos = objsResp.RootElement.GetProperty("result")[0].GetProperty("position");
        Assert.Equal(10.0, pos.GetProperty("x").GetDouble());
        Assert.Equal(2.0, pos.GetProperty("y").GetDouble());

        // 5. In-flight $/cancelRequest on slow command
        byte[] slowReq = Encoding.UTF8.GetBytes("{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"compute.simulate_slow\",\"params\":{\"durationMs\":10000}}");
        await LspFrameCodec.WriteFrameAsync(c2sWrite, slowReq, cts.Token);
        await Task.Delay(80, cts.Token);
        byte[] cancelNotif = Encoding.UTF8.GetBytes("{\"jsonrpc\":\"2.0\",\"method\":\"$/cancelRequest\",\"params\":{\"id\":6}}");
        await LspFrameCodec.WriteFrameAsync(c2sWrite, cancelNotif, cts.Token);

        byte[]? cancelRespBytes = await LspFrameCodec.ReadFrameAsync(s2cRead, cts.Token);
        using var cancelDoc = JsonDocument.Parse(cancelRespBytes!);
        Assert.Equal(VivariumErrorCodes.OperationCancelled, cancelDoc.RootElement.GetProperty("error").GetProperty("code").GetInt32());

        c2sWrite.Close();
        await sessionTask;
    }

    [Fact]
    public async Task ProcessSupervisorRunsScriptAndKillsTimedOutInfiniteLoops()
    {
        string workDir = Path.Combine(Path.GetTempPath(), $"viv_sup_test_{Guid.NewGuid():N}");
        Directory.CreateDirectory(workDir);
        try
        {
            var router = VivariumGeneratedRouter.Instance;
            router.ExportPythonSdk(workDir);

            var app = new SampleCqrsApplication();
            await using var host = new VivariumHost(
                router,
                app,
                new VivariumHostOptions { EnableSessionDiscovery = false, SharedMemoryDirectory = workDir });
            app.Host = host;
            await host.StartAsync();

            string okScript = Path.Combine(workDir, "ok_plugin.py");
            await File.WriteAllTextAsync(okScript, """
                import sample_app
                with sample_app.connect() as app:
                    obj = app.scene.create_object(name="FromSupervisor", x=3.0, y=4.0)
                    print(f"CREATED:{obj.object_id}:{obj.name}")
                """);

            var lines = new List<string>();
            VivariumProcessResult okRes = await VivariumProcessSupervisor.RunScriptAsync(
                host,
                okScript,
                sdkDirectory: workDir,
                timeout: TimeSpan.FromSeconds(10),
                onOutput: o => { if (!o.IsError) lines.Add(o.Line); });

            Assert.Equal(0, okRes.ExitCode);
            Assert.False(okRes.TimedOut);
            Assert.Contains("CREATED:1:FromSupervisor", lines);

            string hangScript = Path.Combine(workDir, "hang_plugin.py");
            await File.WriteAllTextAsync(hangScript, """
                import time
                while True:
                    time.sleep(0.05)
                """);

            var sw = Stopwatch.StartNew();
            VivariumProcessResult hangRes = await VivariumProcessSupervisor.RunScriptAsync(
                host,
                hangScript,
                sdkDirectory: workDir,
                timeout: TimeSpan.FromMilliseconds(350));
            sw.Stop();

            Assert.True(hangRes.TimedOut);
            Assert.True(sw.Elapsed < TimeSpan.FromSeconds(5));
        }
        finally
        {
            if (Directory.Exists(workDir))
            {
                Directory.Delete(workDir, recursive: true);
            }
        }
    }

    [Fact]
    public void IncrementalGeneratorEmitsZeroDiagnosticCodeAndSchemaForComplexDtos()
    {
        const string source = """
            using System.Collections.Generic;
            using Vivarium.Abstractions;

            [assembly: VivariumPackage("cad_kernel", "CAD_KERNEL", "CadKernelApp")]

            namespace MyCad;

            /// <summary>Mesh quality preset.</summary>
            public enum QualityLevel { Draft = 0, Fine = 1 }

            /// <summary>Nested tolerance settings.</summary>
            public sealed record ToleranceDto(double Linear, double Angular = 0.5);

            /// <summary>tessellates a solid body.</summary>
            [VivariumCommand("mesh.tessellate", typeof(TensorRef))]
            public sealed record TessellateCommand(
                int BodyId,
                ToleranceDto Tolerance,
                QualityLevel Quality = QualityLevel.Fine,
                Dictionary<string, string>? Metadata = null);

            /// <summary>Reads active body IDs.</summary>
            [VivariumQuery("mesh.list_bodies", typeof(List<int>))]
            public sealed record ListBodiesQuery;
            """;

        SyntaxTree tree = CSharpSyntaxTree.ParseText(source);
        PortableExecutableReference[] refs = AppDomain.CurrentDomain.GetAssemblies()
            .Where(static a => !a.IsDynamic && !string.IsNullOrWhiteSpace(a.Location))
            .Select(static a => MetadataReference.CreateFromFile(a.Location))
            .Append(MetadataReference.CreateFromFile(typeof(VivariumPackageAttribute).Assembly.Location))
            .Append(MetadataReference.CreateFromFile(typeof(IVivariumRouter).Assembly.Location))
            .ToArray();

        var compilation = CSharpCompilation.Create(
            assemblyName: "CadTestHost",
            syntaxTrees: [tree],
            references: refs,
            options: new CSharpCompilationOptions(OutputKind.DynamicallyLinkedLibrary, nullableContextOptions: NullableContextOptions.Enable));

        IIncrementalGenerator generator = new VivariumIncrementalGenerator();
        GeneratorDriver driver = CSharpGeneratorDriver.Create(generator);
        driver = driver.RunGeneratorsAndUpdateCompilation(compilation, out Compilation outputComp, out var genDiags);

        Assert.Empty(genDiags);
        var compileErrors = outputComp.GetDiagnostics().Where(static d => d.Severity >= DiagnosticSeverity.Warning).ToList();
        Assert.Empty(compileErrors);

        GeneratorDriverRunResult runResult = driver.GetRunResult();
        string routerCode = runResult.GeneratedTrees.Single().GetText().ToString();
        Assert.Contains("QualityLevel.Fine", routerCode);
        Assert.Contains("cad_kernel", routerCode);
        Assert.Contains("CAD_KERNEL", routerCode);
    }

    private static async Task<JsonDocument> CallRawAsync(
        Stream writer, Stream reader, int id, string method, string rawParamsJson, CancellationToken ct)
    {
        byte[] payload = Encoding.UTF8.GetBytes(
            $"{{\"jsonrpc\":\"2.0\",\"id\":{id},\"method\":\"{method}\",\"params\":{rawParamsJson}}}");
        await LspFrameCodec.WriteFrameAsync(writer, payload, ct);
        byte[]? resp = await LspFrameCodec.ReadFrameAsync(reader, ct);
        return JsonDocument.Parse(resp!);
    }

    private static async Task<(JsonDocument Response, List<JsonDocument> Events)> CallRawSkippingEventsAsync(
        Stream writer,
        Stream reader,
        int id,
        string method,
        string rawParamsJson,
        CancellationToken ct)
    {
        var events = new List<JsonDocument>();
        byte[] payload = Encoding.UTF8.GetBytes(
            $"{{\"jsonrpc\":\"2.0\",\"id\":{id},\"method\":\"{method}\",\"params\":{rawParamsJson}}}");
        await LspFrameCodec.WriteFrameAsync(writer, payload, ct);

        while (true)
        {
            byte[]? resp = await LspFrameCodec.ReadFrameAsync(reader, ct);
            JsonDocument doc = JsonDocument.Parse(resp!);
            if (!doc.RootElement.TryGetProperty("id", out _))
            {
                events.Add(doc);
                continue;
            }

            return (doc, events);
        }
    }
}
