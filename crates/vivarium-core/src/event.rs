/// Numeric event kind values matching `vivarium_event_kind_t` in `vivarium_ffi.h`.
#[repr(i32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EventKind {
    None = 0,
    Request = 1,
    Cancel = 2,
    TxBegin = 3,
    TxCommit = 4,
    TxRollback = 5,
    SessionClosed = 6,
    ScriptOutput = 7,
    ScriptExit = 8,
}

/// Host event dequeued via `Host::wait_event` or `Host::try_pop_event`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum HostEvent {
    Request {
        req_id: u64,
        tx_id: u64,
        session_id: u64,
        is_query: bool,
        method: String,
        payload_json: Vec<u8>,
    },
    Cancel {
        target_req_id: u64,
        session_id: u64,
    },
    TxBegin {
        req_id: u64,
        tx_id: u64,
        session_id: u64,
        label: String,
    },
    TxCommit {
        req_id: u64,
        tx_id: u64,
        session_id: u64,
    },
    TxRollback {
        req_id: u64,
        tx_id: u64,
        session_id: u64,
    },
    SessionClosed {
        session_id: u64,
    },
    ScriptOutput {
        proc_id: u64,
        is_stderr: bool,
        text: String,
    },
    ScriptExit {
        proc_id: u64,
        exit_code: i32,
        timed_out: bool,
        cancelled: bool,
    },
}

impl HostEvent {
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
