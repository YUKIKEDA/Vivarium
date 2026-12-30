//! Untyped abstract syntax tree (AST) produced by the `.viv` schema parser.
//!
//! Every node carries a 1-based [`Span`] pointing to its source token so semantic validation in
//! [`crate::resolve`] can report accurate diagnostics across imported files.

use crate::error::Span;

/// Parsed contents of a single `.viv` source file before import resolution.
#[derive(Debug, Clone)]
pub struct FileAst {
    /// Relative `import "..." ;` directives declared in source order.
    pub imports: Vec<ImportAst>,
    /// Top-level declarations (types, namespaces, methods, and events).
    pub items: Vec<ItemAst>,
}

/// Relative `.viv` file import directive (`import "path.viv";`).
#[derive(Debug, Clone)]
pub struct ImportAst {
    /// Raw path literal from the source file, resolved relative to the importer's directory.
    pub path: String,
    /// Location of the `import` keyword for diagnostics (such as rejecting in-memory imports).
    pub span: Span,
}

/// Any top-level declaration permitted in a `.viv` file.
#[derive(Debug, Clone)]
pub enum ItemAst {
    /// Integer-backed `enum` declaration.
    Enum(EnumAst),
    /// Product `struct` declaration.
    Struct(StructAst),
    /// Tagged `union` declaration discriminated by a `"kind"` field on the wire.
    Union(UnionAst),
    /// Grouping `namespace` whose prefix qualifies contained methods and events.
    Namespace(NamespaceAst),
    /// Top-level (un-namespaced) `command` or `query` method declaration.
    Method(MethodAst),
    /// Top-level (un-namespaced) broadcast `event` declaration.
    Event(EventAst),
}

/// Parsed `enum` declaration with optional explicit integer discriminants.
#[derive(Debug, Clone)]
pub struct EnumAst {
    /// Unqualified enum type identifier.
    pub name: String,
    /// Leading `///` doc comments joined with newlines, if any.
    pub summary: Option<String>,
    /// Enum members in declaration order; omitted values auto-increment from the previous value.
    pub members: Vec<EnumMemberAst>,
    /// Location of the `enum` keyword.
    pub span: Span,
}

/// Single member inside an [`EnumAst`].
#[derive(Debug, Clone)]
pub struct EnumMemberAst {
    /// Member identifier unique within its enclosing enum.
    pub name: String,
    /// Explicit discriminant parsed as `i128` before range-checking against `i32` during lowering.
    pub value: Option<i128>,
    /// Leading `///` doc comments joined with newlines, if any.
    pub summary: Option<String>,
    /// Location of the member identifier.
    pub span: Span,
}

/// Parsed `struct` record declaration.
#[derive(Debug, Clone)]
pub struct StructAst {
    /// Unqualified struct type identifier.
    pub name: String,
    /// Leading `///` doc comments joined with newlines, if any.
    pub summary: Option<String>,
    /// Ordered struct fields.
    pub fields: Vec<FieldAst>,
    /// Location of the `struct` keyword.
    pub span: Span,
}

/// Field in a struct or union variant, or parameter in a method signature.
#[derive(Debug, Clone)]
pub struct FieldAst {
    /// Field or parameter identifier unique within its enclosing container.
    pub name: String,
    /// Syntactic type expression resolved against built-ins and user types during lowering.
    pub ty: TypeExprAst,
    /// Optional default value literal, type-checked during lowering.
    pub default: Option<LiteralAst>,
    /// Leading `///` doc comments joined with newlines, if any.
    pub summary: Option<String>,
    /// Location of the field or parameter name.
    pub span: Span,
}

/// Parsed tagged `union` declaration.
#[derive(Debug, Clone)]
pub struct UnionAst {
    /// Unqualified union type identifier.
    pub name: String,
    /// Leading `///` doc comments joined with newlines, if any.
    pub summary: Option<String>,
    /// Variant declarations; each variant's wire tag equals [`UnionVariantAst::name`].
    pub variants: Vec<UnionVariantAst>,
    /// Location of the `union` keyword.
    pub span: Span,
}

/// Single variant inside a [`UnionAst`].
#[derive(Debug, Clone)]
pub struct UnionVariantAst {
    /// Variant tag name emitted as the JSON `"kind"` discriminator.
    pub name: String,
    /// Payload fields carried by this variant (empty for unit variants).
    pub fields: Vec<FieldAst>,
    /// Leading `///` doc comments joined with newlines, if any.
    pub summary: Option<String>,
    /// Location of the variant identifier.
    pub span: Span,
}

/// Parsed `namespace` block grouping RPC methods and events under a dot-separated prefix.
#[derive(Debug, Clone)]
pub struct NamespaceAst {
    /// Namespace prefix prepended as `"<name>.<item>"` to contained wire names.
    pub name: String,
    /// Leading `///` doc comments joined with newlines, if any.
    pub summary: Option<String>,
    /// Commands and queries declared inside the namespace block.
    pub methods: Vec<MethodAst>,
    /// Broadcast events declared inside the namespace block.
    pub events: Vec<EventAst>,
}

/// Concurrency classification keyword on a method declaration.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum MethodKindAst {
    /// `command`: mutating RPC serialized under the host's exclusive writer gate.
    Command,
    /// `query`: read-only RPC eligible for parallel execution under the reader gate.
    Query,
}

/// Parsed `command` or `query` method signature.
#[derive(Debug, Clone)]
pub struct MethodAst {
    /// Whether the declaration used the `command` or `query` keyword.
    pub kind: MethodKindAst,
    /// Local method name without its enclosing namespace prefix.
    pub name: String,
    /// Leading `///` doc comments joined with newlines, if any.
    pub summary: Option<String>,
    /// Ordered parameter declarations.
    pub params: Vec<FieldAst>,
    /// Declared return type; mandatory for queries and optional for void commands.
    pub return_type: Option<TypeExprAst>,
    /// Optional `throws <ErrorType>` annotation paired with the error identifier's span.
    pub throws_type: Option<(String, Span)>,
    /// Location of the `command` or `query` keyword.
    pub span: Span,
}

/// Parsed broadcast `event` declaration carrying a single payload type.
#[derive(Debug, Clone)]
pub struct EventAst {
    /// Local event name without its enclosing namespace prefix.
    pub name: String,
    /// Leading `///` doc comments joined with newlines, if any.
    pub summary: Option<String>,
    /// Type expression for the event payload emitted on the wire.
    pub payload_type: TypeExprAst,
    /// Location of the `event` keyword.
    pub span: Span,
}

/// Syntactic type expression before built-in and user-type resolution.
#[derive(Debug, Clone)]
pub enum TypeExprAst {
    /// Bare identifier referencing a built-in scalar or user-declared type.
    Named {
        /// Identifier spelling as written in the schema.
        name: String,
        /// Location of the identifier token.
        span: Span,
    },
    /// Homogeneous list expression written `List<T>`.
    List {
        /// Element type expression.
        element: Box<TypeExprAst>,
        /// Location of the `List` keyword token.
        span: Span,
    },
    /// Key-value map expression written `Map<K, V>` (keys are restricted to `string` in validation).
    Map {
        /// Key type expression; validated to resolve to `string`.
        key: Box<TypeExprAst>,
        /// Value type expression.
        value: Box<TypeExprAst>,
        /// Location of the `Map` keyword token.
        span: Span,
    },
    /// Nullable type written either `Option<T>` or postfix `T?`.
    Option {
        /// Wrapped inner type expression.
        inner: Box<TypeExprAst>,
        /// Location of the `Option` keyword or postfix `?` token.
        span: Span,
    },
}

impl TypeExprAst {
    /// Returns the source [`Span`] anchored on the outer type constructor or postfix `?`.
    pub fn span(&self) -> Span {
        // Every variant stores its anchor span directly, so callers can report validation
        // errors (such as non-string Map keys or nested Option) without re-inspecting children.
        match self {
            Self::Named { span, .. }
            | Self::List { span, .. }
            | Self::Map { span, .. }
            | Self::Option { span, .. } => *span,
        }
    }
}

/// Default value literal attached to a field or parameter via `= <literal>`.
#[derive(Debug, Clone)]
pub enum LiteralAst {
    /// Boolean literal (`true` or `false`).
    Bool(bool, Span),
    /// Integer literal widened to `i128`; narrowed/range-checked against the target integer type.
    Int(i128, Span),
    /// Finite IEEE 754 floating-point literal.
    Float(f64, Span),
    /// Unescaped UTF-8 string literal.
    String(String, Span),
    /// Null/absent optional default written `none` or `null`.
    None(Span),
    /// Empty list default written `[]`.
    EmptyList(Span),
    /// Qualified enum member default written `EnumName.Member`.
    EnumVariant {
        /// Enum type name prefix before the dot.
        enum_name: String,
        /// Enum member identifier after the dot.
        member: String,
        /// Location of the enum type name token.
        span: Span,
    },
}
