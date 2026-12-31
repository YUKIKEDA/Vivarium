//! End-to-end integration tests for `vivarium-core` IPC, R/W gating, transactions,
//! shared memory quotas, DLPack validation, session discovery, and script supervision.

use std::io::BufReader;
use std::sync::Arc;
use std::thread;
use std::time::Duration;

use serde_json::{json, Value};
use vivarium_core::discovery::{
    get_session_directory, is_process_alive, purge_stale_sessions, register_session, SessionInfo,
};
use vivarium_core::lsp::{read_frame, write_frame};
use vivarium_core::transport::connect_client;
use vivarium_core::{rpc_code, DType, Host, HostConfig, HostEvent, ScriptOptions};

/// Builds a compact normalized schema JSON with one query, one command, and one event.
fn test_schema_json() -> String {
    let ir = json!({
        "schemaVersion": "0.1",
        "packageName": "demo",
        "envPrefix": "DEMO",
        "appFolder": "demo",
        "structs": [
            {
                "name": "EchoResult",
                "fields": [
                    { "name": "value", "type": { "kind": "i64" } }
                ]
            }
        ],
        "methods": [
            {
                "wireName": "demo.get_val",
                "namespace": "demo",
                "name": "get_val",
                "kind": "query",
                "params": [
                    { "name": "x", "type": { "kind": "i64" } }
                ],
                "returnType": { "kind": "struct", "name": "EchoResult" }
            },
            {
                "wireName": "demo.set_val",
                "namespace": "demo",
                "name": "set_val",
                "kind": "command",
                "params": [
                    { "name": "x", "type": { "kind": "i64" } }
                ],
                "returnType": { "kind": "i64" }
            }
        ],
        "events": [
            {
                "topic": "demo.updated",
                "namespace": "demo",
                "name": "updated",
                "payloadType": { "kind": "struct", "name": "EchoResult" }
            }
        ]
    })
    .to_string();
    vivarium_schema::SchemaIr::from_json(&ir)
        .expect("validate schema IR")
        .to_json_compact()
        .expect("serialize schema")
}

/// Minimal LSP-framed JSON-RPC test client backed by the crate's IPC transport.
struct TestClient {
    /// Buffered IPC stream reader.
    reader: BufReader<vivarium_core::transport::StreamReader>,
    /// IPC stream writer for outgoing JSON-RPC frames.
    writer: vivarium_core::transport::StreamWriter,
    /// Abort handle used to force-close the underlying pipe or socket.
    abort: vivarium_core::transport::StreamAbort,
}

impl TestClient {
    /// Connects to a listening host endpoint and splits the stream for framed I/O.
    fn connect(endpoint: &str) -> Self {
        let split = connect_client(endpoint).expect("connect");
        Self {
            reader: BufReader::new(split.reader),
            writer: split.writer,
            abort: split.abort,
        }
    }

    /// Serializes `value` as JSON and writes one LSP `Content-Length` frame.
    fn send(&mut self, value: &Value) {
        let bytes = serde_json::to_vec(value).unwrap();
        write_frame(&mut self.writer, &bytes).expect("write frame");
    }

    /// Reads the next LSP frame (8 MiB limit) and parses it as JSON.
    fn recv(&mut self) -> Value {
        let frame = read_frame(&mut self.reader, 8 * 1024 * 1024)
            .expect("read frame")
            .expect("non-eof frame");
        serde_json::from_slice(&frame).expect("parse json")
    }

    /// Authenticates this client session via `rpc.handshake` and asserts success.
    fn handshake(&mut self, token: &str) {
        self.send(&json!({
            "jsonrpc": "2.0",
            "id": 1,
            "method": "rpc.handshake",
            "params": { "protocolVersion": "0.1", "token": token }
        }));
        let resp = self.recv();
        assert!(resp.get("result").is_some(), "handshake failed: {resp}");
    }

    /// Aborts the underlying IPC stream to simulate disconnect or clean teardown.
    fn close(self) {
        self.abort.abort();
    }
}

/// Creates and starts a host configured by `configure` over the shared demo schema.
fn start_host(configure: impl FnOnce(&mut HostConfig)) -> Arc<Host> {
    let mut cfg = HostConfig::new(test_schema_json());
    configure(&mut cfg);
    let host = Arc::new(Host::create(cfg).expect("create host"));
    host.start().expect("start host");
    host
}

/// Verifies LSP frame encode/decode round-tripping, EOF detection, and payload size rejection.
#[test]
fn lsp_frame_roundtrip_and_limits() {
    let mut buf = Vec::new();
    write_frame(&mut buf, b"{\"hello\":1}").unwrap();
    let mut cursor = BufReader::new(buf.as_slice());
    let decoded = read_frame(&mut cursor, 1024).unwrap().unwrap();
    assert_eq!(decoded, b"{\"hello\":1}");
    assert!(read_frame(&mut cursor, 1024).unwrap().is_none());

    let mut too_big = BufReader::new(buf.as_slice());
    assert!(read_frame(&mut too_big, 4).is_err());
}

/// Ensures unauthenticated requests return `UNAUTHORIZED` and unknown methods return `METHOD_NOT_FOUND`.
#[test]
fn rejects_unauthenticated_and_unknown_methods() {
    let host = start_host(|_| {});
    let ep = host.endpoint();
    let tok = host.auth_token().to_string();

    let mut unauth = TestClient::connect(&ep);
    unauth.send(&json!({"jsonrpc":"2.0","id":1,"method":"rpc.ping","params":{}}));
    let err = unauth.recv();
    assert_eq!(err["error"]["code"], rpc_code::UNAUTHORIZED);
    unauth.close();

    let mut auth = TestClient::connect(&ep);
    auth.handshake(&tok);
    auth.send(&json!({"jsonrpc":"2.0","id":2,"method":"demo.missing","params":{}}));
    let err2 = auth.recv();
    assert_eq!(err2["error"]["code"], rpc_code::METHOD_NOT_FOUND);
    auth.close();
    host.stop();
}

/// Verifies concurrent queries run in parallel, out-of-order replies route by request ID,
/// and a writer command waits until every active reader has completed.
#[test]
fn concurrent_queries_and_writer_barrier() {
    let host = start_host(|_| {});
    let ep = host.endpoint();
    let tok = host.auth_token().to_string();

    let mut c1 = TestClient::connect(&ep);
    let mut c2 = TestClient::connect(&ep);
    let mut c3 = TestClient::connect(&ep);
    c1.handshake(&tok);
    c2.handshake(&tok);
    c3.handshake(&tok);

    c1.send(&json!({"jsonrpc":"2.0","id":10,"method":"demo.get_val","params":{"x":1}}));
    c2.send(&json!({"jsonrpc":"2.0","id":20,"method":"demo.get_val","params":{"x":2}}));

    let e1 = host.wait_event(Some(Duration::from_secs(2))).expect("ev1");
    let e2 = host.wait_event(Some(Duration::from_secs(2))).expect("ev2");
    let (r_c1, r_c2) = match (e1, e2) {
        (
            HostEvent::Request {
                req_id: r1,
                is_query: true,
                payload_json: p1,
                ..
            },
            HostEvent::Request {
                req_id: r2,
                is_query: true,
                payload_json: p2,
                ..
            },
        ) => {
            let x1 = serde_json::from_slice::<serde_json::Value>(&p1).unwrap()["x"]
                .as_i64()
                .unwrap();
            let x2 = serde_json::from_slice::<serde_json::Value>(&p2).unwrap()["x"]
                .as_i64()
                .unwrap();
            match (x1, x2) {
                (1, 2) => (r1, r2),
                (2, 1) => (r2, r1),
                other => panic!("unexpected query params: {other:?}"),
            }
        }
        other => panic!("expected 2 concurrent queries, got {other:?}"),
    };

    // Command must wait behind the 2 active readers.
    c3.send(&json!({"jsonrpc":"2.0","id":30,"method":"demo.set_val","params":{"x":99}}));
    assert!(host.wait_event(Some(Duration::from_millis(100))).is_none());

    // Reply out-of-order (c2 before c1).
    host.reply_ok(r_c2, br#"{"value":20}"#).unwrap();
    assert!(host.wait_event(Some(Duration::from_millis(100))).is_none());
    host.reply_ok(r_c1, br#"{"value":10}"#).unwrap();

    // Now the command must be admitted.
    let e3 = host
        .wait_event(Some(Duration::from_secs(2)))
        .expect("cmd ev");
    let r3 = match e3 {
        HostEvent::Request {
            req_id,
            is_query: false,
            ..
        } => req_id,
        other => panic!("expected command, got {other:?}"),
    };
    host.reply_ok(r3, b"99").unwrap();

    assert_eq!(c2.recv()["result"]["value"], 20);
    assert_eq!(c1.recv()["result"]["value"], 10);
    assert_eq!(c3.recv()["result"], 99);

    c1.close();
    c2.close();
    c3.close();
    host.stop();
}

/// Verifies `rpc.batch_transaction` commits command results in order and normalizes
/// mid-batch failures to `TRANSACTION_ABORTED` after running `TxRollback`.
#[test]
fn batch_transaction_commit_and_rollback_normalization() {
    let host = start_host(|_| {});
    let ep = host.endpoint();
    let tok = host.auth_token().to_string();
    let mut c = TestClient::connect(&ep);
    c.handshake(&tok);

    // 1. Successful batch commit.
    c.send(&json!({
        "jsonrpc": "2.0",
        "id": 100,
        "method": "rpc.batch_transaction",
        "params": {
            "label": "TwoMoves",
            "commands": [
                { "method": "demo.set_val", "params": { "x": 1 } },
                { "method": "demo.set_val", "params": { "x": 2 } }
            ]
        }
    }));

    let ev_begin = host.wait_event(Some(Duration::from_secs(2))).unwrap();
    let (begin_req, tx_id) = match ev_begin {
        HostEvent::TxBegin {
            req_id,
            tx_id,
            label,
            ..
        } => {
            assert_eq!(label, "TwoMoves");
            (req_id, tx_id)
        }
        other => panic!("expected TxBegin, got {other:?}"),
    };
    host.reply_ok(begin_req, b"null").unwrap();

    let ev_c1 = host.wait_event(Some(Duration::from_secs(2))).unwrap();
    let c1_req = match ev_c1 {
        HostEvent::Request {
            req_id, tx_id: t, ..
        } => {
            assert_eq!(t, tx_id);
            req_id
        }
        other => panic!("expected Request 1, got {other:?}"),
    };
    host.reply_ok(c1_req, b"11").unwrap();

    let ev_c2 = host.wait_event(Some(Duration::from_secs(2))).unwrap();
    let c2_req = match ev_c2 {
        HostEvent::Request {
            req_id, tx_id: t, ..
        } => {
            assert_eq!(t, tx_id);
            req_id
        }
        other => panic!("expected Request 2, got {other:?}"),
    };
    host.reply_ok(c2_req, b"22").unwrap();

    let ev_commit = host.wait_event(Some(Duration::from_secs(2))).unwrap();
    let commit_req = match ev_commit {
        HostEvent::TxCommit {
            req_id, tx_id: t, ..
        } => {
            assert_eq!(t, tx_id);
            req_id
        }
        other => panic!("expected TxCommit, got {other:?}"),
    };
    host.reply_ok(commit_req, b"null").unwrap();

    let resp = c.recv();
    assert_eq!(resp["result"]["results"], json!([11, 22]));

    // 2. Failing batch triggers automatic TxRollback and -32004.
    c.send(&json!({
        "jsonrpc": "2.0",
        "id": 101,
        "method": "rpc.batch_transaction",
        "params": {
            "label": "FailMid",
            "commands": [
                { "method": "demo.set_val", "params": { "x": 1 } },
                { "method": "demo.set_val", "params": { "x": 2 } }
            ]
        }
    }));

    let ev_b2 = host.wait_event(Some(Duration::from_secs(2))).unwrap();
    let b2_req = match ev_b2 {
        HostEvent::TxBegin { req_id, .. } => req_id,
        other => panic!("expected TxBegin, got {other:?}"),
    };
    host.reply_ok(b2_req, b"null").unwrap();

    let ev_cmd = host.wait_event(Some(Duration::from_secs(2))).unwrap();
    let cmd_req = match ev_cmd {
        HostEvent::Request { req_id, .. } => req_id,
        other => panic!("expected Request, got {other:?}"),
    };
    host.reply_err(
        cmd_req,
        rpc_code::VALIDATION_ERROR,
        "boom",
        Some(br#"{"kind":"Bad"}"#),
    )
    .unwrap();

    let ev_rb = host.wait_event(Some(Duration::from_secs(2))).unwrap();
    let rb_req = match ev_rb {
        HostEvent::TxRollback { req_id, .. } => req_id,
        other => panic!("expected TxRollback, got {other:?}"),
    };
    host.reply_ok(rb_req, b"null").unwrap();

    let fail_resp = c.recv();
    assert_eq!(fail_resp["error"]["code"], rpc_code::TRANSACTION_ABORTED);
    assert_eq!(fail_resp["error"]["data"]["failedIndex"], 0);
    assert_eq!(fail_resp["error"]["data"]["cause"]["kind"], "Bad");

    c.close();
    host.stop();
}

/// Verifies disconnecting an interactive transaction owner synthesizes `TxRollback` and
/// keeps the exclusive writer gate locked until the host finishes rolling back.
#[test]
fn interactive_tx_disconnect_auto_rollback() {
    let host = start_host(|_| {});
    let ep = host.endpoint();
    let tok = host.auth_token().to_string();

    let mut c1 = TestClient::connect(&ep);
    let mut c2 = TestClient::connect(&ep);
    c1.handshake(&tok);
    c2.handshake(&tok);

    c1.send(
        &json!({"jsonrpc":"2.0","id":10,"method":"rpc.tx.begin","params":{"label":"Interactive"}}),
    );
    let (begin_req, tx_id) = match host.wait_event(Some(Duration::from_secs(2))).unwrap() {
        HostEvent::TxBegin { req_id, tx_id, .. } => (req_id, tx_id),
        other => panic!("expected TxBegin, got {other:?}"),
    };
    host.reply_ok(begin_req, b"null").unwrap();
    assert_eq!(c1.recv()["result"]["txId"], tx_id);

    // c2 is blocked behind c1's interactive tx.
    c2.send(&json!({"jsonrpc":"2.0","id":20,"method":"demo.get_val","params":{"x":5}}));
    assert!(host.wait_event(Some(Duration::from_millis(80))).is_none());

    // Disconnect c1 without committing; host must synthesize TxRollback.
    c1.close();
    let mut got_rollback = None;
    for _ in 0..4 {
        match host.wait_event(Some(Duration::from_secs(2))).unwrap() {
            HostEvent::TxRollback {
                req_id,
                tx_id: rb_tx,
                ..
            } => {
                assert_eq!(rb_tx, tx_id);
                got_rollback = Some(req_id);
                break;
            }
            HostEvent::SessionClosed { .. } => {}
            other => panic!("unexpected event {other:?}"),
        }
    }
    let rb_req = got_rollback.expect("auto rollback synthesized");
    // Writer lock must remain held until host finishes rollback!
    assert!(host.wait_event(Some(Duration::from_millis(80))).is_none());
    host.reply_ok(rb_req, b"null").unwrap();

    // Now c2's query proceeds.
    match host.wait_event(Some(Duration::from_secs(2))).unwrap() {
        HostEvent::Request { req_id, .. } => {
            host.reply_ok(req_id, br#"{"value":5}"#).unwrap();
        }
        other => panic!("expected c2 query, got {other:?}"),
    }
    assert_eq!(c2.recv()["result"]["value"], 5);

    c2.close();
    host.stop();
}

/// Exercises `$/progress` notifications, `$/cancelRequest` forwarding, undeclared event
/// rejection, and declared `rpc.event` broadcast delivery.
#[test]
fn cancel_progress_and_publish_event() {
    let host = start_host(|_| {});
    let ep = host.endpoint();
    let tok = host.auth_token().to_string();
    let mut c = TestClient::connect(&ep);
    c.handshake(&tok);

    assert!(host.publish_event("undeclared.topic", b"{}").is_err());

    c.send(&json!({"jsonrpc":"2.0","id":42,"method":"demo.set_val","params":{"x":7}}));
    let req_id = match host.wait_event(Some(Duration::from_secs(2))).unwrap() {
        HostEvent::Request { req_id, .. } => req_id,
        other => panic!("expected Request, got {other:?}"),
    };

    host.report_progress(req_id, 0.5, Some("halfway")).unwrap();
    let prog = c.recv();
    assert_eq!(prog["method"], "$/progress");
    assert_eq!(prog["params"]["id"], 42);
    assert_eq!(prog["params"]["progress"], 0.5);
    assert_eq!(prog["params"]["message"], "halfway");

    c.send(&json!({"jsonrpc":"2.0","method":"$/cancelRequest","params":{"id":42}}));
    match host.wait_event(Some(Duration::from_secs(2))).unwrap() {
        HostEvent::Cancel { target_req_id, .. } => assert_eq!(target_req_id, req_id),
        other => panic!("expected Cancel, got {other:?}"),
    }

    host.reply_err(req_id, rpc_code::OPERATION_CANCELLED, "cancelled", None)
        .unwrap();
    assert_eq!(c.recv()["error"]["code"], rpc_code::OPERATION_CANCELLED);

    host.publish_event("demo.updated", br#"{"value":123}"#)
        .unwrap();
    let ev_msg = c.recv();
    assert_eq!(ev_msg["method"], "rpc.event");
    assert_eq!(ev_msg["params"]["topic"], "demo.updated");
    assert_eq!(ev_msg["params"]["payload"]["value"], 123);

    c.close();
    host.stop();
}

/// Tests bidirectional shared-memory allocation, per-session quota enforcement, cross-session
/// release rejection, DLPack export, and `ShmPin` lifetime after arena lease release.
#[test]
fn shm_bidirectional_quota_cross_session_guard_and_dlpack() {
    let host = start_host(|cfg| {
        cfg.max_shm_bytes_per_session = 64;
    });
    let ep = host.endpoint();
    let tok = host.auth_token().to_string();

    let mut c1 = TestClient::connect(&ep);
    let mut c2 = TestClient::connect(&ep);
    c1.handshake(&tok);
    c2.handshake(&tok);

    // Client allocates a 4x2 f32 tensor (32 bytes <= 64 quota).
    c1.send(&json!({
        "jsonrpc": "2.0",
        "id": 10,
        "method": "rpc.shm.alloc",
        "params": { "kind": "tensor", "dtype": "f32", "shape": [4, 2], "readOnly": false }
    }));
    let alloc_resp = c1.recv();
    let desc: vivarium_core::TensorRef =
        serde_json::from_value(alloc_resp["result"].clone()).expect("tensor ref");
    assert_eq!(desc.dtype, DType::F32);
    assert_eq!(desc.blob.byte_length, 32);

    // Exceeding per-session quota returns -32005.
    c1.send(&json!({
        "jsonrpc": "2.0",
        "id": 11,
        "method": "rpc.shm.alloc",
        "params": { "kind": "blob", "byteLength": 48 }
    }));
    assert_eq!(c1.recv()["error"]["code"], rpc_code::SHARED_MEMORY_ERROR);

    // Cross-session unauthorized release must fail.
    c2.send(&json!({
        "jsonrpc": "2.0",
        "id": 20,
        "method": "rpc.shm.release",
        "params": { "leaseId": desc.blob.lease_id }
    }));
    assert_eq!(c2.recv()["error"]["code"], rpc_code::SHARED_MEMORY_ERROR);

    // Host pins the lease, mutates bytes, exports DLPack, then c1 releases while pin stays valid!
    let pin = host.shm().pin_lease(&desc.blob.lease_id).unwrap();
    // SAFETY: No guest client holds a writer reference; the test owns the only access here.
    unsafe {
        pin.as_mut_slice()[0..4].copy_from_slice(&42.0f32.to_ne_bytes());
    }
    let dlpack = host.shm().export_dlpack(&desc).unwrap();
    assert!(!dlpack.is_null());

    c1.send(&json!({
        "jsonrpc": "2.0",
        "id": 12,
        "method": "rpc.shm.release",
        "params": { "leaseId": desc.blob.lease_id }
    }));
    assert_eq!(c1.recv()["result"]["released"], true);
    assert_eq!(host.shm().active_lease_count(), 0);

    // Pin and DLPack mapping remain alive and readable after arena release (UAF protection).
    // SAFETY: Both `pin` and `dlpack` retain an `Arc` to the `MappedRegion`, and `dlpack`
    // is uniquely owned here and released once via its deleter.
    unsafe {
        let mut arr = [0u8; 4];
        arr.copy_from_slice(&pin.as_slice()[0..4]);
        assert_eq!(f32::from_ne_bytes(arr), 42.0);
        assert_eq!((*dlpack).dl_tensor.ndim, 2);
        let deleter = (*dlpack).deleter.expect("deleter");
        deleter(dlpack);
    }
    drop(pin);

    c1.close();
    c2.close();
    host.stop();
}

/// Verifies session discovery writes live metadata files and purges entries for dead PIDs.
#[test]
fn discovery_registers_and_purges_stale() {
    let dir = std::env::temp_dir().join(format!("vivarium_disc_test_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    let info = SessionInfo {
        protocol_version: "0.1".to_string(),
        instance_id: "inst-1".to_string(),
        package_name: "demo".to_string(),
        window_title: "Test".to_string(),
        pid: std::process::id(),
        process_start_time: 0,
        endpoint: "ep".to_string(),
        auth_token: "tok".to_string(),
    };
    assert!(is_process_alive(std::process::id()));
    let path = register_session("demo", &info, Some(&dir), None).unwrap();
    assert!(path.exists());

    let sess_dir = get_session_directory("demo", Some(&dir), None).unwrap();
    let dead_path = sess_dir.join("session-999999-dead.json");
    let dead_info = SessionInfo {
        pid: 999_999,
        instance_id: "dead".to_string(),
        ..info
    };
    std::fs::write(&dead_path, serde_json::to_vec(&dead_info).unwrap()).unwrap();
    let removed = purge_stale_sessions(&sess_dir).unwrap();
    assert_eq!(removed, 1);
    assert!(!dead_path.exists());
    assert!(path.exists());
    let _ = std::fs::remove_dir_all(&dir);
}

/// Verifies supervised Python script streaming captures stdout/stderr and reports cancellation
/// when terminated via [`Host::kill_script`] (skips if no usable Python is available).
#[test]
fn spawn_script_streams_output_and_kills_on_request() {
    let py = vivarium_core::resolve_python(None, None, None, None);
    let Ok((py_exe, _)) = py else {
        return; // skip if no python on PATH
    };
    let usable = std::process::Command::new(&py_exe)
        .args(["-c", "import sys"])
        .status()
        .is_ok_and(|s| s.success());
    if !usable {
        return;
    }

    let dir = std::env::temp_dir().join(format!("vivarium_sup_stream_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let script = dir.join("stream.py");
    std::fs::write(
        &script,
        "import sys, time\nif sys.platform == 'win32':\n    import ctypes\n    print(f'console-hwnd={ctypes.windll.kernel32.GetConsoleWindow()}', flush=True)\nprint('hello-out', flush=True)\nprint('hello-err', file=sys.stderr, flush=True)\ntime.sleep(30)\n",
    )
    .unwrap();

    let host = start_host(|_| {});
    let mut opts = ScriptOptions::new(&script);
    opts.python_executable = Some(py_exe);
    opts.timeout_ms = 60_000;
    let proc_id = host.spawn_script(&opts).expect("spawn");

    let mut saw_out = false;
    let mut saw_err = false;
    #[cfg(windows)]
    let mut saw_headless_console = false;
    let mut killed = false;
    let mut exit_ev = None;
    let deadline = std::time::Instant::now() + Duration::from_secs(30);
    while std::time::Instant::now() < deadline {
        if let Some(ev) = host.wait_event(Some(Duration::from_millis(200))) {
            match ev {
                HostEvent::ScriptOutput {
                    proc_id: id,
                    is_stderr,
                    text,
                } if id == proc_id => {
                    #[cfg(windows)]
                    if !is_stderr && text.contains("console-hwnd=0") {
                        saw_headless_console = true;
                    }
                    if !is_stderr && text.contains("hello-out") {
                        saw_out = true;
                    }
                    if is_stderr && text.contains("hello-err") {
                        saw_err = true;
                    }
                    if saw_out && saw_err && !killed {
                        assert!(host.kill_script(proc_id));
                        killed = true;
                    }
                }
                HostEvent::ScriptExit {
                    proc_id: id,
                    timed_out,
                    cancelled,
                    ..
                } if id == proc_id => {
                    exit_ev = Some((timed_out, cancelled));
                    break;
                }
                _ => {}
            }
        }
    }
    #[cfg(windows)]
    assert!(
        saw_headless_console,
        "expected python.exe to run with GetConsoleWindow() == 0 under CREATE_NO_WINDOW"
    );
    assert!(saw_out, "expected stdout event");
    assert!(saw_err, "expected stderr event");
    assert_eq!(exit_ev, Some((false, true)), "expected kill cancellation");

    thread::sleep(Duration::from_millis(50));
    host.stop();
    let _ = std::fs::remove_dir_all(&dir);
}

/// Verifies the script supervisor kills a long-running script once `timeout_ms` elapses
/// (skips if no usable Python is available).
#[test]
fn spawn_script_enforces_timeout_kill() {
    let py = vivarium_core::resolve_python(None, None, None, None);
    let Ok((py_exe, _)) = py else {
        return;
    };
    let usable = std::process::Command::new(&py_exe)
        .args(["-c", "import sys"])
        .status()
        .is_ok_and(|s| s.success());
    if !usable {
        return;
    }

    let dir = std::env::temp_dir().join(format!("vivarium_sup_timeout_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let script = dir.join("sleep.py");
    std::fs::write(&script, "import time\ntime.sleep(30)\n").unwrap();

    let host = start_host(|_| {});
    let mut opts = ScriptOptions::new(&script);
    opts.python_executable = Some(py_exe);
    opts.timeout_ms = 300;
    let proc_id = host.spawn_script(&opts).expect("spawn");

    let mut exit_ev = None;
    let deadline = std::time::Instant::now() + Duration::from_secs(15);
    while std::time::Instant::now() < deadline {
        if let Some(HostEvent::ScriptExit {
            proc_id: id,
            timed_out,
            ..
        }) = host.wait_event(Some(Duration::from_millis(200)))
        {
            if id == proc_id {
                exit_ev = Some(timed_out);
                break;
            }
        }
    }
    assert_eq!(exit_ev, Some(true), "expected timeout kill");
    host.stop();
    let _ = std::fs::remove_dir_all(&dir);
}

/// Ensures [`vivarium_core::ShmArena::export_dlpack`] rejects rank mismatches, negative or
/// unaligned strides, and spans extending beyond the backing blob length.
#[test]
fn export_dlpack_rejects_invalid_strides_and_oob() {
    let host = start_host(|_| {});
    let (base, pin) = host
        .shm()
        .alloc_tensor(vivarium_core::DType::F32, &[2, 3], false, None)
        .unwrap();

    // Mismatched rank vs byte_strides.len()
    let mut bad_rank = base.clone();
    bad_rank.byte_strides = vec![4];
    assert!(host.shm().export_dlpack(&bad_rank).is_err());

    // Negative stride
    let mut neg_stride = base.clone();
    neg_stride.byte_strides = vec![-12, 4];
    assert!(host.shm().export_dlpack(&neg_stride).is_err());

    // Unaligned stride (not multiple of f32 byte size 4)
    let mut unaligned = base.clone();
    unaligned.byte_strides = vec![10, 4];
    assert!(host.shm().export_dlpack(&unaligned).is_err());

    // Out-of-bounds span (requires (2-1)*16 + (3-1)*4 + 4 = 28 > 24 bytes)
    let mut oob = base.clone();
    oob.byte_strides = vec![16, 4];
    assert!(host.shm().export_dlpack(&oob).is_err());

    // Valid descriptor succeeds and frees cleanly.
    let ptr = host.shm().export_dlpack(&base).unwrap();
    // SAFETY: `ptr` was just returned by `export_dlpack` and is freed exactly once.
    unsafe { ((*ptr).deleter.unwrap())(ptr) };
    drop(pin);
    host.stop();
}

/// Verifies the watcher thread evicts idle unauthenticated sessions after `handshake_timeout_ms`,
/// freeing the session slot for subsequent authenticated connections.
#[test]
fn handshake_timeout_evicts_unauthenticated_session() {
    let host = start_host(|cfg| {
        cfg.max_concurrent_sessions = 1;
        cfg.handshake_timeout_ms = 200;
    });
    let ep = host.endpoint();
    let tok = host.auth_token().to_string();

    // Occupy the single slot without sending rpc.handshake.
    let _idle = TestClient::connect(&ep);
    thread::sleep(Duration::from_millis(450));

    // After eviction, a valid client can connect and handshake.
    let mut valid = TestClient::connect(&ep);
    valid.handshake(&tok);
    valid.close();
    host.stop();
}

/// Ensures unauthenticated connections cannot starve authenticated `max_concurrent_sessions`,
/// duplicate handshakes are rejected, and invalid `protocolVersion` closes the socket.
#[test]
fn handshake_validation_and_unauthenticated_budget_isolation() {
    let host = start_host(|cfg| {
        cfg.max_concurrent_sessions = 1;
        cfg.handshake_timeout_ms = 10_000;
    });
    let ep = host.endpoint();
    let tok = host.auth_token().to_string();

    // Idle unauthenticated sockets must not consume the authenticated session cap.
    let _unauth1 = TestClient::connect(&ep);
    let _unauth2 = TestClient::connect(&ep);

    let mut bad_ver = TestClient::connect(&ep);
    bad_ver.send(&json!({
        "jsonrpc": "2.0",
        "id": 1,
        "method": "rpc.handshake",
        "params": { "protocolVersion": "9.9", "token": tok }
    }));
    let ver_err = bad_ver.recv();
    assert_eq!(ver_err["error"]["code"], rpc_code::INVALID_PARAMS);
    bad_ver.close();

    let mut valid = TestClient::connect(&ep);
    valid.handshake(&tok);

    // Duplicate handshake on an already-authenticated session returns INVALID_REQUEST.
    valid.send(&json!({
        "jsonrpc": "2.0",
        "id": 2,
        "method": "rpc.handshake",
        "params": { "protocolVersion": "0.1", "token": tok }
    }));
    let dup = valid.recv();
    assert_eq!(dup["error"]["code"], rpc_code::INVALID_REQUEST);

    // A second authenticated session exceeds max_concurrent_sessions = 1.
    let mut second = TestClient::connect(&ep);
    second.send(&json!({
        "jsonrpc": "2.0",
        "id": 3,
        "method": "rpc.handshake",
        "params": { "protocolVersion": "0.1", "token": tok }
    }));
    let full = second.recv();
    assert_eq!(full["error"]["code"], rpc_code::UNAUTHORIZED);
    second.close();
    valid.close();
    host.stop();
}

/// Verifies `$/cancelRequest` cancels a gate-queued request without HoL blocking and
/// that disconnecting while an `in_tx` command is executing defers `TxRollback`.
#[test]
fn non_blocking_gate_cancel_and_deferred_auto_rollback() {
    let host = start_host(|_| {});
    let ep = host.endpoint();
    let tok = host.auth_token().to_string();

    let mut c1 = TestClient::connect(&ep);
    let mut c2 = TestClient::connect(&ep);
    c1.handshake(&tok);
    c2.handshake(&tok);

    // c1 opens an interactive transaction and submits an in-flight command.
    c1.send(&json!({"jsonrpc":"2.0","id":10,"method":"rpc.tx.begin","params":{"label":"tx"}}));
    let (begin_req, tx_id) = match host.wait_event(Some(Duration::from_secs(2))).unwrap() {
        HostEvent::TxBegin { req_id, tx_id, .. } => (req_id, tx_id),
        other => panic!("expected TxBegin, got {other:?}"),
    };
    host.reply_ok(begin_req, b"null").unwrap();
    let _ = c1.recv();

    c1.send(&json!({"jsonrpc":"2.0","id":11,"method":"demo.set_val","params":{"x":7}}));
    let inflight_req = match host.wait_event(Some(Duration::from_secs(2))).unwrap() {
        HostEvent::Request { req_id, .. } => req_id,
        other => panic!("expected Request, got {other:?}"),
    };

    // c2 sends a writer command that waits in the gate, then immediately cancels it.
    c2.send(&json!({"jsonrpc":"2.0","id":20,"method":"demo.set_val","params":{"x":8}}));
    thread::sleep(Duration::from_millis(50));
    c2.send(&json!({"jsonrpc":"2.0","method":"$/cancelRequest","params":{"id":20}}));
    let cancelled = c2.recv();
    assert_eq!(cancelled["error"]["code"], rpc_code::OPERATION_CANCELLED);

    // Disconnect c1 while `inflight_req` is still executing; TxRollback must wait until reply.
    c1.close();
    let closed_ev = host.wait_event(Some(Duration::from_secs(2))).unwrap();
    assert!(matches!(closed_ev, HostEvent::SessionClosed { .. }));
    assert!(host.wait_event(Some(Duration::from_millis(100))).is_none());

    host.reply_ok(inflight_req, b"7").unwrap();
    let rb_req = match host.wait_event(Some(Duration::from_secs(2))).unwrap() {
        HostEvent::TxRollback {
            req_id, tx_id: t, ..
        } => {
            assert_eq!(t, tx_id);
            req_id
        }
        other => panic!("expected deferred TxRollback, got {other:?}"),
    };
    host.reply_ok(rb_req, b"null").unwrap();
    c2.close();
    host.stop();
}

/// Ensures non-finite progress values, duplicate `Content-Length`, empty-tensor stride
/// overflow, and read-only DLPack export are rejected, while non-session JSON is preserved.
#[test]
fn runtime_security_and_boundary_guards() {
    // Duplicate Content-Length header rejected.
    let dup_frame = b"Content-Length: 2\r\nContent-Length: 2\r\n\r\n{}";
    let mut cur = BufReader::new(dup_frame.as_slice());
    assert!(read_frame(&mut cur, 1024).is_err());

    // [0, i64::MAX] tensor layout yields 0 bytes instead of overflowing inner stride.
    let (bytes, strides) =
        vivarium_core::shm::compute_tensor_layout(DType::F32, &[0, i64::MAX]).unwrap();
    assert_eq!(bytes, 0);
    assert_eq!(strides, vec![0, 4]);

    // Non-session JSON preserved by purge_stale_sessions.
    let dir = std::env::temp_dir().join(format!("vivarium_disc_keep_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let user_json = dir.join("settings.json");
    std::fs::write(&user_json, b"{invalid json").unwrap();
    let tmp_json = dir.join(".tmp-123-abc.json");
    std::fs::write(&tmp_json, b"{}").unwrap();
    assert_eq!(purge_stale_sessions(&dir).unwrap(), 0);
    assert!(user_json.exists());
    assert!(tmp_json.exists());
    let _ = std::fs::remove_dir_all(&dir);

    // Read-only lease rejected by export_dlpack and NaN progress rejected by report_progress.
    let host = start_host(|_| {});
    let (ro_tensor, ro_pin) = host
        .shm()
        .alloc_tensor(DType::F32, &[2, 2], true, None)
        .unwrap();
    assert!(host.shm().export_dlpack(&ro_tensor).is_err());
    drop(ro_pin);

    let ep = host.endpoint();
    let tok = host.auth_token().to_string();
    let mut c = TestClient::connect(&ep);
    c.handshake(&tok);
    c.send(&json!({"jsonrpc":"2.0","id":1,"method":"demo.get_val","params":{"x":1}}));
    let req_id = match host.wait_event(Some(Duration::from_secs(2))).unwrap() {
        HostEvent::Request { req_id, .. } => req_id,
        other => panic!("expected Request, got {other:?}"),
    };
    assert!(host.report_progress(req_id, f64::NAN, None).is_err());
    assert!(host.report_progress(req_id, f64::INFINITY, None).is_err());
    host.reply_ok(req_id, br#"{"value":1}"#).unwrap();
    let _ = c.recv();
    c.close();
    host.stop();
}

/// Verifies LSP total header byte/line caps, pre-handshake disconnect on malformed or oversized
/// frames, `Host::reply_ok` JSON validation, and `ShmArena` closed-session allocation rejection.
#[test]
fn lsp_header_bounds_preauth_disconnect_reply_ok_and_shm_closed_session() {
    // 1. >64 header lines rejected even when each line is short.
    let many_lines = format!("{}Content-Length: 2\r\n\r\n{{}}", "X-A: 1\r\n".repeat(70));
    let mut cur = BufReader::new(many_lines.as_bytes());
    assert!(read_frame(&mut cur, 1024).is_err());

    // 2. >16 KiB total headers rejected even when line count <= 64.
    let big_headers = format!(
        "{}Content-Length: 2\r\n\r\n{{}}",
        format!("X-Pad: {}\r\n", "a".repeat(2000)).repeat(10)
    );
    let mut cur2 = BufReader::new(big_headers.as_bytes());
    assert!(read_frame(&mut cur2, 1024).is_err());

    // 3. Unauthenticated malformed JSON triggers PARSE_ERROR and immediate disconnect.
    let host = start_host(|_| {});
    let ep = host.endpoint();
    let tok = host.auth_token().to_string();
    let mut bad = TestClient::connect(&ep);
    vivarium_core::lsp::write_frame(&mut bad.writer, b"{not valid json").unwrap();
    let err_resp = bad.recv();
    assert_eq!(err_resp["error"]["code"], rpc_code::PARSE_ERROR);
    // Socket/pipe must be closed by the host (EOF or Windows ERROR_PIPE_NOT_CONNECTED).
    assert!(matches!(
        read_frame(&mut bad.reader, 1024),
        Ok(None) | Err(_)
    ));

    // 4. Unauthenticated frame exceeding 64 KiB cap is rejected and closed.
    let mut big = TestClient::connect(&ep);
    let oversized = format!(
        r#"{{"jsonrpc":"2.0","id":1,"method":"rpc.handshake","params":{{"pad":"{}"}}}}"#,
        "x".repeat(70_000)
    );
    let _ = vivarium_core::lsp::write_frame(&mut big.writer, oversized.as_bytes());
    let big_resp = big.recv();
    assert_eq!(big_resp["error"]["code"], rpc_code::PARSE_ERROR);
    assert!(matches!(
        read_frame(&mut big.reader, 1024),
        Ok(None) | Err(_)
    ));

    // 5. `Host::reply_ok` rejects invalid JSON without dropping `pending`, so valid retry succeeds.
    let mut c = TestClient::connect(&ep);
    c.send(&json!({
        "jsonrpc": "2.0",
        "id": 1,
        "method": "rpc.handshake",
        "params": {
            "protocolVersion": "0.1",
            "token": tok,
            "clientName": "rust-test",
            "clientPid": std::process::id()
        }
    }));
    let hs = c.recv();
    assert!(hs.get("result").is_some(), "handshake failed: {hs}");
    c.send(&json!({"jsonrpc":"2.0","id":2,"method":"demo.get_val","params":{"x":1}}));
    let req_id = match host.wait_event(Some(Duration::from_secs(2))).unwrap() {
        HostEvent::Request { req_id, .. } => req_id,
        other => panic!("expected Request, got {other:?}"),
    };
    assert!(host.reply_ok(req_id, b"{broken").is_err());
    // Schema-mismatched result (`42` instead of `EchoResult`) is rejected without dropping `pending`.
    assert!(host.reply_ok(req_id, b"42").is_err());
    assert!(host.publish_event("demo.updated", b"123").is_err());
    host.reply_ok(req_id, br#"{"value":42}"#).unwrap();
    let ok_resp = c.recv();
    assert_eq!(ok_resp["result"]["value"], 42);
    // Malformed params (non-object array) are rejected at the core boundary with -32602.
    c.send(&json!({"jsonrpc":"2.0","id":3,"method":"demo.get_val","params":[1,2]}));
    assert_eq!(c.recv()["error"]["code"], rpc_code::INVALID_PARAMS);
    c.close();
    host.stop();

    // 6. ShmArena rejects late allocations for sessions already released via disconnect.
    let arena = vivarium_core::ShmArena::new(None, 0, 0);
    assert_eq!(arena.release_session_leases(99), 0);
    assert!(arena.alloc_blob(64, false, Some(99)).is_err());
    assert_eq!(arena.total_allocated_bytes(), 0);
    assert_eq!(arena.active_lease_count(), 0);
}

/// Verifies `spawn_pipe_reader` preserves every byte of a >70 KiB single line when
/// `max_captured_output_bytes == 0` (unlimited) instead of truncating at the 64 KiB chunk boundary.
#[test]
fn spawn_script_preserves_long_line_across_64k_chunk_boundary() {
    let py = match vivarium_core::resolve_python(None, None, None, None) {
        Ok((exe, _)) => exe,
        Err(_) => return,
    };
    let host = start_host(|_| {});
    let script_dir = std::env::temp_dir().join(format!("vivarium_longline_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&script_dir);
    std::fs::create_dir_all(&script_dir).unwrap();
    let script_path = script_dir.join("long.py");
    std::fs::write(&script_path, "print('A' * 70000, flush=True)\n").unwrap();

    let mut opts = ScriptOptions::new(script_path);
    opts.python_executable = Some(py);
    opts.timeout_ms = 15_000;
    opts.max_captured_output_bytes = 0;
    let proc_id = host.spawn_script(&opts).unwrap();

    let mut captured = String::new();
    let deadline = std::time::Instant::now() + Duration::from_secs(15);
    while std::time::Instant::now() < deadline {
        if let Some(ev) = host.wait_event(Some(Duration::from_millis(500))) {
            match ev {
                HostEvent::ScriptOutput {
                    proc_id: p,
                    is_stderr: false,
                    text,
                } if p == proc_id => captured.push_str(&text),
                HostEvent::ScriptExit { proc_id: p, .. } if p == proc_id => break,
                _ => {}
            }
        }
    }
    let _ = std::fs::remove_dir_all(&script_dir);
    host.stop();
    assert_eq!(captured.len(), 70_000);
    assert!(captured.bytes().all(|b| b == b'A'));
}

/// Verifies core serializes pipelined in-transaction commands, queries, and commit strictly
/// one-at-a-time with `is_query == false`, and rejects duplicate in-flight request IDs.
#[test]
fn in_tx_pipeline_serializes_and_rejects_duplicate_wire_id() {
    let host = start_host(|_| {});
    let ep = host.endpoint();
    let tok = host.auth_token().to_string();
    let mut c = TestClient::connect(&ep);
    c.handshake(&tok);

    c.send(&json!({"jsonrpc":"2.0","id":10,"method":"rpc.tx.begin","params":{"label":"pipe"}}));
    let (begin_req, tx_id) = match host.wait_event(Some(Duration::from_secs(2))).unwrap() {
        HostEvent::TxBegin { req_id, tx_id, .. } => (req_id, tx_id),
        other => panic!("expected TxBegin, got {other:?}"),
    };
    host.reply_ok(begin_req, b"null").unwrap();
    assert_eq!(c.recv()["result"]["txId"], tx_id);

    // Pipeline command, query, second command, duplicate ID, and commit back-to-back.
    c.send(&json!({"jsonrpc":"2.0","id":101,"method":"demo.set_val","params":{"x":1}}));
    c.send(&json!({"jsonrpc":"2.0","id":102,"method":"demo.get_val","params":{"x":2}}));
    c.send(&json!({"jsonrpc":"2.0","id":101,"method":"demo.set_val","params":{"x":99}}));
    c.send(&json!({"jsonrpc":"2.0","id":103,"method":"demo.set_val","params":{"x":3}}));
    c.send(&json!({"jsonrpc":"2.0","id":104,"method":"rpc.tx.commit","params":{}}));

    // Duplicate wire ID 101 must fail immediately with -32600 while 101 is still in flight.
    let dup = c.recv();
    assert_eq!(dup["id"], 101);
    assert_eq!(dup["error"]["code"], rpc_code::INVALID_REQUEST);

    // Only the first in-tx command (101) may be visible until it completes.
    let r1 = match host.wait_event(Some(Duration::from_secs(2))).unwrap() {
        HostEvent::Request {
            req_id,
            tx_id: t,
            is_query,
            method,
            ..
        } => {
            assert_eq!(t, tx_id);
            assert!(!is_query);
            assert_eq!(method, "demo.set_val");
            req_id
        }
        other => panic!("expected first in-tx Request, got {other:?}"),
    };
    assert!(host.wait_event(Some(Duration::from_millis(60))).is_none());
    host.reply_ok(r1, b"1").unwrap();
    assert_eq!(c.recv()["id"], 101);

    // Next must be the in-tx query downgraded to `is_query == false`.
    let r2 = match host.wait_event(Some(Duration::from_secs(2))).unwrap() {
        HostEvent::Request {
            req_id,
            tx_id: t,
            is_query,
            method,
            ..
        } => {
            assert_eq!(t, tx_id);
            assert!(!is_query);
            assert_eq!(method, "demo.get_val");
            req_id
        }
        other => panic!("expected second in-tx Request, got {other:?}"),
    };
    assert!(host.wait_event(Some(Duration::from_millis(60))).is_none());
    host.reply_ok(r2, br#"{"value":2}"#).unwrap();
    assert_eq!(c.recv()["id"], 102);

    // Next must be the third in-tx command, still before TxCommit.
    let r3 = match host.wait_event(Some(Duration::from_secs(2))).unwrap() {
        HostEvent::Request {
            req_id,
            tx_id: t,
            is_query,
            method,
            ..
        } => {
            assert_eq!(t, tx_id);
            assert!(!is_query);
            assert_eq!(method, "demo.set_val");
            req_id
        }
        other => panic!("expected third in-tx Request, got {other:?}"),
    };
    assert!(host.wait_event(Some(Duration::from_millis(60))).is_none());
    host.reply_ok(r3, b"3").unwrap();
    assert_eq!(c.recv()["id"], 103);

    // Finally TxCommit is emitted only after all prior in-tx calls completed.
    let commit_req = match host.wait_event(Some(Duration::from_secs(2))).unwrap() {
        HostEvent::TxCommit {
            req_id, tx_id: t, ..
        } => {
            assert_eq!(t, tx_id);
            req_id
        }
        other => panic!("expected TxCommit, got {other:?}"),
    };
    host.reply_ok(commit_req, b"null").unwrap();
    assert_eq!(c.recv()["id"], 104);

    c.close();
    host.stop();
}

/// Verifies zero-byte SHM allocations enforce `MAX_LEASES_PER_SESSION` and `export_dlpack`
/// rejects unaligned byte offsets.
#[test]
fn shm_zero_byte_lease_cap_and_dlpack_offset_alignment() {
    let arena = vivarium_core::ShmArena::new(None, 0, 0);
    let mut pins = Vec::with_capacity(vivarium_core::shm::MAX_LEASES_PER_SESSION);
    for _ in 0..vivarium_core::shm::MAX_LEASES_PER_SESSION {
        let (_desc, pin) = arena.alloc_blob(0, false, Some(7)).unwrap();
        pins.push(pin);
    }
    assert!(arena.alloc_blob(0, false, Some(7)).is_err());
    drop(pins);
    assert_eq!(
        arena.release_session_leases(7),
        vivarium_core::shm::MAX_LEASES_PER_SESSION
    );
    assert_eq!(arena.active_lease_count(), 0);
    assert_eq!(arena.total_allocated_bytes(), 0);

    // Unaligned offset (1 byte into an f32 tensor) must fail DLPack export.
    let (mut tref, _pin) = arena.alloc_tensor(DType::F32, &[4], false, None).unwrap();
    tref.blob.offset_bytes = 1;
    tref.blob.byte_length = 16;
    assert!(arena.export_dlpack(&tref).is_err());
}
