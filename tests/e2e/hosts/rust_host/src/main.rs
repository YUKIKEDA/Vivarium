//! End-to-end Rust host harness defined natively via [`vivarium::contract`].
//!
//! Supports `--emit-sdk <dir>` to export the generated Python SDK, or launches a live IPC host
//! printing `{endpoint, token}` JSON to stdout and stopping cleanly when stdin closes.

use std::collections::BTreeMap;
use std::path::PathBuf;
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::Duration;

use vivarium::{
    arg, arg_default, vivarium_enum, vivarium_struct, vivarium_union, BlobRef, Contract, DType,
    HostConfig, RequestContext, RpcError, TensorRef, TransactionCallbacks,
};

vivarium_enum! {
    /// Entity kind enum.
    pub enum EntityKind {
        /// Mesh geometry.
        Mesh = 0,
        /// Sensor node.
        Sensor = 1,
    }
}

vivarium_struct! {
    /// 2D point struct with defaulted z coordinate.
    pub struct Vec2 {
        /// Horizontal coordinate.
        pub x: f64,
        /// Vertical coordinate.
        pub y: f64,
        /// Depth coordinate defaulting to `0.0`.
        pub z: f64 = 0.0,
    }
}

vivarium_struct! {
    /// Scene entity DTO.
    pub struct SceneEntity {
        /// Unique entity identifier.
        pub id: i32,
        /// Display name.
        pub name: String,
        /// Entity classification enum.
        pub kind: EntityKind,
        /// Entity position.
        pub pos: Vec2,
        /// Optional entity tags defaulting to `[]`.
        pub tags: Vec<String> = Vec::new(),
        /// Arbitrary metadata map.
        pub meta: BTreeMap<String, serde_json::Value>,
    }
}

vivarium_union! {
    /// Tagged union domain error.
    pub enum SceneError {
        /// Referenced entity identifier does not exist.
        NotFound {
            /// Missing entity ID.
            id: i32,
        },
        /// Supplied entity name failed validation.
        InvalidName {
            /// Validation error detail.
            reason: String,
        },
        /// Scene is locked for mutations.
        Locked,
    }
}

vivarium_struct! {
    /// Event payload broadcast on scene changes.
    pub struct EntityCreated {
        /// Newly created entity snapshot.
        pub entity: SceneEntity,
    }
}

vivarium_struct! {
    /// Binary DTO exercising nested `bytes`, defaults, and `Option<i32> = 42`.
    pub struct BinaryPacket {
        /// Defaulted packet label.
        pub label: String = "pkt".to_string(),
        /// Raw binary payload.
        pub payload: Vec<u8>,
        /// Defaulted empty list of binary chunks.
        pub chunks: Vec<Vec<u8>> = Vec::new(),
        /// Optional binary trailer defaulting to `null`.
        pub extra: Option<Vec<u8>> = None,
        /// Optional integer tag defaulting to `42`.
        pub tag_num: Option<i32> = Some(42),
    }
}

vivarium_union! {
    /// Tagged union parameter exercising union deserialization and variant defaults.
    pub enum ShapeSpec {
        /// Circular shape variant.
        Circle {
            /// Circle radius.
            radius: f64,
        },
        /// Rectangular shape variant with defaulted note.
        Box {
            /// Box width.
            w: f64,
            /// Box height.
            h: f64,
            /// Defaulted note label.
            note: String = "box".to_string(),
        },
        /// Fieldless empty variant.
        Empty,
    }
}

vivarium_struct! {
    /// Struct (non-union) domain error exercising `throws <Struct>` and 64-bit precision.
    pub struct QuotaError {
        /// Configured quota ceiling.
        pub limit: i64,
        /// Requested amount exceeding the limit.
        pub requested: i64,
    }
}

/// Mutable scene graph state shared across request handler threads.
#[derive(Default)]
struct SceneState {
    /// Monotonic identifier assigned to newly created scene entities.
    next_id: i32,
    /// Ordered collection of live entities in the scene.
    entities: Vec<SceneEntity>,
    /// Single-level checkpoint captured on `tx_begin` and restored on `tx_rollback`.
    snapshot: Option<(i32, Vec<SceneEntity>)>,
}

/// Request handler backing the native Rust E2E RPC contract.
#[derive(Default)]
struct E2eAppImpl {
    /// Shared mutex-protected scene state.
    state: Mutex<SceneState>,
}

impl E2eAppImpl {
    /// Validates and appends a scene entity, then publishes `scene.entity_created`.
    fn scene_create_entity(
        &self,
        ctx: &RequestContext<'_>,
        name: String,
        x: f64,
        y: f64,
        kind: EntityKind,
        from: String,
    ) -> Result<SceneEntity, SceneError> {
        if name.trim().is_empty() {
            return Err(SceneError::InvalidName {
                reason: "name must not be empty".to_string(),
            });
        }
        let mut st = self.state.lock().unwrap();
        st.next_id += 1;
        let mut meta = BTreeMap::new();
        meta.insert("from".to_string(), serde_json::json!(from));
        let entity = SceneEntity {
            id: st.next_id,
            name,
            kind,
            pos: Vec2 { x, y, z: 0.0 },
            tags: vec!["created".to_string()],
            meta,
        };
        st.entities.push(entity.clone());
        // Release the mutex before sending the broadcast event over IPC.
        drop(st);
        let ev = serde_json::to_vec(&vivarium::VivariumType::to_wire(&EntityCreated {
            entity: entity.clone(),
        }))
        .unwrap();
        let _ = ctx.host.publish_event("scene.entity_created", &ev);
        Ok(entity)
    }

    /// Translates an existing entity by `(dx, dy)` or returns `SceneError::NotFound`.
    fn scene_move_entity(&self, id: i32, dx: f64, dy: f64) -> Result<SceneEntity, SceneError> {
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

    /// Returns a cloned snapshot of all entities currently in the scene.
    fn scene_list_entities(&self) -> Vec<SceneEntity> {
        self.state.lock().unwrap().entities.clone()
    }

    /// Runs a cancellable multi-step sleep loop emitting `$/progress` after each step.
    fn scene_slow_task(
        &self,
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
            ctx.report_progress(
                (i + 1) as f64 / total as f64,
                Some(&format!("step {}", i + 1)),
            );
        }
        Ok(total)
    }

    /// Tags `packet.label` with the discriminated `ShapeSpec` variant and returns it.
    fn scene_echo_packet(&self, mut packet: BinaryPacket, shape: ShapeSpec) -> BinaryPacket {
        let tag = match shape {
            ShapeSpec::Circle { .. } => "circle".to_string(),
            ShapeSpec::Box { note, .. } => format!("box:{note}"),
            ShapeSpec::Empty => "empty".to_string(),
        };
        packet.label = format!("{}:{tag}", packet.label);
        packet
    }

    /// Enforces a quota above IEEE-754 safe-integer precision to test 64-bit integer round-trips.
    fn scene_check_quota(&self, requested: i64, tags: Vec<String>) -> Result<i64, QuotaError> {
        /// `(1 << 53) + 1`, chosen specifically to detect lossy `f64` coercion.
        const LIMIT: i64 = 9_007_199_254_740_993;
        if requested > LIMIT {
            return Err(QuotaError {
                limit: LIMIT,
                requested,
            });
        }
        Ok(requested + tags.len() as i64)
    }

    /// Allocates a `rows x cols` `f32` shared tensor and fills every cell with `fill_value`.
    fn shm_alloc_matrix_impl(
        &self,
        ctx: &RequestContext<'_>,
        rows: i64,
        cols: i64,
        fill_value: f32,
        read_only: bool,
    ) -> Result<TensorRef, RpcError> {
        let (desc, pin) = ctx
            .alloc_tensor(DType::F32, &[rows, cols], read_only)
            .map_err(|e| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, e.to_string()))?;
        let count = (rows.max(0) * cols.max(0)) as usize;
        // SAFETY: `alloc_tensor` guarantees a writable, `f32`-aligned mapping of `count * 4`
        // bytes, kept live by `pin` for the loop.
        unsafe {
            let ptr = pin.as_mut_ptr().cast::<f32>();
            for i in 0..count {
                std::ptr::write(ptr.add(i), fill_value);
            }
        }
        let _ = pin.flush();
        Ok(desc)
    }

    /// Pins a shared-memory `f32` tensor lease and returns the `f64` sum of its elements.
    fn shm_sum_tensor(&self, ctx: &RequestContext<'_>, tensor: TensorRef) -> Result<f64, RpcError> {
        if tensor.dtype != vivarium::DType::F32 {
            return Err(RpcError::new(
                vivarium::rpc_code::SHARED_MEMORY_ERROR,
                "expected f32 tensor dtype",
            ));
        }
        let (expected_bytes, expected_strides) =
            vivarium::compute_tensor_layout(tensor.dtype, &tensor.shape).map_err(|e| {
                RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, e.to_string())
            })?;
        if tensor.byte_strides != expected_strides
            || tensor.blob.byte_length != expected_bytes as u64
        {
            return Err(RpcError::new(
                vivarium::rpc_code::SHARED_MEMORY_ERROR,
                "expected contiguous f32 tensor layout",
            ));
        }
        let pin = ctx
            .pin_lease(&tensor.blob.lease_id)
            .map_err(|e| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, e.to_string()))?;
        let offset = usize::try_from(tensor.blob.offset_bytes).map_err(|_| {
            RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, "invalid offset")
        })?;
        let byte_len = usize::try_from(tensor.blob.byte_length)
            .ok()
            .filter(|&l| l % 4 == 0)
            .ok_or_else(|| {
                RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, "invalid length")
            })?;
        let end = offset
            .checked_add(byte_len)
            .filter(|&e| e <= pin.byte_length())
            .ok_or_else(|| {
                RpcError::new(
                    vivarium::rpc_code::SHARED_MEMORY_ERROR,
                    "tensor ref exceeds pinned lease bounds",
                )
            })?;
        let mut sum = 0.0f64;
        // SAFETY: `pin` stays alive for this block and `end <= pin.byte_length()` was verified above.
        // Reading bytes with `from_ne_bytes` respects `offset` without assuming `f32` pointer alignment.
        unsafe {
            let bytes = &pin.as_slice()[offset..end];
            for &chunk in bytes.as_chunks::<4>().0 {
                sum += f64::from(f32::from_ne_bytes(chunk));
            }
        }
        Ok(sum)
    }

    /// Allocates a shared-memory blob containing the UTF-8 bytes of `text`.
    fn shm_alloc_blob_impl(
        &self,
        ctx: &RequestContext<'_>,
        text: String,
        host_owned: bool,
    ) -> Result<BlobRef, RpcError> {
        let bytes = text.as_bytes();
        let owner = if host_owned {
            None
        } else {
            Some(ctx.session_id)
        };
        let (desc, pin) = ctx
            .host
            .shm()
            .alloc_blob(bytes.len(), false, owner)
            .map_err(|e| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, e.to_string()))?;
        // SAFETY: `alloc_blob` allocated exactly `bytes.len()` writable bytes pinned by `pin`.
        unsafe {
            pin.as_mut_slice().copy_from_slice(bytes);
        }
        let _ = pin.flush();
        Ok(desc)
    }

    /// Pins a shared-memory blob lease and decodes its validated slice as lossy UTF-8.
    fn shm_read_text_blob(
        &self,
        ctx: &RequestContext<'_>,
        blob: BlobRef,
    ) -> Result<String, RpcError> {
        let pin = ctx
            .pin_lease(&blob.lease_id)
            .map_err(|e| RpcError::new(vivarium::rpc_code::SHARED_MEMORY_ERROR, e.to_string()))?;
        let offset = usize::try_from(blob.offset_bytes).ok();
        let len = usize::try_from(blob.byte_length).ok();
        let (offset, end) = match (offset, len) {
            (Some(o), Some(l)) => o
                .checked_add(l)
                .filter(|&e| e <= pin.byte_length())
                .map(|e| (o, e)),
            _ => None,
        }
        .ok_or_else(|| {
            RpcError::new(
                vivarium::rpc_code::SHARED_MEMORY_ERROR,
                "blob ref exceeds pinned lease bounds",
            )
        })?;
        // SAFETY: `pin` keeps the mapping live and `offset <= end <= pin.byte_length()` was verified above.
        let s = unsafe { String::from_utf8_lossy(&pin.as_slice()[offset..end]).into_owned() };
        Ok(s)
    }
}

/// Builds the canonical `e2e_app` contract matching the other four E2E host implementations.
fn build_contract() -> Contract<E2eAppImpl> {
    Contract::<E2eAppImpl>::new("e2e_app")
        .event::<EntityCreated>("scene.entity_created", "Fired when an entity is created.")
        .command5(
            "scene.create_entity",
            (
                arg::<String>("name"),
                arg::<f64>("x"),
                arg::<f64>("y"),
                arg_default("kind", EntityKind::Mesh),
                arg_default("from", "default".to_string()),
            ),
            |app, ctx, name, x, y, kind, from| app.scene_create_entity(ctx, name, x, y, kind, from),
        )
        .command3(
            "scene.move_entity",
            (arg::<i32>("id"), arg::<f64>("dx"), arg::<f64>("dy")),
            |app, _ctx, id, dx, dy| app.scene_move_entity(id, dx, dy),
        )
        .query0("scene.list_entities", (), |app, _ctx| {
            app.scene_list_entities()
        })
        .command2(
            "scene.slow_task",
            (arg::<i32>("steps"), arg::<i32>("step_ms")),
            |app, ctx, steps, step_ms| app.scene_slow_task(ctx, steps, step_ms),
        )
        .query1(
            "scene.echo_bytes",
            (arg::<Vec<u8>>("data"),),
            |_app, _ctx, data| data,
        )
        .query2(
            "scene.echo_packet",
            (arg::<BinaryPacket>("packet"), arg::<ShapeSpec>("shape")),
            |app, _ctx, packet, shape| app.scene_echo_packet(packet, shape),
        )
        .query2(
            "scene.check_quota",
            (
                arg::<i64>("requested"),
                arg_default::<Vec<String>>("tags", Vec::new()),
            ),
            |app, _ctx, requested, tags| app.scene_check_quota(requested, tags),
        )
        .command3(
            "shm.alloc_matrix",
            (
                arg::<i64>("rows"),
                arg::<i64>("cols"),
                arg::<f32>("fill_value"),
            ),
            |app, ctx, rows, cols, fill| app.shm_alloc_matrix_impl(ctx, rows, cols, fill, false),
        )
        .command3(
            "shm.alloc_readonly_matrix",
            (
                arg::<i64>("rows"),
                arg::<i64>("cols"),
                arg::<f32>("fill_value"),
            ),
            |app, ctx, rows, cols, fill| app.shm_alloc_matrix_impl(ctx, rows, cols, fill, true),
        )
        .query1(
            "shm.sum_tensor",
            (arg::<TensorRef>("tensor"),),
            |app, ctx, tensor| app.shm_sum_tensor(ctx, tensor),
        )
        .command1(
            "shm.alloc_text_blob",
            (arg::<String>("text"),),
            |app, ctx, text| app.shm_alloc_blob_impl(ctx, text, false),
        )
        .command1(
            "shm.alloc_host_owned_blob",
            (arg::<String>("text"),),
            |app, ctx, text| app.shm_alloc_blob_impl(ctx, text, true),
        )
        .query1(
            "shm.read_text_blob",
            (arg::<BlobRef>("blob"),),
            |app, ctx, blob| app.shm_read_text_blob(ctx, blob),
        )
}

/// Entry point supporting `--emit-sdk <dir>` and live IPC host execution with optional `--discovery`.
fn main() {
    let contract = build_contract();
    let args: Vec<String> = std::env::args().collect();
    if args.len() >= 3 && args[1] == "--emit-sdk" {
        contract
            .export_python_sdk(PathBuf::from(&args[2]))
            .expect("export python sdk");
        return;
    }

    let mut cfg = HostConfig::new(String::new());
    cfg.enable_session_discovery = args.iter().any(|a| a == "--discovery");
    cfg.window_title = "E2E Rust Host".to_string();
    let host = Arc::new(contract.create_host(cfg).expect("create host"));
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

    // Spawn a stdin watcher so closing stdin stops the host cleanly.
    let stop_host = Arc::clone(&host);
    thread::spawn(move || {
        let mut line = String::new();
        let _ = std::io::stdin().read_line(&mut line);
        stop_host.stop();
    });

    let app = Arc::new(E2eAppImpl::default());
    let tx = TransactionCallbacks {
        on_begin: Box::new(|h: &E2eAppImpl, _tx_id, _label| {
            let mut st = h.state.lock().unwrap();
            st.snapshot = Some((st.next_id, st.entities.clone()));
            Ok(())
        }),
        on_commit: Box::new(|h: &E2eAppImpl, _tx_id| {
            h.state.lock().unwrap().snapshot = None;
            Ok(())
        }),
        on_rollback: Box::new(|h: &E2eAppImpl, _tx_id| {
            let mut st = h.state.lock().unwrap();
            if let Some((next_id, entities)) = st.snapshot.take() {
                st.next_id = next_id;
                st.entities = entities;
            }
            Ok(())
        }),
    };
    contract.run(&host, app, Some(tx), |_| {});
}
