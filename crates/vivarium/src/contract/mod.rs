//! Native Rust contract builder, wire codecs, declarative DTO macros, and event-loop runner.
//!
//! Defines Vivarium RPC contracts directly in Rust without an external DSL file. Types declared
//! with [`crate::vivarium_enum!`], [`crate::vivarium_struct!`], and [`crate::vivarium_union!`] automatically register
//! normalized [`SchemaIr`] metadata and encode/decode JSON-RPC payloads (including Base64 `bytes`,
//! exact 64-bit integers, tagged unions, and field defaults).

mod codec;
mod macros;

pub use self::codec::*;
pub use self::macros::*;

use std::collections::{BTreeMap, HashMap, HashSet, VecDeque};
use std::marker::PhantomData;
use std::path::Path;
use std::sync::{Arc, Condvar, Mutex};
use std::thread;

use serde_json::Value;
use vivarium_core::{rpc_code, CoreError, Host, HostConfig, HostEvent};
use vivarium_schema::{EventIr, FieldIr, MethodIr, MethodKindIr, SchemaIr, SCHEMA_VERSION};

use crate::{export_python_sdk_from_json, CancelToken, RequestContext, RpcError};

/// Optional documentation and descriptor for a single RPC parameter.
pub struct ArgSpec<T: VivariumType> {
    /// Parameter wire name.
    name: &'static str,
    /// Optional default value used when omitted or explicitly `null` on top-level non-Option params.
    default: Option<T>,
    /// Optional summary emitted into normalized `SchemaIr`.
    summary: Option<&'static str>,
}

impl<T: VivariumType> ArgSpec<T> {
    /// Attaches a documentation summary to this parameter.
    pub fn doc(mut self, summary: &'static str) -> Self {
        self.summary = Some(summary);
        self
    }

    /// Decodes this parameter from a JSON-RPC `params` object map.
    fn decode(&self, map: &serde_json::Map<String, Value>) -> Result<T, String> {
        match map.get(self.name) {
            Some(raw) => {
                // Match C# / C++ semantics: explicit null on a defaulted non-Option parameter keeps the default.
                if raw.is_null() && !T::IS_OPTION {
                    if let Some(def) = &self.default {
                        return Ok(def.to_wire_clone());
                    }
                }
                T::from_wire(raw).map_err(|e| format!("parameter '{}': {e}", self.name))
            }
            None => {
                if let Some(def) = &self.default {
                    Ok(def.to_wire_clone())
                } else {
                    Err(format!("missing parameter '{}'", self.name))
                }
            }
        }
    }
}

/// Internal clone helper via wire round-trip so `ArgSpec<T>` does not require `Clone` bounds.
trait WireClone: VivariumType {
    /// Produces an independent copy of `self` by encoding and decoding its wire value.
    fn to_wire_clone(&self) -> Self {
        Self::from_wire(&self.to_wire()).expect("wire clone of validated default must succeed")
    }
}

impl<T: VivariumType> WireClone for T {}

/// Declares a required RPC parameter descriptor.
pub fn arg<T: VivariumType>(name: &'static str) -> ArgSpec<T> {
    ArgSpec {
        name,
        default: None,
        summary: None,
    }
}

/// Declares an optional RPC parameter descriptor with a typed default value.
pub fn arg_default<T: VivariumType>(name: &'static str, default_value: T) -> ArgSpec<T> {
    ArgSpec {
        name,
        default: Some(default_value),
        summary: None,
    }
}

/// Type-erased request dispatcher closure stored per wire method name.
type DispatchFn<H> = Arc<
    dyn Fn(&H, &RequestContext<'_>, &serde_json::Map<String, Value>) -> Result<Vec<u8>, RpcError>
        + Send
        + Sync,
>;

/// Callback invoked when a batch or interactive transaction begins.
pub type TxBeginFn<H> = Box<dyn Fn(&H, u64, &str) -> Result<(), String> + Send>;

/// Callback invoked when a transaction commits or rolls back.
pub type TxEndFn<H> = Box<dyn Fn(&H, u64) -> Result<(), String> + Send>;

/// Optional transaction lifecycle callbacks executed on the FIFO writer lane of [`Contract::run`].
pub struct TransactionCallbacks<H> {
    /// Invoked when a batch or interactive transaction begins.
    pub on_begin: TxBeginFn<H>,
    /// Invoked when a transaction commits.
    pub on_commit: TxEndFn<H>,
    /// Invoked when a transaction rolls back.
    pub on_rollback: TxEndFn<H>,
}

/// Internal work item dispatched onto the serialized FIFO writer lane.
enum SerialWork {
    /// Mutating command or transactional query request.
    Request {
        /// Native request token.
        req_id: u64,
        /// Active transaction ID (`0` outside a transaction).
        tx_id: u64,
        /// Originating session ID.
        session_id: u64,
        /// Wire RPC method name.
        method: String,
        /// Raw UTF-8 JSON parameter bytes.
        payload: Vec<u8>,
        /// Cancellation token registered for `req_id`.
        cancel: CancelToken,
    },
    /// Transaction begin event.
    TxBegin {
        /// Native request token to acknowledge.
        req_id: u64,
        /// Transaction identifier.
        tx_id: u64,
        /// Human-readable transaction label.
        label: String,
    },
    /// Transaction commit event.
    TxCommit {
        /// Native request token to acknowledge.
        req_id: u64,
        /// Transaction identifier.
        tx_id: u64,
    },
    /// Transaction rollback event.
    TxRollback {
        /// Native request token to acknowledge.
        req_id: u64,
        /// Transaction identifier.
        tx_id: u64,
    },
}

/// Shared FIFO queue state connecting the Poll thread to the serialized writer thread.
#[derive(Default)]
struct SerialQueueState {
    /// Pending serialized commands and transaction lifecycle events.
    items: VecDeque<SerialWork>,
    /// Set to `true` once the Poll loop finishes so the writer drains remaining items and exits.
    closed: bool,
}

/// Native Rust RPC contract builder, schema exporter, dispatcher, and event-loop runner.
pub struct Contract<H: Send + Sync + 'static> {
    /// Snake-case Python guest package identifier.
    package_name: String,
    /// Uppercase environment variable prefix.
    env_prefix: String,
    /// Session discovery folder name.
    app_folder: String,
    /// Deduplicated enum, struct, and union IR registry.
    registry: SchemaRegistry,
    /// Registered method IR entries.
    methods: Vec<MethodIr>,
    /// Registered broadcast event IR entries.
    events: Vec<EventIr>,
    /// Optional documentation summaries keyed by namespace name.
    namespace_docs: BTreeMap<String, String>,
    /// Fast lookup set of wire method names classified as read-only queries.
    queries: HashSet<String>,
    /// Registered dispatchers keyed by wire method name.
    dispatchers: HashMap<String, DispatchFn<H>>,
    /// Marker tying this contract builder to handler type `H`.
    _marker: PhantomData<fn() -> H>,
}

impl<H: Send + Sync + 'static> Contract<H> {
    /// Creates a new contract builder for `package_name`.
    pub fn new(package_name: impl Into<String>) -> Self {
        let pkg = package_name.into();
        let env_prefix = default_env_prefix(&pkg);
        let app_folder = default_app_folder(&pkg);
        Self {
            package_name: pkg,
            env_prefix,
            app_folder,
            registry: SchemaRegistry::new(),
            methods: Vec::new(),
            events: Vec::new(),
            namespace_docs: BTreeMap::new(),
            queries: HashSet::new(),
            dispatchers: HashMap::new(),
            _marker: PhantomData,
        }
    }

    /// Overrides the uppercase environment variable prefix.
    pub fn env_prefix(mut self, prefix: impl Into<String>) -> Self {
        self.env_prefix = prefix.into();
        self
    }

    /// Overrides the session discovery directory name.
    pub fn app_folder(mut self, folder: impl Into<String>) -> Self {
        self.app_folder = folder.into();
        self
    }

    /// Attaches a documentation summary to an already-registered RPC method.
    ///
    /// # Panics
    ///
    /// Panics if `wire_name` has not been registered on this contract.
    pub fn method_doc(mut self, wire_name: &str, summary: impl Into<String>) -> Self {
        let method = self
            .methods
            .iter_mut()
            .find(|m| m.wire_name == wire_name)
            .unwrap_or_else(|| panic!("unknown method '{wire_name}' for method_doc"));
        let text = summary.into();
        method.summary = if text.is_empty() { None } else { Some(text) };
        self
    }

    /// Attaches a documentation summary to a namespace emitted in generated Python SDK classes.
    pub fn namespace_doc(
        mut self,
        namespace: impl Into<String>,
        summary: impl Into<String>,
    ) -> Self {
        let text = summary.into();
        if !text.is_empty() {
            self.namespace_docs.insert(namespace.into(), text);
        }
        self
    }

    /// Attaches a documentation summary to a registered enum, struct, or union type.
    ///
    /// # Panics
    ///
    /// Panics if `type_name` is not registered in this contract's schema registry.
    pub fn type_doc(mut self, type_name: &str, summary: impl Into<String>) -> Self {
        let text = summary.into();
        let doc = if text.is_empty() { None } else { Some(text) };
        if let Some(e) = self.registry.enums.iter_mut().find(|x| x.name == type_name) {
            e.summary = doc;
        } else if let Some(s) = self
            .registry
            .structs
            .iter_mut()
            .find(|x| x.name == type_name)
        {
            s.summary = doc;
        } else if let Some(u) = self
            .registry
            .unions
            .iter_mut()
            .find(|x| x.name == type_name)
        {
            u.summary = doc;
        } else {
            panic!("unknown type '{type_name}' for type_doc");
        }
        self
    }

    /// Declares a typed broadcast event topic on this contract.
    ///
    /// # Panics
    ///
    /// Panics if `topic` is malformed, reserved, or already registered.
    pub fn event<P: VivariumType>(mut self, topic: &str, summary: &str) -> Self {
        let (ns, name) = split_wire_name(topic).unwrap_or_else(|e| panic!("{e}"));
        if self.events.iter().any(|ev| ev.topic == topic) {
            panic!("duplicate event topic '{topic}'");
        }
        P::register(&mut self.registry);
        self.events.push(EventIr {
            topic: topic.to_string(),
            namespace: ns,
            name,
            summary: if summary.is_empty() {
                None
            } else {
                Some(summary.to_string())
            },
            payload_type: P::type_ir(),
        });
        self
    }

    /// Internal helper registering a command or query dispatcher and its normalized [`MethodIr`].
    fn register_method(
        &mut self,
        kind: MethodKindIr,
        wire_name: &str,
        params: Vec<FieldIr>,
        return_type: Option<TypeRefIr>,
        error_type: Option<String>,
        dispatcher: DispatchFn<H>,
    ) {
        let (ns, name) = split_wire_name(wire_name).unwrap_or_else(|e| panic!("{e}"));
        if self.dispatchers.contains_key(wire_name) {
            panic!("duplicate RPC method wire name '{wire_name}'");
        }
        if kind == MethodKindIr::Query {
            self.queries.insert(wire_name.to_string());
        }
        self.methods.push(MethodIr {
            wire_name: wire_name.to_string(),
            namespace: ns,
            name,
            kind,
            summary: None,
            params,
            return_type,
            error_type,
        });
        self.dispatchers.insert(wire_name.to_string(), dispatcher);
    }

    /// Builds and validates the normalized [`SchemaIr`] represented by this contract.
    ///
    /// # Errors
    ///
    /// Returns a descriptive validation error if any invariant fails.
    pub fn schema_ir(&self) -> Result<SchemaIr, String> {
        let ir = SchemaIr {
            schema_version: SCHEMA_VERSION.to_string(),
            package_name: self.package_name.clone(),
            env_prefix: self.env_prefix.clone(),
            app_folder: self.app_folder.clone(),
            enums: self.registry.enums.clone(),
            structs: self.registry.structs.clone(),
            unions: self.registry.unions.clone(),
            methods: self.methods.clone(),
            events: self.events.clone(),
            namespace_docs: self.namespace_docs.clone(),
        };
        ir.validate().map_err(|e| e.to_string())?;
        Ok(ir)
    }

    /// Serializes the validated normalized [`SchemaIr`] to compact JSON.
    ///
    /// # Errors
    ///
    /// Returns a descriptive error if schema validation or JSON serialization fails.
    pub fn schema_json(&self) -> Result<String, String> {
        self.schema_ir()?
            .to_json_compact()
            .map_err(|e| e.to_string())
    }

    /// Exports the zero-dependency Python guest SDK generated from this contract under `out_dir`.
    ///
    /// # Errors
    ///
    /// Returns an error if schema validation, SDK generation, or filesystem writes fail.
    pub fn export_python_sdk(&self, out_dir: impl AsRef<Path>) -> Result<(), String> {
        export_python_sdk_from_json(&self.schema_json()?, out_dir)
    }

    /// Returns `true` when `method` is registered as a read-only query.
    pub fn is_query(&self, method: &str) -> bool {
        self.queries.contains(method)
    }

    /// Creates an unstarted [`Host`] configured with this contract's `SchemaIr`.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError::InvalidArgument`] when schema validation fails or listener setup errors.
    pub fn create_host(&self, mut config: HostConfig) -> Result<Host, CoreError> {
        config.schema_json = self.schema_json().map_err(CoreError::InvalidArgument)?;
        Host::create(config)
    }

    /// Serializes and broadcasts a typed event payload over `host`.
    ///
    /// # Errors
    ///
    /// Returns [`CoreError`] when serialization or publishing fails.
    pub fn publish_event<P: VivariumType>(
        &self,
        host: &Host,
        topic: &str,
        payload: &P,
    ) -> Result<(), CoreError> {
        let bytes = serde_json::to_vec(&payload.to_wire())
            .map_err(|e| CoreError::InvalidArgument(e.to_string()))?;
        host.publish_event(topic, &bytes)
    }

    /// Decodes `payload` and dispatches `method` to `handler`.
    ///
    /// Parse errors, non-object `params`, missing required arguments, type mismatches, and
    /// unknown method names return appropriate JSON-RPC error codes (`-32602` / `-32601`).
    pub fn dispatch(
        &self,
        handler: &H,
        ctx: &RequestContext<'_>,
        method: &str,
        payload: &[u8],
    ) -> Result<Vec<u8>, RpcError> {
        let Some(entry) = self.dispatchers.get(method) else {
            return Err(RpcError::new(
                rpc_code::METHOD_NOT_FOUND,
                format!("unknown method '{method}'"),
            ));
        };
        let raw_params: Value = if payload.is_empty() {
            Value::Null
        } else {
            serde_json::from_slice(payload)
                .map_err(|e| RpcError::invalid_params(format!("invalid JSON params: {e}")))?
        };
        let ir = self.schema_ir().map_err(RpcError::internal)?;
        let Some(m_ir) = ir.find_method(method) else {
            return Err(RpcError::new(
                rpc_code::METHOD_NOT_FOUND,
                format!("unknown method '{method}'"),
            ));
        };
        // Validate through the exact same SchemaIr wire firewall used by `vivarium-core`.
        let norm_params = ir
            .validate_and_normalize_params(m_ir, &raw_params)
            .map_err(RpcError::invalid_params)?;
        let params_map = norm_params
            .as_object()
            .ok_or_else(|| RpcError::invalid_params("RPC params must be a JSON object"))?;
        let out_bytes = entry(handler, ctx, params_map)?;
        let parsed_out: Value = if out_bytes.is_empty() {
            Value::Null
        } else {
            serde_json::from_slice(&out_bytes).map_err(|e| RpcError::internal(e.to_string()))?
        };
        let norm_out = ir
            .validate_and_normalize_result(m_ir, &parsed_out)
            .map_err(RpcError::internal)?;
        serde_json::to_vec(&norm_out).map_err(|e| RpcError::internal(e.to_string()))
    }

    /// Runs the blocking event loop routing queries in parallel and commands/transactions in FIFO order.
    ///
    /// Returns once [`Host::stop`] drains the event queue and every in-flight worker completes.
    pub fn run(
        &self,
        host: &Host,
        handler: Arc<H>,
        tx: Option<TransactionCallbacks<H>>,
        mut on_other_event: impl FnMut(vivarium_core::HostEvent),
    ) {
        let cancels: Arc<Mutex<HashMap<u64, CancelToken>>> = Arc::new(Mutex::new(HashMap::new()));
        let serial_pair = Arc::new((Mutex::new(SerialQueueState::default()), Condvar::new()));
        let query_pair = Arc::new((Mutex::new(QueryQueueState::default()), Condvar::new()));
        let query_worker_count = thread::available_parallelism()
            .map_or(4, |n| n.get().saturating_mul(2))
            .clamp(4, 32);

        thread::scope(|scope| {
            // Bounded query pool prevents OS thread exhaustion under concurrent read bursts.
            for _ in 0..query_worker_count {
                let q_pair = Arc::clone(&query_pair);
                let h_q = Arc::clone(&handler);
                let c_q = Arc::clone(&cancels);
                scope.spawn(move || loop {
                    let task = {
                        let (mu, cv) = &*q_pair;
                        let mut st = lock_unpoisoned(mu);
                        while st.items.is_empty() && !st.closed {
                            st = cv.wait(st).unwrap_or_else(|e| e.into_inner());
                        }
                        st.items.pop_front()
                    };
                    let Some(task) = task else {
                        break;
                    };
                    let ctx = RequestContext {
                        host,
                        req_id: task.req_id,
                        tx_id: task.tx_id,
                        session_id: task.session_id,
                        cancel: task.cancel,
                    };
                    let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                        self.dispatch(&h_q, &ctx, &task.method, &task.payload)
                    }))
                    .unwrap_or_else(|p| {
                        Err(RpcError::internal(format!(
                            "handler panicked: {}",
                            panic_payload_message(p.as_ref())
                        )))
                    });
                    lock_unpoisoned(&c_q).remove(&task.req_id);
                    send_reply(host, task.req_id, res);
                });
            }

            // Dedicated writer lane preserves FIFO ordering across commands and tx boundaries.
            let q_worker = Arc::clone(&serial_pair);
            let h_worker = Arc::clone(&handler);
            let c_worker = Arc::clone(&cancels);
            let tx_ref = tx;
            scope.spawn(move || loop {
                let work = {
                    let (mu, cv) = &*q_worker;
                    let mut st = lock_unpoisoned(mu);
                    while st.items.is_empty() && !st.closed {
                        st = cv.wait(st).unwrap_or_else(|e| e.into_inner());
                    }
                    st.items.pop_front()
                };
                let Some(item) = work else {
                    break;
                };
                match item {
                    SerialWork::Request {
                        req_id,
                        tx_id,
                        session_id,
                        method,
                        payload,
                        cancel,
                    } => {
                        let ctx = RequestContext {
                            host,
                            req_id,
                            tx_id,
                            session_id,
                            cancel,
                        };
                        // Contain handler panics so the serial writer lane keeps serving subsequent requests.
                        let res = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                            self.dispatch(&h_worker, &ctx, &method, &payload)
                        }))
                        .unwrap_or_else(|p| {
                            Err(RpcError::internal(format!(
                                "handler panicked: {}",
                                panic_payload_message(p.as_ref())
                            )))
                        });
                        lock_unpoisoned(&c_worker).remove(&req_id);
                        send_reply(host, req_id, res);
                    }
                    SerialWork::TxBegin {
                        req_id,
                        tx_id,
                        label,
                    } => {
                        let res = if let Some(cb) = &tx_ref {
                            std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                                (cb.on_begin)(&h_worker, tx_id, &label)
                            }))
                            .unwrap_or_else(|p| {
                                Err(format!(
                                    "transaction callback panicked: {}",
                                    panic_payload_message(p.as_ref())
                                ))
                            })
                        } else {
                            Ok(())
                        };
                        send_tx_reply(host, req_id, res);
                    }
                    SerialWork::TxCommit { req_id, tx_id } => {
                        let res = if let Some(cb) = &tx_ref {
                            std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                                (cb.on_commit)(&h_worker, tx_id)
                            }))
                            .unwrap_or_else(|p| {
                                Err(format!(
                                    "transaction callback panicked: {}",
                                    panic_payload_message(p.as_ref())
                                ))
                            })
                        } else {
                            Ok(())
                        };
                        send_tx_reply(host, req_id, res);
                    }
                    SerialWork::TxRollback { req_id, tx_id } => {
                        let res = if let Some(cb) = &tx_ref {
                            std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                                (cb.on_rollback)(&h_worker, tx_id)
                            }))
                            .unwrap_or_else(|p| {
                                Err(format!(
                                    "transaction callback panicked: {}",
                                    panic_payload_message(p.as_ref())
                                ))
                            })
                        } else {
                            Ok(())
                        };
                        send_tx_reply(host, req_id, res);
                    }
                }
            });

            // Block on the OS wakeup handle until an event arrives or Host::stop returns None.
            while let Some(ev) = host.wait_event(None) {
                match ev {
                    HostEvent::Request {
                        req_id,
                        tx_id,
                        session_id,
                        method,
                        payload_json: payload,
                        is_query,
                    } => {
                        let cancel = CancelToken::new();
                        lock_unpoisoned(&cancels).insert(req_id, cancel.clone());
                        if is_query && tx_id == 0 {
                            let (mu, cv) = &*query_pair;
                            lock_unpoisoned(mu).items.push_back(QueryWork {
                                req_id,
                                tx_id,
                                session_id,
                                method,
                                payload,
                                cancel,
                            });
                            cv.notify_one();
                        } else {
                            let (mu, cv) = &*serial_pair;
                            lock_unpoisoned(mu).items.push_back(SerialWork::Request {
                                req_id,
                                tx_id,
                                session_id,
                                method,
                                payload,
                                cancel,
                            });
                            cv.notify_one();
                        }
                    }
                    HostEvent::Cancel { target_req_id, .. } => {
                        if let Some(tok) = lock_unpoisoned(&cancels).get(&target_req_id) {
                            tok.cancel();
                        }
                    }
                    HostEvent::TxBegin {
                        req_id,
                        tx_id,
                        label,
                        ..
                    } => {
                        let (mu, cv) = &*serial_pair;
                        lock_unpoisoned(mu).items.push_back(SerialWork::TxBegin {
                            req_id,
                            tx_id,
                            label,
                        });
                        cv.notify_one();
                    }
                    HostEvent::TxCommit { req_id, tx_id, .. } => {
                        let (mu, cv) = &*serial_pair;
                        lock_unpoisoned(mu)
                            .items
                            .push_back(SerialWork::TxCommit { req_id, tx_id });
                        cv.notify_one();
                    }
                    HostEvent::TxRollback { req_id, tx_id, .. } => {
                        let (mu, cv) = &*serial_pair;
                        lock_unpoisoned(mu)
                            .items
                            .push_back(SerialWork::TxRollback { req_id, tx_id });
                        cv.notify_one();
                    }
                    other => {
                        let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                            on_other_event(other);
                        }));
                    }
                }
            }

            {
                let (mu, cv) = &*serial_pair;
                lock_unpoisoned(mu).closed = true;
                cv.notify_all();
            }
            {
                let (mu, cv) = &*query_pair;
                lock_unpoisoned(mu).closed = true;
                cv.notify_all();
            }
        });
    }
}

/// Concurrent read-only query work item dispatched to the bounded worker pool.
struct QueryWork {
    /// Core request ID passed to reply/progress calls.
    req_id: u64,
    /// Active transaction ID (always `0` for pool-dispatched queries).
    tx_id: u64,
    /// Originating guest session ID.
    session_id: u64,
    /// Wire RPC method name.
    method: String,
    /// Raw UTF-8 JSON parameter bytes.
    payload: Vec<u8>,
    /// Per-request cooperative cancellation token.
    cancel: CancelToken,
}

/// Shared FIFO queue state coordinating [`Contract::run`] query worker shutdown.
#[derive(Default)]
struct QueryQueueState {
    /// Pending query invocations waiting for a free pool worker.
    items: VecDeque<QueryWork>,
    /// Signals workers to exit once `items` drains after `Host::stop`.
    closed: bool,
}

/// Acquires `mutex`, recovering the inner guard if another thread panicked while holding it.
fn lock_unpoisoned<T>(mutex: &Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    mutex.lock().unwrap_or_else(|e| e.into_inner())
}

/// Extracts a readable message from a caught `std::panic::catch_unwind` payload.
fn panic_payload_message(payload: &(dyn std::any::Any + Send)) -> String {
    if let Some(msg) = payload.downcast_ref::<&str>() {
        (*msg).to_string()
    } else if let Some(msg) = payload.downcast_ref::<String>() {
        msg.clone()
    } else {
        "unknown panic".to_string()
    }
}

/// Replies to a standard RPC request with serialized JSON bytes or an error payload.
fn send_reply(host: &Host, req_id: u64, res: Result<Vec<u8>, RpcError>) {
    match res {
        Ok(bytes) => {
            if let Err(err) = host.reply_ok(req_id, &bytes) {
                if !matches!(err, vivarium_core::CoreError::NotFound(_)) {
                    let _ = host.reply_err(
                        req_id,
                        rpc_code::INTERNAL_ERROR,
                        &format!("failed to send RPC reply: {err}"),
                        None,
                    );
                }
            }
        }
        Err(err) => {
            let _ = host.reply_err(req_id, err.code, &err.message, err.data_json.as_deref());
        }
    }
}

/// Replies to a transaction lifecycle event with JSON `null` or `TRANSACTION_ABORTED`.
fn send_tx_reply(host: &Host, req_id: u64, res: Result<(), String>) {
    match res {
        Ok(()) => {
            let _ = host.reply_ok(req_id, b"null");
        }
        Err(msg) => {
            let _ = host.reply_err(req_id, rpc_code::TRANSACTION_ABORTED, &msg, None);
        }
    }
}

/// Generates clean `command*` / `query*` methods capturing `ArgSpec` values directly for dispatch.
macro_rules! impl_contract_methods {
    ($cmd_name:ident, $qry_name:ident $(, ($arg_id:ident, $spec_id:ident, $ty_id:ident))*) => {
        impl<H: Send + Sync + 'static> Contract<H> {
            /// Registers a state-mutating RPC command executed on the serialized writer lane.
            pub fn $cmd_name<$($ty_id,)* R, F>(
                mut self,
                wire_name: &str,
                specs: ($(ArgSpec<$ty_id>,)*),
                handler: F,
            ) -> Self
            where
                $($ty_id: VivariumType,)*
                R: VivariumReturn,
                F: Fn(&H, &RequestContext<'_> $(, $ty_id)*) -> R + Send + Sync + 'static,
            {
                let ($($spec_id,)*) = specs;
                let params = vec![$(
                    {
                        <$ty_id as VivariumType>::register(&mut self.registry);
                        let default = $spec_id.default.as_ref().map(|d| {
                            d.to_default_ir().unwrap_or_else(|e| {
                                panic!("invalid default for parameter '{}': {e}", $spec_id.name)
                            })
                        });
                        FieldIr {
                            name: $spec_id.name.to_string(),
                            ty: <$ty_id as VivariumType>::type_ir(),
                            default,
                            summary: $spec_id.summary.map(ToOwned::to_owned),
                        }
                    },
                )*];
                let (ret_ty, err_ty) = R::register_return(&mut self.registry);
                let dispatcher: DispatchFn<H> = Arc::new(move |h, ctx, map| {
                    $(
                        let $arg_id = $spec_id.decode(map).map_err(RpcError::invalid_params)?;
                    )*
                    let _ = map;
                    handler(h, ctx $(, $arg_id)*).into_rpc_result()
                });
                self.register_method(MethodKindIr::Command, wire_name, params, ret_ty, err_ty, dispatcher);
                self
            }

            /// Registers a read-only RPC query eligible for parallel execution outside transactions.
            pub fn $qry_name<$($ty_id,)* R, F>(
                mut self,
                wire_name: &str,
                specs: ($(ArgSpec<$ty_id>,)*),
                handler: F,
            ) -> Self
            where
                $($ty_id: VivariumType,)*
                R: VivariumReturn,
                F: Fn(&H, &RequestContext<'_> $(, $ty_id)*) -> R + Send + Sync + 'static,
            {
                let ($($spec_id,)*) = specs;
                let params = vec![$(
                    {
                        <$ty_id as VivariumType>::register(&mut self.registry);
                        let default = $spec_id.default.as_ref().map(|d| {
                            d.to_default_ir().unwrap_or_else(|e| {
                                panic!("invalid default for parameter '{}': {e}", $spec_id.name)
                            })
                        });
                        FieldIr {
                            name: $spec_id.name.to_string(),
                            ty: <$ty_id as VivariumType>::type_ir(),
                            default,
                            summary: $spec_id.summary.map(ToOwned::to_owned),
                        }
                    },
                )*];
                let (ret_ty, err_ty) = R::register_return(&mut self.registry);
                assert!(
                    ret_ty.is_some(),
                    "query method '{wire_name}' must return a non-void value"
                );
                let dispatcher: DispatchFn<H> = Arc::new(move |h, ctx, map| {
                    $(
                        let $arg_id = $spec_id.decode(map).map_err(RpcError::invalid_params)?;
                    )*
                    let _ = map;
                    handler(h, ctx $(, $arg_id)*).into_rpc_result()
                });
                self.register_method(MethodKindIr::Query, wire_name, params, ret_ty, err_ty, dispatcher);
                self
            }
        }
    };
}

impl_contract_methods!(command0, query0);
impl_contract_methods!(command1, query1, (a0, s0, T0));
impl_contract_methods!(command2, query2, (a0, s0, T0), (a1, s1, T1));
impl_contract_methods!(command3, query3, (a0, s0, T0), (a1, s1, T1), (a2, s2, T2));
impl_contract_methods!(
    command4,
    query4,
    (a0, s0, T0),
    (a1, s1, T1),
    (a2, s2, T2),
    (a3, s3, T3)
);
impl_contract_methods!(
    command5,
    query5,
    (a0, s0, T0),
    (a1, s1, T1),
    (a2, s2, T2),
    (a3, s3, T3),
    (a4, s4, T4)
);
impl_contract_methods!(
    command6,
    query6,
    (a0, s0, T0),
    (a1, s1, T1),
    (a2, s2, T2),
    (a3, s3, T3),
    (a4, s4, T4),
    (a5, s5, T5)
);
impl_contract_methods!(
    command7,
    query7,
    (a0, s0, T0),
    (a1, s1, T1),
    (a2, s2, T2),
    (a3, s3, T3),
    (a4, s4, T4),
    (a5, s5, T5),
    (a6, s6, T6)
);
impl_contract_methods!(
    command8,
    query8,
    (a0, s0, T0),
    (a1, s1, T1),
    (a2, s2, T2),
    (a3, s3, T3),
    (a4, s4, T4),
    (a5, s5, T5),
    (a6, s6, T6),
    (a7, s7, T7)
);
impl_contract_methods!(
    command9,
    query9,
    (a0, s0, T0),
    (a1, s1, T1),
    (a2, s2, T2),
    (a3, s3, T3),
    (a4, s4, T4),
    (a5, s5, T5),
    (a6, s6, T6),
    (a7, s7, T7),
    (a8, s8, T8)
);
impl_contract_methods!(
    command10,
    query10,
    (a0, s0, T0),
    (a1, s1, T1),
    (a2, s2, T2),
    (a3, s3, T3),
    (a4, s4, T4),
    (a5, s5, T5),
    (a6, s6, T6),
    (a7, s7, T7),
    (a8, s8, T8),
    (a9, s9, T9)
);
impl_contract_methods!(
    command11,
    query11,
    (a0, s0, T0),
    (a1, s1, T1),
    (a2, s2, T2),
    (a3, s3, T3),
    (a4, s4, T4),
    (a5, s5, T5),
    (a6, s6, T6),
    (a7, s7, T7),
    (a8, s8, T8),
    (a9, s9, T9),
    (a10, s10, T10)
);
impl_contract_methods!(
    command12,
    query12,
    (a0, s0, T0),
    (a1, s1, T1),
    (a2, s2, T2),
    (a3, s3, T3),
    (a4, s4, T4),
    (a5, s5, T5),
    (a6, s6, T6),
    (a7, s7, T7),
    (a8, s8, T8),
    (a9, s9, T9),
    (a10, s10, T10),
    (a11, s11, T11)
);

/// Unit tests exercising Rust contract schema registration, codecs, defaults, and error mapping.
#[cfg(test)]
mod tests {
    use super::*;
    use crate::{vivarium_enum, vivarium_struct, vivarium_union};
    use serde_json::json;

    vivarium_enum! {
        /// Test enum kind.
        pub enum SampleKind {
            /// First variant.
            Alpha = 0,
            /// Second variant.
            Beta = 1,
        }
    }

    vivarium_struct! {
        /// Test packet DTO covering defaults, Base64 bytes, and optional numbers.
        pub struct SamplePacket {
            /// Defaulted string label.
            pub label: String = "pkt".to_string(),
            /// Raw binary payload.
            pub payload: Vec<u8>,
            /// Defaulted empty list of binary chunks.
            pub chunks: Vec<Vec<u8>> = Vec::new(),
            /// Defaulted optional integer.
            pub tag_num: Option<i32> = Some(42),
            /// Optional binary trailer with absent default.
            pub extra: Option<Vec<u8>> = None,
        }
    }

    vivarium_union! {
        /// Test tagged union error.
        pub enum SampleErr {
            /// Named failure reason.
            Invalid {
                /// Error message.
                reason: String,
            },
            /// Unit variant without fields.
            Empty,
        }
    }

    /// Empty test handler struct.
    struct DummyHandler;

    /// Verifies Base64 round-trip encoding and rejection of malformed inputs.
    #[test]
    fn base64_roundtrip_and_errors() {
        let data = b"\x00\x01hello\xff";
        let encoded = encode_base64(data);
        assert_eq!(decode_base64(&encoded).unwrap(), data);
        assert!(decode_base64("abc").is_err());
        assert!(decode_base64("a=aa").is_err());
        assert!(decode_base64("aa=a").is_err());
        assert!(decode_base64("a?aa").is_err());
        // RFC 4648 §3.5 canonical zero pad-bits delegated to `vivarium_schema::wire`.
        assert!(decode_base64("AB==").is_err());
        assert!(decode_base64("AAB=").is_err());
    }

    /// Verifies 10-argument contracts, doc builders, and f32 overflow rejection through `dispatch`.
    #[test]
    fn supports_high_arity_docs_and_strict_f32_dispatch() {
        let contract = Contract::<DummyHandler>::new("wide_demo")
            .query10(
                "ops.sum10",
                (
                    arg::<i32>("a0"),
                    arg::<i32>("a1"),
                    arg::<i32>("a2"),
                    arg::<i32>("a3"),
                    arg::<i32>("a4"),
                    arg::<i32>("a5"),
                    arg::<i32>("a6"),
                    arg::<i32>("a7"),
                    arg::<i32>("a8"),
                    arg::<i32>("a9"),
                ),
                |_h, _ctx, a0, a1, a2, a3, a4, a5, a6, a7, a8, a9| {
                    a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7 + a8 + a9
                },
            )
            .query1("ops.f32_echo", (arg::<f32>("x"),), |_h, _ctx, x: f32| x)
            .method_doc("ops.sum10", "Sums ten integers.")
            .namespace_doc("ops", "Wide arithmetic operations.");
        let ir = contract.schema_ir().unwrap();
        assert_eq!(
            ir.namespace_docs.get("ops").map(String::as_str),
            Some("Wide arithmetic operations.")
        );
        assert_eq!(
            ir.find_method("ops.sum10").unwrap().summary.as_deref(),
            Some("Sums ten integers.")
        );
        let host = contract
            .create_host(HostConfig::new(contract.schema_json().unwrap()))
            .unwrap();
        let ctx = RequestContext {
            host: &host,
            req_id: 1,
            tx_id: 0,
            session_id: 0,
            cancel: CancelToken::new(),
        };
        let sum = contract
            .dispatch(
                &DummyHandler,
                &ctx,
                "ops.sum10",
                br#"{"a0":1,"a1":2,"a2":3,"a3":4,"a4":5,"a5":6,"a6":7,"a7":8,"a8":9,"a9":10}"#,
            )
            .unwrap();
        assert_eq!(serde_json::from_slice::<Value>(&sum).unwrap(), 55);
        // 1e308 overflows f32 to infinity and must be rejected with INVALID_PARAMS.
        let ovf = contract
            .dispatch(&DummyHandler, &ctx, "ops.f32_echo", br#"{"x":1e308}"#)
            .unwrap_err();
        assert_eq!(ovf.code, rpc_code::INVALID_PARAMS);
    }

    /// Verifies contract schema export, field defaults, union errors, and invalid params mapping.
    #[test]
    fn contract_schema_dispatch_and_python_export() {
        let contract = Contract::<DummyHandler>::new("rs_contract_demo")
            .query1(
                "ops.echo",
                (arg::<SamplePacket>("pkt"),),
                |_h, _ctx, pkt: SamplePacket| Ok::<SamplePacket, SampleErr>(pkt),
            )
            .query1(
                "ops.kind",
                (arg_default("kind", SampleKind::Beta),),
                |_h, _ctx, k: SampleKind| k,
            );

        let ir = contract.schema_ir().expect("valid schema IR");
        assert_eq!(ir.env_prefix, "RS_CONTRACT_DEMO");
        assert_eq!(ir.app_folder, "RsContractDemo");

        let dir = std::env::temp_dir().join(format!(
            "vivarium_rs_contract_export_{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        contract.export_python_sdk(&dir).expect("export succeeds");
        assert!(dir.join("rs_contract_demo/__init__.py").is_file());
        let _ = std::fs::remove_dir_all(&dir);

        let host = contract
            .create_host(HostConfig::new(contract.schema_json().unwrap()))
            .expect("host creation succeeds");
        let ctx = RequestContext {
            host: &host,
            req_id: 1,
            tx_id: 0,
            session_id: 0,
            cancel: CancelToken::new(),
        };
        let out = contract
            .dispatch(
                &DummyHandler,
                &ctx,
                "ops.echo",
                br#"{"pkt":{"payload":"AAEC"}}"#,
            )
            .expect("dispatch succeeds");
        let decoded: Value = serde_json::from_slice(&out).unwrap();
        assert_eq!(decoded["label"], "pkt");
        assert_eq!(decoded["payload"], "AAEC");
        assert_eq!(decoded["chunks"], json!([]));
        assert_eq!(decoded["tag_num"], 42);
        assert!(decoded["extra"].is_null());

        // Malformed array params must return InvalidParams (-32602).
        let err = contract
            .dispatch(&DummyHandler, &ctx, "ops.kind", b"[1,2]")
            .unwrap_err();
        assert_eq!(err.code, rpc_code::INVALID_PARAMS);

        // Explicit null on a defaulted non-Option parameter keeps the default.
        let k_out = contract
            .dispatch(&DummyHandler, &ctx, "ops.kind", br#"{"kind":null}"#)
            .expect("null keeps default");
        assert_eq!(serde_json::from_slice::<Value>(&k_out).unwrap(), 1);
    }

    /// Ensures duplicate event topic registration panics immediately at builder time.
    #[test]
    #[should_panic(expected = "duplicate event topic")]
    fn rejects_duplicate_event_topic() {
        let _ = Contract::<DummyHandler>::new("dup_ev")
            .event::<SampleKind>("ev.dup", "first")
            .event::<SampleKind>("ev.dup", "second");
    }

    /// Verifies `Contract::run` isolates panics in commands and queries into `-32603` responses
    /// without killing the serial writer lane or hanging callers.
    #[test]
    fn contract_run_isolates_handler_panics() {
        use std::io::BufReader;
        use vivarium_core::lsp::{read_frame, write_frame};
        use vivarium_core::transport::connect_client;

        let contract = Contract::<DummyHandler>::new("panic_demo")
            .command0("ops.boom_cmd", (), |_h, _ctx| -> i32 { panic!("cmd-boom") })
            .query0("ops.boom_qry", (), |_h, _ctx| -> i32 { panic!("qry-boom") })
            .command0("ops.ok_cmd", (), |_h, _ctx| -> i32 { 42 });
        let host = Arc::new(
            contract
                .create_host(HostConfig::new(String::new()))
                .expect("create host"),
        );
        host.start().expect("start host");

        let h_loop = Arc::clone(&host);
        let loop_thread = thread::spawn(move || {
            contract.run(&h_loop, Arc::new(DummyHandler), None, |_| {});
        });

        let split = connect_client(&host.endpoint()).expect("connect client");
        let mut reader = BufReader::new(split.reader);
        let mut writer = split.writer;
        let call = |reader: &mut BufReader<_>, writer: &mut _, id: u64, method: &str, params| {
            let body = serde_json::to_vec(&json!({
                "jsonrpc": "2.0",
                "id": id,
                "method": method,
                "params": params,
            }))
            .unwrap();
            write_frame(writer, &body).unwrap();
            let raw = read_frame(reader, 1024 * 1024)
                .unwrap()
                .expect("response frame");
            serde_json::from_slice::<Value>(&raw).unwrap()
        };

        let hs = call(
            &mut reader,
            &mut writer,
            1,
            "rpc.handshake",
            json!({
                "protocolVersion": vivarium_core::PROTOCOL_VERSION,
                "token": host.auth_token(),
                "clientName": "panic-test",
                "clientPid": std::process::id(),
            }),
        );
        assert!(hs.get("result").is_some(), "handshake failed: {hs}");

        let cmd_err = call(&mut reader, &mut writer, 2, "ops.boom_cmd", json!({}));
        assert_eq!(cmd_err["error"]["code"], rpc_code::INTERNAL_ERROR);
        assert!(cmd_err["error"]["message"]
            .as_str()
            .unwrap()
            .contains("cmd-boom"));

        let qry_err = call(&mut reader, &mut writer, 3, "ops.boom_qry", json!({}));
        assert_eq!(qry_err["error"]["code"], rpc_code::INTERNAL_ERROR);
        assert!(qry_err["error"]["message"]
            .as_str()
            .unwrap()
            .contains("qry-boom"));

        // Writer lane must still process subsequent commands cleanly after the panic.
        let ok_res = call(&mut reader, &mut writer, 4, "ops.ok_cmd", json!({}));
        assert_eq!(ok_res["result"], 42);

        host.stop();
        loop_thread.join().unwrap();
    }
}
