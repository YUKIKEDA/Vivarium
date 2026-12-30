//! Integration tests covering `.viv` parsing, import resolution, validation rules, JSON IR
//! round-tripping, and `vivarium.toml` project configuration loading.

use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};

use vivarium_schema::{
    load_project_schema, load_schema, parse_schema_str, DefaultValueIr, MethodKindIr,
    ProjectConfig, SchemaError, SchemaIr, TypeRefIr, SCHEMA_VERSION,
};

/// Creates a unique scratch directory under `std::env::temp_dir()` for parallel test isolation.
fn make_temp_dir(prefix: &str) -> PathBuf {
    /// Monotonic counter combined with PID so concurrent test threads never share a directory.
    static COUNTER: AtomicU64 = AtomicU64::new(0);
    let id = COUNTER.fetch_add(1, Ordering::Relaxed);
    let dir = std::env::temp_dir().join(format!(
        "vivarium_schema_test_{prefix}_{}_{id}",
        std::process::id()
    ));
    // Clear any leftover directory from an aborted prior test run before recreating.
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).expect("create temp dir");
    dir
}

/// Verifies end-to-end parsing of enums, structs, unions, namespaces, defaults, docs, and JSON IR round-tripping.
#[test]
fn parses_full_idl_and_roundtrips_json_ir() {
    let src = r#"
        /// Entity category.
        enum EntityKind {
            /// Triangle mesh.
            Mesh = 0,
            /// Distance sensor.
            Sensor = 2,
            AutoNext,
        }

        /// 3D vector.
        struct Vec3 {
            x: f64,
            y: f64,
            z: f64 = 0.0,
        }

        /// Tagged domain error union.
        union SceneError {
            /// Target object missing.
            NotFound { object_id: string },
            OutOfBounds { limit: f64, actual: f64 },
            ReadOnly,
        }

        namespace scene {
            /// Moves an object.
            command move_object(
                /// Target object ID.
                object_id: string,
                delta: Vec3,
                snap: bool = false,
                filter: EntityKind = EntityKind.Mesh,
                tags: List<string> = [],
                note: string? = none,
            ) -> Vec3 throws SceneError;

            /// Lists objects.
            query list_objects(meta: Map<string, JsonValue>?) -> List<Vec3>;

            /// Reads raw buffer.
            query read_blob(b: BlobRef, t: TensorRef, raw: bytes) -> i64;

            /// Fired when scene changes.
            event object_changed(Vec3);
        }

        /// Un-namespaced ping helper.
        query health() -> bool;
    "#;

    let ir = parse_schema_str(
        src,
        Path::new("scene.viv"),
        "cad_bridge",
        "CAD_BRIDGE",
        "CadBridge",
    )
    .expect("valid schema");

    assert_eq!(ir.schema_version, SCHEMA_VERSION);
    assert_eq!(ir.package_name, "cad_bridge");
    assert_eq!(ir.enums.len(), 1);
    assert_eq!(ir.enums[0].members[2].name, "AutoNext");
    // AutoNext follows Sensor = 2 without an explicit value, so it must lower to 3.
    assert_eq!(ir.enums[0].members[2].value, 3);
    assert_eq!(
        ir.structs[0].fields[2].default,
        Some(DefaultValueIr::Float(0.0))
    );
    assert_eq!(ir.unions[0].variants.len(), 3);
    assert_eq!(ir.unions[0].variants[2].name, "ReadOnly");
    assert!(ir.unions[0].variants[2].fields.is_empty());

    let mv = ir.find_method("scene.move_object").expect("move_object");
    assert_eq!(mv.kind, MethodKindIr::Command);
    assert_eq!(mv.error_type.as_deref(), Some("SceneError"));
    assert_eq!(mv.summary.as_deref(), Some("Moves an object."));
    assert_eq!(mv.params[0].summary.as_deref(), Some("Target object ID."));
    assert_eq!(
        mv.params[3].default,
        Some(DefaultValueIr::EnumVariant {
            enum_name: "EntityKind".to_string(),
            member: "Mesh".to_string(),
            int_value: 0,
        })
    );
    assert_eq!(mv.params[4].default, Some(DefaultValueIr::EmptyList));
    assert_eq!(mv.params[5].default, Some(DefaultValueIr::None));

    // Verify nested Option<Map<...>> is preserved through JSON IR round-tripping.
    let list = ir.find_method("scene.list_objects").expect("list_objects");
    assert_eq!(list.kind, MethodKindIr::Query);
    assert!(matches!(
        list.params[0].ty,
        TypeRefIr::Option { ref inner } if matches!(**inner, TypeRefIr::Map { .. })
    ));

    assert!(ir.find_method("health").is_some());
    assert!(ir.find_event("scene.object_changed").is_some());

    let json = ir.to_json_pretty().expect("serialize");
    let decoded = SchemaIr::from_json(&json).expect("deserialize");
    assert_eq!(ir, decoded);
}

/// Ensures diamond imports (`main -> a,b -> base`) resolve each canonical file only once.
#[test]
fn resolves_relative_imports_and_deduplicates_diamond() {
    let dir = make_temp_dir("imports");
    fs::write(dir.join("base.viv"), "struct Id { value: u64 }\n").unwrap();
    fs::write(
        dir.join("a.viv"),
        "import \"base.viv\";\nstruct A { id: Id }\n",
    )
    .unwrap();
    fs::write(
        dir.join("b.viv"),
        "import \"base.viv\";\nstruct B { id: Id }\n",
    )
    .unwrap();
    fs::write(
        dir.join("main.viv"),
        "import \"a.viv\";\nimport \"b.viv\";\nquery get_a() -> A;\nquery get_b() -> B;\n",
    )
    .unwrap();

    let ir = load_schema(&dir.join("main.viv"), "demo", "DEMO", "demo").expect("diamond import");
    // Both a.viv and b.viv import base.viv, so the resolved IR must contain exactly {Id, A, B}.
    assert_eq!(ir.structs.len(), 3);
    assert_eq!(ir.methods.len(), 2);
    let _ = fs::remove_dir_all(&dir);
}

/// Ensures mutual `import` cycles return [`SchemaError::ImportCycle`] instead of overflowing the stack.
#[test]
fn detects_import_cycle() {
    let dir = make_temp_dir("cycle");
    fs::write(
        dir.join("a.viv"),
        "import \"b.viv\";\nstruct A { x: i32 }\n",
    )
    .unwrap();
    fs::write(
        dir.join("b.viv"),
        "import \"a.viv\";\nstruct B { x: i32 }\n",
    )
    .unwrap();

    let err = load_schema(&dir.join("a.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(
        matches!(err, SchemaError::ImportCycle { .. }),
        "got {err:?}"
    );
    let _ = fs::remove_dir_all(&dir);
}

/// Ensures union variants cannot declare a `kind` field that collides with the wire tag.
#[test]
fn rejects_union_field_named_kind() {
    let src = r#"
        union Bad {
            Item { kind: string },
        }
    "#;
    let err = parse_schema_str(src, Path::new("bad.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err
        .to_string()
        .contains("reserved as the union discriminator"));
}

/// Ensures duplicate variant names within a single tagged union are rejected.
#[test]
fn rejects_duplicate_union_variant() {
    let src = r#"
        union Bad {
            Alpha,
            Alpha { x: i32 },
        }
    "#;
    let err = parse_schema_str(src, Path::new("bad.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err.to_string().contains("duplicate variant"));
}

/// Ensures string defaults cannot be assigned to integer fields.
#[test]
fn rejects_default_value_type_mismatch() {
    let src = "struct Bad { count: i32 = \"hello\" }";
    let err = parse_schema_str(src, Path::new("bad.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err.to_string().contains("default literal does not match"));
}

/// Ensures negative integer defaults are rejected for unsigned `u64` fields.
#[test]
fn rejects_negative_default_for_u64() {
    let src = "struct Bad { size: u64 = -1 }";
    let err = parse_schema_str(src, Path::new("bad.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err.to_string().contains("cannot be negative for u64"));
}

/// Ensures enum default literals match the field's declared enum type and name an existing member.
#[test]
fn rejects_enum_default_mismatch_and_unknown_member() {
    let src = r#"
        enum A { One = 1 }
        enum B { Two = 2 }
        struct Bad { a: A = B.Two }
    "#;
    let err = parse_schema_str(src, Path::new("bad.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err.to_string().contains("does not match field type"));

    let src2 = r#"
        enum A { One = 1 }
        struct Bad { a: A = A.Missing }
    "#;
    let err2 = parse_schema_str(src2, Path::new("bad.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err2.to_string().contains("unknown member"));
}

/// Ensures two members of the same enum cannot share an `i32` discriminant value.
#[test]
fn rejects_duplicate_enum_discriminant() {
    let src = "enum Bad { A = 1, B = 1 }";
    let err = parse_schema_str(src, Path::new("bad.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err.to_string().contains("duplicate enum discriminant"));
}

/// Ensures `query` declarations require an explicit `-> Type` return type.
#[test]
fn rejects_void_query() {
    let src = "namespace s { query noop(); }";
    let err = parse_schema_str(src, Path::new("bad.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err.to_string().contains("must declare a return type"));
}

/// Ensures user methods and events cannot use the protocol-reserved `rpc.` or `$/` prefixes.
#[test]
fn rejects_reserved_method_and_event_prefixes() {
    let src = "namespace rpc { command ping() -> bool; }";
    let err = parse_schema_str(src, Path::new("bad.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err.to_string().contains("reserved prefix"));

    let src2 = "namespace rpc { event ping(bool); }";
    let err2 = parse_schema_str(src2, Path::new("bad.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err2.to_string().contains("reserved prefix"));
}

/// Ensures `throws` accepts only declared structs or unions, rejecting enums and unknown types.
#[test]
fn rejects_throws_enum_or_unknown_type() {
    let src = "enum E { A }\ncommand run() throws E;";
    let err = parse_schema_str(src, Path::new("bad.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err.to_string().contains("must be a struct or union"));

    let src2 = "command run() throws MissingErr;";
    let err2 = parse_schema_str(src2, Path::new("bad.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err2.to_string().contains("unknown throws error type"));
}

/// Ensures `Map` rejects non-string keys and `Option<Option<T>>` nesting is disallowed.
#[test]
fn rejects_non_string_map_key_and_nested_option() {
    let src = "struct Bad { m: Map<i32, string> }";
    let err = parse_schema_str(src, Path::new("bad.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err.to_string().contains("Map key type must be 'string'"));

    let src2 = "struct Bad { o: Option<Option<i32>> }";
    let err2 = parse_schema_str(src2, Path::new("bad.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err2.to_string().contains("nested Option"));
}

/// Ensures built-in type names cannot be shadowed and duplicate user type names are rejected.
#[test]
fn rejects_builtin_redeclaration_and_duplicate_types() {
    let src = "struct string { x: i32 }";
    let err = parse_schema_str(src, Path::new("bad.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err.to_string().contains("cannot redeclare built-in type"));

    let src2 = "struct Foo { x: i32 }\nenum Foo { A }";
    let err2 = parse_schema_str(src2, Path::new("bad.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err2.to_string().contains("duplicate type declaration"));
}

/// Ensures syntax errors report accurate 1-based line and column coordinates.
#[test]
fn reports_line_and_column_on_syntax_error() {
    let src = "struct Ok {\n  a: i32,\n  b @ i32\n}\n";
    let err = parse_schema_str(src, Path::new("err.viv"), "demo", "DEMO", "demo").unwrap_err();
    let msg = err.to_string();
    assert!(msg.contains("err.viv:3:5"), "expected 3:5 span, got: {msg}");
}

/// Ensures `//` and `/* ... */` comments are skipped without populating `summary` doc fields.
#[test]
fn supports_block_and_line_comments_without_doc_leak() {
    let src = r#"
        // regular comment
        /* multi-line
           block comment */
        struct Item {
            name: string,
        }
    "#;
    let ir = parse_schema_str(src, Path::new("c.viv"), "demo", "DEMO", "demo").unwrap();
    assert!(ir.structs[0].summary.is_none());
}

/// Verifies loading `vivarium.toml` together with its relative entry `.viv` schema file.
#[test]
fn loads_project_config_and_schema() {
    let dir = make_temp_dir("project");
    let toml_text = r#"
        [package]
        name = "my_studio"
        version = "0.2.0"
        schema = "contracts/studio.viv"

        [codegen.python]
        out_dir = "generated/python"

        [codegen.csharp]
        out_dir = "generated/csharp"
        namespace = "MyStudio.Generated"

        [python_bundle]
        version = "3.14.11"
        distribution = "standalone"
        packages = ["numpy>=2.0"]
    "#;
    fs::create_dir_all(dir.join("contracts")).unwrap();
    fs::write(dir.join("vivarium.toml"), toml_text).unwrap();
    fs::write(
        dir.join("contracts/studio.viv"),
        "/// Ping query.\nquery ping() -> string;\n",
    )
    .unwrap();

    let (cfg, ir) = load_project_schema(&dir.join("vivarium.toml")).expect("load project");
    assert_eq!(cfg.package.resolved_env_prefix(), "MY_STUDIO");
    assert_eq!(cfg.package.resolved_app_folder(), "my_studio");
    assert_eq!(ir.env_prefix, "MY_STUDIO");
    assert_eq!(ir.methods.len(), 1);
    let _ = fs::remove_dir_all(&dir);
}

/// Ensures `ProjectConfig::from_toml_str` enforces snake_case name, distribution kind, and prefix rules.
#[test]
fn validates_project_config_constraints() {
    let bad_name = "[package]\nname = \"Bad-Name\"\n";
    assert!(ProjectConfig::from_toml_str(bad_name, Path::new("vivarium.toml")).is_err());

    let bad_dist = "[package]\nname = \"ok\"\n[python_bundle]\ndistribution = \"conda\"\n";
    assert!(ProjectConfig::from_toml_str(bad_dist, Path::new("vivarium.toml")).is_err());

    let bad_prefix = "[package]\nname = \"ok\"\nenv_prefix = \"lower\"\n";
    assert!(ProjectConfig::from_toml_str(bad_prefix, Path::new("vivarium.toml")).is_err());
}

/// Ensures duplicate field names in structs and duplicate wire method names in namespaces fail validation.
#[test]
fn rejects_duplicate_fields_and_methods() {
    let src = "struct S { a: i32, a: string }";
    let err = parse_schema_str(src, Path::new("dup.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err.to_string().contains("duplicate field"));

    let src2 = "namespace n { command f(); command f(); }";
    let err2 = parse_schema_str(src2, Path::new("dup.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err2.to_string().contains("duplicate method"));
}

/// Verifies negative enum discriminants and scientific-notation float defaults parse and lower accurately.
#[test]
fn handles_negative_enum_and_scientific_float_defaults() {
    let src = r#"
        enum Code { Err = -10, Ok = 0 }
        struct Calib { eps: f64 = 1e-6, code: Code = Code.Err }
    "#;
    let ir = parse_schema_str(src, Path::new("num.viv"), "demo", "DEMO", "demo").unwrap();
    assert_eq!(ir.enums[0].members[0].value, -10);
    assert_eq!(
        ir.structs[0].fields[0].default,
        Some(DefaultValueIr::Float(1e-6))
    );
    assert_eq!(
        ir.structs[0].fields[1].default,
        Some(DefaultValueIr::EnumVariant {
            enum_name: "Code".to_string(),
            member: "Err".to_string(),
            int_value: -10,
        })
    );
}

/// Ensures value-type recursion cycles across direct and `Option<T>` fields are rejected,
/// while heap-indirected `List<T>` / `Map<string, T>` cycles remain valid.
#[test]
fn detects_value_type_cycles_and_allows_container_cycles() {
    let direct_cycle = r#"
        struct A { b: B }
        struct B { a: Option<A> }
    "#;
    let err =
        parse_schema_str(direct_cycle, Path::new("cyc.viv"), "demo", "DEMO", "demo").unwrap_err();
    assert!(err.to_string().contains("cycle"), "unexpected err: {err}");

    let container_cycle = r#"
        struct Node { children: List<Node> = [], meta: Map<string, Node> }
    "#;
    assert!(parse_schema_str(container_cycle, Path::new("ok.viv"), "demo", "DEMO", "demo").is_ok());
}

/// Ensures filesystem imports cannot escape the entry schema's root directory.
#[test]
fn rejects_import_escaping_schema_root() {
    let dir = make_temp_dir("import_escape");
    let sub = dir.join("schemas");
    fs::create_dir_all(&sub).unwrap();
    fs::write(dir.join("outside.viv"), "struct Secret { x: i32 }").unwrap();
    let entry = sub.join("main.viv");
    fs::write(&entry, "import \"../outside.viv\";\nstruct Ok { y: i32 }").unwrap();

    let err = vivarium_schema::load_schema(&entry, "demo", "DEMO", "demo").unwrap_err();
    assert!(
        err.to_string().contains("escapes schema root"),
        "unexpected err: {err}"
    );
    let _ = fs::remove_dir_all(&dir);
}

/// Verifies `u64::MAX` / `i64::MIN` defaults roundtrip through JSON IR, invalid IR JSON is
/// rejected by `SchemaIr::from_json`, and unsafe `app_folder` names fail config validation.
#[test]
fn supports_u64_max_default_and_validates_ir_and_app_folder() {
    let src = r#"
        struct Limits {
            max_u: u64 = 18446744073709551615,
            min_i: i64 = -9223372036854775808,
        }
    "#;
    let ir = parse_schema_str(src, Path::new("lim.viv"), "demo", "DEMO", "demo").unwrap();
    assert_eq!(
        ir.structs[0].fields[0].default,
        Some(DefaultValueIr::UInt(u64::MAX))
    );
    assert_eq!(
        ir.structs[0].fields[1].default,
        Some(DefaultValueIr::Int(i64::MIN))
    );
    let json = ir.to_json_compact().unwrap();
    let rt = vivarium_schema::SchemaIr::from_json(&json).unwrap();
    assert_eq!(rt, ir);

    // Tampered schemaVersion must be rejected by SchemaIr::from_json.
    let bad_ver = json.replace("\"schemaVersion\":\"0.1\"", "\"schemaVersion\":\"9.9\"");
    assert!(vivarium_schema::SchemaIr::from_json(&bad_ver).is_err());

    // Invalid app_folder values (traversal, Windows reserved names) must be rejected.
    for bad in [
        "..",
        ".",
        "../evil",
        "CON",
        "aux.txt",
        "has space",
        "trail.",
    ] {
        let toml_text = format!("[package]\nname = \"ok\"\napp_folder = \"{bad}\"\n");
        assert!(
            ProjectConfig::from_toml_str(&toml_text, Path::new("vivarium.toml")).is_err(),
            "expected error for app_folder='{bad}'"
        );
    }
}
