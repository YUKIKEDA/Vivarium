/**
 * Native TypeScript contract builder, runtime schema validators, Base64 codecs,
 * and `SchemaIr` / Python guest SDK exporter.
 *
 * @packageDocumentation
 */
import { loadVivariumFfi, throwIfStatusError } from "./ffi.js";
import { VivariumHost, decodeUtf8Json, encodeUtf8Json, type VivariumRequestContext } from "./host.js";
import { decodeI64, decodeU64, stringifyLosslessJson } from "./json.js";
import {
  VivariumErrorCodes,
  VivariumRpcError,
  type BlobRef,
  type TensorRef,
  type VivariumHostOptions,
  type VivariumTransactionHandler,
} from "./types.js";

/**
 * Normalized `SchemaIr` JSON fragment describing a type reference.
 */
type IrType = Record<string, unknown>;

/**
 * Normalized `SchemaIr` JSON fragment describing a default literal value.
 */
type IrDefault = Record<string, unknown>;

/**
 * Internal deduplicating registry collecting enum, struct, and union IR entries.
 */
class SchemaRegistry {
  /** Registered enum IR descriptors in insertion order. */
  readonly enums: Record<string, unknown>[] = [];
  /** Registered struct IR descriptors in insertion order. */
  readonly structs: Record<string, unknown>[] = [];
  /** Registered union IR descriptors in insertion order. */
  readonly unions: Record<string, unknown>[] = [];
  /** Maps claimed IR names to schema object identities to detect cross-type collisions. */
  private readonly claimed = new Map<string, object>();

  /**
   * Reserves `name` for `owner`, throwing when a distinct schema or built-in collides.
   *
   * @param name - Wire IR type identifier.
   * @param owner - Schema object identity claiming the name.
   * @returns `true` on initial registration, or `false` if already claimed by `owner`.
   */
  claim(name: string, owner: object): boolean {
    if (BUILTIN_NAMES.has(name)) {
      throw new Error(`IR type name '${name}' collides with a Vivarium built-in type.`);
    }
    const prev = this.claimed.get(name);
    if (prev !== undefined) {
      if (prev !== owner) {
        throw new Error(`Duplicate Vivarium IR type name '${name}' claimed by distinct schemas.`);
      }
      return false;
    }
    this.claimed.set(name, owner);
    return true;
  }
}

/**
 * Built-in type names reserved by `SchemaIr` and Python SDK generation.
 */
const BUILTIN_NAMES = new Set<string>([
  "bool",
  "i32",
  "i64",
  "u32",
  "u64",
  "f32",
  "f64",
  "string",
  "bytes",
  "JsonValue",
  "BlobRef",
  "TensorRef",
  "List",
  "Map",
  "Option",
]);

/**
 * Runtime schema descriptor carrying both static TypeScript type `T` and wire codec logic.
 */
export interface VivariumSchema<T> {
  /** Marker field enabling static type extraction via {@link Infer}. */
  readonly _type?: T;
  /** Optional declared IR name for enums, structs, and unions. */
  readonly irName?: string;
  /** Indicates whether this schema represents an optional (`T | null`) value. */
  readonly isOptional?: boolean;
  /** Indicates whether this schema represents a list (`T[]`) value. */
  readonly isList?: boolean;
  /** Indicates whether this schema carries an explicit wire default value. */
  readonly hasDefault: boolean;
  /** Default TypeScript value returned when omitted on the wire. */
  readonly defaultValue?: T;
  /** Normalized `DefaultValueIr` object emitted when {@link hasDefault} is `true`. */
  readonly defaultIr?: IrDefault;
  /** Registers referenced named DTO schemas in `reg`. */
  readonly register: (reg: SchemaRegistry) => void;
  /** Returns the normalized `TypeRefIr` JSON descriptor. */
  readonly typeIr: () => IrType;
  /** Validates and decodes a lossless JSON wire value into `T`. */
  readonly decode: (raw: unknown, path: string) => T;
  /** Encodes a typed `T` value into a JSON-serializable wire object. */
  readonly encode: (value: T) => unknown;
  /** Returns a copy of this schema carrying an explicit wire default value. */
  default(value: T): VivariumSchema<T>;
}

/**
 * Extracts the inferred TypeScript value type from a {@link VivariumSchema}.
 */
export type Infer<S> = S extends VivariumSchema<infer T> ? T : never;

/**
 * Record mapping wire field or parameter names to {@link VivariumSchema} definitions.
 * Uses `any` as the constraint type because `VivariumSchema<T>` is invariant across
 * `decode` (covariant) and `encode` (contravariant); callers still receive exact {@link InferFields} types.
 */
export type SchemaFieldMap = Record<string, VivariumSchema<any>>;

/**
 * Extracts the inferred TypeScript object shape for a {@link SchemaFieldMap}.
 */
export type InferFields<F extends SchemaFieldMap> = {
  [K in keyof F]: Infer<F[K]>;
};

/**
 * Converts a plain `Uint8Array` into a standard padded Base64 string.
 *
 * @param bytes - Raw input byte array.
 * @returns RFC 4648 Base64 string representation.
 */
function bytesToBase64(bytes: Uint8Array): string {
  return Buffer.from(bytes).toString("base64");
}

/**
 * Strictly validates and decodes a standard padded Base64 string into bytes.
 *
 * @param raw - Candidate Base64 JSON value.
 * @param label - Field or parameter path used in error diagnostics.
 * @returns Decoded `Uint8Array`.
 */
function base64ToBytes(raw: unknown, label: string): Uint8Array {
  if (typeof raw !== "string") {
    throw new VivariumRpcError(VivariumErrorCodes.InvalidParams, `${label}: expected Base64 string`);
  }
  if (raw.length === 0) return new Uint8Array(0);
  if (raw.length % 4 !== 0 || !/^[A-Za-z0-9+/]*={0,2}$/.test(raw)) {
    throw new VivariumRpcError(VivariumErrorCodes.InvalidParams, `${label}: invalid Base64 string`);
  }
  return new Uint8Array(Buffer.from(raw, "base64"));
}

/**
 * Validates and splits a wire RPC or event name into `[namespace, localName]`.
 *
 * @param wireName - Candidate wire identifier (`"ns.name"` or `"name"`).
 * @returns Tuple containing the optional namespace segment and local name.
 */
function splitWireName(wireName: string): [string, string] {
  if (!wireName || wireName.startsWith("rpc.") || wireName.startsWith("$/")) {
    throw new Error(`Invalid or reserved wire name '${wireName}'.`);
  }
  const parts = wireName.split(".");
  if (parts.length === 1) return ["", parts[0]];
  if (parts.length === 2 && parts[0].length > 0 && parts[1].length > 0) return [parts[0], parts[1]];
  throw new Error(`Wire name '${wireName}' must be 'name' or 'namespace.name'.`);
}

/**
 * Converts a `snake_case` package name into `PascalCase` for session discovery folders.
 *
 * @param name - Raw package name.
 * @returns `PascalCase` directory identifier.
 */
function toPascalCase(name: string): string {
  return name
    .split(/[_\-.]+/)
    .filter((s) => s.length > 0)
    .map((s) => s[0].toUpperCase() + s.slice(1))
    .join("");
}

/**
 * Constructs a reusable {@link VivariumSchema} instance with `.default(...)` support.
 *
 * @param spec - Core schema metadata and wire codec callbacks.
 * @returns Schema descriptor supporting immutable default derivation.
 */
function makeSchema<T>(spec: {
  irName?: string;
  isOptional?: boolean;
  isList?: boolean;
  hasDefault?: boolean;
  defaultValue?: T;
  defaultIr?: IrDefault;
  register: (reg: SchemaRegistry) => void;
  typeIr: () => IrType;
  decode: (raw: unknown, path: string) => T;
  encode: (value: T) => unknown;
  toDefaultIr: (value: T) => IrDefault;
}): VivariumSchema<T> {
  return {
    irName: spec.irName,
    isOptional: spec.isOptional,
    isList: spec.isList,
    hasDefault: spec.hasDefault ?? false,
    defaultValue: spec.defaultValue,
    defaultIr: spec.defaultIr,
    register: spec.register,
    typeIr: spec.typeIr,
    decode: spec.decode,
    encode: spec.encode,
    default(value: T): VivariumSchema<T> {
      return makeSchema<T>({
        ...spec,
        hasDefault: true,
        defaultValue: value,
        defaultIr: spec.toDefaultIr(value),
      });
    },
  };
}

/**
 * Throws an `InvalidParams` error when a decoded value fails a runtime type guard.
 *
 * @param label - Field or parameter path included in the error message.
 * @param expected - Human-readable description of the expected JSON shape.
 * @returns Never returns.
 */
function invalidParam(label: string, expected: string): never {
  throw new VivariumRpcError(VivariumErrorCodes.InvalidParams, `${label}: expected ${expected}`);
}

/**
 * Decodes an exact signed 32-bit integer from a lossless JSON number or `bigint`.
 *
 * @param raw - Parsed JSON value.
 * @param label - Field or parameter path.
 * @returns Validated `i32` number.
 */
function decodeI32(raw: unknown, label: string): number {
  const big = decodeI64(raw, label);
  if (big < -2147483648n || big > 2147483647n) {
    invalidParam(label, "i32 integer in range [-2147483648, 2147483647]");
  }
  return Number(big);
}

/**
 * Decodes an exact unsigned 32-bit integer from a lossless JSON number or `bigint`.
 *
 * @param raw - Parsed JSON value.
 * @param label - Field or parameter path.
 * @returns Validated `u32` number.
 */
function decodeU32(raw: unknown, label: string): number {
  const big = decodeU64(raw, label);
  if (big > 4294967295n) {
    invalidParam(label, "u32 integer in range [0, 4294967295]");
  }
  return Number(big);
}

/**
 * Decodes a finite IEEE-754 floating-point number from JSON.
 *
 * @param raw - Parsed JSON value.
 * @param label - Field or parameter path.
 * @returns Finite JavaScript number.
 */
function decodeFloat(raw: unknown, label: string): number {
  if (typeof raw !== "number" || !Number.isFinite(raw)) {
    invalidParam(label, "finite JSON number");
  }
  return raw;
}

/**
 * Clones a typed default value when returning mutable lists or buffers.
 *
 * @param value - Stored default value.
 * @returns Fresh copy for arrays; original value otherwise.
 */
function cloneDefault<T>(value: T): T {
  if (Array.isArray(value)) {
    return [...value] as unknown as T;
  }
  return value;
}

/**
 * Decodes a map of named fields from a JSON object while applying field defaults.
 *
 * @param obj - Source decoded JSON object.
 * @param fields - Field schema map defining wire names and codecs.
 * @param label - Parent struct/union path used in diagnostics.
 * @returns Typed object matching `fields`.
 */
/**
 * Decodes a map of named fields into a typed object while applying defaults and rejecting
 * missing required fields.
 *
 * @param raw - Candidate JSON object containing field or parameter values.
 * @param fields - Field schema map defining types and optional defaults.
 * @param label - Path prefix included in `-32602` error messages.
 * @param allowNullForDefault - When `true` (top-level RPC params), maps explicit `null` on defaulted non-optional fields to their default.
 * @returns Validated typed object matching `fields`.
 */
function decodeFieldMap<F extends SchemaFieldMap>(
  raw: Record<string, unknown>,
  fields: F,
  label: string,
  allowNullForDefault = false,
): InferFields<F> {
  const obj = raw;
  const out: Record<string, unknown> = {};
  for (const key of Object.keys(fields)) {
    const schema = fields[key];
    const hasKey = Object.prototype.hasOwnProperty.call(obj, key);
    if (!hasKey) {
      if (schema.hasDefault) {
        out[key] = cloneDefault(schema.defaultValue);
      } else if (schema.isOptional) {
        out[key] = null;
      } else {
        throw new VivariumRpcError(
          VivariumErrorCodes.InvalidParams,
          `${label}: missing required field '${key}'`,
        );
      }
      continue;
    }
    const raw = obj[key];
    // Only top-level RPC params map explicit null on defaulted non-optional fields to default.
    if (
      allowNullForDefault &&
      raw === null &&
      schema.hasDefault &&
      !schema.isOptional &&
      schema.typeIr().kind !== "json_value"
    ) {
      out[key] = cloneDefault(schema.defaultValue);
      continue;
    }
    out[key] = schema.decode(raw, `${label}.${key}`);
  }
  return out as InferFields<F>;
}

/**
 * Encodes a map of named fields into a wire JSON object.
 *
 * @param value - Typed object matching `fields`.
 * @param fields - Field schema map defining wire encoders.
 * @returns Plain JSON object ready for `stringifyLosslessJson`.
 */
function encodeFieldMap<F extends SchemaFieldMap>(
  value: Record<string, unknown>,
  fields: F,
): Record<string, unknown> {
  const out: Record<string, unknown> = {};
  for (const key of Object.keys(fields)) {
    out[key] = fields[key].encode(value[key]);
  }
  return out;
}

/**
 * Converts a field schema map into normalized `FieldIr` entries while registering nested DTOs.
 *
 * @param fields - Field schema map.
 * @param reg - Active schema registry.
 * @param forbidKind - Rejects a field named `"kind"` inside tagged union variants.
 * @returns Ordered array of `FieldIr` JSON descriptors.
 */
function fieldsToIr(
  fields: SchemaFieldMap,
  reg: SchemaRegistry,
  forbidKind: boolean,
): Record<string, unknown>[] {
  const out: Record<string, unknown>[] = [];
  for (const key of Object.keys(fields)) {
    if (forbidKind && key === "kind") {
      throw new Error("Union variant field cannot be named 'kind'.");
    }
    const schema = fields[key];
    schema.register(reg);
    const entry: Record<string, unknown> = {
      name: key,
      type: schema.typeIr(),
    };
    if (schema.hasDefault && schema.defaultIr !== undefined) {
      entry.default = schema.defaultIr;
    }
    out.push(entry);
  }
  return out;
}

/**
 * Builds a `DefaultValueIr` entry for an integer default, switching to `"uint"` past `INT64_MAX`.
 *
 * @param value - Exact `bigint` default value.
 * @returns Normalized `DefaultValueIr` JSON object.
 */
function intDefaultIr(value: bigint): IrDefault {
  if (value > 9223372036854775807n) {
    return { kind: "uint", value };
  }
  return { kind: "int", value: value <= BigInt(Number.MAX_SAFE_INTEGER) && value >= BigInt(Number.MIN_SAFE_INTEGER) ? Number(value) : value };
}

/**
 * Validates that `raw` is a safe 53-bit JavaScript integer (rejecting floats and oversized `bigint`).
 *
 * @param raw - Decoded lossless JSON value.
 * @param label - Field path used in `-32602` error diagnostics.
 * @returns Validated safe integer number.
 */
function decodeSafeInt(raw: unknown, label: string): number {
  if (typeof raw !== "number" || !Number.isSafeInteger(raw)) {
    invalidParam(label, "safe integer");
  }
  return raw;
}

/**
 * Validates and decodes a shared-memory {@link BlobRef} descriptor from lossless JSON.
 *
 * @param raw - Candidate JSON value representing a `BlobRef`.
 * @param path - Field path used in `-32602` error diagnostics.
 * @returns Validated `BlobRef` object.
 */
function decodeBlobRef(raw: unknown, path: string): BlobRef {
  if (raw === null || typeof raw !== "object" || Array.isArray(raw)) {
    invalidParam(path, "BlobRef object");
  }
  const obj = raw as Record<string, unknown>;
  if (typeof obj.leaseId !== "string") invalidParam(`${path}.leaseId`, "string");
  if (typeof obj.mapKind !== "string") invalidParam(`${path}.mapKind`, "string");
  if (typeof obj.mapPath !== "string") invalidParam(`${path}.mapPath`, "string");
  const offsetBytes = decodeSafeInt(obj.offsetBytes, `${path}.offsetBytes`);
  const byteLength = decodeSafeInt(obj.byteLength, `${path}.byteLength`);
  if (offsetBytes < 0) invalidParam(`${path}.offsetBytes`, "non-negative safe integer");
  if (byteLength < 0) invalidParam(`${path}.byteLength`, "non-negative safe integer");
  if (typeof obj.readOnly !== "boolean") invalidParam(`${path}.readOnly`, "boolean");
  const out: BlobRef = {
    leaseId: obj.leaseId,
    mapKind: obj.mapKind,
    mapPath: obj.mapPath,
    offsetBytes,
    byteLength,
    readOnly: obj.readOnly,
  };
  if (Object.prototype.hasOwnProperty.call(obj, "sessionOwned") && obj.sessionOwned !== undefined) {
    if (typeof obj.sessionOwned !== "boolean") invalidParam(`${path}.sessionOwned`, "boolean");
    out.sessionOwned = obj.sessionOwned;
  }
  return out;
}

/**
 * Validates and decodes a shared-memory {@link TensorRef} descriptor from lossless JSON.
 *
 * @param raw - Candidate JSON value representing a `TensorRef`.
 * @param path - Field path used in `-32602` error diagnostics.
 * @returns Validated `TensorRef` object.
 */
function decodeTensorRef(raw: unknown, path: string): TensorRef {
  if (raw === null || typeof raw !== "object" || Array.isArray(raw)) {
    invalidParam(path, "TensorRef object");
  }
  const obj = raw as Record<string, unknown>;
  const blob = decodeBlobRef(obj.blob, `${path}.blob`);
  if (typeof obj.dtype !== "string") invalidParam(`${path}.dtype`, "string");
  if (!Array.isArray(obj.shape)) invalidParam(`${path}.shape`, "array of safe integers");
  if (!Array.isArray(obj.byteStrides)) invalidParam(`${path}.byteStrides`, "array of safe integers");
  const shape = obj.shape.map((v, i) => decodeSafeInt(v, `${path}.shape[${i}]`));
  const byteStrides = obj.byteStrides.map((v, i) => decodeSafeInt(v, `${path}.byteStrides[${i}]`));
  return {
    blob,
    dtype: obj.dtype,
    shape,
    byteStrides,
  };
}

/**
 * Fluent schema builder namespace defining native TypeScript Vivarium contracts.
 */
export const v = {
  /**
   * Defines a boolean schema (`bool`).
   *
   * @returns Boolean schema descriptor.
   */
  bool: (): VivariumSchema<boolean> =>
    makeSchema<boolean>({
      register: () => {},
      typeIr: () => ({ kind: "bool" }),
      decode: (raw, path) => (typeof raw === "boolean" ? raw : invalidParam(path, "boolean")),
      encode: (val) => val,
      toDefaultIr: (val) => ({ kind: "bool", value: val }),
    }),

  /**
   * Defines a signed 32-bit integer schema (`i32`).
   *
   * @returns Signed 32-bit integer schema descriptor.
   */
  i32: (): VivariumSchema<number> =>
    makeSchema<number>({
      register: () => {},
      typeIr: () => ({ kind: "i32" }),
      decode: decodeI32,
      encode: (val) => val,
      toDefaultIr: (val) => ({ kind: "int", value: val }),
    }),

  /**
   * Defines an exact signed 64-bit integer schema (`i64` mapped to `bigint`).
   *
   * @returns Signed 64-bit integer schema descriptor.
   */
  i64: (): VivariumSchema<bigint> =>
    makeSchema<bigint>({
      register: () => {},
      typeIr: () => ({ kind: "i64" }),
      decode: (raw, path) => decodeI64(raw, path),
      encode: (val) => val,
      toDefaultIr: (val) => intDefaultIr(val),
    }),

  /**
   * Defines an unsigned 32-bit integer schema (`u32`).
   *
   * @returns Unsigned 32-bit integer schema descriptor.
   */
  u32: (): VivariumSchema<number> =>
    makeSchema<number>({
      register: () => {},
      typeIr: () => ({ kind: "u32" }),
      decode: decodeU32,
      encode: (val) => val,
      toDefaultIr: (val) => ({ kind: "int", value: val }),
    }),

  /**
   * Defines an exact unsigned 64-bit integer schema (`u64` mapped to `bigint`).
   *
   * @returns Unsigned 64-bit integer schema descriptor.
   */
  u64: (): VivariumSchema<bigint> =>
    makeSchema<bigint>({
      register: () => {},
      typeIr: () => ({ kind: "u64" }),
      decode: (raw, path) => decodeU64(raw, path),
      encode: (val) => val,
      toDefaultIr: (val) => intDefaultIr(val),
    }),

  /**
   * Defines a 32-bit floating-point schema (`f32`).
   *
   * @returns 32-bit float schema descriptor.
   */
  f32: (): VivariumSchema<number> =>
    makeSchema<number>({
      register: () => {},
      typeIr: () => ({ kind: "f32" }),
      decode: decodeFloat,
      encode: (val) => val,
      toDefaultIr: (val) => {
        if (!Number.isFinite(val)) throw new Error("Floating-point default value must be finite.");
        return { kind: "float", value: val };
      },
    }),

  /**
   * Defines a 64-bit floating-point schema (`f64`).
   *
   * @returns 64-bit float schema descriptor.
   */
  f64: (): VivariumSchema<number> =>
    makeSchema<number>({
      register: () => {},
      typeIr: () => ({ kind: "f64" }),
      decode: decodeFloat,
      encode: (val) => val,
      toDefaultIr: (val) => {
        if (!Number.isFinite(val)) throw new Error("Floating-point default value must be finite.");
        return { kind: "float", value: val };
      },
    }),

  /**
   * Defines a UTF-8 string schema (`string`).
   *
   * @returns String schema descriptor.
   */
  string: (): VivariumSchema<string> =>
    makeSchema<string>({
      register: () => {},
      typeIr: () => ({ kind: "string" }),
      decode: (raw, path) => (typeof raw === "string" ? raw : invalidParam(path, "string")),
      encode: (val) => val,
      toDefaultIr: (val) => ({ kind: "string", value: val }),
    }),

  /**
   * Defines a raw binary buffer schema (`bytes`, Base64 on the JSON wire).
   *
   * @returns `Uint8Array` schema descriptor.
   */
  bytes: (): VivariumSchema<Uint8Array> =>
    makeSchema<Uint8Array>({
      register: () => {},
      typeIr: () => ({ kind: "bytes" }),
      decode: base64ToBytes,
      encode: bytesToBase64,
      toDefaultIr: () => {
        throw new Error("SchemaIr does not support default values for bytes.");
      },
    }),

  /**
   * Defines an arbitrary JSON value schema (`JsonValue`).
   *
   * @returns Arbitrary JSON schema descriptor.
   */
  jsonValue: (): VivariumSchema<unknown> =>
    makeSchema<unknown>({
      register: () => {},
      typeIr: () => ({ kind: "json_value" }),
      decode: (raw) => raw,
      encode: (val) => val,
      toDefaultIr: () => {
        throw new Error("SchemaIr does not support default values for JsonValue.");
      },
    }),

  /**
   * Defines a shared-memory blob descriptor schema (`BlobRef`).
   *
   * @returns `BlobRef` schema descriptor.
   */
  blobRef: (): VivariumSchema<BlobRef> =>
    makeSchema<BlobRef>({
      register: () => {},
      typeIr: () => ({ kind: "blob_ref" }),
      decode: (raw, path) => decodeBlobRef(raw, path),
      encode: (val) => val,
      toDefaultIr: () => {
        throw new Error("SchemaIr does not support default values for BlobRef.");
      },
    }),

  /**
   * Defines a shared-memory tensor descriptor schema (`TensorRef`).
   *
   * @returns `TensorRef` schema descriptor.
   */
  tensorRef: (): VivariumSchema<TensorRef> =>
    makeSchema<TensorRef>({
      register: () => {},
      typeIr: () => ({ kind: "tensor_ref" }),
      decode: (raw, path) => decodeTensorRef(raw, path),
      encode: (val) => val,
      toDefaultIr: () => {
        throw new Error("SchemaIr does not support default values for TensorRef.");
      },
    }),

  /**
   * Defines a homogeneous array schema (`List<T>`).
   *
   * @param element - Element schema descriptor.
   * @returns List schema descriptor.
   */
  list: <T>(element: VivariumSchema<T>): VivariumSchema<T[]> =>
    makeSchema<T[]>({
      isList: true,
      register: (reg) => element.register(reg),
      typeIr: () => ({ kind: "list", element: element.typeIr() }),
      decode: (raw, path) => {
        if (!Array.isArray(raw)) invalidParam(path, "JSON array");
        return raw.map((item, idx) => element.decode(item, `${path}[${idx}]`));
      },
      encode: (val) => val.map((item) => element.encode(item)),
      toDefaultIr: (val) => {
        if (val.length !== 0) {
          throw new Error("SchemaIr only supports empty list defaults.");
        }
        return { kind: "empty_list" };
      },
    }),

  /**
   * Defines a string-keyed dictionary schema (`Map<string, V>`).
   *
   * @param value - Map value schema descriptor.
   * @returns Map schema descriptor.
   */
  map: <V>(value: VivariumSchema<V>): VivariumSchema<Record<string, V>> =>
    makeSchema<Record<string, V>>({
      register: (reg) => value.register(reg),
      typeIr: () => ({ kind: "map", value: value.typeIr() }),
      decode: (raw, path) => {
        if (raw === null || typeof raw !== "object" || Array.isArray(raw)) {
          invalidParam(path, "JSON object");
        }
        const out: Record<string, V> = {};
        const rec = raw as Record<string, unknown>;
        for (const k of Object.keys(rec)) {
          out[k] = value.decode(rec[k], `${path}.${k}`);
        }
        return out;
      },
      encode: (val) => {
        const out: Record<string, unknown> = {};
        for (const k of Object.keys(val)) {
          out[k] = value.encode(val[k]);
        }
        return out;
      },
      toDefaultIr: () => {
        throw new Error("SchemaIr does not support default values for Map.");
      },
    }),

  /**
   * Defines a nullable optional schema (`Option<T>` mapped to `T | null`).
   *
   * @param inner - Inner non-optional schema descriptor.
   * @returns Optional schema descriptor.
   */
  optional: <T>(inner: VivariumSchema<T>): VivariumSchema<T | null> => {
    if (inner.isOptional) {
      throw new Error("Nested Option<Option<T>> is not allowed in Vivarium SchemaIr.");
    }
    return makeSchema<T | null>({
      isOptional: true,
      register: (reg) => inner.register(reg),
      typeIr: () => ({ kind: "option", inner: inner.typeIr() }),
      decode: (raw, path) => (raw === null ? null : inner.decode(raw, path)),
      encode: (val) => (val === null ? null : inner.encode(val)),
      toDefaultIr: (val) => {
        if (val === null) return { kind: "none" };
        // Delegate non-null optional defaults (for example Option<i32> = 42) to inner schema.
        return inner.default(val).defaultIr!;
      },
    });
  },

  /**
   * Defines an integer-backed enum schema accepting TypeScript numeric enums or `as const` maps.
   *
   * @param name - Wire IR enum identifier.
   * @param enumObj - Enum object mapping member names to `i32` discriminants.
   * @returns Enum schema descriptor.
   */
  enum: <E extends Record<string, string | number>>(name: string, enumObj: E): VivariumSchema<number> => {
    // Skip reverse numeric-key mappings emitted automatically by TypeScript numeric enums.
    const entries: { name: string; value: number }[] = [];
    const byVal = new Map<number, string>();
    for (const key of Object.keys(enumObj)) {
      if (/^\d+$/.test(key)) continue;
      const val = enumObj[key];
      if (typeof val !== "number" || !Number.isInteger(val)) continue;
      if (byVal.has(val)) {
        throw new Error(`Duplicate discriminant ${val} in enum '${name}'.`);
      }
      byVal.set(val, key);
      entries.push({ name: key, value: val });
    }
    if (entries.length === 0) {
      throw new Error(`Enum '${name}' must declare at least one integer member.`);
    }
    const schema = makeSchema<number>({
      irName: name,
      register: (reg) => {
        if (!reg.claim(name, schema)) return;
        reg.enums.push({ name, members: entries });
      },
      typeIr: () => ({ kind: "enum", name }),
      decode: (raw, path) => {
        const val = decodeI32(raw, path);
        if (!byVal.has(val)) invalidParam(path, `valid ${name} discriminant`);
        return val;
      },
      encode: (val) => val,
      toDefaultIr: (val) => {
        const member = byVal.get(val);
        if (!member) throw new Error(`Unknown enum '${name}' discriminant ${val}.`);
        return {
          kind: "enum_variant",
          value: { enum: name, member, int_value: val },
        };
      },
    });
    return schema;
  },

  /**
   * Defines a named struct DTO schema with recursive codecs and per-field defaults.
   *
   * @param name - Wire IR struct identifier.
   * @param fields - Field schema map defining property names, types, and defaults.
   * @returns Struct schema descriptor.
   */
  struct: <F extends SchemaFieldMap>(name: string, fields: F): VivariumSchema<InferFields<F>> => {
    const schema = makeSchema<InferFields<F>>({
      irName: name,
      register: (reg) => {
        if (!reg.claim(name, schema)) return;
        const entry = { name, fields: [] as Record<string, unknown>[] };
        reg.structs.push(entry);
        entry.fields = fieldsToIr(fields, reg, false);
      },
      typeIr: () => ({ kind: "struct", name }),
      decode: (raw, path) => {
        if (raw === null || typeof raw !== "object" || Array.isArray(raw)) {
          invalidParam(path, `${name} JSON object`);
        }
        return decodeFieldMap(raw as Record<string, unknown>, fields, path);
      },
      encode: (val) => encodeFieldMap(val as Record<string, unknown>, fields),
      toDefaultIr: () => {
        throw new Error(`SchemaIr does not support default values for struct '${name}'.`);
      },
    });
    return schema;
  },

  /**
   * Defines a tagged discriminated union schema using the `"kind"` discriminator property.
   *
   * @param name - Wire IR union identifier.
   * @param variants - Map from variant `"kind"` tags to their field schema maps.
   * @returns Discriminated union schema descriptor.
   */
  union: <V extends Record<string, SchemaFieldMap>>(
    name: string,
    variants: V,
  ): VivariumSchema<
    { [K in keyof V]: { kind: K } & InferFields<V[K]> }[keyof V]
  > => {
    type U = { [K in keyof V]: { kind: K } & InferFields<V[K]> }[keyof V];
    const tags = Object.keys(variants);
    if (tags.length === 0) {
      throw new Error(`Union '${name}' must declare at least one variant.`);
    }
    const schema = makeSchema<U>({
      irName: name,
      register: (reg) => {
        if (!reg.claim(name, schema)) return;
        const entry = { name, variants: [] as Record<string, unknown>[] };
        reg.unions.push(entry);
        entry.variants = tags.map((tag) => ({
          name: tag,
          fields: fieldsToIr(variants[tag], reg, true),
        }));
      },
      typeIr: () => ({ kind: "union", name }),
      decode: (raw, path) => {
        if (raw === null || typeof raw !== "object" || Array.isArray(raw)) {
          invalidParam(path, `${name} tagged union object`);
        }
        const obj = raw as Record<string, unknown>;
        const kind = obj.kind;
        if (typeof kind !== "string" || !Object.prototype.hasOwnProperty.call(variants, kind)) {
          invalidParam(path, `${name} variant discriminator 'kind'`);
        }
        const fields = decodeFieldMap(obj, variants[kind], `${path}.${kind}`);
        return { kind, ...fields } as U;
      },
      encode: (val) => {
        const rec = val as Record<string, unknown>;
        const kind = rec.kind as string;
        const encoded = encodeFieldMap(rec, variants[kind]);
        return { kind, ...encoded };
      },
      toDefaultIr: () => {
        throw new Error(`SchemaIr does not support default values for union '${name}'.`);
      },
    });
    return schema;
  },
};

/**
 * Specification passed to {@link VivariumContract.command} or {@link VivariumContract.query}.
 */
export interface MethodSpec<
  P extends SchemaFieldMap = SchemaFieldMap,
  R = unknown,
  E = unknown,
> {
  /** Named parameter schema map matching the wire RPC `params` object. */
  params: P;
  /** Optional return schema descriptor (omit for void commands). */
  returns?: VivariumSchema<R>;
  /** Optional struct or union domain error schema descriptor. */
  throws?: VivariumSchema<E>;
  /** Optional summary emitted into generated Python SDK docstrings. */
  summary?: string;
}

/**
 * Internal compiled handler entry stored by {@link VivariumContract}.
 */
interface RegisteredMethod {
  /** Indicates whether the method is a read-only query. */
  isQuery: boolean;
  /** Parameter schema map used to decode and validate incoming requests. */
  params: SchemaFieldMap;
  /** Optional return schema descriptor used to encode replies. */
  returns?: VivariumSchema<unknown>;
  /** Async or sync user callback invoked with decoded parameters. */
  handler: (ctx: VivariumRequestContext, args: Record<string, unknown>) => Promise<unknown> | unknown;
}

/**
 * Exports the zero-dependency Python guest SDK generated from normalized `SchemaIr` JSON.
 *
 * @param schemaJson - Normalized `SchemaIr` JSON string (`schemaVersion: "0.1"`).
 * @param outDir - Destination directory receiving `<package_name>/`.
 */
export function exportPythonSdk(schemaJson: string, outDir: string): void {
  const api = loadVivariumFfi();
  throwIfStatusError(api, api.pythonExportSdk(schemaJson, outDir), "vivarium_python_export_sdk");
}

/**
 * Fluent TypeScript RPC contract builder, lossless JSON-RPC dispatcher, and Python SDK exporter.
 */
export class VivariumContract {
  /** Snake-case Python guest package name. */
  readonly packageName: string;
  /** Uppercase environment variable prefix. */
  readonly envPrefix: string;
  /** Session discovery directory name. */
  readonly appFolder: string;
  /** Deduplicating schema registry collecting referenced DTO IR definitions. */
  private readonly registry = new SchemaRegistry();
  /** Ordered `MethodIr` definitions emitted into `schemaJson()`. */
  private readonly methodsIr: Record<string, unknown>[] = [];
  /** Ordered `EventIr` definitions emitted into `schemaJson()`. */
  private readonly eventsIr: Record<string, unknown>[] = [];
  /** Compiled method dispatchers keyed by wire RPC name. */
  private readonly methods = new Map<string, RegisteredMethod>();
  /** Fast lookup set of wire names registered as read-only queries. */
  private readonly queries = new Set<string>();
  /** Registered event payload schemas keyed by wire topic name. */
  private readonly events = new Map<string, VivariumSchema<unknown>>();

  /**
   * Initializes a new contract for `packageName`.
   *
   * @param packageName - Snake-case Python guest package identifier.
   * @param options - Optional overrides for `envPrefix` and `appFolder`.
   */
  constructor(packageName: string, options?: { envPrefix?: string; appFolder?: string }) {
    this.packageName = packageName;
    this.envPrefix = options?.envPrefix ?? packageName.toUpperCase();
    this.appFolder = options?.appFolder ?? toPascalCase(packageName);
  }

  /**
   * Registers a state-mutating RPC command executed on the serialized writer lane.
   *
   * @param wireName - Wire RPC name (`"ns.name"` or `"name"`).
   * @param spec - Parameter, return, and optional error schema specification.
   * @param handler - Handler callback receiving `(ctx, args)`.
   * @returns `this` for fluent chaining.
   */
  command<P extends SchemaFieldMap, R = void, E = never>(
    wireName: string,
    spec: MethodSpec<P, R, E>,
    handler: (ctx: VivariumRequestContext, args: InferFields<P>) => Promise<R> | R,
  ): this {
    this.registerMethod(
      false,
      wireName,
      spec as unknown as MethodSpec<SchemaFieldMap, unknown, unknown>,
      handler as RegisteredMethod["handler"],
    );
    return this;
  }

  /**
   * Registers a read-only RPC query eligible for parallel execution outside transactions.
   *
   * @param wireName - Wire RPC name (`"ns.name"` or `"name"`).
   * @param spec - Parameter, required return, and optional error schema specification.
   * @param handler - Handler callback receiving `(ctx, args)`.
   * @returns `this` for fluent chaining.
   */
  query<P extends SchemaFieldMap, R, E = never>(
    wireName: string,
    spec: MethodSpec<P, R, E> & { returns: VivariumSchema<R> },
    handler: (ctx: VivariumRequestContext, args: InferFields<P>) => Promise<R> | R,
  ): this {
    this.registerMethod(
      true,
      wireName,
      spec as unknown as MethodSpec<SchemaFieldMap, unknown, unknown>,
      handler as RegisteredMethod["handler"],
    );
    return this;
  }

  /**
   * Declares a typed broadcast event topic on this contract.
   *
   * @param topic - Wire event topic name (`"ns.event"` or `"event"`).
   * @param payloadSchema - Schema describing the JSON payload broadcast with this topic.
   * @param summary - Optional documentation summary emitted into the Python guest SDK.
   * @returns `this` for fluent chaining.
   */
  event<T>(topic: string, payloadSchema: VivariumSchema<T>, summary?: string): this {
    const [ns, name] = splitWireName(topic);
    if (this.events.has(topic)) {
      throw new Error(`Duplicate event topic '${topic}'.`);
    }
    payloadSchema.register(this.registry);
    const ev: Record<string, unknown> = {
      topic,
      namespace: ns,
      name,
      payloadType: payloadSchema.typeIr(),
    };
    if (summary) ev.summary = summary;
    this.eventsIr.push(ev);
    this.events.set(topic, payloadSchema as VivariumSchema<unknown>);
    return this;
  }

  /**
   * Encodes a typed event payload and broadcasts it to all connected guests.
   *
   * @param host - Active host runtime instance.
   * @param topic - Registered event topic name.
   * @param payload - Event payload matching the registered schema.
   */
  publishEvent<T>(host: VivariumHost, topic: string, payload: T): void {
    const schema = this.events.get(topic);
    if (!schema) {
      throw new Error(`Unregistered event topic '${topic}'.`);
    }
    host.publishEventJson(topic, encodeUtf8Json(schema.encode(payload)));
  }

  /**
   * Creates a typed domain error (`-32002`) carrying encoded `error.data` JSON.
   *
   * @param errorSchema - Struct or union schema matching the method's `throws` declaration.
   * @param detail - Typed domain error payload.
   * @param message - Optional human-readable error message.
   * @returns `VivariumRpcError` ready to throw from a handler.
   */
  fault<E>(
    errorSchema: VivariumSchema<E>,
    detail: NoInfer<E>,
    message = "domain error",
  ): VivariumRpcError {
    const dataJson = encodeUtf8Json(errorSchema.encode(detail));
    return new VivariumRpcError(VivariumErrorCodes.ValidationError, message, dataJson);
  }

  /**
   * Returns `true` when `method` is registered as a read-only query.
   *
   * @param method - Wire RPC method name.
   * @returns Whether the method is read-only.
   */
  isQuery(method: string): boolean {
    return this.queries.has(method);
  }

  /**
   * Serializes the normalized `SchemaIr` JSON (`schemaVersion: "0.1"`).
   *
   * @returns Compact normalized `SchemaIr` JSON string.
   */
  schemaJson(): string {
    return stringifyLosslessJson({
      schemaVersion: "0.1",
      packageName: this.packageName,
      envPrefix: this.envPrefix,
      appFolder: this.appFolder,
      enums: this.registry.enums,
      structs: this.registry.structs,
      unions: this.registry.unions,
      methods: this.methodsIr,
      events: this.eventsIr,
    });
  }

  /**
   * Exports the Python guest SDK generated directly from this contract's `SchemaIr`.
   *
   * @param outDir - Destination directory receiving `<package_name>/`.
   */
  exportPythonSdk(outDir: string): void {
    exportPythonSdk(this.schemaJson(), outDir);
  }

  /**
   * Constructs an unstarted {@link VivariumHost} bound to this contract.
   *
   * @param options - Optional listener, discovery, quota, and timeout options.
   * @param txHandler - Optional transaction lifecycle callback handler.
   * @returns Newly constructed unstarted host instance.
   */
  createHost(options?: VivariumHostOptions, txHandler?: VivariumTransactionHandler): VivariumHost {
    return new VivariumHost(
      this.schemaJson(),
      (ctx, method, payload) => this.dispatch(ctx, method, payload),
      options,
      txHandler,
    );
  }

  /**
   * Decodes lossless JSON parameters and dispatches `method` to its registered handler.
   *
   * @param ctx - Active per-request context.
   * @param method - Wire RPC method name.
   * @param payload - Raw UTF-8 JSON parameter bytes.
   * @returns Encoded UTF-8 JSON result bytes.
   */
  async dispatch(
    ctx: VivariumRequestContext,
    method: string,
    payload: Uint8Array,
  ): Promise<Uint8Array> {
    const entry = this.methods.get(method);
    if (!entry) {
      throw new VivariumRpcError(VivariumErrorCodes.MethodNotFound, `unknown method '${method}'`);
    }
    let paramsObj: Record<string, unknown> = {};
    if (payload.byteLength > 0) {
      let decoded: unknown;
      try {
        decoded = decodeUtf8Json(payload);
      } catch (err) {
        throw new VivariumRpcError(
          VivariumErrorCodes.InvalidParams,
          `invalid JSON params: ${err instanceof Error ? err.message : String(err)}`,
        );
      }
      if (decoded !== null) {
        if (typeof decoded !== "object" || Array.isArray(decoded)) {
          throw new VivariumRpcError(
            VivariumErrorCodes.InvalidParams,
            "RPC params must be a JSON object",
          );
        }
        paramsObj = decoded as Record<string, unknown>;
      }
    }

    const args = decodeFieldMap(paramsObj, entry.params, method, true);
    const result = await entry.handler(ctx, args);
    if (!entry.returns) {
      return encodeUtf8Json(null);
    }
    return encodeUtf8Json(entry.returns.encode(result));
  }

  /**
   * Validates, records IR metadata for, and stores a command or query dispatcher.
   *
   * @param isQuery - `true` for read-only queries, `false` for mutating commands.
   * @param wireName - Wire RPC name.
   * @param spec - Method specification containing parameter, return, and error schemas.
   * @param handler - Type-erased handler callback.
   */
  private registerMethod(
    isQuery: boolean,
    wireName: string,
    spec: MethodSpec<SchemaFieldMap, unknown, unknown>,
    handler: RegisteredMethod["handler"],
  ): void {
    const [ns, name] = splitWireName(wireName);
    if (this.methods.has(wireName)) {
      throw new Error(`Duplicate RPC method '${wireName}'.`);
    }
    const paramsIr = fieldsToIr(spec.params, this.registry, false);
    const irEntry: Record<string, unknown> = {
      wireName,
      namespace: ns,
      name,
      kind: isQuery ? "query" : "command",
      params: paramsIr,
    };
    if (spec.summary) irEntry.summary = spec.summary;
    if (spec.returns) {
      spec.returns.register(this.registry);
      irEntry.returnType = spec.returns.typeIr();
    } else if (isQuery) {
      throw new Error(`Query '${wireName}' must declare a return schema.`);
    }
    if (spec.throws) {
      if (!spec.throws.irName) {
        throw new Error(`'throws' on '${wireName}' must be a struct or union schema.`);
      }
      spec.throws.register(this.registry);
      irEntry.errorType = spec.throws.irName;
    }
    this.methodsIr.push(irEntry);
    if (isQuery) this.queries.add(wireName);
    this.methods.set(wireName, {
      isQuery,
      params: spec.params,
      returns: spec.returns,
      handler,
    });
  }
}
