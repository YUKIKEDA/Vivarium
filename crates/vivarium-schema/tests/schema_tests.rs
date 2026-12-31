//! Integration tests covering normalized `SchemaIr` JSON round-tripping and validation rules.

use vivarium_schema::{
    DefaultValueIr, EnumIr, EnumMemberIr, EventIr, FieldIr, MethodIr, MethodKindIr, SchemaError,
    SchemaIr, StructIr, TypeRefIr, UnionIr, UnionVariantIr, SCHEMA_VERSION,
};

/// Builds a minimal valid [`SchemaIr`] for tests to mutate one invariant at a time.
fn base_ir() -> SchemaIr {
    SchemaIr {
        schema_version: SCHEMA_VERSION.to_string(),
        package_name: "demo".to_string(),
        env_prefix: "DEMO".to_string(),
        app_folder: "Demo".to_string(),
        enums: Vec::new(),
        structs: Vec::new(),
        unions: Vec::new(),
        methods: Vec::new(),
        events: Vec::new(),
        namespace_docs: std::collections::BTreeMap::new(),
    }
}

/// Verifies full IR serialization/deserialization across enums, structs, unions, methods, and events.
#[test]
fn roundtrips_full_schema_ir_json() {
    let mut ir = base_ir();
    ir.package_name = "cad_bridge".to_string();
    ir.env_prefix = "CAD_BRIDGE".to_string();
    ir.app_folder = "CadBridge".to_string();
    ir.enums.push(EnumIr {
        name: "EntityKind".to_string(),
        summary: Some("Entity category.".to_string()),
        members: vec![
            EnumMemberIr {
                name: "Mesh".to_string(),
                value: 0,
                summary: Some("Triangle mesh.".to_string()),
            },
            EnumMemberIr {
                name: "Sensor".to_string(),
                value: 2,
                summary: Some("Distance sensor.".to_string()),
            },
        ],
    });
    ir.structs.push(StructIr {
        name: "Vec3".to_string(),
        summary: Some("3D vector.".to_string()),
        fields: vec![
            FieldIr {
                name: "x".to_string(),
                ty: TypeRefIr::F64,
                default: None,
                summary: None,
            },
            FieldIr {
                name: "z".to_string(),
                ty: TypeRefIr::F64,
                default: Some(DefaultValueIr::Float(0.0)),
                summary: None,
            },
        ],
    });
    ir.unions.push(UnionIr {
        name: "SceneError".to_string(),
        summary: Some("Tagged domain error union.".to_string()),
        variants: vec![
            UnionVariantIr {
                name: "NotFound".to_string(),
                summary: Some("Target object missing.".to_string()),
                fields: vec![FieldIr {
                    name: "object_id".to_string(),
                    ty: TypeRefIr::String,
                    default: None,
                    summary: None,
                }],
            },
            UnionVariantIr {
                name: "ReadOnly".to_string(),
                summary: None,
                fields: Vec::new(),
            },
        ],
    });
    ir.methods.push(MethodIr {
        wire_name: "scene.move_object".to_string(),
        namespace: "scene".to_string(),
        name: "move_object".to_string(),
        kind: MethodKindIr::Command,
        summary: Some("Moves an object.".to_string()),
        params: vec![
            FieldIr {
                name: "object_id".to_string(),
                ty: TypeRefIr::String,
                default: None,
                summary: Some("Target object ID.".to_string()),
            },
            FieldIr {
                name: "filter".to_string(),
                ty: TypeRefIr::Enum {
                    name: "EntityKind".to_string(),
                },
                default: Some(DefaultValueIr::EnumVariant {
                    enum_name: "EntityKind".to_string(),
                    member: "Mesh".to_string(),
                    int_value: 0,
                }),
                summary: None,
            },
            FieldIr {
                name: "tags".to_string(),
                ty: TypeRefIr::List {
                    element: Box::new(TypeRefIr::String),
                },
                default: Some(DefaultValueIr::EmptyList),
                summary: None,
            },
            FieldIr {
                name: "note".to_string(),
                ty: TypeRefIr::Option {
                    inner: Box::new(TypeRefIr::String),
                },
                default: Some(DefaultValueIr::None),
                summary: None,
            },
        ],
        return_type: Some(TypeRefIr::Struct {
            name: "Vec3".to_string(),
        }),
        error_type: Some("SceneError".to_string()),
    });
    ir.events.push(EventIr {
        topic: "scene.object_changed".to_string(),
        namespace: "scene".to_string(),
        name: "object_changed".to_string(),
        summary: Some("Fired when scene changes.".to_string()),
        payload_type: TypeRefIr::Struct {
            name: "Vec3".to_string(),
        },
    });

    // Pretty-printed IR JSON must round-trip losslessly and pass all validation checks.
    let pretty = ir.to_json_pretty().expect("serialize pretty");
    let decoded = SchemaIr::from_json(&pretty).expect("deserialize and validate");
    assert_eq!(decoded, ir);
    assert!(decoded.find_method("scene.move_object").is_some());
    assert!(decoded.find_event("scene.object_changed").is_some());
}

/// Ensures `SchemaIr::validate` rejects invalid package names, env prefixes, and app folders.
#[test]
fn rejects_invalid_package_env_and_app_folder() {
    let mut bad_pkg = base_ir();
    bad_pkg.package_name = "Bad-Name".to_string();
    assert!(matches!(
        bad_pkg.validate(),
        Err(SchemaError::IrValidation { .. })
    ));

    let mut bad_prefix = base_ir();
    bad_prefix.env_prefix = "lower".to_string();
    assert!(bad_prefix.validate().is_err());

    for bad in [
        "..",
        ".",
        "../evil",
        "CON",
        "aux.txt",
        "has space",
        "trail.",
    ] {
        let mut ir = base_ir();
        ir.app_folder = bad.to_string();
        assert!(
            ir.validate().is_err(),
            "expected error for app_folder='{bad}'"
        );
    }
}

/// Ensures duplicate discriminants, built-in shadowing, and duplicate user types are rejected.
#[test]
fn rejects_invalid_type_declarations_and_enum_discriminants() {
    let mut dup_enum = base_ir();
    dup_enum.enums.push(EnumIr {
        name: "Bad".to_string(),
        summary: None,
        members: vec![
            EnumMemberIr {
                name: "A".to_string(),
                value: 1,
                summary: None,
            },
            EnumMemberIr {
                name: "B".to_string(),
                value: 1,
                summary: None,
            },
        ],
    });
    assert!(dup_enum
        .validate()
        .unwrap_err()
        .to_string()
        .contains("duplicate discriminant"));

    let mut shadow = base_ir();
    shadow.structs.push(StructIr {
        name: "string".to_string(),
        summary: None,
        fields: Vec::new(),
    });
    assert!(shadow.validate().is_err());

    let mut dup_type = base_ir();
    dup_type.structs.push(StructIr {
        name: "Foo".to_string(),
        summary: None,
        fields: Vec::new(),
    });
    dup_type.enums.push(EnumIr {
        name: "Foo".to_string(),
        summary: None,
        members: Vec::new(),
    });
    assert!(dup_type
        .validate()
        .unwrap_err()
        .to_string()
        .contains("duplicate type"));
}

/// Ensures union variants reject fields named `kind` and duplicate variant tags.
#[test]
fn rejects_union_kind_collision_and_duplicate_variants() {
    let mut kind_col = base_ir();
    kind_col.unions.push(UnionIr {
        name: "Bad".to_string(),
        summary: None,
        variants: vec![UnionVariantIr {
            name: "Item".to_string(),
            summary: None,
            fields: vec![FieldIr {
                name: "kind".to_string(),
                ty: TypeRefIr::String,
                default: None,
                summary: None,
            }],
        }],
    });
    assert!(kind_col.validate().is_err());

    let mut dup_var = base_ir();
    dup_var.unions.push(UnionIr {
        name: "Bad".to_string(),
        summary: None,
        variants: vec![
            UnionVariantIr {
                name: "Alpha".to_string(),
                summary: None,
                fields: Vec::new(),
            },
            UnionVariantIr {
                name: "Alpha".to_string(),
                summary: None,
                fields: Vec::new(),
            },
        ],
    });
    assert!(dup_var.validate().is_err());
}

/// Ensures defaults are type-checked, negative `u64` defaults fail, and `u64::MAX`/`i64::MIN` round-trip.
#[test]
fn validates_default_values_and_64bit_boundaries() {
    let mut mismatch = base_ir();
    mismatch.structs.push(StructIr {
        name: "Bad".to_string(),
        summary: None,
        fields: vec![FieldIr {
            name: "count".to_string(),
            ty: TypeRefIr::I32,
            default: Some(DefaultValueIr::String("hello".to_string())),
            summary: None,
        }],
    });
    assert!(mismatch.validate().is_err());

    let mut neg_u64 = base_ir();
    neg_u64.structs.push(StructIr {
        name: "Bad".to_string(),
        summary: None,
        fields: vec![FieldIr {
            name: "size".to_string(),
            ty: TypeRefIr::U64,
            default: Some(DefaultValueIr::Int(-1)),
            summary: None,
        }],
    });
    assert!(neg_u64.validate().is_err());

    let mut limits = base_ir();
    limits.structs.push(StructIr {
        name: "Limits".to_string(),
        summary: None,
        fields: vec![
            FieldIr {
                name: "max_u".to_string(),
                ty: TypeRefIr::U64,
                default: Some(DefaultValueIr::UInt(u64::MAX)),
                summary: None,
            },
            FieldIr {
                name: "min_i".to_string(),
                ty: TypeRefIr::I64,
                default: Some(DefaultValueIr::Int(i64::MIN)),
                summary: None,
            },
        ],
    });
    let json = limits.to_json_compact().unwrap();
    let rt = SchemaIr::from_json(&json).unwrap();
    assert_eq!(rt, limits);

    let bad_ver = json.replace("\"schemaVersion\":\"0.1\"", "\"schemaVersion\":\"9.9\"");
    assert!(SchemaIr::from_json(&bad_ver).is_err());
}

/// Ensures nested `Option<Option<T>>`, void queries, reserved prefixes, and invalid `throws` fail validation.
#[test]
fn rejects_nested_option_void_query_reserved_prefixes_and_bad_throws() {
    let mut nested_opt = base_ir();
    nested_opt.structs.push(StructIr {
        name: "Bad".to_string(),
        summary: None,
        fields: vec![FieldIr {
            name: "o".to_string(),
            ty: TypeRefIr::Option {
                inner: Box::new(TypeRefIr::Option {
                    inner: Box::new(TypeRefIr::I32),
                }),
            },
            default: None,
            summary: None,
        }],
    });
    assert!(nested_opt.validate().is_err());

    let mut void_query = base_ir();
    void_query.methods.push(MethodIr {
        wire_name: "noop".to_string(),
        namespace: String::new(),
        name: "noop".to_string(),
        kind: MethodKindIr::Query,
        summary: None,
        params: Vec::new(),
        return_type: None,
        error_type: None,
    });
    assert!(void_query.validate().is_err());

    let mut reserved_m = base_ir();
    reserved_m.methods.push(MethodIr {
        wire_name: "rpc.ping".to_string(),
        namespace: "rpc".to_string(),
        name: "ping".to_string(),
        kind: MethodKindIr::Command,
        summary: None,
        params: Vec::new(),
        return_type: Some(TypeRefIr::Bool),
        error_type: None,
    });
    assert!(reserved_m.validate().is_err());

    let mut reserved_e = base_ir();
    reserved_e.events.push(EventIr {
        topic: "rpc.ev".to_string(),
        namespace: "rpc".to_string(),
        name: "ev".to_string(),
        summary: None,
        payload_type: TypeRefIr::Bool,
    });
    assert!(reserved_e.validate().is_err());

    let mut bad_throws = base_ir();
    bad_throws.enums.push(EnumIr {
        name: "E".to_string(),
        summary: None,
        members: vec![EnumMemberIr {
            name: "A".to_string(),
            value: 0,
            summary: None,
        }],
    });
    bad_throws.methods.push(MethodIr {
        wire_name: "run".to_string(),
        namespace: String::new(),
        name: "run".to_string(),
        kind: MethodKindIr::Command,
        summary: None,
        params: Vec::new(),
        return_type: None,
        error_type: Some("E".to_string()),
    });
    assert!(bad_throws.validate().is_err());
}

/// Ensures value-type cycles across direct and `Option<T>` fields are rejected,
/// while heap-indirected `List<T>` / `Map<string, T>` cycles remain valid.
#[test]
fn detects_value_type_cycles_and_allows_container_cycles() {
    let mut direct_cycle = base_ir();
    direct_cycle.structs.push(StructIr {
        name: "A".to_string(),
        summary: None,
        fields: vec![FieldIr {
            name: "b".to_string(),
            ty: TypeRefIr::Struct {
                name: "B".to_string(),
            },
            default: None,
            summary: None,
        }],
    });
    direct_cycle.structs.push(StructIr {
        name: "B".to_string(),
        summary: None,
        fields: vec![FieldIr {
            name: "a".to_string(),
            ty: TypeRefIr::Option {
                inner: Box::new(TypeRefIr::Struct {
                    name: "A".to_string(),
                }),
            },
            default: None,
            summary: None,
        }],
    });
    assert!(direct_cycle
        .validate()
        .unwrap_err()
        .to_string()
        .contains("cycle"));

    // Heap-indirected List and Map fields break inline value size recursion in Rust and C++20.
    let mut container_cycle = base_ir();
    container_cycle.structs.push(StructIr {
        name: "Node".to_string(),
        summary: None,
        fields: vec![
            FieldIr {
                name: "children".to_string(),
                ty: TypeRefIr::List {
                    element: Box::new(TypeRefIr::Struct {
                        name: "Node".to_string(),
                    }),
                },
                default: Some(DefaultValueIr::EmptyList),
                summary: None,
            },
            FieldIr {
                name: "meta".to_string(),
                ty: TypeRefIr::Map {
                    value: Box::new(TypeRefIr::Struct {
                        name: "Node".to_string(),
                    }),
                },
                default: None,
                summary: None,
            },
        ],
    });
    assert!(container_cycle.validate().is_ok());
}

/// Ensures finite `f64` defaults that overflow `f32` are rejected for `f32` fields and accepted for `f64`.
#[test]
fn rejects_f32_default_overflow() {
    let mut bad_f32 = base_ir();
    bad_f32.structs.push(StructIr {
        name: "Floats".to_string(),
        summary: None,
        fields: vec![FieldIr {
            name: "x".to_string(),
            ty: TypeRefIr::F32,
            default: Some(DefaultValueIr::Float(1e40)),
            summary: None,
        }],
    });
    assert!(bad_f32.validate().is_err());

    let mut ok_f64 = base_ir();
    ok_f64.structs.push(StructIr {
        name: "Floats".to_string(),
        summary: None,
        fields: vec![FieldIr {
            name: "x".to_string(),
            ty: TypeRefIr::F64,
            default: Some(DefaultValueIr::Float(1e40)),
            summary: None,
        }],
    });
    assert!(ok_f64.validate().is_ok());
}
