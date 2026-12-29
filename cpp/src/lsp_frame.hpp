#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace vivarium::internal
{

    inline constexpr std::size_t default_max_frame_bytes = std::size_t{64} * 1024u * 1024u;
    inline constexpr std::size_t max_header_line_bytes = 4096u;
    inline constexpr std::size_t max_header_block_bytes = 16384u;
    inline constexpr std::size_t default_frame_buffer_size = 16384u;

    /// Abstract duplex byte stream shared by Windows Named Pipes, Unix sockets, stdio, and tests.
    class IByteStream
    {
    public:
        virtual ~IByteStream() = default;

        /// Reads up to max_bytes into buf. Returns 0 on clean EOF or shutdown.
        virtual std::size_t read_some(std::uint8_t* buf, std::size_t max_bytes) = 0;

        /// Writes all len bytes to the stream. Throws on I/O failure or broken pipe.
        virtual void write_all(const std::uint8_t* buf, std::size_t len) = 0;

        /// Closes the underlying stream handle to unblock any pending read/write.
        virtual void close() noexcept = 0;
    };

    /// Thrown on malformed LSP headers or out-of-bounds Content-Length (mapped to -32600).
    class LspProtocolException final : public std::runtime_error
    {
    public:
        explicit LspProtocolException(const std::string& message) : std::runtime_error(message) {}
    };

    /// Thrown on unexpected EOF mid-header or mid-payload.
    class LspEofException final : public std::runtime_error
    {
    public:
        explicit LspEofException(const std::string& message) : std::runtime_error(message) {}
    };

    /// Buffered per-session reader for Content-Length framed UTF-8 JSON messages.
    class LspFrameReader
    {
    public:
        explicit LspFrameReader(std::size_t initial_buffer_size = default_frame_buffer_size);

        /// Reads the next frame body, or returns std::nullopt on clean EOF before any header byte.
        std::optional<std::string> read_frame(
            IByteStream& stream, std::size_t max_frame_bytes = default_max_frame_bytes
        );

    private:
        struct LineMatch
        {
            std::size_t start = 0;
            std::size_t len = 0;
            std::size_t consume = 0;
        };

        [[nodiscard]] LineMatch find_line() const noexcept;
        bool fill(IByteStream& stream);

        std::vector<std::uint8_t> buffer_;
        std::size_t start_ = 0;
        std::size_t end_ = 0;
    };

    /// Writes a Content-Length framed UTF-8 JSON payload to stream.
    void write_lsp_frame(IByteStream& stream, std::string_view utf8_json);

    /// Parses a single ASCII header line for a Content-Length value.
    /// Returns true if the line was a Content-Length header; throws LspProtocolException if malformed.
    bool try_parse_content_length_header(std::string_view line, std::size_t& out_length);

}  // namespace vivarium::internal
