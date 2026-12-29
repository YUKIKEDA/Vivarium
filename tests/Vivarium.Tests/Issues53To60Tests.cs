using System.Collections.Concurrent;
using System.IO.Pipes;
using System.Runtime.Loader;
using System.Text;
using System.Text.Json;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Vivarium.Abstractions;
using Vivarium.BundledPython.Provisioning;
using Vivarium.Generator;
using Vivarium.Runtime;
using Vivarium.Runtime.Codegen;
using Vivarium.Runtime.Transport;
using Vivarium.TestHost;
using Xunit;

namespace Vivarium.Tests;

public sealed class Issues53To60Tests
{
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

        string outDir = Path.Combine(Path.GetTempPath(), $"viv_doc53_{Guid.NewGuid():N}");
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

                // #60: readonly record struct event roundtrips cleanly and mismatches throw InvalidOperationException.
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
    public void BundledPythonTempRootIsScopedAndPrivate()
    {
        string lockDir = ProvisioningOptions.GetTempLockDirectory();
        Assert.False(string.IsNullOrWhiteSpace(lockDir));
        if (!OperatingSystem.IsWindows())
        {
            string posixRoot = ProvisioningOptions.GetPosixUserTempRoot();
            Assert.StartsWith(posixRoot, lockDir, StringComparison.Ordinal);
            UnixFileMode mode = File.GetUnixFileMode(posixRoot);
            Assert.Equal(
                UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute,
                mode & (UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute |
                        UnixFileMode.GroupRead | UnixFileMode.GroupWrite | UnixFileMode.GroupExecute |
                        UnixFileMode.OtherRead | UnixFileMode.OtherWrite | UnixFileMode.OtherExecute));
        }
    }

    [Fact]
    public void AllTwelveTensorRefDtypesRoundtripSizesCorrectly()
    {
        var expected = new (string Dtype, int ItemSize)[]
        {
            ("bool", 1),
            ("i8", 1),
            ("u8", 1),
            ("i16", 2),
            ("u16", 2),
            ("f16", 2),
            ("i32", 4),
            ("u32", 4),
            ("f32", 4),
            ("i64", 8),
            ("u64", 8),
            ("f64", 8),
        };

        foreach ((string dtype, int itemSize) in expected)
        {
            Assert.Equal(itemSize, TensorRef.GetElementByteSize(dtype));
            var t = new TensorRef("lease-1", TensorRef.KindFile, "/tmp/mem-1", 0, 6L * itemSize, dtype, [2, 3], false);
            Assert.Equal(dtype, t.Dtype);
            Assert.Equal(6L * itemSize, t.ByteLength);
        }
    }

    [Fact]
    public async Task HostPropagatesStructuredErrorDataAndSupportsRpcCancel()
    {
        var app = new TestCqrsApplication();
        await using var host = new VivariumHost(
            VivariumGeneratedRouter.Instance,
            app,
            new VivariumHostOptions { CustomAuthToken = "tok-58", EnableSessionDiscovery = false });
        app.Host = host;

        using var c2sW = new AnonymousPipeServerStream(PipeDirection.Out);
        using var c2sR = new AnonymousPipeClientStream(PipeDirection.In, c2sW.ClientSafePipeHandle);
        using var s2cW = new AnonymousPipeServerStream(PipeDirection.Out);
        using var s2cR = new AnonymousPipeClientStream(PipeDirection.In, s2cW.ClientSafePipeHandle);

        using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(15));
        Task sessionTask = host.RunStreamSessionAsync(c2sR, s2cW, requireHandshake: true, ct: cts.Token);

        await WriteJsonAsync(c2sW, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"rpc.handshake\",\"params\":{\"protocolVersion\":\"1.0\",\"token\":\"tok-58\"}}", cts.Token);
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
                CustomAuthToken = "tok-60",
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

            await WriteJsonAsync(aC2sW, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"rpc.handshake\",\"params\":{\"protocolVersion\":\"1.0\",\"token\":\"tok-60\"}}", cts.Token);
            await WriteJsonAsync(bC2sW, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"rpc.handshake\",\"params\":{\"protocolVersion\":\"1.0\",\"token\":\"tok-60\"}}", cts.Token);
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

    private static Task WriteJsonAsync(Stream stream, string json, CancellationToken ct) =>
        LspFrameCodec.WriteFrameAsync(stream, Encoding.UTF8.GetBytes(json), ct).AsTask();

    private static async Task<JsonDocument> ReadJsonAsync(Stream stream, CancellationToken ct)
    {
        byte[]? bytes = await LspFrameCodec.ReadFrameAsync(stream, ct);
        Assert.NotNull(bytes);
        return JsonDocument.Parse(bytes!);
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
