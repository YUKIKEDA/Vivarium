using System.Reflection;
using System.Text;
using System.Text.RegularExpressions;
using System.Xml.Linq;

namespace Vivarium.ApiDocGenerator;

internal sealed record XmlMemberDoc(
    string Summary,
    string Remarks,
    string Value,
    Dictionary<string, string> TypeParams,
    Dictionary<string, string> Params,
    string Returns,
    List<(string ExceptionType, string Description)> Exceptions,
    bool HasInheritDoc
)
{
    public static XmlMemberDoc Empty { get; } = new(
        Summary: string.Empty,
        Remarks: string.Empty,
        Value: string.Empty,
        TypeParams: new Dictionary<string, string>(StringComparer.Ordinal),
        Params: new Dictionary<string, string>(StringComparer.Ordinal),
        Returns: string.Empty,
        Exceptions: [],
        HasInheritDoc: false
    );
}

internal sealed partial class XmlDocModel
{
    private readonly Dictionary<string, XElement> _rawMembers = new(StringComparer.Ordinal);

    public XmlDocModel(IEnumerable<Assembly> assemblies)
    {
        foreach (Assembly assembly in assemblies)
        {
            string assemblyName = assembly.GetName().Name ?? string.Empty;
            string? xmlPath = FindXmlPath(assembly, assemblyName);
            if (xmlPath is null)
            {
                throw new FileNotFoundException(
                    $"Could not locate XML documentation file '{assemblyName}.xml' for assembly '{assembly.FullName}'."
                );
            }

            XDocument document = XDocument.Load(xmlPath);
            foreach (XElement member in document.Descendants("member"))
            {
                string? name = (string?)member.Attribute("name");
                if (!string.IsNullOrEmpty(name))
                {
                    _rawMembers[name] = member;
                }
            }
        }
    }

    public XmlMemberDoc GetTypeDoc(Type type, Func<string, string> crefRenderer) =>
        ParseElement(GetRaw($"T:{GetXmlTypeName(type)}"), crefRenderer);

    public XmlMemberDoc GetFieldDoc(FieldInfo field, Func<string, string> crefRenderer) =>
        ParseElement(GetRaw($"F:{GetXmlTypeName(field.DeclaringType!)}.{field.Name}"), crefRenderer);

    public XmlMemberDoc GetPropertyDoc(PropertyInfo property, Func<string, string> crefRenderer)
    {
        string id = $"P:{GetXmlTypeName(property.DeclaringType!)}.{property.Name}";
        ParameterInfo[] indexParams = property.GetIndexParameters();
        if (indexParams.Length > 0)
        {
            id += $"({string.Join(",", indexParams.Select(p => FormatXmlTypeRef(p.ParameterType)))})";
        }

        XmlMemberDoc doc = ParseElement(GetRaw(id), crefRenderer);
        if (doc.HasInheritDoc && doc.Summary.Length == 0 && property.DeclaringType is not null)
        {
            XmlMemberDoc? inherited = FindInheritedPropertyDoc(property, crefRenderer);
            if (inherited is not null)
            {
                doc = MergeInherited(doc, inherited);
            }
        }

        // Propagate positional record <param name="PropName"> from T: element when P: summary is missing.
        if (doc.Summary.Length == 0 && property.DeclaringType is not null)
        {
            XmlMemberDoc typeDoc = GetTypeDoc(property.DeclaringType, crefRenderer);
            if (typeDoc.Params.TryGetValue(property.Name, out string? paramDesc) && paramDesc.Length > 0)
            {
                doc = doc with { Summary = paramDesc };
            }
        }

        return doc;
    }

    public XmlMemberDoc GetConstructorDoc(ConstructorInfo ctor, Func<string, string> crefRenderer)
    {
        string id = $"M:{GetXmlTypeName(ctor.DeclaringType!)}.#ctor";
        ParameterInfo[] parameters = ctor.GetParameters();
        if (parameters.Length > 0)
        {
            id += $"({string.Join(",", parameters.Select(p => FormatXmlTypeRef(p.ParameterType)))})";
        }

        XmlMemberDoc doc = ParseElement(GetRaw(id), crefRenderer);
        if (ctor.DeclaringType is not null)
        {
            XmlMemberDoc typeDoc = GetTypeDoc(ctor.DeclaringType, crefRenderer);
            if (typeDoc.Params.Count > 0)
            {
                var mergedParams = new Dictionary<string, string>(doc.Params, StringComparer.Ordinal);
                foreach ((string k, string v) in typeDoc.Params)
                {
                    mergedParams.TryAdd(k, v);
                }

                doc = doc with { Params = mergedParams };
            }
        }

        return doc;
    }

    public XmlMemberDoc GetMethodDoc(MethodInfo method, Func<string, string> crefRenderer)
    {
        string id = BuildMethodXmlId(method.DeclaringType!, method);
        XmlMemberDoc doc = ParseElement(GetRaw(id), crefRenderer);

        if (doc.HasInheritDoc && doc.Summary.Length == 0)
        {
            XmlMemberDoc? inherited = FindInheritedMethodDoc(method, crefRenderer);
            if (inherited is not null)
            {
                doc = MergeInherited(doc, inherited);
            }
            else
            {
                doc = ApplyBclInheritDocFallback(method, doc);
            }
        }

        return doc;
    }

    private XmlMemberDoc? FindInheritedPropertyDoc(PropertyInfo property, Func<string, string> crefRenderer)
    {
        Type declaring = property.DeclaringType!;
        foreach (Type iface in declaring.GetInterfaces())
        {
            PropertyInfo? ifaceProp = iface.GetProperty(property.Name);
            if (ifaceProp is null)
            {
                continue;
            }

            string id = $"P:{GetXmlTypeName(iface)}.{ifaceProp.Name}";
            XmlMemberDoc doc = ParseElement(GetRaw(id), crefRenderer);
            if (doc.Summary.Length > 0)
            {
                return doc;
            }
        }

        for (Type? bt = declaring.BaseType; bt is not null && bt != typeof(object); bt = bt.BaseType)
        {
            PropertyInfo? baseProp = bt.GetProperty(property.Name, BindingFlags.Public | BindingFlags.Instance | BindingFlags.DeclaredOnly);
            if (baseProp is null)
            {
                continue;
            }

            string id = $"P:{GetXmlTypeName(bt)}.{baseProp.Name}";
            XmlMemberDoc doc = ParseElement(GetRaw(id), crefRenderer);
            if (doc.Summary.Length > 0)
            {
                return doc;
            }
        }

        return null;
    }

    private XmlMemberDoc? FindInheritedMethodDoc(MethodInfo method, Func<string, string> crefRenderer)
    {
        Type declaring = method.DeclaringType!;
        ParameterInfo[] targetParams = method.GetParameters();

        foreach (Type iface in declaring.GetInterfaces())
        {
            InterfaceMapping map = declaring.GetInterfaceMap(iface);
            for (int i = 0; i < map.TargetMethods.Length; i++)
            {
                if (map.TargetMethods[i] != method)
                {
                    continue;
                }

                MethodInfo ifaceMethod = map.InterfaceMethods[i];
                string id = BuildMethodXmlId(iface, ifaceMethod);
                XmlMemberDoc doc = ParseElement(GetRaw(id), crefRenderer);
                if (doc.Summary.Length > 0)
                {
                    return doc;
                }
            }
        }

        for (Type? bt = declaring.BaseType; bt is not null && bt != typeof(object); bt = bt.BaseType)
        {
            foreach (MethodInfo candidate in bt.GetMethods(BindingFlags.Public | BindingFlags.Instance | BindingFlags.DeclaredOnly))
            {
                if (candidate.Name != method.Name)
                {
                    continue;
                }

                ParameterInfo[] cParams = candidate.GetParameters();
                if (cParams.Length != targetParams.Length)
                {
                    continue;
                }

                string id = BuildMethodXmlId(bt, candidate);
                XmlMemberDoc doc = ParseElement(GetRaw(id), crefRenderer);
                if (doc.Summary.Length > 0)
                {
                    return doc;
                }
            }
        }

        return null;
    }

    private static XmlMemberDoc ApplyBclInheritDocFallback(MethodInfo method, XmlMemberDoc doc)
    {
        ParameterInfo[] parameters = method.GetParameters();
        if (method.Name == "Dispose" && parameters.Length == 0 && method.ReturnType == typeof(void))
        {
            return doc with { Summary = "Releases all resources used by this instance." };
        }

        if (method.Name == "DisposeAsync" && parameters.Length == 0 && method.ReturnType == typeof(ValueTask))
        {
            return doc with { Summary = "Asynchronously releases resources used by this instance." };
        }

        return doc;
    }

    private static XmlMemberDoc MergeInherited(XmlMemberDoc current, XmlMemberDoc inherited)
    {
        var tparams = new Dictionary<string, string>(inherited.TypeParams, StringComparer.Ordinal);
        foreach ((string k, string v) in current.TypeParams)
        {
            tparams[k] = v;
        }

        var paramsMap = new Dictionary<string, string>(inherited.Params, StringComparer.Ordinal);
        foreach ((string k, string v) in current.Params)
        {
            paramsMap[k] = v;
        }

        var exceptions = current.Exceptions.Count > 0 ? current.Exceptions : inherited.Exceptions;
        return new XmlMemberDoc(
            Summary: current.Summary.Length > 0 ? current.Summary : inherited.Summary,
            Remarks: current.Remarks.Length > 0 ? current.Remarks : inherited.Remarks,
            Value: current.Value.Length > 0 ? current.Value : inherited.Value,
            TypeParams: tparams,
            Params: paramsMap,
            Returns: current.Returns.Length > 0 ? current.Returns : inherited.Returns,
            Exceptions: exceptions,
            HasInheritDoc: current.HasInheritDoc
        );
    }

    private XElement? GetRaw(string id) => _rawMembers.TryGetValue(id, out XElement? el) ? el : null;

    private static string BuildMethodXmlId(Type owner, MethodInfo method)
    {
        string id = $"M:{GetXmlTypeName(owner)}.{method.Name}";
        if (method.IsGenericMethodDefinition)
        {
            id += $"``{method.GetGenericArguments().Length}";
        }

        ParameterInfo[] parameters = method.GetParameters();
        if (parameters.Length > 0)
        {
            id += $"({string.Join(",", parameters.Select(p => FormatXmlTypeRef(p.ParameterType)))})";
        }

        return id;
    }

    private static string? FindXmlPath(Assembly assembly, string assemblyName)
    {
        string baseCandidate = Path.Combine(AppContext.BaseDirectory, assemblyName + ".xml");
        if (File.Exists(baseCandidate))
        {
            return baseCandidate;
        }

        if (!string.IsNullOrEmpty(assembly.Location))
        {
            string sibling = Path.ChangeExtension(assembly.Location, ".xml");
            if (File.Exists(sibling))
            {
                return sibling;
            }
        }

        return null;
    }

    private static string GetXmlTypeName(Type type)
    {
        Type target = type.IsGenericType && !type.IsGenericTypeDefinition ? type.GetGenericTypeDefinition() : type;
        return (target.FullName ?? target.Name).Replace('+', '.');
    }

    private static string FormatXmlTypeRef(Type type)
    {
        if (type.IsByRef)
        {
            return FormatXmlTypeRef(type.GetElementType()!) + "@";
        }

        if (type.IsPointer)
        {
            return FormatXmlTypeRef(type.GetElementType()!) + "*";
        }

        if (type.IsArray)
        {
            int rank = type.GetArrayRank();
            string suffix = rank == 1 ? "[]" : "[" + string.Join(",", Enumerable.Repeat("0:", rank)) + "]";
            return FormatXmlTypeRef(type.GetElementType()!) + suffix;
        }

        if (type.IsGenericParameter)
        {
            return type.DeclaringMethod is not null ? $"``{type.GenericParameterPosition}" : $"`{type.GenericParameterPosition}";
        }

        if (type.IsGenericType)
        {
            Type definition = type.GetGenericTypeDefinition();
            string fullName = (definition.FullName ?? definition.Name).Replace('+', '.');
            int tickIndex = fullName.IndexOf('`');
            if (tickIndex >= 0)
            {
                fullName = fullName[..tickIndex];
            }

            fullName = GenericAritySegment().Replace(fullName, string.Empty);
            string args = string.Join(",", type.GetGenericArguments().Select(FormatXmlTypeRef));
            return $"{fullName}{{{args}}}";
        }

        return (type.FullName ?? type.Name).Replace('+', '.');
    }

    private static XmlMemberDoc ParseElement(XElement? member, Func<string, string> crefRenderer)
    {
        if (member is null)
        {
            return XmlMemberDoc.Empty;
        }

        string summary = RenderBlockElement(member.Element("summary"), crefRenderer);
        string remarks = RenderBlockElement(member.Element("remarks"), crefRenderer);
        string value = RenderInlineElement(member.Element("value"), crefRenderer);
        string returns = RenderInlineElement(member.Element("returns"), crefRenderer);

        var tparams = new Dictionary<string, string>(StringComparer.Ordinal);
        foreach (XElement tp in member.Elements("typeparam"))
        {
            string? name = (string?)tp.Attribute("name");
            if (!string.IsNullOrEmpty(name))
            {
                tparams[name] = RenderInlineElement(tp, crefRenderer);
            }
        }

        var paramsMap = new Dictionary<string, string>(StringComparer.Ordinal);
        foreach (XElement p in member.Elements("param"))
        {
            string? name = (string?)p.Attribute("name");
            if (!string.IsNullOrEmpty(name))
            {
                paramsMap[name] = RenderInlineElement(p, crefRenderer);
            }
        }

        var exceptions = new List<(string, string)>();
        foreach (XElement ex in member.Elements("exception"))
        {
            string? cref = (string?)ex.Attribute("cref");
            if (!string.IsNullOrEmpty(cref))
            {
                exceptions.Add((FormatCrefShortName(cref), RenderInlineElement(ex, crefRenderer)));
            }
        }

        bool hasInheritDoc = member.Element("inheritdoc") is not null;
        return new XmlMemberDoc(summary, remarks, value, tparams, paramsMap, returns, exceptions, hasInheritDoc);
    }

    private static string RenderBlockElement(XElement? element, Func<string, string> crefRenderer)
    {
        if (element is null)
        {
            return string.Empty;
        }

        var blocks = new List<string>();
        var current = new StringBuilder();

        void FlushCurrent()
        {
            string collapsed = CollapseWhitespace(current.ToString());
            if (collapsed.Length > 0)
            {
                blocks.Add(collapsed);
            }

            current.Clear();
        }

        foreach (XNode node in element.Nodes())
        {
            if (node is XElement child && child.Name.LocalName is "para" or "list" or "code")
            {
                FlushCurrent();
                switch (child.Name.LocalName)
                {
                    case "para":
                        string paraText = RenderBlockElement(child, crefRenderer);
                        if (paraText.Length > 0)
                        {
                            blocks.Add(paraText);
                        }

                        break;
                    case "list":
                        var items = child.Elements("item")
                            .Select(item => $"- {RenderInlineElement(item, crefRenderer)}")
                            .ToList();
                        if (items.Count > 0)
                        {
                            blocks.Add(string.Join("\n", items));
                        }

                        break;
                    case "code":
                        string code = child.Value.Trim('\r', '\n');
                        blocks.Add($"```csharp\n{code}\n```");
                        break;
                }
            }
            else
            {
                current.Append(RenderInlineNode(node, crefRenderer));
            }
        }

        FlushCurrent();
        return string.Join("\n\n", blocks);
    }

    private static string RenderInlineElement(XElement? element, Func<string, string> crefRenderer)
    {
        if (element is null)
        {
            return string.Empty;
        }

        var sb = new StringBuilder();
        foreach (XNode node in element.Nodes())
        {
            sb.Append(RenderInlineNode(node, crefRenderer));
        }

        return CollapseWhitespace(sb.ToString());
    }

    private static string RenderInlineNode(XNode node, Func<string, string> crefRenderer) =>
        node switch
        {
            XText text => EscapeMdxProse(text.Value),
            XElement el => el.Name.LocalName switch
            {
                "c" => WrapInlineCode(el.Value.Trim()),
                "code" => WrapInlineCode(CollapseWhitespace(el.Value)),
                "paramref" => WrapInlineCode((string?)el.Attribute("name") ?? el.Value.Trim()),
                "typeparamref" => WrapInlineCode((string?)el.Attribute("name") ?? el.Value.Trim()),
                "see" or "seealso" => RenderSee(el, crefRenderer),
                "para" => " " + RenderInlineElement(el, crefRenderer) + " ",
                _ => RenderInlineElement(el, crefRenderer),
            },
            _ => string.Empty,
        };

    private static string RenderSee(XElement el, Func<string, string> crefRenderer)
    {
        string? langword = (string?)el.Attribute("langword");
        if (!string.IsNullOrEmpty(langword))
        {
            return WrapInlineCode(langword);
        }

        string? href = (string?)el.Attribute("href");
        if (!string.IsNullOrEmpty(href))
        {
            string label = el.Value.Trim();
            return label.Length > 0 ? $"[{EscapeMdxProse(label)}]({href})" : href;
        }

        string? cref = (string?)el.Attribute("cref");
        if (!string.IsNullOrEmpty(cref))
        {
            return crefRenderer(cref);
        }

        string inner = el.Value.Trim();
        return inner.Length > 0 ? WrapInlineCode(inner) : string.Empty;
    }

    public static string FormatCrefShortName(string cref)
    {
        string value = cref;
        if (value.Length > 2 && value[1] == ':')
        {
            value = value[2..];
        }

        int parenIndex = value.IndexOf('(');
        if (parenIndex >= 0)
        {
            value = value[..parenIndex];
        }

        value = value.Replace('+', '.');
        value = GenericAritySegment().Replace(value, string.Empty);
        value = value.Replace(".#ctor", string.Empty, StringComparison.Ordinal);

        string[] parts = value.Split('.', StringSplitOptions.RemoveEmptyEntries);
        if (parts.Length == 0)
        {
            return cref;
        }

        if (
            cref.StartsWith("M:", StringComparison.Ordinal)
            || cref.StartsWith("P:", StringComparison.Ordinal)
            || cref.StartsWith("F:", StringComparison.Ordinal)
            || cref.StartsWith("E:", StringComparison.Ordinal)
        )
        {
            return parts.Length >= 2 ? $"{parts[^2]}.{parts[^1]}" : parts[^1];
        }

        return parts[^1];
    }

    public static string WrapInlineCode(string text)
    {
        if (text.Length == 0)
        {
            return string.Empty;
        }

        return text.Contains('`') ? $"`` {text} ``" : $"`{text}`";
    }

    public static string EscapeMdxProse(string text) =>
        text.Replace("<", "&lt;", StringComparison.Ordinal)
            .Replace(">", "&gt;", StringComparison.Ordinal)
            .Replace("{", "&#123;", StringComparison.Ordinal)
            .Replace("}", "&#125;", StringComparison.Ordinal);

    public static string EscapeTableCell(string text) =>
        CollapseWhitespace(text).Replace("|", "\\|", StringComparison.Ordinal);

    private static string CollapseWhitespace(string text) => Whitespace().Replace(text, " ").Trim();

    [GeneratedRegex(@"``?\d+")]
    private static partial Regex GenericAritySegment();

    [GeneratedRegex(@"\s+")]
    private static partial Regex Whitespace();
}
