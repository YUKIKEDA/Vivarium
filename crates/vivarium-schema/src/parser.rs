//! Recursive-descent parser converting `.viv` token streams into [`FileAst`].
//!
//! Keywords are matched contextually against [`TokenKind::Ident`], so declarations remain
//! flexible while trailing commas are permitted in enums, structs, union variants, and
//! parameter lists.

use std::path::Path;

use crate::ast::{
    EnumAst, EnumMemberAst, EventAst, FieldAst, FileAst, ImportAst, ItemAst, LiteralAst, MethodAst,
    MethodKindAst, NamespaceAst, StructAst, TypeExprAst, UnionAst, UnionVariantAst,
};
use crate::error::{SchemaError, Span};
use crate::lexer::{Lexer, Token, TokenKind};

/// Lexes and parses a single `.viv` source document into an untyped [`FileAst`].
///
/// # Errors
///
/// Returns [`SchemaError::Syntax`] if tokenization fails or the grammar is violated.
pub fn parse_file(input: &str, path: &Path) -> Result<FileAst, SchemaError> {
    let tokens = Lexer::new(input, path).tokenize()?;
    Parser {
        tokens,
        pos: 0,
        path,
    }
    .parse_file()
}

/// Cursor-based recursive-descent parser over a slice of lexed [`Token`]s.
struct Parser<'a> {
    /// Complete token vector guaranteed to end with [`TokenKind::Eof`].
    tokens: Vec<Token>,
    /// Index of the next unconsumed token (clamped to the trailing `Eof` token).
    pos: usize,
    /// Source file path attached to emitted [`SchemaError::Syntax`] diagnostics.
    path: &'a Path,
}

impl Parser<'_> {
    /// Parses all top-level imports and declarations until [`TokenKind::Eof`].
    fn parse_file(&mut self) -> Result<FileAst, SchemaError> {
        let mut imports = Vec::new();
        let mut items = Vec::new();

        loop {
            let doc = self.take_doc_comments();
            if self.is_eof() {
                break;
            }
            let kw_tok = self.peek().clone();
            let kw = match &kw_tok.kind {
                TokenKind::Ident(s) => s.clone(),
                _ => {
                    return Err(self.err(
                        kw_tok.span,
                        "expected declaration ('import', 'enum', 'struct', 'union', 'namespace', 'command', 'query', or 'event')",
                    ));
                }
            };
            match kw.as_str() {
                "import" => {
                    // Reject orphaned doc comments on imports instead of silently discarding them.
                    if doc.is_some() {
                        return Err(self.err(kw_tok.span, "doc comments cannot attach to 'import'"));
                    }
                    self.advance();
                    let path_tok = self.advance().clone();
                    let path_lit = match path_tok.kind {
                        TokenKind::StringLit(s) => s,
                        _ => {
                            return Err(self.err(path_tok.span, "expected string path in import"));
                        }
                    };
                    self.expect(&TokenKind::Semicolon, "';'")?;
                    imports.push(ImportAst {
                        path: path_lit,
                        span: kw_tok.span,
                    });
                }
                "enum" => items.push(ItemAst::Enum(self.parse_enum(doc)?)),
                "struct" => items.push(ItemAst::Struct(self.parse_struct(doc)?)),
                "union" => items.push(ItemAst::Union(self.parse_union(doc)?)),
                "namespace" => items.push(ItemAst::Namespace(self.parse_namespace(doc)?)),
                "command" => items.push(ItemAst::Method(
                    self.parse_method(MethodKindAst::Command, doc)?,
                )),
                "query" => items.push(ItemAst::Method(
                    self.parse_method(MethodKindAst::Query, doc)?,
                )),
                "event" => items.push(ItemAst::Event(self.parse_event(doc)?)),
                other => {
                    return Err(self.err(
                        kw_tok.span,
                        format!("unexpected top-level keyword '{other}'"),
                    ));
                }
            }
        }

        Ok(FileAst { imports, items })
    }

    /// Parses an `enum Name { Member [= int], ... }` declaration.
    fn parse_enum(&mut self, summary: Option<String>) -> Result<EnumAst, SchemaError> {
        let span = self.advance().span; // 'enum'
        let name = self.expect_ident("enum name")?;
        self.expect(&TokenKind::LBrace, "'{'")?;
        let mut members = Vec::new();
        loop {
            let member_doc = self.take_doc_comments();
            if matches!(self.peek().kind, TokenKind::RBrace) {
                self.advance();
                break;
            }
            let m_span = self.peek().span;
            let m_name = self.expect_ident("enum member name")?;
            let value = if matches!(self.peek().kind, TokenKind::Equals) {
                self.advance();
                let tok = self.advance().clone();
                match tok.kind {
                    TokenKind::Int(v) => Some(v),
                    _ => return Err(self.err(tok.span, "expected integer enum value")),
                }
            } else {
                None
            };
            members.push(EnumMemberAst {
                name: m_name,
                value,
                summary: member_doc,
                span: m_span,
            });
            // Allow an optional trailing comma before '}' while requiring commas between members.
            if matches!(self.peek().kind, TokenKind::Comma) {
                self.advance();
            } else if !matches!(self.peek().kind, TokenKind::RBrace) {
                return Err(self.err(self.peek().span, "expected ',' or '}' in enum"));
            }
        }
        Ok(EnumAst {
            name,
            summary,
            members,
            span,
        })
    }

    /// Parses a `struct Name { field: Type [= default], ... }` declaration.
    fn parse_struct(&mut self, summary: Option<String>) -> Result<StructAst, SchemaError> {
        let span = self.advance().span; // 'struct'
        let name = self.expect_ident("struct name")?;
        let fields = self.parse_field_block("struct")?;
        Ok(StructAst {
            name,
            summary,
            fields,
            span,
        })
    }

    /// Parses a brace-delimited list of fields shared by structs and union variants.
    fn parse_field_block(&mut self, owner: &str) -> Result<Vec<FieldAst>, SchemaError> {
        self.expect(&TokenKind::LBrace, "'{'")?;
        let mut fields = Vec::new();
        loop {
            let field_doc = self.take_doc_comments();
            if matches!(self.peek().kind, TokenKind::RBrace) {
                self.advance();
                break;
            }
            let f = self.parse_field(field_doc)?;
            fields.push(f);
            if matches!(self.peek().kind, TokenKind::Comma) {
                self.advance();
            } else if !matches!(self.peek().kind, TokenKind::RBrace) {
                return Err(self.err(self.peek().span, format!("expected ',' or '}}' in {owner}")));
            }
        }
        Ok(fields)
    }

    /// Parses a single `name: Type [= literal]` field or method parameter.
    fn parse_field(&mut self, summary: Option<String>) -> Result<FieldAst, SchemaError> {
        let span = self.peek().span;
        let name = self.expect_ident("field name")?;
        self.expect(&TokenKind::Colon, "':'")?;
        let ty = self.parse_type_expr()?;
        let default = if matches!(self.peek().kind, TokenKind::Equals) {
            self.advance();
            Some(self.parse_literal()?)
        } else {
            None
        };
        Ok(FieldAst {
            name,
            ty,
            default,
            summary,
            span,
        })
    }

    /// Parses a tagged `union Name { Variant [{ ... }], ... }` declaration.
    fn parse_union(&mut self, summary: Option<String>) -> Result<UnionAst, SchemaError> {
        let span = self.advance().span; // 'union'
        let name = self.expect_ident("union name")?;
        self.expect(&TokenKind::LBrace, "'{'")?;
        let mut variants = Vec::new();
        loop {
            let v_doc = self.take_doc_comments();
            if matches!(self.peek().kind, TokenKind::RBrace) {
                self.advance();
                break;
            }
            let v_span = self.peek().span;
            let v_name = self.expect_ident("union variant name")?;
            // Variants without `{ ... }` are unit variants carrying only the `"kind"` tag.
            let fields = if matches!(self.peek().kind, TokenKind::LBrace) {
                self.parse_field_block("union variant")?
            } else {
                Vec::new()
            };
            variants.push(UnionVariantAst {
                name: v_name,
                fields,
                summary: v_doc,
                span: v_span,
            });
            if matches!(self.peek().kind, TokenKind::Comma) {
                self.advance();
            } else if !matches!(self.peek().kind, TokenKind::RBrace) {
                return Err(self.err(self.peek().span, "expected ',' or '}' in union"));
            }
        }
        Ok(UnionAst {
            name,
            summary,
            variants,
            span,
        })
    }

    /// Parses a `namespace name { ... }` block containing only methods and events.
    fn parse_namespace(&mut self, summary: Option<String>) -> Result<NamespaceAst, SchemaError> {
        self.advance(); // 'namespace'
        let name = self.expect_ident("namespace name")?;
        self.expect(&TokenKind::LBrace, "'{'")?;
        let mut methods = Vec::new();
        let mut events = Vec::new();
        loop {
            let doc = self.take_doc_comments();
            if matches!(self.peek().kind, TokenKind::RBrace) {
                self.advance();
                break;
            }
            let tok = self.peek().clone();
            match &tok.kind {
                TokenKind::Ident(s) if s == "command" => {
                    methods.push(self.parse_method(MethodKindAst::Command, doc)?);
                }
                TokenKind::Ident(s) if s == "query" => {
                    methods.push(self.parse_method(MethodKindAst::Query, doc)?);
                }
                TokenKind::Ident(s) if s == "event" => {
                    events.push(self.parse_event(doc)?);
                }
                _ => {
                    return Err(self.err(
                        tok.span,
                        "expected 'command', 'query', 'event', or '}' inside namespace",
                    ));
                }
            }
        }
        Ok(NamespaceAst {
            name,
            summary,
            methods,
            events,
        })
    }

    /// Parses a `command` or `query` signature with optional `-> Type` and `throws ErrType`.
    fn parse_method(
        &mut self,
        kind: MethodKindAst,
        summary: Option<String>,
    ) -> Result<MethodAst, SchemaError> {
        let span = self.advance().span; // 'command' or 'query'
        let name = self.expect_ident("method name")?;
        self.expect(&TokenKind::LParen, "'('")?;
        let mut params = Vec::new();
        loop {
            let param_doc = self.take_doc_comments();
            if matches!(self.peek().kind, TokenKind::RParen) {
                self.advance();
                break;
            }
            params.push(self.parse_field(param_doc)?);
            if matches!(self.peek().kind, TokenKind::Comma) {
                self.advance();
            } else if !matches!(self.peek().kind, TokenKind::RParen) {
                return Err(self.err(self.peek().span, "expected ',' or ')' in parameter list"));
            }
        }
        let return_type = if matches!(self.peek().kind, TokenKind::Arrow) {
            self.advance();
            Some(self.parse_type_expr()?)
        } else {
            None
        };
        // `throws` is parsed contextually so user fields or types may still use the word.
        let throws_type = if matches!(&self.peek().kind, TokenKind::Ident(s) if s == "throws") {
            self.advance();
            let err_span = self.peek().span;
            let err_name = self.expect_ident("error type name after 'throws'")?;
            Some((err_name, err_span))
        } else {
            None
        };
        self.expect(&TokenKind::Semicolon, "';'")?;
        Ok(MethodAst {
            kind,
            name,
            summary,
            params,
            return_type,
            throws_type,
            span,
        })
    }

    /// Parses an `event name(PayloadType);` declaration.
    fn parse_event(&mut self, summary: Option<String>) -> Result<EventAst, SchemaError> {
        let span = self.advance().span; // 'event'
        let name = self.expect_ident("event name")?;
        self.expect(&TokenKind::LParen, "'('")?;
        let payload_type = self.parse_type_expr()?;
        self.expect(&TokenKind::RParen, "')'")?;
        self.expect(&TokenKind::Semicolon, "';'")?;
        Ok(EventAst {
            name,
            summary,
            payload_type,
            span,
        })
    }

    /// Parses a named, generic (`List<T>`, `Map<K, V>`, `Option<T>`), or postfix-optional (`T?`) type.
    fn parse_type_expr(&mut self) -> Result<TypeExprAst, SchemaError> {
        let tok = self.advance().clone();
        let mut ty = match tok.kind {
            TokenKind::Ident(name) if name == "List" => {
                self.expect(&TokenKind::LAngle, "'<'")?;
                let element = Box::new(self.parse_type_expr()?);
                self.expect(&TokenKind::RAngle, "'>'")?;
                TypeExprAst::List {
                    element,
                    span: tok.span,
                }
            }
            TokenKind::Ident(name) if name == "Map" => {
                self.expect(&TokenKind::LAngle, "'<'")?;
                let key = Box::new(self.parse_type_expr()?);
                self.expect(&TokenKind::Comma, "','")?;
                let value = Box::new(self.parse_type_expr()?);
                self.expect(&TokenKind::RAngle, "'>'")?;
                TypeExprAst::Map {
                    key,
                    value,
                    span: tok.span,
                }
            }
            TokenKind::Ident(name) if name == "Option" => {
                self.expect(&TokenKind::LAngle, "'<'")?;
                let inner = Box::new(self.parse_type_expr()?);
                self.expect(&TokenKind::RAngle, "'>'")?;
                TypeExprAst::Option {
                    inner,
                    span: tok.span,
                }
            }
            TokenKind::Ident(name) => TypeExprAst::Named {
                name,
                span: tok.span,
            },
            _ => return Err(self.err(tok.span, "expected type name")),
        };

        // Desugar postfix `T?` into `Option<T>`; nested `Option<Option<T>>` is rejected later
        // during semantic validation with a clearer diagnostic.
        if matches!(self.peek().kind, TokenKind::Question) {
            let q_span = self.advance().span;
            ty = TypeExprAst::Option {
                inner: Box::new(ty),
                span: q_span,
            };
        }
        Ok(ty)
    }

    /// Parses a field/parameter default value literal.
    fn parse_literal(&mut self) -> Result<LiteralAst, SchemaError> {
        let tok = self.advance().clone();
        match tok.kind {
            TokenKind::Int(v) => Ok(LiteralAst::Int(v, tok.span)),
            TokenKind::Float(v) => Ok(LiteralAst::Float(v, tok.span)),
            TokenKind::StringLit(v) => Ok(LiteralAst::String(v, tok.span)),
            TokenKind::LBracket => {
                self.expect(&TokenKind::RBracket, "']' for empty list default")?;
                Ok(LiteralAst::EmptyList(tok.span))
            }
            TokenKind::Ident(s) => match s.as_str() {
                "true" => Ok(LiteralAst::Bool(true, tok.span)),
                "false" => Ok(LiteralAst::Bool(false, tok.span)),
                "none" | "null" => Ok(LiteralAst::None(tok.span)),
                _ => {
                    if matches!(self.peek().kind, TokenKind::Dot) {
                        self.advance();
                        let member = self.expect_ident("enum variant name")?;
                        Ok(LiteralAst::EnumVariant {
                            enum_name: s,
                            member,
                            span: tok.span,
                        })
                    } else {
                        Err(self.err(tok.span, format!("invalid default literal '{s}'")))
                    }
                }
            },
            _ => Err(self.err(tok.span, "expected default value literal")),
        }
    }

    /// Drains any consecutive leading `///` doc comment tokens and joins them with `'\n'`.
    fn take_doc_comments(&mut self) -> Option<String> {
        let mut lines = Vec::new();
        while let TokenKind::DocComment(text) = &self.peek().kind {
            lines.push(text.clone());
            self.advance();
        }
        if lines.is_empty() {
            None
        } else {
            Some(lines.join("\n"))
        }
    }

    /// Consumes the next token if it matches `expected`, otherwise reports a syntax error.
    fn expect(&mut self, expected: &TokenKind, label: &str) -> Result<Token, SchemaError> {
        let tok = self.peek().clone();
        if &tok.kind == expected {
            Ok(self.advance().clone())
        } else {
            Err(self.err(tok.span, format!("expected {label}")))
        }
    }

    /// Consumes and returns the next token's identifier text, or reports `expected {label}`.
    fn expect_ident(&mut self, label: &str) -> Result<String, SchemaError> {
        let tok = self.advance().clone();
        match tok.kind {
            TokenKind::Ident(s) => Ok(s),
            _ => Err(self.err(tok.span, format!("expected {label}"))),
        }
    }

    /// Returns the current token, clamping at the trailing `Eof` sentinel to avoid panics.
    fn peek(&self) -> &Token {
        &self.tokens[self.pos.min(self.tokens.len() - 1)]
    }

    /// Returns the current token and advances `pos` unless already sitting on `Eof`.
    fn advance(&mut self) -> &Token {
        let idx = self.pos.min(self.tokens.len() - 1);
        if self.pos < self.tokens.len() - 1 {
            self.pos += 1;
        }
        &self.tokens[idx]
    }

    /// Returns `true` when the parser cursor has reached the synthetic [`TokenKind::Eof`].
    fn is_eof(&self) -> bool {
        matches!(self.peek().kind, TokenKind::Eof)
    }

    /// Builds a [`SchemaError::Syntax`] anchored at `span` for the current source file.
    fn err(&self, span: Span, message: impl Into<String>) -> SchemaError {
        SchemaError::Syntax {
            path: self.path.to_path_buf(),
            span,
            message: message.into(),
        }
    }
}
