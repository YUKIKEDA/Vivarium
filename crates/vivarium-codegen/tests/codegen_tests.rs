//! Unit tests verifying Python guest SDK generation from normalized `SchemaIr` documents.

use vivarium_codegen::generate_python_sdk;
use vivarium_schema::{
    DefaultValueIr, EnumIr, EnumMemberIr, FieldIr, MethodIr, MethodKindIr, SchemaIr, StructIr,
    TypeRefIr, UnionIr, UnionVariantIr, SCHEMA_VERSION,
};

/// Builds an edge-case `SchemaIr` exercising nested `bytes`, `u64::MAX`/`i64::MIN` defaults,
/// Python reserved keywords, enums, unions, and mutual container references.
fn edge_case_schema() -> SchemaIr {
    let ir = SchemaIr {
        schema_version: SCHEMA_VERSION.to_string(),
        package_name: "edge_pkg".to_string(),
        env_prefix: "EDGE".to_string(),
        app_folder: "edge_pkg".to_string(),
        enums: vec![EnumIr {
            name: "Mode".to_string(),
            summary: Some("Execution mode.".to_string()),
            members: vec![
                EnumMemberIr {
                    name: "Fast".to_string(),
                    value: 0,
                    summary: None,
                },
                EnumMemberIr {
                    name: "Accurate".to_string(),
                    value: 1,
                    summary: None,
                },
            ],
        }],
        structs: vec![
            StructIr {
                name: "NodeA".to_string(),
                summary: None,
                fields: vec![
                    FieldIr {
                        name: "items".to_string(),
                        ty: TypeRefIr::List {
                            element: Box::new(TypeRefIr::Struct {
                                name: "NodeB".to_string(),
                            }),
                        },
                        default: Some(DefaultValueIr::EmptyList),
                        summary: None,
                    },
                    FieldIr {
                        name: "payloads".to_string(),
                        ty: TypeRefIr::List {
                            element: Box::new(TypeRefIr::Union {
                                name: "Payload".to_string(),
                            }),
                        },
                        default: Some(DefaultValueIr::EmptyList),
                        summary: None,
                    },
                ],
            },
            StructIr {
                name: "NodeB".to_string(),
                summary: None,
                fields: vec![
                    FieldIr {
                        name: "nested_opt_bytes".to_string(),
                        ty: TypeRefIr::List {
                            element: Box::new(TypeRefIr::Option {
                                inner: Box::new(TypeRefIr::Bytes),
                            }),
                        },
                        default: Some(DefaultValueIr::EmptyList),
                        summary: None,
                    },
                    FieldIr {
                        name: "max_u64".to_string(),
                        ty: TypeRefIr::U64,
                        default: Some(DefaultValueIr::UInt(u64::MAX)),
                        summary: None,
                    },
                    FieldIr {
                        name: "min_i64".to_string(),
                        ty: TypeRefIr::I64,
                        default: Some(DefaultValueIr::Int(i64::MIN)),
                        summary: None,
                    },
                    FieldIr {
                        name: "mode".to_string(),
                        ty: TypeRefIr::Enum {
                            name: "Mode".to_string(),
                        },
                        default: Some(DefaultValueIr::EnumVariant {
                            enum_name: "Mode".to_string(),
                            member: "Fast".to_string(),
                            int_value: 0,
                        }),
                        summary: None,
                    },
                    FieldIr {
                        name: "from".to_string(),
                        ty: TypeRefIr::String,
                        default: Some(DefaultValueIr::String("a\nb\tc".to_string())),
                        summary: None,
                    },
                ],
            },
        ],
        unions: vec![UnionIr {
            name: "Payload".to_string(),
            summary: None,
            variants: vec![
                UnionVariantIr {
                    name: "Data".to_string(),
                    summary: None,
                    fields: vec![FieldIr {
                        name: "flag".to_string(),
                        ty: TypeRefIr::Bool,
                        default: Some(DefaultValueIr::Bool(true)),
                        summary: None,
                    }],
                },
                UnionVariantIr {
                    name: "Empty".to_string(),
                    summary: None,
                    fields: Vec::new(),
                },
            ],
        }],
        methods: vec![MethodIr {
            wire_name: "ops.run".to_string(),
            namespace: "ops".to_string(),
            name: "run".to_string(),
            kind: MethodKindIr::Command,
            summary: Some("Runs edge-case operation.".to_string()),
            params: vec![
                FieldIr {
                    name: "from".to_string(),
                    ty: TypeRefIr::String,
                    default: Some(DefaultValueIr::String("x".to_string())),
                    summary: None,
                },
                FieldIr {
                    name: "opt_num".to_string(),
                    ty: TypeRefIr::Option {
                        inner: Box::new(TypeRefIr::I32),
                    },
                    default: Some(DefaultValueIr::Int(7)),
                    summary: None,
                },
                FieldIr {
                    name: "data".to_string(),
                    ty: TypeRefIr::List {
                        element: Box::new(TypeRefIr::Option {
                            inner: Box::new(TypeRefIr::Bytes),
                        }),
                    },
                    default: Some(DefaultValueIr::EmptyList),
                    summary: None,
                },
            ],
            return_type: Some(TypeRefIr::Struct {
                name: "NodeB".to_string(),
            }),
            error_type: Some("Payload".to_string()),
        }],
        events: Vec::new(),
        namespace_docs: std::collections::BTreeMap::new(),
    };
    // Validate the constructed IR up front so generator failures isolate codegen bugs.
    ir.validate().expect("edge-case IR is valid");
    ir
}

/// Verifies Python SDK generation emits models, keyword escaping, `u64::MAX`, enums, unions, and stubs.
#[test]
fn python_codegen_handles_u64_max_keywords_unions_and_bytes() {
    let ir = edge_case_schema();
    let py = generate_python_sdk(&ir).expect("python codegen");

    // Verify wire identifiers matching Python keywords receive trailing `_` while preserving bounds.
    let models = py
        .iter()
        .find(|f| f.relative_path == "edge_pkg/_models.py")
        .expect("_models.py");
    assert!(models.content.contains("class Mode"));
    assert!(models.content.contains("18446744073709551615"));
    assert!(models.content.contains("-9223372036854775808"));
    assert!(models.content.contains("from_: str"));
    assert!(models.content.contains("class PayloadError"));

    let init = py
        .iter()
        .find(|f| f.relative_path == "edge_pkg/__init__.py")
        .expect("__init__.py");
    assert!(init.content.contains("def run("));
    assert!(init.content.contains("from_: str = \"x\""));

    assert!(py
        .iter()
        .any(|f| f.relative_path == "edge_pkg/__init__.pyi"));
    assert!(py.iter().any(|f| f.relative_path == "edge_pkg/_runtime.py"));
    assert!(py.iter().any(|f| f.relative_path == "edge_pkg/_shm.py"));
    assert!(py.iter().any(|f| f.relative_path == "edge_pkg/py.typed"));
    assert!(py.iter().any(|f| f.relative_path == "pyproject.toml"));
}

/// Verifies control-character escaping and casing helpers used by Python SDK generation.
#[test]
fn naming_escapes_control_chars_and_handles_edge_identifiers() {
    assert_eq!(
        vivarium_codegen::naming::py_string_literal("a\0b\x1bc\x7f"),
        "\"a\\x00b\\x1bc\\x7f\""
    );
    assert_eq!(vivarium_codegen::naming::python_ident("from"), "from_");
    assert_eq!(vivarium_codegen::naming::python_ident("self"), "self_");
    assert_eq!(vivarium_codegen::naming::to_pascal_case("_"), "_");
    assert_eq!(vivarium_codegen::naming::to_pascal_case("1abc"), "_1abc");
}

/// Verifies top-level methods and parameters colliding with `Client` built-ins are disambiguated
/// with a trailing `_` while preserving exact wire method names and parameter dictionary keys.
#[test]
fn python_codegen_disambiguates_reserved_client_attrs_and_params() {
    let make_method = |name: &str, params: Vec<FieldIr>| MethodIr {
        wire_name: name.to_string(),
        namespace: String::new(),
        name: name.to_string(),
        kind: MethodKindIr::Command,
        summary: Some(format!("Colliding method {name}.")),
        params,
        return_type: None,
        error_type: None,
    };
    let ir = SchemaIr {
        schema_version: SCHEMA_VERSION.to_string(),
        package_name: "torture_pkg".to_string(),
        env_prefix: "TORTURE".to_string(),
        app_folder: "torture_pkg".to_string(),
        enums: Vec::new(),
        structs: Vec::new(),
        unions: Vec::new(),
        methods: vec![
            make_method(
                "close",
                vec![
                    FieldIr {
                        name: "timeout".to_string(),
                        ty: TypeRefIr::I32,
                        default: None,
                        summary: None,
                    },
                    FieldIr {
                        name: "on_progress".to_string(),
                        ty: TypeRefIr::String,
                        default: Some(DefaultValueIr::String("ok".to_string())),
                        summary: None,
                    },
                    FieldIr {
                        name: "on_progress_".to_string(),
                        ty: TypeRefIr::String,
                        default: Some(DefaultValueIr::String("dup".to_string())),
                        summary: None,
                    },
                    FieldIr {
                        name: "params".to_string(),
                        ty: TypeRefIr::I32,
                        default: Some(DefaultValueIr::Int(1)),
                        summary: None,
                    },
                    FieldIr {
                        name: "raw".to_string(),
                        ty: TypeRefIr::I32,
                        default: Some(DefaultValueIr::Int(2)),
                        summary: None,
                    },
                ],
            ),
            make_method("close_", Vec::new()),
            make_method("ping", Vec::new()),
            make_method("transaction", Vec::new()),
        ],
        events: vec![
            vivarium_schema::EventIr {
                topic: "ev.a_b".to_string(),
                namespace: "ev".to_string(),
                name: "a_b".to_string(),
                summary: None,
                payload_type: TypeRefIr::Bool,
            },
            vivarium_schema::EventIr {
                topic: "ev_a_b".to_string(),
                namespace: String::new(),
                name: "ev_a_b".to_string(),
                summary: None,
                payload_type: TypeRefIr::Bool,
            },
        ],
        namespace_docs: std::collections::BTreeMap::new(),
    };
    ir.validate().expect("torture IR is valid");

    let py = generate_python_sdk(&ir).expect("python codegen");
    let init = py
        .iter()
        .find(|f| f.relative_path == "torture_pkg/__init__.py")
        .expect("__init__.py");
    let stub = py
        .iter()
        .find(|f| f.relative_path == "torture_pkg/__init__.pyi")
        .expect("__init__.pyi");

    for text in [&init.content, &stub.content] {
        assert!(text.contains("def close_("), "close_ missing:\n{text}");
        assert!(text.contains("def close__("), "close__ missing:\n{text}");
        assert!(text.contains("def ping_("), "ping_ missing:\n{text}");
        assert!(
            text.contains("def transaction_("),
            "transaction_ missing:\n{text}"
        );
        assert!(
            text.contains("timeout_: int"),
            "timeout_ param missing:\n{text}"
        );
        assert!(
            text.contains("on_progress_: str"),
            "on_progress_ param missing:\n{text}"
        );
        assert!(
            text.contains("on_progress__: str"),
            "on_progress__ param missing:\n{text}"
        );
        assert!(
            text.contains("params: int"),
            "params param missing:\n{text}"
        );
        assert!(text.contains("raw: int"), "raw param missing:\n{text}");
        assert!(text.contains("EV_A_B"), "EV_A_B missing:\n{text}");
        assert!(text.contains("EV_A_B_"), "EV_A_B_ missing:\n{text}");
    }
    assert!(init.content.contains("\"close\""));
    assert!(init.content.contains("\"close_\""));
    assert!(init.content.contains("\"ping\""));
    assert!(init.content.contains("\"transaction\""));
    assert!(init.content.contains("\"timeout\": timeout_"));
    assert!(init.content.contains("\"on_progress\": on_progress_"));
    assert!(init.content.contains("\"on_progress_\": on_progress__"));
    // Verify synchronous connect() never emits `await` while async connect_async() offloads discovery.
    let sync_start = init.content.find("def connect(").expect("def connect(");
    let async_start = init
        .content
        .find("async def connect_async(")
        .expect("async def connect_async(");
    let sync_body = &init.content[sync_start..async_start];
    let async_body = &init.content[async_start..];
    assert!(
        sync_body.contains("ep, tok = resolve_connection(") && !sync_body.contains("await "),
        "sync connect() must not use await:\n{sync_body}"
    );
    assert!(
        async_body.contains("await asyncio.to_thread("),
        "connect_async() should offload resolve_connection:\n{async_body}"
    );
}
