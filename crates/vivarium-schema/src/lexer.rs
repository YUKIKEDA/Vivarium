//! Byte-oriented tokenizer for `.viv` schema source files.
//!
//! Tracks 1-based line and column coordinates for error reporting, separates `///` doc
//! comments from ordinary `//` and `/* ... */` comments, and rejects non-finite floats and
//! invalid UTF-8 sequences during scanning.

use std::path::Path;

use crate::error::{SchemaError, Span};

/// Lexical token kinds emitted by [`Lexer::tokenize`].
#[derive(Debug, Clone, PartialEq)]
pub enum TokenKind {
    /// Triple-slash doc comment line with leading/trailing whitespace trimmed.
    DocComment(String),
    /// ASCII identifier or keyword (keywords are matched contextually by the parser).
    Ident(String),
    /// Integer literal widened to `i128` so both `i64::MIN` and `u64::MAX` parse losslessly.
    Int(i128),
    /// Finite IEEE 754 floating-point literal.
    Float(f64),
    /// Decoded UTF-8 string literal with escape sequences resolved.
    StringLit(String),
    /// Opening curly brace `{`.
    LBrace,
    /// Closing curly brace `}`.
    RBrace,
    /// Opening parenthesis `(`.
    LParen,
    /// Closing parenthesis `)`.
    RParen,
    /// Opening square bracket `[`.
    LBracket,
    /// Closing square bracket `]`.
    RBracket,
    /// Opening angle bracket `<` for generic type arguments.
    LAngle,
    /// Closing angle bracket `>` for generic type arguments.
    RAngle,
    /// List/field/parameter separator `,`.
    Comma,
    /// Type annotation separator `:`.
    Colon,
    /// Statement terminator `;`.
    Semicolon,
    /// Assignment operator `=` for enum discriminants and field defaults.
    Equals,
    /// Postfix optional type marker `?`.
    Question,
    /// Member qualifier `.` for enum default literals (`Enum.Member`).
    Dot,
    /// Method return type arrow `->`.
    Arrow,
    /// Synthetic end-of-file sentinel appended as the final token.
    Eof,
}

/// Token paired with the 1-based source [`Span`] of its first byte.
#[derive(Debug, Clone, PartialEq)]
pub struct Token {
    /// Syntactic token variant and any decoded payload.
    pub kind: TokenKind,
    /// Starting 1-based line and column in the source file.
    pub span: Span,
}

/// Stateful single-pass lexer over UTF-8 `.viv` schema text.
pub struct Lexer<'a> {
    /// Raw UTF-8 input bytes indexed by `pos`.
    src: &'a [u8],
    /// Current byte offset into `src`.
    pos: usize,
    /// 1-based line number corresponding to `pos`.
    line: usize,
    /// 1-based column number (counted in UTF-8 scalar values inside strings, bytes otherwise).
    column: usize,
    /// File path embedded in any emitted [`SchemaError::Syntax`].
    path: &'a Path,
}

impl<'a> Lexer<'a> {
    /// Constructs a lexer positioned at line 1, column 1 of `input`.
    pub fn new(input: &'a str, path: &'a Path) -> Self {
        Self {
            src: input.as_bytes(),
            pos: 0,
            line: 1,
            column: 1,
            path,
        }
    }

    /// Scans the entire input into a token vector terminated by [`TokenKind::Eof`].
    ///
    /// # Errors
    ///
    /// Returns [`SchemaError::Syntax`] on unexpected characters, unterminated comments or
    /// strings, unsupported escape sequences, invalid UTF-8, or out-of-range/non-finite numbers.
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
                        // Treat exactly three slashes (`///`) as a doc comment; four or more
                        // slashes (`////`) are treated as decorative regular comments so they do
                        // not leak into generated API documentation.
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
                        // Non-nesting C-style block comment; advancing past newlines keeps `line`
                        // and `column` accurate for subsequent tokens.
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
                    // Disambiguate return arrow `->` from negative numeric literals `-123`.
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

    /// Scans an ASCII identifier matching `[A-Za-z_][A-Za-z0-9_]*`.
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

    /// Scans a signed decimal integer or scientific-notation floating-point literal.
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
        // Require a digit after '.' so a trailing dot is left as a separate token.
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
            // JSON IR cannot represent infinity or NaN, so reject overflowed floats early.
            if !val.is_finite() {
                return Err(self.err(span, format!("non-finite float literal '{text}'")));
            }
            Ok(TokenKind::Float(val))
        } else {
            let val = text
                .parse::<i128>()
                .map_err(|_| self.err(span, format!("invalid integer literal '{text}'")))?;
            if val < i128::from(i64::MIN) || val > i128::from(u64::MAX) {
                return Err(self.err(
                    span,
                    format!("integer literal '{text}' outside [i64::MIN, u64::MAX]"),
                ));
            }
            Ok(TokenKind::Int(val))
        }
    }

    /// Scans a single-line double-quoted string literal supporting `\"`, `\\`, `\n`, `\r`, `\t`.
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
                // Raw newlines inside quotes are disallowed to prevent cascading errors on missing '"'.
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

    /// Decodes one UTF-8 scalar value at `pos` and advances `column` by one character.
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

    /// Returns the byte at the current cursor without advancing.
    fn peek(&self) -> Option<u8> {
        self.src.get(self.pos).copied()
    }

    /// Returns the byte `offset` bytes ahead of the current cursor without advancing.
    fn peek_at(&self, offset: usize) -> Option<u8> {
        self.src.get(self.pos + offset).copied()
    }

    /// Consumes and returns the current byte, updating 1-based `line` and `column`.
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

    /// Builds a [`SchemaError::Syntax`] anchored at `span` for the current source file.
    fn err(&self, span: Span, message: impl Into<String>) -> SchemaError {
        SchemaError::Syntax {
            path: self.path.to_path_buf(),
            span,
            message: message.into(),
        }
    }
}
