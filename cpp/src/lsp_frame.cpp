#include "lsp_frame.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <limits>

namespace vivarium::internal
{

    namespace
    {

        constexpr std::size_t combined_write_limit_bytes = std::size_t{1024} * std::size_t{1024};

        bool starts_with_ci(std::string_view s, std::string_view prefix) noexcept
        {
            if (s.size() < prefix.size())
            {
                return false;
            }
            for (std::size_t i = 0; i < prefix.size(); ++i)
            {
                const unsigned char a = static_cast<unsigned char>(s[i]);
                const unsigned char b = static_cast<unsigned char>(prefix[i]);
                if (a != b && static_cast<unsigned char>(a | 0x20u) != static_cast<unsigned char>(b | 0x20u))
                {
                    return false;
                }
            }
            return true;
        }

        std::string format_header(std::size_t body_len)
        {
            return "Content-Length: " + std::to_string(body_len) + "\r\n\r\n";
        }

    }  // namespace

    bool try_parse_content_length_header(std::string_view line, std::size_t& out_length)
    {
        constexpr std::string_view prefix = "Content-Length:";
        if (!starts_with_ci(line, prefix))
        {
            return false;
        }
        std::string_view num = line.substr(prefix.size());
        while (!num.empty() && num.front() == ' ')
        {
            num.remove_prefix(1);
        }
        while (!num.empty() && num.back() == ' ')
        {
            num.remove_suffix(1);
        }
        if (num.empty())
        {
            throw LspProtocolException("Invalid Content-Length header value '" + std::string(line) + "'.");
        }
        std::size_t parsed = 0;
        auto [ptr, ec] = std::from_chars(num.data(), num.data() + num.size(), parsed);
        if (ec != std::errc() || ptr != num.data() + num.size())
        {
            throw LspProtocolException("Invalid Content-Length header value '" + std::string(line) + "'.");
        }
        out_length = parsed;
        return true;
    }

    LspFrameReader::LspFrameReader(std::size_t initial_buffer_size) :
        buffer_(std::max<std::size_t>(initial_buffer_size, 256u))
    {
    }

    LspFrameReader::LineMatch LspFrameReader::find_line() const noexcept
    {
        const std::size_t avail = end_ - start_;
        const std::uint8_t* ptr = buffer_.data() + start_;
        const void* found = std::memchr(ptr, '\n', avail);
        if (found == nullptr)
        {
            return {};
        }
        const std::size_t nl_idx = static_cast<std::size_t>(static_cast<const std::uint8_t*>(found) - ptr);
        const std::size_t line_len = (nl_idx > 0 && ptr[nl_idx - 1] == '\r') ? nl_idx - 1 : nl_idx;
        return LineMatch{start_, line_len, nl_idx + 1};
    }

    bool LspFrameReader::fill(IByteStream& stream)
    {
        const std::size_t avail = end_ - start_;
        if (avail > max_header_line_bytes + 1u)
        {
            throw LspProtocolException("Header line exceeds " + std::to_string(max_header_line_bytes) + " bytes.");
        }
        if (avail == buffer_.size())
        {
            if (buffer_.size() >= max_header_line_bytes + 16u)
            {
                throw LspProtocolException("Header line exceeds " + std::to_string(max_header_line_bytes) + " bytes.");
            }
            buffer_.resize(std::min<std::size_t>(buffer_.size() * 2u, max_header_line_bytes + 16u));
        }
        else if (start_ > 0)
        {
            if (avail > 0)
            {
                std::memmove(buffer_.data(), buffer_.data() + start_, avail);
            }
            start_ = 0;
            end_ = avail;
        }

        const std::size_t n = stream.read_some(buffer_.data() + end_, buffer_.size() - end_);
        if (n == 0)
        {
            return false;
        }
        end_ += n;
        return true;
    }

    std::optional<std::string> LspFrameReader::read_frame(IByteStream& stream, std::size_t max_frame_bytes)
    {
        if (max_frame_bytes == 0)
        {
            throw LspProtocolException("max_frame_bytes must be positive.");
        }

        bool has_content_length = false;
        std::size_t content_length = 0;
        bool saw_any_header = false;
        std::size_t total_header_bytes = 0;

        while (true)
        {
            const LineMatch match = find_line();
            if (match.consume == 0)
            {
                if (!fill(stream))
                {
                    if (!saw_any_header && start_ == end_)
                    {
                        return std::nullopt;
                    }
                    throw LspEofException("Unexpected EOF while reading frame headers.");
                }
                continue;
            }

            saw_any_header = true;
            total_header_bytes += match.consume;
            if (match.len > max_header_line_bytes)
            {
                throw LspProtocolException("Header line exceeds " + std::to_string(max_header_line_bytes) + " bytes.");
            }
            if (total_header_bytes > max_header_block_bytes)
            {
                throw LspProtocolException(
                    "Header block exceeds " + std::to_string(max_header_block_bytes) + " bytes."
                );
            }

            const std::string_view line(reinterpret_cast<const char*>(buffer_.data() + match.start), match.len);
            start_ += match.consume;

            if (match.len == 0)
            {
                break;
            }

            std::size_t parsed_len = 0;
            if (try_parse_content_length_header(line, parsed_len))
            {
                has_content_length = true;
                content_length = parsed_len;
            }
        }

        if (!has_content_length || content_length > max_frame_bytes)
        {
            throw LspProtocolException(
                "Invalid or out-of-bounds Content-Length (max " + std::to_string(max_frame_bytes) + ")."
            );
        }

        std::string payload;
        payload.resize(content_length);
        if (content_length == 0)
        {
            return payload;
        }

        std::size_t copied = 0;
        const std::size_t avail = end_ - start_;
        if (avail > 0)
        {
            copied = std::min(avail, content_length);
            std::memcpy(payload.data(), buffer_.data() + start_, copied);
            start_ += copied;
        }

        while (copied < content_length)
        {
            const std::size_t n =
                stream.read_some(reinterpret_cast<std::uint8_t*>(payload.data()) + copied, content_length - copied);
            if (n == 0)
            {
                throw LspEofException("Unexpected EOF while reading frame payload.");
            }
            copied += n;
        }

        return payload;
    }

    void write_lsp_frame(IByteStream& stream, std::string_view utf8_json)
    {
        const std::string header = format_header(utf8_json.size());
        if (utf8_json.size() <= combined_write_limit_bytes)
        {
            std::string combined;
            combined.reserve(header.size() + utf8_json.size());
            combined.append(header);
            combined.append(utf8_json);
            stream.write_all(reinterpret_cast<const std::uint8_t*>(combined.data()), combined.size());
        }
        else
        {
            stream.write_all(reinterpret_cast<const std::uint8_t*>(header.data()), header.size());
            if (!utf8_json.empty())
            {
                stream.write_all(reinterpret_cast<const std::uint8_t*>(utf8_json.data()), utf8_json.size());
            }
        }
    }

}  // namespace vivarium::internal
