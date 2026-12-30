use std::io::{self, BufRead, Read, Write};

use crate::error::CoreError;

/// Default maximum LSP frame payload size (64 MiB).
pub const DEFAULT_MAX_FRAME_BYTES: usize = 64 * 1024 * 1024;
/// Maximum allowed header line length in bytes.
pub const MAX_HEADER_LINE_BYTES: usize = 4096;

/// Reads a single LSP `Content-Length` framed payload from `reader`.
///
/// Returns `Ok(None)` on clean EOF before the first header byte.
pub fn read_frame<R: BufRead + Read>(
    reader: &mut R,
    max_frame_bytes: usize,
) -> Result<Option<Vec<u8>>, CoreError> {
    let mut content_length: Option<usize> = None;
    let mut saw_any_line = false;
    let mut line_buf = Vec::with_capacity(64);

    loop {
        line_buf.clear();
        let n = read_line_bounded(reader, &mut line_buf, MAX_HEADER_LINE_BYTES)?;
        if n == 0 {
            if !saw_any_line {
                return Ok(None);
            }
            return Err(CoreError::Io(io::Error::new(
                io::ErrorKind::UnexpectedEof,
                "EOF inside LSP frame headers",
            )));
        }
        saw_any_line = true;

        let line = std::str::from_utf8(&line_buf)
            .map_err(|_| CoreError::InvalidArgument("non-UTF-8 LSP frame header".to_string()))?;
        let trimmed = line.trim_end_matches(['\r', '\n']);
        if trimmed.is_empty() {
            break;
        }
        if let Some((name, value)) = trimmed.split_once(':') {
            if name.trim().eq_ignore_ascii_case("content-length") {
                let len: usize = value.trim().parse().map_err(|_| {
                    CoreError::InvalidArgument(format!("invalid Content-Length header: '{value}'"))
                })?;
                if len > max_frame_bytes {
                    return Err(CoreError::InvalidArgument(format!(
                        "frame length {len} exceeds max_frame_bytes {max_frame_bytes}"
                    )));
                }
                content_length = Some(len);
            }
        }
    }

    let len = content_length.ok_or_else(|| {
        CoreError::InvalidArgument("missing Content-Length header in LSP frame".to_string())
    })?;
    let mut body = vec![0u8; len];
    reader.read_exact(&mut body)?;
    Ok(Some(body))
}

/// Writes a single LSP `Content-Length` framed payload to `writer` and flushes it.
pub fn write_frame<W: Write>(writer: &mut W, payload: &[u8]) -> Result<(), CoreError> {
    let header = format!("Content-Length: {}\r\n\r\n", payload.len());
    writer.write_all(header.as_bytes())?;
    writer.write_all(payload)?;
    writer.flush()?;
    Ok(())
}

fn read_line_bounded<R: BufRead>(
    reader: &mut R,
    out: &mut Vec<u8>,
    max_len: usize,
) -> Result<usize, CoreError> {
    let mut total = 0usize;
    loop {
        let available = reader.fill_buf()?;
        if available.is_empty() {
            return Ok(total);
        }
        let newline_pos = available.iter().position(|&b| b == b'\n');
        let take = newline_pos.map_or(available.len(), |idx| idx + 1);
        if total + take > max_len {
            return Err(CoreError::InvalidArgument(format!(
                "LSP header line exceeded {max_len} bytes"
            )));
        }
        out.extend_from_slice(&available[..take]);
        reader.consume(take);
        total += take;
        if newline_pos.is_some() {
            return Ok(total);
        }
    }
}
