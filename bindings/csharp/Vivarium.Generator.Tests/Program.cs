using System.Text.Json;
#if !VIVARIUM_AOT_SMOKE
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Vivarium.Generator;
#endif
using Vivarium;

namespace Vivarium.Generator.Tests;

/// <summary>Primitive shape kind used by the C# source generator round-trip test.</summary>
public enum ShapeKind
{
    /// <summary>Circular shape primitive.</summary>
    Circle = 0,
    /// <summary>Rectangular shape primitive.</summary>
    Rectangle = 1,
}

/// <summary>Canvas item record exercising enum, byte[], and JsonElement fields.</summary>
/// <param name="Id">Assigned item identifier.</param>
/// <param name="Name">Item display name.</param>
/// <param name="Kind">Geometric shape kind.</param>
/// <param name="Tag">Arbitrary binary tag encoded as Base64 on the wire.</param>
/// <param name="Meta">Arbitrary JSON metadata object.</param>
public sealed record CanvasItem(int Id, string Name, ShapeKind Kind, byte[] Tag, JsonElement Meta);

/// <summary>Nested record used to verify stream-derailment and required-field validation.</summary>
/// <param name="Role">Required role string field.</param>
public sealed record SubDto(string Role);

/// <summary>Record covering nullable value and reference fields in generated JSON writers.</summary>
/// <param name="Id">Optional integer identifier.</param>
/// <param name="Label">Optional display label.</param>
public sealed record OptionalFieldsDto(int? Id, string? Label);

/// <summary>Record exercising empty-list defaults on DTO fields.</summary>
/// <param name="Name">Required item name.</param>
/// <param name="Tags">Optional tags defaulting to an empty list when omitted.</param>
public sealed record DefaultListDto(string Name, List<string> Tags = default!);

/// <summary>Event payload broadcast when an item is added.</summary>
/// <param name="Id">Added item identifier.</param>
/// <param name="Name">Added item display name.</param>
public sealed record ItemAddedEvent(int Id, string Name);

/// <summary>Discriminated union domain error raised by source-generated commands.</summary>
[VivariumUnion]
public abstract record StudioError
{
    /// <summary>Raised when input parameters fail validation.</summary>
    /// <param name="Reason">Human-readable validation failure reason.</param>
    public sealed record ValidationFailed(string Reason) : StudioError;

    /// <summary>Raised when a referenced canvas item does not exist.</summary>
    /// <param name="Id">Missing item identifier.</param>
    public sealed record ItemNotFound(int Id) : StudioError;
}

/// <summary>Attribute-defined contract exercised against a live Python guest process.</summary>
[VivariumContract("cs_studio")]
[VivariumEvent("canvas.item_added", typeof(ItemAddedEvent), Summary = "Fired when an item is added.")]
public sealed partial class StudioContractHandler
{
    /// <summary>In-memory list of added canvas items.</summary>
    private readonly List<CanvasItem> _items = [];

    /// <summary>Adds a new canvas item with default arguments and emits a broadcast event.</summary>
    /// <param name="ctx">Per-request host context.</param>
    /// <param name="name">Display name for the item.</param>
    /// <param name="kind">Shape primitive kind.</param>
    /// <param name="tag">Optional binary tag bytes.</param>
    /// <param name="meta">Optional metadata JSON object.</param>
    /// <returns>The created canvas item record.</returns>
    [VivariumCommand("canvas.add_item", Throws = typeof(StudioError))]
    public Task<CanvasItem> AddItemAsync(
        VivariumRequestContext ctx,
        string name,
        ShapeKind kind = ShapeKind.Circle,
        byte[]? tag = null,
        JsonElement? meta = null)
    {
        if (string.IsNullOrWhiteSpace(name))
        {
            throw Fault(new StudioError.ValidationFailed("name must not be empty"), "invalid name");
        }
        var metaVal = meta ?? JsonDocument.Parse("{}").RootElement.Clone();
        var item = new CanvasItem(_items.Count + 1, name, kind, tag ?? [], metaVal);
        _items.Add(item);
        PublishCanvasItemAdded(ctx.Host, new ItemAddedEvent(item.Id, item.Name));
        return Task.FromResult(item);
    }

    /// <summary>Lists canvas items optionally filtered by primitive kind.</summary>
    /// <param name="filterKind">Optional shape kind filter.</param>
    /// <param name="ct">Cooperative cancellation token.</param>
    /// <returns>Matching canvas items.</returns>
    [VivariumQuery("canvas.list_items")]
    public ValueTask<List<CanvasItem>> ListItemsAsync(ShapeKind? filterKind = null, CancellationToken ct = default)
    {
        ct.ThrowIfCancellationRequested();
        var filtered = filterKind is null ? [.. _items] : _items.Where(i => i.Kind == filterKind.Value).ToList();
        return ValueTask.FromResult(filtered);
    }

    /// <summary>Echoes a raw byte array to verify Base64 round-tripping.</summary>
    /// <param name="data">Arbitrary input bytes.</param>
    /// <returns>Identical raw byte sequence.</returns>
    [VivariumQuery("ops.echo_bytes")]
    public byte[] EchoBytes(byte[] data) => data;

    /// <summary>Looks up an item by ID or throws a typed <see cref="StudioError.ItemNotFound"/>.</summary>
    /// <param name="id">Target item identifier.</param>
    /// <returns>Matching item record.</returns>
    [VivariumQuery("canvas.get_item", Throws = typeof(StudioError))]
    public CanvasItem GetItem(int id)
    {
        var item = _items.FirstOrDefault(i => i.Id == id);
        if (item is null)
        {
            throw Fault(new StudioError.ItemNotFound(id), $"item {id} not found");
        }
        return item;
    }

    /// <summary>Allocates a shared-memory float32 tensor filled with a linear ramp.</summary>
    /// <param name="ctx">Per-request host context.</param>
    /// <param name="count">Number of float32 elements to allocate.</param>
    /// <returns>Wire tensor descriptor pointing to the populated shared-memory buffer.</returns>
    [VivariumCommand("tensor.create_ramp")]
    public TensorRef CreateRamp(VivariumRequestContext ctx, int count = 4)
    {
        using var tensor = ctx.AllocTensor<float>("f32", [count]);
        var span = tensor.AsSpan();
        for (int i = 0; i < count; i++)
        {
            span[i] = i + 1.5f;
        }
        return tensor.Descriptor!;
    }

    /// <summary>Clears all canvas items.</summary>
    [VivariumCommand("canvas.clear")]
    public void Clear() => _items.Clear();

    /// <summary>Echoes a nested DTO field alongside a defaulted role parameter.</summary>
    /// <param name="dto">Required nested DTO object.</param>
    /// <param name="role">Optional caller role.</param>
    /// <returns>Summary combining both values.</returns>
    [VivariumQuery("ops.check_dto")]
    public string CheckDto(SubDto dto, string role = "guest") => $"{dto.Role}:{role}";

    /// <summary>Echoes a DTO containing nullable value and reference properties.</summary>
    /// <param name="dto">DTO with optional fields.</param>
    /// <returns>Identical DTO value.</returns>
    [VivariumQuery("ops.echo_optional_dto")]
    public OptionalFieldsDto EchoOptionalDto(OptionalFieldsDto dto) => dto;

    /// <summary>Echoes a DTO and method parameter using empty-list defaults.</summary>
    /// <param name="dto">DTO whose <c>tags</c> field defaults to <c>[]</c>.</param>
    /// <param name="extra">Method parameter defaulting to <c>[]</c>.</param>
    /// <returns>Combined tag list.</returns>
    [VivariumQuery("ops.echo_default_lists")]
    public List<string> EchoDefaultLists(DefaultListDto dto, List<string> extra = default!) => [.. dto.Tags, .. extra];
}

/// <summary>Entry point running Roslyn diagnostic checks and a live source-generated Python E2E test.</summary>
internal static class Program
{
    /// <summary>Executes all source generator unit and integration tests.</summary>
    /// <returns>Exit code 0 on success.</returns>
    private static async Task<int> Main()
    {
        NativeMethods.VerifyAbiLayout();
        if (VivariumStatus.Unauthorized != 3 || VivariumStatus.NotFound != 4)
        {
            throw new InvalidOperationException($"Unexpected VivariumStatus constants: Unauthorized={VivariumStatus.Unauthorized}, NotFound={VivariumStatus.NotFound}");
        }
        // Negative outer dimension must be rejected even when an inner dimension is zero.
        using (var negShapeTensor = new SharedTensor<float>(
            new VivariumShmPinHandle(),
            (nint)8,
            16,
            new TensorRef(new BlobRef("l", "file", "p", 0, 16, false, false), "f32", [-1, 0], [0, 4])))
        {
            bool sawNegOuter = false;
            try
            {
                _ = negShapeTensor.AsSpan();
            }
            catch (InvalidOperationException ex) when (ex.Message.Contains("negative", StringComparison.OrdinalIgnoreCase))
            {
                sawNegOuter = true;
            }
            if (!sawNegOuter)
            {
                throw new InvalidOperationException("Expected InvalidOperationException for shape [-1, 0] in SharedTensor<float>.AsSpan().");
            }
        }
#if !VIVARIUM_AOT_SMOKE
        RunDiagnosticTests();
        RunIncrementalCacheHitTest();
#endif
        await RunDispatchValidationTestsAsync();
        RunCancelSlotLockFreeTest();
        await RunLivePythonRoundTripAsync();
        Console.WriteLine("All Vivarium.Generator tests passed.");
        return 0;
    }

    /// <summary>Verifies <c>RequestCancelSlot.TryCancel</c> runs callbacks outside lock so concurrent <c>Dispose</c> cannot deadlock.</summary>
    private static void RunCancelSlotLockFreeTest()
    {
        var slot = new VivariumHost.RequestCancelSlot();
        bool callbackFinished = false;
        using (slot.Token.Register(() =>
        {
            // Wait synchronously on Dispose() from another thread; this deadlocks if TryCancel holds _gate.
            Task.Run(slot.Dispose).GetAwaiter().GetResult();
            callbackFinished = true;
        }))
        {
            slot.TryCancel();
        }
        if (!callbackFinished)
        {
            throw new InvalidOperationException("Expected RequestCancelSlot callback and concurrent Dispose to complete.");
        }
    }

    /// <summary>Verifies malformed JSON payloads map to <see cref="VivariumErrorCodes.InvalidParams"/> without derailing.</summary>
    private static async Task RunDispatchValidationTestsAsync()
    {
        var handler = new StudioContractHandler();
        static async Task AssertInvalidParams(StudioContractHandler h, string method, string json)
        {
            byte[] payload = System.Text.Encoding.UTF8.GetBytes(json);
            try
            {
                await h.DispatchAsync(null!, method, payload);
            }
            catch (VivariumRpcException ex) when (ex.RpcCode == VivariumErrorCodes.InvalidParams)
            {
                return;
            }
            throw new InvalidOperationException($"Expected InvalidParams (-32602) for {method} with payload {json}");
        }

        // Non-object DTO must not derail Utf8JsonReader into consuming the sibling 'role' argument.
        await AssertInvalidParams(handler, "ops.check_dto", """{"dto":123,"role":"admin"}""");
        // Missing required field on nested DTO must fail with InvalidParams.
        await AssertInvalidParams(handler, "ops.check_dto", """{"dto":{},"role":"admin"}""");
        // Null for non-nullable string must not coerce to empty string.
        await AssertInvalidParams(handler, "canvas.add_item", """{"name":null}""");
        // Non-object params array must fail even on zero-param and all-default methods.
        await AssertInvalidParams(handler, "canvas.clear", "[1,2]");
        await AssertInvalidParams(handler, "tensor.create_ramp", "[1,2]");
        // Type mismatch must map to InvalidParams (-32602) rather than InternalError (-32603).
        await AssertInvalidParams(handler, "canvas.get_item", """{"id":"not_an_int"}""");

        // Regression: Option<string> inside a record must compile and round-trip non-null and null values.
        byte[] nonNullOut = await handler.DispatchAsync(
            null!,
            "ops.echo_optional_dto",
            System.Text.Encoding.UTF8.GetBytes("""{"dto":{"id":7,"label":"alpha"}}"""));
        using (JsonDocument doc = JsonDocument.Parse(nonNullOut))
        {
            if (doc.RootElement.GetProperty("id").GetInt32() != 7 ||
                doc.RootElement.GetProperty("label").GetString() != "alpha")
            {
                throw new InvalidOperationException($"Unexpected non-null optional DTO round-trip: {doc.RootElement.GetRawText()}");
            }
        }
        byte[] nullOut = await handler.DispatchAsync(
            null!,
            "ops.echo_optional_dto",
            System.Text.Encoding.UTF8.GetBytes("""{"dto":{"id":null,"label":null}}"""));
        using (JsonDocument doc = JsonDocument.Parse(nullOut))
        {
            if (doc.RootElement.GetProperty("id").ValueKind != JsonValueKind.Null ||
                doc.RootElement.GetProperty("label").ValueKind != JsonValueKind.Null)
            {
                throw new InvalidOperationException($"Unexpected null optional DTO round-trip: {doc.RootElement.GetRawText()}");
            }
        }

        // Empty-list defaults (`= default!` on List<T>) must emit `empty_list` and accept omitted JSON keys.
        if (!StudioContractHandler.SchemaJson.Contains("\"empty_list\"", StringComparison.Ordinal))
        {
            throw new InvalidOperationException($"Expected empty_list default in SchemaJson: {StudioContractHandler.SchemaJson}");
        }
        byte[] listOut = await handler.DispatchAsync(
            null!,
            "ops.echo_default_lists",
            System.Text.Encoding.UTF8.GetBytes("""{"dto":{"name":"alpha"}}"""));
        using (JsonDocument doc = JsonDocument.Parse(listOut))
        {
            if (doc.RootElement.ValueKind != JsonValueKind.Array || doc.RootElement.GetArrayLength() != 0)
            {
                throw new InvalidOperationException($"Expected empty array for omitted default lists: {doc.RootElement.GetRawText()}");
            }
        }

        // Verify negative AllocBlob, disposed AsSpan() UAF guard, and SharedTensor<T> dtype/stride validation.
        using (VivariumHost host = handler.CreateHost(new VivariumHostOptions
        {
            MaxFrameBytes = 1024 * 1024,
            MaxConcurrentSessions = 4,
            HandshakeTimeoutMs = 5_000,
            OnSessionClosed = _ => { },
        }))
        {
            bool sawNegative = false;
            try
            {
                _ = host.AllocBlob(-1);
            }
            catch (ArgumentOutOfRangeException)
            {
                sawNegative = true;
            }
            if (!sawNegative)
            {
                throw new InvalidOperationException("Expected ArgumentOutOfRangeException for negative AllocBlob.");
            }

            SharedBlob blob = host.AllocBlob(16);
            blob.Dispose();
            bool sawDisposedBlob = false;
            try
            {
                _ = blob.AsSpan();
            }
            catch (ObjectDisposedException)
            {
                sawDisposedBlob = true;
            }
            if (!sawDisposedBlob)
            {
                throw new InvalidOperationException("Expected ObjectDisposedException on disposed SharedBlob.AsSpan().");
            }

            using SharedTensor<double> wrongTensor = host.AllocTensor<double>("f32", [2]);
            bool sawDtypeErr = false;
            try
            {
                _ = wrongTensor.AsSpan();
            }
            catch (InvalidOperationException)
            {
                sawDtypeErr = true;
            }
            if (!sawDtypeErr)
            {
                throw new InvalidOperationException("Expected InvalidOperationException on mismatched SharedTensor<T>.AsSpan().");
            }
        }
    }

#if !VIVARIUM_AOT_SMOKE
    /// <summary>Verifies <c>VIV001</c>–<c>VIV007</c> fire on invalid attribute-defined contract definitions.</summary>
    private static void RunDiagnosticTests()
    {
        AssertDiagnostic("VIV001", """
            using Vivarium;
            [VivariumContract("bad_pkg")]
            public class NotPartial { }
            """);

        AssertDiagnostic("VIV002", """
            using Vivarium;
            [VivariumContract("Bad-Name")]
            public partial class BadPkg { }
            """);

        AssertDiagnostic("VIV003", """
            using Vivarium;
            [VivariumContract("bad_wire")]
            public partial class BadWire
            {
                [VivariumCommand("rpc.reserved")]
                public void Nope() { }
            }
            """);

        AssertDiagnostic("VIV004", """
            using Vivarium;
            [VivariumContract("bad_query")]
            public partial class BadQuery
            {
                [VivariumQuery("q.void")]
                public void Nope() { }
            }
            """);

        AssertDiagnostic("VIV005", """
            using Vivarium;
            using System.Collections.Generic;
            [VivariumContract("bad_type")]
            public partial class BadType
            {
                [VivariumQuery("q.map")]
                public Dictionary<int, string> Nope() => new();
            }
            """);

        AssertDiagnostic("VIV006", """
            using Vivarium;
            [VivariumUnion]
            public abstract record EmptyErr;
            [VivariumContract("bad_union")]
            public partial class BadUnion
            {
                [VivariumCommand("u.fail", Throws = typeof(EmptyErr))]
                public void Nope() { }
            }
            """);

        AssertDiagnostic("VIV007", """
            using Vivarium;
            public enum BadErr { A = 0 }
            [VivariumContract("bad_throws")]
            public partial class BadThrows
            {
                [VivariumCommand("t.fail", Throws = typeof(BadErr))]
                public void Nope() { }
            }
            """);

        AssertDiagnostic("VIV005", """
            using Vivarium;
            public sealed record Node(Node? Next);
            [VivariumContract("bad_cycle")]
            public partial class BadCycle
            {
                [VivariumQuery("c.get")]
                public Node Get() => new(null);
            }
            """);

        AssertDiagnostic("VIV005", """
            using Vivarium;
            [VivariumContract("bad_nan")]
            public partial class BadNan
            {
                [VivariumQuery("n.calc")]
                public double Calc(double x = double.NaN) => x;
            }
            """);

        AssertDiagnostic("VIV005", """
            using Vivarium;
            public enum DupEnum { A = 0, AliasA = 0 }
            [VivariumContract("bad_enum")]
            public partial class BadEnum
            {
                [VivariumQuery("e.get")]
                public DupEnum Get() => DupEnum.A;
            }
            """);

        AssertDiagnostic("VIV002", """
            using Vivarium;
            public partial class Outer
            {
                [VivariumContract("nested_pkg")]
                public partial class Inner { }
            }
            """);

        AssertDiagnostic("VIV005", """
            using Vivarium;
            [VivariumContract("static_pkg")]
            public partial class StaticMethod
            {
                [VivariumCommand("s.run")]
                public static void Run() { }
            }
            """);

        AssertDiagnostic("VIV003", """
            using Vivarium;
            [VivariumContract("dual_attr")]
            public partial class DualAttr
            {
                [VivariumCommand("d.op")]
                [VivariumQuery("d.op")]
                public int Op() => 1;
            }
            """);

        AssertDiagnostic("VIV003", """
            using Vivarium;
            [VivariumContract("dup_ev")]
            [VivariumEvent("canvas.item_added", typeof(int))]
            [VivariumEvent("canvas_item_added", typeof(int))]
            public partial class DupEvent { }
            """);
    }

    /// <summary>Runs the Roslyn generator against inline C# source and asserts an expected diagnostic ID.</summary>
    /// <param name="expectedId">Expected diagnostic identifier (for example <c>"VIV001"</c>).</param>
    /// <param name="source">Inline C# source text to compile.</param>
    private static void AssertDiagnostic(string expectedId, string source)
    {
        var parseOpts = CSharpParseOptions.Default.WithLanguageVersion(LanguageVersion.CSharp12);
        var tree = CSharpSyntaxTree.ParseText(source, parseOpts);
        // Gather core BCL and Vivarium metadata references from the current runtime load context.
        var refs = new List<MetadataReference>
        {
            MetadataReference.CreateFromFile(typeof(object).Assembly.Location),
            MetadataReference.CreateFromFile(typeof(Console).Assembly.Location),
            MetadataReference.CreateFromFile(typeof(VivariumContractAttribute).Assembly.Location),
            MetadataReference.CreateFromFile(typeof(Dictionary<,>).Assembly.Location),
            MetadataReference.CreateFromFile(Path.Combine(Path.GetDirectoryName(typeof(object).Assembly.Location)!, "System.Runtime.dll")),
        };
        var compilation = CSharpCompilation.Create(
            "DiagTest",
            [tree],
            refs,
            new CSharpCompilationOptions(OutputKind.DynamicallyLinkedLibrary, nullableContextOptions: NullableContextOptions.Enable));
        var driver = CSharpGeneratorDriver.Create(new VivariumSourceGenerator()).WithUpdatedParseOptions(parseOpts);
        driver = (CSharpGeneratorDriver)driver.RunGeneratorsAndUpdateCompilation(compilation, out _, out var diags);
        if (!diags.Any(d => d.Id == expectedId))
        {
            string found = string.Join(", ", diags.Select(d => $"{d.Id}: {d.GetMessage()}"));
            throw new InvalidOperationException($"Expected diagnostic {expectedId}, found: [{found}]");
        }
    }

    /// <summary>Verifies editing an unrelated syntax tree hits the Roslyn incremental generator cache.</summary>
    private static void RunIncrementalCacheHitTest()
    {
        var parseOpts = CSharpParseOptions.Default.WithLanguageVersion(LanguageVersion.CSharp12);
        var contractTree = CSharpSyntaxTree.ParseText("""
            using Vivarium;
            [VivariumContract("cache_pkg")]
            public partial class CachedContract
            {
                [VivariumQuery("sys.ping")]
                public string Ping() => "ok";
            }
            """, parseOpts, path: "CachedContract.cs");
        var otherTreeV1 = CSharpSyntaxTree.ParseText("public static class Unrelated { public static int X => 1; }", parseOpts, path: "Unrelated.cs");
        var refs = new List<MetadataReference>
        {
            MetadataReference.CreateFromFile(typeof(object).Assembly.Location),
            MetadataReference.CreateFromFile(typeof(Console).Assembly.Location),
            MetadataReference.CreateFromFile(typeof(VivariumContractAttribute).Assembly.Location),
            MetadataReference.CreateFromFile(typeof(Dictionary<,>).Assembly.Location),
            MetadataReference.CreateFromFile(Path.Combine(Path.GetDirectoryName(typeof(object).Assembly.Location)!, "System.Runtime.dll")),
        };
        var comp1 = CSharpCompilation.Create(
            "CacheTest",
            [contractTree, otherTreeV1],
            refs,
            new CSharpCompilationOptions(OutputKind.DynamicallyLinkedLibrary, nullableContextOptions: NullableContextOptions.Enable));

        var driverOpts = new GeneratorDriverOptions(IncrementalGeneratorOutputKind.None, trackIncrementalGeneratorSteps: true);
        GeneratorDriver driver = CSharpGeneratorDriver.Create(
            [new VivariumSourceGenerator().AsSourceGenerator()],
            parseOptions: parseOpts,
            driverOptions: driverOpts);
        driver = driver.RunGenerators(comp1);

        // Modify only the unrelated syntax tree and rerun the same generator driver.
        var otherTreeV2 = CSharpSyntaxTree.ParseText("public static class Unrelated { public static int X => 2; }", parseOpts, path: "Unrelated.cs");
        var comp2 = comp1.ReplaceSyntaxTree(otherTreeV1, otherTreeV2);
        driver = driver.RunGenerators(comp2);

        var result = driver.GetRunResult().Results.Single();
        var reasons = result.TrackedOutputSteps
            .SelectMany(kv => kv.Value)
            .SelectMany(step => step.Outputs)
            .Select(o => o.Reason)
            .ToList();
        if (reasons.Count == 0 || reasons.Any(r => r != IncrementalStepRunReason.Cached && r != IncrementalStepRunReason.Unchanged))
        {
            throw new InvalidOperationException($"Expected Cached/Unchanged output step on unrelated edit, got: [{string.Join(", ", reasons)}]");
        }
    }
#endif

    /// <summary>Exports the Python SDK via <c>ExportPythonSdk</c> and exercises the live source-generated host.</summary>
    private static async Task RunLivePythonRoundTripAsync()
    {
        string tempDir = Path.Combine(Path.GetTempPath(), $"vivarium_cs_gen_{Environment.ProcessId}");
        if (Directory.Exists(tempDir))
        {
            Directory.Delete(tempDir, recursive: true);
        }
        Directory.CreateDirectory(tempDir);
        try
        {
            // Verify Rust-core Python SDK export produces a complete package from generated SchemaJson.
            StudioContractHandler.ExportPythonSdk(tempDir);
            string scriptPath = Path.Combine(tempDir, "guest_test.py");
            File.WriteAllText(scriptPath, """
                import math
                import cs_studio as cf
                from cs_studio import ShapeKind

                with cf.connect() as app:
                    item = app.canvas.add_item(name="hero", tag=b"\x00\xff\x7f", meta={"score": 42})
                    assert item.id == 1
                    assert item.kind == ShapeKind.Circle
                    assert item.tag == b"\x00\xff\x7f"
                    assert item.meta["score"] == 42

                    echoed = app.ops.echo_bytes(data=b"\xde\xad\xbe\xef")
                    assert echoed == b"\xde\xad\xbe\xef"

                    items = app.canvas.list_items(filter_kind=ShapeKind.Circle)
                    assert len(items) == 1

                    # Typed union error raised by C# Fault(...) must map to structured error detail.
                    caught = False
                    try:
                        app.canvas.get_item(id=999)
                    except cf.StudioErrorError as err:
                        caught = isinstance(err.detail, cf.StudioErrorItemNotFound) and err.detail.id == 999
                    assert caught, "expected StudioErrorItemNotFound domain error"

                    # Broadcast event emitted by PublishCanvasItemAdded must arrive on poll_event.
                    ev = app.poll_event(timeout=1.0)
                    assert ev is not None, "missing canvas.item_added event"
                    assert ev[0] == cf.Events.CANVAS_ITEM_ADDED
                    assert ev[1]["id"] == 1 and ev[1]["name"] == "hero", ev

                    # Zero-copy shared-memory tensor written by C# host must be readable via memoryview and NumPy.
                    tref = app.tensor.create_ramp(count=4)
                    with app.open_tensor(tref) as t:
                        vals = list(t.as_memoryview())
                        assert all(math.isclose(a, b, rel_tol=1e-6) for a, b in zip(vals, [1.5, 2.5, 3.5, 4.5])), vals
                        try:
                            import numpy as np
                        except ImportError:
                            pass
                        else:
                            arr = np.from_dlpack(t)
                            assert np.allclose(arr, np.array([1.5, 2.5, 3.5, 4.5], dtype=np.float32)), arr

                    app.canvas.clear()
                    assert app.canvas.list_items() == []
                print("CS_GENERATOR_E2E_OK")
                """);

            var handler = new StudioContractHandler();
            using var host = handler.CreateHost();
            host.Start();

            var lines = new List<string>();
            var res = await host.RunScriptAsync(new VivariumScriptOptions
            {
                ScriptPath = scriptPath,
                PythonExecutable = Environment.GetEnvironmentVariable("VIVARIUM_TEST_PYTHON"),
                SdkDirectory = tempDir,
                TimeoutMs = 30_000,
                OnOutput = line =>
                {
                    lock (lines)
                    {
                        lines.Add($"{(line.IsStderr ? "ERR" : "OUT")}: {line.Line}");
                    }
                },
            });

            if (res.ExitCode != 0 || !lines.Any(l => l.Contains("CS_GENERATOR_E2E_OK")))
            {
                throw new InvalidOperationException(
                    $"Python E2E failed (exit={res.ExitCode}, timedOut={res.TimedOut}):\n{string.Join('\n', lines)}");
            }

            // Verify a throwing OnOutput callback never kills PumpLoop or blocks script completion.
            string throwScript = Path.Combine(tempDir, "throw_output.py");
            File.WriteAllText(throwScript, "print('TRIGGER_THROW', flush=True)\nprint('AFTER_THROW', flush=True)\n");
            bool threwOnce = false;
            var res2 = await host.RunScriptAsync(new VivariumScriptOptions
            {
                ScriptPath = throwScript,
                PythonExecutable = Environment.GetEnvironmentVariable("VIVARIUM_TEST_PYTHON"),
                SdkDirectory = tempDir,
                TimeoutMs = 15_000,
                OnOutput = _ =>
                {
                    if (!threwOnce)
                    {
                        threwOnce = true;
                        throw new InvalidOperationException("simulated OnOutput fault");
                    }
                },
            });
            if (res2.ExitCode != 0 || !threwOnce)
            {
                throw new InvalidOperationException($"Expected clean exit after throwing OnOutput, got exit={res2.ExitCode}, threw={threwOnce}");
            }
        }
        finally
        {
            if (Directory.Exists(tempDir))
            {
                Directory.Delete(tempDir, recursive: true);
            }
        }
    }
}
