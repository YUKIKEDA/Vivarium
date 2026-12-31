//! Poll-based RPC host runtime, writer-preferring R/W gate, and transaction coordinator.
//!
//! [`Host`] accepts framed JSON-RPC 2.0 sessions over local IPC, validates requests against
//! the compiled `SchemaIr`, and queues [`HostEvent`] items for the host application to
//! drain via [`Host::wait_event`] or [`Host::try_pop_event`].
//!
//! ## Concurrency & Lock Ordering
//!
//! - `HostShared::state` protects session registration, event queue, pending request map,
//!   O(1) inflight counters, batch state, and the [`GateState`] reader/writer + in-tx queue.
//! - Outbound frames are transmitted outside `HostShared::state` through per-session bounded
//!   channels (`outbound_tx`), so slow or paused guests never stall healthy sessions.
//! - `HostShared::listener` is populated in [`Host::start`] without holding `state`, and
//!   taken in [`Host::stop`] while holding `state`; no path holds `listener` while locking
//!   `state`, preventing lock-order inversion.
//! - `HostShared::wakeup` is signaled while holding `state` after enqueueing an event or
//!   setting `stopping`, and cleared only when the queue is observed empty under `state`
//!   before waiting, preventing lost wakeups.

mod gate;
mod session;

use std::collections::{HashMap, HashSet, VecDeque};
use std::io::BufReader;
use std::path::PathBuf;
use std::sync::atomic::Ordering;
use std::sync::{Arc, Condvar, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use serde_json::{json, Value};
use vivarium_schema::{MethodKindIr, SchemaIr};

use self::gate::{BatchCommand, GateState, GateWaitKind, InTxEntry, QueuedGateEntry, QueuedGateOp};
use self::session::{encode_json_frame, ReplyResult, SessionHandle, WireSend};
use crate::discovery::{self, SessionInfo};
use crate::error::{rpc_code, CoreError};
use crate::event::HostEvent;
use crate::lsp::{self, DEFAULT_MAX_FRAME_BYTES};
use crate::security;
use crate::shm::{DType, ShmArena};
use crate::supervisor::{ScriptOptions, ScriptSupervisor};
use crate::transport::{self, IpcListener, StreamAbort};
use crate::wakeup::WakeupSignal;

/// Wire handshake protocol version exchanged in `rpc.handshake`.
pub const PROTOCOL_VERSION: &str = "0.1";

/// Maximum concurrent unauthenticated sockets awaiting `rpc.handshake`.
const MAX_UNAUTHENTICATED_CONNECTIONS: usize = 64;
/// Maximum LSP frame size accepted before `rpc.handshake` completes (64 KiB).
const MAX_HANDSHAKE_FRAME_BYTES: usize = 64 * 1024;
/// Maximum queued or in-flight RPC requests accepted from one guest session.
const MAX_PENDING_REQUESTS_PER_SESSION: usize = 1024;
/// Maximum queued or in-flight RPC requests accepted across the entire host.
const MAX_TOTAL_PENDING_REQUESTS: usize = 4096;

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
    /// O(1) per-session count of active and queued requests across `pending`, `gate.queue`, and `tx_queue`.
    session_inflight: HashMap<u64, usize>,
    /// All active or queued `(session_id, canonical wire_id)` pairs to reject duplicate IDs in O(1).
    active_wire_keys: HashSet<(u64, String)>,
    /// Index from `(session_id, canonical wire_id JSON)` to dispatched `req_id` for cancellation.
    wire_to_req: HashMap<(u64, String), u64>,
    /// Reverse index from dispatched `req_id` to `(session_id, canonical wire_id JSON)` for O(1) removal.
    req_to_wire: HashMap<u64, (u64, String)>,
    /// Reader/writer gate controlling concurrency and single-owner interactive transaction execution.
    gate: GateState,
    /// Bound IPC endpoint path (empty before [`Host::start`]).
    endpoint: String,
    /// Path to the registered discovery JSON file, removed on [`Host::stop`].
    session_file_path: Option<PathBuf>,
}

impl HostState {
    /// Returns the O(1) count of in-flight and queued requests across all sessions.
    fn total_inflight(&self) -> usize {
        self.pending
            .len()
            .saturating_add(self.gate.queue.len())
            .saturating_add(self.gate.tx_queue.len())
    }

    /// Returns the O(1) count of active and queued requests belonging to `session_id`.
    fn inflight_for_session(&self, session_id: u64) -> usize {
        self.session_inflight.get(&session_id).copied().unwrap_or(0)
    }

    /// Reserves a `(session_id, wire_key)` slot in `active_wire_keys` and increments `session_inflight`.
    fn register_wire_request(&mut self, session_id: u64, wire_key: String) -> bool {
        if !self.active_wire_keys.insert((session_id, wire_key)) {
            return false;
        }
        *self.session_inflight.entry(session_id).or_insert(0) += 1;
        true
    }

    /// Releases a previously registered `(session_id, wire_key)` slot and decrements `session_inflight`.
    fn unregister_wire_request(&mut self, session_id: u64, wire_key: &str) {
        if self
            .active_wire_keys
            .remove(&(session_id, wire_key.to_string()))
        {
            if let Some(count) = self.session_inflight.get_mut(&session_id) {
                *count = count.saturating_sub(1);
                if *count == 0 {
                    self.session_inflight.remove(&session_id);
                }
            }
        }
    }

    /// Records the bidirectional `req_id <-> (session_id, wire_key)` mapping for cancellation and cleanup.
    fn bind_req_to_wire(&mut self, req_id: u64, session_id: u64, wire_key: String) {
        self.wire_to_req
            .insert((session_id, wire_key.clone()), req_id);
        self.req_to_wire.insert(req_id, (session_id, wire_key));
    }

    /// Removes `req_id`'s wire mapping and decrements `session_inflight` in O(1).
    fn release_req_wire(&mut self, req_id: u64) {
        if let Some((session_id, wire_key)) = self.req_to_wire.remove(&req_id) {
            self.wire_to_req.remove(&(session_id, wire_key.clone()));
            self.unregister_wire_request(session_id, &wire_key);
        }
    }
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
    /// Condition variable waking the deadline-driven watchdog thread only when deadlines change.
    watcher_cv: Condvar,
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

    /// Releases a session's unauthenticated budget slot idempotently before draining or cleanup.
    fn release_unauth_slot(&self, session: &SessionHandle) {
        if session.unauth_accounted.swap(false, Ordering::AcqRel) {
            let mut st = crate::lock_unpoisoned(&self.state);
            st.unauthenticated_count = st.unauthenticated_count.saturating_sub(1);
            self.watcher_cv.notify_all();
        }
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
                // In-transaction requests always execute on the serialized writer lane even for queries.
                let effective_is_query = is_query && !in_tx;
                let req_id = alloc_req_id(st);
                st.bind_req_to_wire(req_id, entry.session_id, entry.wire_key);
                st.pending.insert(
                    req_id,
                    PendingAction::Normal {
                        session_id: entry.session_id,
                        wire_id: entry.wire_id,
                        method: method.clone(),
                        is_query: effective_is_query,
                        in_tx,
                        holds_writer: !effective_is_query && !in_tx,
                    },
                );
                self.push_event_locked(
                    st,
                    HostEvent::Request {
                        req_id,
                        tx_id,
                        session_id: entry.session_id,
                        is_query: effective_is_query,
                        method,
                        payload_json,
                    },
                );
            }
            QueuedGateOp::TxBegin { label } => {
                let new_tx_id = st.next_tx_id;
                st.next_tx_id += 1;
                let req_id = alloc_req_id(st);
                st.bind_req_to_wire(req_id, entry.session_id, entry.wire_key);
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
                st.bind_req_to_wire(begin_req_id, entry.session_id, entry.wire_key);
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

    /// Emits a serialized in-transaction entry onto the host queue while keeping `tx_busy = true`.
    fn admit_in_tx_locked(&self, st: &mut HostState, entry: InTxEntry) {
        st.gate.tx_busy = true;
        match entry {
            InTxEntry::Domain {
                session_id,
                tx_id,
                wire_id,
                wire_key,
                method,
                payload_json,
            } => {
                let req_id = alloc_req_id(st);
                st.bind_req_to_wire(req_id, session_id, wire_key);
                st.pending.insert(
                    req_id,
                    PendingAction::Normal {
                        session_id,
                        wire_id,
                        method: method.clone(),
                        is_query: false,
                        in_tx: true,
                        holds_writer: false,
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
                        payload_json,
                    },
                );
            }
            InTxEntry::End {
                session_id,
                tx_id,
                wire_id,
                wire_key,
                is_commit,
            } => {
                let req_id = alloc_req_id(st);
                st.bind_req_to_wire(req_id, session_id, wire_key);
                if is_commit {
                    st.pending.insert(
                        req_id,
                        PendingAction::TxCommit {
                            session_id,
                            wire_id,
                        },
                    );
                    self.push_event_locked(
                        st,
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
    }

    /// Admits eligible queued operations from the front of [`GateState::queue`] in FIFO order.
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

    /// Admits `entry` immediately if gate invariants allow, queues it, or rejects duplicates/excess.
    fn enqueue_or_admit(&self, entry: QueuedGateEntry) {
        let reject: Option<(Arc<SessionHandle>, Value, i32, &'static str)> = {
            let mut st = crate::lock_unpoisoned(&self.state);
            if st.stopping {
                return;
            }
            if st.inflight_for_session(entry.session_id) >= MAX_PENDING_REQUESTS_PER_SESSION {
                st.sessions.get(&entry.session_id).cloned().map(|s| {
                    (
                        s,
                        entry.wire_id,
                        -32000,
                        "Server busy: too many pending requests",
                    )
                })
            } else if st
                .active_wire_keys
                .contains(&(entry.session_id, entry.wire_key.clone()))
            {
                st.sessions.get(&entry.session_id).cloned().map(|s| {
                    (
                        s,
                        entry.wire_id,
                        rpc_code::INVALID_REQUEST,
                        "duplicate in-flight request id",
                    )
                })
            } else {
                // Interactive transaction owner re-enters domain calls sequentially without being
                // starved when other sessions fill `MAX_TOTAL_PENDING_REQUESTS`.
                if let QueuedGateOp::Domain {
                    method,
                    payload_json,
                    ..
                } = &entry.op
                {
                    if let Some((owner_sid, tx_id)) = st.gate.tx_owner {
                        if owner_sid == entry.session_id {
                            st.register_wire_request(entry.session_id, entry.wire_key.clone());
                            st.gate.tx_last_activity = Some(Instant::now());
                            let tx_entry = InTxEntry::Domain {
                                session_id: entry.session_id,
                                tx_id,
                                wire_id: entry.wire_id,
                                wire_key: entry.wire_key,
                                method: method.clone(),
                                payload_json: payload_json.clone(),
                            };
                            if !st.gate.tx_busy {
                                self.admit_in_tx_locked(&mut st, tx_entry);
                            } else {
                                st.gate.tx_queue.push_back(tx_entry);
                            }
                            self.watcher_cv.notify_all();
                            return;
                        }
                    }
                }
                if st.total_inflight() >= MAX_TOTAL_PENDING_REQUESTS {
                    st.sessions.get(&entry.session_id).cloned().map(|s| {
                        (
                            s,
                            entry.wire_id,
                            -32000,
                            "Server busy: too many pending requests",
                        )
                    })
                } else {
                    st.register_wire_request(entry.session_id, entry.wire_key.clone());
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
        if let Some((sess, wire_id, code, msg)) = reject {
            let _ = sess.send_response_err(&wire_id, code, msg, None);
        }
    }

    /// Releases one active reader slot and admits eligible queued operations under `st`.
    fn release_reader_locked(&self, st: &mut HostState) {
        st.gate.active_readers = st.gate.active_readers.saturating_sub(1);
        self.admit_queued_locked(st);
    }

    /// Releases the exclusive writer slot, clears interactive transaction state, and admits waiters.
    fn release_writer_locked(&self, st: &mut HostState) {
        let drained: Vec<(u64, String)> = st
            .gate
            .tx_queue
            .iter()
            .map(|e| (e.session_id(), e.wire_key().to_string()))
            .collect();
        for (sid, wkey) in drained {
            st.unregister_wire_request(sid, &wkey);
        }
        st.gate.reset_writer();
        self.watcher_cv.notify_all();
        self.admit_queued_locked(st);
    }

    /// Finalizes a pending host callback, advances any batch or interactive transaction, releases
    /// gate slots, and transmits resulting JSON-RPC frames after dropping [`Self::state`].
    fn complete_request(&self, req_id: u64, result: ReplyResult<'_>) -> Result<(), CoreError> {
        let mut wire_sends: Vec<(Arc<SessionHandle>, WireSend)> = Vec::new();
        {
            let mut st = crate::lock_unpoisoned(&self.state);
            let action = st.pending.remove(&req_id).ok_or_else(|| {
                CoreError::NotFound(format!("unknown or completed req_id {req_id}"))
            })?;
            st.release_req_wire(req_id);

            match action {
                PendingAction::Normal {
                    session_id,
                    wire_id,
                    is_query,
                    in_tx,
                    holds_writer,
                    ..
                } => {
                    if !in_tx {
                        if holds_writer {
                            self.release_writer_locked(&mut st);
                        } else if is_query {
                            self.release_reader_locked(&mut st);
                        }
                    } else if let Some(next_tx) = st.gate.tx_queue.pop_front() {
                        // Drain queued in-transaction requests/commit strictly one at a time.
                        self.admit_in_tx_locked(&mut st, next_tx);
                    } else {
                        st.gate.tx_busy = false;
                        if st.gate.tx_owner.is_some_and(|(sid, _)| sid == session_id) {
                            st.gate.tx_last_activity = Some(Instant::now());
                            self.watcher_cv.notify_all();
                        } else if let Some((def_sid, def_tx_id)) = st.gate.deferred_auto_rollback {
                            if def_sid == session_id {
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
                            st.gate.tx_busy = false;
                            st.gate.tx_last_activity = Some(Instant::now());
                            self.watcher_cv.notify_all();
                            let body = format!(r#"{{"txId":{tx_id}}}"#).into_bytes();
                            wire_sends.push((sess, WireSend::Ok(wire_id, body)));
                        } else {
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
                }
                | PendingAction::TxRollback {
                    session_id,
                    wire_id,
                } => {
                    self.release_writer_locked(&mut st);
                    if let Some(sess) = st.sessions.get(&session_id).cloned() {
                        wire_sends.push((sess, WireSend::from_result(wire_id, result)));
                    }
                }
                PendingAction::AutoRollback => {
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

    /// Removes a disconnected session, cancels owned batches, purges queued gate/in-tx requests,
    /// synthesizes (or defers) rollback for an active interactive transaction, and releases SHM leases.
    fn cleanup_session(&self, session_id: u64) {
        let mut rollback_needed: Option<(u64, u64)> = None;
        let mut was_authenticated = false;
        let mut removed_sess: Option<Arc<SessionHandle>> = None;
        {
            let mut st = crate::lock_unpoisoned(&self.state);
            if let Some(sess) = st.sessions.remove(&session_id) {
                if sess.authenticated.load(Ordering::Acquire) {
                    was_authenticated = true;
                    st.authenticated_count = st.authenticated_count.saturating_sub(1);
                } else if sess.unauth_accounted.swap(false, Ordering::AcqRel) {
                    st.unauthenticated_count = st.unauthenticated_count.saturating_sub(1);
                }
                removed_sess = Some(sess);
            }
            // Drop queued gate entries belonging to the disconnected session before waking others.
            let mut removed_writers = 0usize;
            let mut dropped_keys: Vec<String> = Vec::new();
            st.gate.queue.retain(|e| {
                if e.session_id == session_id {
                    if e.kind == GateWaitKind::Writer {
                        removed_writers += 1;
                    }
                    dropped_keys.push(e.wire_key.clone());
                    false
                } else {
                    true
                }
            });
            st.gate.waiting_writers = st.gate.waiting_writers.saturating_sub(removed_writers);

            // Drop queued in-tx entries belonging to the disconnected session before synthesizing rollback.
            st.gate.tx_queue.retain(|e| {
                if e.session_id() == session_id {
                    dropped_keys.push(e.wire_key().to_string());
                    false
                } else {
                    true
                }
            });
            for wkey in dropped_keys {
                st.unregister_wire_request(session_id, &wkey);
            }

            if let Some((owner_sid, tx_id)) = st.gate.tx_owner {
                if owner_sid == session_id && !st.stopping {
                    st.gate.tx_owner = None;
                    st.gate.tx_last_activity = None;
                    if st.gate.tx_busy {
                        // Defer `TxRollback` until the actively executing in-tx request finishes.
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
            self.watcher_cv.notify_all();
            self.admit_queued_locked(&mut st);
        }
        if let Some(sess) = removed_sess {
            sess.close_outbound();
            sess.abort.abort();
        }
        let _ = self.shm.release_session_leases(session_id);
    }

    /// Parses and routes one incoming JSON-RPC frame for `session_id`.
    ///
    /// Returns `Some(writer_handle)` when `rpc.handshake` just promoted this session, or `Err(())`
    /// when the connection must be closed immediately.
    fn handle_session_message(
        self: &Arc<Self>,
        session_id: u64,
        session: &Arc<SessionHandle>,
        raw_frame: &[u8],
    ) -> Result<Option<JoinHandle<()>>, ()> {
        let msg: Value = match serde_json::from_slice(raw_frame) {
            Ok(v) => v,
            Err(e) => {
                let _ = session.send_response_err(
                    &Value::Null,
                    rpc_code::PARSE_ERROR,
                    &format!("invalid JSON: {e}"),
                    None,
                );
                return if session.authenticated.load(Ordering::Acquire) {
                    Ok(None)
                } else {
                    Err(())
                };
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
                return Err(());
            }
            return Ok(None);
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
            return Err(());
        }

        if method == "$/cancelRequest" {
            self.handle_cancel(session_id, &params);
            return Ok(None);
        }

        let Some(id) = wire_id else {
            return Ok(None);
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
                let _ = session.send_response_ok(&id, self.schema_json_compact.as_bytes());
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
        Ok(None)
    }

    /// Validates `rpc.handshake`, promotes the session writer onto a bounded channel thread, and
    /// marks the session authenticated.
    fn handle_handshake(
        &self,
        session: &Arc<SessionHandle>,
        wire_id: Option<Value>,
        params: &Value,
    ) -> Result<Option<JoinHandle<()>>, ()> {
        let Some(id) = wire_id else {
            return Err(());
        };
        if session.authenticated.load(Ordering::Acquire) {
            let _ = session.send_response_err(
                &id,
                rpc_code::INVALID_REQUEST,
                "rpc.handshake already completed",
                None,
            );
            return Ok(None);
        }
        let token = params.get("token").and_then(Value::as_str).unwrap_or("");
        if !security::constant_time_eq(&self.auth_token, token) {
            let _ = session.send_response_err(
                &id,
                rpc_code::UNAUTHORIZED,
                "invalid authentication token",
                None,
            );
            return Err(());
        }
        if params.get("protocolVersion").and_then(Value::as_str) != Some(PROTOCOL_VERSION) {
            let _ = session.send_response_err(
                &id,
                rpc_code::INVALID_PARAMS,
                &format!("unsupported or missing protocolVersion (expected '{PROTOCOL_VERSION}')"),
                None,
            );
            return Err(());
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
                return Err(());
            }
            if session.authenticated.load(Ordering::Acquire) {
                drop(st);
                let _ = session.send_response_err(
                    &id,
                    rpc_code::INVALID_REQUEST,
                    "rpc.handshake already completed",
                    None,
                );
                return Ok(None);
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
                return Err(());
            }
            *crate::lock_unpoisoned(&session.client_name) = client_name;
            session.client_pid.store(client_pid, Ordering::Release);
            if session.unauth_accounted.swap(false, Ordering::AcqRel) {
                st.unauthenticated_count = st.unauthenticated_count.saturating_sub(1);
            }
            st.authenticated_count += 1;
            self.watcher_cv.notify_all();
        }
        let reply = SessionHandle::handshake_ok_value(
            id,
            PROTOCOL_VERSION,
            &self.schema.package_name,
            &self.config.window_title,
        );
        let writer_handle = match session.promote_after_handshake(&reply) {
            Ok(wh) => wh,
            Err(_) => {
                let mut st = crate::lock_unpoisoned(&self.state);
                st.authenticated_count = st.authenticated_count.saturating_sub(1);
                self.watcher_cv.notify_all();
                return Err(());
            }
        };
        session.authenticated.store(true, Ordering::Release);
        Ok(writer_handle)
    }

    /// Handles a `$/cancelRequest` notification for an in-flight request or a request still
    /// queued in [`GateState::queue`] or [`GateState::tx_queue`].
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
                .tx_queue
                .iter()
                .position(|e| e.session_id() == session_id && e.wire_key() == key_str)
            {
                // Allow cancelling queued in-transaction domain calls before dispatch.
                if matches!(st.gate.tx_queue.get(pos), Some(InTxEntry::Domain { .. })) {
                    if let Some(InTxEntry::Domain { wire_id, .. }) = st.gate.tx_queue.remove(pos) {
                        st.unregister_wire_request(session_id, &key_str);
                        st.sessions.get(&session_id).cloned().map(|s| (s, wire_id))
                    } else {
                        None
                    }
                } else {
                    None
                }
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
                    st.unregister_wire_request(session_id, &entry.wire_key);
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

    /// Begins an interactive transaction by acquiring the exclusive writer gate.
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
    /// Clears `tx_owner` immediately so subsequent calls cannot enter the closing transaction. When
    /// prior in-transaction work is still running (`tx_busy`), defers emitting `TxCommit`/`TxRollback`
    /// onto [`GateState::tx_queue`] so ordering stays strictly serialized inside core.
    fn dispatch_tx_end(
        &self,
        session_id: u64,
        session: &Arc<SessionHandle>,
        wire_id: Value,
        is_commit: bool,
    ) {
        let wire_key = wire_id_key(&wire_id);
        let err_out: Option<(i32, &'static str)> = {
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
            if st
                .active_wire_keys
                .contains(&(session_id, wire_key.clone()))
            {
                Some((rpc_code::INVALID_REQUEST, "duplicate in-flight request id"))
            } else {
                st.register_wire_request(session_id, wire_key.clone());
                st.gate.tx_owner = None;
                st.gate.tx_last_activity = None;
                let end_entry = InTxEntry::End {
                    session_id,
                    tx_id,
                    wire_id: wire_id.clone(),
                    wire_key,
                    is_commit,
                };
                if !st.gate.tx_busy {
                    self.admit_in_tx_locked(&mut st, end_entry);
                } else {
                    st.gate.tx_queue.push_back(end_entry);
                }
                self.watcher_cv.notify_all();
                None
            }
        };
        if let Some((code, msg)) = err_out {
            let _ = session.send_response_err(&wire_id, code, msg, None);
        }
    }

    /// Validates and starts an atomic `rpc.batch_transaction` under the exclusive writer gate.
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

/// Allocates the next monotonic host-visible request identifier.
fn alloc_req_id(st: &mut HostState) -> u64 {
    let id = st.next_req_id;
    st.next_req_id += 1;
    id
}

/// Canonicalizes a JSON-RPC `id` value as a lookup key for wire-ID maps.
fn wire_id_key(v: &Value) -> String {
    serde_json::to_string(v).unwrap_or_default()
}

/// Core Poll-based Vivarium RPC host.
pub struct Host {
    /// Arc-shared runtime state, config, schema, SHM arena, and script supervisor.
    shared: Arc<HostShared>,
    /// Background thread accepting incoming local IPC connections until [`Host::stop`].
    accept_thread: Mutex<Option<JoinHandle<()>>>,
    /// Optional deadline-driven watchdog enforcing handshake and interactive-tx idle timeouts.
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
                watcher_cv: Condvar::new(),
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
                    session_inflight: HashMap::new(),
                    active_wire_keys: HashSet::new(),
                    wire_to_req: HashMap::new(),
                    req_to_wire: HashMap::new(),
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
        *crate::lock_unpoisoned(&self.shared.listener) = Some(Arc::clone(&listener));

        let shared = Arc::clone(&self.shared);
        let accept_listener = Arc::clone(&listener);
        let accept_handle = thread::spawn(move || {
            while let Ok(Some(split)) = accept_listener.accept() {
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
                let session = Arc::new(SessionHandle::new(split.writer, split.abort));
                {
                    let mut st = crate::lock_unpoisoned(&shared.state);
                    st.sessions.insert(session_id, Arc::clone(&session));
                    shared.watcher_cv.notify_all();
                }

                let s_shared = Arc::clone(&shared);
                let mut reader = BufReader::new(split.reader);
                let max_frame = shared.config.max_frame_bytes;
                let reader_handle = thread::spawn(move || {
                    let mut rejected = false;
                    let mut writer_handle: Option<JoinHandle<()>> = None;
                    loop {
                        let limit = if session.authenticated.load(Ordering::Acquire) {
                            max_frame
                        } else {
                            max_frame.min(MAX_HANDSHAKE_FRAME_BYTES)
                        };
                        match lsp::read_frame(&mut reader, limit) {
                            Ok(Some(frame)) => {
                                match s_shared.handle_session_message(session_id, &session, &frame)
                                {
                                    Ok(Some(wh)) => writer_handle = Some(wh),
                                    Ok(None) => {}
                                    Err(()) => {
                                        rejected = true;
                                        break;
                                    }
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
                        // Release the pre-auth slot before draining so malformed floods cannot hold
                        // MAX_UNAUTHENTICATED_CONNECTIONS slots open for 250ms each.
                        s_shared.release_unauth_slot(&session);
                        reader
                            .get_mut()
                            .drain_before_close(Duration::from_millis(250));
                    }
                    session.abort.abort();
                    s_shared.cleanup_session(session_id);
                    if let Some(wh) = writer_handle {
                        let _ = wh.join();
                    }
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
            let watcher = thread::spawn(move || {
                let mut st = crate::lock_unpoisoned(&w_shared.state);
                loop {
                    if st.stopping {
                        break;
                    }
                    let now = Instant::now();
                    let mut next_deadline: Option<Instant> = None;
                    let mut expired_unauth: Vec<StreamAbort> = Vec::new();

                    if let Some(timeout) = hs_timeout {
                        for sess in st.sessions.values() {
                            if !sess.authenticated.load(Ordering::Acquire) {
                                let dl = sess.connected_at + timeout;
                                if now >= dl {
                                    expired_unauth.push(sess.abort.clone());
                                } else {
                                    next_deadline =
                                        Some(next_deadline.map_or(dl, |cur| cur.min(dl)));
                                }
                            }
                        }
                    }

                    if let (Some(timeout), Some((sid, tx_id)), Some(last)) =
                        (tx_timeout, st.gate.tx_owner, st.gate.tx_last_activity)
                    {
                        if !st.gate.tx_busy {
                            let dl = last + timeout;
                            if now >= dl {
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
                            } else {
                                next_deadline = Some(next_deadline.map_or(dl, |cur| cur.min(dl)));
                            }
                        }
                    }

                    if !expired_unauth.is_empty() {
                        drop(st);
                        for abort in expired_unauth {
                            abort.abort();
                        }
                        st = crate::lock_unpoisoned(&w_shared.state);
                        continue;
                    }

                    // Sleep indefinitely when idle (0 Hz wakeups) or exactly until the earliest deadline.
                    st = match next_deadline {
                        None => w_shared
                            .watcher_cv
                            .wait(st)
                            .unwrap_or_else(|e| e.into_inner()),
                        Some(dl) => {
                            let Some(wait_dur) = dl.checked_duration_since(Instant::now()) else {
                                continue;
                            };
                            w_shared
                                .watcher_cv
                                .wait_timeout(st, wait_dur)
                                .unwrap_or_else(|e| e.into_inner())
                                .0
                        }
                    };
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
            self.shared.watcher_cv.notify_all();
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

    /// Broadcasts a declared event notification to all authenticated guest sessions without
    /// blocking on slow or paused receivers.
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
        // Serialize and LSP-frame once, then enqueue Arc clones onto each session's bounded writer.
        let frame = encode_json_frame(&json!({
            "jsonrpc": "2.0",
            "method": "rpc.event",
            "params": {
                "topic": topic,
                "payload": norm_payload,
            },
        }))?;
        let sessions: Vec<Arc<SessionHandle>> = {
            let st = crate::lock_unpoisoned(&self.shared.state);
            st.sessions
                .values()
                .filter(|s| s.authenticated.load(Ordering::Acquire))
                .cloned()
                .collect()
        };
        for sess in sessions {
            let _ = sess.send_raw_framed(Arc::clone(&frame));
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

/// Unit tests for internal gate scheduling, in-tx serialization, and duplicate wire-ID rejection.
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
            assert!(st.gate.tx_busy);
        }
        match host.try_pop_event() {
            Some(HostEvent::Request {
                tx_id,
                session_id,
                is_query,
                ..
            }) => {
                assert_eq!(tx_id, 77);
                assert_eq!(session_id, 1);
                // In-tx queries must be downgraded to the serialized writer lane.
                assert!(!is_query);
            }
            other => panic!("expected owner request event, got {other:?}"),
        }
    }
}
