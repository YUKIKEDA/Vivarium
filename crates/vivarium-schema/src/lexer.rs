use std::path::Path;

use crate::error::{SchemaError, Span};

#[derive(Debug, Clone, PartialEq)]
pub enum TokenKind {
    DocComment(String),
    Ident(String),
    Int(i64),
    Float(f64),
    StringLit(String),
    LBrace,
    RBrace,
    LParen,
    RParen,
    LBracket,
    RBracket,
    LAngle,
    RAngle,
    Comma,
    Colon,
    Semicolon,
    Equals,
    Question,
    Dot,
    Arrow,
    Eof,
}

#[derive(Debug, Clone, PartialEq)]
pub struct Token {
    pub kind: TokenKind,
    pub span: Span,
}

pub struct Lexer<'a> {
    src: &'a [u8],
    pos: usize,
    line: usize,
    column: usize,
    path: &'a Path,
}

impl<'a> Lexer<'a> {
    pub fn new(input: &'a str, path: &'a Path) -> Self {
        Self {
            src: input.as_bytes(),
            pos: 0,
            line: 1,
            column: 1,
            path,
        }
    }

    pub fn tokenize(mut self) -> Result<Vec<Token>, SchemaError> {
        let mut tokens = Vec::new();
        while let Some(b) = self.peek() {
            if b.is_ascii_whitespace() {
                self.advance();
                continue;
            }
            let span = Span::new(self.line, self.column);
            if b == b'/' {
                match self.peek_at(1) {
                    Some(b'/') => {
                        if self.peek_at(2) == Some(b'/') && self.peek_at(3) != Some(b'/') {
                            self.advance();
                            self.advance();
                            self.advance();
                            let start = self.pos;
                            while let Some(c) = self.peek() {
                                if c == b'\n' {
                                    break;
                                }
                                self.advance();
                            }
                            let raw = std::str::from_utf8(&self.src[start..self.pos])
                                .map_err(|_| self.err(span, "invalid UTF-8 in doc comment"))?;
                            tokens.push(Token {
                                kind: TokenKind::DocComment(raw.trim().to_string()),
                                span,
                            });
                        } else {
                            while let Some(c) = self.peek() {
                                if c == b'\n' {
                                    break;
                                }
                                self.advance();
                            }
                        }
                        continue;
                    }
                    Some(b'*') => {
                        self.advance();
                        self.advance();
                        let mut closed = false;
                        while let Some(c) = self.peek() {
                            if c == b'*' && self.peek_at(1) == Some(b'/') {
                                self.advance();
                                self.advance();
                                closed = true;
                                break;
                            }
                            self.advance();
                        }
                        if !closed {
                            return Err(self.err(span, "unterminated block comment"));
                        }
                        continue;
                    }
                    _ => return Err(self.err(span, "unexpected '/'")),
                }
            }

            let kind = match b {
                b'{' => {
                    self.advance();
                    TokenKind::LBrace
                }
                b'}' => {
                    self.advance();
                    TokenKind::RBrace
                }
                b'(' => {
                    self.advance();
                    TokenKind::LParen
                }
                b')' => {
                    self.advance();
                    TokenKind::RParen
                }
                b'[' => {
                    self.advance();
                    TokenKind::LBracket
                }
                b']' => {
                    self.advance();
                    TokenKind::RBracket
                }
                b'<' => {
                    self.advance();
                    TokenKind::LAngle
                }
                b'>' => {
                    self.advance();
                    TokenKind::RAngle
                }
                b',' => {
                    self.advance();
                    TokenKind::Comma
                }
                b':' => {
                    self.advance();
                    TokenKind::Colon
                }
                b';' => {
                    self.advance();
                    TokenKind::Semicolon
                }
                b'=' => {
                    self.advance();
                    TokenKind::Equals
                }
                b'?' => {
                    self.advance();
                    TokenKind::Question
                }
                b'.' => {
                    self.advance();
                    TokenKind::Dot
                }
                b'-' => {
                    if self.peek_at(1) == Some(b'>') {
                        self.advance();
                        self.advance();
                        TokenKind::Arrow
                    } else if self.peek_at(1).is_some_and(|c| c.is_ascii_digit()) {
                        self.lex_number(span)?
                    } else {
                        return Err(self.err(span, "unexpected '-'"));
                    }
                }
                b'"' => self.lex_string(span)?,
                c if c.is_ascii_digit() => self.lex_number(span)?,
                c if c.is_ascii_alphabetic() || c == b'_' => self.lex_ident(span)?,
                other => {
                    return Err(self.err(span, format!("unexpected character '{}'", other as char)));
                }
            };
            tokens.push(Token { kind, span });
        }
        tokens.push(Token {
            kind: TokenKind::Eof,
            span: Span::new(self.line, self.column),
        });
        Ok(tokens)
    }

    fn lex_ident(&mut self, span: Span) -> Result<TokenKind, SchemaError> {
        let start = self.pos;
        while let Some(c) = self.peek() {
            if c.is_ascii_alphanumeric() || c == b'_' {
                self.advance();
            } else {
                break;
            }
        }
        let s = std::str::from_utf8(&self.src[start..self.pos])
            .map_err(|_| self.err(span, "invalid UTF-8 identifier"))?;
        Ok(TokenKind::Ident(s.to_string()))
    }

    fn lex_number(&mut self, span: Span) -> Result<TokenKind, SchemaError> {
        let start = self.pos;
        if self.peek() == Some(b'-') {
            self.advance();
        }
        while let Some(c) = self.peek() {
            if c.is_ascii_digit() {
                self.advance();
            } else {
                break;
            }
        }
        let mut is_float = false;
        if self.peek() == Some(b'.') && self.peek_at(1).is_some_and(|c| c.is_ascii_digit()) {
            is_float = true;
            self.advance();
            while let Some(c) = self.peek() {
                if c.is_ascii_digit() {
                    self.advance();
                } else {
                    break;
                }
            }
        }
        if matches!(self.peek(), Some(b'e' | b'E')) {
            is_float = true;
            self.advance();
            if matches!(self.peek(), Some(b'+' | b'-')) {
                self.advance();
            }
            let exp_start = self.pos;
            while let Some(c) = self.peek() {
                if c.is_ascii_digit() {
                    self.advance();
                } else {
                    break;
                }
            }
            if self.pos == exp_start {
                return Err(self.err(span, "expected exponent digits in float literal"));
            }
        }
        let text = std::str::from_utf8(&self.src[start..self.pos])
            .map_err(|_| self.err(span, "invalid UTF-8 in number literal"))?;
        if is_float {
            let val = text
                .parse::<f64>()
                .map_err(|_| self.err(span, format!("invalid float literal '{text}'")))?;
            if !val.is_finite() {
                return Err(self.err(span, format!("non-finite float literal '{text}'")));
            }
            Ok(TokenKind::Float(val))
        } else {
            let val = text
                .parse::<i64>()
                .map_err(|_| self.err(span, format!("invalid integer literal '{text}'")))?;
            Ok(TokenKind::Int(val))
        }
    }

    fn lex_string(&mut self, span: Span) -> Result<TokenKind, SchemaError> {
        self.advance(); // opening '"'
        let mut out = String::new();
        while let Some(c) = self.peek() {
            match c {
                b'"' => {
                    self.advance();
                    return Ok(TokenKind::StringLit(out));
                }
                b'\\' => {
                    self.advance();
                    let esc = self
                        .peek()
                        .ok_or_else(|| self.err(span, "unterminated string escape"))?;
                    self.advance();
                    match esc {
                        b'"' => out.push('"'),
                        b'\\' => out.push('\\'),
                        b'n' => out.push('\n'),
                        b'r' => out.push('\r'),
                        b't' => out.push('\t'),
                        other => {
                            return Err(self.err(
                                span,
                                format!("unsupported escape sequence '\\{}'", other as char),
                            ));
                        }
                    }
                }
                b'\n' => {
                    return Err(self.err(span, "unterminated string literal"));
                }
                _ => {
                    let ch = self.next_utf8_char(span)?;
                    out.push(ch);
                }
            }
        }
        Err(self.err(span, "unterminated string literal"))
    }

    fn next_utf8_char(&mut self, span: Span) -> Result<char, SchemaError> {
        let rest = std::str::from_utf8(&self.src[self.pos..])
            .map_err(|_| self.err(span, "invalid UTF-8 sequence"))?;
        let ch = rest
            .chars()
            .next()
            .ok_or_else(|| self.err(span, "unexpected EOF"))?;
        let len = ch.len_utf8();
        self.pos += len;
        self.column += 1;
        Ok(ch)
    }

    fn peek(&self) -> Option<u8> {
        self.src.get(self.pos).copied()
    }

    fn peek_at(&self, offset: usize) -> Option<u8> {
        self.src.get(self.pos + offset).copied()
    }

    fn advance(&mut self) -> Option<u8> {
        let b = self.peek()?;
        self.pos += 1;
        if b == b'\n' {
            self.line += 1;
            self.column = 1;
        } else {
            self.column += 1;
        }
        Some(b)
    }

    fn err(&self, span: Span, message: impl Into<String>) -> SchemaError {
        SchemaError::Syntax {
            path: self.path.to_path_buf(),
            span,
            message: message.into(),
        }
    }
}
