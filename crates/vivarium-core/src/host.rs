//! Poll-based RPC host runtime, writer-preferring R/W gate, and transaction coordinator.
//!
//! [`Host`] accepts framed JSON-RPC 2.0 sessions over local IPC, validates requests against
//! the compiled `SchemaIr`, and queues [`HostEvent`] items for the host application to
//! drain via [`Host::wait_event`] or [`Host::try_pop_event`].
//!
//! ## Concurrency & Lock Ordering
//!
//! - `HostShared::state` protects session registration, event queue, pending request map,
//!   batch state, and the `GateState` reader/writer queue.
//! - Wire I/O (`SessionHandle::writer`) is **always** performed after releasing
//!   `HostShared::state` so slow or stalled guest pipes cannot block event polling,
//!   cancellation, or other sessions.
//! - `HostShared::listener` is populated in [`Host::start`] without holding `state`, and
//!   taken in [`Host::stop`] while holding `state`; no path holds `listener` while locking
//!   `state`, preventing lock-order inversion.
//! - `HostShared::wakeup` is signaled while holding `state` after enqueueing an event or
//!   setting `stopping`, and cleared only when the queue is observed empty under `state`
//!   before waiting, preventing lost wakeups.

use std::collections::{HashMap, VecDeque};
use std::io::BufReader;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use serde_json::{json, Value};
use vivarium_schema::{MethodKindIr, SchemaIr};

use crate::discovery::{self, SessionInfo};
use crate::error::{rpc_code, CoreError};
use crate::event::HostEvent;
use crate::lsp::{self, DEFAULT_MAX_FRAME_BYTES};
use crate::security;
use crate::shm::{DType, ShmArena};
use crate::supervisor::{ScriptOptions, ScriptSupervisor};
use crate::transport::{self, IpcListener, StreamAbort, StreamWriter};
use crate::wakeup::WakeupSignal;

/// Wire handshake protocol version exchanged in `rpc.handshake`.
pub const PROTOCOL_VERSION: &str = "0.1";

/// Configuration for creating a [`Host`].
///
/// # Examples
///
/// ```
/// use vivarium_core::HostConfig;
///
/// let mut cfg = HostConfig::new(r#"{"schemaVersion":"0.1","packageName":"demo","envPrefix":"DEMO","appFolder":"demo"}"#);
/// cfg.window_title = "Demo".to_string();
/// assert_eq!(cfg.handshake_timeout_ms, 15_000);
/// ```
#[derive(Debug, Clone)]
pub struct HostConfig {
    /// Normalized [`SchemaIr`] JSON string loaded when constructing the host.
    pub schema_json: String,
    /// Optional explicit Named Pipe or Unix Domain Socket path.
    pub custom_endpoint: Option<String>,
    /// Optional explicit auth token; random 256-bit hex is generated when `None`.
    pub custom_auth_token: Option<String>,
    /// Display title emitted in session discovery metadata.
    pub window_title: String,
    /// Enables writing session discovery metadata JSON for external attach.
    pub enable_session_discovery: bool,
    /// Optional directory override for session discovery JSON files.
    pub session_discovery_base_dir: Option<PathBuf>,
    /// Optional directory override for file-backed shared-memory buffers.
    pub shared_memory_dir: Option<PathBuf>,
    /// Optional override for Unix `XDG_RUNTIME_DIR`.
    pub xdg_runtime_dir: Option<String>,
    /// Maximum LSP frame payload size in bytes (`0` selects default).
    pub max_frame_bytes: usize,
    /// Maximum simultaneous authenticated guest sessions (`0` means unlimited).
    pub max_concurrent_sessions: usize,
    /// Maximum shared-memory bytes per session (`0` means unlimited).
    pub max_shm_bytes_per_session: usize,
    /// Maximum total shared-memory bytes across the arena (`0` means unlimited).
    pub max_total_shm_bytes: usize,
    /// Idle timeout (ms) before auto-rolling back an interactive transaction (`0` disables).
    pub interactive_tx_timeout_ms: i64,
    /// Timeout (ms) before evicting an unauthenticated socket (`0` disables).
    pub handshake_timeout_ms: i64,
}

impl HostConfig {
    /// Builds a configuration with safe defaults (`handshake_timeout_ms = 15_000`).
    pub fn new(schema_json: impl Into<String>) -> Self {
        Self {
            schema_json: schema_json.into(),
            custom_endpoint: None,
            custom_auth_token: None,
            window_title: String::new(),
            enable_session_discovery: false,
            session_discovery_base_dir: None,
            shared_memory_dir: None,
            xdg_runtime_dir: None,
            max_frame_bytes: DEFAULT_MAX_FRAME_BYTES,
            max_concurrent_sessions: 0,
            max_shm_bytes_per_session: 0,
            max_total_shm_bytes: 0,
            interactive_tx_timeout_ms: 0,
            handshake_timeout_ms: 15_000,
        }
    }
}

/// Per-connection IPC handle shared by the session reader thread, host replies, and watcher.
struct SessionHandle {
    /// Serialized outgoing frame writer; always locked outside `HostShared::state`.
    writer: Mutex<StreamWriter>,
    /// Handle used to unblock and tear down the IPC reader/writer pair on eviction or stop.
    abort: StreamAbort,
    /// Set to `true` after a valid constant-time `rpc.handshake` token exchange.
    authenticated: AtomicBool,
    /// Optional client label supplied during `rpc.handshake` (truncated to 256 chars).
    client_name: Mutex<Option<String>>,
    /// Optional client process ID supplied during `rpc.handshake` (`0` if omitted).
    client_pid: std::sync::atomic::AtomicU32,
    /// Connection acceptance timestamp used to enforce `handshake_timeout_ms`.
    connected_at: Instant,
}

impl SessionHandle {
    /// Serializes `value` as JSON and writes one LSP-framed message under [`Self::writer`].
    fn send_json(&self, value: &Value) -> Result<(), CoreError> {
        let bytes = serde_json::to_vec(value)?;
        let mut w = crate::lock_unpoisoned(&self.writer);
        lsp::write_frame(&mut *w, &bytes)
    }

    /// Sends a JSON-RPC 2.0 success response, normalizing empty result slices to `null`.
    fn send_response_ok(&self, wire_id: &Value, result_json: &[u8]) -> Result<(), CoreError> {
        let raw_result: Value = if result_json.is_empty() {
            Value::Null
        } else {
            serde_json::from_slice(result_json)?
        };
        self.send_json(&json!({
            "jsonrpc": "2.0",
            "id": wire_id,
            "result": raw_result,
        }))
    }

    /// Sends a JSON-RPC 2.0 error response, falling back to lossy UTF-8 if `data_json` is not valid JSON.
    fn send_response_err(
        &self,
        wire_id: &Value,
        code: i32,
        message: &str,
        data_json: Option<&[u8]>,
    ) -> Result<(), CoreError> {
        let mut err_obj = serde_json::Map::new();
        err_obj.insert("code".to_string(), json!(code));
        err_obj.insert("message".to_string(), json!(message));
        if let Some(bytes) = data_json.filter(|b| !b.is_empty()) {
            let parsed = serde_json::from_slice::<Value>(bytes)
                .unwrap_or_else(|_| Value::String(String::from_utf8_lossy(bytes).into_owned()));
            err_obj.insert("data".to_string(), parsed);
        }
        self.send_json(&json!({
            "jsonrpc": "2.0",
            "id": wire_id,
            "error": Value::Object(err_obj),
        }))
    }
}

/// Validated command entry queued inside an `rpc.batch_transaction`.
#[derive(Debug, Clone)]
struct BatchCommand {
    /// Fully qualified schema command name.
    method: String,
    /// Pre-serialized JSON parameter payload (defaults to `{}` when omitted on the wire).
    params_bytes: Vec<u8>,
}

/// State machine tracking one in-flight `rpc.batch_transaction` until commit or rollback finishes.
struct BatchState {
    /// Originating guest session ID.
    session_id: u64,
    /// JSON-RPC request ID to answer when the batch terminates.
    wire_id: Value,
    /// Host-visible transaction ID assigned when `TxBegin` was dispatched.
    tx_id: u64,
    /// Ordered list of validated commands to execute sequentially under the writer gate.
    commands: Vec<BatchCommand>,
    /// Accumulated JSON result values for commands completed so far.
    results: Vec<Value>,
    /// Set by `$/cancelRequest` or session disconnect to trigger rollback at the next step boundary.
    cancelled: bool,
    /// Zero-based index of the command that failed, if any.
    failed_index: Option<usize>,
    /// Method name of the failing command, when `failed_index` is `Some`.
    failed_method: Option<String>,
    /// Underlying JSON-RPC error code captured from the failure or cancellation.
    failed_code: i32,
    /// Underlying error message captured from the failure or cancellation.
    failed_message: String,
    /// Optional raw JSON error `data` bytes from the failing command.
    failed_data: Option<Vec<u8>>,
}

/// Continuation describing how to finalize a host reply for an in-flight `req_id`.
enum PendingAction {
    /// Normal command or query call.
    Normal {
        /// Originating guest session ID.
        session_id: u64,
        /// Guest JSON-RPC request ID.
        wire_id: Value,
        /// Fully qualified schema method name used for reply and error validation.
        method: String,
        /// `true` if dispatched as a reader query, `false` for a writer command.
        is_query: bool,
        /// `true` when executed inside an interactive transaction owned by `session_id`.
        in_tx: bool,
        /// `true` when this request owns the exclusive writer slot and must release it on reply.
        holds_writer: bool,
    },
    /// Interactive `rpc.tx.begin`.
    TxBegin {
        /// Originating guest session ID.
        session_id: u64,
        /// Guest JSON-RPC request ID.
        wire_id: Value,
        /// Newly allocated transaction ID to bind to `session_id` if begin succeeds.
        tx_id: u64,
    },
    /// Interactive `rpc.tx.commit`.
    TxCommit {
        /// Originating guest session ID.
        session_id: u64,
        /// Guest JSON-RPC request ID.
        wire_id: Value,
    },
    /// Interactive `rpc.tx.rollback`.
    TxRollback {
        /// Originating guest session ID.
        session_id: u64,
        /// Guest JSON-RPC request ID.
        wire_id: Value,
    },
    /// Auto-rollback triggered by disconnect or idle timeout.
    AutoRollback,
    /// Batch transaction `TX_BEGIN`.
    BatchBegin {
        /// Entry key in [`HostState::batches`].
        batch_id: u64,
    },
    /// Batch transaction step command.
    BatchCommand {
        /// Entry key in [`HostState::batches`].
        batch_id: u64,
        /// Index of this command in [`BatchState::commands`].
        index: usize,
    },
    /// Batch transaction `TX_COMMIT`.
    BatchCommit {
        /// Entry key in [`HostState::batches`].
        batch_id: u64,
    },
    /// Batch transaction `TX_ROLLBACK`.
    BatchRollback {
        /// Entry key in [`HostState::batches`].
        batch_id: u64,
    },
}

/// Gate access mode requested by a waiting session thread.
#[derive(Clone, Copy, PartialEq, Eq)]
enum GateWaitKind {
    /// Shared query access (concurrent with other readers when no writer is active or waiting).
    Reader,
    /// Exclusive command or transaction access.
    Writer,
}

/// Maximum concurrent unauthenticated sockets awaiting `rpc.handshake`.
const MAX_UNAUTHENTICATED_CONNECTIONS: usize = 64;
/// Maximum LSP frame size accepted before `rpc.handshake` completes (64 KiB).
const MAX_HANDSHAKE_FRAME_BYTES: usize = 64 * 1024;
/// Maximum queued or in-flight RPC requests accepted from one guest session.
const MAX_PENDING_REQUESTS_PER_SESSION: usize = 1024;
/// Maximum queued or in-flight RPC requests accepted across the entire host.
const MAX_TOTAL_PENDING_REQUESTS: usize = 4096;

/// Queued operation waiting on the reader/writer gate without blocking its session reader thread.
enum QueuedGateOp {
    /// Schema-declared query or command request.
    Domain {
        /// `true` for concurrent read queries, `false` for exclusive write commands.
        is_query: bool,
        /// Fully qualified schema method name.
        method: String,
        /// Serialized JSON parameters payload.
        payload_json: Vec<u8>,
    },
    /// Interactive transaction begin (`rpc.tx.begin`).
    TxBegin {
        /// Human-readable transaction label.
        label: String,
    },
    /// Atomic batch transaction (`rpc.batch_transaction`).
    Batch {
        /// Human-readable transaction label.
        label: String,
        /// Validated commands executed sequentially under one writer lock.
        commands: Vec<BatchCommand>,
    },
}

/// Non-blocking FIFO entry stored inside [`GateState::queue`].
struct QueuedGateEntry {
    /// Originating guest session ID.
    session_id: u64,
    /// Original JSON-RPC request ID echoed in replies and used for cancellation lookup.
    wire_id: Value,
    /// Canonical string form of `wire_id` for `$/cancelRequest` matching.
    wire_key: String,
    /// Reader vs writer gate mode.
    kind: GateWaitKind,
    /// Deferred operation emitted when the gate grants access.
    op: QueuedGateOp,
}

/// Borrowed reply outcome passed to [`HostShared::complete_request`].
type ReplyResult<'a> = Result<&'a [u8], (i32, &'a str, Option<&'a [u8]>)>;

/// Writer-preferring FIFO reader/writer gate coordinating access to host domain state.
struct GateState {
    /// Count of admitted queries outside an interactive transaction.
    active_readers: usize,
    /// `true` while a command, batch transaction, interactive transaction, or auto-rollback holds exclusivity.
    active_writer: bool,
    /// Session holding an exclusive writer for an interactive transaction (`(session_id, tx_id)`), allowing re-entry.
    tx_owner: Option<(u64, u64)>,
    /// Timestamp of the last activity on the active interactive transaction for idle timeout checks.
    tx_last_activity: Option<Instant>,
    /// Set when an interactive-tx owner disconnects while `in_tx` requests are still executing.
    deferred_auto_rollback: Option<(u64, u64)>,
    /// Number of queued writers; blocks newly arriving readers so writers do not starve.
    waiting_writers: usize,
    /// Non-blocking FIFO queue of waiting reader and writer operations.
    queue: VecDeque<QueuedGateEntry>,
}

impl GateState {
    /// Creates an idle gate with no active holders or waiters.
    fn new() -> Self {
        Self {
            active_readers: 0,
            active_writer: false,
            tx_owner: None,
            tx_last_activity: None,
            deferred_auto_rollback: None,
            waiting_writers: 0,
            queue: VecDeque::new(),
        }
    }

    /// Discards every queued operation during host shutdown.
    fn abort_all_waiters(&mut self) {
        self.queue.clear();
        self.waiting_writers = 0;
    }
}

/// Mutable runtime state guarded by [`HostShared::state`].
struct HostState {
    /// `true` once [`Host::start`] binds the IPC listener and spawns background threads.
    started: bool,
    /// Monotonic shutdown flag set by [`Host::stop`].
    stopping: bool,
    /// Monotonic ID allocator for accepted sessions (starts at `1`).
    next_session_id: u64,
    /// Monotonic ID allocator for host-visible requests and synthetic rollbacks (starts at `1`).
    next_req_id: u64,
    /// Monotonic ID allocator for interactive and batch transactions (starts at `1`).
    next_tx_id: u64,
    /// Monotonic ID allocator for [`BatchState`] entries (starts at `1`).
    next_batch_id: u64,
    /// Number of connected sockets that have not yet completed `rpc.handshake`.
    unauthenticated_count: usize,
    /// Number of authenticated sessions counted against `max_concurrent_sessions`.
    authenticated_count: usize,
    /// Currently connected sessions keyed by `session_id`.
    sessions: HashMap<u64, Arc<SessionHandle>>,
    /// FIFO event queue drained by the host application via [`Host::wait_event`].
    events: VecDeque<HostEvent>,
    /// In-flight host callbacks awaiting `reply_ok` / `reply_err`, keyed by `req_id`.
    pending: HashMap<u64, PendingAction>,
    /// Active `rpc.batch_transaction` state machines keyed by `batch_id`.
    batches: HashMap<u64, BatchState>,
    /// Reverse index from `(session_id, canonical wire_id JSON)` to active `req_id` for cancellation.
    wire_to_req: HashMap<(u64, String), u64>,
    /// Reader/writer gate controlling concurrency and interactive transaction ownership.
    gate: GateState,
    /// Bound IPC endpoint path (empty before [`Host::start`]).
    endpoint: String,
    /// Path to the registered discovery JSON file, removed on [`Host::stop`].
    session_file_path: Option<PathBuf>,
}

/// Shared immutable config/subsystems plus synchronized [`HostState`] used by all host threads.
struct HostShared {
    /// Parsed RPC schema used for routing, query/command classification, and event validation.
    schema: SchemaIr,
    /// Compact serialized schema JSON served by `rpc.schema`.
    schema_json_compact: String,
    /// Effective host configuration (with `max_frame_bytes` normalized to a non-zero value).
    config: HostConfig,
    /// Unique capability identifier generated for this host instance.
    instance_id: String,
    /// Authentication token required by `rpc.handshake` and injected into supervised scripts.
    auth_token: String,
    /// Shared-memory arena enforcing quotas and lease ownership across sessions.
    shm: Arc<ShmArena>,
    /// Async Python script supervisor emitting output and exit events onto the host queue.
    supervisor: ScriptSupervisor,
    /// OS-waitable signal woken whenever `state.events` becomes non-empty or `stopping` flips.
    wakeup: WakeupSignal,
    /// Central mutex protecting [`HostState`]; never held across wire writes.
    state: Mutex<HostState>,
    /// Active IPC listener stored separately so accept threads can unblock without locking `state`.
    listener: Mutex<Option<Arc<IpcListener>>>,
    /// Active session reader thread handles reaped on accept and joined in [`Host::stop`].
    reader_threads: Mutex<Vec<JoinHandle<()>>>,
}

impl HostShared {
    /// Acquires [`Self::state`], enqueues `ev`, and wakes any waiting [`Host::wait_event`] caller.
    fn push_event(&self, ev: HostEvent) {
        let mut st = crate::lock_unpoisoned(&self.state);
        st.events.push_back(ev);
        self.wakeup.signal();
    }

    /// Enqueues `ev` and signals [`Self::wakeup`] while the caller already holds [`Self::state`].
    ///
    /// Signaling under the lock guarantees no waiter can clear the signal between observing
    /// an empty queue and blocking.
    fn push_event_locked(&self, st: &mut HostState, ev: HostEvent) {
        st.events.push_back(ev);
        self.wakeup.signal();
    }

    /// Emits a gate-admitted operation onto the host queue while holding [`Self::state`].
    fn admit_entry_locked(&self, st: &mut HostState, entry: QueuedGateEntry, tx_id: u64) {
        match entry.op {
            QueuedGateOp::Domain {
                is_query,
                method,
                payload_json,
            } => {
                let in_tx = tx_id != 0;
                let req_id = alloc_req_id(st);
                st.wire_to_req
                    .insert((entry.session_id, entry.wire_key), req_id);
                st.pending.insert(
                    req_id,
                    PendingAction::Normal {
                        session_id: entry.session_id,
                        wire_id: entry.wire_id,
                        method: method.clone(),
                        is_query,
                        in_tx,
                        holds_writer: !is_query && !in_tx,
                    },
                );
                self.push_event_locked(
                    st,
                    HostEvent::Request {
                        req_id,
                        tx_id,
                        session_id: entry.session_id,
                        is_query,
                        method,
                        payload_json,
                    },
                );
            }
            QueuedGateOp::TxBegin { label } => {
                let new_tx_id = st.next_tx_id;
                st.next_tx_id += 1;
                let req_id = alloc_req_id(st);
                st.wire_to_req
                    .insert((entry.session_id, entry.wire_key), req_id);
                st.pending.insert(
                    req_id,
                    PendingAction::TxBegin {
                        session_id: entry.session_id,
                        wire_id: entry.wire_id,
                        tx_id: new_tx_id,
                    },
                );
                self.push_event_locked(
                    st,
                    HostEvent::TxBegin {
                        req_id,
                        tx_id: new_tx_id,
                        session_id: entry.session_id,
                        label,
                    },
                );
            }
            QueuedGateOp::Batch { label, commands } => {
                let new_tx_id = st.next_tx_id;
                st.next_tx_id += 1;
                let batch_id = st.next_batch_id;
                st.next_batch_id += 1;
                let begin_req_id = alloc_req_id(st);
                st.wire_to_req
                    .insert((entry.session_id, entry.wire_key), begin_req_id);
                st.batches.insert(
                    batch_id,
                    BatchState {
                        session_id: entry.session_id,
                        wire_id: entry.wire_id,
                        tx_id: new_tx_id,
                        commands,
                        results: Vec::new(),
                        cancelled: false,
                        failed_index: None,
                        failed_method: None,
                        failed_code: 0,
                        failed_message: String::new(),
                        failed_data: None,
                    },
                );
                st.pending
                    .insert(begin_req_id, PendingAction::BatchBegin { batch_id });
                self.push_event_locked(
                    st,
                    HostEvent::TxBegin {
                        req_id: begin_req_id,
                        tx_id: new_tx_id,
                        session_id: entry.session_id,
                        label,
                    },
                );
            }
        }
    }

    /// Admits eligible queued operations from the front of [`GateState::queue`] in FIFO order.
    ///
    /// A reader at the front of the queue has no writer ahead of it, so checking only
    /// `!active_writer` prevents `[Reader, Writer]` starvation deadlocks.
    fn admit_queued_locked(&self, st: &mut HostState) {
        if st.stopping {
            st.gate.abort_all_waiters();
            return;
        }
        while let Some(front_kind) = st.gate.queue.front().map(|e| e.kind) {
            match front_kind {
                GateWaitKind::Writer => {
                    if st.gate.active_readers == 0 && !st.gate.active_writer {
                        if let Some(entry) = st.gate.queue.pop_front() {
                            st.gate.waiting_writers = st.gate.waiting_writers.saturating_sub(1);
                            st.gate.active_writer = true;
                            self.admit_entry_locked(st, entry, 0);
                        }
                    }
                    break;
                }
                GateWaitKind::Reader => {
                    if !st.gate.active_writer {
                        if let Some(entry) = st.gate.queue.pop_front() {
                            st.gate.active_readers += 1;
                            self.admit_entry_locked(st, entry, 0);
                        }
                    } else {
                        break;
                    }
                }
            }
        }
    }

    /// Admits `entry` immediately if gate invariants allow, or queues it without blocking.
    ///
    /// Rejects excess traffic with JSON-RPC `-32000` before queueing so host memory stays bounded
    /// without ever dropping lifecycle events from `HostState::events`.
    fn enqueue_or_admit(&self, entry: QueuedGateEntry) {
        let busy_send: Option<(Arc<SessionHandle>, Value)> = {
            let mut st = crate::lock_unpoisoned(&self.state);
            if st.stopping {
                return;
            }
            let session_inflight = st
                .wire_to_req
                .keys()
                .filter(|(sid, _)| *sid == entry.session_id)
                .count()
                .saturating_add(
                    st.gate
                        .queue
                        .iter()
                        .filter(|e| e.session_id == entry.session_id)
                        .count(),
                );
            if session_inflight >= MAX_PENDING_REQUESTS_PER_SESSION {
                st.sessions
                    .get(&entry.session_id)
                    .cloned()
                    .map(|sess| (sess, entry.wire_id))
            } else {
                // Interactive transaction owner re-enters domain calls immediately without double-locking
                // and without being starved when other sessions fill `MAX_TOTAL_PENDING_REQUESTS`.
                if matches!(entry.op, QueuedGateOp::Domain { .. }) {
                    if let Some((owner_sid, tx_id)) = st.gate.tx_owner {
                        if owner_sid == entry.session_id {
                            st.gate.tx_last_activity = Some(Instant::now());
                            self.admit_entry_locked(&mut st, entry, tx_id);
                            return;
                        }
                    }
                }
                let total_inflight = st.pending.len().saturating_add(st.gate.queue.len());
                if total_inflight >= MAX_TOTAL_PENDING_REQUESTS {
                    st.sessions
                        .get(&entry.session_id)
                        .cloned()
                        .map(|sess| (sess, entry.wire_id))
                } else {
                    match entry.kind {
                        GateWaitKind::Reader => {
                            if !st.gate.active_writer
                                && st.gate.waiting_writers == 0
                                && st.gate.queue.is_empty()
                            {
                                st.gate.active_readers += 1;
                                self.admit_entry_locked(&mut st, entry, 0);
                            } else {
                                st.gate.queue.push_back(entry);
                            }
                        }
                        GateWaitKind::Writer => {
                            if st.gate.active_readers == 0
                                && !st.gate.active_writer
                                && st.gate.queue.is_empty()
                            {
                                st.gate.active_writer = true;
                                self.admit_entry_locked(&mut st, entry, 0);
                            } else {
                                st.gate.waiting_writers += 1;
                                st.gate.queue.push_back(entry);
                            }
                        }
                    }
                    None
                }
            }
        };
        if let Some((sess, wire_id)) = busy_send {
            let _ = sess.send_response_err(
                &wire_id,
                -32000,
                "Server busy: too many pending requests",
                None,
            );
        }
    }

    /// Releases one active reader slot and admits eligible queued operations under `st`.
    fn release_reader_locked(&self, st: &mut HostState) {
        st.gate.active_readers = st.gate.active_readers.saturating_sub(1);
        self.admit_queued_locked(st);
    }

    /// Releases the exclusive writer slot, clears interactive transaction state, and admits waiters.
    fn release_writer_locked(&self, st: &mut HostState) {
        st.gate.active_writer = false;
        st.gate.tx_owner = None;
        st.gate.tx_last_activity = None;
        st.gate.deferred_auto_rollback = None;
        self.admit_queued_locked(st);
    }

    /// Finalizes a pending host callback, advances any batch transaction, releases gate slots,
    /// and transmits resulting JSON-RPC frames after dropping [`Self::state`].
    fn complete_request(&self, req_id: u64, result: ReplyResult<'_>) -> Result<(), CoreError> {
        // Defer wire sends until after releasing the state mutex so slow guest pipes never
        // stall event polling or invert `state` -> `writer` lock ordering.
        let mut wire_sends: Vec<(Arc<SessionHandle>, WireSend)> = Vec::new();
        {
            let mut st = crate::lock_unpoisoned(&self.state);
            let action = st.pending.remove(&req_id).ok_or_else(|| {
                CoreError::NotFound(format!("unknown or completed req_id {req_id}"))
            })?;
            // Clean up reverse wire_id map entry if present (used by `$/cancelRequest`).
            let stale_keys: Vec<(u64, String)> = st
                .wire_to_req
                .iter()
                .filter(|(_, &v)| v == req_id)
                .map(|(k, _)| k.clone())
                .collect();
            for k in stale_keys {
                st.wire_to_req.remove(&k);
            }

            match action {
                PendingAction::Normal {
                    session_id,
                    wire_id,
                    is_query,
                    in_tx,
                    holds_writer,
                    ..
                } => {
                    // Calls inside an interactive transaction keep `active_writer` held and
                    // refresh idle-timeout activity instead of releasing the gate here.
                    if !in_tx {
                        if holds_writer {
                            self.release_writer_locked(&mut st);
                        } else if is_query {
                            self.release_reader_locked(&mut st);
                        }
                    } else if st.gate.tx_owner.is_some_and(|(sid, _)| sid == session_id) {
                        st.gate.tx_last_activity = Some(Instant::now());
                    } else if let Some((def_sid, def_tx_id)) = st.gate.deferred_auto_rollback {
                        if def_sid == session_id {
                            let still_inflight = st.pending.values().any(|act| {
                                matches!(
                                    act,
                                    PendingAction::Normal {
                                        session_id: s,
                                        in_tx: true,
                                        ..
                                    } if *s == session_id
                                )
                            });
                            if !still_inflight {
                                st.gate.deferred_auto_rollback = None;
                                let rb_req = alloc_req_id(&mut st);
                                st.pending.insert(rb_req, PendingAction::AutoRollback);
                                self.push_event_locked(
                                    &mut st,
                                    HostEvent::TxRollback {
                                        req_id: rb_req,
                                        tx_id: def_tx_id,
                                        session_id,
                                    },
                                );
                            }
                        }
                    }
                    if let Some(sess) = st.sessions.get(&session_id).cloned() {
                        wire_sends.push((sess, WireSend::from_result(wire_id, result)));
                    }
                }
                PendingAction::TxBegin {
                    session_id,
                    wire_id,
                    tx_id,
                } => match result {
                    Ok(_) => {
                        if let Some(sess) = st
                            .sessions
                            .get(&session_id)
                            .cloned()
                            .filter(|_| !st.stopping)
                        {
                            st.gate.tx_owner = Some((session_id, tx_id));
                            st.gate.tx_last_activity = Some(Instant::now());
                            let body = format!(r#"{{"txId":{tx_id}}}"#).into_bytes();
                            wire_sends.push((sess, WireSend::Ok(wire_id, body)));
                        } else {
                            // Client disconnected (or host began stopping) before TX_BEGIN
                            // completed: keep `active_writer` held and synthesize rollback now.
                            let rb_req = alloc_req_id(&mut st);
                            st.pending.insert(rb_req, PendingAction::AutoRollback);
                            self.push_event_locked(
                                &mut st,
                                HostEvent::TxRollback {
                                    req_id: rb_req,
                                    tx_id,
                                    session_id,
                                },
                            );
                        }
                    }
                    Err((code, msg, data)) => {
                        self.release_writer_locked(&mut st);
                        if let Some(sess) = st.sessions.get(&session_id).cloned() {
                            wire_sends.push((
                                sess,
                                WireSend::Err(
                                    wire_id,
                                    code,
                                    msg.to_string(),
                                    data.map(<[u8]>::to_vec),
                                ),
                            ));
                        }
                    }
                },
                PendingAction::TxCommit {
                    session_id,
                    wire_id,
                } => {
                    self.release_writer_locked(&mut st);
                    if let Some(sess) = st.sessions.get(&session_id).cloned() {
                        wire_sends.push((sess, WireSend::from_result(wire_id, result)));
                    }
                }
                PendingAction::TxRollback {
                    session_id,
                    wire_id,
                } => {
                    self.release_writer_locked(&mut st);
                    if let Some(sess) = st.sessions.get(&session_id).cloned() {
                        wire_sends.push((sess, WireSend::from_result(wire_id, result)));
                    }
                }
                PendingAction::AutoRollback => {
                    // Only release the writer gate once the host acknowledges rollback completion.
                    self.release_writer_locked(&mut st);
                }
                PendingAction::BatchBegin { batch_id } => {
                    self.advance_batch_after_begin(&mut st, batch_id, result, &mut wire_sends);
                }
                PendingAction::BatchCommand { batch_id, index } => {
                    self.advance_batch_after_command(&mut st, batch_id, index, result);
                }
                PendingAction::BatchCommit { batch_id } => {
                    if let Some(batch) = st.batches.remove(&batch_id) {
                        self.release_writer_locked(&mut st);
                        if let Some(sess) = st.sessions.get(&batch.session_id).cloned() {
                            match result {
                                Ok(_) => {
                                    let body =
                                        serde_json::to_vec(&json!({ "results": batch.results }))
                                            .unwrap_or_else(|_| b"{}".to_vec());
                                    wire_sends.push((sess, WireSend::Ok(batch.wire_id, body)));
                                }
                                Err((_, msg, data)) => {
                                    wire_sends.push((
                                        sess,
                                        WireSend::Err(
                                            batch.wire_id,
                                            rpc_code::TRANSACTION_ABORTED,
                                            msg.to_string(),
                                            data.map(<[u8]>::to_vec),
                                        ),
                                    ));
                                }
                            }
                        }
                    }
                }
                PendingAction::BatchRollback { batch_id } => {
                    if let Some(batch) = st.batches.remove(&batch_id) {
                        self.release_writer_locked(&mut st);
                        if let Some(sess) = st.sessions.get(&batch.session_id).cloned() {
                            // Report cancellation only when no command error preceded it.
                            let code = if batch.cancelled && batch.failed_index.is_none() {
                                rpc_code::OPERATION_CANCELLED
                            } else {
                                rpc_code::TRANSACTION_ABORTED
                            };
                            let mut err_data = serde_json::Map::new();
                            if let Some(idx) = batch.failed_index {
                                err_data.insert("failedIndex".to_string(), json!(idx));
                            }
                            if let Some(method) = batch.failed_method {
                                err_data.insert("method".to_string(), json!(method));
                            }
                            err_data.insert("causeCode".to_string(), json!(batch.failed_code));
                            err_data
                                .insert("causeMessage".to_string(), json!(batch.failed_message));
                            if let Some(bytes) = batch.failed_data {
                                if let Ok(v) = serde_json::from_slice::<Value>(&bytes) {
                                    err_data.insert("cause".to_string(), v);
                                }
                            }
                            let data_bytes = serde_json::to_vec(&Value::Object(err_data)).ok();
                            wire_sends.push((
                                sess,
                                WireSend::Err(
                                    batch.wire_id,
                                    code,
                                    "batch transaction rolled back".to_string(),
                                    data_bytes,
                                ),
                            ));
                        }
                    }
                }
            }
        }

        // Send all queued responses with `HostShared::state` unlocked; ignore closed sockets.
        for (sess, msg) in wire_sends {
            match msg {
                WireSend::Ok(id, body) => {
                    let _ = sess.send_response_ok(&id, &body);
                }
                WireSend::Err(id, code, message, data) => {
                    let _ = sess.send_response_err(&id, code, &message, data.as_deref());
                }
            }
        }
        Ok(())
    }

    /// Transitions a batch transaction after its initial `TxBegin` callback completes.
    ///
    /// Propagates begin errors directly, triggers rollback if cancelled or empty, or queues
    /// command index `0`.
    fn advance_batch_after_begin(
        &self,
        st: &mut HostState,
        batch_id: u64,
        result: ReplyResult<'_>,
        wire_sends: &mut Vec<(Arc<SessionHandle>, WireSend)>,
    ) {
        if let Err((code, msg, data)) = result {
            if let Some(batch) = st.batches.remove(&batch_id) {
                self.release_writer_locked(st);
                if let Some(sess) = st.sessions.get(&batch.session_id).cloned() {
                    wire_sends.push((
                        sess,
                        WireSend::Err(
                            batch.wire_id,
                            code,
                            msg.to_string(),
                            data.map(<[u8]>::to_vec),
                        ),
                    ));
                }
            }
            return;
        }
        let next_event = {
            let Some(batch) = st.batches.get(&batch_id) else {
                return;
            };
            if batch.cancelled || batch.commands.is_empty() {
                None
            } else {
                Some((
                    batch.session_id,
                    batch.tx_id,
                    batch.commands[0].method.clone(),
                    batch.commands[0].params_bytes.clone(),
                ))
            }
        };
        let Some((session_id, tx_id, method, payload_json)) = next_event else {
            let (session_id, tx_id) = {
                let Some(b) = st.batches.get(&batch_id) else {
                    return;
                };
                (b.session_id, b.tx_id)
            };
            let req_id = alloc_req_id(st);
            st.pending
                .insert(req_id, PendingAction::BatchRollback { batch_id });
            self.push_event_locked(
                st,
                HostEvent::TxRollback {
                    req_id,
                    tx_id,
                    session_id,
                },
            );
            return;
        };
        let req_id = alloc_req_id(st);
        st.pending
            .insert(req_id, PendingAction::BatchCommand { batch_id, index: 0 });
        self.push_event_locked(
            st,
            HostEvent::Request {
                req_id,
                tx_id,
                session_id,
                is_query: false,
                method,
                payload_json,
            },
        );
    }

    /// Transitions a batch transaction after command `index` completes.
    ///
    /// Appends the result and queues either the next command, `TxCommit`, or `TxRollback`
    /// on failure/cancellation while keeping the exclusive writer gate held throughout.
    fn advance_batch_after_command(
        &self,
        st: &mut HostState,
        batch_id: u64,
        index: usize,
        result: ReplyResult<'_>,
    ) {
        /// Next host event chosen after recording the outcome of one batch step.
        enum NextStep {
            /// Dispatch the subsequent command in the batch.
            Command {
                /// Owning guest session ID.
                session_id: u64,
                /// Active batch transaction ID.
                tx_id: u64,
                /// Index of the next command to run.
                next_idx: usize,
                /// Schema method name for the next command.
                method: String,
                /// Serialized JSON parameters for the next command.
                params: Vec<u8>,
            },
            /// All commands succeeded; request host commit.
            Commit {
                /// Owning guest session ID.
                session_id: u64,
                /// Active batch transaction ID.
                tx_id: u64,
            },
            /// A command failed or the batch was cancelled; request host rollback.
            Rollback {
                /// Owning guest session ID.
                session_id: u64,
                /// Active batch transaction ID.
                tx_id: u64,
            },
        }
        let step = {
            let Some(batch) = st.batches.get_mut(&batch_id) else {
                return;
            };
            match result {
                Ok(bytes) => {
                    let val = if bytes.is_empty() {
                        Value::Null
                    } else {
                        serde_json::from_slice(bytes).unwrap_or(Value::Null)
                    };
                    batch.results.push(val);
                    if batch.cancelled {
                        batch.failed_code = rpc_code::OPERATION_CANCELLED;
                        batch.failed_message = "batch transaction cancelled".to_string();
                        NextStep::Rollback {
                            session_id: batch.session_id,
                            tx_id: batch.tx_id,
                        }
                    } else if index + 1 < batch.commands.len() {
                        let next_cmd = &batch.commands[index + 1];
                        NextStep::Command {
                            session_id: batch.session_id,
                            tx_id: batch.tx_id,
                            next_idx: index + 1,
                            method: next_cmd.method.clone(),
                            params: next_cmd.params_bytes.clone(),
                        }
                    } else {
                        NextStep::Commit {
                            session_id: batch.session_id,
                            tx_id: batch.tx_id,
                        }
                    }
                }
                Err((code, msg, data)) => {
                    // Capture original error metadata so `BatchRollback` can report it under
                    // `TRANSACTION_ABORTED` once the host finishes rolling back.
                    batch.failed_index = Some(index);
                    batch.failed_method = batch.commands.get(index).map(|c| c.method.clone());
                    batch.failed_code = code;
                    batch.failed_message = msg.to_string();
                    batch.failed_data = data.map(<[u8]>::to_vec);
                    NextStep::Rollback {
                        session_id: batch.session_id,
                        tx_id: batch.tx_id,
                    }
                }
            }
        };

        let req_id = alloc_req_id(st);
        match step {
            NextStep::Command {
                session_id,
                tx_id,
                next_idx,
                method,
                params,
            } => {
                st.pending.insert(
                    req_id,
                    PendingAction::BatchCommand {
                        batch_id,
                        index: next_idx,
                    },
                );
                self.push_event_locked(
                    st,
                    HostEvent::Request {
                        req_id,
                        tx_id,
                        session_id,
                        is_query: false,
                        method,
                        payload_json: params,
                    },
                );
            }
            NextStep::Commit { session_id, tx_id } => {
                st.pending
                    .insert(req_id, PendingAction::BatchCommit { batch_id });
                self.push_event_locked(
                    st,
                    HostEvent::TxCommit {
                        req_id,
                        tx_id,
                        session_id,
                    },
                );
            }
            NextStep::Rollback { session_id, tx_id } => {
                st.pending
                    .insert(req_id, PendingAction::BatchRollback { batch_id });
                self.push_event_locked(
                    st,
                    HostEvent::TxRollback {
                        req_id,
                        tx_id,
                        session_id,
                    },
                );
            }
        }
    }

    /// Removes a disconnected session, cancels any owned batches, purges queued gate requests,
    /// synthesizes (or defers) rollback for an active interactive transaction, and releases SHM leases.
    fn cleanup_session(&self, session_id: u64) {
        let mut rollback_needed: Option<(u64, u64)> = None;
        let mut was_authenticated = false;
        {
            let mut st = crate::lock_unpoisoned(&self.state);
            if let Some(sess) = st.sessions.remove(&session_id) {
                if sess.authenticated.load(Ordering::Acquire) {
                    was_authenticated = true;
                    st.authenticated_count = st.authenticated_count.saturating_sub(1);
                } else {
                    st.unauthenticated_count = st.unauthenticated_count.saturating_sub(1);
                }
            }
            let keys: Vec<(u64, String)> = st
                .wire_to_req
                .keys()
                .filter(|(sid, _)| *sid == session_id)
                .cloned()
                .collect();
            for k in keys {
                st.wire_to_req.remove(&k);
            }
            // Drop any queued gate entries belonging to the disconnected session before waking others.
            let mut removed_writers = 0usize;
            st.gate.queue.retain(|e| {
                if e.session_id == session_id {
                    if e.kind == GateWaitKind::Writer {
                        removed_writers += 1;
                    }
                    false
                } else {
                    true
                }
            });
            st.gate.waiting_writers = st.gate.waiting_writers.saturating_sub(removed_writers);

            if let Some((owner_sid, tx_id)) = st.gate.tx_owner {
                if owner_sid == session_id && !st.stopping {
                    // Clear `tx_owner` immediately so no further session calls can re-enter,
                    // while leaving `active_writer` held until rollback completes.
                    st.gate.tx_owner = None;
                    st.gate.tx_last_activity = None;
                    let has_inflight_tx = st.pending.values().any(|act| {
                        matches!(
                            act,
                            PendingAction::Normal {
                                session_id: s,
                                in_tx: true,
                                ..
                            } if *s == session_id
                        )
                    });
                    if has_inflight_tx {
                        // Defer `TxRollback` until in-flight `in_tx` commands complete on the host.
                        st.gate.deferred_auto_rollback = Some((session_id, tx_id));
                    } else {
                        let rb_req = alloc_req_id(&mut st);
                        st.pending.insert(rb_req, PendingAction::AutoRollback);
                        rollback_needed = Some((rb_req, tx_id));
                    }
                }
            }
            for batch in st.batches.values_mut() {
                if batch.session_id == session_id {
                    batch.cancelled = true;
                }
            }
            // Emit `SessionClosed` only for authenticated sessions so unauthenticated floods
            // cannot pollute the host event queue.
            if was_authenticated {
                self.push_event_locked(&mut st, HostEvent::SessionClosed { session_id });
            }
            if let Some((rb_req, tx_id)) = rollback_needed {
                self.push_event_locked(
                    &mut st,
                    HostEvent::TxRollback {
                        req_id: rb_req,
                        tx_id,
                        session_id,
                    },
                );
            }
            self.admit_queued_locked(&mut st);
        }
        // Release session-owned SHM leases outside `HostShared::state`; existing host pins
        // keep their underlying OS mappings alive via `Arc<MappedRegion>`.
        let _ = self.shm.release_session_leases(session_id);
    }

    /// Parses and routes one incoming JSON-RPC frame for `session_id`.
    ///
    /// Returns `false` when the connection must be closed (failed handshake or unauthenticated call).
    fn handle_session_message(
        self: &Arc<Self>,
        session_id: u64,
        session: &Arc<SessionHandle>,
        raw_frame: &[u8],
    ) -> bool {
        let msg: Value = match serde_json::from_slice(raw_frame) {
            Ok(v) => v,
            Err(e) => {
                let _ = session.send_response_err(
                    &Value::Null,
                    rpc_code::PARSE_ERROR,
                    &format!("invalid JSON: {e}"),
                    None,
                );
                // Disconnect unauthenticated peers immediately on malformed JSON to curb pre-auth abuse.
                return session.authenticated.load(Ordering::Acquire);
            }
        };

        let Some(method) = msg.get("method").and_then(Value::as_str) else {
            if !session.authenticated.load(Ordering::Acquire) {
                let wire_id = msg.get("id").cloned().unwrap_or(Value::Null);
                let _ = session.send_response_err(
                    &wire_id,
                    rpc_code::INVALID_REQUEST,
                    "missing or non-string method",
                    None,
                );
                return false;
            }
            return true;
        };
        let wire_id = msg.get("id").cloned();
        let params = msg.get("params").cloned().unwrap_or(Value::Null);

        if method == "rpc.handshake" {
            return self.handle_handshake(session, wire_id, &params);
        }

        if !session.authenticated.load(Ordering::SeqCst) {
            if let Some(id) = wire_id {
                let _ = session.send_response_err(
                    &id,
                    rpc_code::UNAUTHORIZED,
                    "rpc.handshake required before calling methods",
                    None,
                );
            }
            return false;
        }

        if method == "$/cancelRequest" {
            self.handle_cancel(session_id, &params);
            return true;
        }

        let Some(id) = wire_id else {
            // Notifications other than $/cancelRequest are ignored.
            return true;
        };

        match method {
            "rpc.ping" => {
                let res = json!({
                    "protocolVersion": PROTOCOL_VERSION,
                    "packageName": self.schema.package_name,
                    "hostPid": std::process::id(),
                    "windowTitle": self.config.window_title,
                });
                let _ = session.send_json(&json!({
                    "jsonrpc": "2.0",
                    "id": id,
                    "result": res,
                }));
            }
            "rpc.schema" => {
                let parsed: Value =
                    serde_json::from_str(&self.schema_json_compact).unwrap_or(Value::Null);
                let _ = session.send_json(&json!({
                    "jsonrpc": "2.0",
                    "id": id,
                    "result": parsed,
                }));
            }
            "rpc.shm.alloc" => {
                self.handle_shm_alloc(session_id, session, id, &params);
            }
            "rpc.shm.release" => {
                self.handle_shm_release(session_id, session, id, &params);
            }
            "rpc.tx.begin" => {
                self.dispatch_tx_begin(session_id, session, id, &params);
            }
            "rpc.tx.commit" => {
                self.dispatch_tx_end(session_id, session, id, true);
            }
            "rpc.tx.rollback" => {
                self.dispatch_tx_end(session_id, session, id, false);
            }
            "rpc.batch_transaction" => {
                self.dispatch_batch_transaction(session_id, session, id, &params);
            }
            _ => {
                self.dispatch_domain_method(session_id, session, id, method, &params);
            }
        }
        true
    }

    /// Validates the guest's `rpc.handshake` token and `protocolVersion`, then promotes the session.
    ///
    /// Returns `false` on missing `id`, token/version mismatch, or session cap exhaustion so the
    /// caller closes the socket. Duplicate handshakes on authenticated sessions return an error
    /// while keeping the session open.
    fn handle_handshake(
        &self,
        session: &Arc<SessionHandle>,
        wire_id: Option<Value>,
        params: &Value,
    ) -> bool {
        let Some(id) = wire_id else {
            return false;
        };
        if session.authenticated.load(Ordering::Acquire) {
            let _ = session.send_response_err(
                &id,
                rpc_code::INVALID_REQUEST,
                "rpc.handshake already completed",
                None,
            );
            return true;
        }
        let token = params.get("token").and_then(Value::as_str).unwrap_or("");
        if !security::constant_time_eq(&self.auth_token, token) {
            let _ = session.send_response_err(
                &id,
                rpc_code::UNAUTHORIZED,
                "invalid authentication token",
                None,
            );
            return false;
        }
        if params.get("protocolVersion").and_then(Value::as_str) != Some(PROTOCOL_VERSION) {
            let _ = session.send_response_err(
                &id,
                rpc_code::INVALID_PARAMS,
                &format!("unsupported or missing protocolVersion (expected '{PROTOCOL_VERSION}')"),
                None,
            );
            return false;
        }
        let client_name = params
            .get("clientName")
            .and_then(Value::as_str)
            .map(|s| s.chars().take(256).collect::<String>());
        let client_pid = params
            .get("clientPid")
            .and_then(Value::as_u64)
            .and_then(|p| u32::try_from(p).ok())
            .unwrap_or(0);
        {
            let mut st = crate::lock_unpoisoned(&self.state);
            if st.stopping {
                return false;
            }
            if session.authenticated.load(Ordering::Acquire) {
                drop(st);
                let _ = session.send_response_err(
                    &id,
                    rpc_code::INVALID_REQUEST,
                    "rpc.handshake already completed",
                    None,
                );
                return true;
            }
            if self.config.max_concurrent_sessions > 0
                && st.authenticated_count >= self.config.max_concurrent_sessions
            {
                drop(st);
                let _ = session.send_response_err(
                    &id,
                    rpc_code::UNAUTHORIZED,
                    "maximum concurrent sessions reached",
                    None,
                );
                return false;
            }
            *crate::lock_unpoisoned(&session.client_name) = client_name;
            session.client_pid.store(client_pid, Ordering::Release);
            st.unauthenticated_count = st.unauthenticated_count.saturating_sub(1);
            st.authenticated_count += 1;
            session.authenticated.store(true, Ordering::Release);
        }
        let _ = session.send_json(&json!({
            "jsonrpc": "2.0",
            "id": id,
            "result": {
                "protocolVersion": PROTOCOL_VERSION,
                "packageName": self.schema.package_name,
                "hostPid": std::process::id(),
                "windowTitle": self.config.window_title,
            },
        }));
        true
    }

    /// Handles a `$/cancelRequest` notification for either an in-flight request or a request
    /// still waiting in [`GateState::queue`].
    fn handle_cancel(&self, session_id: u64, params: &Value) {
        let Some(target_id) = params.get("id") else {
            return;
        };
        let key_str = wire_id_key(target_id);
        let key = (session_id, key_str.clone());
        let queued_cancel: Option<(Arc<SessionHandle>, Value)> = {
            let mut st = crate::lock_unpoisoned(&self.state);
            if let Some(&req_id) = st.wire_to_req.get(&key) {
                if let Some(
                    PendingAction::BatchBegin { batch_id }
                    | PendingAction::BatchCommand { batch_id, .. },
                ) = st.pending.get(&req_id)
                {
                    let bid = *batch_id;
                    if let Some(b) = st.batches.get_mut(&bid) {
                        b.cancelled = true;
                    }
                }
                self.push_event_locked(
                    &mut st,
                    HostEvent::Cancel {
                        target_req_id: req_id,
                        session_id,
                    },
                );
                None
            } else if let Some(pos) = st
                .gate
                .queue
                .iter()
                .position(|e| e.session_id == session_id && e.wire_key == key_str)
            {
                st.gate.queue.remove(pos).and_then(|entry| {
                    if entry.kind == GateWaitKind::Writer {
                        st.gate.waiting_writers = st.gate.waiting_writers.saturating_sub(1);
                    }
                    self.admit_queued_locked(&mut st);
                    st.sessions
                        .get(&session_id)
                        .cloned()
                        .map(|sess| (sess, entry.wire_id))
                })
            } else {
                None
            }
        };
        if let Some((sess, wire_id)) = queued_cancel {
            let _ = sess.send_response_err(
                &wire_id,
                rpc_code::OPERATION_CANCELLED,
                "request cancelled",
                None,
            );
        }
    }

    /// Allocates a session-owned shared-memory blob or tensor for `rpc.shm.alloc`.
    ///
    /// Drops the returned `ShmPin` immediately; lease lifetime is governed by `ShmArena`
    /// ownership until explicit `rpc.shm.release`, host release, or session disconnect.
    fn handle_shm_alloc(
        &self,
        session_id: u64,
        session: &Arc<SessionHandle>,
        wire_id: Value,
        params: &Value,
    ) {
        let kind = params.get("kind").and_then(Value::as_str).unwrap_or("blob");
        let read_only = params
            .get("readOnly")
            .and_then(Value::as_bool)
            .unwrap_or(false);
        match kind {
            "blob" => {
                let Some(byte_len) = params.get("byteLength").and_then(Value::as_u64) else {
                    let _ = session.send_response_err(
                        &wire_id,
                        rpc_code::INVALID_PARAMS,
                        "rpc.shm.alloc blob requires 'byteLength'",
                        None,
                    );
                    return;
                };
                let Ok(byte_len_usize) = usize::try_from(byte_len) else {
                    let _ = session.send_response_err(
                        &wire_id,
                        rpc_code::SHARED_MEMORY_ERROR,
                        "byteLength overflows platform usize",
                        None,
                    );
                    return;
                };
                match self
                    .shm
                    .alloc_blob(byte_len_usize, read_only, Some(session_id))
                {
                    Ok((desc, _pin)) => {
                        let _ = session.send_json(&json!({
                            "jsonrpc": "2.0",
                            "id": wire_id,
                            "result": desc,
                        }));
                    }
                    Err(e) => {
                        let _ = session.send_response_err(
                            &wire_id,
                            rpc_code::SHARED_MEMORY_ERROR,
                            &e.to_string(),
                            None,
                        );
                    }
                }
            }
            "tensor" => {
                let Some(dtype_str) = params.get("dtype").and_then(Value::as_str) else {
                    let _ = session.send_response_err(
                        &wire_id,
                        rpc_code::INVALID_PARAMS,
                        "rpc.shm.alloc tensor requires 'dtype'",
                        None,
                    );
                    return;
                };
                let dtype = match DType::parse(dtype_str) {
                    Ok(d) => d,
                    Err(e) => {
                        let _ = session.send_response_err(
                            &wire_id,
                            rpc_code::INVALID_PARAMS,
                            &e.to_string(),
                            None,
                        );
                        return;
                    }
                };
                let Some(shape_arr) = params.get("shape").and_then(Value::as_array) else {
                    let _ = session.send_response_err(
                        &wire_id,
                        rpc_code::INVALID_PARAMS,
                        "rpc.shm.alloc tensor requires 'shape' array",
                        None,
                    );
                    return;
                };
                let mut shape = Vec::with_capacity(shape_arr.len());
                for v in shape_arr {
                    match v.as_i64() {
                        Some(d) => shape.push(d),
                        None => {
                            let _ = session.send_response_err(
                                &wire_id,
                                rpc_code::INVALID_PARAMS,
                                "shape dimensions must be integers",
                                None,
                            );
                            return;
                        }
                    }
                }
                match self
                    .shm
                    .alloc_tensor(dtype, &shape, read_only, Some(session_id))
                {
                    Ok((desc, _pin)) => {
                        let _ = session.send_json(&json!({
                            "jsonrpc": "2.0",
                            "id": wire_id,
                            "result": desc,
                        }));
                    }
                    Err(e) => {
                        let _ = session.send_response_err(
                            &wire_id,
                            rpc_code::SHARED_MEMORY_ERROR,
                            &e.to_string(),
                            None,
                        );
                    }
                }
            }
            other => {
                let _ = session.send_response_err(
                    &wire_id,
                    rpc_code::INVALID_PARAMS,
                    &format!("unsupported shm alloc kind '{other}'"),
                    None,
                );
            }
        }
    }

    /// Handles `rpc.shm.release`, enforcing that guests can only release leases they own.
    fn handle_shm_release(
        &self,
        session_id: u64,
        session: &Arc<SessionHandle>,
        wire_id: Value,
        params: &Value,
    ) {
        let Some(lease_id) = params.get("leaseId").and_then(Value::as_str) else {
            let _ = session.send_response_err(
                &wire_id,
                rpc_code::INVALID_PARAMS,
                "rpc.shm.release requires 'leaseId'",
                None,
            );
            return;
        };
        match self.shm.release_lease_for_session(lease_id, session_id) {
            Ok(released) => {
                let _ = session.send_json(&json!({
                    "jsonrpc": "2.0",
                    "id": wire_id,
                    "result": { "released": released },
                }));
            }
            Err(e) => {
                let _ = session.send_response_err(
                    &wire_id,
                    rpc_code::SHARED_MEMORY_ERROR,
                    &e.to_string(),
                    None,
                );
            }
        }
    }

    /// Begins an interactive transaction by acquiring the exclusive writer gate and emitting
    /// [`HostEvent::TxBegin`]; rejects nested interactive transactions from the same session.
    fn dispatch_tx_begin(
        &self,
        session_id: u64,
        session: &Arc<SessionHandle>,
        wire_id: Value,
        params: &Value,
    ) {
        {
            let st = crate::lock_unpoisoned(&self.state);
            if st.gate.tx_owner.is_some_and(|(sid, _)| sid == session_id) {
                drop(st);
                let _ = session.send_response_err(
                    &wire_id,
                    rpc_code::TRANSACTION_ABORTED,
                    "nested interactive transactions are not allowed",
                    None,
                );
                return;
            }
        }
        let label = params
            .get("label")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string();
        let wire_key = wire_id_key(&wire_id);
        self.enqueue_or_admit(QueuedGateEntry {
            session_id,
            wire_id,
            wire_key,
            kind: GateWaitKind::Writer,
            op: QueuedGateOp::TxBegin { label },
        });
    }

    /// Ends the caller's interactive transaction with `TxCommit` (`is_commit = true`) or `TxRollback`.
    ///
    /// Clears `tx_owner` before emitting the event so subsequent calls cannot re-enter, while
    /// leaving `active_writer` held until [`Self::complete_request`] processes the host reply.
    fn dispatch_tx_end(
        &self,
        session_id: u64,
        session: &Arc<SessionHandle>,
        wire_id: Value,
        is_commit: bool,
    ) {
        let mut st = crate::lock_unpoisoned(&self.state);
        let Some((owner_sid, tx_id)) = st.gate.tx_owner else {
            drop(st);
            let _ = session.send_response_err(
                &wire_id,
                rpc_code::TRANSACTION_ABORTED,
                "no active interactive transaction",
                None,
            );
            return;
        };
        if owner_sid != session_id {
            drop(st);
            let _ = session.send_response_err(
                &wire_id,
                rpc_code::TRANSACTION_ABORTED,
                "active transaction belongs to another session",
                None,
            );
            return;
        }
        st.gate.tx_owner = None;
        st.gate.tx_last_activity = None;
        let req_id = alloc_req_id(&mut st);
        st.wire_to_req
            .insert((session_id, wire_id_key(&wire_id)), req_id);
        if is_commit {
            st.pending.insert(
                req_id,
                PendingAction::TxCommit {
                    session_id,
                    wire_id,
                },
            );
            self.push_event_locked(
                &mut st,
                HostEvent::TxCommit {
                    req_id,
                    tx_id,
                    session_id,
                },
            );
        } else {
            st.pending.insert(
                req_id,
                PendingAction::TxRollback {
                    session_id,
                    wire_id,
                },
            );
            self.push_event_locked(
                &mut st,
                HostEvent::TxRollback {
                    req_id,
                    tx_id,
                    session_id,
                },
            );
        }
    }

    /// Validates and starts an atomic `rpc.batch_transaction` under the exclusive writer gate.
    ///
    /// Rejects execution inside an active interactive transaction and rejects query methods
    /// inside `commands`; empty batches succeed immediately without touching the gate.
    fn dispatch_batch_transaction(
        &self,
        session_id: u64,
        session: &Arc<SessionHandle>,
        wire_id: Value,
        params: &Value,
    ) {
        {
            let st = crate::lock_unpoisoned(&self.state);
            if st.gate.tx_owner.is_some_and(|(sid, _)| sid == session_id) {
                drop(st);
                let _ = session.send_response_err(
                    &wire_id,
                    rpc_code::TRANSACTION_ABORTED,
                    "cannot run batch transaction inside an interactive transaction",
                    None,
                );
                return;
            }
        }
        let label = params
            .get("label")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string();
        let Some(cmd_arr) = params.get("commands").and_then(Value::as_array) else {
            let _ = session.send_response_err(
                &wire_id,
                rpc_code::INVALID_PARAMS,
                "rpc.batch_transaction requires 'commands' array",
                None,
            );
            return;
        };

        let mut commands = Vec::with_capacity(cmd_arr.len());
        for entry in cmd_arr {
            let Some(m_name) = entry.get("method").and_then(Value::as_str) else {
                let _ = session.send_response_err(
                    &wire_id,
                    rpc_code::INVALID_PARAMS,
                    "each batch entry requires 'method'",
                    None,
                );
                return;
            };
            let Some(m_ir) = self.schema.find_method(m_name) else {
                let _ = session.send_response_err(
                    &wire_id,
                    rpc_code::METHOD_NOT_FOUND,
                    &format!("unknown method '{m_name}'"),
                    None,
                );
                return;
            };
            if m_ir.kind != MethodKindIr::Command {
                let _ = session.send_response_err(
                    &wire_id,
                    rpc_code::TRANSACTION_ABORTED,
                    &format!("query '{m_name}' is not allowed in batch transaction"),
                    None,
                );
                return;
            }
            let raw_params = entry.get("params").unwrap_or(&Value::Null);
            let norm_params = match self.schema.validate_and_normalize_params(m_ir, raw_params) {
                Ok(v) => v,
                Err(msg) => {
                    let _ = session.send_response_err(
                        &wire_id,
                        rpc_code::INVALID_PARAMS,
                        &format!("batch command '{m_name}': {msg}"),
                        None,
                    );
                    return;
                }
            };
            let p_bytes = serde_json::to_vec(&norm_params).unwrap_or_else(|_| b"{}".to_vec());
            commands.push(BatchCommand {
                method: m_name.to_string(),
                params_bytes: p_bytes,
            });
        }

        if commands.is_empty() {
            let _ = session.send_json(&json!({
                "jsonrpc": "2.0",
                "id": wire_id,
                "result": { "results": [] },
            }));
            return;
        }

        let wire_key = wire_id_key(&wire_id);
        self.enqueue_or_admit(QueuedGateEntry {
            session_id,
            wire_id,
            wire_key,
            kind: GateWaitKind::Writer,
            op: QueuedGateOp::Batch { label, commands },
        });
    }

    /// Routes a schema-declared query or command through the non-blocking reader/writer gate.
    fn dispatch_domain_method(
        &self,
        session_id: u64,
        session: &Arc<SessionHandle>,
        wire_id: Value,
        method: &str,
        params: &Value,
    ) {
        let Some(m_ir) = self.schema.find_method(method) else {
            let _ = session.send_response_err(
                &wire_id,
                rpc_code::METHOD_NOT_FOUND,
                &format!("unknown method '{method}'"),
                None,
            );
            return;
        };
        let is_query = m_ir.kind == MethodKindIr::Query;
        let norm_params = match self.schema.validate_and_normalize_params(m_ir, params) {
            Ok(v) => v,
            Err(msg) => {
                let _ = session.send_response_err(&wire_id, rpc_code::INVALID_PARAMS, &msg, None);
                return;
            }
        };
        let payload_json = serde_json::to_vec(&norm_params).unwrap_or_else(|_| b"{}".to_vec());
        let wire_key = wire_id_key(&wire_id);
        self.enqueue_or_admit(QueuedGateEntry {
            session_id,
            wire_id,
            wire_key,
            kind: if is_query {
                GateWaitKind::Reader
            } else {
                GateWaitKind::Writer
            },
            op: QueuedGateOp::Domain {
                is_query,
                method: method.to_string(),
                payload_json,
            },
        });
    }
}

/// Deferred outgoing JSON-RPC response sent after releasing [`HostShared::state`].
enum WireSend {
    /// Success response containing `(wire_id, raw_result_json)`.
    Ok(Value, Vec<u8>),
    /// Error response containing `(wire_id, code, message, optional_raw_data_json)`.
    Err(Value, i32, String, Option<Vec<u8>>),
}

impl WireSend {
    /// Converts a borrowed [`ReplyResult`] into an owned wire response payload.
    fn from_result(id: Value, result: ReplyResult<'_>) -> Self {
        match result {
            Ok(bytes) => Self::Ok(id, bytes.to_vec()),
            Err((code, msg, data)) => {
                Self::Err(id, code, msg.to_string(), data.map(<[u8]>::to_vec))
            }
        }
    }
}

/// Allocates the next monotonic host-visible request identifier.
fn alloc_req_id(st: &mut HostState) -> u64 {
    let id = st.next_req_id;
    st.next_req_id += 1;
    id
}

/// Canonicalizes a JSON-RPC `id` value as a lookup key for [`HostState::wire_to_req`].
fn wire_id_key(v: &Value) -> String {
    serde_json::to_string(v).unwrap_or_default()
}

/// Core Poll-based Vivarium RPC host.
pub struct Host {
    /// Arc-shared runtime state, config, schema, SHM arena, and script supervisor.
    shared: Arc<HostShared>,
    /// Background thread accepting incoming local IPC connections until [`Host::stop`].
    accept_thread: Mutex<Option<JoinHandle<()>>>,
    /// Optional watchdog thread enforcing handshake and interactive-tx idle timeouts.
    watcher_thread: Mutex<Option<JoinHandle<()>>>,
}

impl Host {
    /// Creates a host instance and validates `config.schema_json` without binding IPC yet.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::Schema`] or [`CoreError::Json`] if `schema_json` is invalid, or
    /// [`CoreError::Io`] if creating the OS wakeup handle fails.
    pub fn create(config: HostConfig) -> Result<Self, CoreError> {
        let schema = SchemaIr::from_json(&config.schema_json)?;
        let schema_json_compact = schema.to_json_compact()?;
        let instance_id = security::generate_capability_id()?;
        let auth_token = match &config.custom_auth_token {
            Some(t) if !t.trim().is_empty() => t.clone(),
            _ => security::generate_token_hex()?,
        };
        let shm = Arc::new(ShmArena::new(
            config.shared_memory_dir.clone(),
            config.max_shm_bytes_per_session,
            config.max_total_shm_bytes,
        ));
        let wakeup = WakeupSignal::new()?;
        let max_frame_bytes = if config.max_frame_bytes == 0 {
            DEFAULT_MAX_FRAME_BYTES
        } else {
            config.max_frame_bytes
        };
        let mut cfg = config;
        cfg.max_frame_bytes = max_frame_bytes;

        Ok(Self {
            shared: Arc::new(HostShared {
                schema,
                schema_json_compact,
                config: cfg,
                instance_id,
                auth_token,
                shm,
                supervisor: ScriptSupervisor::new(),
                wakeup,
                state: Mutex::new(HostState {
                    started: false,
                    stopping: false,
                    next_session_id: 1,
                    next_req_id: 1,
                    next_tx_id: 1,
                    next_batch_id: 1,
                    unauthenticated_count: 0,
                    authenticated_count: 0,
                    sessions: HashMap::new(),
                    events: VecDeque::new(),
                    pending: HashMap::new(),
                    batches: HashMap::new(),
                    wire_to_req: HashMap::new(),
                    gate: GateState::new(),
                    endpoint: String::new(),
                    session_file_path: None,
                }),
                listener: Mutex::new(None),
                reader_threads: Mutex::new(Vec::new()),
            }),
            accept_thread: Mutex::new(None),
            watcher_thread: Mutex::new(None),
        })
    }

    /// Binds the IPC listener, optionally registers session discovery, and starts watcher threads.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::InvalidState`] if already started or stopped, or [`CoreError::Io`]
    /// if binding the local IPC endpoint fails.
    pub fn start(&self) -> Result<(), CoreError> {
        {
            let st = crate::lock_unpoisoned(&self.shared.state);
            if st.started {
                return Err(CoreError::InvalidState("host already started".to_string()));
            }
            if st.stopping {
                return Err(CoreError::InvalidState("host already stopped".to_string()));
            }
        }

        let endpoint = match &self.shared.config.custom_endpoint {
            Some(ep) if !ep.trim().is_empty() => ep.clone(),
            _ => transport::default_endpoint(
                &self.shared.schema.package_name,
                &self.shared.instance_id,
                self.shared.config.xdg_runtime_dir.as_deref(),
            )?,
        };
        let listener = Arc::new(IpcListener::bind(&endpoint)?);

        let session_file = if self.shared.config.enable_session_discovery {
            let info = SessionInfo {
                protocol_version: PROTOCOL_VERSION.to_string(),
                instance_id: self.shared.instance_id.clone(),
                package_name: self.shared.schema.package_name.clone(),
                window_title: self.shared.config.window_title.clone(),
                pid: std::process::id(),
                process_start_time: discovery::process_start_time(std::process::id()).unwrap_or(0),
                endpoint: listener.endpoint().to_string(),
                auth_token: self.shared.auth_token.clone(),
            };
            Some(discovery::register_session(
                &self.shared.schema.app_folder,
                &info,
                self.shared.config.session_discovery_base_dir.as_deref(),
                self.shared.config.xdg_runtime_dir.as_deref(),
            )?)
        } else {
            None
        };

        {
            let mut st = crate::lock_unpoisoned(&self.shared.state);
            st.started = true;
            st.endpoint = listener.endpoint().to_string();
            st.session_file_path = session_file;
        }
        // Populate `listener` outside `state`; `stop()` takes it under `state` so no cycle exists.
        *crate::lock_unpoisoned(&self.shared.listener) = Some(Arc::clone(&listener));

        let shared = Arc::clone(&self.shared);
        let accept_listener = Arc::clone(&listener);
        let accept_handle = thread::spawn(move || {
            while let Ok(Some(split)) = accept_listener.accept() {
                // Reap finished reader thread handles outside `state` so long-lived hosts
                // never accumulate zombie OS thread handles.
                let finished_readers: Vec<JoinHandle<()>> = {
                    let mut threads = crate::lock_unpoisoned(&shared.reader_threads);
                    let mut done = Vec::new();
                    let mut i = 0;
                    while i < threads.len() {
                        if threads[i].is_finished() {
                            done.push(threads.swap_remove(i));
                        } else {
                            i += 1;
                        }
                    }
                    done
                };
                for h in finished_readers {
                    let _ = h.join();
                }

                let (session_id, allowed) = {
                    let mut st = crate::lock_unpoisoned(&shared.state);
                    // Limit only unauthenticated pre-handshake connections here; authenticated
                    // session capacity is enforced atomically inside `handle_handshake`.
                    if st.stopping || st.unauthenticated_count >= MAX_UNAUTHENTICATED_CONNECTIONS {
                        (0, false)
                    } else {
                        let id = st.next_session_id;
                        st.next_session_id += 1;
                        st.unauthenticated_count += 1;
                        (id, true)
                    }
                };
                if !allowed {
                    split.abort.abort();
                    continue;
                }
                let session = Arc::new(SessionHandle {
                    writer: Mutex::new(split.writer),
                    abort: split.abort,
                    authenticated: AtomicBool::new(false),
                    client_name: Mutex::new(None),
                    client_pid: std::sync::atomic::AtomicU32::new(0),
                    connected_at: Instant::now(),
                });
                crate::lock_unpoisoned(&shared.state)
                    .sessions
                    .insert(session_id, Arc::clone(&session));

                let s_shared = Arc::clone(&shared);
                let mut reader = BufReader::new(split.reader);
                let max_frame = shared.config.max_frame_bytes;
                let reader_handle = thread::spawn(move || {
                    let mut rejected = false;
                    loop {
                        let limit = if session.authenticated.load(Ordering::Acquire) {
                            max_frame
                        } else {
                            max_frame.min(MAX_HANDSHAKE_FRAME_BYTES)
                        };
                        match lsp::read_frame(&mut reader, limit) {
                            Ok(Some(frame)) => {
                                if !s_shared.handle_session_message(session_id, &session, &frame) {
                                    rejected = true;
                                    break;
                                }
                            }
                            Ok(None) => break,
                            Err(CoreError::InvalidArgument(msg)) => {
                                let _ = session.send_response_err(
                                    &Value::Null,
                                    rpc_code::PARSE_ERROR,
                                    &msg,
                                    None,
                                );
                                rejected = true;
                                break;
                            }
                            Err(_) => break,
                        }
                    }
                    if rejected {
                        // Allow the rejected client to read the final JSON-RPC error frame
                        // (e.g. `UNAUTHORIZED`) before `DisconnectNamedPipe` discards unread
                        // bytes queued in the Windows Named Pipe outbound buffer.
                        reader
                            .get_mut()
                            .drain_before_close(Duration::from_millis(250));
                    }
                    session.abort.abort();
                    s_shared.cleanup_session(session_id);
                });
                crate::lock_unpoisoned(&shared.reader_threads).push(reader_handle);
            }
        });
        *crate::lock_unpoisoned(&self.accept_thread) = Some(accept_handle);

        if self.shared.config.interactive_tx_timeout_ms > 0
            || self.shared.config.handshake_timeout_ms > 0
        {
            let w_shared = Arc::clone(&self.shared);
            let tx_timeout = (self.shared.config.interactive_tx_timeout_ms > 0).then(|| {
                Duration::from_millis(self.shared.config.interactive_tx_timeout_ms as u64)
            });
            let hs_timeout = (self.shared.config.handshake_timeout_ms > 0)
                .then(|| Duration::from_millis(self.shared.config.handshake_timeout_ms as u64));
            let watcher = thread::spawn(move || loop {
                thread::sleep(Duration::from_millis(50));
                let mut expired_unauth = Vec::new();
                {
                    let mut st = crate::lock_unpoisoned(&w_shared.state);
                    if st.stopping {
                        break;
                    }
                    if let Some(timeout) = hs_timeout {
                        for sess in st.sessions.values() {
                            if !sess.authenticated.load(Ordering::Acquire)
                                && sess.connected_at.elapsed() >= timeout
                            {
                                expired_unauth.push(sess.abort.clone());
                            }
                        }
                    }
                    if let (Some(timeout), Some((sid, tx_id)), Some(last)) =
                        (tx_timeout, st.gate.tx_owner, st.gate.tx_last_activity)
                    {
                        let has_inflight_tx_req = st.pending.values().any(|act| {
                            matches!(
                                act,
                                PendingAction::Normal {
                                    session_id,
                                    in_tx: true,
                                    ..
                                } if *session_id == sid
                            )
                        });
                        // Only expire idle transactions when no request is actively executing on
                        // the host; clear `tx_owner` while keeping `active_writer` held until the
                        // host finishes rolling back.
                        if !has_inflight_tx_req && last.elapsed() >= timeout {
                            st.gate.tx_owner = None;
                            st.gate.tx_last_activity = None;
                            let rb_req = alloc_req_id(&mut st);
                            st.pending.insert(rb_req, PendingAction::AutoRollback);
                            w_shared.push_event_locked(
                                &mut st,
                                HostEvent::TxRollback {
                                    req_id: rb_req,
                                    tx_id,
                                    session_id: sid,
                                },
                            );
                        }
                    }
                }
                for abort in expired_unauth {
                    abort.abort();
                }
            });
            *crate::lock_unpoisoned(&self.watcher_thread) = Some(watcher);
        }

        Ok(())
    }

    /// Stops accepting connections, aborts active sessions and scripts, and joins watchers.
    ///
    /// Idempotent and safe to call from any thread.
    pub fn stop(&self) {
        // Capture teardown handles and wake all blocked waiters/pollers before dropping `state`
        // so IPC aborts and thread joins cannot deadlock against session reader threads.
        let (listener, aborts, session_file) = {
            let mut st = crate::lock_unpoisoned(&self.shared.state);
            if st.stopping {
                return;
            }
            st.stopping = true;
            st.gate.abort_all_waiters();
            let aborts: Vec<StreamAbort> = st.sessions.values().map(|s| s.abort.clone()).collect();
            let sf = st.session_file_path.take();
            let l = crate::lock_unpoisoned(&self.shared.listener).take();
            self.shared.wakeup.signal();
            (l, aborts, sf)
        };

        if let Some(l) = listener {
            l.stop();
        }
        for a in aborts {
            a.abort();
        }
        self.shared.supervisor.kill_all();
        if let Some(path) = session_file {
            discovery::unregister_session(&path);
        }
        if let Some(h) = crate::lock_unpoisoned(&self.accept_thread).take() {
            let _ = h.join();
        }
        // After `accept_thread` exits, no more reader handles can be pushed; drain and join all.
        let readers = std::mem::take(&mut *crate::lock_unpoisoned(&self.shared.reader_threads));
        for h in readers {
            let _ = h.join();
        }
        if let Some(h) = crate::lock_unpoisoned(&self.watcher_thread).take() {
            let _ = h.join();
        }
    }

    /// Blocks up to `timeout` waiting for the next [`HostEvent`].
    ///
    /// Returns `None` on timeout or once the host has stopped and the queue is drained.
    pub fn wait_event(&self, timeout: Option<Duration>) -> Option<HostEvent> {
        let deadline = timeout.map(|d| Instant::now() + d);
        loop {
            {
                let mut st = crate::lock_unpoisoned(&self.shared.state);
                if let Some(ev) = st.events.pop_front() {
                    if st.events.is_empty() && !st.stopping {
                        self.shared.wakeup.clear();
                    }
                    return Some(ev);
                }
                if st.stopping {
                    return None;
                }
                // Clear under the lock before waiting: any producer pushing an event acquires
                // `state` and signals afterward, preventing lost wakeups.
                self.shared.wakeup.clear();
            }
            let remaining = match deadline {
                Some(dl) => {
                    let now = Instant::now();
                    if now >= dl {
                        return None;
                    }
                    Some(dl - now)
                }
                None => None,
            };
            let signaled = self.shared.wakeup.wait(remaining);
            if !signaled && deadline.is_some() {
                return self.try_pop_event();
            }
        }
    }

    /// Pops the next queued [`HostEvent`] without blocking.
    pub fn try_pop_event(&self) -> Option<HostEvent> {
        let mut st = crate::lock_unpoisoned(&self.shared.state);
        let ev = st.events.pop_front();
        if st.events.is_empty() && !st.stopping {
            self.shared.wakeup.clear();
        }
        ev
    }

    /// Looks up the schema method name associated with `req_id` without removing it from `pending`.
    fn pending_method_name(&self, req_id: u64) -> Option<String> {
        let st = crate::lock_unpoisoned(&self.shared.state);
        match st.pending.get(&req_id)? {
            PendingAction::Normal { method, .. } => Some(method.clone()),
            PendingAction::BatchCommand { batch_id, index } => st
                .batches
                .get(batch_id)
                .and_then(|b| b.commands.get(*index))
                .map(|c| c.method.clone()),
            _ => None,
        }
    }

    /// Completes an in-flight request or transaction callback with a schema-validated JSON result payload.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::Json`] if `json_bytes` is non-empty invalid JSON,
    /// [`CoreError::InvalidArgument`] if the payload violates the method's declared return schema,
    /// or [`CoreError::NotFound`] if `req_id` is unknown or already completed.
    pub fn reply_ok(&self, req_id: u64, json_bytes: &[u8]) -> Result<(), CoreError> {
        let parsed: Value = if json_bytes.is_empty() {
            Value::Null
        } else {
            serde_json::from_slice(json_bytes)?
        };
        if let Some(method_name) = self.pending_method_name(req_id) {
            if let Some(m_ir) = self.shared.schema.find_method(&method_name) {
                let norm = self
                    .shared
                    .schema
                    .validate_and_normalize_result(m_ir, &parsed)
                    .map_err(CoreError::InvalidArgument)?;
                let norm_bytes = serde_json::to_vec(&norm)?;
                return self.shared.complete_request(req_id, Ok(&norm_bytes));
            }
        }
        self.shared.complete_request(req_id, Ok(json_bytes))
    }

    /// Completes an in-flight request or transaction callback with a JSON-RPC error.
    ///
    /// When `code` equals [`rpc_code::VALIDATION_ERROR`] and `data_json` is non-empty, the error
    /// payload is validated against the method's declared `error_type` before completing `req_id`.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::Json`] if validation error data is malformed JSON,
    /// [`CoreError::InvalidArgument`] if it violates the declared error schema, or
    /// [`CoreError::NotFound`] if `req_id` is unknown or already completed.
    pub fn reply_err(
        &self,
        req_id: u64,
        code: i32,
        message: &str,
        data_json: Option<&[u8]>,
    ) -> Result<(), CoreError> {
        if code == rpc_code::VALIDATION_ERROR {
            if let Some(bytes) = data_json.filter(|b| !b.is_empty()) {
                let parsed: Value = serde_json::from_slice(bytes)?;
                if let Some(method_name) = self.pending_method_name(req_id) {
                    if let Some(m_ir) = self.shared.schema.find_method(&method_name) {
                        let norm = self
                            .shared
                            .schema
                            .validate_and_normalize_error_data(m_ir, &parsed)
                            .map_err(CoreError::InvalidArgument)?;
                        let norm_bytes = serde_json::to_vec(&norm)?;
                        return self
                            .shared
                            .complete_request(req_id, Err((code, message, Some(&norm_bytes))));
                    }
                }
            }
        }
        self.shared
            .complete_request(req_id, Err((code, message, data_json)))
    }

    /// Emits a `$/progress` notification with `progress` clamped to `0.0..=1.0`.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::NotFound`] if the request or its session is no longer active.
    pub fn report_progress(
        &self,
        req_id: u64,
        progress: f64,
        message: Option<&str>,
    ) -> Result<(), CoreError> {
        if !progress.is_finite() {
            return Err(CoreError::InvalidArgument(
                "progress must be a finite number".to_string(),
            ));
        }
        let (sess, wire_id) = {
            let st = crate::lock_unpoisoned(&self.shared.state);
            let (sid, wid) = match st.pending.get(&req_id) {
                Some(PendingAction::Normal {
                    session_id,
                    wire_id,
                    ..
                }) => (*session_id, wire_id.clone()),
                Some(PendingAction::BatchCommand { batch_id, .. }) => {
                    let b = st
                        .batches
                        .get(batch_id)
                        .ok_or_else(|| CoreError::NotFound("batch not found".to_string()))?;
                    (b.session_id, b.wire_id.clone())
                }
                _ => {
                    return Err(CoreError::NotFound(format!(
                        "no active request for req_id {req_id}"
                    )));
                }
            };
            let sess = st
                .sessions
                .get(&sid)
                .cloned()
                .ok_or_else(|| CoreError::NotFound("session disconnected".to_string()))?;
            (sess, wid)
        };
        let clamped = progress.clamp(0.0, 1.0);
        sess.send_json(&json!({
            "jsonrpc": "2.0",
            "method": "$/progress",
            "params": {
                "id": wire_id,
                "progress": clamped,
                "message": message.unwrap_or(""),
            },
        }))
    }

    /// Broadcasts a declared event notification to all authenticated guest sessions.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::InvalidArgument`] if `topic` is empty, [`CoreError::NotFound`] if
    /// `topic` is not declared in the schema, or [`CoreError::Json`] if `payload_json` is invalid.
    pub fn publish_event(&self, topic: &str, payload_json: &[u8]) -> Result<(), CoreError> {
        if topic.trim().is_empty() {
            return Err(CoreError::InvalidArgument(
                "event topic must not be empty".to_string(),
            ));
        }
        if self.shared.schema.find_event(topic).is_none() {
            return Err(CoreError::NotFound(format!(
                "undeclared event topic '{topic}'"
            )));
        }
        let payload: Value = if payload_json.is_empty() {
            Value::Null
        } else {
            serde_json::from_slice(payload_json)?
        };
        let norm_payload = self
            .shared
            .schema
            .validate_and_normalize_event(topic, &payload)
            .map_err(CoreError::InvalidArgument)?;
        let msg = json!({
            "jsonrpc": "2.0",
            "method": "rpc.event",
            "params": {
                "topic": topic,
                "payload": norm_payload,
            },
        });
        let sessions: Vec<Arc<SessionHandle>> = {
            let st = crate::lock_unpoisoned(&self.shared.state);
            st.sessions
                .values()
                .filter(|s| s.authenticated.load(Ordering::SeqCst))
                .cloned()
                .collect()
        };
        // Broadcast outside `HostShared::state` so a slow guest cannot stall other receivers.
        for sess in sessions {
            let _ = sess.send_json(&msg);
        }
        Ok(())
    }

    /// Spawns a supervised Python script whose output and exit arrive as [`HostEvent`]s.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::InvalidState`] before [`Host::start`], [`CoreError::PythonNotFound`]
    /// if no interpreter resolves, or [`CoreError::Io`] if process launch fails.
    pub fn spawn_script(&self, options: &ScriptOptions) -> Result<u64, CoreError> {
        let endpoint = {
            let st = crate::lock_unpoisoned(&self.shared.state);
            if !st.started || st.stopping || st.endpoint.is_empty() {
                return Err(CoreError::InvalidState(
                    "host must be running to spawn scripts".to_string(),
                ));
            }
            st.endpoint.clone()
        };
        let shared = Arc::clone(&self.shared);
        let proc_id = self.shared.supervisor.spawn(
            options,
            &self.shared.schema.env_prefix,
            &endpoint,
            &self.shared.auth_token,
            move |ev| shared.push_event(ev),
        )?;
        // Re-check `stopping` after launch so a concurrent `stop()` never strands an orphan script.
        if crate::lock_unpoisoned(&self.shared.state).stopping {
            let _ = self.shared.supervisor.kill(proc_id);
            return Err(CoreError::InvalidState(
                "host stopped during script launch".to_string(),
            ));
        }
        Ok(proc_id)
    }

    /// Terminates a running script process tree; returns `false` if already exited.
    pub fn kill_script(&self, proc_id: u64) -> bool {
        self.shared.supervisor.kill(proc_id)
    }

    /// Returns a shared handle to the host's [`ShmArena`].
    pub fn shm(&self) -> &Arc<ShmArena> {
        &self.shared.shm
    }

    /// Returns the OS-waitable wakeup handle (`HANDLE` on Windows, read `fd` on Unix).
    pub fn wakeup_handle(&self) -> usize {
        self.shared.wakeup.raw_handle()
    }

    /// Returns the unique instance identifier generated for this host.
    pub fn instance_id(&self) -> &str {
        &self.shared.instance_id
    }

    /// Returns the 256-bit authentication token required by `rpc.handshake`.
    pub fn auth_token(&self) -> &str {
        &self.shared.auth_token
    }

    /// Returns the bound IPC endpoint path (empty before [`Host::start`]).
    pub fn endpoint(&self) -> String {
        crate::lock_unpoisoned(&self.shared.state).endpoint.clone()
    }

    /// Returns the active session discovery file path when discovery is enabled.
    pub fn session_file_path(&self) -> Option<PathBuf> {
        crate::lock_unpoisoned(&self.shared.state)
            .session_file_path
            .clone()
    }

    /// Returns the parsed [`SchemaIr`] backing request routing and validation.
    pub fn schema(&self) -> &SchemaIr {
        &self.shared.schema
    }

    /// Returns the compact JSON representation of [`Host::schema`].
    pub fn schema_json(&self) -> &str {
        &self.shared.schema_json_compact
    }
}

impl Drop for Host {
    fn drop(&mut self) {
        self.stop();
    }
}

/// Unit tests for internal gate scheduling invariants.
#[cfg(test)]
mod tests {
    use super::*;

    /// Verifies that the active interactive transaction owner can re-enter domain calls even when
    /// other sessions have saturated `MAX_TOTAL_PENDING_REQUESTS`, while non-owners are rejected.
    #[test]
    fn tx_owner_reenters_when_global_queue_is_saturated() {
        let schema = r#"{
            "schemaVersion": "0.1",
            "packageName": "gate_test",
            "envPrefix": "GATE_TEST",
            "appFolder": "GateTest",
            "methods": [
                {
                    "wireName": "q.ping",
                    "namespace": "q",
                    "name": "ping",
                    "kind": "query",
                    "params": [],
                    "returnType": { "kind": "bool" }
                }
            ]
        }"#;
        let host = Host::create(HostConfig::new(schema)).expect("host created");
        {
            let mut st = crate::lock_unpoisoned(&host.shared.state);
            st.gate.active_writer = true;
            st.gate.tx_owner = Some((1, 77));
            for i in 0..MAX_TOTAL_PENDING_REQUESTS {
                st.gate.queue.push_back(QueuedGateEntry {
                    session_id: 2,
                    wire_id: json!(i),
                    wire_key: i.to_string(),
                    kind: GateWaitKind::Writer,
                    op: QueuedGateOp::Domain {
                        is_query: false,
                        method: "q.ping".to_string(),
                        payload_json: b"{}".to_vec(),
                    },
                });
            }
            st.gate.waiting_writers = MAX_TOTAL_PENDING_REQUESTS;
        }

        // Non-owner session must be rejected when the global queue is full.
        host.shared.enqueue_or_admit(QueuedGateEntry {
            session_id: 3,
            wire_id: json!("other"),
            wire_key: "\"other\"".to_string(),
            kind: GateWaitKind::Reader,
            op: QueuedGateOp::Domain {
                is_query: true,
                method: "q.ping".to_string(),
                payload_json: b"{}".to_vec(),
            },
        });
        {
            let st = crate::lock_unpoisoned(&host.shared.state);
            assert_eq!(st.gate.queue.len(), MAX_TOTAL_PENDING_REQUESTS);
            assert!(st.pending.is_empty());
        }

        // Interactive transaction owner must bypass the global cap and enter immediately.
        host.shared.enqueue_or_admit(QueuedGateEntry {
            session_id: 1,
            wire_id: json!("owner"),
            wire_key: "\"owner\"".to_string(),
            kind: GateWaitKind::Reader,
            op: QueuedGateOp::Domain {
                is_query: true,
                method: "q.ping".to_string(),
                payload_json: b"{}".to_vec(),
            },
        });
        {
            let st = crate::lock_unpoisoned(&host.shared.state);
            assert_eq!(st.pending.len(), 1);
        }
        match host.try_pop_event() {
            Some(HostEvent::Request {
                tx_id, session_id, ..
            }) => {
                assert_eq!(tx_id, 77);
                assert_eq!(session_id, 1);
            }
            other => panic!("expected owner request event, got {other:?}"),
        }
    }
}
