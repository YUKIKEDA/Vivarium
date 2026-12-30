//! Unit tests verifying code generation across all 6 target languages for edge-case schemas.

use std::path::Path;

use vivarium_codegen::cpp::generate_cpp_host;
use vivarium_codegen::csharp::generate_csharp_host;
use vivarium_codegen::go_gen::generate_go_host;
use vivarium_codegen::python::generate_python_sdk;
use vivarium_codegen::rust_gen::generate_rust_host;
use vivarium_codegen::ts_gen::generate_ts_host;
use vivarium_codegen::CodegenOptions;
use vivarium_schema::parse_schema_str;

/// Builds an edge-case schema exercising nested `bytes`, `u64::MAX`/`i64::MIN` defaults,
/// reserved keywords across languages, and mutual container references.
fn edge_case_schema() -> vivarium_schema::SchemaIr {
    let idl = r#"
        struct NodeA {
            items: List<NodeB> = [],
            payloads: List<Payload> = [],
        }
        struct NodeB {
            parent_list: List<NodeA> = [],
            nested_opt_bytes: List<Option<bytes>> = [],
            nested_map_bytes: Map<string, List<bytes>>,
            max_u64: u64 = 18446744073709551615,
            min_i64: i64 = -9223372036854775808,
            opt_num: Option<i32> = 42,
            concept: string = "a\nb\tc",
            self: string = "ok",
            handler: string = "h",
        }
        union Payload {
            Self { flag: bool = true, node: NodeA },
            Empty,
        }
        namespace ops {
            command run(
                concept: i32 = 1,
                handler: string = "x",
                requires: bool = false,
                opt_num: Option<i32> = 7,
                data: List<Option<bytes>> = [],
            ) -> NodeB;
        }
    "#;
    parse_schema_str(idl, Path::new("edge.viv"), "edge_pkg", "EDGE", "edge_pkg")
        .expect("parse edge-case schema")
}

/// Verifies Rust host generation emits recursive nested-`bytes` Base64 helpers, `self_`, and `u64` defaults.
#[test]
fn rust_codegen_handles_nested_bytes_keywords_and_u64_max() {
    let ir = edge_case_schema();
    let files = generate_rust_host(&ir).expect("rust codegen");
    let code = &files[0].content;
    assert!(code.contains("pub struct B64Ref"));
    assert!(code.contains("pub struct B64Owned"));
    assert!(code.contains("__b64_ser_nodeb_nested_opt_bytes"));
    assert!(code.contains("__b64_de_nodeb_nested_opt_bytes"));
    assert!(code.contains("18446744073709551615u64"));
    // `self` and `Self` must use trailing `_`, never illegal `r#self` / `r#Self`.
    assert!(!code.contains("r#self"));
    assert!(!code.contains("r#Self"));
    assert!(code.contains("pub self_: String"));
    assert!(code.contains("Self_ {"));
}

/// Verifies C++20 codegen emits forward struct declarations, `!is_null()` default checks,
/// `ULL` / `i64::MIN` literals, and C++20 keyword escaping (`concept_`, `requires_`).
#[test]
fn cpp_codegen_handles_forward_decls_null_defaults_and_keywords() {
    let ir = edge_case_schema();
    let files = generate_cpp_host(&ir, &CodegenOptions::default()).expect("cpp codegen");
    let code = &files[0].content;
    assert!(code.contains("struct NodeA;"));
    assert!(code.contains("struct NodeB;"));
    assert!(code.contains("struct PayloadSelf;"));
    assert!(code.contains("struct PayloadEmpty;"));
    assert!(code.contains("using Payload = std::variant<PayloadSelf, PayloadEmpty>;"));
    // NodeA references List<Payload> while Payload::Self holds NodeA by value,
    // so NodeA must be defined before PayloadSelf.
    let node_a_pos = code.find("struct NodeA {").expect("NodeA definition");
    let payload_self_pos = code
        .find("struct PayloadSelf {")
        .expect("PayloadSelf definition");
    assert!(node_a_pos < payload_self_pos);
    assert!(code.contains("18446744073709551615ULL"));
    assert!(code.contains("(-9223372036854775807LL - 1)"));
    assert!(code.contains("concept_"));
    assert!(code.contains("requires_"));
    assert!(code.contains("!params.at(\"concept\").is_null()"));
    assert!(code.contains("!_j.at(\"max_u64\").is_null()"));
    // Nullable Option param keeps plain contains() so explicit null becomes std::nullopt.
    assert!(code.contains("params.contains(\"opt_num\") ?"));
}

/// Verifies C#, Go, TypeScript, and Python codegen emit valid `u64::MAX` defaults and scope-safe parameter names.
#[test]
fn csharp_go_ts_python_codegen_handle_u64_max_and_keywords() {
    let ir = edge_case_schema();

    let cs = generate_csharp_host(&ir, &CodegenOptions::default()).expect("cs codegen");
    let cs_code = &cs[0].content;
    assert!(cs_code.contains("18446744073709551615UL"));
    assert!(cs_code.contains("handler_"));

    let go = generate_go_host(&ir, &CodegenOptions::default()).expect("go codegen");
    let go_code = &go[0].content;
    assert!(go_code.contains("uint64(18446744073709551615)"));
    assert!(go_code.contains("handler_"));

    let ts = generate_ts_host(&ir).expect("ts codegen");
    let ts_code = &ts[0].content;
    assert!(ts_code.contains("18446744073709551615n"));
    assert!(ts_code.contains("handler_"));

    let py = generate_python_sdk(&ir).expect("py codegen");
    let models = py
        .iter()
        .find(|f| f.relative_path.ends_with("_models.py"))
        .expect("_models.py");
    assert!(models.content.contains("18446744073709551615"));
}

/// Verifies control-character escaping across Python, Rust, and naming helpers.
#[test]
fn naming_escapes_control_chars_and_handles_edge_identifiers() {
    assert_eq!(
        vivarium_codegen::naming::py_string_literal("a\0b\x1bc\x7f"),
        "\"a\\x00b\\x1bc\\x7f\""
    );
    assert_eq!(vivarium_codegen::naming::to_pascal_case("_"), "_");
    assert_eq!(vivarium_codegen::naming::to_pascal_case("1abc"), "_1abc");
    assert_eq!(vivarium_codegen::naming::rust_raw_ident("gen"), "r#gen");
    assert_eq!(vivarium_codegen::naming::rust_raw_ident("self"), "self_");
    assert_eq!(vivarium_codegen::naming::rust_raw_ident("Self"), "Self_");
}
