using System.Buffers;
using System.Buffers.Text;
using System.Globalization;
using System.Text;

namespace Vivarium.Runtime.Transport;

/// <summary>
/// Implements LSP-compatible <c>Content-Length</c> framed UTF-8 JSON message transport over arbitrary streams.
/// </summary>
public static class LspFrameCodec
{
    /// <summary>Default maximum frame payload size (64 MiB).</summary>
    public const int DefaultMaxFrameBytes = 64 * 1024 * 1024;

    internal const int MaxHeaderLineBytes = 4096;
    internal const int MaxHeaderBlockBytes = 16384;
    private const int CombinedWriteLimitBytes = 1024 * 1024;

    /// <summary>
    /// Reads a single <c>Content-Length</c> framed UTF-8 payload from <paramref name="stream"/> without reading past the frame boundary.
    /// For multi-frame streaming reads over a single connection, prefer <see cref="LspFrameReader"/> to avoid per-byte read calls.
    /// </summary>
    /// <param name="stream">Input stream.</param>
    /// <param name="ct">Cancellation token.</param>
    /// <param name="maxFrameBytes">Maximum allowed payload byte count to guard against malformed headers.</param>
    /// <returns>The UTF-8 payload bytes, or <see langword="null"/> if EOF occurred cleanly before any header byte.</returns>
    public static async ValueTask<byte[]?> ReadFrameAsync(
        Stream stream,
        CancellationToken ct,
        int maxFrameBytes = DefaultMaxFrameBytes)
    {
        ArgumentNullException.ThrowIfNull(stream);
        ArgumentOutOfRangeException.ThrowIfNegativeOrZero(maxFrameBytes);

        int contentLength = -1;
        bool sawAnyHeader = false;
        int totalHeaderBytes = 0;
        byte[] lineBuf = ArrayPool<byte>.Shared.Rent(MaxHeaderLineBytes + 1);

        try
        {
            while (true)
            {
                (int lineLen, int bytesRead) = await ReadAsciiHeaderLineAsync(
                    stream,
                    lineBuf,
                    MaxHeaderBlockBytes - totalHeaderBytes,
                    ct).ConfigureAwait(false);
                if (lineLen < 0)
                {
                    if (!sawAnyHeader)
                    {
                        return null;
                    }

                    throw new EndOfStreamException("Unexpected EOF while reading frame headers.");
                }

                sawAnyHeader = true;
                totalHeaderBytes += bytesRead;
                if (lineLen == 0)
                {
                    break;
                }

                if (TryParseContentLengthHeader(lineBuf.AsSpan(0, lineLen), out int parsedLength))
                {
                    contentLength = parsedLength;
                }
            }
        }
        finally
        {
            ArrayPool<byte>.Shared.Return(lineBuf);
        }

        if (contentLength < 0 || contentLength > maxFrameBytes)
        {
            throw new InvalidDataException(
                $"Invalid or out-of-bounds Content-Length ({contentLength}; max {maxFrameBytes}).");
        }

        byte[] payload = new byte[contentLength];
        if (contentLength > 0)
        {
            await stream.ReadExactlyAsync(payload, ct).ConfigureAwait(false);
        }

        return payload;
    }

    /// <summary>
    /// Writes a <c>Content-Length</c> framed UTF-8 JSON payload to <paramref name="stream"/>.
    /// </summary>
    /// <param name="stream">Output stream.</param>
    /// <param name="utf8Json">UTF-8 JSON body bytes.</param>
    /// <param name="ct">Cancellation token.</param>
    public static async ValueTask WriteFrameAsync(
        Stream stream,
        ReadOnlyMemory<byte> utf8Json,
        CancellationToken ct)
    {
        ArgumentNullException.ThrowIfNull(stream);

        if (utf8Json.Length <= CombinedWriteLimitBytes)
        {
            int maxTotal = 64 + utf8Json.Length;
            byte[] rented = ArrayPool<byte>.Shared.Rent(maxTotal);
            try
            {
                int headerLen = FormatHeader(rented, utf8Json.Length);
                if (!utf8Json.IsEmpty)
                {
                    utf8Json.Span.CopyTo(rented.AsSpan(headerLen));
                }

                await stream.WriteAsync(rented.AsMemory(0, headerLen + utf8Json.Length), ct).ConfigureAwait(false);
            }
            finally
            {
                ArrayPool<byte>.Shared.Return(rented);
            }
        }
        else
        {
            byte[] headerBuf = ArrayPool<byte>.Shared.Rent(64);
            try
            {
                int headerLen = FormatHeader(headerBuf, utf8Json.Length);
                await stream.WriteAsync(headerBuf.AsMemory(0, headerLen), ct).ConfigureAwait(false);
            }
            finally
            {
                ArrayPool<byte>.Shared.Return(headerBuf);
            }

            if (!utf8Json.IsEmpty)
            {
                await stream.WriteAsync(utf8Json, ct).ConfigureAwait(false);
            }
        }

        await stream.FlushAsync(ct).ConfigureAwait(false);
    }

    private static int FormatHeader(Span<byte> dest, int bodyLength)
    {
        ReadOnlySpan<byte> prefix = "Content-Length: "u8;
        ReadOnlySpan<byte> suffix = "\r\n\r\n"u8;
        prefix.CopyTo(dest);
        if (!Utf8Formatter.TryFormat(bodyLength, dest[prefix.Length..], out int digits))
        {
            throw new InvalidOperationException("Failed to format Content-Length header.");
        }

        suffix.CopyTo(dest[(prefix.Length + digits)..]);
        return prefix.Length + digits + suffix.Length;
    }

    internal static bool TryParseContentLengthHeader(ReadOnlySpan<byte> line, out int contentLength)
    {
        ReadOnlySpan<byte> prefix = "Content-Length:"u8;
        if (line.Length < prefix.Length)
        {
            contentLength = -1;
            return false;
        }

        for (int i = 0; i < prefix.Length; i++)
        {
            byte b = line[i];
            byte p = prefix[i];
            if (b != p && (byte)(b | 0x20) != (byte)(p | 0x20))
            {
                contentLength = -1;
                return false;
            }
        }

        ReadOnlySpan<byte> numSpan = line[prefix.Length..].Trim((byte)' ');
        if (!Utf8Parser.TryParse(numSpan, out contentLength, out int consumed) ||
            consumed != numSpan.Length ||
            contentLength < 0)
        {
            throw new InvalidDataException($"Invalid Content-Length header value '{Encoding.ASCII.GetString(line)}'.");
        }

        return true;
    }

    private static async ValueTask<(int LineLength, int BytesRead)> ReadAsciiHeaderLineAsync(
        Stream stream,
        byte[] lineBuf,
        int remainingHeaderBlockBytes,
        CancellationToken ct)
    {
        int len = 0;
        int bytesRead = 0;
        while (true)
        {
            int read = await stream.ReadAsync(lineBuf.AsMemory(len, 1), ct).ConfigureAwait(false);
            if (read == 0)
            {
                return len == 0 ? (-1, 0) : throw new EndOfStreamException("Unexpected EOF inside header line.");
            }

            bytesRead++;
            if (bytesRead > remainingHeaderBlockBytes)
            {
                throw new InvalidDataException($"Header block exceeds {MaxHeaderBlockBytes} bytes.");
            }

            byte b = lineBuf[len];
            if (b == (byte)'\n')
            {
                if (len > 0 && lineBuf[len - 1] == (byte)'\r')
                {
                    len--;
                }

                return (len, bytesRead);
            }

            if (len >= MaxHeaderLineBytes)
            {
                throw new InvalidDataException($"Header line exceeds {MaxHeaderLineBytes} bytes.");
            }

            len++;
        }
    }
}

/// <summary>
/// Buffered per-session reader for LSP <c>Content-Length</c> frames avoiding 1-byte read syscalls.
/// </summary>
public sealed class LspFrameReader : IDisposable
{
    /// <summary>Default internal read buffer size in bytes (16 KiB).</summary>
    public const int DefaultBufferSize = 16384;

    private byte[] _buffer;
    private int _start;
    private int _end;
    private bool _disposed;

    /// <summary>
    /// Initializes a new instance of the <see cref="LspFrameReader"/> class.
    /// </summary>
    /// <param name="bufferSize">Initial pooled read buffer size in bytes (minimum 256).</param>
    public LspFrameReader(int bufferSize = DefaultBufferSize)
    {
        _buffer = ArrayPool<byte>.Shared.Rent(Math.Max(bufferSize, 256));
    }

    /// <summary>
    /// Reads the next <c>Content-Length</c> framed UTF-8 payload from <paramref name="stream"/>.
    /// </summary>
    /// <param name="stream">Input stream.</param>
    /// <param name="ct">Cancellation token.</param>
    /// <param name="maxFrameBytes">Maximum allowed payload byte count.</param>
    /// <returns>The UTF-8 payload bytes, or <see langword="null"/> if EOF occurred cleanly before any header byte.</returns>
    public async ValueTask<byte[]?> ReadFrameAsync(
        Stream stream,
        CancellationToken ct,
        int maxFrameBytes = LspFrameCodec.DefaultMaxFrameBytes)
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
        ArgumentNullException.ThrowIfNull(stream);
        ArgumentOutOfRangeException.ThrowIfNegativeOrZero(maxFrameBytes);

        int contentLength = -1;
        bool sawAnyHeader = false;
        int totalHeaderBytes = 0;

        while (true)
        {
            (int lineStart, int lineLen, int consumeLen) = FindLine();
            if (consumeLen == 0)
            {
                bool filled = await FillAsync(stream, ct).ConfigureAwait(false);
                if (!filled)
                {
                    if (!sawAnyHeader && _start == _end)
                    {
                        return null;
                    }

                    throw new EndOfStreamException("Unexpected EOF while reading frame headers.");
                }

                continue;
            }

            sawAnyHeader = true;
            totalHeaderBytes += consumeLen;
            if (lineLen > LspFrameCodec.MaxHeaderLineBytes)
            {
                throw new InvalidDataException($"Header line exceeds {LspFrameCodec.MaxHeaderLineBytes} bytes.");
            }

            if (totalHeaderBytes > LspFrameCodec.MaxHeaderBlockBytes)
            {
                throw new InvalidDataException($"Header block exceeds {LspFrameCodec.MaxHeaderBlockBytes} bytes.");
            }

            _start += consumeLen;

            if (lineLen == 0)
            {
                break;
            }

            if (TryParseHeaderSlice(_buffer, lineStart, lineLen, out int parsedLength))
            {
                contentLength = parsedLength;
            }
        }

        if (contentLength < 0 || contentLength > maxFrameBytes)
        {
            throw new InvalidDataException(
                $"Invalid or out-of-bounds Content-Length ({contentLength}; max {maxFrameBytes}).");
        }

        byte[] payload = new byte[contentLength];
        if (contentLength == 0)
        {
            return payload;
        }

        int available = _end - _start;
        if (available > 0)
        {
            int copyLen = Math.Min(available, contentLength);
            Buffer.BlockCopy(_buffer, _start, payload, 0, copyLen);
            _start += copyLen;
            if (copyLen < contentLength)
            {
                await stream.ReadExactlyAsync(payload.AsMemory(copyLen), ct).ConfigureAwait(false);
            }
        }
        else
        {
            await stream.ReadExactlyAsync(payload, ct).ConfigureAwait(false);
        }

        return payload;
    }

    /// <inheritdoc />
    public void Dispose()
    {
        if (!_disposed)
        {
            _disposed = true;
            ArrayPool<byte>.Shared.Return(_buffer);
            _buffer = [];
        }
    }

    private static bool TryParseHeaderSlice(byte[] buffer, int start, int length, out int contentLength) =>
        LspFrameCodec.TryParseContentLengthHeader(buffer.AsSpan(start, length), out contentLength);

    private (int LineStart, int LineLen, int ConsumeLen) FindLine()
    {
        ReadOnlySpan<byte> span = _buffer.AsSpan(_start, _end - _start);
        int nlIdx = span.IndexOf((byte)'\n');
        if (nlIdx < 0)
        {
            return (0, 0, 0);
        }

        int lineLen = (nlIdx > 0 && span[nlIdx - 1] == (byte)'\r') ? nlIdx - 1 : nlIdx;
        return (_start, lineLen, nlIdx + 1);
    }

    private async ValueTask<bool> FillAsync(Stream stream, CancellationToken ct)
    {
        int available = _end - _start;
        if (available > LspFrameCodec.MaxHeaderLineBytes + 1)
        {
            throw new InvalidDataException($"Header line exceeds {LspFrameCodec.MaxHeaderLineBytes} bytes.");
        }

        if (available == _buffer.Length)
        {
            if (_buffer.Length >= LspFrameCodec.MaxHeaderLineBytes + 16)
            {
                throw new InvalidDataException($"Header line exceeds {LspFrameCodec.MaxHeaderLineBytes} bytes.");
            }

            byte[] grown = ArrayPool<byte>.Shared.Rent(_buffer.Length * 2);
            Buffer.BlockCopy(_buffer, _start, grown, 0, available);
            ArrayPool<byte>.Shared.Return(_buffer);
            _buffer = grown;
            _start = 0;
            _end = available;
        }
        else if (_start > 0)
        {
            if (available > 0)
            {
                Buffer.BlockCopy(_buffer, _start, _buffer, 0, available);
            }

            _start = 0;
            _end = available;
        }

        int read = await stream.ReadAsync(_buffer.AsMemory(_end), ct).ConfigureAwait(false);
        if (read == 0)
        {
            return false;
        }

        _end += read;
        return true;
    }
}
