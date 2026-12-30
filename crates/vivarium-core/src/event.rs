//! Host event queue payload definitions and C99 ABI [`EventKind`] discriminants.

/// Numeric event kind values matching `vivarium_event_kind_t` in `vivarium_ffi.h`.
#[repr(i32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EventKind {
    /// No event was available before the timeout expired.
    None = 0,
    /// Incoming RPC command or query awaiting a reply.
    Request = 1,
    /// Cooperative cancellation targeting an active request.
    Cancel = 2,
    /// Start of a batch or interactive transaction scope.
    TxBegin = 3,
    /// Commit of an active transaction scope.
    TxCommit = 4,
    /// Rollback of an active transaction scope.
    TxRollback = 5,
    /// Authenticated guest session disconnected.
    SessionClosed = 6,
    /// Single stdout or stderr line from a supervised Python script.
    ScriptOutput = 7,
    /// Exit notification for a supervised Python script.
    ScriptExit = 8,
}

/// Host event dequeued via [`crate::Host::wait_event`] or [`crate::Host::try_pop_event`].
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum HostEvent {
    /// Incoming RPC request awaiting [`crate::Host::reply_ok`] or [`crate::Host::reply_err`].
    Request {
        /// Unique request token passed back to reply and progress calls.
        req_id: u64,
        /// Active transaction identifier, or `0` outside a transaction.
        tx_id: u64,
        /// Originating guest session identifier.
        session_id: u64,
        /// `true` when the schema declares this method as a read-only `query`.
        is_query: bool,
        /// Fully qualified wire method name (for example `"scene.create_entity"`).
        method: String,
        /// Raw UTF-8 JSON object bytes for the request `params`.
        payload_json: Vec<u8>,
    },
    /// Cooperative cancellation request emitted for `$/cancelRequest`.
    Cancel {
        /// Identifier of the in-flight request to cancel.
        target_req_id: u64,
        /// Session that requested cancellation.
        session_id: u64,
    },
    /// Start of a batch or interactive transaction scope.
    TxBegin {
        /// Ack token passed to [`crate::Host::reply_ok`] or [`crate::Host::reply_err`].
        req_id: u64,
        /// Transaction identifier shared with subsequent events in this scope.
        tx_id: u64,
        /// Session owning the transaction.
        session_id: u64,
        /// Optional human-readable label supplied by the guest.
        label: String,
    },
    /// Commit of an active transaction scope.
    TxCommit {
        /// Ack token passed to [`crate::Host::reply_ok`] or [`crate::Host::reply_err`].
        req_id: u64,
        /// Transaction identifier to commit.
        tx_id: u64,
        /// Session owning the transaction.
        session_id: u64,
    },
    /// Rollback of an active transaction scope (explicit, timeout, or disconnect).
    TxRollback {
        /// Ack token passed to [`crate::Host::reply_ok`] or [`crate::Host::reply_err`].
        req_id: u64,
        /// Transaction identifier to roll back.
        tx_id: u64,
        /// Session owning the transaction.
        session_id: u64,
    },
    /// Guest session disconnected; session-owned shared-memory leases are already reclaimed.
    SessionClosed {
        /// Identifier of the closed guest session.
        session_id: u64,
    },
    /// Single stdout or stderr line emitted by a supervised script.
    ScriptOutput {
        /// Process identifier returned by [`crate::Host::spawn_script`].
        proc_id: u64,
        /// `true` for stderr output, `false` for stdout.
        is_stderr: bool,
        /// Decoded line content without trailing line terminator.
        text: String,
    },
    /// Termination notification for a supervised Python script.
    ScriptExit {
        /// Process identifier returned by [`crate::Host::spawn_script`].
        proc_id: u64,
        /// Process exit code (`-1` when unavailable).
        exit_code: i32,
        /// `true` when terminated due to `ScriptOptions::timeout_ms`.
        timed_out: bool,
        /// `true` when terminated by [`crate::Host::kill_script`] or host shutdown.
        cancelled: bool,
    },
}

impl HostEvent {
    /// Returns the numeric C ABI [`EventKind`] corresponding to this event.
    pub fn kind(&self) -> EventKind {
        match self {
            Self::Request { .. } => EventKind::Request,
            Self::Cancel { .. } => EventKind::Cancel,
            Self::TxBegin { .. } => EventKind::TxBegin,
            Self::TxCommit { .. } => EventKind::TxCommit,
            Self::TxRollback { .. } => EventKind::TxRollback,
            Self::SessionClosed { .. } => EventKind::SessionClosed,
            Self::ScriptOutput { .. } => EventKind::ScriptOutput,
            Self::ScriptExit { .. } => EventKind::ScriptExit,
        }
    }
}
