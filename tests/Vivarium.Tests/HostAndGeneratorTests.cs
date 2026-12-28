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
                InteractiveTransactionTimeout = TimeSpan.FromMilliseconds(180),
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
        for (int i = 0; i < 4; i++)
        {
            await Task.Delay(70, cts.Token);
            (JsonDocument createOk, List<JsonDocument> evs) = await CallRawSkippingEventsAsync(
                aC2sW, aS2cR, 10 + i, "scene.create_object", $"{{\"name\":\"Alive{i}\"}}", cts.Token);
            createOk.Dispose();
            foreach (JsonDocument ev in evs) ev.Dispose();
        }

        using JsonDocument commitOk = await CallRawAsync(aC2sW, aS2cR, 20, "rpc.tx.commit", $"{{\"txId\":\"{activeTxId}\"}}", cts.Token);
        Assert.True(commitOk.RootElement.GetProperty("result").GetProperty("ok").GetBoolean());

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
        Assert.Equal(4, bItems.Length);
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
