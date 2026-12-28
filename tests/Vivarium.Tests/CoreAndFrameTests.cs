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
}
