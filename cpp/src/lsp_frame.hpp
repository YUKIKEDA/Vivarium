/// @file lsp_frame.hpp
/// @brief Content-Length framed UTF-8 JSON reader/writer and abstract duplex byte stream.
/// @details Provides transport-agnostic framing helpers shared by Windows Named Pipes, Unix domain
///          sockets, stdio transports, and unit tests.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

/// @brief Internal transport, framing, security, and platform utility helpers.
namespace vivarium::internal
{

    /// @brief Default maximum accepted LSP frame payload size in bytes (64 MiB).
    inline constexpr std::size_t default_max_frame_bytes = static_cast<std::size_t>(64u) * 1024u * 1024u;
    /// @brief Maximum permitted length of a single ASCII header line in bytes (excluding CRLF).
    inline constexpr std::size_t max_header_line_bytes = 4096u;
    /// @brief Maximum permitted cumulative size of all header lines in a single frame.
    inline constexpr std::size_t max_header_block_bytes = 16384u;
    /// @brief Default initial scratch buffer size allocated by LspFrameReader.
    inline constexpr std::size_t default_frame_buffer_size = 16384u;

    /// @brief Abstract duplex byte stream shared by Windows Named Pipes, Unix sockets, stdio, and tests.
    class IByteStream
    {
    public:
        /// @brief Destroys the byte stream interface.
        virtual ~IByteStream() = default;

        /// @brief Reads up to max_bytes bytes into the caller-supplied buffer.
        /// @param[out] buf Destination buffer receiving read bytes.
        /// @param[in] max_bytes Maximum number of bytes to read into @p buf.
        /// @return Number of bytes actually read, or 0 on clean EOF or shutdown.
        virtual std::size_t read_some(std::uint8_t* buf, std::size_t max_bytes) = 0;

        /// @brief Writes all bytes from the buffer to the underlying stream.
        /// @details Loops until the full buffer is transmitted or throws on I/O error or broken pipe.
        /// @param[in] buf Source buffer containing bytes to write.
        /// @param[in] len Number of bytes to write from @p buf.
        virtual void write_all(const std::uint8_t* buf, std::size_t len) = 0;

        /// @brief Aborts any pending read/write without necessarily closing caller-owned non-abortable transports.
        virtual void abort() noexcept { close(); }

        /// @brief Closes the underlying stream handle to unblock any pending read or write.
        virtual void close() noexcept = 0;
    };

    /// @brief Exception thrown on malformed LSP headers or out-of-bounds Content-Length.
    /// @details Mapped to JSON-RPC error code -32600 by higher protocol layers.
    class LspProtocolException final : public std::runtime_error
    {
    public:
        /// @brief Constructs a protocol exception with a diagnostic message.
        /// @param[in] message Human-readable description of the framing violation.
        explicit LspProtocolException(const std::string& message) : std::runtime_error(message) {}
    };

    /// @brief Exception thrown on unexpected EOF mid-header or mid-payload.
    class LspEofException final : public std::runtime_error
    {
    public:
        /// @brief Constructs an EOF exception with a diagnostic message.
        /// @param[in] message Human-readable description of where EOF occurred.
        explicit LspEofException(const std::string& message) : std::runtime_error(message) {}
    };

    /// @brief Buffered per-session reader for Content-Length framed UTF-8 JSON messages.
    /// @details Maintains an internal sliding byte buffer across calls so pipelined frames sharing
    ///          a single stream read are parsed without losing trailing bytes.
    class LspFrameReader
    {
    public:
        /// @brief Constructs a frame reader with an initial read buffer capacity.
        /// @param[in] initial_buffer_size Requested initial buffer size in bytes (clamped to at least 256).
        explicit LspFrameReader(std::size_t initial_buffer_size = default_frame_buffer_size);

        /// @brief Reads the next Content-Length framed payload from the stream.
        /// @details Parses header lines until the blank terminator line, validates Content-Length
        ///          against @p max_frame_bytes, and reads the exact payload byte count.
        /// @param[in,out] stream Duplex byte stream to read from.
        /// @param[in] max_frame_bytes Maximum permitted payload size in bytes (must be positive).
        /// @return Raw UTF-8 JSON frame body, or std::nullopt on clean EOF before any header byte.
        /// @throws LspProtocolException If headers are malformed, too large, or Content-Length is invalid.
        /// @throws LspEofException If EOF occurs after starting a header or before reading the full payload.
        std::optional<std::string> read_frame(
            IByteStream& stream, std::size_t max_frame_bytes = default_max_frame_bytes
        );

    private:
        /// @brief Slice describing a newline-terminated header line inside @c buffer_.
        struct LineMatch
        {
            /// @brief Starting byte offset of the line inside @c buffer_.
            std::size_t start = 0;
            /// @brief Length of the line content excluding trailing CR/LF bytes.
            std::size_t len = 0;
            /// @brief Total bytes to advance past the line and its line terminator (0 if no newline found).
            std::size_t consume = 0;
        };

        /// @brief Scans the unread region of @c buffer_ for the next newline terminator.
        /// @return Matched line offsets, or a zero-initialized LineMatch when no complete line is buffered.
        [[nodiscard]] LineMatch find_line() const noexcept;

        /// @brief Compacts or grows @c buffer_ and reads more bytes from @p stream.
        /// @param[in,out] stream Duplex byte stream supplying additional bytes.
        /// @return True if at least one byte was appended, or false on EOF.
        /// @throws LspProtocolException If a buffered incomplete header line exceeds max_header_line_bytes.
        bool fill(IByteStream& stream);

        /// @brief Internal scratch buffer holding unread header and pipelined payload bytes.
        std::vector<std::uint8_t> buffer_;
        /// @brief Index of the first unread byte in @c buffer_.
        std::size_t start_ = 0;
        /// @brief Exclusive end index of valid buffered bytes in @c buffer_.
        std::size_t end_ = 0;
    };

    /// @brief Writes a Content-Length framed UTF-8 JSON payload to the stream.
    /// @details Coalesces header and payload into one write when payload size is within the combined limit.
    /// @param[in,out] stream Destination duplex byte stream.
    /// @param[in] utf8_json Serialized UTF-8 JSON message body.
    void write_lsp_frame(IByteStream& stream, std::string_view utf8_json);

    /// @brief Parses a single ASCII header line for a Content-Length value.
    /// @details Matches the "Content-Length:" prefix case-insensitively, trims surrounding ASCII spaces,
    ///          and parses an unsigned base-10 integer without trailing characters.
    /// @param[in] line Single header line without trailing CRLF.
    /// @param[out] out_length Parsed payload length when this function returns true.
    /// @return True if the line was a valid Content-Length header, or false for any other header name.
    /// @throws LspProtocolException If the line starts with "Content-Length:" but has an invalid value.
    bool try_parse_content_length_header(std::string_view line, std::size_t& out_length);

}  // namespace vivarium::internal
