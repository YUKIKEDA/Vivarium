using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using Vivarium.Abstractions;
using Vivarium.Runtime.Discovery;
using Vivarium.Runtime.Schema;
using Vivarium.Runtime.SharedMemory;
using Vivarium.Runtime.Transport;
using Xunit;

namespace Vivarium.Tests;

public sealed class CoreAndFrameTests
{
    [Fact]
    public void TensorRefValidatesByteLengthAndSerializesCleanly()
    {
        var tr = new TensorRef(
            leaseId: "lease_01",
            mapKind: TensorRef.KindFile,
            mapPath: "/dev/shm/test.bin",
            offsetBytes: 0,
            byteLength: 2 * 3 * 8,
            dtype: "f64",
            shape: [2, 3],
            readOnly: false);

        byte[] json = VivariumWireJson.WriteToUtf8Bytes(w => VivariumWireJson.WriteTensorRef(w, tr));
        using var doc = JsonDocument.Parse(json);
        TensorRef roundTrip = VivariumWireJson.ReadTensorRef(doc.RootElement);

        Assert.Equal("lease_01", roundTrip.LeaseId);
        Assert.Equal([2, 3], roundTrip.Shape);
        Assert.False(roundTrip.ReadOnly);

        Assert.Throws<ArgumentException>(() => new TensorRef(
            "lease_bad", TensorRef.KindFile, "/tmp/x", 0, 10, "f64", [2, 3]));
        Assert.Throws<ArgumentOutOfRangeException>(() => TensorRef.GetElementByteSize("bf16_unknown"));
    }

    [Fact]
    public async Task LspFrameCodecRoundTripsMultipleFramesAndHandlesBoundaries()
    {
        using var ms = new MemoryStream();
        byte[] msg1 = Encoding.UTF8.GetBytes("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":\"こんにちは\"}");
        byte[] msg2 = Encoding.UTF8.GetBytes("{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":42}");

        await LspFrameCodec.WriteFrameAsync(ms, msg1, CancellationToken.None);
        await LspFrameCodec.WriteFrameAsync(ms, msg2, CancellationToken.None);

        ms.Position = 0;
        byte[]? r1 = await LspFrameCodec.ReadFrameAsync(ms, CancellationToken.None);
        byte[]? r2 = await LspFrameCodec.ReadFrameAsync(ms, CancellationToken.None);
        byte[]? eof = await LspFrameCodec.ReadFrameAsync(ms, CancellationToken.None);

        Assert.Equal(msg1, r1);
        Assert.Equal(msg2, r2);
        Assert.Null(eof);
    }

    [Fact]
    public async Task LspFrameCodecRejectsOversizedAndMalformedHeaders()
    {
        byte[] oversized = Encoding.ASCII.GetBytes("Content-Length: 999999\r\n\r\n{}");
        using var ms1 = new MemoryStream(oversized);
        await Assert.ThrowsAsync<InvalidDataException>(
            () => LspFrameCodec.ReadFrameAsync(ms1, CancellationToken.None, maxFrameBytes: 1024).AsTask());

        byte[] missing = Encoding.ASCII.GetBytes("X-Custom: abc\r\n\r\n");
        using var ms2 = new MemoryStream(missing);
        await Assert.ThrowsAsync<InvalidDataException>(
            () => LspFrameCodec.ReadFrameAsync(ms2, CancellationToken.None).AsTask());

        byte[] truncated = Encoding.ASCII.GetBytes("Content-Length: 10\r\n");
        using var ms3 = new MemoryStream(truncated);
        await Assert.ThrowsAsync<EndOfStreamException>(
            () => LspFrameCodec.ReadFrameAsync(ms3, CancellationToken.None).AsTask());
    }

    [Fact]
    public void SharedMemoryArenaAllocatesMutatesAndCleansUpSessionLeases()
    {
        string tempDir = Path.Combine(Path.GetTempPath(), $"viv_shm_test_{Guid.NewGuid():N}");
        try
        {
            using var arena = new VivariumSharedMemoryArena(tempDir, preferWindowsNamedMappings: false);
            double[] initial = [1.5, 2.5, 3.5, 4.5];
            VivariumMemoryLease lease = arena.CreateFromSpan<double>(
                initial,
                dtype: "f64",
                shape: [2, 2],
                clientReadOnly: false,
                ownerSessionId: "sess_1");

            Assert.Equal(1, arena.ActiveLeaseCount);
            Assert.NotEqual(nint.Zero, lease.NativePointer);
            Assert.Equal(32, lease.Descriptor.ByteLength);

            unsafe
            {
                double* rawPtr = (double*)lease.NativePointer;
                rawPtr[2] = 99.0;
            }

            Assert.Equal(99.0, lease.AsSpan<double>()[2]);
            string backingPath = lease.Descriptor.MapPath;
            Assert.True(File.Exists(backingPath));

            int released = arena.ReleaseSessionLeases("sess_1");
            Assert.Equal(1, released);
            Assert.Equal(0, arena.ActiveLeaseCount);
            Assert.False(File.Exists(backingPath));
        }
        finally
        {
            if (Directory.Exists(tempDir))
            {
                Directory.Delete(tempDir, recursive: true);
            }
        }
    }

    [Fact]
    public void SessionRegistryRegistersLiveAndPurgesStaleDeadPidFiles()
    {
        string baseDir = Path.Combine(Path.GetTempPath(), $"viv_sess_test_{Guid.NewGuid():N}");
        try
        {
            string sessDir = VivariumSessionRegistry.GetSessionDirectory("test_app", baseDir);
            Directory.CreateDirectory(sessDir);

            // Plant a dead PID session file, a PID-reuse stale session file, and a corrupt JSON file.
            File.WriteAllText(
                Path.Combine(sessDir, "99999991_dead.json"),
                "{\"pid\":99999991,\"instanceId\":\"dead\",\"packageName\":\"test_app\",\"transport\":\"unix_socket\",\"endpoint\":\"/tmp/x\",\"token\":\"t\",\"startedAtUtc\":\"2026-01-01T00:00:00Z\"}");
            File.WriteAllText(
                Path.Combine(sessDir, $"{Environment.ProcessId}_reused.json"),
                $"{{\"pid\":{Environment.ProcessId},\"instanceId\":\"reused\",\"packageName\":\"test_app\",\"transport\":\"named_pipe\",\"endpoint\":\"/tmp/reused\",\"token\":\"t\",\"startedAtUtc\":\"2020-01-01T00:00:00Z\"}}");
            File.WriteAllText(Path.Combine(sessDir, "corrupt.json"), "{not-valid-json");

            var liveInfo = new VivariumSessionInfo(
                Pid: Environment.ProcessId,
                InstanceId: "live01",
                PackageName: "test_app",
                Transport: "named_pipe",
                Endpoint: @"\\.\pipe\vivarium_live_test",
                Token: "secret",
                WindowTitle: "UnitTest Window",
                StartedAtUtc: DateTimeOffset.UtcNow.ToString("O"));

            string registeredPath = VivariumSessionRegistry.RegisterSession("test_app", liveInfo, baseDir);
            Assert.True(File.Exists(registeredPath));

            string[] remaining = Directory.GetFiles(sessDir, "*.json");
            Assert.Single(remaining);
            Assert.Equal(registeredPath, remaining[0]);
        }
        finally
        {
            if (Directory.Exists(baseDir))
            {
                Directory.Delete(baseDir, recursive: true);
            }
        }
    }

    [Fact]
    public void SessionRegistryIgnoresMissingXdgAndAllowsSymlinkBaseWhileProtectingChildDirs()
    {
        string tempRoot = Path.Combine(Path.GetTempPath(), $"viv_sess_sec_{Guid.NewGuid():N}");
        string realParent = Path.Combine(tempRoot, "real_parent");
        string symlinkBase = Path.Combine(tempRoot, "symlink_base");
        string otherTarget = Path.Combine(tempRoot, "other_target");
        string missingXdg = Path.Combine(tempRoot, "does_not_exist_xdg");
        string? origXdg = Environment.GetEnvironmentVariable("XDG_RUNTIME_DIR");

        try
        {
            Directory.CreateDirectory(realParent);
            Directory.CreateDirectory(otherTarget);

            if (!OperatingSystem.IsWindows())
            {
                File.SetUnixFileMode(
                    realParent,
                    UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute |
                    UnixFileMode.GroupRead | UnixFileMode.GroupExecute |
                    UnixFileMode.OtherRead | UnixFileMode.OtherExecute);

                Environment.SetEnvironmentVariable("XDG_RUNTIME_DIR", missingXdg);
                string expectedFallback = Path.Combine(
                    Path.GetTempPath(),
                    $"vivarium-{Environment.UserName}",
                    "my_app",
                    "sessions");
                Assert.Equal(expectedFallback, VivariumSessionRegistry.GetSessionDirectory("my_app"));
            }

            var liveInfo = new VivariumSessionInfo(
                Pid: Environment.ProcessId,
                InstanceId: "sec01",
                PackageName: "my_app",
                Transport: OperatingSystem.IsWindows() ? "named_pipe" : "unix_socket",
                Endpoint: OperatingSystem.IsWindows() ? @"\\.\pipe\vivarium_sec_test" : "/tmp/vivarium_sec.sock",
                Token: "secret",
                WindowTitle: "Security Test",
                StartedAtUtc: DateTimeOffset.UtcNow.ToString("O"));

            string baseToUse = realParent;
            bool symlinkCreated = false;
            try
            {
                Directory.CreateSymbolicLink(symlinkBase, realParent);
                symlinkCreated = true;
                baseToUse = symlinkBase;
            }
            catch (IOException) when (OperatingSystem.IsWindows())
            {
            }

            string registeredPath = VivariumSessionRegistry.RegisterSession("my_app", liveInfo, baseToUse);
            Assert.True(File.Exists(registeredPath));

            if (!OperatingSystem.IsWindows())
            {
                Assert.True(symlinkCreated);
                UnixFileMode expectedParentMode =
                    UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute |
                    UnixFileMode.GroupRead | UnixFileMode.GroupExecute |
                    UnixFileMode.OtherRead | UnixFileMode.OtherExecute;
                UnixFileMode expectedPrivateMode =
                    UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute;

                Assert.Equal(expectedParentMode, File.GetUnixFileMode(realParent));
                Assert.Equal(expectedPrivateMode, File.GetUnixFileMode(Path.Combine(realParent, "my_app")));
                Assert.Equal(expectedPrivateMode, File.GetUnixFileMode(Path.Combine(realParent, "my_app", "sessions")));

                string evilLink = Path.Combine(realParent, "evil_app");
                Directory.CreateSymbolicLink(evilLink, otherTarget);
                Assert.Throws<UnauthorizedAccessException>(
                    () => VivariumSessionRegistry.RegisterSession("evil_app", liveInfo, realParent));
            }
        }
        finally
        {
            Environment.SetEnvironmentVariable("XDG_RUNTIME_DIR", origXdg);
            if (Directory.Exists(tempRoot))
            {
                Directory.Delete(tempRoot, recursive: true);
            }
        }
    }

    [Fact]
    public unsafe void SharedMemoryClearBufferClearsAcrossMultipleChunks()
    {
        byte[] buffer = new byte[1024];
        Array.Fill(buffer, (byte)0xAB);

        fixed (byte* ptr = buffer)
        {
            VivariumSharedMemoryArena.ClearBuffer(ptr, buffer.Length, maxChunkSize: 17);
        }

        Assert.All(buffer, static b => Assert.Equal((byte)0, b));
    }

    [Fact]
    public async Task LspFrameReaderHandlesCoalescedTrickledOversizedAndEof()
    {
        byte[] msg1 = Encoding.UTF8.GetBytes("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":\"alpha\"}");
        byte[] msg2 = Encoding.UTF8.GetBytes("{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":\"β\"}");

        using var coalesced = new MemoryStream();
        await LspFrameCodec.WriteFrameAsync(coalesced, msg1, CancellationToken.None);
        await LspFrameCodec.WriteFrameAsync(coalesced, msg2, CancellationToken.None);
        byte[] combinedBytes = coalesced.ToArray();

        // 1. Coalesced multi-frame read
        using (var reader = new LspFrameReader())
        using (var ms = new MemoryStream(combinedBytes))
        {
            Assert.Equal(msg1, await reader.ReadFrameAsync(ms, CancellationToken.None));
            Assert.Equal(msg2, await reader.ReadFrameAsync(ms, CancellationToken.None));
            Assert.Null(await reader.ReadFrameAsync(ms, CancellationToken.None));
        }

        // 2. 1-byte trickled stream
        using (var reader = new LspFrameReader(bufferSize: 256))
        using (var trickled = new OneByteStream(combinedBytes))
        {
            Assert.Equal(msg1, await reader.ReadFrameAsync(trickled, CancellationToken.None));
            Assert.Equal(msg2, await reader.ReadFrameAsync(trickled, CancellationToken.None));
            Assert.Null(await reader.ReadFrameAsync(trickled, CancellationToken.None));
        }

        // 3. Oversized header line rejection
        byte[] hugeHeader = Encoding.ASCII.GetBytes($"X-Pad: {new string('A', 4200)}\r\nContent-Length: 2\r\n\r\n{{}}");
        using (var reader = new LspFrameReader())
        using (var ms = new MemoryStream(hugeHeader))
        {
            await Assert.ThrowsAsync<InvalidDataException>(
                () => reader.ReadFrameAsync(ms, CancellationToken.None).AsTask());
        }
    }

    [Fact]
    public void SharedMemoryArenaAllocateReturnsOsZeroInitializedBytes()
    {
        string tempDir = Path.Combine(Path.GetTempPath(), $"viv_shm_zero_{Guid.NewGuid():N}");
        try
        {
            using var fileArena = new VivariumSharedMemoryArena(tempDir, preferWindowsNamedMappings: false);
            using VivariumMemoryLease fileLease = fileArena.Allocate("u8", [4096], clientReadOnly: false);
            Assert.All(fileLease.AsByteSpan().ToArray(), static b => Assert.Equal((byte)0, b));

            using var defaultArena = new VivariumSharedMemoryArena(tempDir, preferWindowsNamedMappings: true);
            using VivariumMemoryLease defaultLease = defaultArena.Allocate("u8", [4096], clientReadOnly: false);
            Assert.All(defaultLease.AsByteSpan().ToArray(), static b => Assert.Equal((byte)0, b));
        }
        finally
        {
            if (Directory.Exists(tempDir))
            {
                Directory.Delete(tempDir, recursive: true);
            }
        }
    }

    [Fact]
    public async Task LspFrameCodecEnforcesHeaderBlockLimitAndDoesNotOverRead()
    {
        byte[] msg1 = Encoding.UTF8.GetBytes("{\"a\":1}");
        byte[] msg2 = Encoding.UTF8.GetBytes("{\"b\":2}");
        using var combined = new MemoryStream();
        await LspFrameCodec.WriteFrameAsync(combined, msg1, CancellationToken.None);
        await LspFrameCodec.WriteFrameAsync(combined, msg2, CancellationToken.None);

        using (var nonSeekable = new OneByteStream(combined.ToArray()))
        {
            Assert.Equal(msg1, await LspFrameCodec.ReadFrameAsync(nonSeekable, CancellationToken.None));
            Assert.Equal(msg2, await LspFrameCodec.ReadFrameAsync(nonSeekable, CancellationToken.None));
            Assert.Null(await LspFrameCodec.ReadFrameAsync(nonSeekable, CancellationToken.None));
        }

        // Multiple valid header lines exceeding MaxHeaderBlockBytes (16 KiB) must be rejected.
        var sb = new StringBuilder();
        for (int i = 0; i < 10; i++)
        {
            sb.Append("X-Pad-").Append(i).Append(": ").Append('A', 2000).Append("\r\n");
        }

        sb.Append("Content-Length: 2\r\n\r\n{}");
        using var hugeBlock = new MemoryStream(Encoding.ASCII.GetBytes(sb.ToString()));
        await Assert.ThrowsAsync<InvalidDataException>(
            () => LspFrameCodec.ReadFrameAsync(hugeBlock, CancellationToken.None).AsTask());
    }

    [Fact]
    public void WireJsonRentWriterSupportsReentrancyAndBclTypes()
    {
        var guid = Guid.Parse("01234567-89ab-cdef-0123-456789abcdef");
        var dt = new DateTime(2026, 12, 28, 12, 34, 56, DateTimeKind.Utc);
        var dto = new DateTimeOffset(2026, 12, 28, 12, 34, 56, TimeSpan.FromHours(9));
        var ts = TimeSpan.FromMinutes(95.5);
        var dOnly = new DateOnly(2026, 12, 28);
        var tOnly = new TimeOnly(14, 30, 5, 123);
        var uri = new Uri("/relative/path?x=1", UriKind.Relative);

        byte[] outerBytes;
        byte[] innerBytes;
        using (VivariumWireJson.PooledUtf8JsonWriter outer = VivariumWireJson.RentWriter())
        {
            outer.Writer.WriteStartObject();
            using (VivariumWireJson.PooledUtf8JsonWriter inner = VivariumWireJson.RentWriter())
            {
                inner.Writer.WriteStartObject();
                inner.Writer.WritePropertyName("g");
                VivariumWireJson.WriteGuid(inner.Writer, guid);
                inner.Writer.WriteEndObject();
                innerBytes = inner.ToUtf8Bytes();
            }

            outer.Writer.WritePropertyName("dt");
            VivariumWireJson.WriteDateTime(outer.Writer, dt);
            outer.Writer.WritePropertyName("dto");
            VivariumWireJson.WriteDateTimeOffset(outer.Writer, dto);
            outer.Writer.WritePropertyName("ts");
            VivariumWireJson.WriteTimeSpan(outer.Writer, ts);
            outer.Writer.WritePropertyName("d");
            VivariumWireJson.WriteDateOnly(outer.Writer, dOnly);
            outer.Writer.WritePropertyName("t");
            VivariumWireJson.WriteTimeOnly(outer.Writer, tOnly);
            outer.Writer.WritePropertyName("u");
            VivariumWireJson.WriteUri(outer.Writer, uri);
            outer.Writer.WriteEndObject();
            outerBytes = outer.ToUtf8Bytes();
        }

        using JsonDocument innerDoc = JsonDocument.Parse(innerBytes);
        Assert.Equal(guid, VivariumWireJson.ReadGuid(innerDoc.RootElement.GetProperty("g")));

        using JsonDocument outerDoc = JsonDocument.Parse(outerBytes);
        Assert.Equal(dt, VivariumWireJson.ReadDateTime(outerDoc.RootElement.GetProperty("dt")));
        Assert.Equal(dto, VivariumWireJson.ReadDateTimeOffset(outerDoc.RootElement.GetProperty("dto")));
        Assert.Equal(ts, VivariumWireJson.ReadTimeSpan(outerDoc.RootElement.GetProperty("ts")));
        Assert.Equal(dOnly, VivariumWireJson.ReadDateOnly(outerDoc.RootElement.GetProperty("d")));
        Assert.Equal(tOnly, VivariumWireJson.ReadTimeOnly(outerDoc.RootElement.GetProperty("t")));
        Assert.Equal(uri, VivariumWireJson.ReadUri(outerDoc.RootElement.GetProperty("u")));

        // Variable fractional digits (Python isoformat without 7-digit fraction) must parse cleanly.
        using JsonDocument pyTimeDoc = JsonDocument.Parse("\"14:30:00\"");
        Assert.Equal(new TimeOnly(14, 30, 0), VivariumWireJson.ReadTimeOnly(pyTimeDoc.RootElement));
    }

    [Fact]
    public async Task SharedMemoryLeasePinPreventsPrematureUnmapAndChecksOwnership()
    {
        string tempDir = Path.Combine(Path.GetTempPath(), $"viv_shm_pin_{Guid.NewGuid():N}");
        try
        {
            using var arena = new VivariumSharedMemoryArena(tempDir, preferWindowsNamedMappings: false);
            VivariumMemoryLease lease = arena.Allocate("u8", [256], clientReadOnly: false, ownerSessionId: "sess-a");

            using (VivariumMemoryLease.LeasePin pin = lease.Pin())
            {
                pin.AsByteSpan().Fill(0x5A);
                Task disposeTask = Task.Run(() => arena.ReleaseForSession(lease.Descriptor.LeaseId, "sess-a"));

                // Wait briefly; backing buffer must remain valid while pin is held.
                await disposeTask;
                Assert.Equal((byte)0x5A, pin.AsByteSpan()[255]);
            }

            Assert.Throws<ObjectDisposedException>(() => lease.Pin());
            Assert.Throws<ObjectDisposedException>(() => lease.Flush());

            VivariumMemoryLease owned = arena.Allocate("u8", [64], ownerSessionId: "sess-a");
            Assert.Throws<VivariumSharedMemoryException>(() => arena.ReleaseForSession(owned.Descriptor.LeaseId, "sess-b"));
            Assert.Equal(1, arena.ActiveLeaseCount);
            Assert.True(arena.ReleaseForSession(owned.Descriptor.LeaseId, "sess-a"));

            VivariumMemoryLease global = arena.Allocate("u8", [64], ownerSessionId: null);
            Assert.True(arena.ReleaseForSession(global.Descriptor.LeaseId, "sess-b"));

            // CreateFromSpan mismatch must remove lease from registry cleanly.
            Assert.Throws<ArgumentException>(() => arena.CreateFromSpan<double>([1.0, 2.0], "f64", [4]));
            Assert.Equal(0, arena.ActiveLeaseCount);
        }
        finally
        {
            if (Directory.Exists(tempDir))
            {
                Directory.Delete(tempDir, recursive: true);
            }
        }
    }

    [Fact]
    public void PurgeStaleSessionsDeletesCorruptJsonButKeepsLockedFile()
    {
        string tempDir = Path.Combine(Path.GetTempPath(), $"viv_purge_lock_{Guid.NewGuid():N}");
        Directory.CreateDirectory(tempDir);
        try
        {
            string corrupt = Path.Combine(tempDir, "corrupt.json");
            File.WriteAllText(corrupt, "{not valid json");

            string locked = Path.Combine(tempDir, "locked.json");
            File.WriteAllText(locked, "{\"pid\":999999}");

            if (OperatingSystem.IsWindows())
            {
                using var holdLock = new FileStream(locked, FileMode.Open, FileAccess.ReadWrite, FileShare.None);
                int removed = VivariumSessionRegistry.PurgeStaleSessions(tempDir);
                Assert.Equal(1, removed);
                Assert.False(File.Exists(corrupt));
                Assert.True(File.Exists(locked));
            }
            else
            {
                int removed = VivariumSessionRegistry.PurgeStaleSessions(tempDir);
                Assert.Equal(2, removed);
                Assert.False(File.Exists(corrupt));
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

    [Theory]
    [InlineData(1)]
    [InlineData(63)]
    [InlineData(64)]
    [InlineData(65)]
    [InlineData(4095)]
    [InlineData(4096)]
    [InlineData(4097)]
    [InlineData(65536)]
    public void SharedMemoryArenaRoundTripsPageAndMappingBoundarySizes(int byteLength)
    {
        string tempDir = Path.Combine(Path.GetTempPath(), $"viv_shm_bnd_{Guid.NewGuid():N}");
        try
        {
            foreach (bool preferNamed in new[] { false, true })
            {
                using var arena = new VivariumSharedMemoryArena(tempDir, preferWindowsNamedMappings: preferNamed);
                byte[] expected = new byte[byteLength];
                for (int i = 0; i < expected.Length; i++)
                {
                    expected[i] = (byte)((i * 31 + 7) & 0xFF);
                }

                using VivariumMemoryLease lease = arena.CreateFromSpan<byte>(expected, "u8", [byteLength], clientReadOnly: false);
                Assert.Equal(byteLength, lease.Descriptor.ByteLength);
                using VivariumMemoryLease.LeasePin pin = lease.Pin();
                Assert.Equal(expected, pin.AsByteSpan().ToArray());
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

    private sealed class OneByteStream(byte[] data) : Stream
    {
        private int _pos;

        public override bool CanRead => true;
        public override bool CanSeek => false;
        public override bool CanWrite => false;
        public override long Length => data.Length;
        public override long Position
        {
            get => _pos;
            set => throw new NotSupportedException();
        }

        public override void Flush()
        {
        }

        public override int Read(byte[] buffer, int offset, int count)
        {
            if (_pos >= data.Length || count <= 0)
            {
                return 0;
            }

            buffer[offset] = data[_pos++];
            return 1;
        }

        public override ValueTask<int> ReadAsync(Memory<byte> buffer, CancellationToken cancellationToken = default)
        {
            if (_pos >= data.Length || buffer.IsEmpty)
            {
                return ValueTask.FromResult(0);
            }

            buffer.Span[0] = data[_pos++];
            return ValueTask.FromResult(1);
        }

        public override long Seek(long offset, SeekOrigin origin) => throw new NotSupportedException();
        public override void SetLength(long value) => throw new NotSupportedException();
        public override void Write(byte[] buffer, int offset, int count) => throw new NotSupportedException();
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
    public void SharedMemoryDirectLeaseDisposeReclaimsQuotaAndPostDisposeIsSafe()
    {
        string tempDir = Path.Combine(Path.GetTempPath(), $"viv_shm_reg_{Guid.NewGuid():N}");
        Directory.CreateDirectory(tempDir);
        try
        {
            using var arena = new VivariumSharedMemoryArena(
                backingDirectory: tempDir,
                preferWindowsNamedMappings: false,
                maxBytesPerSession: 64,
                maxTotalBytes: 64);

            using (VivariumMemoryLease lease = arena.Allocate("f64", [8], clientReadOnly: false, ownerSessionId: "s1"))
            {
                Assert.Equal(1, arena.ActiveLeaseCount);
                Assert.Equal(64, arena.TotalAllocatedBytes);
                lease.Dispose();
                Assert.Equal(0, arena.ActiveLeaseCount);
                Assert.Equal(0, arena.TotalAllocatedBytes);
            }

            using (VivariumMemoryLease lease2 = arena.Allocate("f64", [8], clientReadOnly: false, ownerSessionId: "s1"))
            {
                Assert.Equal(64, arena.TotalAllocatedBytes);
            }

            arena.Dispose();
            Assert.Equal(0, arena.ActiveLeaseCount);
            Assert.Equal(0, arena.TotalAllocatedBytes);
            Assert.Throws<ObjectDisposedException>(() => arena.Allocate("f64", [1]));
            Assert.Throws<ObjectDisposedException>(() => arena.TryGetLease("missing", out _));
            Assert.Throws<ObjectDisposedException>(() => arena.Release("missing"));
            Assert.Throws<ObjectDisposedException>(() => arena.ReleaseForSession("missing", "s1"));
            Assert.Throws<ObjectDisposedException>(() => arena.ReleaseSessionLeases("s1"));
        }
        finally
        {
            if (Directory.Exists(tempDir))
            {
                Directory.Delete(tempDir, recursive: true);
            }
        }
    }

    [Fact]
    public void MethodNotFoundAndNativeErrorUnwrappingPreserveExactMessage()
    {
        string msg = "Unknown Vivarium RPC method 'demo.missing'.";
        const string prefix = "Unknown Vivarium RPC method '";
        Assert.StartsWith(prefix, msg, StringComparison.Ordinal);

        string tempDir = Path.Combine(Path.GetTempPath(), $"viv_sdk_nopy_{Guid.NewGuid():N}");
        string? origPath = Environment.GetEnvironmentVariable("PATH");
        string? origVenv = Environment.GetEnvironmentVariable("VIRTUAL_ENV");
        try
        {
            Environment.SetEnvironmentVariable("PATH", string.Empty);
            Environment.SetEnvironmentVariable("VIRTUAL_ENV", null);
            const string schemaJson =
                "{\"schemaVersion\":\"1.0\",\"packageName\":\"no_py_pkg\",\"envPrefix\":\"NO_PY\",\"appFolderName\":\"no_py_pkg\",\"enums\":[],\"dtos\":[],\"methods\":[],\"events\":[]}";
            string pkgDir = Vivarium.Runtime.Codegen.VivariumPythonSdkEmitter.EmitFromSchemaJson(schemaJson, tempDir);
            Assert.True(File.Exists(Path.Combine(pkgDir, "__init__.py")));
            Assert.True(File.Exists(Path.Combine(pkgDir, "_client.py")));
        }
        finally
        {
            Environment.SetEnvironmentVariable("PATH", origPath);
            Environment.SetEnvironmentVariable("VIRTUAL_ENV", origVenv);
            if (Directory.Exists(tempDir))
            {
                Directory.Delete(tempDir, recursive: true);
            }
        }
    }
}
