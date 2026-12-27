using System.Globalization;
using System.Reflection;
using System.Runtime.CompilerServices;

namespace Vivarium.ApiDocGenerator;

internal static class TypeFormatter
{
    private static readonly Dictionary<Type, string> Aliases = new()
    {
        [typeof(void)] = "void",
        [typeof(bool)] = "bool",
        [typeof(byte)] = "byte",
        [typeof(sbyte)] = "sbyte",
        [typeof(short)] = "short",
        [typeof(ushort)] = "ushort",
        [typeof(int)] = "int",
        [typeof(uint)] = "uint",
        [typeof(long)] = "long",
        [typeof(ulong)] = "ulong",
        [typeof(float)] = "float",
        [typeof(double)] = "double",
        [typeof(decimal)] = "decimal",
        [typeof(char)] = "char",
        [typeof(string)] = "string",
        [typeof(object)] = "object",
        [typeof(nint)] = "nint",
        [typeof(nuint)] = "nuint",
    };

    public static string ShortName(Type type) => type.Name.Split('`')[0];

    public static bool IsRecordType(Type type)
    {
        if (type.IsEnum || type.IsInterface)
        {
            return false;
        }

        if (type.IsValueType)
        {
            MethodInfo? printMembers = type.GetMethod(
                "PrintMembers",
                BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.DeclaredOnly,
                binder: null,
                types: [typeof(System.Text.StringBuilder)],
                modifiers: null
            );
            return printMembers is not null;
        }

        return type.GetMethod("<Clone>$", BindingFlags.Public | BindingFlags.Instance | BindingFlags.DeclaredOnly) is not null;
    }

    public static bool IsReadOnlyStruct(Type type) =>
        type.IsValueType && !type.IsEnum && type.IsDefined(typeof(IsReadOnlyAttribute), inherit: false);

    public static string GetTypeKind(Type type)
    {
        if (type.IsEnum)
        {
            return "enum";
        }

        if (type.IsInterface)
        {
            return "interface";
        }

        if (typeof(Delegate).IsAssignableFrom(type))
        {
            return "delegate";
        }

        bool isRecord = IsRecordType(type);
        if (type.IsValueType)
        {
            bool isReadOnly = IsReadOnlyStruct(type);
            return (isReadOnly, isRecord) switch
            {
                (true, true) => "readonly record struct",
                (false, true) => "record struct",
                (true, false) => "readonly struct",
                _ => "struct",
            };
        }

        if (type.IsAbstract && type.IsSealed)
        {
            return "static class";
        }

        if (isRecord)
        {
            if (type.IsAbstract)
            {
                return "abstract record";
            }

            if (type.IsSealed)
            {
                return "sealed record";
            }

            return "record";
        }

        if (type.IsAbstract)
        {
            return "abstract class";
        }

        if (type.IsSealed)
        {
            return "sealed class";
        }

        return "class";
    }

    public static string? FormatAttributeUsage(Type type)
    {
        var attr = type.GetCustomAttribute<AttributeUsageAttribute>(inherit: false);
        if (attr is null)
        {
            return null;
        }

        var parts = new List<string>();
        if (attr.ValidOn == AttributeTargets.All)
        {
            parts.Add("AttributeTargets.All");
        }
        else
        {
            var flags = new List<string>();
            foreach (AttributeTargets value in Enum.GetValues<AttributeTargets>())
            {
                if (value == AttributeTargets.All)
                {
                    continue;
                }

                if (attr.ValidOn.HasFlag(value))
                {
                    flags.Add($"AttributeTargets.{value}");
                }
            }

            parts.Add(string.Join(" | ", flags));
        }

        if (attr.AllowMultiple)
        {
            parts.Add("AllowMultiple = true");
        }

        if (!attr.Inherited)
        {
            parts.Add("Inherited = false");
        }

        return $"[AttributeUsage({string.Join(", ", parts)})]";
    }

    public static string FormatTypeDeclaration(Type type)
    {
        var lines = new List<string>();
        if (!string.IsNullOrEmpty(type.Namespace))
        {
            lines.Add($"namespace {type.Namespace};");
            lines.Add(string.Empty);
        }

        string? attrUsage = FormatAttributeUsage(type);
        if (attrUsage is not null)
        {
            lines.Add(attrUsage);
        }

        string kind = GetTypeKind(type);
        string name = FormatType(type);
        var baseTypes = new List<string>();

        if (!type.IsEnum && !type.IsValueType && !type.IsInterface && type.BaseType is not null && type.BaseType != typeof(object))
        {
            baseTypes.Add(FormatType(type.BaseType));
        }

        bool isRecord = IsRecordType(type);
        foreach (Type iface in type.GetInterfaces().Where(i => i.IsPublic || i.IsNestedPublic))
        {
            if (isRecord && iface.IsGenericType && iface.GetGenericTypeDefinition() == typeof(IEquatable<>) && iface.GetGenericArguments()[0] == type)
            {
                continue;
            }

            // Skip interfaces already implemented directly by the base class to keep declaration concise.
            if (type.BaseType is not null && type.BaseType != typeof(object) && type.BaseType.GetInterfaces().Contains(iface))
            {
                continue;
            }

            baseTypes.Add(FormatType(iface));
        }

        baseTypes = [.. baseTypes.Distinct(StringComparer.Ordinal)];
        string inheritance = baseTypes.Count > 0 ? $" : {string.Join(", ", baseTypes)}" : string.Empty;
        lines.Add($"public {kind} {name}{inheritance}");

        if (type.IsGenericTypeDefinition)
        {
            foreach (Type tp in type.GetGenericArguments())
            {
                string constraints = FormatGenericConstraints(tp);
                if (constraints.Length > 0)
                {
                    lines.Add($"    where {tp.Name} : {constraints}");
                }
            }
        }

        return string.Join("\n", lines);
    }

    public static string FormatType(Type type, NullabilityInfo? nullability = null)
    {
        if (type.IsByRef)
        {
            return FormatType(type.GetElementType()!, nullability);
        }

        if (type.IsPointer)
        {
            return FormatType(type.GetElementType()!, nullability?.ElementType) + "*";
        }

        if (type.IsArray)
        {
            int rank = type.GetArrayRank();
            string brackets = rank == 1 ? "[]" : "[" + new string(',', rank - 1) + "]";
            string elem = FormatType(type.GetElementType()!, nullability?.ElementType);
            string suffix = nullability?.ReadState == NullabilityState.Nullable ? "?" : string.Empty;
            return $"{elem}{brackets}{suffix}";
        }

        if (type.IsGenericParameter)
        {
            return type.Name;
        }

        if (type.IsGenericType)
        {
            Type def = type.GetGenericTypeDefinition();
            if (def == typeof(Nullable<>))
            {
                return FormatType(type.GetGenericArguments()[0], nullability?.GenericTypeArguments.FirstOrDefault()) + "?";
            }

            string baseName = def.Name.Split('`')[0];
            Type[] args = type.GetGenericArguments();
            var formattedArgs = new string[args.Length];
            for (int i = 0; i < args.Length; i++)
            {
                NullabilityInfo? argNull =
                    nullability is not null && i < nullability.GenericTypeArguments.Length
                        ? nullability.GenericTypeArguments[i]
                        : null;
                formattedArgs[i] = FormatType(args[i], argNull);
            }

            string suffix = nullability?.ReadState == NullabilityState.Nullable ? "?" : string.Empty;
            return $"{baseName}<{string.Join(", ", formattedArgs)}>{suffix}";
        }

        string name = Aliases.TryGetValue(type, out string? alias) ? alias : type.Name;
        if (!type.IsValueType && nullability?.ReadState == NullabilityState.Nullable)
        {
            return name + "?";
        }

        return name;
    }

    public static string FormatFieldType(FieldInfo field, NullabilityInfoContext nullCtx)
    {
        NullabilityInfo nullInfo = nullCtx.Create(field);
        return FormatType(field.FieldType, nullInfo);
    }

    public static string FormatPropertyType(PropertyInfo property, NullabilityInfoContext nullCtx)
    {
        NullabilityInfo nullInfo = nullCtx.Create(property);
        return FormatType(property.PropertyType, nullInfo);
    }

    public static string FormatPropertyAccessors(PropertyInfo property)
    {
        bool hasGet = property.GetMethod?.IsPublic == true;
        bool hasSet = property.SetMethod?.IsPublic == true;
        bool isInit = hasSet && property.SetMethod!.ReturnParameter
            .GetRequiredCustomModifiers()
            .Any(m => m.FullName == "System.Runtime.CompilerServices.IsExternalInit");

        return (hasGet, hasSet, isInit) switch
        {
            (true, true, true) => "get; init;",
            (true, true, false) => "get; set;",
            (true, false, _) => "get;",
            (false, true, true) => "init;",
            (false, true, false) => "set;",
            _ => string.Empty,
        };
    }

    public static string FormatParameterType(ParameterInfo param, NullabilityInfoContext nullCtx)
    {
        string modifier = GetParameterModifier(param);
        NullabilityInfo nullInfo = nullCtx.Create(param);
        return modifier + FormatType(param.ParameterType, nullInfo);
    }

    public static string FormatReturnType(MethodInfo method, NullabilityInfoContext nullCtx)
    {
        NullabilityInfo nullInfo = nullCtx.Create(method.ReturnParameter);
        return FormatType(method.ReturnType, nullInfo);
    }

    public static string GetParameterModifier(ParameterInfo param)
    {
        if (param.IsOut)
        {
            return "out ";
        }

        if (param.ParameterType.IsByRef)
        {
            return param.IsIn ? "in " : "ref ";
        }

        if (param.IsDefined(typeof(ParamArrayAttribute), inherit: false))
        {
            return "params ";
        }

        return string.Empty;
    }

    public static string? FormatDefaultValue(ParameterInfo param)
    {
        if (!param.HasDefaultValue)
        {
            return null;
        }

        object? value = param.DefaultValue;
        Type underlying = param.ParameterType.IsByRef ? param.ParameterType.GetElementType()! : param.ParameterType;
        if (value is null)
        {
            return underlying.IsValueType && Nullable.GetUnderlyingType(underlying) is null ? "default" : "null";
        }

        if (value is string s)
        {
            return $"\"{s.Replace("\\", "\\\\", StringComparison.Ordinal).Replace("\"", "\\\"", StringComparison.Ordinal)}\"";
        }

        if (value is bool b)
        {
            return b ? "true" : "false";
        }

        if (value is Enum)
        {
            return $"{ShortName(value.GetType())}.{value}";
        }

        if (value is char c)
        {
            return $"'{c}'";
        }

        return Convert.ToString(value, CultureInfo.InvariantCulture) ?? "default";
    }

    public static string FormatLiteralValue(object? raw) =>
        raw switch
        {
            string s => $"\"{s.Replace("\\", "\\\\", StringComparison.Ordinal).Replace("\"", "\\\"", StringComparison.Ordinal)}\"",
            null => "null",
            bool b => b ? "true" : "false",
            char c => $"'{c}'",
            _ => Convert.ToString(raw, CultureInfo.InvariantCulture) ?? string.Empty,
        };

    public static string FormatGenericConstraints(Type typeParam)
    {
        var constraints = new List<string>();
        GenericParameterAttributes attrs = typeParam.GenericParameterAttributes;
        bool hasUnmanaged = typeParam.GetCustomAttributesData()
            .Any(a => a.AttributeType.FullName == "System.Runtime.CompilerServices.IsUnmanagedAttribute");

        bool isStruct = (attrs & GenericParameterAttributes.NotNullableValueTypeConstraint) != 0;
        bool isClass = (attrs & GenericParameterAttributes.ReferenceTypeConstraint) != 0;
        bool hasNew = (attrs & GenericParameterAttributes.DefaultConstructorConstraint) != 0 && !isStruct;

        if (hasUnmanaged)
        {
            constraints.Add("unmanaged");
        }
        else if (isStruct)
        {
            constraints.Add("struct");
        }
        else if (isClass)
        {
            bool nullableRef = HasNullableFlag(typeParam, expected: 2);
            constraints.Add(nullableRef ? "class?" : "class");
        }

        Type[] typeConstraints =
        [
            .. typeParam.GetGenericParameterConstraints().Where(t => t != typeof(ValueType) && t != typeof(object)),
        ];
        foreach (Type tc in typeConstraints)
        {
            constraints.Add(FormatType(tc));
        }

        if (!isStruct && !isClass && !hasUnmanaged && typeConstraints.Length == 0 && HasNullableFlag(typeParam, expected: 1))
        {
            constraints.Add("notnull");
        }

        if (hasNew)
        {
            constraints.Add("new()");
        }

        return string.Join(", ", constraints);
    }

    private static bool HasNullableFlag(Type typeParam, byte expected)
    {
        byte? direct = ReadNullableByte(typeParam.GetCustomAttributesData(), "System.Runtime.CompilerServices.NullableAttribute");
        if (direct is not null)
        {
            return direct == expected;
        }

        if (typeParam.DeclaringMethod is not null)
        {
            byte? methodCtx = ReadNullableByte(
                typeParam.DeclaringMethod.GetCustomAttributesData(),
                "System.Runtime.CompilerServices.NullableContextAttribute"
            );
            if (methodCtx is not null)
            {
                return methodCtx == expected;
            }
        }

        for (Type? owner = typeParam.DeclaringType; owner is not null; owner = owner.DeclaringType)
        {
            byte? typeCtx = ReadNullableByte(
                owner.GetCustomAttributesData(),
                "System.Runtime.CompilerServices.NullableContextAttribute"
            );
            if (typeCtx is not null)
            {
                return typeCtx == expected;
            }
        }

        return false;
    }

    private static byte? ReadNullableByte(IList<CustomAttributeData> attrs, string fullName)
    {
        foreach (CustomAttributeData cad in attrs)
        {
            if (cad.AttributeType.FullName != fullName || cad.ConstructorArguments.Count != 1)
            {
                continue;
            }

            if (cad.ConstructorArguments[0].Value is byte b)
            {
                return b;
            }
        }

        return null;
    }

    public static string FormatConstructorCodeBlock(ConstructorInfo ctor, NullabilityInfoContext nullCtx)
    {
        string typeName = ShortName(ctor.DeclaringType!);
        string header = $"public {typeName}";
        string paramList = FormatParameterList(ctor.GetParameters(), nullCtx, header.Length);
        return $"{header}{paramList}";
    }

    public static string FormatMethodCodeBlock(MethodInfo method, NullabilityInfoContext nullCtx)
    {
        var modifiers = new List<string> { "public" };
        if (method.IsStatic)
        {
            modifiers.Add("static");
        }

        string ret = FormatReturnType(method, nullCtx);
        string name = method.Name;
        Type[] genArgs = method.IsGenericMethodDefinition ? method.GetGenericArguments() : [];
        if (genArgs.Length > 0)
        {
            name += $"<{string.Join(", ", genArgs.Select(g => g.Name))}>";
        }

        string header = $"{string.Join(" ", modifiers)} {ret} {name}";
        string paramList = FormatParameterList(method.GetParameters(), nullCtx, header.Length);
        var lines = new List<string> { $"{header}{paramList}" };

        foreach (Type gp in genArgs)
        {
            string constraints = FormatGenericConstraints(gp);
            if (constraints.Length > 0)
            {
                lines.Add($"    where {gp.Name} : {constraints}");
            }
        }

        return string.Join("\n", lines);
    }

    private static string FormatParameterList(ParameterInfo[] parameters, NullabilityInfoContext nullCtx, int headerLength)
    {
        if (parameters.Length == 0)
        {
            return "()";
        }

        var items = new string[parameters.Length];
        for (int i = 0; i < parameters.Length; i++)
        {
            ParameterInfo p = parameters[i];
            string pType = FormatParameterType(p, nullCtx);
            string pName = p.Name ?? $"arg{i}";
            string? def = FormatDefaultValue(p);
            items[i] = def is not null ? $"{pType} {pName} = {def}" : $"{pType} {pName}";
        }

        int singleLineLength = headerLength + 2 + string.Join(", ", items).Length;
        if (parameters.Length >= 3 || singleLineLength > 72)
        {
            return "(\n    " + string.Join(",\n    ", items) + "\n)";
        }

        return $"({string.Join(", ", items)})";
    }
}
