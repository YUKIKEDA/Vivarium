mod generated;

use std::collections::BTreeMap;
use std::path::PathBuf;
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::Duration;

use generated::{
    dispatch_request, events, is_query, BinaryPacket, E2eAppHandler, EntityCreated, EntityKind,
    QuotaError, SceneEntity, SceneError, ShapeSpec, Vec2, SCHEMA_JSON,
};
use vivarium::{
    BlobRef, CancelToken, DType, Host, HostConfig, HostEvent, RequestContext, RpcError, TensorRef,
};

#[derive(Default)]
struct SceneState {
    next_id: i32,
    entities: Vec<SceneEntity>,
    snapshot: Option<(i32, Vec<SceneEntity>)>,
}

struct E2eAppImpl {
    state: Arc<Mutex<SceneState>>,
}

impl E2eAppHandler for E2eAppImpl {
    fn scene_create_entity(
        &mut self,
        ctx: &RequestContext<'_>,
        name: String,
        x: f64,
        y: f64,
        kind: EntityKind,
        r#from: String,
    ) -> Result<SceneEntity, SceneError> {
        if name.trim().is_empty() {
            return Err(SceneError::InvalidName {
                reason: "name must not be empty".to_string(),
            });
        }
        let mut st = self.state.lock().unwrap();
        st.next_id += 1;
        let mut meta = BTreeMap::new();
        meta.insert("from".to_string(), serde_json::json!(r#from));
        let entity = SceneEntity {
            id: st.next_id,
            name,
            kind,
            pos: Vec2 { x, y, z: 0.0 },
            tags: vec!["created".to_string()],
            meta,
        };
        st.entities.push(entity.clone());
        drop(st);
        let ev = serde_json::to_vec(&EntityCreated {
            entity: entity.clone(),
        })
        .unwrap();
        let _ = ctx.host.publish_event(events::SCENE_ENTITY_CREATED, &ev);
        Ok(entity)
    }

    fn scene_move_entity(
        &mut self,
        _ctx: &RequestContext<'_>,
        id: i32,
        dx: f64,
        dy: f64,
    ) -> Result<SceneEntity, SceneError> {
        let mut st = self.state.lock().unwrap();
        let ent = st
            .entities
            .iter_mut()
            .find(|e| e.id == id)
            .ok_or(SceneError::NotFound { id })?;
        ent.pos.x += dx;
        ent.pos.y += dy;
        Ok(ent.clone())
    }

    fn scene_list_entities(&mut self, _ctx: &RequestContext<'_>) -> Result<Vec<SceneEntity>, RpcError> {
        Ok(self.state.lock().unwrap().entities.clone())
    }

    fn scene_slow_task(
        &mut self,
        ctx: &RequestContext<'_>,
        steps: i32,
        step_ms: i32,
    ) -> Result<i32, RpcError> {
        let total = steps.max(1);
        for i in 0..total {
            if ctx.is_cancelled() {
                return Err(RpcError::cancelled());
            }
            thread::sleep(Duration::from_millis(step_ms.max(1) as u64));
            ctx.report_progress((i + 1) as f64 / total as f64, Some(&format!("step {}", i + 1)));
        }
        Ok(total)
    }

    fn scene_echo_bytes(
        &mut self,
        _ctx: &RequestContext<'_>,
        data: Vec<u8>,
    ) -> Result<Vec<u8>, RpcError> {
        Ok(data)
    }

    fn scene_echo_packet(
        &mut self,
        _ctx: &RequestContext<'_>,
        mut packet: BinaryPacket,
        shape: ShapeSpec,
    ) -> Result<BinaryPacket, RpcError> {
        let tag = match shape {
            ShapeSpec::Circle { .. } => "circle".to_string(),
            ShapeSpec::Box { note, .. } => format!("box:{note}"),
            ShapeSpec::Empty => "empty".to_string(),
        };
        packet.label = format!("{}:{tag}", packet.label);
        Ok(packet)
    }

    fn scene_check_quota(
        &mut self,
        _ctx: &RequestContext<'_>,
        requested: i64,
        tags: Vec<String>,
    ) -> Result<i64, QuotaError> {
        const LIMIT: i64 = 9_007_199_254_740_993; // (1 << 53) + 1
        if requested > LIMIT {
            return Err(QuotaError {
                limit: LIMIT,
                requested,
            });
        }
        Ok(requested + tags.len() as i64)
    }

    fn shm_alloc_matrix(
        &mut self,
        ctx: &RequestContext<'_>,
        rows: i64,
        cols: i64,
        fill_value: f32,
    ) -> Result<TensorRef, RpcError> {
        let (desc, pin) = ctx
            .alloc_tensor(DType::F32, &[rows, cols], false)
            .map_err(|e| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, e.to_string()))?;
        let count = (rows.max(0) * cols.max(0)) as usize;
        unsafe {
            let ptr = pin.as_mut_ptr().cast::<f32>();
            for i in 0..count {
                std::ptr::write(ptr.add(i), fill_value);
            }
        }
        let _ = pin.flush();
        Ok(desc)
    }

    fn shm_alloc_readonly_matrix(
        &mut self,
        ctx: &RequestContext<'_>,
        rows: i64,
        cols: i64,
        fill_value: f32,
    ) -> Result<TensorRef, RpcError> {
        let (desc, pin) = ctx
            .alloc_tensor(DType::F32, &[rows, cols], true)
            .map_err(|e| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, e.to_string()))?;
        let count = (rows.max(0) * cols.max(0)) as usize;
        unsafe {
            let ptr = pin.as_mut_ptr().cast::<f32>();
            for i in 0..count {
                std::ptr::write(ptr.add(i), fill_value);
            }
        }
        let _ = pin.flush();
        Ok(desc)
    }

    fn shm_sum_tensor(&mut self, ctx: &RequestContext<'_>, tensor: TensorRef) -> Result<f64, RpcError> {
        let pin = ctx
            .pin_lease(&tensor.blob.lease_id)
            .map_err(|e| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, e.to_string()))?;
        let offset = usize::try_from(tensor.blob.offset_bytes)
            .map_err(|_| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, "invalid offset"))?;
        let byte_len = usize::try_from(tensor.blob.byte_length)
            .map_err(|_| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, "invalid length"))?;
        let end = offset
            .checked_add(byte_len)
            .filter(|&e| e <= pin.byte_length())
            .ok_or_else(|| {
                RpcError::new(
                    vivarium::rpc_code::SHARED_MEMORY_ERROR,
                    "tensor ref exceeds pinned lease bounds",
                )
            })?;
        let _ = end;
        let count = byte_len / 4;
        let mut sum = 0.0f64;
        unsafe {
            let slice = std::slice::from_raw_parts(pin.as_ptr().cast::<f32>(), count);
            for &v in slice {
                sum += f64::from(v);
            }
        }
        Ok(sum)
    }

    fn shm_alloc_text_blob(&mut self, ctx: &RequestContext<'_>, text: String) -> Result<BlobRef, RpcError> {
        let bytes = text.as_bytes();
        let (desc, pin) = ctx
            .alloc_blob(bytes.len(), false)
            .map_err(|e| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, e.to_string()))?;
        unsafe {
            pin.as_mut_slice().copy_from_slice(bytes);
        }
        let _ = pin.flush();
        Ok(desc)
    }

    fn shm_alloc_host_owned_blob(
        &mut self,
        ctx: &RequestContext<'_>,
        text: String,
    ) -> Result<BlobRef, RpcError> {
        let bytes = text.as_bytes();
        let (desc, pin) = ctx
            .host
            .shm()
            .alloc_blob(bytes.len(), false, None)
            .map_err(|e| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, e.to_string()))?;
        unsafe {
            pin.as_mut_slice().copy_from_slice(bytes);
        }
        let _ = pin.flush();
        Ok(desc)
    }

    fn shm_read_text_blob(&mut self, ctx: &RequestContext<'_>, blob: BlobRef) -> Result<String, RpcError> {
        let pin = ctx
            .pin_lease(&blob.lease_id)
            .map_err(|e| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, e.to_string()))?;
        let len = usize::try_from(blob.byte_length)
            .ok()
            .filter(|&l| l <= pin.byte_length())
            .ok_or_else(|| {
                RpcError::new(
                    vivarium::rpc_code::SHARED_MEMORY_ERROR,
                    "blob ref exceeds pinned lease bounds",
                )
            })?;
        let s = unsafe { String::from_utf8_lossy(&pin.as_slice()[..len]).into_owned() };
        Ok(s)
    }
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() >= 3 && args[1] == "--emit-sdk" {
        generated::export_python_sdk(&PathBuf::from(&args[2])).expect("export python sdk");
        return;
    }

    let mut cfg = HostConfig::new(SCHEMA_JSON);
    cfg.enable_session_discovery = args.iter().any(|a| a == "--discovery");
    cfg.window_title = "E2E Rust Host".to_string();
    let host = Arc::new(Host::create(cfg).expect("create host"));
    host.start().expect("start host");

    println!(
        "{}",
        serde_json::json!({
            "endpoint": host.endpoint(),
            "token": host.auth_token(),
        })
    );
    use std::io::Write;
    let _ = std::io::stdout().flush();

    let state = Arc::new(Mutex::new(SceneState::default()));
    let cancels: Arc<Mutex<std::collections::HashMap<u64, CancelToken>>> =
        Arc::new(Mutex::new(std::collections::HashMap::new()));

    // Spawn a stdin watcher so closing stdin stops the host cleanly.
    let stop_host = Arc::clone(&host);
    thread::spawn(move || {
        let mut line = String::new();
        let _ = std::io::stdin().read_line(&mut line);
        stop_host.stop();
    });

    while let Some(ev) = host.wait_event(None) {
        match ev {
            HostEvent::Request {
                req_id,
                tx_id,
                session_id,
                method,
                payload_json,
                ..
            } => {
                let token = CancelToken::new();
                cancels.lock().unwrap().insert(req_id, token.clone());
                let parallel = is_query(&method) || method == "scene.slow_task";
                let h = Arc::clone(&host);
                let st = Arc::clone(&state);
                let c_map = Arc::clone(&cancels);
                let run_fn = move || {
                    let mut app = E2eAppImpl { state: st };
                    let ctx = RequestContext {
                        host: &h,
                        req_id,
                        tx_id,
                        session_id,
                        cancel: token,
                    };
                    match dispatch_request(&mut app, &ctx, &method, &payload_json) {
                        Ok(bytes) => {
                            let _ = h.reply_ok(req_id, &bytes);
                        }
                        Err(err) => {
                            let _ = h.reply_err(
                                req_id,
                                err.code,
                                &err.message,
                                err.data_json.as_deref(),
                            );
                        }
                    }
                    c_map.lock().unwrap().remove(&req_id);
                };
                if parallel {
                    thread::spawn(run_fn);
                } else {
                    run_fn();
                }
            }
            HostEvent::Cancel { target_req_id, .. } => {
                if let Some(tok) = cancels.lock().unwrap().get(&target_req_id) {
                    tok.cancel();
                }
            }
            HostEvent::TxBegin { req_id, .. } => {
                let mut st = state.lock().unwrap();
                st.snapshot = Some((st.next_id, st.entities.clone()));
                let _ = host.reply_ok(req_id, b"null");
            }
            HostEvent::TxCommit { req_id, .. } => {
                state.lock().unwrap().snapshot = None;
                let _ = host.reply_ok(req_id, b"null");
            }
            HostEvent::TxRollback { req_id, .. } => {
                let mut st = state.lock().unwrap();
                if let Some((next_id, entities)) = st.snapshot.take() {
                    st.next_id = next_id;
                    st.entities = entities;
                }
                let _ = host.reply_ok(req_id, b"null");
            }
            HostEvent::SessionClosed { .. }
            | HostEvent::ScriptOutput { .. }
            | HostEvent::ScriptExit { .. } => {}
        }
    }
}
