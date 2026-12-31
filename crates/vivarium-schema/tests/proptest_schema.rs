//! Property-based tests verifying `SchemaIr` validation and JSON round-trip invariants.

use std::collections::BTreeMap;

use proptest::prelude::*;
use vivarium_schema::{
    DefaultValueIr, EnumIr, EnumMemberIr, FieldIr, MethodIr, MethodKindIr, SchemaIr, StructIr,
    TypeRefIr, UnionIr, UnionVariantIr, SCHEMA_VERSION,
};

/// Generates valid ASCII identifier names drawn from keywords and `_`-suffixed variants.
fn ident_strategy() -> impl Strategy<Value = String> {
    prop::sample::select(vec![
        "alpha",
        "beta",
        "from",
        "from_",
        "class",
        "timeout",
        "timeout_",
        "on_progress",
        "on_progress_",
        "params",
        "raw",
        "_conn",
        "item_a",
        "item_b",
    ])
    .prop_map(str::to_string)
}

/// Generates a valid `(TypeRefIr, Option<DefaultValueIr>)` scalar pair.
fn scalar_field_pair() -> impl Strategy<Value = (TypeRefIr, Option<DefaultValueIr>)> {
    prop_oneof![
        any::<bool>().prop_map(|b| (TypeRefIr::Bool, Some(DefaultValueIr::Bool(b)))),
        any::<i32>().prop_map(|v| (TypeRefIr::I32, Some(DefaultValueIr::Int(i64::from(v))))),
        any::<i64>().prop_map(|v| (TypeRefIr::I64, Some(DefaultValueIr::Int(v)))),
        any::<u32>().prop_map(|v| (TypeRefIr::U32, Some(DefaultValueIr::Int(i64::from(v))))),
        any::<u64>().prop_map(|v| (TypeRefIr::U64, Some(DefaultValueIr::UInt(v)))),
        any::<f32>()
            .prop_filter("finite f32", |v| v.is_finite())
            .prop_map(|v| (TypeRefIr::F32, Some(DefaultValueIr::Float(f64::from(v))))),
        any::<f64>()
            .prop_filter("finite f64", |v| v.is_finite())
            .prop_map(|v| (TypeRefIr::F64, Some(DefaultValueIr::Float(v)))),
        Just((
            TypeRefIr::String,
            Some(DefaultValueIr::String("ok".to_string()))
        )),
        Just((TypeRefIr::Bytes, None)),
        Just((
            TypeRefIr::List {
                element: Box::new(TypeRefIr::I32),
            },
            Some(DefaultValueIr::EmptyList),
        )),
        Just((
            TypeRefIr::Option {
                inner: Box::new(TypeRefIr::String),
            },
            Some(DefaultValueIr::None),
        )),
    ]
}

/// Generates a deduplicated list of valid `FieldIr` entries.
fn fields_strategy(max_len: usize) -> impl Strategy<Value = Vec<FieldIr>> {
    prop::collection::btree_map(ident_strategy(), scalar_field_pair(), 0..=max_len).prop_map(
        |entries| {
            entries
                .into_iter()
                .map(|(name, (ty, default))| FieldIr {
                    name,
                    ty,
                    default,
                    summary: None,
                })
                .collect()
        },
    )
}

proptest! {
    #![proptest_config(ProptestConfig::with_cases(64))]

    /// Verifies generated valid schemas always pass `validate()` and round-trip through JSON.
    #[test]
    fn valid_schema_roundtrips_json(
        struct_fields in fields_strategy(6),
        method_params in fields_strategy(6),
        is_query in any::<bool>(),
    ) {
        let ir = SchemaIr {
            schema_version: SCHEMA_VERSION.to_string(),
            package_name: "prop_pkg".to_string(),
            env_prefix: "PROP_PKG".to_string(),
            app_folder: "PropPkg".to_string(),
            enums: vec![EnumIr {
                name: "PropMode".to_string(),
                summary: None,
                members: vec![EnumMemberIr {
                    name: "Default".to_string(),
                    value: 0,
                    summary: None,
                }],
            }],
            structs: vec![StructIr {
                name: "PropDto".to_string(),
                summary: None,
                fields: struct_fields,
            }],
            unions: vec![UnionIr {
                name: "PropErr".to_string(),
                summary: None,
                variants: vec![UnionVariantIr {
                    name: "Empty".to_string(),
                    summary: None,
                    fields: Vec::new(),
                }],
            }],
            methods: vec![MethodIr {
                wire_name: "ops.run".to_string(),
                namespace: "ops".to_string(),
                name: "run".to_string(),
                kind: if is_query { MethodKindIr::Query } else { MethodKindIr::Command },
                summary: None,
                params: method_params,
                return_type: Some(TypeRefIr::Struct {
                    name: "PropDto".to_string(),
                }),
                error_type: Some("PropErr".to_string()),
            }],
            events: Vec::new(),
            namespace_docs: BTreeMap::new(),
        };
        // Generated valid schemas must pass structural validation before and after JSON serde.
        ir.validate().expect("generated schema is valid");
        let encoded = ir.to_json_pretty().expect("serialize SchemaIr");
        let decoded = SchemaIr::from_json(&encoded).expect("deserialize SchemaIr");
        assert_eq!(decoded.package_name, ir.package_name);
        assert_eq!(decoded.structs[0].fields.len(), ir.structs[0].fields.len());
        assert_eq!(decoded.methods[0].params.len(), ir.methods[0].params.len());
    }

    /// Verifies finite `f64` values exceeding `f32::MAX` are rejected for `f32` defaults and accepted for `f64`.
    #[test]
    fn f32_default_rejects_f64_overflow(
        sign in prop_oneof![Just(1.0_f64), Just(-1.0_f64)],
        exp in 40u32..300u32,
    ) {
        // Construct a finite f64 guaranteed to overflow IEEE 754 binary32 (~3.4e38) to infinity.
        let val = sign * 10_f64.powi(exp as i32);
        prop_assume!(val.is_finite() && !(val as f32).is_finite());

        let make_ir = |ty: TypeRefIr| SchemaIr {
            schema_version: SCHEMA_VERSION.to_string(),
            package_name: "float_prop".to_string(),
            env_prefix: "FLOAT_PROP".to_string(),
            app_folder: "FloatProp".to_string(),
            enums: Vec::new(),
            structs: vec![StructIr {
                name: "Box".to_string(),
                summary: None,
                fields: vec![FieldIr {
                    name: "x".to_string(),
                    ty,
                    default: Some(DefaultValueIr::Float(val)),
                    summary: None,
                }],
            }],
            unions: Vec::new(),
            methods: Vec::new(),
            events: Vec::new(),
            namespace_docs: BTreeMap::new(),
        };

        prop_assert!(make_ir(TypeRefIr::F32).validate().is_err());
        prop_assert!(make_ir(TypeRefIr::F64).validate().is_ok());
    }
}
