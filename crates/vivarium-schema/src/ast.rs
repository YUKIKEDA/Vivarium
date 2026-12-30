use crate::error::Span;

#[derive(Debug, Clone)]
pub struct FileAst {
    pub imports: Vec<ImportAst>,
    pub items: Vec<ItemAst>,
}

#[derive(Debug, Clone)]
pub struct ImportAst {
    pub path: String,
    pub span: Span,
}

#[derive(Debug, Clone)]
pub enum ItemAst {
    Enum(EnumAst),
    Struct(StructAst),
    Union(UnionAst),
    Namespace(NamespaceAst),
    Method(MethodAst),
    Event(EventAst),
}

#[derive(Debug, Clone)]
pub struct EnumAst {
    pub name: String,
    pub summary: Option<String>,
    pub members: Vec<EnumMemberAst>,
    pub span: Span,
}

#[derive(Debug, Clone)]
pub struct EnumMemberAst {
    pub name: String,
    pub value: Option<i64>,
    pub summary: Option<String>,
    pub span: Span,
}

#[derive(Debug, Clone)]
pub struct StructAst {
    pub name: String,
    pub summary: Option<String>,
    pub fields: Vec<FieldAst>,
    pub span: Span,
}

#[derive(Debug, Clone)]
pub struct FieldAst {
    pub name: String,
    pub ty: TypeExprAst,
    pub default: Option<LiteralAst>,
    pub summary: Option<String>,
    pub span: Span,
}

#[derive(Debug, Clone)]
pub struct UnionAst {
    pub name: String,
    pub summary: Option<String>,
    pub variants: Vec<UnionVariantAst>,
    pub span: Span,
}

#[derive(Debug, Clone)]
pub struct UnionVariantAst {
    pub name: String,
    pub fields: Vec<FieldAst>,
    pub summary: Option<String>,
    pub span: Span,
}

#[derive(Debug, Clone)]
pub struct NamespaceAst {
    pub name: String,
    pub summary: Option<String>,
    pub methods: Vec<MethodAst>,
    pub events: Vec<EventAst>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum MethodKindAst {
    Command,
    Query,
}

#[derive(Debug, Clone)]
pub struct MethodAst {
    pub kind: MethodKindAst,
    pub name: String,
    pub summary: Option<String>,
    pub params: Vec<FieldAst>,
    pub return_type: Option<TypeExprAst>,
    pub throws_type: Option<(String, Span)>,
    pub span: Span,
}

#[derive(Debug, Clone)]
pub struct EventAst {
    pub name: String,
    pub summary: Option<String>,
    pub payload_type: TypeExprAst,
    pub span: Span,
}

#[derive(Debug, Clone)]
pub enum TypeExprAst {
    Named {
        name: String,
        span: Span,
    },
    List {
        element: Box<TypeExprAst>,
        span: Span,
    },
    Map {
        key: Box<TypeExprAst>,
        value: Box<TypeExprAst>,
        span: Span,
    },
    Option {
        inner: Box<TypeExprAst>,
        span: Span,
    },
}

impl TypeExprAst {
    pub fn span(&self) -> Span {
        match self {
            Self::Named { span, .. }
            | Self::List { span, .. }
            | Self::Map { span, .. }
            | Self::Option { span, .. } => *span,
        }
    }
}

#[derive(Debug, Clone)]
pub enum LiteralAst {
    Bool(bool, Span),
    Int(i64, Span),
    Float(f64, Span),
    String(String, Span),
    None(Span),
    EmptyList(Span),
    EnumVariant {
        enum_name: String,
        member: String,
        span: Span,
    },
}
