//! Per-session framing, zero-reparse response encoding, and bounded non-blocking outbound I/O.
//!
//! Pre-handshake frames write directly to the socket/pipe writer. Once `rpc.handshake`
//! completes, [`SessionHandle::promote_to_async_writer`] moves the OS writer onto a dedicated
//! session thread fed by a bounded `sync_channel`, preventing slow or paused guests from
//! stalling `publish_event`, `report_progress`, or healthy sessions.

use std::io::Write;
use std::sync::atomic::{AtomicBool, AtomicU32};
use std::sync::mpsc::{self, SyncSender, TrySendError};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};

use serde_json::{json, Value};

use crate::error::CoreError;
use crate::lsp;
use crate::transport::{StreamAbort, StreamWriter};

/// Maximum framed outbound messages buffered per authenticated guest before disconnecting it.
const OUTBOUND_QUEUE_CAPACITY: usize = 1024;

/// Borrowed reply outcome passed to [`super::HostShared::complete_request`].
pub(super) type ReplyResult<'a> = Result<&'a [u8], (i32, &'a str, Option<&'a [u8]>)>;

/// Deferred outgoing JSON-RPC response sent after releasing [`super::HostState`].
pub(super) enum WireSend {
    /// Success response containing `(wire_id, raw_result_json)`.
    Ok(Value, Vec<u8>),
    /// Error response containing `(wire_id, code, message, optional_raw_data_json)`.
    Err(Value, i32, String, Option<Vec<u8>>),
}

impl WireSend {
    /// Converts a borrowed [`ReplyResult`] into an owned wire response payload.
    pub(super) fn from_result(id: Value, result: ReplyResult<'_>) -> Self {
        match result {
            Ok(bytes) => Self::Ok(id, bytes.to_vec()),
            Err((code, msg, data)) => {
                Self::Err(id, code, msg.to_string(), data.map(<[u8]>::to_vec))
            }
        }
    }
}

/// Frames a compact JSON payload into an LSP `Content-Length` byte buffer shared across receivers.
pub(super) fn frame_lsp_arc(body: &[u8]) -> Arc<Vec<u8>> {
    let header = format!("Content-Length: {}\r\n\r\n", body.len());
    let mut framed = Vec::with_capacity(header.len() + body.len());
    framed.extend_from_slice(header.as_bytes());
    framed.extend_from_slice(body);
    Arc::new(framed)
}

/// Encodes a JSON-RPC 2.0 success envelope directly from validated UTF-8 JSON bytes without
/// re-parsing `result_json` into a [`serde_json::Value`] tree.
pub(super) fn encode_response_ok_frame(wire_id: &Value, result_json: &[u8]) -> Arc<Vec<u8>> {
    let id_json = serde_json::to_string(wire_id).unwrap_or_else(|_| "null".to_string());
    // Treat empty validated slices as explicit JSON `null` to keep envelopes valid JSON-RPC 2.0.
    let raw_result = if result_json.is_empty() {
        b"null"
    } else {
        result_json
    };
    let mut body = Vec::with_capacity(28 + id_json.len() + raw_result.len());
    body.extend_from_slice(br#"{"jsonrpc":"2.0","id":"#);
    body.extend_from_slice(id_json.as_bytes());
    body.extend_from_slice(br#","result":"#);
    body.extend_from_slice(raw_result);
    body.push(b'}');
    frame_lsp_arc(&body)
}

/// Encodes a JSON-RPC 2.0 error envelope, falling back to lossy UTF-8 if `data_json` is invalid JSON.
pub(super) fn encode_response_err_frame(
    wire_id: &Value,
    code: i32,
    message: &str,
    data_json: Option<&[u8]>,
) -> Arc<Vec<u8>> {
    let id_json = serde_json::to_string(wire_id).unwrap_or_else(|_| "null".to_string());
    let msg_json = serde_json::to_string(message).unwrap_or_else(|_| "\"\"".to_string());
    let data_bytes: Option<Vec<u8>> = data_json.filter(|b| !b.is_empty()).map(|bytes| {
        if serde_json::from_slice::<serde::de::IgnoredAny>(bytes).is_ok() {
            bytes.to_vec()
        } else {
            serde_json::to_vec(&Value::String(String::from_utf8_lossy(bytes).into_owned()))
                .unwrap_or_else(|_| b"\"\"".to_vec())
        }
    });
    let extra = data_bytes.as_ref().map_or(0, |b| 8 + b.len());
    let mut body = Vec::with_capacity(56 + id_json.len() + msg_json.len() + extra);
    body.extend_from_slice(br#"{"jsonrpc":"2.0","id":"#);
    body.extend_from_slice(id_json.as_bytes());
    body.extend_from_slice(br#","error":{"code":"#);
    body.extend_from_slice(code.to_string().as_bytes());
    body.extend_from_slice(br#","message":"#);
    body.extend_from_slice(msg_json.as_bytes());
    if let Some(ref data) = data_bytes {
        body.extend_from_slice(br#","data":"#);
        body.extend_from_slice(data);
    }
    body.extend_from_slice(br#"}}"#);
    frame_lsp_arc(&body)
}

/// Serializes `value` into a single shared LSP frame.
pub(super) fn encode_json_frame(value: &Value) -> Result<Arc<Vec<u8>>, CoreError> {
    let body = serde_json::to_vec(value)?;
    Ok(frame_lsp_arc(&body))
}

/// Per-connection IPC handle shared by the session reader thread, host replies, and watcher.
pub(super) struct SessionHandle {
    /// Pre-handshake synchronous writer; moved to the dedicated writer thread upon authentication.
    preauth_writer: Mutex<Option<StreamWriter>>,
    /// Bounded non-blocking channel feeding the post-handshake writer thread.
    outbound_tx: Mutex<Option<SyncSender<Arc<Vec<u8>>>>>,
    /// Handle used to unblock and tear down the IPC reader/writer pair on eviction or stop.
    pub(super) abort: StreamAbort,
    /// Set to `true` after `rpc.handshake` completes and the async writer thread is live.
    pub(super) authenticated: AtomicBool,
    /// Tracks whether this socket currently occupies a slot in `HostState::unauthenticated_count`.
    pub(super) unauth_accounted: AtomicBool,
    /// Optional client label supplied during `rpc.handshake` (truncated to 256 chars).
    pub(super) client_name: Mutex<Option<String>>,
    /// Optional client process ID supplied during `rpc.handshake` (`0` if omitted).
    pub(super) client_pid: AtomicU32,
    /// Connection acceptance timestamp used to enforce `handshake_timeout_ms`.
    pub(super) connected_at: std::time::Instant,
}

impl SessionHandle {
    /// Constructs a new unauthenticated session handle wrapping `writer` and `abort`.
    pub(super) fn new(writer: StreamWriter, abort: StreamAbort) -> Self {
        Self {
            preauth_writer: Mutex::new(Some(writer)),
            outbound_tx: Mutex::new(None),
            abort,
            authenticated: AtomicBool::new(false),
            unauth_accounted: AtomicBool::new(true),
            client_name: Mutex::new(None),
            client_pid: AtomicU32::new(0),
            connected_at: std::time::Instant::now(),
        }
    }

    /// Writes the handshake response synchronously, then moves the OS writer onto a dedicated
    /// bounded-queue thread so subsequent broadcasts and replies never block callers.
    pub(super) fn promote_after_handshake(
        self: &Arc<Self>,
        handshake_reply: &Value,
    ) -> Result<Option<JoinHandle<()>>, CoreError> {
        let bytes = serde_json::to_vec(handshake_reply)?;
        // Always lock `outbound_tx` before `preauth_writer` to maintain a single lock order.
        let mut tx_slot = crate::lock_unpoisoned(&self.outbound_tx);
        let Some(mut writer) = crate::lock_unpoisoned(&self.preauth_writer).take() else {
            return Ok(None);
        };
        lsp::write_frame(&mut writer, &bytes)?;

        let (tx, rx) = mpsc::sync_channel::<Arc<Vec<u8>>>(OUTBOUND_QUEUE_CAPACITY);
        *tx_slot = Some(tx);
        drop(tx_slot);

        let abort = self.abort.clone();
        let handle = thread::spawn(move || {
            while let Ok(frame) = rx.recv() {
                if writer.write_all(&frame).is_err() || writer.flush().is_err() {
                    abort.abort();
                    break;
                }
            }
        });
        Ok(Some(handle))
    }

    /// Drops the outbound sender channel so the dedicated writer thread exits promptly.
    pub(super) fn close_outbound(&self) {
        let _ = crate::lock_unpoisoned(&self.outbound_tx).take();
    }

    /// Enqueues a pre-framed LSP message without blocking; aborts slow authenticated peers
    /// whose bounded outbound buffer fills up to eliminate Head-of-Line broadcast stalls.
    pub(super) fn send_raw_framed(&self, frame: Arc<Vec<u8>>) -> Result<(), CoreError> {
        let maybe_tx = crate::lock_unpoisoned(&self.outbound_tx).clone();
        if let Some(tx) = maybe_tx {
            match tx.try_send(frame) {
                Ok(()) => return Ok(()),
                Err(TrySendError::Full(_)) => {
                    // Abort immediately rather than blocking so a stalled guest cannot freeze broadcasts.
                    self.abort.abort();
                    return Err(CoreError::Io(std::io::Error::new(
                        std::io::ErrorKind::WouldBlock,
                        "guest outbound queue saturated; disconnecting slow peer",
                    )));
                }
                Err(TrySendError::Disconnected(_)) => {
                    self.abort.abort();
                    return Err(CoreError::Io(std::io::Error::new(
                        std::io::ErrorKind::BrokenPipe,
                        "guest outbound writer closed",
                    )));
                }
            }
        }
        let mut guard = crate::lock_unpoisoned(&self.preauth_writer);
        let Some(writer) = guard.as_mut() else {
            return Err(CoreError::Io(std::io::Error::new(
                std::io::ErrorKind::BrokenPipe,
                "guest writer unavailable",
            )));
        };
        writer.write_all(&frame)?;
        writer.flush()?;
        Ok(())
    }

    /// Serializes `value` as JSON and sends one LSP-framed message.
    pub(super) fn send_json(&self, value: &Value) -> Result<(), CoreError> {
        let frame = encode_json_frame(value)?;
        self.send_raw_framed(frame)
    }

    /// Sends a JSON-RPC 2.0 success response without re-parsing `result_json`.
    pub(super) fn send_response_ok(
        &self,
        wire_id: &Value,
        result_json: &[u8],
    ) -> Result<(), CoreError> {
        self.send_raw_framed(encode_response_ok_frame(wire_id, result_json))
    }

    /// Sends a JSON-RPC 2.0 error response.
    pub(super) fn send_response_err(
        &self,
        wire_id: &Value,
        code: i32,
        message: &str,
        data_json: Option<&[u8]>,
    ) -> Result<(), CoreError> {
        self.send_raw_framed(encode_response_err_frame(wire_id, code, message, data_json))
    }

    /// Builds a JSON-RPC 2.0 success envelope for `rpc.handshake`.
    pub(super) fn handshake_ok_value(
        wire_id: Value,
        protocol_version: &str,
        package_name: &str,
        window_title: &str,
    ) -> Value {
        json!({
            "jsonrpc": "2.0",
            "id": wire_id,
            "result": {
                "protocolVersion": protocol_version,
                "packageName": package_name,
                "hostPid": std::process::id(),
                "windowTitle": window_title,
            },
        })
    }
}
