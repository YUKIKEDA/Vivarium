//! Writer-preferring FIFO reader/writer gate and single-owner interactive transaction queue.
//!
//! Serializing in-transaction domain requests and `rpc.tx.commit`/`rpc.tx.rollback` inside
//! [`GateState`] guarantees every host language binding observes at most one active
//! in-transaction callback at a time without having to re-implement FIFO queuing per SDK.

use std::collections::VecDeque;
use std::time::Instant;

use serde_json::Value;

/// Validated command entry queued inside an `rpc.batch_transaction`.
#[derive(Debug, Clone)]
pub(super) struct BatchCommand {
    /// Fully qualified schema command name.
    pub(super) method: String,
    /// Pre-serialized JSON parameter payload (defaults to `{}` when omitted on the wire).
    pub(super) params_bytes: Vec<u8>,
}

/// Gate access mode requested by a waiting session thread.
#[derive(Clone, Copy, PartialEq, Eq)]
pub(super) enum GateWaitKind {
    /// Shared query access (concurrent with other readers when no writer is active or waiting).
    Reader,
    /// Exclusive command or transaction access.
    Writer,
}

/// Queued operation waiting on the reader/writer gate without blocking its session reader thread.
pub(super) enum QueuedGateOp {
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
pub(super) struct QueuedGateEntry {
    /// Originating guest session ID.
    pub(super) session_id: u64,
    /// Original JSON-RPC request ID echoed in replies and used for cancellation lookup.
    pub(super) wire_id: Value,
    /// Canonical string form of `wire_id` for `$/cancelRequest` matching and deduplication.
    pub(super) wire_key: String,
    /// Reader vs writer gate mode.
    pub(super) kind: GateWaitKind,
    /// Deferred operation emitted when the gate grants access.
    pub(super) op: QueuedGateOp,
}

/// Serialized operation queued inside an active interactive transaction owned by one session.
pub(super) enum InTxEntry {
    /// Domain query or command executed sequentially on the transaction writer lane.
    Domain {
        /// Originating guest session ID.
        session_id: u64,
        /// Active interactive transaction identifier.
        tx_id: u64,
        /// Original JSON-RPC request ID.
        wire_id: Value,
        /// Canonical string form of `wire_id`.
        wire_key: String,
        /// Fully qualified schema method name.
        method: String,
        /// Serialized JSON parameters payload.
        payload_json: Vec<u8>,
    },
    /// Deferred `rpc.tx.commit` or `rpc.tx.rollback` waiting for prior in-tx work to finish.
    End {
        /// Originating guest session ID.
        session_id: u64,
        /// Active interactive transaction identifier.
        tx_id: u64,
        /// Original JSON-RPC request ID.
        wire_id: Value,
        /// Canonical string form of `wire_id`.
        wire_key: String,
        /// `true` for commit, `false` for rollback.
        is_commit: bool,
    },
}

impl InTxEntry {
    /// Returns the originating session ID of this queued in-transaction entry.
    pub(super) fn session_id(&self) -> u64 {
        match self {
            Self::Domain { session_id, .. } | Self::End { session_id, .. } => *session_id,
        }
    }

    /// Returns the canonical wire request key of this queued in-transaction entry.
    pub(super) fn wire_key(&self) -> &str {
        match self {
            Self::Domain { wire_key, .. } | Self::End { wire_key, .. } => wire_key.as_str(),
        }
    }
}

/// Writer-preferring FIFO reader/writer gate coordinating access to host domain state.
pub(super) struct GateState {
    /// Count of admitted queries outside an interactive transaction.
    pub(super) active_readers: usize,
    /// `true` while a command, batch transaction, interactive transaction, or auto-rollback holds exclusivity.
    pub(super) active_writer: bool,
    /// Session holding an exclusive writer for an interactive transaction (`(session_id, tx_id)`).
    pub(super) tx_owner: Option<(u64, u64)>,
    /// `true` while one in-transaction request, commit, or rollback is executing on the host.
    pub(super) tx_busy: bool,
    /// FIFO queue serializing pipelined domain requests and commit/rollback within one transaction.
    pub(super) tx_queue: VecDeque<InTxEntry>,
    /// Timestamp of the last activity on the active interactive transaction for idle timeout checks.
    pub(super) tx_last_activity: Option<Instant>,
    /// Set when an interactive-tx owner disconnects while `in_tx` work is still executing.
    pub(super) deferred_auto_rollback: Option<(u64, u64)>,
    /// Number of queued writers; blocks newly arriving readers so writers do not starve.
    pub(super) waiting_writers: usize,
    /// Non-blocking FIFO queue of waiting reader and writer operations.
    pub(super) queue: VecDeque<QueuedGateEntry>,
}

impl GateState {
    /// Creates an idle gate with no active holders or waiters.
    pub(super) fn new() -> Self {
        Self {
            active_readers: 0,
            active_writer: false,
            tx_owner: None,
            tx_busy: false,
            tx_queue: VecDeque::new(),
            tx_last_activity: None,
            deferred_auto_rollback: None,
            waiting_writers: 0,
            queue: VecDeque::new(),
        }
    }

    /// Discards all queued gate and in-transaction operations during host shutdown.
    pub(super) fn abort_all_waiters(&mut self) {
        // Drop both outer gate waiters and pipelined in-tx operations so shutdown finishes immediately.
        self.queue.clear();
        // Reset busy flag alongside the queues so no invariant check sees an orphaned holder.
        self.tx_queue.clear();
        self.tx_busy = false;
        self.waiting_writers = 0;
    }

    /// Resets exclusive writer and interactive transaction fields when releasing the writer gate.
    pub(super) fn reset_writer(&mut self) {
        // Clear ownership, activity timestamp, and queued in-tx work atomically with active_writer.
        self.active_writer = false;
        self.tx_owner = None;
        self.tx_busy = false;
        self.tx_queue.clear();
        self.tx_last_activity = None;
        self.deferred_auto_rollback = None;
    }
}
