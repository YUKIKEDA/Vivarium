//! Property-based tests verifying collision-free Python SDK generation under adversarial names.

use std::collections::{BTreeMap, HashSet};

use proptest::prelude::*;
use vivarium_codegen::generate_python_sdk;
use vivarium_schema::{
    EventIr, FieldIr, MethodIr, MethodKindIr, SchemaIr, StructIr, TypeRefIr, UnionIr,
    UnionVariantIr, SCHEMA_VERSION,
};

/// Collision-heavy identifier pool exercising keywords, `_` suffixes, and reserved client names.
const COLLISION_POOL: &[&str] = &[
    "from",
    "from_",
    "close",
    "close_",
    "ping",
    "ping_",
    "timeout",
    "timeout_",
    "on_progress",
    "on_progress_",
    "params",
    "raw",
    "_conn",
    "_conn_",
    "kind",
    "to_wire",
    "from_wire",
    "a_b",
    "aB",
];

/// Verifies every `def ` parameter list in generated Python source contains unique identifiers.
fn assert_no_duplicate_params(file_name: &str, content: &str) {
    for line in content.lines() {
        let trimmed = line.trim();
        let Some(rest) = trimmed
            .strip_prefix("async def ")
            .or_else(|| trimmed.strip_prefix("def "))
        else {
            continue;
        };
        let Some(open) = rest.find('(') else {
            continue;
        };
        let Some(close) = rest.find(')') else {
            continue;
        };
        let mut seen = HashSet::new();
        for raw_arg in rest[open + 1..close].split(',') {
            let arg = raw_arg.trim();
            if arg.is_empty() || arg == "*" {
                continue;
            }
            // Strip type annotations, defaults, and `*`/`**` prefixes to compare bare parameter names.
            let name = arg
                .split(':')
                .next()
                .unwrap_or("")
                .split('=')
                .next()
                .unwrap_or("")
                .trim()
                .trim_start_matches('*');
            assert!(
                seen.insert(name.to_string()),
                "duplicate parameter `{name}` in {file_name}: {trimmed}"
            );
        }
    }
}

/// Samples a deduplicated subset of identifiers from `COLLISION_POOL`.
fn pool_subset(max_len: usize) -> impl Strategy<Value = Vec<String>> {
    prop::collection::btree_set(prop::sample::select(COLLISION_POOL), 0..=max_len)
        .prop_map(|set| set.into_iter().map(str::to_string).collect())
}

proptest! {
    #![proptest_config(ProptestConfig::with_cases(48))]

    /// Verifies arbitrary combinations of colliding identifiers emit valid, duplicate-free Python SDKs.
    #[test]
    fn collision_heavy_schemas_produce_unique_python_signatures(
        struct_names in pool_subset(8),
        variant_names in pool_subset(6),
        param_names in pool_subset(8),
        top_methods in pool_subset(6),
        event_names in pool_subset(5),
    ) {
        let to_fields = |names: &[String]| -> Vec<FieldIr> {
            names
                .iter()
                .map(|n| FieldIr {
                    name: n.clone(),
                    ty: TypeRefIr::String,
                    default: None,
                    summary: None,
                })
                .collect()
        };
        // Union variants forbid field name "kind" at SchemaIr validation time.
        let v_fields: Vec<FieldIr> = variant_names
            .iter()
            .filter(|n| n.as_str() != "kind")
            .map(|n| FieldIr {
                name: n.clone(),
                ty: TypeRefIr::I32,
                default: None,
                summary: None,
            })
            .collect();
        let methods: Vec<MethodIr> = top_methods
            .iter()
            .map(|name| MethodIr {
                wire_name: name.clone(),
                namespace: String::new(),
                name: name.clone(),
                kind: MethodKindIr::Command,
                summary: None,
                params: to_fields(&param_names),
                return_type: Some(TypeRefIr::I32),
                error_type: None,
            })
            .collect();
        let events: Vec<EventIr> = event_names
            .iter()
            .map(|name| EventIr {
                topic: format!("ev.{name}"),
                namespace: "ev".to_string(),
                name: name.clone(),
                summary: None,
                payload_type: TypeRefIr::Bool,
            })
            .collect();

        let ir = SchemaIr {
            schema_version: SCHEMA_VERSION.to_string(),
            package_name: "prop_codegen".to_string(),
            env_prefix: "PROP_CODEGEN".to_string(),
            app_folder: "PropCodegen".to_string(),
            enums: Vec::new(),
            structs: vec![StructIr {
                name: "CollidingDto".to_string(),
                summary: None,
                fields: to_fields(&struct_names),
            }],
            unions: vec![UnionIr {
                name: "CollidingUnion".to_string(),
                summary: None,
                variants: vec![UnionVariantIr {
                    name: "Branch".to_string(),
                    summary: None,
                    fields: v_fields,
                }],
            }],
            methods,
            events,
            namespace_docs: BTreeMap::new(),
        };
        ir.validate().expect("generated IR is valid");

        let files = generate_python_sdk(&ir).expect("python codegen succeeds");
        for f in &files {
            if f.relative_path.ends_with(".py") || f.relative_path.ends_with(".pyi") {
                assert_no_duplicate_params(&f.relative_path, &f.content);
            }
        }
    }
}
