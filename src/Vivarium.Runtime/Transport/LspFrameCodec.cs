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

    /// <summary>
    /// Reads a single <c>Content-Length</c> framed UTF-8 payload from <paramref name="stream"/>.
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

        while (true)
        {
            string? line = await ReadAsciiHeaderLineAsync(stream, ct).ConfigureAwait(false);
            if (line is null)
            {
                if (!sawAnyHeader)
                {
                    return null;
                }

                throw new EndOfStreamException("Unexpected EOF while reading frame headers.");
            }

            sawAnyHeader = true;
            if (line.Length == 0)
            {
                break;
            }

            if (TryParseContentLengthHeader(line, out int parsedLength))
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
        byte[] header = Encoding.ASCII.GetBytes(
            string.Create(CultureInfo.InvariantCulture, $"Content-Length: {utf8Json.Length}\r\n\r\n"));
        await stream.WriteAsync(header, ct).ConfigureAwait(false);
        if (!utf8Json.IsEmpty)
        {
            await stream.WriteAsync(utf8Json, ct).ConfigureAwait(false);
        }

        await stream.FlushAsync(ct).ConfigureAwait(false);
    }

    private static bool TryParseContentLengthHeader(string line, out int contentLength)
    {
        const string prefix = "Content-Length:";
        if (!line.StartsWith(prefix, StringComparison.OrdinalIgnoreCase))
        {
            contentLength = -1;
            return false;
        }

        ReadOnlySpan<char> numSpan = line.AsSpan(prefix.Length).Trim();
        if (!int.TryParse(numSpan, NumberStyles.None, CultureInfo.InvariantCulture, out contentLength))
        {
            throw new InvalidDataException($"Invalid Content-Length header value '{line}'.");
        }

        return true;
    }

    private static async ValueTask<string?> ReadAsciiHeaderLineAsync(Stream stream, CancellationToken ct)
    {
        var sb = new StringBuilder(64);
        byte[] oneByte = new byte[1];

        while (true)
        {
            int read = await stream.ReadAsync(oneByte, ct).ConfigureAwait(false);
            if (read == 0)
            {
                return sb.Length == 0 ? null : throw new EndOfStreamException("Unexpected EOF inside header line.");
            }

            char c = (char)oneByte[0];
            if (c == '\n')
            {
                if (sb.Length > 0 && sb[^1] == '\r')
                {
                    sb.Length--;
                }

                return sb.ToString();
            }

            if (sb.Length >= 4096)
            {
                throw new InvalidDataException("Header line exceeds 4096 bytes.");
            }

            sb.Append(c);
        }
    }
}
