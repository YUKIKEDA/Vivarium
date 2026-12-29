using System.Collections.Concurrent;
using System.Collections.Immutable;
using System.Diagnostics;
using System.IO.Pipes;
using System.Net.Sockets;
using System.Runtime.Loader;
using System.Text;
using System.Text.Json;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Vivarium.Abstractions;
using Vivarium.Generator;
using Vivarium.Runtime;
using Vivarium.Runtime.Codegen;
using Vivarium.Runtime.Supervision;
using Vivarium.Runtime.Transport;
using Vivarium.TestHost;
using Xunit;

namespace Vivarium.Tests;

public sealed class HostAndGeneratorTests
{
    [Fact]
    public async Task HostRejectsUnauthenticatedAndInvalidTokenRequests()
    {
        var app = new TestCqrsApplication();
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
        var app = new TestCqrsApplication(expectedDispatcherThreadId: uiScheduler.ThreadId);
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

            var app = new TestCqrsApplication();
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

    [Fact]
    public async Task HostReleasesSharedMemoryLeasesOnClientDisconnect()
    {
        string shmDir = Path.Combine(Path.GetTempPath(), $"viv_shm_disc_{Guid.NewGuid():N}");
        Directory.CreateDirectory(shmDir);
        try
        {
            using var uiScheduler = new SingleThreadDispatcherScheduler("TestUiShmThread");
            var app = new TestCqrsApplication(expectedDispatcherThreadId: uiScheduler.ThreadId);
            await using var host = new VivariumHost(
                VivariumGeneratedRouter.Instance,
                app,
                new VivariumHostOptions
                {
                    CustomAuthToken = "tok-shm",
                    DispatcherScheduler = uiScheduler,
                    EnableSessionDiscovery = false,
                    SharedMemoryDirectory = shmDir,
                });
            app.Host = host;

            using var c2sWrite = new AnonymousPipeServerStream(PipeDirection.Out);
            using var c2sRead = new AnonymousPipeClientStream(PipeDirection.In, c2sWrite.ClientSafePipeHandle);
            using var s2cWrite = new AnonymousPipeServerStream(PipeDirection.Out);
            using var s2cRead = new AnonymousPipeClientStream(PipeDirection.In, s2cWrite.ClientSafePipeHandle);

            using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(15));
            Task sessionTask = host.RunStreamSessionAsync(c2sRead, s2cWrite, requireHandshake: true, ct: cts.Token);

            using JsonDocument hsResp = await CallRawAsync(c2sWrite, s2cRead, 1, "rpc.handshake", "{\"protocolVersion\":\"1.0\",\"token\":\"tok-shm\"}", cts.Token);
            Assert.Equal("sample_app", hsResp.RootElement.GetProperty("result").GetProperty("packageName").GetString());

            using JsonDocument allocResp = await CallRawAsync(c2sWrite, s2cRead, 2, "field.allocate_field", "{\"rows\":4,\"cols\":4,\"initialValue\":1.0}", cts.Token);
            string leaseId = allocResp.RootElement.GetProperty("result").GetProperty("leaseId").GetString()!;
            Assert.Equal(1, host.SharedMemory.ActiveLeaseCount);
            Assert.True(host.SharedMemory.TryGetLease(leaseId, out var lease));
            Assert.NotNull(lease!.OwnerSessionId);

            // Simulate abrupt client disconnect without calling rpc.shm.release.
            c2sWrite.Close();
            await sessionTask;

            Assert.Equal(0, host.SharedMemory.ActiveLeaseCount);
        }
        finally
        {
            if (Directory.Exists(shmDir))
            {
                Directory.Delete(shmDir, recursive: true);
            }
        }
    }

    [Fact]
    public async Task HostRollsBackInteractiveTransactionOnUiThreadWhenClientDisconnects()
    {
        using var uiScheduler = new SingleThreadDispatcherScheduler("TestUiTxDisconnect");
        var app = new TestCqrsApplication(expectedDispatcherThreadId: uiScheduler.ThreadId);
        await using var host = new VivariumHost(
            VivariumGeneratedRouter.Instance,
            app,
            new VivariumHostOptions
            {
                CustomAuthToken = "tok-tx",
                DispatcherScheduler = uiScheduler,
                EnableSessionDiscovery = false,
            });
        app.Host = host;

        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(15));

        using (var c2sWrite = new AnonymousPipeServerStream(PipeDirection.Out))
        using (var c2sRead = new AnonymousPipeClientStream(PipeDirection.In, c2sWrite.ClientSafePipeHandle))
        using (var s2cWrite = new AnonymousPipeServerStream(PipeDirection.Out))
        using (var s2cRead = new AnonymousPipeClientStream(PipeDirection.In, s2cWrite.ClientSafePipeHandle))
        {
            Task sessionA = host.RunStreamSessionAsync(c2sRead, s2cWrite, requireHandshake: true, ct: cts.Token);

            using JsonDocument hsA = await CallRawAsync(c2sWrite, s2cRead, 1, "rpc.handshake", "{\"protocolVersion\":\"1.0\",\"token\":\"tok-tx\"}", cts.Token);
            using JsonDocument beginA = await CallRawAsync(c2sWrite, s2cRead, 2, "rpc.tx.begin", "{\"label\":\"OrphanTx\"}", cts.Token);
            Assert.NotEmpty(beginA.RootElement.GetProperty("result").GetProperty("txId").GetString()!);

            (JsonDocument createADoc, List<JsonDocument> eventsA) = await CallRawSkippingEventsAsync(
                c2sWrite, s2cRead, 3, "scene.create_object", "{\"name\":\"Ghost\"}", cts.Token);
            createADoc.Dispose();
            foreach (JsonDocument ev in eventsA) ev.Dispose();

            // Disconnect without committing or rolling back.
            c2sWrite.Close();
            await sessionA;
        }

        // Verify state was rolled back on UI thread and a new transaction can start immediately.
        using (var c2sWrite = new AnonymousPipeServerStream(PipeDirection.Out))
        using (var c2sRead = new AnonymousPipeClientStream(PipeDirection.In, c2sWrite.ClientSafePipeHandle))
        using (var s2cWrite = new AnonymousPipeServerStream(PipeDirection.Out))
        using (var s2cRead = new AnonymousPipeClientStream(PipeDirection.In, s2cWrite.ClientSafePipeHandle))
        {
            Task sessionB = host.RunStreamSessionAsync(c2sRead, s2cWrite, requireHandshake: true, ct: cts.Token);

            using JsonDocument hsB = await CallRawAsync(c2sWrite, s2cRead, 1, "rpc.handshake", "{\"protocolVersion\":\"1.0\",\"token\":\"tok-tx\"}", cts.Token);
            using JsonDocument objsB = await CallRawAsync(c2sWrite, s2cRead, 2, "scene.get_objects", "{}", cts.Token);
            Assert.Empty(objsB.RootElement.GetProperty("result").EnumerateArray());

            using JsonDocument beginB = await CallRawAsync(c2sWrite, s2cRead, 3, "rpc.tx.begin", "{\"label\":\"FreshTx\"}", cts.Token);
            string txB = beginB.RootElement.GetProperty("result").GetProperty("txId").GetString()!;
            using JsonDocument commitB = await CallRawAsync(c2sWrite, s2cRead, 4, "rpc.tx.commit", $"{{\"txId\":\"{txB}\"}}", cts.Token);
            Assert.True(commitB.RootElement.GetProperty("result").GetProperty("ok").GetBoolean());

            c2sWrite.Close();
            await sessionB;
        }
    }

    [Fact]
    public async Task HostSerializesOtherSessionsWhileInteractiveTransactionIsOpen()
    {
        using var uiScheduler = new SingleThreadDispatcherScheduler("TestUiTxSerialize");
        var app = new TestCqrsApplication(expectedDispatcherThreadId: uiScheduler.ThreadId);
        await using var host = new VivariumHost(
            VivariumGeneratedRouter.Instance,
            app,
            new VivariumHostOptions
            {
                CustomAuthToken = "tok-ser",
                DispatcherScheduler = uiScheduler,
                EnableSessionDiscovery = false,
            });
        app.Host = host;

        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(15));

        using var aC2sW = new AnonymousPipeServerStream(PipeDirection.Out);
        using var aC2sR = new AnonymousPipeClientStream(PipeDirection.In, aC2sW.ClientSafePipeHandle);
        using var aS2cW = new AnonymousPipeServerStream(PipeDirection.Out);
        using var aS2cR = new AnonymousPipeClientStream(PipeDirection.In, aS2cW.ClientSafePipeHandle);

        using var bC2sW = new AnonymousPipeServerStream(PipeDirection.Out);
        using var bC2sR = new AnonymousPipeClientStream(PipeDirection.In, bC2sW.ClientSafePipeHandle);
        using var bS2cW = new AnonymousPipeServerStream(PipeDirection.Out);
        using var bS2cR = new AnonymousPipeClientStream(PipeDirection.In, bS2cW.ClientSafePipeHandle);

        Task sessionA = host.RunStreamSessionAsync(aC2sR, aS2cW, requireHandshake: true, ct: cts.Token);
        Task sessionB = host.RunStreamSessionAsync(bC2sR, bS2cW, requireHandshake: true, ct: cts.Token);

        using JsonDocument hsA = await CallRawAsync(aC2sW, aS2cR, 1, "rpc.handshake", "{\"protocolVersion\":\"1.0\",\"token\":\"tok-ser\"}", cts.Token);
        using JsonDocument hsB = await CallRawAsync(bC2sW, bS2cR, 1, "rpc.handshake", "{\"protocolVersion\":\"1.0\",\"token\":\"tok-ser\"}", cts.Token);

        using JsonDocument beginA = await CallRawAsync(aC2sW, aS2cR, 2, "rpc.tx.begin", "{\"label\":\"TxA\"}", cts.Token);
        string txA = beginA.RootElement.GetProperty("result").GetProperty("txId").GetString()!;

        (JsonDocument createADoc, List<JsonDocument> eventsA) = await CallRawSkippingEventsAsync(
            aC2sW, aS2cR, 3, "scene.create_object", "{\"name\":\"FromA\"}", cts.Token);
        createADoc.Dispose();
        foreach (JsonDocument ev in eventsA) ev.Dispose();

        // Session B sends create_object while Session A still owns the interactive transaction.
        Task<(JsonDocument Response, List<JsonDocument> Events)> bCreateTask = CallRawSkippingEventsAsync(
            bC2sW, bS2cR, 2, "scene.create_object", "{\"name\":\"FromB\"}", cts.Token);

        await Task.Delay(120, cts.Token);
        Assert.False(bCreateTask.IsCompleted);

        // Rolling back Session A must release the gate so Session B completes outside A's transaction.
        using JsonDocument rbA = await CallRawAsync(aC2sW, aS2cR, 4, "rpc.tx.rollback", $"{{\"txId\":\"{txA}\"}}", cts.Token);
        Assert.True(rbA.RootElement.GetProperty("result").GetProperty("ok").GetBoolean());

        (JsonDocument createBDoc, List<JsonDocument> eventsB) = await bCreateTask;
        createBDoc.Dispose();
        foreach (JsonDocument ev in eventsB) ev.Dispose();

        using JsonDocument objs = await CallRawAsync(bC2sW, bS2cR, 3, "scene.get_objects", "{}", cts.Token);
        JsonElement[] items = objs.RootElement.GetProperty("result").EnumerateArray().ToArray();
        Assert.Single(items);
        Assert.Equal("FromB", items[0].GetProperty("name").GetString());

        aC2sW.Close();
        bC2sW.Close();
        await Task.WhenAll(sessionA, sessionB);
    }

    [Fact]
    public async Task GeneratedRouterPreservesNullForNullableValueTypeParameters()
    {
        var app = new TestCqrsApplication();
        using JsonDocument createParams = JsonDocument.Parse("{\"name\":\"ProbeOnly\",\"kind\":1}");
        byte[]? created = await VivariumGeneratedRouter.Instance.DispatchAsync(
            "scene.create_object",
            createParams.RootElement,
            app,
            CancellationToken.None);
        Assert.NotNull(created);

        using JsonDocument queryParams = JsonDocument.Parse("{\"filterKind\":null}");
        byte[]? listBytes = await VivariumGeneratedRouter.Instance.DispatchAsync(
            "scene.get_objects",
            queryParams.RootElement,
            app,
            CancellationToken.None);
        Assert.NotNull(listBytes);
        using JsonDocument listDoc = JsonDocument.Parse(listBytes!);
        JsonElement[] items = listDoc.RootElement.EnumerateArray().ToArray();
        Assert.Single(items);
        Assert.Equal("ProbeOnly", items[0].GetProperty("name").GetString());
        Assert.Equal((int)EntityKind.Sensor, items[0].GetProperty("kind").GetInt32());
    }

    [Fact]
    public async Task IncrementalGeneratorHandlesNullableValueTypesNestedCollectionsAndJsonElement()
    {
        const string source = """
            using System.Collections.Generic;
            using System.Text.Json;
            using System.Threading;
            using System.Threading.Tasks;
            using Vivarium.Abstractions;

            [assembly: VivariumPackage("edge_case_app")]

            namespace EdgeCases;

            public enum Mode { First = 0, Second = 1 }
            public readonly record struct Point2D(double X, double Y);

            public sealed record NullableReport(
                bool HasInt,
                bool HasDouble,
                bool HasBool,
                bool HasEnum,
                bool HasStruct,
                bool FirstArrIsNull,
                bool DictValIsNull);

            [VivariumQuery("edge.check_nulls", typeof(NullableReport))]
            public sealed record CheckNullsQuery(
                int? MaybeInt = null,
                double? MaybeDouble = null,
                bool? MaybeBool = null,
                Mode? MaybeEnum = null,
                Point2D? MaybeStruct = null,
                int?[]? MaybeArr = null,
                Dictionary<string, int?>? MaybeDict = null);

            [VivariumQuery("edge.nested", typeof(Dictionary<string, Dictionary<string, int>>))]
            public sealed record NestedQuery(double[][] Matrix, List<int[]> Rows, Dictionary<string, Dictionary<string, int>> Map);

            public sealed record DynamicEnvelope(JsonElement Payload, JsonElement? OptionalPayload, object? DynamicScalar);

            [VivariumQuery("edge.echo_dynamic", typeof(DynamicEnvelope))]
            public sealed record EchoDynamicQuery(JsonElement Payload, JsonElement? OptionalPayload = null, object? DynamicScalar = null);

            public sealed class EchoBridge : IVivariumDispatcherBridge
            {
                public ValueTask ExecuteCommandAsync<TCommand>(TCommand command, CancellationToken ct) where TCommand : notnull =>
                    throw new VivariumMethodNotFoundException(typeof(TCommand).Name);

                public ValueTask<TResult> ExecuteCommandAsync<TCommand, TResult>(TCommand command, CancellationToken ct) where TCommand : notnull =>
                    throw new VivariumMethodNotFoundException(typeof(TCommand).Name);

                public ValueTask<TResult> ExecuteQueryAsync<TQuery, TResult>(TQuery query, CancellationToken ct) where TQuery : notnull
                {
                    object result = query switch
                    {
                        CheckNullsQuery q => new NullableReport(
                            q.MaybeInt.HasValue,
                            q.MaybeDouble.HasValue,
                            q.MaybeBool.HasValue,
                            q.MaybeEnum.HasValue,
                            q.MaybeStruct.HasValue,
                            q.MaybeArr is { Length: > 0 } && q.MaybeArr[0] is null,
                            q.MaybeDict is not null && q.MaybeDict.TryGetValue("k", out int? v) && v is null),
                        NestedQuery q => q.Map,
                        EchoDynamicQuery q => new DynamicEnvelope(q.Payload, q.OptionalPayload, q.DynamicScalar),
                        _ => throw new VivariumMethodNotFoundException(typeof(TQuery).Name),
                    };
                    return ValueTask.FromResult((TResult)result);
                }

                public ValueTask<IVivariumTransactionScope> BeginTransactionAsync(string label, CancellationToken ct) =>
                    ValueTask.FromResult<IVivariumTransactionScope>(NoOpVivariumTransactionScope.Instance);
            }
            """;

        (byte[] peBytes, _) = CompileGeneratedAssembly(source, "EdgeCaseHost");
        var alc = new AssemblyLoadContext("EdgeCaseAlc", isCollectible: true);
        try
        {
            using var peStream = new MemoryStream(peBytes);
            var asm = alc.LoadFromStream(peStream);
            var router = (IVivariumRouter)asm.GetType("EdgeCases.VivariumGeneratedRouter")!.GetProperty("Instance")!.GetValue(null)!;
            var bridge = (IVivariumDispatcherBridge)Activator.CreateInstance(asm.GetType("EdgeCases.EchoBridge")!)!;

            // 1. Nullable value types with explicit null stay null
            using (JsonDocument p1 = JsonDocument.Parse(
                "{\"maybeInt\":null,\"maybeDouble\":null,\"maybeBool\":null,\"maybeEnum\":null,\"maybeStruct\":null,\"maybeArr\":[null,5],\"maybeDict\":{\"k\":null}}"))
            {
                byte[]? res = await router.DispatchAsync("edge.check_nulls", p1.RootElement, bridge, CancellationToken.None);
                using JsonDocument doc = JsonDocument.Parse(res!);
                Assert.False(doc.RootElement.GetProperty("hasInt").GetBoolean());
                Assert.False(doc.RootElement.GetProperty("hasDouble").GetBoolean());
                Assert.False(doc.RootElement.GetProperty("hasBool").GetBoolean());
                Assert.False(doc.RootElement.GetProperty("hasEnum").GetBoolean());
                Assert.False(doc.RootElement.GetProperty("hasStruct").GetBoolean());
                Assert.True(doc.RootElement.GetProperty("firstArrIsNull").GetBoolean());
                Assert.True(doc.RootElement.GetProperty("dictValIsNull").GetBoolean());
            }

            // 2. Nested arrays and nested dictionaries serialize without CS0136
            using (JsonDocument p2 = JsonDocument.Parse(
                "{\"matrix\":[[1.0,2.0],[3.0]],\"rows\":[[1,2],[3]],\"map\":{\"a\":{\"x\":42}}}"))
            {
                byte[]? res = await router.DispatchAsync("edge.nested", p2.RootElement, bridge, CancellationToken.None);
                using JsonDocument doc = JsonDocument.Parse(res!);
                Assert.Equal(42, doc.RootElement.GetProperty("a").GetProperty("x").GetInt32());
            }

            // 3. JsonElement / JsonElement? / object? round-trip without turning into null
            using (JsonDocument p3 = JsonDocument.Parse(
                "{\"payload\":{\"nested\":[1,true,\"ok\"]},\"optionalPayload\":{\"opt\":7},\"dynamicScalar\":\"hello\"}"))
            {
                byte[]? res = await router.DispatchAsync("edge.echo_dynamic", p3.RootElement, bridge, CancellationToken.None);
                using JsonDocument doc = JsonDocument.Parse(res!);
                Assert.Equal("ok", doc.RootElement.GetProperty("payload").GetProperty("nested")[2].GetString());
                Assert.Equal(7, doc.RootElement.GetProperty("optionalPayload").GetProperty("opt").GetInt32());
                Assert.Equal("hello", doc.RootElement.GetProperty("dynamicScalar").GetString());
            }
        }
        finally
        {
            alc.Unload();
        }
    }

    private static (byte[] PeBytes, string GeneratedRouterCode) CompileGeneratedAssembly(string source, string assemblyName)
    {
        SyntaxTree tree = CSharpSyntaxTree.ParseText(source);
        PortableExecutableReference[] refs = AppDomain.CurrentDomain.GetAssemblies()
            .Where(static a => !a.IsDynamic && !string.IsNullOrWhiteSpace(a.Location))
            .Select(static a => MetadataReference.CreateFromFile(a.Location))
            .Append(MetadataReference.CreateFromFile(typeof(VivariumPackageAttribute).Assembly.Location))
            .Append(MetadataReference.CreateFromFile(typeof(IVivariumRouter).Assembly.Location))
            .ToArray();

        var compilation = CSharpCompilation.Create(
            assemblyName: assemblyName,
            syntaxTrees: [tree],
            references: refs,
            options: new CSharpCompilationOptions(OutputKind.DynamicallyLinkedLibrary, nullableContextOptions: NullableContextOptions.Enable));

        IIncrementalGenerator generator = new VivariumIncrementalGenerator();
        GeneratorDriver driver = CSharpGeneratorDriver.Create(generator);
        driver = driver.RunGeneratorsAndUpdateCompilation(compilation, out Compilation outputComp, out var genDiags);
        Assert.Empty(genDiags);

        using var ms = new MemoryStream();
        var emitResult = outputComp.Emit(ms);
        Assert.True(emitResult.Success, string.Join(Environment.NewLine, emitResult.Diagnostics));
        Assert.Empty(outputComp.GetDiagnostics().Where(static d => d.Severity >= DiagnosticSeverity.Warning));

        string routerCode = driver.GetRunResult().GeneratedTrees.Single().GetText().ToString();
        return (ms.ToArray(), routerCode);
    }

    [Fact]
    public void GeneratorAndEmitterEscapePythonKeywordsAndFallbackNonNullDefaults()
    {
        const string source = """
            using Vivarium.Abstractions;

            [assembly: VivariumPackage("kw_csharp_app")]

            namespace KwHost;

            public sealed record ToleranceDto(double Linear, double Angular = 0.5);

            [VivariumCommand("global.import", typeof(ToleranceDto))]
            public sealed record ImportCommand(string From, string Class, bool Async = false);
            """;

        (byte[] peBytes, _) = CompileGeneratedAssembly(source, "KwTestHost");
        string outDir = Path.Combine(Path.GetTempPath(), $"viv_kw_emit_{Guid.NewGuid():N}");
        var alc = new AssemblyLoadContext("KwEmitAlc", isCollectible: true);
        try
        {
            using var peStream = new MemoryStream(peBytes);
            var asm = alc.LoadFromStream(peStream);
            var router = (IVivariumRouter)asm.GetType("KwHost.VivariumGeneratedRouter")!.GetProperty("Instance")!.GetValue(null)!;
            string pkgDir = Vivarium.Runtime.Codegen.VivariumPythonSdkEmitter.EmitFromSchemaJson(router.SchemaJson, outDir);

            string initPy = File.ReadAllText(Path.Combine(pkgDir, "__init__.py"));
            string typesPy = File.ReadAllText(Path.Combine(pkgDir, "types.py"));

            Assert.Contains("def import_(", initPy);
            Assert.Contains("from_: str", initPy);
            Assert.Contains("class_: str", initPy);
            Assert.Contains("async_: bool = False", initPy);
            Assert.Contains("\"from\": from_", initPy);
            Assert.Contains("self.global_ = GlobalNamespace(self)", initPy);
            Assert.Contains("angular=(0.5 if \"angular\" not in raw else float(raw[\"angular\"])),", typesPy);
        }
        finally
        {
            alc.Unload();
            if (Directory.Exists(outDir))
            {
                Directory.Delete(outDir, recursive: true);
            }
        }
    }

    [Fact]
    public void IncrementalGeneratorCachesOutputOnUnrelatedSyntaxEdits()
    {
        const string initialSource = """
            using Vivarium.Abstractions;

            [assembly: VivariumPackage("cache_app")]

            namespace CacheTest;

            [VivariumCommand("ops.ping_item")]
            public sealed record PingItemCommand(int Id);
            """;

        const string updatedSource = initialSource + """

            public sealed class UnrelatedHelper
            {
                public int Compute() => 42;
            }
            """;

        PortableExecutableReference[] refs = AppDomain.CurrentDomain.GetAssemblies()
            .Where(static a => !a.IsDynamic && !string.IsNullOrWhiteSpace(a.Location))
            .Select(static a => MetadataReference.CreateFromFile(a.Location))
            .Append(MetadataReference.CreateFromFile(typeof(VivariumPackageAttribute).Assembly.Location))
            .Append(MetadataReference.CreateFromFile(typeof(IVivariumRouter).Assembly.Location))
            .ToArray();

        SyntaxTree tree1 = CSharpSyntaxTree.ParseText(initialSource);
        var comp1 = CSharpCompilation.Create(
            assemblyName: "CacheHost",
            syntaxTrees: [tree1],
            references: refs,
            options: new CSharpCompilationOptions(OutputKind.DynamicallyLinkedLibrary, nullableContextOptions: NullableContextOptions.Enable));

        IIncrementalGenerator generator = new VivariumIncrementalGenerator();
        GeneratorDriver driver = CSharpGeneratorDriver.Create(
            [generator.AsSourceGenerator()],
            driverOptions: new GeneratorDriverOptions(default, trackIncrementalGeneratorSteps: true));

        driver = driver.RunGenerators(comp1);
        SyntaxTree tree2 = tree1.WithChangedText(Microsoft.CodeAnalysis.Text.SourceText.From(updatedSource));
        var comp2 = comp1.ReplaceSyntaxTree(tree1, tree2);
        driver = driver.RunGenerators(comp2);

        GeneratorRunResult genResult = driver.GetRunResult().Results.Single();
        var outputReasons = genResult.TrackedOutputSteps
            .SelectMany(static kv => kv.Value)
            .SelectMany(static step => step.Outputs)
            .Select(static output => output.Reason)
            .ToList();

        Assert.NotEmpty(outputReasons);
        Assert.All(outputReasons, static r =>
            Assert.True(
                r is IncrementalStepRunReason.Cached or IncrementalStepRunReason.Unchanged,
                $"Expected Cached or Unchanged on unrelated edit, got {r}."));
    }

    [Fact]
    public void ExportPythonSdkEmitsInstallablePyProjectToml()
    {
        string outDir = Path.Combine(Path.GetTempPath(), $"viv_pkg_test_{Guid.NewGuid():N}");
        Directory.CreateDirectory(outDir);
        try
        {
            string pkgDir = VivariumGeneratedRouter.Instance.ExportPythonSdk(outDir);
            Assert.True(File.Exists(Path.Combine(pkgDir, "__init__.py")));
            string pyprojectPath = Path.Combine(outDir, "pyproject.toml");
            Assert.True(File.Exists(pyprojectPath));

            string content = File.ReadAllText(pyprojectPath, Encoding.UTF8);
            Assert.Contains("name = \"sample-app\"", content, StringComparison.Ordinal);
            Assert.Contains("include = [\"sample_app*\"]", content, StringComparison.Ordinal);
            Assert.Contains("\"sample_app\" = [\"py.typed\", \"*.pyi\"]", content, StringComparison.Ordinal);
        }
        finally
        {
            if (Directory.Exists(outDir))
            {
                Directory.Delete(outDir, recursive: true);
            }
        }
    }

    [Fact]
    public async Task HostEndpointIsImmediatelyConnectableAfterStartAsync()
    {
        var app = new TestCqrsApplication();
        await using var host = new VivariumHost(
            VivariumGeneratedRouter.Instance,
            app,
            new VivariumHostOptions
            {
                CustomAuthToken = "tok-immediate",
                EnableSessionDiscovery = false,
            });
        app.Host = host;
        await host.StartAsync();

        string endpoint = host.Endpoint!;
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(10));

        for (int i = 0; i < 5; i++)
        {
            if (OperatingSystem.IsWindows())
            {
                string pipeName = endpoint.StartsWith(@"\\.\pipe\", StringComparison.OrdinalIgnoreCase)
                    ? endpoint[@"\\.\pipe\".Length..]
                    : endpoint;
                await using var client = new NamedPipeClientStream(".", pipeName, PipeDirection.InOut, PipeOptions.Asynchronous);
                client.Connect(timeout: 0);
                using JsonDocument hsResp = await CallRawAsync(
                    client,
                    client,
                    1,
                    "rpc.handshake",
                    "{\"protocolVersion\":\"1.0\",\"token\":\"tok-immediate\"}",
                    cts.Token);
                Assert.Equal("sample_app", hsResp.RootElement.GetProperty("result").GetProperty("packageName").GetString());
            }
            else
            {
                using var socket = new Socket(AddressFamily.Unix, SocketType.Stream, ProtocolType.Unspecified);
                await socket.ConnectAsync(new UnixDomainSocketEndPoint(endpoint), cts.Token);
                await using var stream = new NetworkStream(socket, ownsSocket: false);
                using JsonDocument hsResp = await CallRawAsync(
                    stream,
                    stream,
                    1,
                    "rpc.handshake",
                    "{\"protocolVersion\":\"1.0\",\"token\":\"tok-immediate\"}",
                    cts.Token);
                Assert.Equal("sample_app", hsResp.RootElement.GetProperty("result").GetProperty("packageName").GetString());
            }
        }
    }

    [Fact]
    public async Task HostDisposeRacingWithEventBroadcastAndStreamSessionsDoesNotThrow()
    {
        var app = new TestCqrsApplication();
        var host = new VivariumHost(
            VivariumGeneratedRouter.Instance,
            app,
            new VivariumHostOptions
            {
                CustomAuthToken = "tok-stress",
                EnableSessionDiscovery = false,
            });
        app.Host = host;

        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(10));
        var sessionTasks = new List<Task>();
        var drainTasks = new List<Task>();
        var clientWriters = new List<AnonymousPipeServerStream>();
        var serverWriters = new List<AnonymousPipeServerStream>();
        var pipesToDispose = new List<IDisposable>();

        try
        {
            for (int i = 0; i < 4; i++)
            {
                var c2sW = new AnonymousPipeServerStream(PipeDirection.Out);
                var c2sR = new AnonymousPipeClientStream(PipeDirection.In, c2sW.ClientSafePipeHandle);
                var s2cW = new AnonymousPipeServerStream(PipeDirection.Out);
                var s2cR = new AnonymousPipeClientStream(PipeDirection.In, s2cW.ClientSafePipeHandle);
                clientWriters.Add(c2sW);
                serverWriters.Add(s2cW);
                pipesToDispose.AddRange([c2sW, c2sR, s2cW, s2cR]);

                sessionTasks.Add(host.RunStreamSessionAsync(c2sR, s2cW, requireHandshake: true, ct: cts.Token));
                using JsonDocument hs = await CallRawAsync(
                    c2sW, s2cR, 1, "rpc.handshake", "{\"protocolVersion\":\"1.0\",\"token\":\"tok-stress\"}", cts.Token);
                Assert.Equal("sample_app", hs.RootElement.GetProperty("result").GetProperty("packageName").GetString());

                drainTasks.Add(Task.Run(async () =>
                {
                    byte[] buf = new byte[4096];
                    try
                    {
                        while (await s2cR.ReadAsync(buf).ConfigureAwait(false) > 0)
                        {
                        }
                    }
                    catch
                    {
                    }
                }, CancellationToken.None));
            }

            Task broadcaster = Task.Run(async () =>
            {
                for (int i = 0; i < 100; i++)
                {
                    try
                    {
                        await host.PublishEventAsync(
                            "scene.object_created",
                            new ObjectCreatedEvent(i, $"Obj{i}", EntityKind.Mesh),
                            CancellationToken.None);
                    }
                    catch (ObjectDisposedException)
                    {
                        break;
                    }
                }
            }, cts.Token);

            await Task.Delay(10, cts.Token);
            await host.DisposeAsync();
            foreach (AnonymousPipeServerStream w in clientWriters)
            {
                w.Close();
            }

            foreach (AnonymousPipeServerStream w in serverWriters)
            {
                w.Close();
            }

            await broadcaster.WaitAsync(TimeSpan.FromSeconds(5));
            await Task.WhenAll(sessionTasks).WaitAsync(TimeSpan.FromSeconds(5));
            await Task.WhenAll(drainTasks).WaitAsync(TimeSpan.FromSeconds(5));
        }
        finally
        {
            foreach (IDisposable d in pipesToDispose)
            {
                d.Dispose();
            }
        }
    }

    [Fact]
    public async Task HostTimesOutIdleInteractiveTransactionAndUnblocksOtherSessions()
    {
        using var uiScheduler = new SingleThreadDispatcherScheduler("TestUiTxTimeout");
        var app = new TestCqrsApplication(expectedDispatcherThreadId: uiScheduler.ThreadId);
        await using var host = new VivariumHost(
            VivariumGeneratedRouter.Instance,
            app,
            new VivariumHostOptions
            {
                CustomAuthToken = "tok-idle",
                DispatcherScheduler = uiScheduler,
                EnableSessionDiscovery = false,
                InteractiveTransactionTimeout = TimeSpan.FromMilliseconds(1000),
            });
        app.Host = host;

        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(15));

        using var aC2sW = new AnonymousPipeServerStream(PipeDirection.Out);
        using var aC2sR = new AnonymousPipeClientStream(PipeDirection.In, aC2sW.ClientSafePipeHandle);
        using var aS2cW = new AnonymousPipeServerStream(PipeDirection.Out);
        using var aS2cR = new AnonymousPipeClientStream(PipeDirection.In, aS2cW.ClientSafePipeHandle);

        using var bC2sW = new AnonymousPipeServerStream(PipeDirection.Out);
        using var bC2sR = new AnonymousPipeClientStream(PipeDirection.In, bC2sW.ClientSafePipeHandle);
        using var bS2cW = new AnonymousPipeServerStream(PipeDirection.Out);
        using var bS2cR = new AnonymousPipeClientStream(PipeDirection.In, bS2cW.ClientSafePipeHandle);

        Task sessionA = host.RunStreamSessionAsync(aC2sR, aS2cW, requireHandshake: true, ct: cts.Token);
        Task sessionB = host.RunStreamSessionAsync(bC2sR, bS2cW, requireHandshake: true, ct: cts.Token);

        using (await CallRawAsync(aC2sW, aS2cR, 1, "rpc.handshake", "{\"protocolVersion\":\"1.0\",\"token\":\"tok-idle\"}", cts.Token)) { }
        using (await CallRawAsync(bC2sW, bS2cR, 1, "rpc.handshake", "{\"protocolVersion\":\"1.0\",\"token\":\"tok-idle\"}", cts.Token)) { }

        // (a) Sliding activity keeps the transaction alive and commits cleanly.
        using JsonDocument beginOk = await CallRawAsync(aC2sW, aS2cR, 2, "rpc.tx.begin", "{\"label\":\"ActiveTx\"}", cts.Token);
        string activeTxId = beginOk.RootElement.GetProperty("result").GetProperty("txId").GetString()!;
        for (int i = 0; i < 6; i++)
        {
            await Task.Delay(200, cts.Token);
            (JsonDocument createOk, List<JsonDocument> evs) = await CallRawSkippingEventsAsync(
                aC2sW, aS2cR, 10 + i, "scene.create_object", $"{{\"name\":\"Alive{i}\"}}", cts.Token);
            Assert.True(createOk.RootElement.TryGetProperty("result", out _), createOk.RootElement.GetRawText());
            createOk.Dispose();
            foreach (JsonDocument ev in evs) ev.Dispose();
        }

        using JsonDocument commitOk = await CallRawAsync(aC2sW, aS2cR, 20, "rpc.tx.commit", $"{{\"txId\":\"{activeTxId}\"}}", cts.Token);
        Assert.True(commitOk.RootElement.TryGetProperty("result", out JsonElement commitRes), commitOk.RootElement.GetRawText());
        Assert.True(commitRes.GetProperty("ok").GetBoolean());

        // (b) Idle transaction rolls back on UI thread and unblocks session B.
        using JsonDocument beginIdle = await CallRawAsync(aC2sW, aS2cR, 30, "rpc.tx.begin", "{\"label\":\"IdleTx\"}", cts.Token);
        string idleTxId = beginIdle.RootElement.GetProperty("result").GetProperty("txId").GetString()!;
        (JsonDocument ghostResp, List<JsonDocument> ghostEvs) = await CallRawSkippingEventsAsync(
            aC2sW, aS2cR, 31, "scene.create_object", "{\"name\":\"GhostIdle\"}", cts.Token);
        ghostResp.Dispose();
        foreach (JsonDocument ev in ghostEvs) ev.Dispose();

        // Session B waits until Session A's idle transaction auto-rolls back.
        (JsonDocument bObjs, List<JsonDocument> bEvs) = await CallRawSkippingEventsAsync(
            bC2sW, bS2cR, 2, "scene.get_objects", "{}", cts.Token);
        using JsonDocument bObjsScope = bObjs;
        foreach (JsonDocument ev in bEvs) ev.Dispose();
        JsonElement[] bItems = bObjs.RootElement.GetProperty("result").EnumerateArray().ToArray();
        Assert.Equal(6, bItems.Length);
        Assert.DoesNotContain(bItems, static el => el.GetProperty("name").GetString() == "GhostIdle");

        // Timed-out session A must get TransactionAborted on commit.
        using JsonDocument commitIdle = await CallRawAsync(aC2sW, aS2cR, 32, "rpc.tx.commit", $"{{\"txId\":\"{idleTxId}\"}}", cts.Token);
        Assert.Equal(
            VivariumErrorCodes.TransactionAborted,
            commitIdle.RootElement.GetProperty("error").GetProperty("code").GetInt32());

        aC2sW.Close();
        bC2sW.Close();
        await Task.WhenAll(sessionA, sessionB);
    }

    [Fact]
    public async Task HostBlocksSameSessionPostTimeoutQueriesUntilRollbackCompletes()
    {
        var rollbackStarted = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        var allowRollbackFinish = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        var queryExecuted = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        var inner = new TestCqrsApplication();
        var bridge = new BlockingRollbackBridge(inner, rollbackStarted, allowRollbackFinish, queryExecuted);

        using var uiScheduler = new SingleThreadDispatcherScheduler("TestUiRollbackGate");
        await using var host = new VivariumHost(
            VivariumGeneratedRouter.Instance,
            bridge,
            new VivariumHostOptions
            {
                CustomAuthToken = "tok-gate",
                DispatcherScheduler = uiScheduler,
                EnableSessionDiscovery = false,
                InteractiveTransactionTimeout = TimeSpan.FromMilliseconds(150),
            });

        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(15));
        using var c2sW = new AnonymousPipeServerStream(PipeDirection.Out);
        using var c2sR = new AnonymousPipeClientStream(PipeDirection.In, c2sW.ClientSafePipeHandle);
        using var s2cW = new AnonymousPipeServerStream(PipeDirection.Out);
        using var s2cR = new AnonymousPipeClientStream(PipeDirection.In, s2cW.ClientSafePipeHandle);
        Task sessionTask = host.RunStreamSessionAsync(c2sR, s2cW, requireHandshake: true, ct: cts.Token);

        try
        {
            using (await CallRawAsync(c2sW, s2cR, 1, "rpc.handshake", "{\"protocolVersion\":\"1.0\",\"token\":\"tok-gate\"}", cts.Token)) { }

            using JsonDocument beginOk = await CallRawAsync(c2sW, s2cR, 2, "rpc.tx.begin", "{\"label\":\"RaceTx\"}", cts.Token);
            string txId = beginOk.RootElement.GetProperty("result").GetProperty("txId").GetString()!;

            // Wait until watchdog has entered DisposeAsync and paused mid-rollback.
            await rollbackStarted.Task.WaitAsync(TimeSpan.FromSeconds(5), cts.Token);

            // Client commit receives -32004 and clears session.TimedOutTxId while rollback is still executing.
            using JsonDocument commitErr = await CallRawAsync(c2sW, s2cR, 3, "rpc.tx.commit", $"{{\"txId\":\"{txId}\"}}", cts.Token);
            Assert.Equal(
                VivariumErrorCodes.TransactionAborted,
                commitErr.RootElement.GetProperty("error").GetProperty("code").GetInt32());

            // A follow-up query must wait for rollback completion instead of bypassing _transactionGate.
            Task<JsonDocument> queryTask = CallRawAsync(c2sW, s2cR, 4, "scene.get_objects", "{}", cts.Token);
            await Task.Delay(150, cts.Token);
            Assert.False(queryExecuted.Task.IsCompleted);
            Assert.False(queryTask.IsCompleted);

            allowRollbackFinish.TrySetResult();
            using JsonDocument queryOk = await queryTask.WaitAsync(TimeSpan.FromSeconds(5), cts.Token);
            Assert.True(queryExecuted.Task.IsCompleted);
            Assert.Empty(queryOk.RootElement.GetProperty("result").EnumerateArray());
        }
        finally
        {
            allowRollbackFinish.TrySetResult();
            c2sW.Close();
            await sessionTask.WaitAsync(TimeSpan.FromSeconds(5));
        }
    }

    private sealed class BlockingRollbackBridge(
        IVivariumDispatcherBridge inner,
        TaskCompletionSource rollbackStarted,
        TaskCompletionSource allowRollbackFinish,
        TaskCompletionSource queryExecuted) : IVivariumDispatcherBridge
    {
        public ValueTask ExecuteCommandAsync<TCommand>(TCommand command, CancellationToken ct) where TCommand : notnull =>
            inner.ExecuteCommandAsync(command, ct);

        public ValueTask<TResult> ExecuteCommandAsync<TCommand, TResult>(TCommand command, CancellationToken ct) where TCommand : notnull =>
            inner.ExecuteCommandAsync<TCommand, TResult>(command, ct);

        public ValueTask<TResult> ExecuteQueryAsync<TQuery, TResult>(TQuery query, CancellationToken ct) where TQuery : notnull
        {
            queryExecuted.TrySetResult();
            return inner.ExecuteQueryAsync<TQuery, TResult>(query, ct);
        }

        public ValueTask<IVivariumTransactionScope> BeginTransactionAsync(string label, CancellationToken ct) =>
            ValueTask.FromResult<IVivariumTransactionScope>(new BlockingTxScope(rollbackStarted, allowRollbackFinish));

        private sealed class BlockingTxScope(
            TaskCompletionSource rollbackStarted,
            TaskCompletionSource allowRollbackFinish) : IVivariumTransactionScope
        {
            public ValueTask CommitAsync(CancellationToken ct) => ValueTask.CompletedTask;

            public async ValueTask DisposeAsync()
            {
                rollbackStarted.TrySetResult();
                await allowRollbackFinish.Task.ConfigureAwait(false);
            }
        }
    }

    [Fact]
    public async Task HostHandlesConcurrentBurstConnections()
    {
        var app = new TestCqrsApplication();
        await using var host = new VivariumHost(
            VivariumGeneratedRouter.Instance,
            app,
            new VivariumHostOptions
            {
                CustomAuthToken = "tok-burst",
                EnableSessionDiscovery = false,
            });
        app.Host = host;
        await host.StartAsync();

        string endpoint = host.Endpoint!;
        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(15));

        Task[] clients = Enumerable.Range(0, 12).Select(async i =>
        {
            if (OperatingSystem.IsWindows())
            {
                string pipeName = endpoint.StartsWith(@"\\.\pipe\", StringComparison.OrdinalIgnoreCase)
                    ? endpoint[@"\\.\pipe\".Length..]
                    : endpoint;
                await using var client = new NamedPipeClientStream(".", pipeName, PipeDirection.InOut, PipeOptions.Asynchronous);
                await client.ConnectAsync(5000, cts.Token);
                using JsonDocument hs = await CallRawAsync(
                    client, client, 1, "rpc.handshake", "{\"protocolVersion\":\"1.0\",\"token\":\"tok-burst\"}", cts.Token);
                using JsonDocument ping = await CallRawAsync(client, client, 2, "rpc.ping", "{}", cts.Token);
                Assert.Equal("sample_app", ping.RootElement.GetProperty("result").GetProperty("packageName").GetString());
            }
            else
            {
                using var socket = new Socket(AddressFamily.Unix, SocketType.Stream, ProtocolType.Unspecified);
                await socket.ConnectAsync(new UnixDomainSocketEndPoint(endpoint), cts.Token);
                await using var stream = new NetworkStream(socket, ownsSocket: false);
                using JsonDocument hs = await CallRawAsync(
                    stream, stream, 1, "rpc.handshake", "{\"protocolVersion\":\"1.0\",\"token\":\"tok-burst\"}", cts.Token);
                using JsonDocument ping = await CallRawAsync(stream, stream, 2, "rpc.ping", "{}", cts.Token);
                Assert.Equal("sample_app", ping.RootElement.GetProperty("result").GetProperty("packageName").GetString());
            }
        }).ToArray();

        await Task.WhenAll(clients);
    }

    [Fact]
    public async Task IncrementalGeneratorResolvesCollidingDtoEnumNamesAndGenericDtos()
    {
        const string source = """
            using System.Collections.Generic;
            using System.Threading;
            using System.Threading.Tasks;
            using Vivarium.Abstractions;

            [assembly: VivariumPackage("collision_app")]

            namespace NsA
            {
                public enum Status { Idle = 0, Active = 1 }
                public sealed record ItemDto(int Code, Status State = Status.Active);
            }

            namespace NsB
            {
                public enum Status { Closed = 0, Open = 2 }
                public sealed record ItemDto(string Label, Status State = Status.Open);
            }

            namespace Host
            {
                public sealed record Page<T>(List<T> Items, int Total);

                public sealed record BundleDto(
                    Page<NsA.ItemDto> PageA,
                    Page<NsB.ItemDto> PageB);

                [VivariumQuery("bundle.get", typeof(BundleDto))]
                public sealed record GetBundleQuery(NsA.Status FilterA = NsA.Status.Active, NsB.Status FilterB = NsB.Status.Open);

                public sealed class Bridge : IVivariumDispatcherBridge
                {
                    public ValueTask ExecuteCommandAsync<TCommand>(TCommand command, CancellationToken ct) where TCommand : notnull =>
                        throw new VivariumMethodNotFoundException(typeof(TCommand).Name);

                    public ValueTask<TResult> ExecuteCommandAsync<TCommand, TResult>(TCommand command, CancellationToken ct) where TCommand : notnull =>
                        throw new VivariumMethodNotFoundException(typeof(TCommand).Name);

                    public ValueTask<TResult> ExecuteQueryAsync<TQuery, TResult>(TQuery query, CancellationToken ct) where TQuery : notnull
                    {
                        var q = (GetBundleQuery)(object)query;
                        var res = new BundleDto(
                            new Page<NsA.ItemDto>([new NsA.ItemDto(10, q.FilterA)], 1),
                            new Page<NsB.ItemDto>([new NsB.ItemDto("b", q.FilterB)], 1));
                        return ValueTask.FromResult((TResult)(object)res);
                    }

                    public ValueTask<IVivariumTransactionScope> BeginTransactionAsync(string label, CancellationToken ct) =>
                        ValueTask.FromResult<IVivariumTransactionScope>(NoOpVivariumTransactionScope.Instance);
                }
            }
            """;

        (byte[] peBytes, string routerCode) = CompileGeneratedAssembly(source, "CollisionHost");
        Assert.DoesNotContain("((Action)", routerCode, StringComparison.Ordinal);
        Assert.DoesNotContain("((Func<", routerCode, StringComparison.Ordinal);
        Assert.DoesNotContain("WriteToUtf8Bytes(", routerCode, StringComparison.Ordinal);

        string outDir = Path.Combine(Path.GetTempPath(), $"viv_coll_{Guid.NewGuid():N}");
        var alc = new AssemblyLoadContext("CollisionAlc", isCollectible: true);
        try
        {
            using var peStream = new MemoryStream(peBytes);
            var asm = alc.LoadFromStream(peStream);
            var router = (IVivariumRouter)asm.GetType("Host.VivariumGeneratedRouter")!.GetProperty("Instance")!.GetValue(null)!;
            var bridge = (IVivariumDispatcherBridge)Activator.CreateInstance(asm.GetType("Host.Bridge")!)!;

            using JsonDocument p = JsonDocument.Parse("{\"filterA\":1,\"filterB\":2}");
            byte[]? res = await router.DispatchAsync("bundle.get", p.RootElement, bridge, CancellationToken.None);
            using JsonDocument doc = JsonDocument.Parse(res!);
            Assert.Equal(10, doc.RootElement.GetProperty("pageA").GetProperty("items")[0].GetProperty("code").GetInt32());
            Assert.Equal("b", doc.RootElement.GetProperty("pageB").GetProperty("items")[0].GetProperty("label").GetString());

            using JsonDocument schemaDoc = JsonDocument.Parse(router.SchemaJson);
            string[] dtoNames = schemaDoc.RootElement.GetProperty("dtos").EnumerateArray()
                .Select(static d => d.GetProperty("name").GetString()!).ToArray();
            string[] enumNames = schemaDoc.RootElement.GetProperty("enums").EnumerateArray()
                .Select(static e => e.GetProperty("name").GetString()!).ToArray();
            Assert.Equal(dtoNames.Length, dtoNames.Distinct(StringComparer.Ordinal).Count());
            Assert.Equal(enumNames.Length, enumNames.Distinct(StringComparer.Ordinal).Count());
            Assert.Equal(2, enumNames.Length);
            Assert.Contains("NsAItemDto", dtoNames);
            Assert.Contains("NsBItemDto", dtoNames);
            Assert.Contains("PageOfNsAItemDto", dtoNames);
            Assert.Contains("PageOfNsBItemDto", dtoNames);

            string pkgDir = Vivarium.Runtime.Codegen.VivariumPythonSdkEmitter.EmitFromSchemaJson(router.SchemaJson, outDir);
            Assert.True(File.Exists(Path.Combine(pkgDir, "types.py")));
        }
        finally
        {
            alc.Unload();
            if (Directory.Exists(outDir)) Directory.Delete(outDir, recursive: true);
        }
    }

    [Fact]
    public async Task IncrementalGeneratorHandlesUIntLongAndULongEnumsWithoutOverflow()
    {
        const string source = """
            using System.Threading;
            using System.Threading.Tasks;
            using Vivarium.Abstractions;

            [assembly: VivariumPackage("wide_enum_app")]

            namespace WideEnums;

            public enum UIntFlags : uint { Zero = 0U, High = 3000000000U }
            public enum LongFlags : long { Neg = long.MinValue, Pos = long.MaxValue }
            public enum ULongFlags : ulong { Small = 1UL, Max = ulong.MaxValue }

            public sealed record WideEnumDto(UIntFlags U, LongFlags L, ULongFlags UL);

            [VivariumQuery("wide.echo", typeof(WideEnumDto))]
            public sealed record EchoWideEnumsQuery(
                UIntFlags U = UIntFlags.High,
                LongFlags L = LongFlags.Neg,
                ULongFlags UL = ULongFlags.Max);

            public sealed class Bridge : IVivariumDispatcherBridge
            {
                public ValueTask ExecuteCommandAsync<TCommand>(TCommand command, CancellationToken ct) where TCommand : notnull =>
                    throw new VivariumMethodNotFoundException(typeof(TCommand).Name);

                public ValueTask<TResult> ExecuteCommandAsync<TCommand, TResult>(TCommand command, CancellationToken ct) where TCommand : notnull =>
                    throw new VivariumMethodNotFoundException(typeof(TCommand).Name);

                public ValueTask<TResult> ExecuteQueryAsync<TQuery, TResult>(TQuery query, CancellationToken ct) where TQuery : notnull
                {
                    var q = (EchoWideEnumsQuery)(object)query;
                    return ValueTask.FromResult((TResult)(object)new WideEnumDto(q.U, q.L, q.UL));
                }

                public ValueTask<IVivariumTransactionScope> BeginTransactionAsync(string label, CancellationToken ct) =>
                    ValueTask.FromResult<IVivariumTransactionScope>(NoOpVivariumTransactionScope.Instance);
            }
            """;

        (byte[] peBytes, _) = CompileGeneratedAssembly(source, "WideEnumHost");
        string outDir = Path.Combine(Path.GetTempPath(), $"viv_wide_{Guid.NewGuid():N}");
        var alc = new AssemblyLoadContext("WideEnumAlc", isCollectible: true);
        try
        {
            using var peStream = new MemoryStream(peBytes);
            var asm = alc.LoadFromStream(peStream);
            var router = (IVivariumRouter)asm.GetType("WideEnums.VivariumGeneratedRouter")!.GetProperty("Instance")!.GetValue(null)!;
            var bridge = (IVivariumDispatcherBridge)Activator.CreateInstance(asm.GetType("WideEnums.Bridge")!)!;

            using JsonDocument p = JsonDocument.Parse("{\"u\":3000000000,\"l\":9223372036854775807,\"ul\":18446744073709551615}");
            byte[]? res = await router.DispatchAsync("wide.echo", p.RootElement, bridge, CancellationToken.None);
            using JsonDocument doc = JsonDocument.Parse(res!);
            Assert.Equal(3000000000U, doc.RootElement.GetProperty("u").GetUInt32());
            Assert.Equal(long.MaxValue, doc.RootElement.GetProperty("l").GetInt64());
            Assert.Equal(ulong.MaxValue, doc.RootElement.GetProperty("ul").GetUInt64());

            // Also verify omitted defaults evaluate to High / long.MinValue / ulong.MaxValue.
            using JsonDocument emptyP = JsonDocument.Parse("{}");
            byte[]? defRes = await router.DispatchAsync("wide.echo", emptyP.RootElement, bridge, CancellationToken.None);
            using JsonDocument defDoc = JsonDocument.Parse(defRes!);
            Assert.Equal(long.MinValue, defDoc.RootElement.GetProperty("l").GetInt64());
            Assert.Equal(ulong.MaxValue, defDoc.RootElement.GetProperty("ul").GetUInt64());

            string pkgDir = Vivarium.Runtime.Codegen.VivariumPythonSdkEmitter.EmitFromSchemaJson(router.SchemaJson, outDir);
            string typesPy = File.ReadAllText(Path.Combine(pkgDir, "types.py"));
            Assert.Contains("Max = 18446744073709551615", typesPy, StringComparison.Ordinal);
            Assert.Contains("Neg = -9223372036854775808", typesPy, StringComparison.Ordinal);
        }
        finally
        {
            alc.Unload();
            if (Directory.Exists(outDir)) Directory.Delete(outDir, recursive: true);
        }
    }

    [Fact]
    public async Task IncrementalGeneratorCollectsInheritedDtoPropertiesAndBaseConstructorParams()
    {
        const string source = """
            using System.Threading;
            using System.Threading.Tasks;
            using Vivarium.Abstractions;

            [assembly: VivariumPackage("inherit_app")]

            namespace Inherit;

            public class BaseEntityDto
            {
                public int Id { get; set; }
                public string Category { get; set; } = "";
            }

            public sealed class ChildEntityDto : BaseEntityDto
            {
                public string Name { get; set; } = "";
            }

            public class BaseCtorDto
            {
                public BaseCtorDto(int id) => Id = id;
                public int Id { get; }
            }

            public sealed class DerivedCtorDto : BaseCtorDto
            {
                public DerivedCtorDto(int id, string label) : base(id) => Label = label;
                public string Label { get; }
            }

            [VivariumQuery("inh.poco", typeof(ChildEntityDto))]
            public sealed record PocoQuery(ChildEntityDto Input);

            [VivariumQuery("inh.ctor", typeof(DerivedCtorDto))]
            public sealed record CtorQuery(DerivedCtorDto Input);

            public sealed class Bridge : IVivariumDispatcherBridge
            {
                public ValueTask ExecuteCommandAsync<TCommand>(TCommand command, CancellationToken ct) where TCommand : notnull =>
                    throw new VivariumMethodNotFoundException(typeof(TCommand).Name);

                public ValueTask<TResult> ExecuteCommandAsync<TCommand, TResult>(TCommand command, CancellationToken ct) where TCommand : notnull =>
                    throw new VivariumMethodNotFoundException(typeof(TCommand).Name);

                public ValueTask<TResult> ExecuteQueryAsync<TQuery, TResult>(TQuery query, CancellationToken ct) where TQuery : notnull =>
                    query switch
                    {
                        PocoQuery q => ValueTask.FromResult((TResult)(object)q.Input),
                        CtorQuery q => ValueTask.FromResult((TResult)(object)q.Input),
                        _ => throw new VivariumMethodNotFoundException(typeof(TQuery).Name),
                    };

                public ValueTask<IVivariumTransactionScope> BeginTransactionAsync(string label, CancellationToken ct) =>
                    ValueTask.FromResult<IVivariumTransactionScope>(NoOpVivariumTransactionScope.Instance);
            }
            """;

        (byte[] peBytes, _) = CompileGeneratedAssembly(source, "InheritHost");
        var alc = new AssemblyLoadContext("InheritAlc", isCollectible: true);
        try
        {
            using var peStream = new MemoryStream(peBytes);
            var asm = alc.LoadFromStream(peStream);
            var router = (IVivariumRouter)asm.GetType("Inherit.VivariumGeneratedRouter")!.GetProperty("Instance")!.GetValue(null)!;
            var bridge = (IVivariumDispatcherBridge)Activator.CreateInstance(asm.GetType("Inherit.Bridge")!)!;

            using JsonDocument p1 = JsonDocument.Parse("{\"input\":{\"id\":7,\"category\":\"mesh\",\"name\":\"rotor\"}}");
            byte[]? r1 = await router.DispatchAsync("inh.poco", p1.RootElement, bridge, CancellationToken.None);
            using JsonDocument d1 = JsonDocument.Parse(r1!);
            Assert.Equal(7, d1.RootElement.GetProperty("id").GetInt32());
            Assert.Equal("mesh", d1.RootElement.GetProperty("category").GetString());
            Assert.Equal("rotor", d1.RootElement.GetProperty("name").GetString());

            using JsonDocument p2 = JsonDocument.Parse("{\"input\":{\"id\":42,\"label\":\"derived\"}}");
            byte[]? r2 = await router.DispatchAsync("inh.ctor", p2.RootElement, bridge, CancellationToken.None);
            using JsonDocument d2 = JsonDocument.Parse(r2!);
            Assert.Equal(42, d2.RootElement.GetProperty("id").GetInt32());
            Assert.Equal("derived", d2.RootElement.GetProperty("label").GetString());
        }
        finally
        {
            alc.Unload();
        }
    }

    [Fact]
    public async Task IncrementalGeneratorIgnoresNonPublicPocoSettersAndAllowsPublicInit()
    {
        const string source = """
            using System.Threading;
            using System.Threading.Tasks;
            using Vivarium.Abstractions;

            [assembly: VivariumPackage("accessor_app")]

            namespace Accessors;

            public sealed class MixedAccessorDto
            {
                public string Name { get; set; } = "";
                public int Version { get; init; }
                public string PrivateSetter { get; private set; } = "secret-set";
                public string InternalSetter { get; internal set; } = "internal-set";
                public string PrivateGetter { private get; set; } = "secret-get";
                public string ReadPrivateSetter() => PrivateSetter;
                public string ReadInternalSetter() => InternalSetter;
                public string ReadPrivateGetter() => PrivateGetter;
            }

            [VivariumQuery("acc.echo", typeof(MixedAccessorDto))]
            public sealed record EchoAccessorQuery(MixedAccessorDto Input);

            public sealed class Bridge : IVivariumDispatcherBridge
            {
                public ValueTask ExecuteCommandAsync<TCommand>(TCommand command, CancellationToken ct) where TCommand : notnull =>
                    throw new VivariumMethodNotFoundException(typeof(TCommand).Name);

                public ValueTask<TResult> ExecuteCommandAsync<TCommand, TResult>(TCommand command, CancellationToken ct) where TCommand : notnull =>
                    throw new VivariumMethodNotFoundException(typeof(TCommand).Name);

                public ValueTask<TResult> ExecuteQueryAsync<TQuery, TResult>(TQuery query, CancellationToken ct) where TQuery : notnull =>
                    ValueTask.FromResult((TResult)(object)((EchoAccessorQuery)(object)query).Input);

                public ValueTask<IVivariumTransactionScope> BeginTransactionAsync(string label, CancellationToken ct) =>
                    ValueTask.FromResult<IVivariumTransactionScope>(NoOpVivariumTransactionScope.Instance);
            }
            """;

        (byte[] peBytes, _) = CompileGeneratedAssembly(source, "AccessorHost");
        var alc = new AssemblyLoadContext("AccessorAlc", isCollectible: true);
        try
        {
            using var peStream = new MemoryStream(peBytes);
            var asm = alc.LoadFromStream(peStream);
            var router = (IVivariumRouter)asm.GetType("Accessors.VivariumGeneratedRouter")!.GetProperty("Instance")!.GetValue(null)!;
            var bridge = (IVivariumDispatcherBridge)Activator.CreateInstance(asm.GetType("Accessors.Bridge")!)!;

            using JsonDocument p = JsonDocument.Parse("{\"input\":{\"name\":\"ok\",\"version\":3}}");
            byte[]? res = await router.DispatchAsync("acc.echo", p.RootElement, bridge, CancellationToken.None);
            using JsonDocument doc = JsonDocument.Parse(res!);
            Assert.Equal("ok", doc.RootElement.GetProperty("name").GetString());
            Assert.Equal(3, doc.RootElement.GetProperty("version").GetInt32());
            Assert.False(doc.RootElement.TryGetProperty("privateSetter", out _));
            Assert.False(doc.RootElement.TryGetProperty("internalSetter", out _));
            Assert.False(doc.RootElement.TryGetProperty("privateGetter", out _));

            using JsonDocument schemaDoc = JsonDocument.Parse(router.SchemaJson);
            JsonElement dto = schemaDoc.RootElement.GetProperty("dtos").EnumerateArray()
                .Single(static d => d.GetProperty("name").GetString() == "MixedAccessorDto");
            string[] fieldNames = dto.GetProperty("fields").EnumerateArray()
                .Select(static f => f.GetProperty("wireName").GetString()!)
                .ToArray();
            Assert.Equal(["name", "version"], fieldNames);
        }
        finally
        {
            alc.Unload();
        }
    }

    [Fact]
    public void IncrementalGeneratorReportsDiagnosticsForDuplicatesInvalidAttrsAndUnsupportedDtos()
    {
        const string source = """
            using Vivarium.Abstractions;

            [assembly: VivariumPackage("diag_app")]

            namespace Diags;

            [VivariumCommand("dup.op")]
            public sealed record DupOne(int X);

            [VivariumCommand("dup.op")]
            public sealed record DupTwo(int Y);

            [VivariumEvent("ev.dup")]
            public sealed record EvOne(int A);

            [VivariumEvent("ev.dup")]
            public sealed record EvTwo(int B);

            [VivariumQuery("bad.query_no_return")]
            public sealed record BadQuery;

            [VivariumCommand("")]
            public sealed record EmptyMethodCmd;

            [VivariumCommand("bad.abstract_dto")]
            public abstract record AbstractCmd(int X);
            """;

        SyntaxTree tree = CSharpSyntaxTree.ParseText(source);
        PortableExecutableReference[] refs = AppDomain.CurrentDomain.GetAssemblies()
            .Where(static a => !a.IsDynamic && !string.IsNullOrWhiteSpace(a.Location))
            .Select(static a => MetadataReference.CreateFromFile(a.Location))
            .Append(MetadataReference.CreateFromFile(typeof(VivariumPackageAttribute).Assembly.Location))
            .Append(MetadataReference.CreateFromFile(typeof(IVivariumRouter).Assembly.Location))
            .ToArray();

        var compilation = CSharpCompilation.Create(
            assemblyName: "DiagHost",
            syntaxTrees: [tree],
            references: refs,
            options: new CSharpCompilationOptions(OutputKind.DynamicallyLinkedLibrary, nullableContextOptions: NullableContextOptions.Enable));

        IIncrementalGenerator generator = new VivariumIncrementalGenerator();
        GeneratorDriver driver = CSharpGeneratorDriver.Create(generator);
        driver.RunGeneratorsAndUpdateCompilation(compilation, out _, out ImmutableArray<Diagnostic> genDiags);

        string[] ids = genDiags.Select(static d => d.Id).ToArray();
        Assert.Contains("VIVGEN001", ids);
        Assert.Contains("VIVGEN002", ids);
        Assert.Contains("VIVGEN003", ids);
        Assert.Contains("VIVGEN004", ids);
    }

    [Fact]
    public void EmitterProducesRuffCleanMultiLineImportsAndHyphenSafeDocstrings()
    {
        const string source = """
            using System.Collections.Generic;
            using Vivarium.Abstractions;

            [assembly: VivariumPackage("many_types_app")]

            namespace ManyTypes;

            /// <summary>Supports zero-copy shared-memory transfers across cross-platform-compatible desktop plugin hosts without unnecessary heap copies.</summary>
            public sealed record AlphaSimulationConfigurationDto(int Value);
            public sealed record BetaSimulationConfigurationDto(int Value);
            public sealed record GammaSimulationConfigurationDto(int Value);
            public sealed record DeltaSimulationConfigurationDto(int Value);
            public sealed record EpsilonSimulationConfigurationDto(int Value);
            public sealed record ZetaSimulationConfigurationDto(int Value);
            public sealed record VeryLongBoundaryConditionConfigurationParameterDefinitionDto(int Value);

            public sealed record LongCollectionContainerDto(
                Dictionary<string, VeryLongBoundaryConditionConfigurationParameterDefinitionDto> RequiredBoundaryConditionDictionary,
                List<VeryLongBoundaryConditionConfigurationParameterDefinitionDto>? OptionalBoundaryConditionItems = null);

            [VivariumCommand("ops.run", typeof(VeryLongBoundaryConditionConfigurationParameterDefinitionDto))]
            public sealed record RunCommand(
                AlphaSimulationConfigurationDto A,
                BetaSimulationConfigurationDto B,
                GammaSimulationConfigurationDto C,
                DeltaSimulationConfigurationDto D,
                EpsilonSimulationConfigurationDto E,
                ZetaSimulationConfigurationDto Z);

            [VivariumQuery("ops.list_long", typeof(List<VeryLongBoundaryConditionConfigurationParameterDefinitionDto>))]
            public sealed record ListLongQuery(
                LongCollectionContainerDto Container,
                List<VeryLongBoundaryConditionConfigurationParameterDefinitionDto>? ExtraBoundaryConditionItems = null);
            """;

        (byte[] peBytes, _) = CompileGeneratedAssembly(source, "ManyTypesHost");
        string outDir = Path.Combine(Path.GetTempPath(), $"viv_many_{Guid.NewGuid():N}");
        var alc = new AssemblyLoadContext("ManyTypesAlc", isCollectible: true);
        try
        {
            using var peStream = new MemoryStream(peBytes);
            var asm = alc.LoadFromStream(peStream);
            var router = (IVivariumRouter)asm.GetType("ManyTypes.VivariumGeneratedRouter")!.GetProperty("Instance")!.GetValue(null)!;
            string pkgDir = Vivarium.Runtime.Codegen.VivariumPythonSdkEmitter.EmitFromSchemaJson(router.SchemaJson, outDir);

            foreach (string fname in new[] { "__init__.py", "__init__.pyi", "types.py", "types.pyi" })
            {
                string[] lines = File.ReadAllLines(Path.Combine(pkgDir, fname));
                Assert.All(lines, line => Assert.True(line.Length <= 100, $"{fname} line exceeds 100 chars ({line.Length}): {line}"));
            }

            string initPy = File.ReadAllText(Path.Combine(pkgDir, "__init__.py"));
            string initPyi = File.ReadAllText(Path.Combine(pkgDir, "__init__.pyi"));
            string typesPy = File.ReadAllText(Path.Combine(pkgDir, "types.py"));
            Assert.Contains("from .types import (\n", initPy.ReplaceLineEndings("\n"), StringComparison.Ordinal);
            Assert.Contains("from .types import (\n", initPyi.ReplaceLineEndings("\n"), StringComparison.Ordinal);
            Assert.Contains("__all__ = [\n", initPyi.ReplaceLineEndings("\n"), StringComparison.Ordinal);
            Assert.Contains("zero-copy", typesPy, StringComparison.Ordinal);
            Assert.Contains("cross-platform-compatible", typesPy, StringComparison.Ordinal);
        }
        finally
        {
            alc.Unload();
            if (Directory.Exists(outDir)) Directory.Delete(outDir, recursive: true);
        }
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

    [Fact]
    public async Task InteractiveTransactionShortTimeoutStressNeverLeaksGate()
    {
        var app = new TestCqrsApplication();
        await using var host = new VivariumHost(
            VivariumGeneratedRouter.Instance,
            app,
            new VivariumHostOptions
            {
                EnableSessionDiscovery = false,
                InteractiveTransactionTimeout = TimeSpan.FromMilliseconds(20),
            });

        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(15));
        using var c2h = new AnonymousPipeServerStream(PipeDirection.In, HandleInheritability.None);
        using var clientWriter = new AnonymousPipeClientStream(PipeDirection.Out, c2h.ClientSafePipeHandle);
        using var h2c = new AnonymousPipeServerStream(PipeDirection.Out, HandleInheritability.None);
        using var clientReader = new AnonymousPipeClientStream(PipeDirection.In, h2c.ClientSafePipeHandle);

        Task sessionTask = host.RunStreamSessionAsync(c2h, h2c, requireHandshake: false, cts.Token);

        for (int i = 0; i < 15; i++)
        {
            using JsonDocument beginResp = await CallRawAsync(
                clientWriter,
                clientReader,
                i * 2 + 1,
                "rpc.tx.begin",
                "{\"label\":\"stress\"}",
                cts.Token);
            string txId = beginResp.RootElement.GetProperty("result").GetProperty("txId").GetString()!;

            // Alternate immediate commit/rollback and letting the short watchdog fire.
            if (i % 2 == 0)
            {
                using JsonDocument endResp = await CallRawAsync(
                    clientWriter,
                    clientReader,
                    i * 2 + 2,
                    "rpc.tx.rollback",
                    $"{{\"txId\":\"{txId}\"}}",
                    cts.Token);
                Assert.True(endResp.RootElement.TryGetProperty("result", out _));
            }
            else
            {
                await Task.Delay(60, cts.Token);
                using JsonDocument endResp = await CallRawAsync(
                    clientWriter,
                    clientReader,
                    i * 2 + 2,
                    "rpc.tx.commit",
                    $"{{\"txId\":\"{txId}\"}}",
                    cts.Token);
                // Either committed before timeout or rolled back cleanly with -32004.
                if (endResp.RootElement.TryGetProperty("error", out JsonElement errEl))
                {
                    Assert.Equal(VivariumErrorCodes.TransactionAborted, errEl.GetProperty("code").GetInt32());
                }
            }
        }

        // Gate must still be open for a subsequent query.
        using JsonDocument afterResp = await CallRawAsync(
            clientWriter,
            clientReader,
            999,
            "scene.get_objects",
            "{}",
            cts.Token);
        Assert.True(afterResp.RootElement.TryGetProperty("result", out _));

        clientWriter.Dispose();
        await sessionTask.WaitAsync(TimeSpan.FromSeconds(5));
    }

    [Fact]
    public async Task ProcessSupervisorTruncatesExcessOutputAndRejectsZeroQueueSize()
    {
        var app = new TestCqrsApplication();
        Assert.Throws<ArgumentOutOfRangeException>(() => new VivariumHost(
            VivariumGeneratedRouter.Instance,
            app,
            new VivariumHostOptions { MaxPendingRequestsPerSession = 0 }));

        await using var host = new VivariumHost(
            VivariumGeneratedRouter.Instance,
            app,
            new VivariumHostOptions { EnableSessionDiscovery = false });
        await host.StartAsync();

        string scriptPath = Path.Combine(Path.GetTempPath(), $"viv_trunc_{Guid.NewGuid():N}.py");
        try
        {
            await File.WriteAllTextAsync(
                scriptPath,
                "for i in range(400):\n    print('X' * 100)\nprint('DONE')\n");

            VivariumProcessResult res = await VivariumProcessSupervisor.RunScriptAsync(
                host,
                scriptPath,
                pythonExecutable: ResolveTestPythonExecutable(),
                sdkDirectory: null,
                arguments: null,
                timeout: TimeSpan.FromSeconds(10),
                onOutput: null,
                maxCapturedOutputChars: 512,
                postKillWaitTimeout: TimeSpan.FromSeconds(2),
                ct: CancellationToken.None);

            Assert.Equal(0, res.ExitCode);
            Assert.Contains("[output truncated]", res.Stdout, StringComparison.Ordinal);
            Assert.True(res.Stdout.Length < 1024);
        }
        finally
        {
            if (File.Exists(scriptPath))
            {
                File.Delete(scriptPath);
            }
        }
    }

    [Fact]
    public async Task CrossSessionShmReleaseIsRejectedWithSharedMemoryError()
    {
        var app = new TestCqrsApplication();
        await using var host = new VivariumHost(
            VivariumGeneratedRouter.Instance,
            app,
            new VivariumHostOptions { EnableSessionDiscovery = false });
        app.Host = host;

        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(10));

        // Session A
        using var aC2H = new AnonymousPipeServerStream(PipeDirection.In, HandleInheritability.None);
        using var aWriter = new AnonymousPipeClientStream(PipeDirection.Out, aC2H.ClientSafePipeHandle);
        using var aH2C = new AnonymousPipeServerStream(PipeDirection.Out, HandleInheritability.None);
        using var aReader = new AnonymousPipeClientStream(PipeDirection.In, aH2C.ClientSafePipeHandle);
        Task taskA = host.RunStreamSessionAsync(aC2H, aH2C, requireHandshake: false, cts.Token);

        // Session B
        using var bC2H = new AnonymousPipeServerStream(PipeDirection.In, HandleInheritability.None);
        using var bWriter = new AnonymousPipeClientStream(PipeDirection.Out, bC2H.ClientSafePipeHandle);
        using var bH2C = new AnonymousPipeServerStream(PipeDirection.Out, HandleInheritability.None);
        using var bReader = new AnonymousPipeClientStream(PipeDirection.In, bH2C.ClientSafePipeHandle);
        Task taskB = host.RunStreamSessionAsync(bC2H, bH2C, requireHandshake: false, cts.Token);

        using JsonDocument allocResp = await CallRawAsync(
            aWriter,
            aReader,
            1,
            "field.allocate_field",
            "{\"rows\":2,\"cols\":2,\"initialValue\":1.0}",
            cts.Token);
        string leaseId = allocResp.RootElement.GetProperty("result").GetProperty("leaseId").GetString()!;

        using JsonDocument bReleaseResp = await CallRawAsync(
            bWriter,
            bReader,
            2,
            "rpc.shm.release",
            $"{{\"leaseId\":\"{leaseId}\"}}",
            cts.Token);
        Assert.Equal(
            VivariumErrorCodes.SharedMemoryError,
            bReleaseResp.RootElement.GetProperty("error").GetProperty("code").GetInt32());

        using JsonDocument aReleaseResp = await CallRawAsync(
            aWriter,
            aReader,
            3,
            "rpc.shm.release",
            $"{{\"leaseId\":\"{leaseId}\"}}",
            cts.Token);
        Assert.True(aReleaseResp.RootElement.GetProperty("result").GetProperty("released").GetBoolean());

        aWriter.Dispose();
        bWriter.Dispose();
        await Task.WhenAll(taskA, taskB).WaitAsync(TimeSpan.FromSeconds(5));
    }

    [Fact]
    public void GenericDtoCollectionArgsAndNestedCollisionsResolveWithoutCrashing()
    {
        const string source = """
            using System;
            using System.Collections.Generic;
            using Vivarium.Abstractions;

            [assembly: VivariumPackage("generic_col_app")]

            namespace NsA
            {
                public sealed record ItemDto(int A);
            }

            namespace NsB
            {
                public sealed record ItemDto(string B);
            }

            namespace App
            {
                public sealed record Envelope<T>(T Value);
                public sealed record Outer<T>(T Nested);
                public sealed record Inner<T>(T InnerValue);
                public sealed record TagBox<T>(int Id);
                public sealed record UnusedDto(int X);

                [VivariumQuery("box.get_str_list", typeof(Envelope<List<string>>))]
                public sealed record GetStrListQuery();

                [VivariumQuery("box.get_dict", typeof(Envelope<Dictionary<string, int>>))]
                public sealed record GetDictQuery();

                [VivariumQuery("box.get_a", typeof(Envelope<List<NsA.ItemDto>>))]
                public sealed record GetAQuery();

                [VivariumQuery("box.get_b", typeof(Envelope<List<NsB.ItemDto>>))]
                public sealed record GetBQuery();

                [VivariumQuery("box.get_outer_int", typeof(Outer<Inner<int>>))]
                public sealed record GetOuterIntQuery();

                [VivariumQuery("box.get_outer_str", typeof(Outer<Inner<string>>))]
                public sealed record GetOuterStrQuery();

                [VivariumQuery("box.get_tag", typeof(TagBox<UnusedDto>))]
                public sealed record GetTagQuery();

                [VivariumQuery("box.get_guid", typeof(Envelope<Guid>))]
                public sealed record GetGuidQuery();
            }
            """;

        (byte[] peBytes, _) = CompileGeneratedAssembly(source, "GenericColHost");

        var alc = new AssemblyLoadContext("GenericColAlc", isCollectible: true);
        try
        {
            using var peStream = new MemoryStream(peBytes);
            var asm = alc.LoadFromStream(peStream);
            var router = (IVivariumRouter)asm.GetType("App.VivariumGeneratedRouter")!.GetProperty("Instance")!.GetValue(null)!;
            using JsonDocument schema = JsonDocument.Parse(router.SchemaJson);
            string[] dtoNames = schema.RootElement.GetProperty("dtos")
                .EnumerateArray()
                .Select(static d => d.GetProperty("name").GetString()!)
                .ToArray();

            Assert.Contains("EnvelopeOfListOfString", dtoNames);
            Assert.Contains("EnvelopeOfDictOfStringAndInt32", dtoNames);
            Assert.Contains("EnvelopeOfListOfNsAItemDto", dtoNames);
            Assert.Contains("EnvelopeOfListOfNsBItemDto", dtoNames);
            Assert.Contains("OuterOfInnerOfInt32", dtoNames);
            Assert.Contains("OuterOfInnerOfString", dtoNames);
            Assert.Contains("TagBoxOfUnusedDto", dtoNames);
            Assert.Contains("EnvelopeOfGuid", dtoNames);
        }
        finally
        {
            alc.Unload();
        }
    }

    [Fact]
    public async Task BclTypesAndCollectionsRoundTripAndUnsupportedEmitVivgen004Only()
    {
        const string validSource = """
            using System;
            using System.Collections.Concurrent;
            using System.Collections.Generic;
            using System.Collections.Immutable;
            using System.Collections.ObjectModel;
            using System.Text.Json;
            using System.Threading;
            using System.Threading.Tasks;
            using Vivarium.Abstractions;

            [assembly: VivariumPackage("bcl_app")]

            namespace BclApp;

            public enum RunMode { Fast = 0, Slow = 1 }

            public sealed record RichPayload(
                Guid Id,
                DateTime CreatedAt,
                DateTimeOffset Stamp,
                TimeSpan Duration,
                DateOnly Day,
                TimeOnly Clock,
                Uri Endpoint,
                HashSet<string> Tags,
                Queue<int> QueueItems,
                ImmutableArray<int> ImmArr,
                SortedDictionary<string, int> SortedMap,
                ConcurrentDictionary<string, string> ConcMap,
                ImmutableDictionary<string, int> ImmMap,
                int? Limit = 10,
                string? Note = "default-note",
                RunMode? Mode = RunMode.Slow);

            [VivariumQuery("bcl.echo", typeof(RichPayload))]
            public sealed record EchoQuery(RichPayload Data);

            public sealed class FailingHandlerBridge : IVivariumDispatcherBridge
            {
                public ValueTask<TResult> ExecuteQueryAsync<TQuery, TResult>(TQuery query, CancellationToken ct)
                    where TQuery : notnull
                {
                    if (query is EchoQuery eq && eq.Data.Note == "BOOM")
                    {
                        throw new InvalidOperationException("handler failure");
                    }

                    return ValueTask.FromResult((TResult)(object)((EchoQuery)(object)query).Data);
                }

                public ValueTask ExecuteCommandAsync<TCommand>(TCommand command, CancellationToken ct)
                    where TCommand : notnull =>
                    throw new NotSupportedException();

                public ValueTask<TResult> ExecuteCommandAsync<TCommand, TResult>(TCommand command, CancellationToken ct)
                    where TCommand : notnull =>
                    throw new NotSupportedException();

                public ValueTask<IVivariumTransactionScope> BeginTransactionAsync(string label, CancellationToken ct) =>
                    throw new NotSupportedException();
            }
            """;

        (byte[] peBytes, _) = CompileGeneratedAssembly(validSource, "BclHost");

        var alc = new AssemblyLoadContext("BclAlc", isCollectible: true);
        try
        {
            using var peStream = new MemoryStream(peBytes);
            var asm = alc.LoadFromStream(peStream);
            var router = (IVivariumRouter)asm.GetType("BclApp.VivariumGeneratedRouter")!.GetProperty("Instance")!.GetValue(null)!;
            var bridge = (IVivariumDispatcherBridge)Activator.CreateInstance(asm.GetType("BclApp.FailingHandlerBridge")!)!;

            await using var host = new VivariumHost(router, bridge, new VivariumHostOptions { EnableSessionDiscovery = false });
            using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(10));
            using var c2h = new AnonymousPipeServerStream(PipeDirection.In, HandleInheritability.None);
            using var writer = new AnonymousPipeClientStream(PipeDirection.Out, c2h.ClientSafePipeHandle);
            using var h2c = new AnonymousPipeServerStream(PipeDirection.Out, HandleInheritability.None);
            using var reader = new AnonymousPipeClientStream(PipeDirection.In, h2c.ClientSafePipeHandle);
            Task sessionTask = host.RunStreamSessionAsync(c2h, h2c, requireHandshake: false, cts.Token);

            // Round-trip explicit nulls for nullable properties with non-null defaults.
            const string echoParams = """
                {"data":{
                  "id":"01234567-89ab-cdef-0123-456789abcdef",
                  "createdAt":"2026-12-28T12:34:56Z",
                  "stamp":"2026-12-28T12:34:56+09:00",
                  "duration":"01:30:00",
                  "day":"2026-12-28",
                  "clock":"14:30:00",
                  "endpoint":"/items/42",
                  "tags":["a","b"],
                  "queueItems":[1,2],
                  "immArr":[3,4],
                  "sortedMap":{"x":1},
                  "concMap":{"k":"v"},
                  "immMap":{"m":9},
                  "limit":null,
                  "note":null,
                  "mode":null
                }}
                """;
            using JsonDocument okResp = await CallRawAsync(writer, reader, 1, "bcl.echo", echoParams, cts.Token);
            JsonElement res = okResp.RootElement.GetProperty("result");
            Assert.Equal("01234567-89ab-cdef-0123-456789abcdef", res.GetProperty("id").GetString());
            Assert.Equal("/items/42", res.GetProperty("endpoint").GetString());
            Assert.Equal(JsonValueKind.Null, res.GetProperty("limit").ValueKind);
            Assert.Equal(JsonValueKind.Null, res.GetProperty("note").ValueKind);
            Assert.Equal(JsonValueKind.Null, res.GetProperty("mode").ValueKind);

            // Wrong JSON scalar type and null element inside non-nullable collection -> -32602 InvalidParams.
            string badTypeParams = echoParams.Replace("\"queueItems\":[1,2]", "\"queueItems\":[1.5]", StringComparison.Ordinal);
            using JsonDocument badTypeResp = await CallRawAsync(writer, reader, 2, "bcl.echo", badTypeParams, cts.Token);
            Assert.Equal(VivariumErrorCodes.InvalidParams, badTypeResp.RootElement.GetProperty("error").GetProperty("code").GetInt32());

            string nullElemParams = echoParams.Replace("\"tags\":[\"a\",\"b\"]", "\"tags\":[null]", StringComparison.Ordinal);
            using JsonDocument nullElemResp = await CallRawAsync(writer, reader, 3, "bcl.echo", nullElemParams, cts.Token);
            Assert.Equal(VivariumErrorCodes.InvalidParams, nullElemResp.RootElement.GetProperty("error").GetProperty("code").GetInt32());

            // Handler InvalidOperationException must remain -32603 InternalError.
            string boomParams = echoParams.Replace("\"note\":null", "\"note\":\"BOOM\"", StringComparison.Ordinal);
            using JsonDocument boomResp = await CallRawAsync(writer, reader, 4, "bcl.echo", boomParams, cts.Token);
            Assert.Equal(VivariumErrorCodes.InternalError, boomResp.RootElement.GetProperty("error").GetProperty("code").GetInt32());

            writer.Dispose();
            await sessionTask.WaitAsync(TimeSpan.FromSeconds(5));
        }
        finally
        {
            alc.Unload();
        }

        // Unsupported types must report VIVGEN004 with non-empty source location and zero secondary C# compile errors.
        const string badSource = """
            using System;
            using System.Collections.Generic;
            using Vivarium.Abstractions;

            [assembly: VivariumPackage("bad_types_app")]

            namespace BadTypes;

            [VivariumCommand("bad.run")]
            public sealed record BadCommand(
                Dictionary<int, string> IntKeyDict,
                int[,] Matrix,
                Stack<int> StackVal,
                Version VerVal);
            """;

        SyntaxTree badTree = CSharpSyntaxTree.ParseText(badSource);
        PortableExecutableReference[] badRefs = AppDomain.CurrentDomain.GetAssemblies()
            .Where(static a => !a.IsDynamic && !string.IsNullOrWhiteSpace(a.Location))
            .Select(static a => MetadataReference.CreateFromFile(a.Location))
            .Append(MetadataReference.CreateFromFile(typeof(VivariumPackageAttribute).Assembly.Location))
            .Append(MetadataReference.CreateFromFile(typeof(IVivariumRouter).Assembly.Location))
            .ToArray();
        var badComp = CSharpCompilation.Create(
            assemblyName: "BadTypesHost",
            syntaxTrees: [badTree],
            references: badRefs,
            options: new CSharpCompilationOptions(OutputKind.DynamicallyLinkedLibrary, nullableContextOptions: NullableContextOptions.Enable));
        GeneratorDriver badDriver = CSharpGeneratorDriver.Create(new VivariumIncrementalGenerator());
        badDriver.RunGeneratorsAndUpdateCompilation(badComp, out Compilation badOutComp, out ImmutableArray<Diagnostic> badGenDiags);

        var vivgen004 = badGenDiags.Where(static d => d.Id == "VIVGEN004").ToList();
        Assert.True(vivgen004.Count >= 4, $"Expected at least 4 VIVGEN004 diagnostics, got {vivgen004.Count}: {string.Join("; ", badGenDiags)}");
        Assert.All(vivgen004, static d => Assert.NotEqual(Location.None, d.Location));
        Assert.DoesNotContain(badOutComp.GetDiagnostics(), static d => d.Severity == DiagnosticSeverity.Error);
    }

    [Fact]
    public void EmitterDocstringEscapingAndCamelCaseNamespaceMatchPythonEmitter()
    {
        const string schemaJson = """
            {
              "schemaVersion": "1.0",
              "packageName": "edge_doc_app",
              "envPrefix": "EDGE_DOC",
              "appFolderName": "EdgeDoc",
              "enums": [],
              "dtos": [
                {
                  "name": "QuoteDto",
                  "summary": "Ends with \"quote\"",
                  "fields": [
                    {
                      "cSharpName": "Limit",
                      "wireName": "limit",
                      "pythonName": "limit",
                      "type": { "kind": "int", "nullable": true },
                      "hasDefault": true,
                      "defaultPythonLiteral": "10"
                    }
                  ]
                },
                {
                  "name": "PathDto",
                  "summary": "Default path C:\\Users\\Temp\\ and unicode \\u0041 plus very long path segment C:\\a\\b\\c\\d\\e\\f\\g\\h\\i\\j\\k\\l\\m",
                  "fields": []
                }
              ],
              "methods": [
                {
                  "method": "myApi.doThing",
                  "namespace": "myApi",
                  "actionName": "do_thing",
                  "kind": "query",
                  "summary": "Double quote end \"\"",
                  "parameters": [],
                  "returnType": { "kind": "dto", "targetName": "QuoteDto", "nullable": false }
                },
                {
                  "method": "sceneGraph_v2Beta.run",
                  "namespace": "sceneGraph_v2Beta",
                  "actionName": "run",
                  "kind": "command",
                  "summary": null,
                  "parameters": [],
                  "returnType": null
                }
              ],
              "events": []
            }
            """;

        string tempRoot = Path.Combine(Path.GetTempPath(), $"viv_edge_doc_{Guid.NewGuid():N}");
        string csOut = Path.Combine(tempRoot, "cs");
        string pyOut = Path.Combine(tempRoot, "py");
        string schemaPath = Path.Combine(tempRoot, "schema.json");
        Directory.CreateDirectory(tempRoot);
        File.WriteAllText(schemaPath, schemaJson);

        try
        {
            Vivarium.Runtime.Codegen.VivariumPythonSdkEmitter.EmitFromSchemaJson(schemaJson, csOut);

            string repoRoot = Path.GetFullPath(Path.Combine(AppContext.BaseDirectory, "..", "..", "..", "..", ".."));
            string pythonExe = ResolveTestPythonExecutable();
            var psi = new ProcessStartInfo(pythonExe)
            {
                UseShellExecute = false,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
            };
            psi.ArgumentList.Add("-m");
            psi.ArgumentList.Add("vivarium_codegen");
            psi.ArgumentList.Add("--schema");
            psi.ArgumentList.Add(schemaPath);
            psi.ArgumentList.Add("--out");
            psi.ArgumentList.Add(pyOut);
            psi.Environment["PYTHONPATH"] = Path.Combine(repoRoot, "python");

            using Process proc = Process.Start(psi)!;
            string stdOut = proc.StandardOutput.ReadToEnd();
            string stdErr = proc.StandardError.ReadToEnd();
            proc.WaitForExit();
            Assert.True(proc.ExitCode == 0, $"python codegen failed: {stdOut}\n{stdErr}");

            string[] csFiles = Directory.GetFiles(csOut, "*", SearchOption.AllDirectories)
                .Select(p => Path.GetRelativePath(csOut, p))
                .OrderBy(static p => p, StringComparer.Ordinal)
                .ToArray();
            string[] pyFiles = Directory.GetFiles(pyOut, "*", SearchOption.AllDirectories)
                .Select(p => Path.GetRelativePath(pyOut, p))
                .OrderBy(static p => p, StringComparer.Ordinal)
                .ToArray();
            Assert.Equal(csFiles, pyFiles);
            foreach (string rel in csFiles)
            {
                Assert.Equal(
                    File.ReadAllBytes(Path.Combine(csOut, rel)),
                    File.ReadAllBytes(Path.Combine(pyOut, rel)));
            }

            string initPy = File.ReadAllText(Path.Combine(csOut, "edge_doc_app", "__init__.py"));
            Assert.Contains("class MyApiNamespace:", initPy, StringComparison.Ordinal);
            Assert.Contains("class SceneGraphV2BetaNamespace:", initPy, StringComparison.Ordinal);

            // Compile-check generated Python modules.
            var compilePsi = new ProcessStartInfo(pythonExe)
            {
                UseShellExecute = false,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
            };
            compilePsi.ArgumentList.Add("-m");
            compilePsi.ArgumentList.Add("py_compile");
            compilePsi.ArgumentList.Add(Path.Combine(csOut, "edge_doc_app", "__init__.py"));
            compilePsi.ArgumentList.Add(Path.Combine(csOut, "edge_doc_app", "types.py"));
            using Process compProc = Process.Start(compilePsi)!;
            string compErr = compProc.StandardError.ReadToEnd();
            compProc.WaitForExit();
            Assert.True(compProc.ExitCode == 0, $"py_compile failed: {compErr}");
        }
        finally
        {
            if (Directory.Exists(tempRoot)) Directory.Delete(tempRoot, recursive: true);
        }
    }

    [Fact]
    public void EmittersMaintainByteParityAndLineLimitsOnLongNamesAndUnorderedDefaultFields()
    {
        string defaultField = "defaulted_" + new string('d', 54);
        string dictField = "mapping_" + new string('m', 50);
        string arrayField = "items_" + new string('i', 62);
        string nullableDtoField = "nested_" + new string('n', 63);
        string longAction = "execute_" + new string('a', 80);

        string schemaJson = $$"""
            {
              "schemaVersion": "1.0",
              "packageName": "long_edge_app",
              "envPrefix": "LONG_EDGE_APP",
              "appFolderName": "LongEdgeApp",
              "enums": [],
              "dtos": [
                {
                  "name": "InnerDto",
                  "summary": "Nested DTO.",
                  "fields": [
                    {
                      "cSharpName": "Value",
                      "wireName": "value",
                      "pythonName": "value",
                      "type": { "kind": "int", "nullable": false },
                      "hasDefault": false
                    }
                  ]
                },
                {
                  "name": "LongDto",
                  "summary": "Stress DTO for wrapping and field ordering.",
                  "fields": [
                    {
                      "cSharpName": "DefaultedFirst",
                      "wireName": "{{defaultField}}",
                      "pythonName": "{{defaultField}}",
                      "type": { "kind": "str", "nullable": false },
                      "hasDefault": true,
                      "defaultPythonLiteral": "\"fallback\""
                    },
                    {
                      "cSharpName": "LongDict",
                      "wireName": "{{dictField}}",
                      "pythonName": "{{dictField}}",
                      "type": { "kind": "dict", "nullable": false, "elementType": { "kind": "int", "nullable": false } },
                      "hasDefault": false
                    },
                    {
                      "cSharpName": "LongArray",
                      "wireName": "{{arrayField}}",
                      "pythonName": "{{arrayField}}",
                      "type": { "kind": "array", "nullable": false, "elementType": { "kind": "dto", "targetName": "InnerDto", "nullable": false } },
                      "hasDefault": false
                    },
                    {
                      "cSharpName": "LongNullableDto",
                      "wireName": "{{nullableDtoField}}",
                      "pythonName": "{{nullableDtoField}}",
                      "type": { "kind": "dto", "targetName": "InnerDto", "nullable": true },
                      "hasDefault": false
                    }
                  ]
                }
              ],
              "methods": [
                {
                  "method": "longApi.{{longAction}}",
                  "namespace": "longApi",
                  "actionName": "{{longAction}}",
                  "kind": "command",
                  "summary": "Long action header test.",
                  "parameters": [],
                  "returnType": null
                }
              ],
              "events": []
            }
            """;

        string tempRoot = Path.Combine(Path.GetTempPath(), $"viv_long_edge_{Guid.NewGuid():N}");
        string csOut = Path.Combine(tempRoot, "cs");
        string pyOut = Path.Combine(tempRoot, "py");
        string schemaPath = Path.Combine(tempRoot, "schema.json");
        Directory.CreateDirectory(tempRoot);
        File.WriteAllText(schemaPath, schemaJson);

        try
        {
            Vivarium.Runtime.Codegen.VivariumPythonSdkEmitter.EmitFromSchemaJson(schemaJson, csOut);

            string repoRoot = Path.GetFullPath(Path.Combine(AppContext.BaseDirectory, "..", "..", "..", "..", ".."));
            string pythonExe = ResolveTestPythonExecutable();
            var psi = new ProcessStartInfo(pythonExe)
            {
                UseShellExecute = false,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
            };
            psi.ArgumentList.Add("-m");
            psi.ArgumentList.Add("vivarium_codegen");
            psi.ArgumentList.Add("--schema");
            psi.ArgumentList.Add(schemaPath);
            psi.ArgumentList.Add("--out");
            psi.ArgumentList.Add(pyOut);
            psi.Environment["PYTHONPATH"] = Path.Combine(repoRoot, "python");

            using Process proc = Process.Start(psi)!;
            string stdOut = proc.StandardOutput.ReadToEnd();
            string stdErr = proc.StandardError.ReadToEnd();
            proc.WaitForExit();
            Assert.True(proc.ExitCode == 0, $"python codegen failed: {stdOut}\n{stdErr}");

            string[] csFiles = Directory.GetFiles(csOut, "*", SearchOption.AllDirectories)
                .Select(p => Path.GetRelativePath(csOut, p))
                .OrderBy(static p => p, StringComparer.Ordinal)
                .ToArray();
            string[] pyFiles = Directory.GetFiles(pyOut, "*", SearchOption.AllDirectories)
                .Select(p => Path.GetRelativePath(pyOut, p))
                .OrderBy(static p => p, StringComparer.Ordinal)
                .ToArray();
            Assert.Equal(csFiles, pyFiles);
            foreach (string rel in csFiles)
            {
                Assert.Equal(
                    File.ReadAllBytes(Path.Combine(csOut, rel)),
                    File.ReadAllBytes(Path.Combine(pyOut, rel)));
            }

            string script =
                "import long_edge_app\n" +
                $"raw = {{'{dictField}': {{'a': 1}}, '{arrayField}': [{{'value': 2}}], '{nullableDtoField}': {{'value': 3}}}}\n" +
                "dto = long_edge_app.LongDto.from_wire(raw)\n" +
                $"assert dto.{defaultField} == 'fallback'\n" +
                $"assert dto.to_wire()['{defaultField}'] == 'fallback'\n" +
                $"assert dto.to_wire()['{dictField}'] == {{'a': 1}}\n";

            var runPsi = new ProcessStartInfo(pythonExe)
            {
                UseShellExecute = false,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
            };
            runPsi.ArgumentList.Add("-c");
            runPsi.ArgumentList.Add(script);
            runPsi.Environment["PYTHONPATH"] = csOut;
            using Process runProc = Process.Start(runPsi)!;
            string runErr = runProc.StandardError.ReadToEnd();
            runProc.WaitForExit();
            Assert.True(runProc.ExitCode == 0, $"generated SDK runtime check failed: {runErr}");

            var compilePsi = new ProcessStartInfo(pythonExe)
            {
                UseShellExecute = false,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
            };
            compilePsi.ArgumentList.Add("-m");
            compilePsi.ArgumentList.Add("py_compile");
            compilePsi.ArgumentList.Add(Path.Combine(csOut, "long_edge_app", "__init__.py"));
            compilePsi.ArgumentList.Add(Path.Combine(csOut, "long_edge_app", "types.py"));
            using Process compProc = Process.Start(compilePsi)!;
            string compErr = compProc.StandardError.ReadToEnd();
            compProc.WaitForExit();
            Assert.True(compProc.ExitCode == 0, $"py_compile failed: {compErr}");
        }
        finally
        {
            if (Directory.Exists(tempRoot)) Directory.Delete(tempRoot, recursive: true);
        }
    }

    internal static string ResolveTestPythonExecutable()
    {
        string? envOverride = Environment.GetEnvironmentVariable("VIVARIUM_TEST_PYTHON");
        if (!string.IsNullOrWhiteSpace(envOverride) && File.Exists(envOverride))
        {
            return envOverride;
        }

        string repoRoot = Path.GetFullPath(Path.Combine(AppContext.BaseDirectory, "..", "..", "..", "..", ".."));
        string venvCandidate = OperatingSystem.IsWindows()
            ? Path.Combine(repoRoot, ".venv", "Scripts", "python.exe")
            : Path.Combine(repoRoot, ".venv", "bin", "python");
        if (File.Exists(venvCandidate))
        {
            return venvCandidate;
        }

        string[] names = OperatingSystem.IsWindows()
            ? ["python.exe", "python3.exe"]
            : ["python3", "python"];
        string pathEnv = Environment.GetEnvironmentVariable("PATH") ?? string.Empty;
        foreach (string dir in pathEnv.Split(Path.PathSeparator, StringSplitOptions.RemoveEmptyEntries))
        {
            foreach (string name in names)
            {
                string candidate = Path.Combine(dir, name);
                if (File.Exists(candidate))
                {
                    return candidate;
                }
            }
        }

        return OperatingSystem.IsWindows() ? "python" : "python3";
    }

    [Fact]
    public void GeneratorExtractsGoogleDocstringsFromXmlAndSyntaxTriviaFallback()
    {
        const string source = """
            using System.Collections.Generic;
            using Vivarium.Abstractions;

            [assembly: VivariumPackage("doc_rich_app")]

            namespace DocRich;

            /// <summary>Mesh quality preset.</summary>
            public enum MeshQuality
            {
                /// <summary>Fast preview quality.</summary>
                Draft = 0,
                /// <summary>Production quality.</summary>
                Fine = 1,
            }

            /// <summary>Input options for <see cref="BuildMeshCommand"/>.</summary>
            /// <param name="Resolution">Grid resolution, or <see langword="null"/> for default.</param>
            /// <param name="Tag">Optional tag name such as <c>main</c>.</param>
            public sealed record MeshOptions(int? Resolution, string? Tag = null);

            /// <summary>Builds a mesh using <paramref name="Options"/>.</summary>
            /// <param name="Options">Mesh generation settings.</param>
            /// <param name="Quality">Preset from <see cref="MeshQuality"/>.</param>
            /// <returns>Number of generated triangles.</returns>
            [VivariumCommand("mesh.build", typeof(int))]
            public sealed record BuildMeshCommand(MeshOptions Options, MeshQuality Quality = MeshQuality.Fine);

            /// <summary>Event raised when mesh build completes.</summary>
            /// <param name="TriangleCount">Total generated triangles.</param>
            [VivariumEvent("mesh.built")]
            public readonly record struct MeshBuiltEvent(int TriangleCount);
            """;

        string outDir = Path.Combine(Path.GetTempPath(), $"viv_doc_rich_{Guid.NewGuid():N}");
        Directory.CreateDirectory(outDir);
        try
        {
            // Simulate GenerateDocumentationFile=false with DocumentationMode.None.
            var parseOptions = new CSharpParseOptions(documentationMode: DocumentationMode.None);
            SyntaxTree tree = CSharpSyntaxTree.ParseText(source, parseOptions);
            PortableExecutableReference[] refs = AppDomain.CurrentDomain.GetAssemblies()
                .Where(static a => !a.IsDynamic && !string.IsNullOrWhiteSpace(a.Location))
                .Select(static a => MetadataReference.CreateFromFile(a.Location))
                .Append(MetadataReference.CreateFromFile(typeof(VivariumPackageAttribute).Assembly.Location))
                .Append(MetadataReference.CreateFromFile(typeof(IVivariumRouter).Assembly.Location))
                .ToArray();

            var compilation = CSharpCompilation.Create(
                assemblyName: "DocRichHost",
                syntaxTrees: [tree],
                references: refs,
                options: new CSharpCompilationOptions(
                    OutputKind.DynamicallyLinkedLibrary,
                    nullableContextOptions: NullableContextOptions.Enable));

            GeneratorDriver driver = CSharpGeneratorDriver.Create(new VivariumIncrementalGenerator());
            driver = driver.RunGeneratorsAndUpdateCompilation(compilation, out Compilation outputComp, out var genDiags);
            Assert.Empty(genDiags);

            using var ms = new MemoryStream();
            var emitResult = outputComp.Emit(ms);
            Assert.True(emitResult.Success, string.Join(Environment.NewLine, emitResult.Diagnostics));

            var alc = new AssemblyLoadContext("DocRichAlc", isCollectible: true);
            try
            {
                ms.Position = 0;
                var asm = alc.LoadFromStream(ms);
                var router = (IVivariumRouter)asm.GetType("DocRich.VivariumGeneratedRouter")!
                    .GetProperty("Instance")!
                    .GetValue(null)!;

                // Struct events roundtrip without boxing and type mismatches throw ArgumentException.
                object builtEvent = Activator.CreateInstance(asm.GetType("DocRich.MeshBuiltEvent")!, [42])!;
                byte[] evBytes = (byte[])router.GetType().GetMethod("SerializeEvent")!
                    .MakeGenericMethod(asm.GetType("DocRich.MeshBuiltEvent")!)
                    .Invoke(router, ["mesh.built", builtEvent])!;
                Assert.Contains("\"triangleCount\":42", Encoding.UTF8.GetString(evBytes), StringComparison.Ordinal);

                Assert.Throws<ArgumentException>(() => router.SerializeEvent("mesh.built", "wrong-type"));

                string pkgDir = VivariumPythonSdkEmitter.EmitFromSchemaJson(router.SchemaJson, outDir);
                string initPy = File.ReadAllText(Path.Combine(pkgDir, "__init__.py"));
                string initPyi = File.ReadAllText(Path.Combine(pkgDir, "__init__.pyi"));
                string typesPy = File.ReadAllText(Path.Combine(pkgDir, "types.py"));
                string typesPyi = File.ReadAllText(Path.Combine(pkgDir, "types.pyi"));

                foreach (string content in new[] { initPy, initPyi })
                {
                    Assert.Contains("Args:", content, StringComparison.Ordinal);
                    Assert.Contains("options: Mesh generation settings.", content, StringComparison.Ordinal);
                    Assert.Contains("quality: Preset from MeshQuality.", content, StringComparison.Ordinal);
                    Assert.Contains("Returns:", content, StringComparison.Ordinal);
                    Assert.Contains("int: Number of generated triangles.", content, StringComparison.Ordinal);
                    Assert.Contains("Raises:", content, StringComparison.Ordinal);
                    Assert.Contains("VivariumValidationError:", content, StringComparison.Ordinal);
                }

                foreach (string content in new[] { typesPy, typesPyi })
                {
                    Assert.Contains("Attributes:", content, StringComparison.Ordinal);
                    Assert.Contains("Draft: Fast preview quality.", content, StringComparison.Ordinal);
                    Assert.Contains("\"\"\"Fast preview quality.\"\"\"", content, StringComparison.Ordinal);
                    Assert.Contains("Fine: Production quality.", content, StringComparison.Ordinal);
                    Assert.Contains("null for default.", content, StringComparison.Ordinal);
                    Assert.Contains("Optional tag name such as `main`.", content, StringComparison.Ordinal);
                    Assert.Contains("\"\"\"Total generated triangles.\"\"\"", content, StringComparison.Ordinal);
                }
            }
            finally
            {
                alc.Unload();
            }
        }
        finally
        {
            if (Directory.Exists(outDir))
            {
                Directory.Delete(outDir, recursive: true);
            }
        }
    }

    [Fact]
    public async Task HostPropagatesStructuredErrorDataAndSupportsRpcCancel()
    {
        var app = new TestCqrsApplication();
        await using var host = new VivariumHost(
            VivariumGeneratedRouter.Instance,
            app,
            new VivariumHostOptions { CustomAuthToken = "tok-err-cancel", EnableSessionDiscovery = false });
        app.Host = host;

        using var c2sW = new AnonymousPipeServerStream(PipeDirection.Out);
        using var c2sR = new AnonymousPipeClientStream(PipeDirection.In, c2sW.ClientSafePipeHandle);
        using var s2cW = new AnonymousPipeServerStream(PipeDirection.Out);
        using var s2cR = new AnonymousPipeClientStream(PipeDirection.In, s2cW.ClientSafePipeHandle);

        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(15));
        Task sessionTask = host.RunStreamSessionAsync(c2sR, s2cW, requireHandshake: true, ct: cts.Token);

        await WriteJsonAsync(c2sW, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"rpc.handshake\",\"params\":{\"protocolVersion\":\"1.0\",\"token\":\"tok-err-cancel\"}}", cts.Token);
        using (var _ = await ReadJsonAsync(s2cR, cts.Token)) { }

        // Structured error.data on validation failure.
        await WriteJsonAsync(c2sW, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"scene.create_object\",\"params\":{\"name\":\"   \"}}", cts.Token);
        using (JsonDocument errDoc = await ReadJsonAsync(s2cR, cts.Token))
        {
            JsonElement err = errDoc.RootElement.GetProperty("error");
            Assert.Equal(VivariumErrorCodes.ValidationError, err.GetProperty("code").GetInt32());
            JsonElement data = err.GetProperty("data");
            Assert.Equal("name", data.GetProperty("field").GetString());
            Assert.Equal("empty", data.GetProperty("reason").GetString());
        }

        // rpc.cancel alias cancels in-flight request.
        await WriteJsonAsync(c2sW, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"compute.simulate_slow\",\"params\":{\"durationMs\":10000}}", cts.Token);
        await Task.Delay(80, cts.Token);
        await WriteJsonAsync(c2sW, "{\"jsonrpc\":\"2.0\",\"method\":\"rpc.cancel\",\"params\":{\"id\":3}}", cts.Token);
        using (JsonDocument cancelDoc = await ReadJsonAsync(s2cR, cts.Token))
        {
            Assert.Equal(
                VivariumErrorCodes.OperationCancelled,
                cancelDoc.RootElement.GetProperty("error").GetProperty("code").GetInt32());
        }

        c2sW.Close();
        await sessionTask;
    }

    [Fact]
    public async Task HostRunsReadOnlyQueriesInParallelAndEnforcesQuotasAndDiagnostics()
    {
        var diagnostics = new ConcurrentQueue<VivariumDiagnosticEvent>();
        var barrier = new Barrier(2);
        var router = new ParallelQueryTestRouter(barrier);

        await using var host = new VivariumHost(
            router,
            NoOpBridge.Instance,
            new VivariumHostOptions
            {
                CustomAuthToken = "tok-parallel",
                EnableSessionDiscovery = false,
                MaxConcurrentSessions = 2,
                MaxSharedMemoryBytesPerSession = 64,
                MaxTotalSharedMemoryBytes = 96,
                OnDiagnostic = diagnostics.Enqueue,
            });

        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(10));

        // 1. Parallel Read-Only queries must pass the 2-party barrier concurrently.
        using (var aC2sW = new AnonymousPipeServerStream(PipeDirection.Out))
        using (var aC2sR = new AnonymousPipeClientStream(PipeDirection.In, aC2sW.ClientSafePipeHandle))
        using (var aS2cW = new AnonymousPipeServerStream(PipeDirection.Out))
        using (var aS2cR = new AnonymousPipeClientStream(PipeDirection.In, aS2cW.ClientSafePipeHandle))
        using (var bC2sW = new AnonymousPipeServerStream(PipeDirection.Out))
        using (var bC2sR = new AnonymousPipeClientStream(PipeDirection.In, bC2sW.ClientSafePipeHandle))
        using (var bS2cW = new AnonymousPipeServerStream(PipeDirection.Out))
        using (var bS2cR = new AnonymousPipeClientStream(PipeDirection.In, bS2cW.ClientSafePipeHandle))
        {
            Task sa = host.RunStreamSessionAsync(aC2sR, aS2cW, requireHandshake: true, ct: cts.Token);
            Task sb = host.RunStreamSessionAsync(bC2sR, bS2cW, requireHandshake: true, ct: cts.Token);

            await WriteJsonAsync(aC2sW, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"rpc.handshake\",\"params\":{\"protocolVersion\":\"1.0\",\"token\":\"tok-parallel\"}}", cts.Token);
            await WriteJsonAsync(bC2sW, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"rpc.handshake\",\"params\":{\"protocolVersion\":\"1.0\",\"token\":\"tok-parallel\"}}", cts.Token);
            using (var _ = await ReadJsonAsync(aS2cR, cts.Token)) { }
            using (var _ = await ReadJsonAsync(bS2cR, cts.Token)) { }

            await WriteJsonAsync(aC2sW, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"probe.read\",\"params\":{}}", cts.Token);
            await WriteJsonAsync(bC2sW, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"probe.read\",\"params\":{}}", cts.Token);

            using JsonDocument ra = await ReadJsonAsync(aS2cR, cts.Token);
            using JsonDocument rb = await ReadJsonAsync(bS2cR, cts.Token);
            Assert.True(ra.RootElement.GetProperty("result").GetBoolean());
            Assert.True(rb.RootElement.GetProperty("result").GetBoolean());

            // Malformed JSON triggers protocol diagnostic.
            await WriteJsonAsync(aC2sW, "{not-valid-json", cts.Token);
            using (var _ = await ReadJsonAsync(aS2cR, cts.Token)) { }

            aC2sW.Close();
            bC2sW.Close();
            await Task.WhenAll(sa, sb);
        }

        // 2. Shared-memory per-session and total byte quotas.
        using (var lease1 = host.SharedMemory.Allocate("u8", [64], ownerSessionId: "s1"))
        {
            Assert.Throws<VivariumSharedMemoryException>(() => host.SharedMemory.Allocate("u8", [1], ownerSessionId: "s1"));
            Assert.Throws<VivariumSharedMemoryException>(() => host.SharedMemory.Allocate("u8", [40], ownerSessionId: "s2"));
            using var lease2 = host.SharedMemory.Allocate("u8", [32], ownerSessionId: "s2");
            Assert.Equal(96, host.SharedMemory.TotalAllocatedBytes);
            Assert.True(host.SharedMemory.Release(lease2.Descriptor.LeaseId));
            Assert.True(host.SharedMemory.Release(lease1.Descriptor.LeaseId));
        }
        Assert.Equal(0, host.SharedMemory.TotalAllocatedBytes);
        Assert.Contains(diagnostics, static d => d.Category == VivariumDiagnosticCategory.Protocol);
    }

    [Fact]
    public async Task HostPreservesHighPrecisionDecimalsAndTransactionErrorData()
    {
        using JsonDocument errDataDoc = JsonDocument.Parse("{\"reason\":\"conflict\",\"attempt\":2}");
        var bridge = new FailingTxBridge(errDataDoc.RootElement.Clone());
        await using var host = new VivariumHost(
            new DecimalEchoRouter(),
            bridge,
            new VivariumHostOptions
            {
                EnableSessionDiscovery = false,
                CustomAuthToken = "   ",
            });

        Assert.False(string.IsNullOrWhiteSpace(host.AuthToken));

        using var c2s = new System.IO.Pipes.AnonymousPipeServerStream(System.IO.Pipes.PipeDirection.Out);
        using var c2sRead = new System.IO.Pipes.AnonymousPipeClientStream(System.IO.Pipes.PipeDirection.In, c2s.ClientSafePipeHandle);
        using var s2c = new System.IO.Pipes.AnonymousPipeServerStream(System.IO.Pipes.PipeDirection.In);
        using var s2cWrite = new System.IO.Pipes.AnonymousPipeClientStream(System.IO.Pipes.PipeDirection.Out, s2c.ClientSafePipeHandle);

        Task sessionTask = host.RunStreamSessionAsync(c2sRead, s2cWrite, requireHandshake: false);
        try
        {
            // 1. Exact 128-bit decimal round-trip over normal RPC.
            const string decMax = "79228162514264337593543950335";
            const string decMin = "-79228162514264337593543950335";
            const string decFrac = "0.1234567890123456789012345678";
            await WriteJsonAsync(
                c2s,
                $"{{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"dec.echo\",\"params\":{{\"max\":{decMax},\"min\":{decMin},\"frac\":{decFrac}}}}}",
                CancellationToken.None);
            using JsonDocument echoResp = await ReadJsonAsync(s2c, CancellationToken.None);
            JsonElement res = echoResp.RootElement.GetProperty("result");
            Assert.Equal(decimal.MaxValue, res.GetProperty("max").GetDecimal());
            Assert.Equal(decimal.MinValue, res.GetProperty("min").GetDecimal());
            Assert.Equal(0.1234567890123456789012345678m, res.GetProperty("frac").GetDecimal());

            // 2. Push event payload preserves exact 128-bit decimal.
            await host.PublishEventAsync("dec.updated", decMax);
            using JsonDocument evDoc = await ReadJsonAsync(s2c, CancellationToken.None);
            Assert.Equal(decimal.MaxValue, evDoc.RootElement.GetProperty("params").GetProperty("payload").GetDecimal());

            // 3. Transaction begin ErrorData propagation.
            bridge.FailBegin = true;
            await WriteJsonAsync(
                c2s,
                "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"rpc.batch_transaction\",\"params\":{\"label\":\"b\",\"commands\":[{\"method\":\"dec.echo\",\"params\":{}}]}}",
                CancellationToken.None);
            using JsonDocument txBeginFail = await ReadJsonAsync(s2c, CancellationToken.None);
            Assert.Equal("conflict", txBeginFail.RootElement.GetProperty("error").GetProperty("data").GetProperty("reason").GetString());

            // 4. Transaction commit ErrorData propagation.
            bridge.FailBegin = false;
            bridge.FailCommit = true;
            await WriteJsonAsync(
                c2s,
                "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"rpc.batch_transaction\",\"params\":{\"label\":\"c\",\"commands\":[{\"method\":\"dec.echo\",\"params\":{}}]}}",
                CancellationToken.None);
            using JsonDocument txCommitFail = await ReadJsonAsync(s2c, CancellationToken.None);
            Assert.Equal("conflict", txCommitFail.RootElement.GetProperty("error").GetProperty("data").GetProperty("reason").GetString());
        }
        finally
        {
            c2s.Dispose();
            s2c.Dispose();
        }

        await sessionTask;
        await host.DisposeAsync();

        // Borrowed host.SharedMemory must be safe after host disposal.
        Assert.Equal(0, host.SharedMemory.ActiveLeaseCount);
        Assert.Equal(0, host.SharedMemory.TotalAllocatedBytes);
        Assert.Throws<ObjectDisposedException>(() => host.SharedMemory.TryGetLease("x", out _));
        Assert.Throws<ObjectDisposedException>(() => host.SharedMemory.Release("x"));
    }

    [Fact]
    public async Task NonCancellableAnonymousPipeStreamHonorsHandshakeTimeoutAndFastDispose()
    {
        // 1. HandshakeTimeout must promptly terminate a blocked AnonymousPipe read.
        await using (var hsHost = new VivariumHost(
            new DecimalEchoRouter(),
            NoOpBridge.Instance,
            new VivariumHostOptions
            {
                EnableSessionDiscovery = false,
                HandshakeTimeout = TimeSpan.FromMilliseconds(100),
            }))
        {
            using var c2s = new System.IO.Pipes.AnonymousPipeServerStream(System.IO.Pipes.PipeDirection.Out);
            using var c2sRead = new System.IO.Pipes.AnonymousPipeClientStream(System.IO.Pipes.PipeDirection.In, c2s.ClientSafePipeHandle);
            using var s2c = new System.IO.Pipes.AnonymousPipeServerStream(System.IO.Pipes.PipeDirection.In);
            using var s2cWrite = new System.IO.Pipes.AnonymousPipeClientStream(System.IO.Pipes.PipeDirection.Out, s2c.ClientSafePipeHandle);

            var sw = Stopwatch.StartNew();
            await hsHost.RunStreamSessionAsync(c2sRead, s2cWrite, requireHandshake: true);
            sw.Stop();
            Assert.True(sw.Elapsed < TimeSpan.FromSeconds(2), $"HandshakeTimeout took too long: {sw.Elapsed}");
        }

        // 2. DisposeAsync must complete promptly (< 2s, not 5s) even while the client pipe remains open.
        var dispHost = new VivariumHost(
            new DecimalEchoRouter(),
            NoOpBridge.Instance,
            new VivariumHostOptions
            {
                EnableSessionDiscovery = false,
                HandshakeTimeout = TimeSpan.FromSeconds(30),
            });
        using var dC2s = new System.IO.Pipes.AnonymousPipeServerStream(System.IO.Pipes.PipeDirection.Out);
        using var dC2sRead = new System.IO.Pipes.AnonymousPipeClientStream(System.IO.Pipes.PipeDirection.In, dC2s.ClientSafePipeHandle);
        using var dS2c = new System.IO.Pipes.AnonymousPipeServerStream(System.IO.Pipes.PipeDirection.In);
        using var dS2cWrite = new System.IO.Pipes.AnonymousPipeClientStream(System.IO.Pipes.PipeDirection.Out, dS2c.ClientSafePipeHandle);

        Task blockedSession = dispHost.RunStreamSessionAsync(dC2sRead, dS2cWrite, requireHandshake: true);
        await Task.Delay(50);

        var disposeSw = Stopwatch.StartNew();
        await dispHost.DisposeAsync();
        disposeSw.Stop();
        Assert.True(disposeSw.Elapsed < TimeSpan.FromSeconds(2), $"DisposeAsync hung: {disposeSw.Elapsed}");
        await blockedSession;
    }

    [Fact]
    public async Task SessionDirectoryAndRunScriptPreserveUnixXdgAndSearchedLocationsAndRejectNullArgs()
    {
        // Reject null argument elements in RunScriptAsync.
        await using var host = new VivariumHost(
            new DecimalEchoRouter(),
            NoOpBridge.Instance,
            new VivariumHostOptions { EnableSessionDiscovery = false });
        await host.StartAsync();

        await Assert.ThrowsAsync<ArgumentNullException>(() =>
            VivariumProcessSupervisor.RunScriptAsync(
                host,
                "dummy.py",
                arguments: ["ok", null!]));

        // RunScriptAsync with missing interpreter must populate SearchedLocations.
        VivariumPythonNotFoundException notFound = await Assert.ThrowsAsync<VivariumPythonNotFoundException>(() =>
            VivariumProcessSupervisor.RunScriptAsync(
                host,
                "dummy.py",
                pythonExecutable: Path.Combine(Path.GetTempPath(), $"missing_py_{Guid.NewGuid():N}.exe")));
        Assert.NotEmpty(notFound.SearchedLocations);

        // Verify Unix XDG_RUNTIME_DIR parity between GetSessionDirectory, RegisterSession, and Host.SessionFilePath.
        if (!OperatingSystem.IsWindows())
        {
            // Keep the directory short under /tmp so macOS stays within its 104-byte sun_path limit.
            string tempXdg = Path.Combine("/tmp", $"vx_{Guid.NewGuid().ToString("N")[..8]}");
            Directory.CreateDirectory(tempXdg);
            string? origXdg = Environment.GetEnvironmentVariable("XDG_RUNTIME_DIR");
            try
            {
                Environment.SetEnvironmentVariable("XDG_RUNTIME_DIR", tempXdg);
                string dir = Vivarium.Runtime.Discovery.VivariumSessionRegistry.GetSessionDirectory("xdg_probe");
                Assert.StartsWith(Path.GetFullPath(tempXdg), Path.GetFullPath(dir), StringComparison.Ordinal);

                await using var xdgHost = new VivariumHost(
                    new DecimalEchoRouter(),
                    NoOpBridge.Instance,
                    new VivariumHostOptions { EnableSessionDiscovery = true });
                await xdgHost.StartAsync();
                Assert.NotNull(xdgHost.SessionFilePath);
                Assert.StartsWith(Path.GetFullPath(tempXdg), Path.GetFullPath(xdgHost.SessionFilePath!), StringComparison.Ordinal);
            }
            finally
            {
                Environment.SetEnvironmentVariable("XDG_RUNTIME_DIR", origXdg);
                if (Directory.Exists(tempXdg))
                {
                    Directory.Delete(tempXdg, recursive: true);
                }
            }
        }
    }

    private static Task WriteJsonAsync(Stream stream, string json, CancellationToken ct) =>
        LspFrameCodec.WriteFrameAsync(stream, Encoding.UTF8.GetBytes(json), ct).AsTask();

    private static async Task<JsonDocument> ReadJsonAsync(Stream stream, CancellationToken ct)
    {
        byte[]? bytes = await LspFrameCodec.ReadFrameAsync(stream, ct);
        Assert.NotNull(bytes);
        return JsonDocument.Parse(bytes!);
    }

    private sealed class DecimalEchoRouter : IVivariumRouter
    {
        public string PackageName => "decimal_probe";
        public string EnvPrefix => "DECIMAL_PROBE";
        public string AppFolderName => "decimal_probe";
        public string SchemaJson => "{\"schemaVersion\":\"1.0\",\"packageName\":\"decimal_probe\",\"envPrefix\":\"DECIMAL_PROBE\",\"appFolderName\":\"decimal_probe\",\"enums\":[],\"dtos\":[],\"methods\":[],\"events\":[]}";
        public bool IsQuery(string method) => method == "dec.echo";

        public ValueTask<byte[]?> DispatchAsync(
            string method,
            JsonElement? paramsElement,
            IVivariumDispatcherBridge bridge,
            CancellationToken ct)
        {
            if (method == "dec.echo")
            {
                byte[] bytes = paramsElement.HasValue
                    ? Encoding.UTF8.GetBytes(paramsElement.Value.GetRawText())
                    : Encoding.UTF8.GetBytes("null");
                return ValueTask.FromResult<byte[]?>(bytes);
            }

            throw new VivariumMethodNotFoundException(method);
        }

        public byte[] SerializeEvent<TEvent>(string topic, TEvent payload) where TEvent : notnull =>
            Encoding.UTF8.GetBytes((string)(object)payload);
    }

    private sealed class FailingTxBridge(JsonElement errorData) : IVivariumDispatcherBridge
    {
        public bool FailBegin { get; set; }
        public bool FailCommit { get; set; }

        public ValueTask ExecuteCommandAsync<TCommand>(TCommand command, CancellationToken ct) where TCommand : notnull =>
            throw new VivariumMethodNotFoundException(typeof(TCommand).Name);
        public ValueTask<TResult> ExecuteCommandAsync<TCommand, TResult>(TCommand command, CancellationToken ct) where TCommand : notnull =>
            throw new VivariumMethodNotFoundException(typeof(TCommand).Name);
        public ValueTask<TResult> ExecuteQueryAsync<TQuery, TResult>(TQuery query, CancellationToken ct) where TQuery : notnull =>
            throw new VivariumMethodNotFoundException(typeof(TQuery).Name);
        public ValueTask<IVivariumTransactionScope> BeginTransactionAsync(string label, CancellationToken ct)
        {
            if (FailBegin)
            {
                throw new VivariumRpcException(-32050, "tx begin failed", errorData: errorData);
            }

            return ValueTask.FromResult<IVivariumTransactionScope>(new FailingScope(this, errorData));
        }

        private sealed class FailingScope(FailingTxBridge owner, JsonElement errorData) : IVivariumTransactionScope
        {
            public ValueTask CommitAsync(CancellationToken ct)
            {
                if (owner.FailCommit)
                {
                    throw new VivariumRpcException(-32051, "tx commit failed", errorData: errorData);
                }

                return ValueTask.CompletedTask;
            }

            public ValueTask DisposeAsync() => ValueTask.CompletedTask;
        }
    }

    private sealed class ParallelQueryTestRouter(Barrier barrier) : IVivariumRouter
    {
        public string PackageName => "parallel_probe";
        public string EnvPrefix => "PARALLEL_PROBE";
        public string AppFolderName => "parallel_probe";
        public string SchemaJson => "{\"schemaVersion\":\"1.0\",\"packageName\":\"parallel_probe\",\"envPrefix\":\"PARALLEL_PROBE\",\"appFolderName\":\"parallel_probe\",\"enums\":[],\"dtos\":[],\"methods\":[],\"events\":[]}";
        public bool IsQuery(string method) => method == "probe.read";

        public ValueTask<byte[]?> DispatchAsync(
            string method,
            JsonElement? paramsElement,
            IVivariumDispatcherBridge bridge,
            CancellationToken ct)
        {
            if (method == "probe.read")
            {
                bool joined = barrier.SignalAndWait(TimeSpan.FromSeconds(5), ct);
                Assert.True(joined, "Concurrent read-only queries did not enter the barrier together.");
                return ValueTask.FromResult<byte[]?>(Encoding.UTF8.GetBytes("true"));
            }

            throw new VivariumMethodNotFoundException(method);
        }

        public byte[] SerializeEvent<TEvent>(string topic, TEvent payload) where TEvent : notnull =>
            throw new InvalidOperationException(topic);
    }

    private sealed class NoOpBridge : IVivariumDispatcherBridge
    {
        public static readonly NoOpBridge Instance = new();
        public ValueTask ExecuteCommandAsync<TCommand>(TCommand command, CancellationToken ct) where TCommand : notnull =>
            throw new VivariumMethodNotFoundException(typeof(TCommand).Name);
        public ValueTask<TResult> ExecuteCommandAsync<TCommand, TResult>(TCommand command, CancellationToken ct) where TCommand : notnull =>
            throw new VivariumMethodNotFoundException(typeof(TCommand).Name);
        public ValueTask<TResult> ExecuteQueryAsync<TQuery, TResult>(TQuery query, CancellationToken ct) where TQuery : notnull =>
            throw new VivariumMethodNotFoundException(typeof(TQuery).Name);
        public ValueTask<IVivariumTransactionScope> BeginTransactionAsync(string label, CancellationToken ct) =>
            ValueTask.FromResult<IVivariumTransactionScope>(NoOpVivariumTransactionScope.Instance);
    }
}
