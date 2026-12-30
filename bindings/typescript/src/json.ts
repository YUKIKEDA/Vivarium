/**
 * Zero-dependency lossless JSON parser/serializer and strict 64-bit integer codecs.
 *
 * Preserves full `i64` and `u64` precision by decoding integer tokens outside
 * JavaScript's safe integer range (`[-2^53+1, 2^53-1]`) as `bigint` and emitting
 * `bigint` values back as raw JSON integer tokens.
 *
 * @packageDocumentation
 */
import { VivariumErrorCodes, VivariumRpcError } from "./types.js";

/** Maximum nesting depth accepted by {@link parseLosslessJson}. */
const MAX_JSON_DEPTH = 256;

/** Minimum signed 64-bit integer value (`-2^63`). */
const I64_MIN = -9223372036854775808n;
/** Maximum signed 64-bit integer value (`2^63 - 1`). */
const I64_MAX = 9223372036854775807n;
/** Maximum unsigned 64-bit integer value (`2^64 - 1`). */
const U64_MAX = 18446744073709551615n;

/** Safe integer bounds represented as `bigint` for exact range comparisons. */
const SAFE_INT_MIN = BigInt(Number.MIN_SAFE_INTEGER);
/** Upper safe integer bound represented as `bigint`. */
const SAFE_INT_MAX = BigInt(Number.MAX_SAFE_INTEGER);

/**
 * Recursive-descent RFC 8259 parser that retains arbitrary-precision integers as `bigint`.
 */
class LosslessJsonParser {
  /** Input JSON text being parsed. */
  private readonly text: string;
  /** Total length of {@link text} in UTF-16 code units. */
  private readonly len: number;
  /** Current read cursor inside {@link text}. */
  private pos = 0;
  /** Current container nesting depth used to enforce {@link MAX_JSON_DEPTH}. */
  private depth = 0;

  /**
   * Initializes a parser positioned at the start of `text`.
   *
   * @param text - UTF-8 decoded JSON input string.
   */
  constructor(text: string) {
    this.text = text;
    this.len = text.length;
  }

  /**
   * Parses a complete JSON document and rejects trailing non-whitespace tokens.
   *
   * @returns Parsed JavaScript value with out-of-safe-range integers as `bigint`.
   */
  parse(): unknown {
    this.skipWhitespace();
    const value = this.parseValue();
    this.skipWhitespace();
    if (this.pos !== this.len) {
      throw new SyntaxError(`Unexpected trailing character at position ${this.pos}`);
    }
    return value;
  }

  /**
   * Advances past RFC 8259 whitespace characters (` `, `\t`, `\r`, `\n`).
   */
  private skipWhitespace(): void {
    while (this.pos < this.len) {
      const ch = this.text.charCodeAt(this.pos);
      if (ch === 0x20 || ch === 0x09 || ch === 0x0a || ch === 0x0d) {
        this.pos += 1;
      } else {
        break;
      }
    }
  }

  /**
   * Dispatches parsing for the next JSON value token.
   *
   * @returns Parsed primitive, array, or object value.
   */
  private parseValue(): unknown {
    if (this.pos >= this.len) {
      throw new SyntaxError("Unexpected end of JSON input");
    }
    const ch = this.text.charCodeAt(this.pos);
    switch (ch) {
      case 0x7b: // '{'
        return this.parseObject();
      case 0x5b: // '['
        return this.parseArray();
      case 0x22: // '"'
        return this.parseString();
      case 0x74: // 't'
        return this.parseLiteral("true", true);
      case 0x66: // 'f'
        return this.parseLiteral("false", false);
      case 0x6e: // 'n'
        return this.parseLiteral("null", null);
      default:
        if (ch === 0x2d || (ch >= 0x30 && ch <= 0x39)) {
          return this.parseNumber();
        }
        throw new SyntaxError(`Unexpected token '${this.text[this.pos]}' at position ${this.pos}`);
    }
  }

  /**
   * Matches an exact keyword literal (`true`, `false`, or `null`).
   *
   * @param expected - Literal text to consume.
   * @param value - JavaScript value returned on match.
   * @returns The literal value.
   */
  private parseLiteral<T>(expected: string, value: T): T {
    if (this.text.startsWith(expected, this.pos)) {
      this.pos += expected.length;
      return value;
    }
    throw new SyntaxError(`Invalid literal at position ${this.pos}`);
  }

  /**
   * Parses a JSON object while enforcing {@link MAX_JSON_DEPTH} and rejecting `__proto__` pollution.
   *
   * @returns Newly constructed plain object record.
   */
  private parseObject(): Record<string, unknown> {
    this.depth += 1;
    if (this.depth > MAX_JSON_DEPTH) {
      throw new SyntaxError(`JSON nesting depth exceeds limit (${MAX_JSON_DEPTH})`);
    }
    this.pos += 1; // '{'
    const out: Record<string, unknown> = {};
    this.skipWhitespace();
    if (this.pos < this.len && this.text.charCodeAt(this.pos) === 0x7d) {
      this.pos += 1;
      this.depth -= 1;
      return out;
    }
    for (;;) {
      this.skipWhitespace();
      if (this.pos >= this.len || this.text.charCodeAt(this.pos) !== 0x22) {
        throw new SyntaxError(`Expected string key in object at position ${this.pos}`);
      }
      const key = this.parseString();
      this.skipWhitespace();
      if (this.pos >= this.len || this.text.charCodeAt(this.pos) !== 0x3a) {
        throw new SyntaxError(`Expected ':' after object key at position ${this.pos}`);
      }
      this.pos += 1;
      this.skipWhitespace();
      const val = this.parseValue();
      // Define own data properties explicitly so keys like "__proto__" never mutate prototype chains.
      Object.defineProperty(out, key, {
        value: val,
        writable: true,
        enumerable: true,
        configurable: true,
      });
      this.skipWhitespace();
      if (this.pos >= this.len) {
        throw new SyntaxError("Unterminated JSON object");
      }
      const sep = this.text.charCodeAt(this.pos);
      if (sep === 0x7d) {
        this.pos += 1;
        this.depth -= 1;
        return out;
      }
      if (sep !== 0x2c) {
        throw new SyntaxError(`Expected ',' or '}' in object at position ${this.pos}`);
      }
      this.pos += 1;
    }
  }

  /**
   * Parses a JSON array while enforcing {@link MAX_JSON_DEPTH}.
   *
   * @returns Parsed array of JSON values.
   */
  private parseArray(): unknown[] {
    this.depth += 1;
    if (this.depth > MAX_JSON_DEPTH) {
      throw new SyntaxError(`JSON nesting depth exceeds limit (${MAX_JSON_DEPTH})`);
    }
    this.pos += 1; // '['
    const out: unknown[] = [];
    this.skipWhitespace();
    if (this.pos < this.len && this.text.charCodeAt(this.pos) === 0x5d) {
      this.pos += 1;
      this.depth -= 1;
      return out;
    }
    for (;;) {
      this.skipWhitespace();
      out.push(this.parseValue());
      this.skipWhitespace();
      if (this.pos >= this.len) {
        throw new SyntaxError("Unterminated JSON array");
      }
      const sep = this.text.charCodeAt(this.pos);
      if (sep === 0x5d) {
        this.pos += 1;
        this.depth -= 1;
        return out;
      }
      if (sep !== 0x2c) {
        throw new SyntaxError(`Expected ',' or ']' in array at position ${this.pos}`);
      }
      this.pos += 1;
    }
  }

  /**
   * Parses a quoted JSON string, rejecting unescaped control chars and invalid UTF-16 surrogates.
   *
   * @returns Unescaped JavaScript string.
   */
  private parseString(): string {
    this.pos += 1; // '"'
    let out = "";
    let chunkStart = this.pos;
    while (this.pos < this.len) {
      const ch = this.text.charCodeAt(this.pos);
      if (ch === 0x22) {
        out += this.text.slice(chunkStart, this.pos);
        this.pos += 1;
        return out;
      }
      if (ch < 0x20) {
        throw new SyntaxError(`Unescaped control character in string at position ${this.pos}`);
      }
      if (ch === 0x5c) {
        out += this.text.slice(chunkStart, this.pos);
        this.pos += 1;
        if (this.pos >= this.len) {
          throw new SyntaxError("Unterminated escape sequence in JSON string");
        }
        const esc = this.text.charCodeAt(this.pos);
        this.pos += 1;
        switch (esc) {
          case 0x22: out += "\""; break;
          case 0x5c: out += "\\"; break;
          case 0x2f: out += "/"; break;
          case 0x62: out += "\b"; break;
          case 0x66: out += "\f"; break;
          case 0x6e: out += "\n"; break;
          case 0x72: out += "\r"; break;
          case 0x74: out += "\t"; break;
          case 0x75: out += this.parseUnicodeEscape(); break;
          default:
            throw new SyntaxError(`Invalid escape character at position ${this.pos - 1}`);
        }
        chunkStart = this.pos;
        continue;
      }
      this.pos += 1;
    }
    throw new SyntaxError("Unterminated JSON string");
  }

  /**
   * Parses a `\uXXXX` escape sequence and validates UTF-16 surrogate pair pairing.
   *
   * @returns Decoded single BMP character or validated surrogate pair string.
   */
  private parseUnicodeEscape(): string {
    const high = this.readHex4();
    if (high >= 0xd800 && high <= 0xdbff) {
      // High surrogate must immediately be followed by a valid low surrogate escape.
      if (this.pos + 2 > this.len || this.text.charCodeAt(this.pos) !== 0x5c || this.text.charCodeAt(this.pos + 1) !== 0x75) {
        throw new SyntaxError(`Unpaired high surrogate at position ${this.pos}`);
      }
      this.pos += 2;
      const low = this.readHex4();
      if (low < 0xdc00 || low > 0xdfff) {
        throw new SyntaxError(`Invalid low surrogate at position ${this.pos - 4}`);
      }
      return String.fromCharCode(high, low);
    }
    if (high >= 0xdc00 && high <= 0xdfff) {
      throw new SyntaxError(`Unpaired low surrogate at position ${this.pos - 4}`);
    }
    return String.fromCharCode(high);
  }

  /**
   * Reads four hexadecimal digits and converts them to a 16-bit code unit.
   *
   * @returns Numeric value in `0x0000..0xffff`.
   */
  private readHex4(): number {
    if (this.pos + 4 > this.len) {
      throw new SyntaxError("Incomplete unicode escape sequence");
    }
    let val = 0;
    for (let i = 0; i < 4; i += 1) {
      const ch = this.text.charCodeAt(this.pos + i);
      let digit: number;
      if (ch >= 0x30 && ch <= 0x39) digit = ch - 0x30;
      else if (ch >= 0x41 && ch <= 0x46) digit = ch - 0x41 + 10;
      else if (ch >= 0x61 && ch <= 0x66) digit = ch - 0x61 + 10;
      else throw new SyntaxError(`Invalid hex digit at position ${this.pos + i}`);
      val = (val << 4) | digit;
    }
    this.pos += 4;
    return val;
  }

  /**
   * Parses an RFC 8259 number token, returning `bigint` for integers outside safe IEEE 754 range.
   *
   * @returns Exact `number` or `bigint` value.
   */
  private parseNumber(): number | bigint {
    const start = this.pos;
    if (this.text.charCodeAt(this.pos) === 0x2d) {
      this.pos += 1;
    }
    if (this.pos >= this.len) {
      throw new SyntaxError(`Invalid number at position ${start}`);
    }
    const first = this.text.charCodeAt(this.pos);
    if (first === 0x30) {
      this.pos += 1;
      if (this.pos < this.len) {
        const next = this.text.charCodeAt(this.pos);
        if (next >= 0x30 && next <= 0x39) {
          throw new SyntaxError(`Leading zero in JSON number at position ${start}`);
        }
      }
    } else if (first >= 0x31 && first <= 0x39) {
      while (this.pos < this.len) {
        const ch = this.text.charCodeAt(this.pos);
        if (ch >= 0x30 && ch <= 0x39) this.pos += 1;
        else break;
      }
    } else {
      throw new SyntaxError(`Invalid number at position ${start}`);
    }

    let isFloat = false;
    if (this.pos < this.len && this.text.charCodeAt(this.pos) === 0x2e) {
      isFloat = true;
      this.pos += 1;
      const fracStart = this.pos;
      while (this.pos < this.len) {
        const ch = this.text.charCodeAt(this.pos);
        if (ch >= 0x30 && ch <= 0x39) this.pos += 1;
        else break;
      }
      if (this.pos === fracStart) {
        throw new SyntaxError(`Missing fractional digits at position ${this.pos}`);
      }
    }

    if (this.pos < this.len) {
      const exp = this.text.charCodeAt(this.pos);
      if (exp === 0x65 || exp === 0x45) {
        isFloat = true;
        this.pos += 1;
        if (this.pos < this.len) {
          const sign = this.text.charCodeAt(this.pos);
          if (sign === 0x2b || sign === 0x2d) this.pos += 1;
        }
        const expStart = this.pos;
        while (this.pos < this.len) {
          const ch = this.text.charCodeAt(this.pos);
          if (ch >= 0x30 && ch <= 0x39) this.pos += 1;
          else break;
        }
        if (this.pos === expStart) {
          throw new SyntaxError(`Missing exponent digits at position ${this.pos}`);
        }
      }
    }

    const raw = this.text.slice(start, this.pos);
    if (!isFloat) {
      const big = BigInt(raw);
      if (big >= SAFE_INT_MIN && big <= SAFE_INT_MAX) {
        return Number(big);
      }
      return big;
    }
    const num = Number(raw);
    if (!Number.isFinite(num)) {
      throw new SyntaxError(`Non-finite JSON number '${raw}' at position ${start}`);
    }
    return num;
  }
}

/**
 * Parses a JSON string using RFC 8259 rules while preserving integers outside safe JS range as `bigint`.
 *
 * @param text - Raw JSON text.
 * @returns Parsed JavaScript value.
 */
export function parseLosslessJson(text: string): unknown {
  return new LosslessJsonParser(text).parse();
}

/**
 * Serializes a JavaScript value into RFC 8259 JSON, emitting `bigint` values as raw integer tokens.
 *
 * Non-finite numbers (`NaN`, `Infinity`, `-Infinity`) become `"null"`, `.toJSON()` hooks are
 * honored, and circular object references throw a `TypeError`.
 *
 * @param value - Value to serialize.
 * @returns JSON string representation.
 */
export function stringifyLosslessJson(value: unknown): string {
  const seen = new Set<object>();
  const out = serializeValue(value, "", seen);
  return out === undefined ? "null" : out;
}

/**
 * Recursively serializes a single property or array element into JSON text.
 *
 * @param rawValue - Value before `.toJSON()` conversion.
 * @param key - Enclosing property name or array index string passed to `.toJSON()`.
 * @param seen - Active ancestor object set used for cycle detection.
 * @returns Serialized JSON snippet, or `undefined` when omitted from objects.
 */
function serializeValue(rawValue: unknown, key: string, seen: Set<object>): string | undefined {
  let value = rawValue;
  if (value !== null && typeof value === "object" && typeof (value as { toJSON?: unknown }).toJSON === "function") {
    value = (value as { toJSON: (k: string) => unknown }).toJSON(key);
  }
  if (value === null) return "null";
  switch (typeof value) {
    case "boolean":
      return value ? "true" : "false";
    case "number":
      return Number.isFinite(value) ? JSON.stringify(value) : "null";
    case "bigint":
      return value.toString();
    case "string":
      return JSON.stringify(value);
    case "undefined":
    case "function":
    case "symbol":
      return undefined;
    case "object": {
      const obj = value as object;
      if (seen.has(obj)) {
        throw new TypeError("Converting circular structure to JSON");
      }
      seen.add(obj);
      try {
        if (Array.isArray(obj)) {
          const items: string[] = [];
          for (let i = 0; i < obj.length; i += 1) {
            const elem = serializeValue(obj[i], String(i), seen);
            items.push(elem === undefined ? "null" : elem);
          }
          return `[${items.join(",")}]`;
        }
        const props: string[] = [];
        const rec = obj as Record<string, unknown>;
        for (const k of Object.keys(rec)) {
          const encoded = serializeValue(rec[k], k, seen);
          if (encoded !== undefined) {
            props.push(`${JSON.stringify(k)}:${encoded}`);
          }
        }
        return `{${props.join(",")}}`;
      } finally {
        seen.delete(obj);
      }
    }
  }
}

/**
 * Validates and converts a decoded JSON value into a signed 64-bit `bigint` (`i64`).
 *
 * @param value - Value produced by {@link parseLosslessJson}.
 * @param fieldName - Optional field or parameter name for diagnostic error messages.
 * @returns Exact `bigint` in `[I64_MIN, I64_MAX]`.
 */
export function decodeI64(value: unknown, fieldName?: string): bigint {
  const label = fieldName ? ` '${fieldName}'` : "";
  let big: bigint;
  if (typeof value === "bigint") {
    big = value;
  } else if (typeof value === "number" && Number.isInteger(value) && Number.isSafeInteger(value)) {
    big = BigInt(value);
  } else {
    throw new VivariumRpcError(
      VivariumErrorCodes.InvalidParams,
      `expected exact i64 integer${label}`,
    );
  }
  if (big < I64_MIN || big > I64_MAX) {
    throw new VivariumRpcError(
      VivariumErrorCodes.InvalidParams,
      `i64 value out of range${label}: ${big.toString()}`,
    );
  }
  return big;
}

/**
 * Validates and converts a decoded JSON value into an unsigned 64-bit `bigint` (`u64`).
 *
 * @param value - Value produced by {@link parseLosslessJson}.
 * @param fieldName - Optional field or parameter name for diagnostic error messages.
 * @returns Exact `bigint` in `[0, U64_MAX]`.
 */
export function decodeU64(value: unknown, fieldName?: string): bigint {
  const label = fieldName ? ` '${fieldName}'` : "";
  let big: bigint;
  if (typeof value === "bigint") {
    big = value;
  } else if (typeof value === "number" && Number.isInteger(value) && Number.isSafeInteger(value)) {
    big = BigInt(value);
  } else {
    throw new VivariumRpcError(
      VivariumErrorCodes.InvalidParams,
      `expected exact u64 integer${label}`,
    );
  }
  if (big < 0n || big > U64_MAX) {
    throw new VivariumRpcError(
      VivariumErrorCodes.InvalidParams,
      `u64 value out of range${label}: ${big.toString()}`,
    );
  }
  return big;
}
