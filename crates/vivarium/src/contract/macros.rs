//! Declarative DTO macros generating schema registration and JSON wire codecs.

/// Declares a `#[repr(i32)]` enum implementing [`crate::contract::VivariumType`] and [`crate::contract::VivariumOutput`].
#[macro_export]
macro_rules! vivarium_enum {
    (
        $(#[$meta:meta])*
        $vis:vis enum $name:ident {
            $(
                $(#[$vmeta:meta])*
                $variant:ident = $val:expr
            ),* $(,)?
        }
    ) => {
        $(#[$meta])*
        #[repr(i32)]
        #[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
        $vis enum $name {
            $(
                $(#[$vmeta])*
                $variant = $val,
            )*
        }

        impl $crate::contract::VivariumType for $name {
            fn register(reg: &mut $crate::contract::SchemaRegistry) {
                // Claim before recursing into field types so container-mediated cycles terminate cleanly.
                if !reg.claim::<Self>(stringify!($name)) {
                    return;
                }
                let members = vec![
                    $(
                        $crate::contract::EnumMemberIr {
                            name: stringify!($variant).to_string(),
                            value: $val,
                            summary: None,
                        },
                    )*
                ];
                reg.push_enum($crate::contract::EnumIr {
                    name: stringify!($name).to_string(),
                    summary: None,
                    members,
                });
            }

            fn type_ir() -> $crate::contract::TypeRefIr {
                $crate::contract::TypeRefIr::Enum {
                    name: stringify!($name).to_string(),
                }
            }

            fn to_wire(&self) -> serde_json::Value {
                serde_json::json!(*self as i32)
            }

            fn from_wire(value: &serde_json::Value) -> Result<Self, String> {
                // Reject floats/strings and out-of-range discriminants before matching #[repr(i32)] arms.
                let raw = value
                    .as_i64()
                    .ok_or_else(|| format!("expected integer discriminant for {}", stringify!($name)))?;
                let disc = i32::try_from(raw)
                    .map_err(|_| format!("{} discriminant out of range: {raw}", stringify!($name)))?;
                match disc {
                    $(
                        $val => Ok(Self::$variant),
                    )*
                    _ => Err(format!("unknown {} discriminant: {disc}", stringify!($name))),
                }
            }

            fn to_default_ir(&self) -> Result<$crate::contract::DefaultValueIr, String> {
                let member = match self {
                    $(
                        Self::$variant => stringify!($variant),
                    )*
                };
                Ok($crate::contract::DefaultValueIr::EnumVariant {
                    enum_name: stringify!($name).to_string(),
                    member: member.to_string(),
                    int_value: *self as i32,
                })
            }
        }

        impl $crate::contract::VivariumListElement for $name {}

        impl $crate::contract::VivariumOutput for $name {
            fn register_output(reg: &mut $crate::contract::SchemaRegistry) {
                <Self as $crate::contract::VivariumType>::register(reg);
            }
            fn output_type_ir() -> Option<$crate::contract::TypeRefIr> {
                Some(<Self as $crate::contract::VivariumType>::type_ir())
            }
            fn encode_output(&self) -> serde_json::Value {
                <Self as $crate::contract::VivariumType>::to_wire(self)
            }
        }
    };
}

/// Declares a DTO struct with optional field defaults implementing [`crate::contract::VivariumType`], [`crate::contract::VivariumOutput`], and [`crate::contract::VivariumError`].
#[macro_export]
macro_rules! vivarium_struct {
    (
        $(#[$meta:meta])*
        $vis:vis struct $name:ident {
            $($body:tt)*
        }
    ) => {
        $crate::vivarium_struct!(@parse [$(#[$meta])*] $vis $name [] $($body)*);
    };
    (@parse [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*]) => {
        $crate::vivarium_struct!(@emit [$($meta)*] $vis $name $($acc)*);
    };
    (@parse [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] $(#[$fmeta:meta])* $fvis:vis $field:ident : $fty:ty = $fdef:expr , $($rest:tt)*) => {
        $crate::vivarium_struct!(@parse [$($meta)*] $vis $name [$($acc)* ([$(#[$fmeta])*] $fvis $field : $fty = ($fdef))] $($rest)*);
    };
    (@parse [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] $(#[$fmeta:meta])* $fvis:vis $field:ident : $fty:ty = $fdef:expr) => {
        $crate::vivarium_struct!(@emit [$($meta)*] $vis $name $($acc)* ([$(#[$fmeta])*] $fvis $field : $fty = ($fdef)));
    };
    (@parse [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] $(#[$fmeta:meta])* $fvis:vis $field:ident : $fty:ty , $($rest:tt)*) => {
        $crate::vivarium_struct!(@parse [$($meta)*] $vis $name [$($acc)* ([$(#[$fmeta])*] $fvis $field : $fty)] $($rest)*);
    };
    (@parse [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] $(#[$fmeta:meta])* $fvis:vis $field:ident : $fty:ty) => {
        $crate::vivarium_struct!(@emit [$($meta)*] $vis $name $($acc)* ([$(#[$fmeta])*] $fvis $field : $fty));
    };
    (@field_ir $reg:expr, $field:ident : $fty:ty = ($fdef:expr)) => {
        $crate::contract::build_field_ir::<$fty>($reg, stringify!($field), Some(|| $fdef), false)
    };
    (@field_ir $reg:expr, $field:ident : $fty:ty) => {
        $crate::contract::build_field_ir::<$fty>($reg, stringify!($field), None, false)
    };
    (@field_dec $map:expr, $field:ident : $fty:ty = ($fdef:expr)) => {
        $crate::contract::decode_object_field::<$fty>($map, stringify!($field), Some(|| $fdef))?
    };
    (@field_dec $map:expr, $field:ident : $fty:ty) => {
        $crate::contract::decode_object_field::<$fty>($map, stringify!($field), None)?
    };
    (@emit [$($meta:tt)*] $vis:vis $name:ident $( ( [$(#[$fmeta:meta])*] $fvis:vis $field:ident : $fty:ty $(= ($fdef:expr))? ) )*) => {
        $($meta)*
        #[derive(Debug, Clone, PartialEq)]
        $vis struct $name {
            $(
                $(#[$fmeta])*
                $fvis $field: $fty,
            )*
        }

        impl $crate::contract::VivariumType for $name {
            fn register(reg: &mut $crate::contract::SchemaRegistry) {
                // Claim before recursing into field types so container-mediated cycles terminate cleanly.
                if !reg.claim::<Self>(stringify!($name)) {
                    return;
                }
                let fields = vec![
                    $(
                        $crate::vivarium_struct!(@field_ir reg, $field : $fty $(= ($fdef))?),
                    )*
                ];
                reg.push_struct($crate::contract::StructIr {
                    name: stringify!($name).to_string(),
                    summary: None,
                    fields,
                });
            }

            fn type_ir() -> $crate::contract::TypeRefIr {
                $crate::contract::TypeRefIr::Struct {
                    name: stringify!($name).to_string(),
                }
            }

            fn to_wire(&self) -> serde_json::Value {
                let mut map = serde_json::Map::new();
                $(
                    map.insert(
                        stringify!($field).to_string(),
                        $crate::contract::VivariumType::to_wire(&self.$field),
                    );
                )*
                serde_json::Value::Object(map)
            }

            fn from_wire(value: &serde_json::Value) -> Result<Self, String> {
                let map = value
                    .as_object()
                    .ok_or_else(|| format!("expected JSON object for struct {}", stringify!($name)))?;
                Ok(Self {
                    $(
                        $field: $crate::vivarium_struct!(@field_dec map, $field : $fty $(= ($fdef))?),
                    )*
                })
            }
        }

        impl $crate::contract::VivariumListElement for $name {}

        impl $crate::contract::VivariumOutput for $name {
            fn register_output(reg: &mut $crate::contract::SchemaRegistry) {
                <Self as $crate::contract::VivariumType>::register(reg);
            }
            fn output_type_ir() -> Option<$crate::contract::TypeRefIr> {
                Some(<Self as $crate::contract::VivariumType>::type_ir())
            }
            fn encode_output(&self) -> serde_json::Value {
                <Self as $crate::contract::VivariumType>::to_wire(self)
            }
        }

        impl $crate::contract::VivariumError for $name {
            fn register_error(reg: &mut $crate::contract::SchemaRegistry) -> Option<String> {
                <Self as $crate::contract::VivariumType>::register(reg);
                Some(stringify!($name).to_string())
            }
            fn into_rpc_error(self) -> $crate::RpcError {
                $crate::RpcError::domain(
                    "domain error",
                    &<Self as $crate::contract::VivariumType>::to_wire(&self),
                )
            }
        }
    };
}

/// Declares a tagged discriminated union (`{"kind":"Variant",...}`) implementing [`crate::contract::VivariumType`], [`crate::contract::VivariumOutput`], and [`crate::contract::VivariumError`].
#[macro_export]
macro_rules! vivarium_union {
    (
        $(#[$meta:meta])*
        $vis:vis enum $name:ident {
            $($body:tt)*
        }
    ) => {
        $crate::vivarium_union!(@parse_vars [$(#[$meta])*] $vis $name [] $($body)*);
    };
    (@parse_vars [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*]) => {
        $crate::vivarium_union!(@emit [$($meta)*] $vis $name $($acc)*);
    };
    (@parse_vars [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] $(#[$vmeta:meta])* $variant:ident { $($fields:tt)* } , $($rest:tt)*) => {
        $crate::vivarium_union!(@parse_fields [$($meta)*] $vis $name [$($acc)*] [$(#[$vmeta])*] $variant [] [$($rest)*] $($fields)*);
    };
    (@parse_vars [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] $(#[$vmeta:meta])* $variant:ident { $($fields:tt)* }) => {
        $crate::vivarium_union!(@parse_fields [$($meta)*] $vis $name [$($acc)*] [$(#[$vmeta])*] $variant [] [] $($fields)*);
    };
    (@parse_vars [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] $(#[$vmeta:meta])* $variant:ident , $($rest:tt)*) => {
        $crate::vivarium_union!(@parse_vars [$($meta)*] $vis $name [$($acc)* (unit [$(#[$vmeta])*] $variant)] $($rest)*);
    };
    (@parse_vars [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] $(#[$vmeta:meta])* $variant:ident) => {
        $crate::vivarium_union!(@emit [$($meta)*] $vis $name $($acc)* (unit [$(#[$vmeta])*] $variant));
    };
    (@parse_fields [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] [$($vmeta:tt)*] $variant:ident [$($facc:tt)*] [$($rest:tt)*]) => {
        $crate::vivarium_union!(@parse_vars [$($meta)*] $vis $name [$($acc)* (struct [$($vmeta)*] $variant [$($facc)*])] $($rest)*);
    };
    (@parse_fields [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] [$($vmeta:tt)*] $variant:ident [$($facc:tt)*] [$($rest:tt)*] $(#[$fmeta:meta])* $field:ident : $fty:ty = $fdef:expr , $($frest:tt)*) => {
        $crate::vivarium_union!(@parse_fields [$($meta)*] $vis $name [$($acc)*] [$($vmeta)*] $variant [$($facc)* ([$(#[$fmeta])*] $field : $fty = ($fdef))] [$($rest)*] $($frest)*);
    };
    (@parse_fields [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] [$($vmeta:tt)*] $variant:ident [$($facc:tt)*] [$($rest:tt)*] $(#[$fmeta:meta])* $field:ident : $fty:ty = $fdef:expr) => {
        $crate::vivarium_union!(@parse_vars [$($meta)*] $vis $name [$($acc)* (struct [$($vmeta)*] $variant [$($facc)* ([$(#[$fmeta])*] $field : $fty = ($fdef))])] $($rest)*);
    };
    (@parse_fields [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] [$($vmeta:tt)*] $variant:ident [$($facc:tt)*] [$($rest:tt)*] $(#[$fmeta:meta])* $field:ident : $fty:ty , $($frest:tt)*) => {
        $crate::vivarium_union!(@parse_fields [$($meta)*] $vis $name [$($acc)*] [$($vmeta)*] $variant [$($facc)* ([$(#[$fmeta])*] $field : $fty)] [$($rest)*] $($frest)*);
    };
    (@parse_fields [$($meta:tt)*] $vis:vis $name:ident [$($acc:tt)*] [$($vmeta:tt)*] $variant:ident [$($facc:tt)*] [$($rest:tt)*] $(#[$fmeta:meta])* $field:ident : $fty:ty) => {
        $crate::vivarium_union!(@parse_vars [$($meta)*] $vis $name [$($acc)* (struct [$($vmeta)*] $variant [$($facc)* ([$(#[$fmeta])*] $field : $fty)])] $($rest)*);
    };
    (@field_ir $reg:expr, $field:ident : $fty:ty = ($fdef:expr)) => {
        $crate::contract::build_field_ir::<$fty>($reg, stringify!($field), Some(|| $fdef), true)
    };
    (@field_ir $reg:expr, $field:ident : $fty:ty) => {
        $crate::contract::build_field_ir::<$fty>($reg, stringify!($field), None, true)
    };
    (@field_dec $map:expr, $field:ident : $fty:ty = ($fdef:expr)) => {
        $crate::contract::decode_object_field::<$fty>($map, stringify!($field), Some(|| $fdef))?
    };
    (@field_dec $map:expr, $field:ident : $fty:ty) => {
        $crate::contract::decode_object_field::<$fty>($map, stringify!($field), None)?
    };
    (@var_ir $reg:expr, unit $variant:ident) => {
        $crate::contract::UnionVariantIr {
            name: stringify!($variant).to_string(),
            summary: None,
            fields: Vec::new(),
        }
    };
    (@var_ir $reg:expr, struct $variant:ident [$( ( [$(#[$fmeta:meta])*] $field:ident : $fty:ty $(= ($fdef:expr))? ) )*]) => {
        $crate::contract::UnionVariantIr {
            name: stringify!($variant).to_string(),
            summary: None,
            fields: vec![
                $(
                    $crate::vivarium_union!(@field_ir $reg, $field : $fty $(= ($fdef))?),
                )*
            ],
        }
    };
    (@build_enc $self:expr, [$($arms:tt)*]) => {
        match $self {
            $($arms)*
        }
    };
    (@build_enc $self:expr, [$($arms:tt)*] (unit $variant:ident) $($rest:tt)*) => {
        $crate::vivarium_union!(@build_enc $self, [
            $($arms)*
            Self::$variant => {
                let mut map = serde_json::Map::new();
                map.insert("kind".to_string(), serde_json::Value::String(stringify!($variant).to_string()));
                serde_json::Value::Object(map)
            }
        ] $($rest)*)
    };
    (@build_enc $self:expr, [$($arms:tt)*] (struct $variant:ident [$( ( [$(#[$fmeta:meta])*] $field:ident : $fty:ty $(= ($fdef:expr))? ) )*]) $($rest:tt)*) => {
        $crate::vivarium_union!(@build_enc $self, [
            $($arms)*
            Self::$variant { $($field),* } => {
                let mut map = serde_json::Map::new();
                map.insert("kind".to_string(), serde_json::Value::String(stringify!($variant).to_string()));
                $(
                    map.insert(
                        stringify!($field).to_string(),
                        $crate::contract::VivariumType::to_wire($field),
                    );
                )*
                serde_json::Value::Object(map)
            }
        ] $($rest)*)
    };
    (@var_dec $map:expr, unit $variant:ident) => {
        Ok(Self::$variant)
    };
    (@var_dec $map:expr, struct $variant:ident [$( ( [$(#[$fmeta:meta])*] $field:ident : $fty:ty $(= ($fdef:expr))? ) )*]) => {
        Ok(Self::$variant {
            $(
                $field: $crate::vivarium_union!(@field_dec $map, $field : $fty $(= ($fdef))?),
            )*
        })
    };
    (@emit [$($meta:tt)*] $vis:vis $name:ident $($vars:tt)*) => {
        $crate::vivarium_union!(@build_enum [$($meta)*] $vis $name [] [$($vars)*] $($vars)*);
    };
    (@build_enum [$($meta:tt)*] $vis:vis $name:ident [$($enum_body:tt)*] [$($all_vars:tt)*]) => {
        $($meta)*
        #[derive(Debug, Clone, PartialEq)]
        $vis enum $name {
            $($enum_body)*
        }
        $crate::vivarium_union!(@emit_impls $name $($all_vars)*);
    };
    (@build_enum [$($meta:tt)*] $vis:vis $name:ident [$($enum_body:tt)*] [$($all_vars:tt)*] (unit [$(#[$vmeta:meta])*] $variant:ident) $($rest:tt)*) => {
        $crate::vivarium_union!(@build_enum [$($meta)*] $vis $name [$($enum_body)* $(#[$vmeta])* $variant,] [$($all_vars)*] $($rest)*);
    };
    (@build_enum [$($meta:tt)*] $vis:vis $name:ident [$($enum_body:tt)*] [$($all_vars:tt)*] (struct [$(#[$vmeta:meta])*] $variant:ident [$( ( [$(#[$fmeta:meta])*] $field:ident : $fty:ty $(= ($fdef:expr))? ) )*]) $($rest:tt)*) => {
        $crate::vivarium_union!(@build_enum [$($meta)*] $vis $name [$($enum_body)* $(#[$vmeta])* $variant { $( $(#[$fmeta])* $field: $fty, )* },] [$($all_vars)*] $($rest)*);
    };
    (@emit_impls $name:ident $( ( $kind:ident [$($vmeta:tt)*] $variant:ident $( [$($fields:tt)*] )? ) )*) => {
        impl $crate::contract::VivariumType for $name {
            fn register(reg: &mut $crate::contract::SchemaRegistry) {
                // Claim before recursing into field types so container-mediated cycles terminate cleanly.
                if !reg.claim::<Self>(stringify!($name)) {
                    return;
                }
                let variants = vec![
                    $(
                        $crate::vivarium_union!(@var_ir reg, $kind $variant $( [$($fields)*] )?),
                    )*
                ];
                reg.push_union($crate::contract::UnionIr {
                    name: stringify!($name).to_string(),
                    summary: None,
                    variants,
                });
            }

            fn type_ir() -> $crate::contract::TypeRefIr {
                $crate::contract::TypeRefIr::Union {
                    name: stringify!($name).to_string(),
                }
            }

            fn to_wire(&self) -> serde_json::Value {
                $crate::vivarium_union!(@build_enc self, [] $( ( $kind $variant $( [$($fields)*] )? ) )*)
            }

            fn from_wire(value: &serde_json::Value) -> Result<Self, String> {
                let map = value
                    .as_object()
                    .ok_or_else(|| format!("expected JSON object for union {}", stringify!($name)))?;
                let kind = map
                    .get("kind")
                    .and_then(|v| v.as_str())
                    .ok_or_else(|| format!("missing string discriminator 'kind' on {}", stringify!($name)))?;
                match kind {
                    $(
                        stringify!($variant) => {
                            $crate::vivarium_union!(@var_dec map, $kind $variant $( [$($fields)*] )?)
                        }
                    )*
                    _ => Err(format!("unknown {} variant kind '{kind}'", stringify!($name))),
                }
            }
        }

        impl $crate::contract::VivariumListElement for $name {}

        impl $crate::contract::VivariumOutput for $name {
            fn register_output(reg: &mut $crate::contract::SchemaRegistry) {
                <Self as $crate::contract::VivariumType>::register(reg);
            }
            fn output_type_ir() -> Option<$crate::contract::TypeRefIr> {
                Some(<Self as $crate::contract::VivariumType>::type_ir())
            }
            fn encode_output(&self) -> serde_json::Value {
                <Self as $crate::contract::VivariumType>::to_wire(self)
            }
        }

        impl $crate::contract::VivariumError for $name {
            fn register_error(reg: &mut $crate::contract::SchemaRegistry) -> Option<String> {
                <Self as $crate::contract::VivariumType>::register(reg);
                Some(stringify!($name).to_string())
            }
            fn into_rpc_error(self) -> $crate::RpcError {
                $crate::RpcError::domain(
                    "domain error",
                    &<Self as $crate::contract::VivariumType>::to_wire(&self),
                )
            }
        }
    };
}

/// Re-exports used by macro expansions so callers need no extra `vivarium-schema` imports.
pub use vivarium_schema::{
    DefaultValueIr, EnumIr, EnumMemberIr, StructIr, TypeRefIr, UnionIr, UnionVariantIr,
};
