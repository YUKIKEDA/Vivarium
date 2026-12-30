using System.Globalization;
using System.Text;

namespace Vivarium.Generator;

/// <summary>Normalized representation of an attribute-defined Vivarium contract emitted to <c>SchemaIr</c> JSON and C#.</summary>
internal sealed class ContractModel
{
    /// <summary>Optional C# namespace containing the annotated contract type.</summary>
    public string Namespace { get; set; } = string.Empty;
    /// <summary>Simple C# type name of the annotated contract class.</summary>
    public string TypeName { get; set; } = string.Empty;
    /// <summary>Accessibility modifier keyword string matching the annotated type declaration.</summary>
    public string Accessibility { get; set; } = "public";
    /// <summary>Snake-case Python guest package identifier.</summary>
    public string PackageName { get; set; } = string.Empty;
    /// <summary>Uppercase environment variable prefix.</summary>
    public string EnvPrefix { get; set; } = string.Empty;
    /// <summary>Session discovery folder name.</summary>
    public string AppFolder { get; set; } = string.Empty;
    /// <summary>Ordered enum declarations referenced by the contract.</summary>
    public List<EnumModel> Enums { get; } = [];
    /// <summary>Ordered struct declarations referenced by the contract.</summary>
    public List<StructModel> Structs { get; } = [];
    /// <summary>Ordered discriminated union declarations referenced by the contract.</summary>
    public List<UnionModel> Unions { get; } = [];
    /// <summary>Ordered RPC command and query method descriptors.</summary>
    public List<MethodModel> Methods { get; } = [];
    /// <summary>Ordered broadcast event descriptors.</summary>
    public List<EventModel> Events { get; } = [];
}

/// <summary>Wire type classification corresponding to <c>TypeRefIr</c>.</summary>
internal enum TypeKind
{
    /// <summary>Boolean value.</summary>
    Bool,
    /// <summary>Signed 32-bit integer.</summary>
    I32,
    /// <summary>Signed 64-bit integer.</summary>
    I64,
    /// <summary>Unsigned 32-bit integer.</summary>
    U32,
    /// <summary>Unsigned 64-bit integer.</summary>
    U64,
    /// <summary>32-bit IEEE 754 float.</summary>
    F32,
    /// <summary>64-bit IEEE 754 float.</summary>
    F64,
    /// <summary>UTF-8 string.</summary>
    String,
    /// <summary>Raw byte array encoded as Base64 on the wire.</summary>
    Bytes,
    /// <summary>Arbitrary JSON value represented by <c>System.Text.Json.JsonElement</c>.</summary>
    JsonValue,
    /// <summary>Shared-memory blob descriptor (<c>Vivarium.BlobRef</c>).</summary>
    BlobRef,
    /// <summary>Shared-memory tensor descriptor (<c>Vivarium.TensorRef</c>).</summary>
    TensorRef,
    /// <summary>Named integer-backed enum.</summary>
    Enum,
    /// <summary>Named record or class struct.</summary>
    Struct,
    /// <summary>Named discriminated union.</summary>
    Union,
    /// <summary>Homogeneous list container.</summary>
    List,
    /// <summary>String-keyed dictionary container.</summary>
    Map,
    /// <summary>Nullable optional wrapper.</summary>
    Option,
}

/// <summary>Immutable normalized type reference pairing wire schema kind with exact C# type syntax.</summary>
internal sealed class TypeRef
{
    /// <summary>Normalized wire type kind.</summary>
    public TypeKind Kind { get; init; }
    /// <summary>Declared IR type name for enums, structs, and unions.</summary>
    public string? Name { get; init; }
    /// <summary>Element or value type for lists and maps.</summary>
    public TypeRef? Inner { get; init; }
    /// <summary>Fully qualified C# type name including <c>global::</c> prefix.</summary>
    public string CsType { get; init; } = string.Empty;
    /// <summary>True when a nullable reference type is represented by a reference (no <c>.Value</c>).</summary>
    public bool IsValueType { get; init; }
    /// <summary>Optional codec helper identifier generated for named structs and unions.</summary>
    public string? CodecName { get; init; }
}

/// <summary>Normalized integer-backed enum descriptor.</summary>
internal sealed class EnumModel
{
    /// <summary>Wire IR enum name.</summary>
    public string Name { get; init; } = string.Empty;
    /// <summary>Fully qualified C# enum type name.</summary>
    public string CsType { get; init; } = string.Empty;
    /// <summary>Optional documentation summary.</summary>
    public string? Summary { get; init; }
    /// <summary>Ordered enum members.</summary>
    public List<EnumMemberModel> Members { get; } = [];
}

/// <summary>Single member of an <see cref="EnumModel"/>.</summary>
internal sealed class EnumMemberModel
{
    /// <summary>Enum member identifier.</summary>
    public string Name { get; init; } = string.Empty;
    /// <summary>32-bit integer wire discriminant value.</summary>
    public int Value { get; init; }
    /// <summary>Optional documentation summary.</summary>
    public string? Summary { get; init; }
}

/// <summary>Normalized struct descriptor backed by a C# record or class.</summary>
internal sealed class StructModel
{
    /// <summary>Wire IR struct name.</summary>
    public string Name { get; init; } = string.Empty;
    /// <summary>Fully qualified C# type name.</summary>
    public string CsType { get; init; } = string.Empty;
    /// <summary>Generated static codec class/method suffix.</summary>
    public string CodecName { get; init; } = string.Empty;
    /// <summary>Optional documentation summary.</summary>
    public string? Summary { get; init; }
    /// <summary>True when the C# type must be constructed via a primary/matching constructor.</summary>
    public bool UseConstructor { get; init; }
    /// <summary>Ordered wire fields and constructor/property mappings.</summary>
    public List<FieldModel> Fields { get; } = [];
}

/// <summary>Normalized tagged union descriptor backed by a C# abstract record hierarchy.</summary>
internal sealed class UnionModel
{
    /// <summary>Wire IR union name.</summary>
    public string Name { get; init; } = string.Empty;
    /// <summary>Fully qualified C# base record type name.</summary>
    public string CsType { get; init; } = string.Empty;
    /// <summary>Generated static codec suffix.</summary>
    public string CodecName { get; init; } = string.Empty;
    /// <summary>Optional documentation summary.</summary>
    public string? Summary { get; init; }
    /// <summary>Ordered sealed record variant descriptors.</summary>
    public List<VariantModel> Variants { get; } = [];
}

/// <summary>Single variant of a <see cref="UnionModel"/>.</summary>
internal sealed class VariantModel
{
    /// <summary>Wire <c>"kind"</c> tag name.</summary>
    public string Tag { get; init; } = string.Empty;
    /// <summary>Fully qualified C# variant record type name.</summary>
    public string CsType { get; init; } = string.Empty;
    /// <summary>Optional documentation summary.</summary>
    public string? Summary { get; init; }
    /// <summary>True when constructed via primary constructor arguments.</summary>
    public bool UseConstructor { get; init; }
    /// <summary>Ordered payload fields carried by this variant.</summary>
    public List<FieldModel> Fields { get; } = [];
}

/// <summary>Field or method parameter mapping between wire JSON and C# members.</summary>
internal sealed class FieldModel
{
    /// <summary>Wire JSON field or parameter name.</summary>
    public string WireName { get; init; } = string.Empty;
    /// <summary>C# property or parameter name.</summary>
    public string CsName { get; init; } = string.Empty;
    /// <summary>Normalized field type reference.</summary>
    public TypeRef Type { get; init; } = new();
    /// <summary>Optional default value lowered from C# parameter defaults.</summary>
    public DefaultValueModel? Default { get; init; }
    /// <summary>Optional documentation summary.</summary>
    public string? Summary { get; init; }
}

/// <summary>Default literal value kind matching <c>DefaultValueIr</c>.</summary>
internal enum DefaultKind
{
    /// <summary>Boolean default literal.</summary>
    Bool,
    /// <summary>Signed 64-bit integer default literal.</summary>
    Int,
    /// <summary>Unsigned 64-bit integer default literal exceeding <c>long.MaxValue</c>.</summary>
    UInt,
    /// <summary>Finite IEEE 754 floating-point default literal.</summary>
    Float,
    /// <summary>String default literal.</summary>
    String,
    /// <summary>Null optional default (<c>none</c>).</summary>
    None,
    /// <summary>Empty list default (<c>[]</c>).</summary>
    EmptyList,
    /// <summary>Enum member default literal.</summary>
    EnumVariant,
}

/// <summary>Immutable representation of a lowered default parameter value.</summary>
internal sealed class DefaultValueModel
{
    /// <summary>Default value discriminant kind.</summary>
    public DefaultKind Kind { get; init; }
    /// <summary>Boolean value when <see cref="Kind"/> is <see cref="DefaultKind.Bool"/>.</summary>
    public bool BoolVal { get; init; }
    /// <summary>Signed integer value when <see cref="Kind"/> is <see cref="DefaultKind.Int"/>.</summary>
    public long IntVal { get; init; }
    /// <summary>Unsigned integer value when <see cref="Kind"/> is <see cref="DefaultKind.UInt"/>.</summary>
    public ulong UIntVal { get; init; }
    /// <summary>Floating-point value when <see cref="Kind"/> is <see cref="DefaultKind.Float"/>.</summary>
    public double FloatVal { get; init; }
    /// <summary>String value when <see cref="Kind"/> is <see cref="DefaultKind.String"/>.</summary>
    public string? StringVal { get; init; }
    /// <summary>Enum IR name when <see cref="Kind"/> is <see cref="DefaultKind.EnumVariant"/>.</summary>
    public string? EnumName { get; init; }
    /// <summary>Enum member name when <see cref="Kind"/> is <see cref="DefaultKind.EnumVariant"/>.</summary>
    public string? EnumMember { get; init; }
    /// <summary>Enum numeric value when <see cref="Kind"/> is <see cref="DefaultKind.EnumVariant"/>.</summary>
    public int EnumIntValue { get; init; }
    /// <summary>Exact C# expression reproducing this default in generated dispatch code.</summary>
    public string CsExpr { get; init; } = string.Empty;
}

/// <summary>Return shape of an attribute-defined C# handler method.</summary>
internal enum MethodReturnShape
{
    /// <summary>Synchronous <c>void</c>.</summary>
    Void,
    /// <summary>Asynchronous non-generic <c>Task</c>.</summary>
    TaskVoid,
    /// <summary>Asynchronous non-generic <c>ValueTask</c>.</summary>
    ValueTaskVoid,
    /// <summary>Synchronous value <c>T</c>.</summary>
    SyncValue,
    /// <summary>Asynchronous <c>Task&lt;T&gt;</c>.</summary>
    TaskValue,
    /// <summary>Asynchronous <c>ValueTask&lt;T&gt;</c>.</summary>
    ValueTaskValue,
}

/// <summary>Normalized RPC command or query method descriptor.</summary>
internal sealed class MethodModel
{
    /// <summary>Full wire method name (<c>"ns.name"</c> or <c>"name"</c>).</summary>
    public string WireName { get; init; } = string.Empty;
    /// <summary>Namespace segment, or empty when top-level.</summary>
    public string Namespace { get; init; } = string.Empty;
    /// <summary>Local method name segment.</summary>
    public string Name { get; init; } = string.Empty;
    /// <summary>True for read-only queries; false for state-mutating commands.</summary>
    public bool IsQuery { get; init; }
    /// <summary>C# handler method name.</summary>
    public string CsMethodName { get; init; } = string.Empty;
    /// <summary>Optional documentation summary.</summary>
    public string? Summary { get; init; }
    /// <summary>True when the C# method accepts a leading <c>VivariumRequestContext</c>.</summary>
    public bool HasContextParam { get; init; }
    /// <summary>True when the C# method accepts a trailing <c>CancellationToken</c>.</summary>
    public bool HasCancellationParam { get; init; }
    /// <summary>Ordered wire RPC parameters.</summary>
    public List<FieldModel> Params { get; } = [];
    /// <summary>Return shape describing sync/async wrapping.</summary>
    public MethodReturnShape ReturnShape { get; init; }
    /// <summary>Optional wire return payload type.</summary>
    public TypeRef? ReturnType { get; init; }
    /// <summary>Optional declared domain error IR type name.</summary>
    public string? ErrorTypeName { get; init; }
    /// <summary>Optional declared domain error C# type reference.</summary>
    public TypeRef? ErrorType { get; init; }
}

/// <summary>Normalized broadcast event descriptor.</summary>
internal sealed class EventModel
{
    /// <summary>Full wire event topic (<c>"ns.name"</c> or <c>"name"</c>).</summary>
    public string Topic { get; init; } = string.Empty;
    /// <summary>Namespace segment, or empty when top-level.</summary>
    public string Namespace { get; init; } = string.Empty;
    /// <summary>Local event name segment.</summary>
    public string Name { get; init; } = string.Empty;
    /// <summary>Optional documentation summary.</summary>
    public string? Summary { get; init; }
    /// <summary>Event payload type reference.</summary>
    public TypeRef PayloadType { get; init; } = new();
}

/// <summary>Naming, validation, escaping, and <c>SchemaIr</c> JSON serialization helpers.</summary>
internal static class SchemaHelpers
{
    /// <summary>Names reserved by built-in Vivarium types that cannot be redeclared.</summary>
    internal static readonly HashSet<string> BuiltinNames = new(StringComparer.Ordinal)
    {
        "bool", "i32", "i64", "u32", "u64", "f32", "f64", "string", "bytes",
        "JsonValue", "BlobRef", "TensorRef", "List", "Map", "Option",
    };

    /// <summary>Converts a PascalCase or camelCase identifier to snake_case.</summary>
    /// <param name="name">Source C# identifier.</param>
    /// <returns>Snake-case wire identifier.</returns>
    internal static string ToSnakeCase(string name)
    {
        if (string.IsNullOrEmpty(name))
        {
            return name;
        }
        var sb = new StringBuilder(name.Length + 4);
        for (int i = 0; i < name.Length; i++)
        {
            char c = name[i];
            if (char.IsUpper(c))
            {
                bool prevLowerOrDigit = i > 0 && (char.IsLower(name[i - 1]) || char.IsDigit(name[i - 1]));
                bool nextLower = i + 1 < name.Length && char.IsLower(name[i + 1]);
                if (i > 0 && (prevLowerOrDigit || (char.IsUpper(name[i - 1]) && nextLower)) && sb[sb.Length - 1] != '_')
                {
                    sb.Append('_');
                }
                sb.Append(char.ToLowerInvariant(c));
            }
            else if (c == '-')
            {
                sb.Append('_');
            }
            else
            {
                sb.Append(c);
            }
        }
        return sb.ToString();
    }

    /// <summary>Converts a snake_case, dot-separated, or kebab-case identifier to PascalCase.</summary>
    /// <param name="name">Source identifier string.</param>
    /// <returns>PascalCase identifier.</returns>
    internal static string ToPascalCase(string name)
    {
        var sb = new StringBuilder(name.Length);
        bool upperNext = true;
        foreach (char c in name)
        {
            if (c is '_' or '-' or '.')
            {
                upperNext = true;
                continue;
            }
            sb.Append(upperNext ? char.ToUpperInvariant(c) : c);
            upperNext = false;
        }
        return sb.ToString();
    }

    /// <summary>Checks whether <paramref name="name"/> is a valid ASCII identifier.</summary>
    /// <param name="name">Candidate identifier.</param>
    /// <returns>True when matching <c>[A-Za-z_][A-Za-z0-9_]*</c>.</returns>
    internal static bool IsValidIdent(string name)
    {
        if (string.IsNullOrEmpty(name))
        {
            return false;
        }
        if (!(char.IsLetter(name[0]) && name[0] < 128) && name[0] != '_')
        {
            return false;
        }
        for (int i = 1; i < name.Length; i++)
        {
            char c = name[i];
            if (!(c < 128 && (char.IsLetterOrDigit(c) || c == '_')))
            {
                return false;
            }
        }
        return true;
    }

    /// <summary>Checks whether <paramref name="name"/> is a valid snake_case Python package name.</summary>
    /// <param name="name">Candidate package identifier.</param>
    /// <returns>True when valid for <c>SchemaIr.packageName</c>.</returns>
    internal static bool IsValidPackageName(string name)
    {
        if (string.IsNullOrEmpty(name) || !(name[0] is >= 'a' and <= 'z'))
        {
            return false;
        }
        foreach (char c in name)
        {
            if (!(c is >= 'a' and <= 'z' or >= '0' and <= '9' or '_'))
            {
                return false;
            }
        }
        return true;
    }

    /// <summary>Checks whether <paramref name="prefix"/> is a valid uppercase environment variable prefix.</summary>
    /// <param name="prefix">Candidate prefix string.</param>
    /// <returns>True when non-empty and restricted to <c>[A-Z0-9_]</c>.</returns>
    internal static bool IsValidEnvPrefix(string prefix)
    {
        if (string.IsNullOrEmpty(prefix))
        {
            return false;
        }
        foreach (char c in prefix)
        {
            if (!(c is >= 'A' and <= 'Z' or >= '0' and <= '9' or '_'))
            {
                return false;
            }
        }
        return true;
    }

    /// <summary>Checks whether <paramref name="folder"/> is a single safe directory name.</summary>
    /// <param name="folder">Candidate folder name.</param>
    /// <returns>True when free of separators, traversal segments, and control characters.</returns>
    internal static bool IsValidAppFolder(string folder)
    {
        if (string.IsNullOrWhiteSpace(folder) || folder is "." or "..")
        {
            return false;
        }
        foreach (char c in folder)
        {
            if (c < 32 || c is '/' or '\\' or ':' or '*' or '?' or '"' or '<' or '>' or '|')
            {
                return false;
            }
        }
        return true;
    }

    /// <summary>Escapes a string as a C# double-quoted literal.</summary>
    /// <param name="value">Input text.</param>
    /// <returns>Quoted C# string literal.</returns>
    internal static string CsString(string value)
    {
        var sb = new StringBuilder(value.Length + 2);
        sb.Append('"');
        foreach (char c in value)
        {
            switch (c)
            {
                case '\\': sb.Append("\\\\"); break;
                case '"': sb.Append("\\\""); break;
                case '\r': sb.Append("\\r"); break;
                case '\n': sb.Append("\\n"); break;
                case '\t': sb.Append("\\t"); break;
                case '\0': sb.Append("\\0"); break;
                default:
                    if (c < 0x20)
                    {
                        sb.Append("\\u").Append(((int)c).ToString("x4", CultureInfo.InvariantCulture));
                    }
                    else
                    {
                        sb.Append(c);
                    }
                    break;
            }
        }
        sb.Append('"');
        return sb.ToString();
    }

    /// <summary>Escapes text for safe placement inside XML documentation comments.</summary>
    /// <param name="value">Raw summary text.</param>
    /// <returns>XML-escaped single-line text.</returns>
    internal static string XmlEscape(string value) =>
        value.Replace("&", "&amp;")
             .Replace("<", "&lt;")
             .Replace(">", "&gt;")
             .Replace("\r", " ")
             .Replace("\n", " ")
             .Trim();

    /// <summary>Serializes a <see cref="ContractModel"/> to compact <c>SchemaIr</c> JSON (<c>schemaVersion: "0.1"</c>).</summary>
    /// <param name="model">Validated contract model.</param>
    /// <returns>Deterministic UTF-8 JSON string accepted by <c>SchemaIr::from_json</c>.</returns>
    internal static string ToSchemaJson(ContractModel model)
    {
        var sb = new StringBuilder(1024);
        sb.Append("{\"schemaVersion\":\"0.1\",\"packageName\":");
        AppendJsonString(sb, model.PackageName);
        sb.Append(",\"envPrefix\":");
        AppendJsonString(sb, model.EnvPrefix);
        sb.Append(",\"appFolder\":");
        AppendJsonString(sb, model.AppFolder);

        sb.Append(",\"enums\":[");
        for (int i = 0; i < model.Enums.Count; i++)
        {
            if (i > 0) sb.Append(',');
            var e = model.Enums[i];
            sb.Append("{\"name\":");
            AppendJsonString(sb, e.Name);
            AppendOptionalSummary(sb, e.Summary);
            sb.Append(",\"members\":[");
            for (int j = 0; j < e.Members.Count; j++)
            {
                if (j > 0) sb.Append(',');
                var m = e.Members[j];
                sb.Append("{\"name\":");
                AppendJsonString(sb, m.Name);
                sb.Append(",\"value\":").Append(m.Value.ToString(CultureInfo.InvariantCulture));
                AppendOptionalSummary(sb, m.Summary);
                sb.Append('}');
            }
            sb.Append("]}");
        }
        sb.Append(']');

        sb.Append(",\"structs\":[");
        for (int i = 0; i < model.Structs.Count; i++)
        {
            if (i > 0) sb.Append(',');
            var s = model.Structs[i];
            sb.Append("{\"name\":");
            AppendJsonString(sb, s.Name);
            AppendOptionalSummary(sb, s.Summary);
            sb.Append(",\"fields\":");
            AppendFieldsJson(sb, s.Fields);
            sb.Append('}');
        }
        sb.Append(']');

        sb.Append(",\"unions\":[");
        for (int i = 0; i < model.Unions.Count; i++)
        {
            if (i > 0) sb.Append(',');
            var u = model.Unions[i];
            sb.Append("{\"name\":");
            AppendJsonString(sb, u.Name);
            AppendOptionalSummary(sb, u.Summary);
            sb.Append(",\"variants\":[");
            for (int j = 0; j < u.Variants.Count; j++)
            {
                if (j > 0) sb.Append(',');
                var v = u.Variants[j];
                sb.Append("{\"name\":");
                AppendJsonString(sb, v.Tag);
                AppendOptionalSummary(sb, v.Summary);
                sb.Append(",\"fields\":");
                AppendFieldsJson(sb, v.Fields);
                sb.Append('}');
            }
            sb.Append("]}");
        }
        sb.Append(']');

        sb.Append(",\"methods\":[");
        for (int i = 0; i < model.Methods.Count; i++)
        {
            if (i > 0) sb.Append(',');
            var m = model.Methods[i];
            sb.Append("{\"wireName\":");
            AppendJsonString(sb, m.WireName);
            sb.Append(",\"namespace\":");
            AppendJsonString(sb, m.Namespace);
            sb.Append(",\"name\":");
            AppendJsonString(sb, m.Name);
            sb.Append(",\"kind\":");
            AppendJsonString(sb, m.IsQuery ? "query" : "command");
            AppendOptionalSummary(sb, m.Summary);
            sb.Append(",\"params\":");
            AppendFieldsJson(sb, m.Params);
            if (m.ReturnType is not null)
            {
                sb.Append(",\"returnType\":");
                AppendTypeJson(sb, m.ReturnType);
            }
            if (!string.IsNullOrEmpty(m.ErrorTypeName))
            {
                sb.Append(",\"errorType\":");
                AppendJsonString(sb, m.ErrorTypeName!);
            }
            sb.Append('}');
        }
        sb.Append(']');

        sb.Append(",\"events\":[");
        for (int i = 0; i < model.Events.Count; i++)
        {
            if (i > 0) sb.Append(',');
            var ev = model.Events[i];
            sb.Append("{\"topic\":");
            AppendJsonString(sb, ev.Topic);
            sb.Append(",\"namespace\":");
            AppendJsonString(sb, ev.Namespace);
            sb.Append(",\"name\":");
            AppendJsonString(sb, ev.Name);
            AppendOptionalSummary(sb, ev.Summary);
            sb.Append(",\"payloadType\":");
            AppendTypeJson(sb, ev.PayloadType);
            sb.Append('}');
        }
        sb.Append("]}");
        return sb.ToString();
    }

    /// <summary>Appends an optional <c>"summary"</c> JSON property when non-empty.</summary>
    /// <param name="sb">Destination JSON buffer.</param>
    /// <param name="summary">Optional summary text.</param>
    private static void AppendOptionalSummary(StringBuilder sb, string? summary)
    {
        if (!string.IsNullOrWhiteSpace(summary))
        {
            sb.Append(",\"summary\":");
            AppendJsonString(sb, summary!.Trim());
        }
    }

    /// <summary>Appends a JSON array of normalized <see cref="FieldModel"/> entries.</summary>
    /// <param name="sb">Destination JSON buffer.</param>
    /// <param name="fields">Ordered field list.</param>
    private static void AppendFieldsJson(StringBuilder sb, List<FieldModel> fields)
    {
        sb.Append('[');
        for (int i = 0; i < fields.Count; i++)
        {
            if (i > 0) sb.Append(',');
            var f = fields[i];
            sb.Append("{\"name\":");
            AppendJsonString(sb, f.WireName);
            sb.Append(",\"type\":");
            AppendTypeJson(sb, f.Type);
            if (f.Default is not null)
            {
                sb.Append(",\"default\":");
                AppendDefaultJson(sb, f.Default);
            }
            AppendOptionalSummary(sb, f.Summary);
            sb.Append('}');
        }
        sb.Append(']');
    }

    /// <summary>Appends a normalized <c>TypeRefIr</c> JSON object.</summary>
    /// <param name="sb">Destination JSON buffer.</param>
    /// <param name="ty">Type reference to serialize.</param>
    private static void AppendTypeJson(StringBuilder sb, TypeRef ty)
    {
        // Keep emitted JSON tags strictly aligned with serde snake_case names in ir.rs.
        switch (ty.Kind)
        {
            case TypeKind.Bool: sb.Append("{\"kind\":\"bool\"}"); break;
            case TypeKind.I32: sb.Append("{\"kind\":\"i32\"}"); break;
            case TypeKind.I64: sb.Append("{\"kind\":\"i64\"}"); break;
            case TypeKind.U32: sb.Append("{\"kind\":\"u32\"}"); break;
            case TypeKind.U64: sb.Append("{\"kind\":\"u64\"}"); break;
            case TypeKind.F32: sb.Append("{\"kind\":\"f32\"}"); break;
            case TypeKind.F64: sb.Append("{\"kind\":\"f64\"}"); break;
            case TypeKind.String: sb.Append("{\"kind\":\"string\"}"); break;
            case TypeKind.Bytes: sb.Append("{\"kind\":\"bytes\"}"); break;
            case TypeKind.JsonValue: sb.Append("{\"kind\":\"json_value\"}"); break;
            case TypeKind.BlobRef: sb.Append("{\"kind\":\"blob_ref\"}"); break;
            case TypeKind.TensorRef: sb.Append("{\"kind\":\"tensor_ref\"}"); break;
            case TypeKind.Enum:
                sb.Append("{\"kind\":\"enum\",\"name\":");
                AppendJsonString(sb, ty.Name ?? string.Empty);
                sb.Append('}');
                break;
            case TypeKind.Struct:
                sb.Append("{\"kind\":\"struct\",\"name\":");
                AppendJsonString(sb, ty.Name ?? string.Empty);
                sb.Append('}');
                break;
            case TypeKind.Union:
                sb.Append("{\"kind\":\"union\",\"name\":");
                AppendJsonString(sb, ty.Name ?? string.Empty);
                sb.Append('}');
                break;
            case TypeKind.List:
                sb.Append("{\"kind\":\"list\",\"element\":");
                AppendTypeJson(sb, ty.Inner!);
                sb.Append('}');
                break;
            case TypeKind.Map:
                sb.Append("{\"kind\":\"map\",\"value\":");
                AppendTypeJson(sb, ty.Inner!);
                sb.Append('}');
                break;
            case TypeKind.Option:
                sb.Append("{\"kind\":\"option\",\"inner\":");
                AppendTypeJson(sb, ty.Inner!);
                sb.Append('}');
                break;
        }
    }

    /// <summary>Appends a normalized <c>DefaultValueIr</c> JSON object.</summary>
    /// <param name="sb">Destination JSON buffer.</param>
    /// <param name="def">Default literal descriptor.</param>
    private static void AppendDefaultJson(StringBuilder sb, DefaultValueModel def)
    {
        switch (def.Kind)
        {
            case DefaultKind.Bool:
                sb.Append(def.BoolVal ? "{\"kind\":\"bool\",\"value\":true}" : "{\"kind\":\"bool\",\"value\":false}");
                break;
            case DefaultKind.Int:
                sb.Append("{\"kind\":\"int\",\"value\":")
                  .Append(def.IntVal.ToString(CultureInfo.InvariantCulture))
                  .Append('}');
                break;
            case DefaultKind.UInt:
                sb.Append("{\"kind\":\"uint\",\"value\":")
                  .Append(def.UIntVal.ToString(CultureInfo.InvariantCulture))
                  .Append('}');
                break;
            case DefaultKind.Float:
                sb.Append("{\"kind\":\"float\",\"value\":")
                  .Append(def.FloatVal.ToString("R", CultureInfo.InvariantCulture))
                  .Append('}');
                break;
            case DefaultKind.String:
                sb.Append("{\"kind\":\"string\",\"value\":");
                AppendJsonString(sb, def.StringVal ?? string.Empty);
                sb.Append('}');
                break;
            case DefaultKind.None:
                sb.Append("{\"kind\":\"none\"}");
                break;
            case DefaultKind.EmptyList:
                sb.Append("{\"kind\":\"empty_list\"}");
                break;
            case DefaultKind.EnumVariant:
                // DefaultValueIr::EnumVariant uses snake_case field name "int_value" (no camelCase rename in ir.rs).
                sb.Append("{\"kind\":\"enum_variant\",\"value\":{\"enum\":");
                AppendJsonString(sb, def.EnumName ?? string.Empty);
                sb.Append(",\"member\":");
                AppendJsonString(sb, def.EnumMember ?? string.Empty);
                sb.Append(",\"int_value\":")
                  .Append(def.EnumIntValue.ToString(CultureInfo.InvariantCulture))
                  .Append("}}");
                break;
        }
    }

    /// <summary>Appends an RFC 8259 escaped JSON string literal.</summary>
    /// <param name="sb">Destination JSON buffer.</param>
    /// <param name="value">Raw UTF-16 string to escape.</param>
    private static void AppendJsonString(StringBuilder sb, string value)
    {
        sb.Append('"');
        foreach (char c in value)
        {
            switch (c)
            {
                case '\\': sb.Append("\\\\"); break;
                case '"': sb.Append("\\\""); break;
                case '\b': sb.Append("\\b"); break;
                case '\f': sb.Append("\\f"); break;
                case '\n': sb.Append("\\n"); break;
                case '\r': sb.Append("\\r"); break;
                case '\t': sb.Append("\\t"); break;
                default:
                    if (c < 0x20)
                    {
                        sb.Append("\\u").Append(((int)c).ToString("x4", CultureInfo.InvariantCulture));
                    }
                    else
                    {
                        sb.Append(c);
                    }
                    break;
            }
        }
        sb.Append('"');
    }
}
