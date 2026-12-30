using System.Collections.Immutable;
using System.Globalization;
using System.Xml.Linq;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Microsoft.CodeAnalysis.CSharp.Syntax;

namespace Vivarium.Generator;

/// <summary>Extracts a validated <see cref="ContractModel"/> from a Roslyn contract type symbol.</summary>
internal sealed class ContractExtractor
{
    /// <summary>Metadata name of the contract class attribute.</summary>
    internal const string ContractAttr = "Vivarium.VivariumContractAttribute";
    /// <summary>Metadata name of the command method attribute.</summary>
    private const string CommandAttr = "Vivarium.VivariumCommandAttribute";
    /// <summary>Metadata name of the query method attribute.</summary>
    private const string QueryAttr = "Vivarium.VivariumQueryAttribute";
    /// <summary>Metadata name of the event class attribute.</summary>
    private const string EventAttr = "Vivarium.VivariumEventAttribute";
    /// <summary>Metadata name of the discriminated union marker attribute.</summary>
    private const string UnionAttr = "Vivarium.VivariumUnionAttribute";
    /// <summary>Metadata name of the variant tag override attribute.</summary>
    private const string VariantAttr = "Vivarium.VivariumVariantAttribute";
    /// <summary>Metadata name of the property/parameter wire-name override attribute.</summary>
    private const string PropertyAttr = "Vivarium.VivariumPropertyAttribute";

    /// <summary>Collected diagnostics emitted during extraction.</summary>
    private readonly List<Diagnostic> _diagnostics = [];
    /// <summary>Resulting normalized contract model populated during traversal.</summary>
    private readonly ContractModel _model = new();
    /// <summary>Tracks already-visited named types by symbol identity to avoid duplicates.</summary>
    private readonly Dictionary<INamedTypeSymbol, TypeRef> _visitedTypes = new(SymbolEqualityComparer.Default);
    /// <summary>Tracks active IR type names to detect collisions across enums, structs, and unions.</summary>
    private readonly HashSet<string> _usedIrNames = new(StringComparer.Ordinal);

    /// <summary>Initializes a new contract metadata extractor.</summary>
    internal ContractExtractor()
    {
    }

    /// <summary>Extracts contract metadata from <paramref name="contractSymbol"/>.</summary>
    /// <param name="contractSymbol">Annotated contract class symbol.</param>
    /// <param name="syntax">Primary declaration syntax node for diagnostic locations.</param>
    /// <returns>Tuple of the extracted model (or null on fatal error) and collected diagnostics.</returns>
    internal (ContractModel? Model, ImmutableArray<Diagnostic> Diagnostics) Extract(
        INamedTypeSymbol contractSymbol,
        SyntaxNode syntax)
    {
        var location = syntax.GetLocation();
        var contractData = FindAttr(contractSymbol, ContractAttr);
        if (contractData is null || contractData.ConstructorArguments.Length < 1)
        {
            return (null, _diagnostics.ToImmutableArray());
        }

        if (syntax is ClassDeclarationSyntax cls && !cls.Modifiers.Any(SyntaxKind.PartialKeyword))
        {
            _diagnostics.Add(Diagnostic.Create(Diagnostics.MustBePartial, location, contractSymbol.Name));
            return (null, _diagnostics.ToImmutableArray());
        }
        if (contractSymbol.ContainingType is not null || contractSymbol.IsGenericType)
        {
            _diagnostics.Add(Diagnostic.Create(
                Diagnostics.InvalidContractMetadata,
                location,
                contractSymbol.Name,
                "contract class must be a non-generic top-level partial class"));
            return (null, _diagnostics.ToImmutableArray());
        }

        string packageName = contractData.ConstructorArguments[0].Value as string ?? string.Empty;
        string? envPrefixArg = GetNamedString(contractData, "EnvPrefix");
        string? appFolderArg = GetNamedString(contractData, "AppFolder");
        string envPrefix = string.IsNullOrEmpty(envPrefixArg) ? packageName.ToUpperInvariant() : envPrefixArg!;
        string appFolder = string.IsNullOrEmpty(appFolderArg) ? SchemaHelpers.ToPascalCase(packageName) : appFolderArg!;

        if (!SchemaHelpers.IsValidPackageName(packageName))
        {
            _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidContractMetadata, location, contractSymbol.Name, $"invalid packageName '{packageName}'"));
            return (null, _diagnostics.ToImmutableArray());
        }
        if (!SchemaHelpers.IsValidEnvPrefix(envPrefix))
        {
            _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidContractMetadata, location, contractSymbol.Name, $"invalid envPrefix '{envPrefix}'"));
            return (null, _diagnostics.ToImmutableArray());
        }
        if (!SchemaHelpers.IsValidAppFolder(appFolder))
        {
            _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidContractMetadata, location, contractSymbol.Name, $"invalid appFolder '{appFolder}'"));
            return (null, _diagnostics.ToImmutableArray());
        }

        _model.Namespace = contractSymbol.ContainingNamespace.IsGlobalNamespace
            ? string.Empty
            : contractSymbol.ContainingNamespace.ToDisplayString();
        _model.TypeName = contractSymbol.Name;
        _model.Accessibility = SyntaxFacts.GetText(contractSymbol.DeclaredAccessibility);
        _model.PackageName = packageName;
        _model.EnvPrefix = envPrefix;
        _model.AppFolder = appFolder;

        var seenEvents = new HashSet<string>(StringComparer.Ordinal);
        var seenEventConsts = new HashSet<string>(StringComparer.Ordinal);
        foreach (var attr in contractSymbol.GetAttributes())
        {
            if (attr.AttributeClass?.ToDisplayString() != EventAttr || attr.ConstructorArguments.Length < 2)
            {
                continue;
            }
            string topic = attr.ConstructorArguments[0].Value as string ?? string.Empty;
            var payloadSym = attr.ConstructorArguments[1].Value as ITypeSymbol;
            if (!TrySplitWireName(topic, location, contractSymbol.Name, seenEvents, out string evNs, out string evName))
            {
                continue;
            }
            string eventPascal = SchemaHelpers.ToPascalCase(topic);
            if (!seenEventConsts.Add(eventPascal))
            {
                _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidWireName, location, topic, contractSymbol.Name, $"generated event identifier '{eventPascal}' collides with another event"));
                continue;
            }
            if (payloadSym is null)
            {
                _diagnostics.Add(Diagnostic.Create(Diagnostics.UnsupportedType, location, "null", topic, "event payload type is missing"));
                continue;
            }
            var payloadType = MapType(payloadSym, location, topic, inOption: false);
            if (payloadType is null)
            {
                continue;
            }
            _model.Events.Add(new EventModel
            {
                Topic = topic,
                Namespace = evNs,
                Name = evName,
                Summary = GetNamedString(attr, "Summary"),
                PayloadType = payloadType,
            });
        }

        var seenMethods = new HashSet<string>(StringComparer.Ordinal);
        foreach (var member in contractSymbol.GetMembers().OfType<IMethodSymbol>())
        {
            var cmdAttr = FindAttr(member, CommandAttr);
            var qryAttr = FindAttr(member, QueryAttr);
            if (cmdAttr is null && qryAttr is null)
            {
                continue;
            }
            var mLoc = member.Locations.FirstOrDefault() ?? location;
            if (cmdAttr is not null && qryAttr is not null)
            {
                _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidWireName, mLoc, member.Name, contractSymbol.Name, "method cannot declare both [VivariumCommand] and [VivariumQuery]"));
                continue;
            }
            if (member.IsStatic || member.IsGenericMethod)
            {
                _diagnostics.Add(Diagnostic.Create(Diagnostics.UnsupportedType, mLoc, member.Name, contractSymbol.Name, "RPC handler method must be a non-static, non-generic instance method"));
                continue;
            }
            bool isQuery = qryAttr is not null;
            var activeAttr = isQuery ? qryAttr! : cmdAttr!;

            string? explicitWire = activeAttr.ConstructorArguments.Length >= 1
                ? activeAttr.ConstructorArguments[0].Value as string
                : null;
            string wireName = string.IsNullOrEmpty(explicitWire)
                ? SchemaHelpers.ToSnakeCase(StripAsyncSuffix(member.Name))
                : explicitWire!;

            if (!TrySplitWireName(wireName, mLoc, member.Name, seenMethods, out string mNs, out string mName))
            {
                continue;
            }

            var (retShape, retSym) = ClassifyReturn(member.ReturnType);
            TypeRef? retRef = null;
            if (retSym is not null)
            {
                retRef = MapType(retSym, mLoc, $"{wireName} return", inOption: false);
            }
            else if (isQuery)
            {
                _diagnostics.Add(Diagnostic.Create(Diagnostics.VoidQuery, mLoc, member.Name));
                continue;
            }

            string? errorTypeName = null;
            TypeRef? errorTypeRef = null;
            var throwsSym = GetNamedType(activeAttr, "Throws");
            if (throwsSym is not null)
            {
                errorTypeRef = MapType(throwsSym, mLoc, $"{wireName} Throws", inOption: false);
                if (errorTypeRef is null || errorTypeRef.Kind is not (TypeKind.Struct or TypeKind.Union))
                {
                    _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidThrowsType, mLoc, throwsSym.ToDisplayString(), member.Name));
                }
                else
                {
                    errorTypeName = errorTypeRef.Name;
                }
            }

            var (summary, paramDocs) = ParseXmlDocs(member);
            var methodModel = new MethodModel
            {
                WireName = wireName,
                Namespace = mNs,
                Name = mName,
                IsQuery = isQuery,
                CsMethodName = member.Name,
                Summary = summary,
                HasContextParam = member.Parameters.Length > 0
                    && member.Parameters[0].Type.ToDisplayString() == "Vivarium.VivariumRequestContext",
                HasCancellationParam = member.Parameters.Length > 0
                    && member.Parameters[member.Parameters.Length - 1].Type.ToDisplayString() == "System.Threading.CancellationToken",
                ReturnShape = retShape,
                ReturnType = retRef,
                ErrorTypeName = errorTypeName,
                ErrorType = errorTypeRef,
            };

            int start = methodModel.HasContextParam ? 1 : 0;
            int end = methodModel.HasCancellationParam ? member.Parameters.Length - 1 : member.Parameters.Length;
            var seenParams = new HashSet<string>(StringComparer.Ordinal);
            for (int i = start; i < end; i++)
            {
                var p = member.Parameters[i];
                var pLoc = p.Locations.FirstOrDefault() ?? mLoc;
                var pType = MapType(p.Type, pLoc, $"{wireName}.{p.Name}", inOption: false);
                if (pType is null)
                {
                    continue;
                }
                string wireParam = GetNamedOrCtorString(FindAttr(p, PropertyAttr)) ?? SchemaHelpers.ToSnakeCase(p.Name);
                if (!seenParams.Add(wireParam))
                {
                    _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidWireName, pLoc, wireParam, member.Name, "duplicate parameter wire name"));
                    continue;
                }
                var defModel = p.HasExplicitDefaultValue
                    ? ExtractDefaultValue(p, pType, pLoc)
                    : null;
                paramDocs.TryGetValue(p.Name, out string? pDoc);
                methodModel.Params.Add(new FieldModel
                {
                    WireName = wireParam,
                    CsName = p.Name,
                    Type = pType,
                    Default = defModel,
                    Summary = pDoc,
                });
            }
            _model.Methods.Add(methodModel);
        }

        DetectValueTypeCycles(location);

        // Preserve compilation error safety by rejecting contracts that hit any diagnostic.
        if (_diagnostics.Count > 0)
        {
            return (null, _diagnostics.ToImmutableArray());
        }
        return (_model, ImmutableArray<Diagnostic>.Empty);
    }

    /// <summary>Detects cyclic struct/union value references without <c>List</c> or <c>Map</c> indirection.</summary>
    /// <param name="fallbackLocation">Diagnostic location reported when a cycle is detected.</param>
    private void DetectValueTypeCycles(Location fallbackLocation)
    {
        var structMap = _model.Structs.ToDictionary(s => s.Name, s => s, StringComparer.Ordinal);
        var unionMap = _model.Unions.ToDictionary(u => u.Name, u => u, StringComparer.Ordinal);
        // 0 = unvisited, 1 = visiting (on active DFS stack), 2 = verified acyclic.
        var state = new Dictionary<string, int>(StringComparer.Ordinal);

        void VisitType(TypeRef ty, string owner)
        {
            switch (ty.Kind)
            {
                case TypeKind.Option when ty.Inner is not null:
                    VisitType(ty.Inner, owner);
                    break;
                case TypeKind.Struct when ty.Name is not null:
                    VisitNode(ty.Name);
                    break;
                case TypeKind.Union when ty.Name is not null:
                    VisitNode(ty.Name);
                    break;
            }
        }

        void VisitNode(string name)
        {
            if (state.TryGetValue(name, out int cur))
            {
                if (cur == 1)
                {
                    _diagnostics.Add(Diagnostic.Create(
                        Diagnostics.UnsupportedType,
                        fallbackLocation,
                        name,
                        name,
                        "value-type cycle without List/Map indirection is not allowed"));
                }
                return;
            }
            state[name] = 1;
            if (structMap.TryGetValue(name, out var s))
            {
                foreach (var f in s.Fields)
                {
                    VisitType(f.Type, name);
                }
            }
            else if (unionMap.TryGetValue(name, out var u))
            {
                foreach (var v in u.Variants)
                {
                    foreach (var f in v.Fields)
                    {
                        VisitType(f.Type, name);
                    }
                }
            }
            state[name] = 2;
        }

        foreach (var s in _model.Structs)
        {
            VisitNode(s.Name);
        }
        foreach (var u in _model.Unions)
        {
            VisitNode(u.Name);
        }
    }

    /// <summary>Validates and splits a wire name into optional namespace and local identifier.</summary>
    /// <param name="wireName">Candidate wire name (<c>"ns.name"</c> or <c>"name"</c>).</param>
    /// <param name="location">Diagnostic location for reporting failures.</param>
    /// <param name="owner">Owning C# symbol name for diagnostics.</param>
    /// <param name="seen">Set tracking duplicate names within the same category.</param>
    /// <param name="ns">Extracted namespace segment, or empty.</param>
    /// <param name="local">Extracted local identifier segment.</param>
    /// <returns>True when the wire name is valid and unique.</returns>
    private bool TrySplitWireName(
        string wireName,
        Location location,
        string owner,
        HashSet<string> seen,
        out string ns,
        out string local)
    {
        ns = string.Empty;
        local = string.Empty;
        if (string.IsNullOrEmpty(wireName) || wireName.StartsWith("rpc.", StringComparison.Ordinal) || wireName.StartsWith("$/", StringComparison.Ordinal))
        {
            _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidWireName, location, wireName, owner, "empty or reserved prefix ('rpc.' / '$/')"));
            return false;
        }
        var parts = wireName.Split('.');
        if (parts.Length == 1)
        {
            local = parts[0];
        }
        else if (parts.Length == 2 && SchemaHelpers.IsValidIdent(parts[0]))
        {
            ns = parts[0];
            local = parts[1];
        }
        else
        {
            _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidWireName, location, wireName, owner, "expected 'name' or 'namespace.name'"));
            return false;
        }
        if (!SchemaHelpers.IsValidIdent(local))
        {
            _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidWireName, location, wireName, owner, "invalid identifier segment"));
            return false;
        }
        if (!seen.Add(wireName))
        {
            _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidWireName, location, wireName, owner, "duplicate wire name"));
            return false;
        }
        return true;
    }

    /// <summary>Maps a Roslyn <see cref="ITypeSymbol"/> to a normalized <see cref="TypeRef"/>, registering referenced DTOs.</summary>
    /// <param name="sym">Source C# type symbol.</param>
    /// <param name="location">Diagnostic location if mapping fails.</param>
    /// <param name="context">Human-readable location label for error messages.</param>
    /// <param name="inOption">True when already inside an <c>Option&lt;T&gt;</c> wrapper.</param>
    /// <returns>Mapped type reference, or null after reporting a diagnostic.</returns>
    private TypeRef? MapType(ITypeSymbol sym, Location location, string context, bool inOption)
    {
        if (sym.NullableAnnotation == NullableAnnotation.Annotated && sym.IsReferenceType)
        {
            if (inOption)
            {
                _diagnostics.Add(Diagnostic.Create(Diagnostics.UnsupportedType, location, sym.ToDisplayString(), context, "nested Option<Option<T>> is not allowed"));
                return null;
            }
            var nonNull = sym.WithNullableAnnotation(NullableAnnotation.NotAnnotated);
            var innerRef = MapType(nonNull, location, context, inOption: true);
            if (innerRef is null) return null;
            return new TypeRef
            {
                Kind = TypeKind.Option,
                Inner = innerRef,
                CsType = innerRef.CsType + "?",
                IsValueType = false,
            };
        }

        if (sym is INamedTypeSymbol named && named.OriginalDefinition.SpecialType == SpecialType.System_Nullable_T)
        {
            if (inOption)
            {
                _diagnostics.Add(Diagnostic.Create(Diagnostics.UnsupportedType, location, sym.ToDisplayString(), context, "nested Option<Option<T>> is not allowed"));
                return null;
            }
            var innerRef = MapType(named.TypeArguments[0], location, context, inOption: true);
            if (innerRef is null) return null;
            return new TypeRef
            {
                Kind = TypeKind.Option,
                Inner = innerRef,
                CsType = innerRef.CsType + "?",
                IsValueType = true,
            };
        }

        switch (sym.SpecialType)
        {
            case SpecialType.System_Boolean: return Primitive(TypeKind.Bool, "bool", true);
            case SpecialType.System_Int32: return Primitive(TypeKind.I32, "int", true);
            case SpecialType.System_Int64: return Primitive(TypeKind.I64, "long", true);
            case SpecialType.System_UInt32: return Primitive(TypeKind.U32, "uint", true);
            case SpecialType.System_UInt64: return Primitive(TypeKind.U64, "ulong", true);
            case SpecialType.System_Single: return Primitive(TypeKind.F32, "float", true);
            case SpecialType.System_Double: return Primitive(TypeKind.F64, "double", true);
            case SpecialType.System_String: return Primitive(TypeKind.String, "string", false);
        }

        if (sym is IArrayTypeSymbol arr)
        {
            if (arr.ElementType.SpecialType == SpecialType.System_Byte)
            {
                return Primitive(TypeKind.Bytes, "byte[]", false);
            }
            var elRef = MapType(arr.ElementType, location, context, inOption: false);
            if (elRef is null) return null;
            return new TypeRef
            {
                Kind = TypeKind.List,
                Inner = elRef,
                CsType = elRef.CsType + "[]",
                IsValueType = false,
            };
        }

        string fullName = sym.WithNullableAnnotation(NullableAnnotation.NotAnnotated).ToDisplayString();
        switch (fullName)
        {
            case "System.Text.Json.JsonElement":
                return Primitive(TypeKind.JsonValue, "global::System.Text.Json.JsonElement", true);
            case "Vivarium.BlobRef":
                return Primitive(TypeKind.BlobRef, "global::Vivarium.BlobRef", false);
            case "Vivarium.TensorRef":
                return Primitive(TypeKind.TensorRef, "global::Vivarium.TensorRef", false);
        }

        if (sym is INamedTypeSymbol genericNamed && genericNamed.IsGenericType)
        {
            string defName = genericNamed.OriginalDefinition.ToDisplayString();
            if (defName is "System.Collections.Generic.List<T>"
                or "System.Collections.Generic.IReadOnlyList<T>"
                or "System.Collections.Generic.IList<T>")
            {
                var elRef = MapType(genericNamed.TypeArguments[0], location, context, inOption: false);
                if (elRef is null) return null;
                string csTy = defName.Contains("IReadOnlyList")
                    ? $"global::System.Collections.Generic.IReadOnlyList<{elRef.CsType}>"
                    : defName.Contains("IList")
                        ? $"global::System.Collections.Generic.IList<{elRef.CsType}>"
                        : $"global::System.Collections.Generic.List<{elRef.CsType}>";
                return new TypeRef { Kind = TypeKind.List, Inner = elRef, CsType = csTy, IsValueType = false };
            }
            if (defName is "System.Collections.Generic.Dictionary<TKey, TValue>"
                or "System.Collections.Generic.IReadOnlyDictionary<TKey, TValue>"
                or "System.Collections.Generic.IDictionary<TKey, TValue>")
            {
                if (genericNamed.TypeArguments[0].SpecialType != SpecialType.System_String)
                {
                    _diagnostics.Add(Diagnostic.Create(Diagnostics.UnsupportedType, location, sym.ToDisplayString(), context, "map keys must be string"));
                    return null;
                }
                var valRef = MapType(genericNamed.TypeArguments[1], location, context, inOption: false);
                if (valRef is null) return null;
                string csTy = defName.Contains("IReadOnlyDictionary")
                    ? $"global::System.Collections.Generic.IReadOnlyDictionary<string, {valRef.CsType}>"
                    : defName.Contains("IDictionary")
                        ? $"global::System.Collections.Generic.IDictionary<string, {valRef.CsType}>"
                        : $"global::System.Collections.Generic.Dictionary<string, {valRef.CsType}>";
                return new TypeRef { Kind = TypeKind.Map, Inner = valRef, CsType = csTy, IsValueType = false };
            }
        }

        if (sym is INamedTypeSymbol userNamed)
        {
            if (userNamed.TypeKind == Microsoft.CodeAnalysis.TypeKind.Enum)
            {
                return RegisterEnum(userNamed, location);
            }
            if (FindAttr(userNamed, UnionAttr) is not null)
            {
                return RegisterUnion(userNamed, location);
            }
            if (userNamed.TypeKind == Microsoft.CodeAnalysis.TypeKind.Class && !userNamed.IsAbstract)
            {
                return RegisterStruct(userNamed, location);
            }
        }

        _diagnostics.Add(Diagnostic.Create(Diagnostics.UnsupportedType, location, sym.ToDisplayString(), context, "type cannot be mapped to Vivarium SchemaIr"));
        return null;
    }

    /// <summary>Registers an integer-backed C# enum into the contract model.</summary>
    /// <param name="sym">Enum type symbol.</param>
    /// <param name="location">Diagnostic location on failure.</param>
    /// <returns>Registered enum type reference, or null on invalid definition.</returns>
    private TypeRef? RegisterEnum(INamedTypeSymbol sym, Location location)
    {
        if (_visitedTypes.TryGetValue(sym, out var existing))
        {
            return existing;
        }
        if (sym.EnumUnderlyingType?.SpecialType != SpecialType.System_Int32)
        {
            _diagnostics.Add(Diagnostic.Create(Diagnostics.UnsupportedType, location, sym.ToDisplayString(), sym.Name, "Vivarium enums must use int (i32) underlying type"));
            return null;
        }
        string irName = AllocateIrName(sym.Name, location);
        string csType = sym.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat);
        var typeRef = new TypeRef
        {
            Kind = TypeKind.Enum,
            Name = irName,
            CsType = csType,
            IsValueType = true,
            CodecName = irName,
        };
        _visitedTypes[sym] = typeRef;

        var (summary, _) = ParseXmlDocs(sym);
        var model = new EnumModel { Name = irName, CsType = csType, Summary = summary };
        var seenValues = new HashSet<int>();
        foreach (var field in sym.GetMembers().OfType<IFieldSymbol>().Where(f => f.HasConstantValue))
        {
            int intVal = Convert.ToInt32(field.ConstantValue, CultureInfo.InvariantCulture);
            if (!seenValues.Add(intVal))
            {
                _diagnostics.Add(Diagnostic.Create(
                    Diagnostics.UnsupportedType,
                    field.Locations.FirstOrDefault() ?? location,
                    sym.ToDisplayString(),
                    $"{sym.Name}.{field.Name}",
                    $"duplicate enum discriminant value {intVal}"));
                continue;
            }
            var (mSum, _) = ParseXmlDocs(field);
            model.Members.Add(new EnumMemberModel
            {
                Name = field.Name,
                Value = intVal,
                Summary = mSum,
            });
        }
        if (model.Members.Count == 0)
        {
            _diagnostics.Add(Diagnostic.Create(Diagnostics.UnsupportedType, location, sym.ToDisplayString(), sym.Name, "enum must declare at least one member"));
        }
        _model.Enums.Add(model);
        return typeRef;
    }

    /// <summary>Registers a C# record or class as a normalized <see cref="StructModel"/>.</summary>
    /// <param name="sym">Struct-like class or record symbol.</param>
    /// <param name="location">Diagnostic location on failure.</param>
    /// <returns>Registered struct type reference.</returns>
    private TypeRef RegisterStruct(INamedTypeSymbol sym, Location location)
    {
        if (_visitedTypes.TryGetValue(sym, out var existing))
        {
            return existing;
        }
        string irName = AllocateIrName(sym.Name, location);
        string csType = sym.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat);
        var typeRef = new TypeRef
        {
            Kind = TypeKind.Struct,
            Name = irName,
            CsType = csType,
            IsValueType = false,
            CodecName = irName,
        };
        // Register before recursing into field types so container cycles terminate cleanly.
        _visitedTypes[sym] = typeRef;

        var (summary, _) = ParseXmlDocs(sym);
        var (useCtor, fields) = ExtractObjectFields(sym, location, forbidKind: false);
        var model = new StructModel
        {
            Name = irName,
            CsType = csType,
            CodecName = irName,
            Summary = summary,
            UseConstructor = useCtor,
        };
        model.Fields.AddRange(fields);
        _model.Structs.Add(model);
        return typeRef;
    }

    /// <summary>Registers a <c>[VivariumUnion]</c> abstract record and all of its direct sealed variants.</summary>
    /// <param name="sym">Abstract base record symbol.</param>
    /// <param name="location">Diagnostic location on failure.</param>
    /// <returns>Registered union type reference, or null on invalid hierarchy.</returns>
    private TypeRef? RegisterUnion(INamedTypeSymbol sym, Location location)
    {
        if (_visitedTypes.TryGetValue(sym, out var existing))
        {
            return existing;
        }
        if (!sym.IsAbstract)
        {
            _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidUnion, location, sym.Name, "[VivariumUnion] type must be abstract"));
            return null;
        }

        string irName = AllocateIrName(sym.Name, location);
        string csType = sym.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat);
        var typeRef = new TypeRef
        {
            Kind = TypeKind.Union,
            Name = irName,
            CsType = csType,
            IsValueType = false,
            CodecName = irName,
        };
        _visitedTypes[sym] = typeRef;

        var variantSymbols = DiscoverUnionVariants(sym);
        if (variantSymbols.Count == 0)
        {
            _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidUnion, location, sym.Name, "no direct derived variant records found"));
            return null;
        }

        var (summary, _) = ParseXmlDocs(sym);
        var model = new UnionModel
        {
            Name = irName,
            CsType = csType,
            CodecName = irName,
            Summary = summary,
        };
        var seenTags = new HashSet<string>(StringComparer.Ordinal);
        foreach (var vSym in variantSymbols)
        {
            string tag = GetNamedOrCtorString(FindAttr(vSym, VariantAttr)) ?? vSym.Name;
            if (!SchemaHelpers.IsValidIdent(tag) || !seenTags.Add(tag))
            {
                _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidUnion, location, sym.Name, $"invalid or duplicate variant tag '{tag}'"));
                continue;
            }
            var (vSum, _) = ParseXmlDocs(vSym);
            var (useCtor, fields) = ExtractObjectFields(vSym, vSym.Locations.FirstOrDefault() ?? location, forbidKind: true);
            var vModel = new VariantModel
            {
                Tag = tag,
                CsType = vSym.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat),
                Summary = vSum,
                UseConstructor = useCtor,
            };
            vModel.Fields.AddRange(fields);
            model.Variants.Add(vModel);
        }
        _model.Unions.Add(model);
        return typeRef;
    }

    /// <summary>Discovers direct sealed/concrete subtypes declared nested inside or alongside a union base record.</summary>
    /// <param name="baseSym">Base union record symbol.</param>
    /// <returns>Ordered list of direct derived variant types.</returns>
    private List<INamedTypeSymbol> DiscoverUnionVariants(INamedTypeSymbol baseSym)
    {
        var results = new List<INamedTypeSymbol>();
        var seen = new HashSet<INamedTypeSymbol>(SymbolEqualityComparer.Default);
        void Collect(INamedTypeSymbol candidate)
        {
            if (candidate.TypeKind == Microsoft.CodeAnalysis.TypeKind.Class
                && !candidate.IsAbstract
                && SymbolEqualityComparer.Default.Equals(candidate.BaseType, baseSym)
                && seen.Add(candidate))
            {
                results.Add(candidate);
            }
        }
        // Scan nested subtypes, enclosing siblings (when base is nested), and namespace siblings
        // without returning early so mixed variant layouts are all discovered.
        foreach (var nested in baseSym.GetTypeMembers())
        {
            Collect(nested);
        }
        if (baseSym.ContainingType is not null)
        {
            foreach (var sibling in baseSym.ContainingType.GetTypeMembers())
            {
                Collect(sibling);
            }
        }
        foreach (var member in baseSym.ContainingNamespace.GetTypeMembers())
        {
            Collect(member);
        }
        return results;
    }

    /// <summary>Extracts wire fields from a record primary constructor or public get/set properties.</summary>
    /// <param name="sym">Record or class symbol.</param>
    /// <param name="location">Diagnostic location on failure.</param>
    /// <param name="forbidKind">When true, rejects fields whose wire name equals <c>"kind"</c>.</param>
    /// <returns>Tuple indicating constructor initialization mode and extracted fields.</returns>
    private (bool UseCtor, List<FieldModel> Fields) ExtractObjectFields(
        INamedTypeSymbol sym,
        Location location,
        bool forbidKind)
    {
        var fields = new List<FieldModel>();
        var (classSum, paramDocs) = ParseXmlDocs(sym);
        _ = classSum;

        var primaryCtor = sym.InstanceConstructors
            .FirstOrDefault(c => c.DeclaredAccessibility == Accessibility.Public
                && !c.IsImplicitlyDeclared
                && c.Parameters.Length > 0
                && !IsCopyConstructor(c, sym));

        if (primaryCtor is not null)
        {
            var propLookup = sym.GetMembers()
                .OfType<IPropertySymbol>()
                .ToDictionary(p => p.Name, p => p, StringComparer.OrdinalIgnoreCase);

            var seenFields = new HashSet<string>(StringComparer.Ordinal);
            foreach (var p in primaryCtor.Parameters)
            {
                string propName = propLookup.TryGetValue(p.Name, out var prop) ? prop.Name : SchemaHelpers.ToPascalCase(p.Name);
                string wireName = GetNamedOrCtorString(FindAttr(p, PropertyAttr))
                    ?? (prop is not null ? GetNamedOrCtorString(FindAttr(prop, PropertyAttr)) : null)
                    ?? SchemaHelpers.ToSnakeCase(p.Name);
                if (forbidKind && wireName == "kind")
                {
                    _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidUnion, location, sym.Name, "variant field cannot be named 'kind'"));
                    continue;
                }
                if (!seenFields.Add(wireName))
                {
                    _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidWireName, p.Locations.FirstOrDefault() ?? location, wireName, sym.Name, "duplicate field wire name"));
                    continue;
                }
                var fType = MapType(p.Type, p.Locations.FirstOrDefault() ?? location, $"{sym.Name}.{p.Name}", inOption: false);
                if (fType is null) continue;
                var defModel = p.HasExplicitDefaultValue ? ExtractDefaultValue(p, fType, location) : null;
                paramDocs.TryGetValue(p.Name, out string? doc);
                fields.Add(new FieldModel
                {
                    WireName = wireName,
                    CsName = propName,
                    Type = fType,
                    Default = defModel,
                    Summary = doc,
                });
            }
            return (true, fields);
        }

        var seenProps = new HashSet<string>(StringComparer.Ordinal);
        foreach (var prop in sym.GetMembers().OfType<IPropertySymbol>())
        {
            if (prop.IsStatic || prop.DeclaredAccessibility != Accessibility.Public || prop.GetMethod is null || prop.SetMethod is null)
            {
                continue;
            }
            if (prop.Name == "EqualityContract")
            {
                continue;
            }
            string wireName = GetNamedOrCtorString(FindAttr(prop, PropertyAttr)) ?? SchemaHelpers.ToSnakeCase(prop.Name);
            if (forbidKind && wireName == "kind")
            {
                _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidUnion, location, sym.Name, "variant field cannot be named 'kind'"));
                continue;
            }
            if (!seenProps.Add(wireName))
            {
                _diagnostics.Add(Diagnostic.Create(Diagnostics.InvalidWireName, prop.Locations.FirstOrDefault() ?? location, wireName, sym.Name, "duplicate field wire name"));
                continue;
            }
            var fType = MapType(prop.Type, prop.Locations.FirstOrDefault() ?? location, $"{sym.Name}.{prop.Name}", inOption: false);
            if (fType is null) continue;
            var (pDoc, _) = ParseXmlDocs(prop);
            fields.Add(new FieldModel
            {
                WireName = wireName,
                CsName = prop.Name,
                Type = fType,
                Summary = pDoc,
            });
        }
        return (false, fields);
    }

    /// <summary>Checks whether a constructor is a C# record copy constructor (<c>T(T original)</c>).</summary>
    /// <param name="ctor">Constructor symbol.</param>
    /// <param name="owner">Declaring type symbol.</param>
    /// <returns>True if the constructor copies an instance of <paramref name="owner"/>.</returns>
    private static bool IsCopyConstructor(IMethodSymbol ctor, INamedTypeSymbol owner) =>
        ctor.Parameters.Length == 1 && SymbolEqualityComparer.Default.Equals(ctor.Parameters[0].Type, owner);

    /// <summary>Classifies a handler method's return type into sync/async void or payload shapes.</summary>
    /// <param name="retType">Method return type symbol.</param>
    /// <returns>Shape classification and optional inner payload type symbol.</returns>
    private static (MethodReturnShape Shape, ITypeSymbol? Payload) ClassifyReturn(ITypeSymbol retType)
    {
        if (retType.SpecialType == SpecialType.System_Void)
        {
            return (MethodReturnShape.Void, null);
        }
        if (retType is INamedTypeSymbol named)
        {
            string full = named.OriginalDefinition.ToDisplayString();
            if (full == "System.Threading.Tasks.Task")
            {
                return (MethodReturnShape.TaskVoid, null);
            }
            if (full == "System.Threading.Tasks.ValueTask")
            {
                return (MethodReturnShape.ValueTaskVoid, null);
            }
            if (full == "System.Threading.Tasks.Task<TResult>")
            {
                return (MethodReturnShape.TaskValue, named.TypeArguments[0]);
            }
            if (full == "System.Threading.Tasks.ValueTask<TResult>")
            {
                return (MethodReturnShape.ValueTaskValue, named.TypeArguments[0]);
            }
        }
        return (MethodReturnShape.SyncValue, retType);
    }

    /// <summary>Lowers a C# explicit default parameter value into a <see cref="DefaultValueModel"/>.</summary>
    /// <param name="param">Parameter symbol with <c>HasExplicitDefaultValue == true</c>.</param>
    /// <param name="type">Mapped normalized parameter type.</param>
    /// <param name="location">Diagnostic location on unsupported default values.</param>
    /// <returns>Lowered default value model, or null if unsupported.</returns>
    private DefaultValueModel? ExtractDefaultValue(IParameterSymbol param, TypeRef type, Location location)
    {
        object? val = param.ExplicitDefaultValue;
        if (val is null)
        {
            if (type.Kind == TypeKind.Option)
            {
                return new DefaultValueModel { Kind = DefaultKind.None, CsExpr = "default" };
            }
            if (type.Kind == TypeKind.List)
            {
                // C# forbids non-null constant list defaults, so `= default!` represents `[]`.
                return new DefaultValueModel { Kind = DefaultKind.EmptyList, CsExpr = ContractEmitter.PlaceholderDefault(type) };
            }
            _diagnostics.Add(Diagnostic.Create(Diagnostics.UnsupportedType, location, type.CsType, param.Name, "null default requires a nullable Option<T> or List<T> parameter"));
            return null;
        }

        var inner = type.Kind == TypeKind.Option ? type.Inner! : type;
        switch (inner.Kind)
        {
            case TypeKind.Bool:
                bool b = Convert.ToBoolean(val, CultureInfo.InvariantCulture);
                return new DefaultValueModel { Kind = DefaultKind.Bool, BoolVal = b, CsExpr = b ? "true" : "false" };
            case TypeKind.I32:
                int i32 = Convert.ToInt32(val, CultureInfo.InvariantCulture);
                return new DefaultValueModel { Kind = DefaultKind.Int, IntVal = i32, CsExpr = i32.ToString(CultureInfo.InvariantCulture) };
            case TypeKind.I64:
                long i64 = Convert.ToInt64(val, CultureInfo.InvariantCulture);
                return new DefaultValueModel { Kind = DefaultKind.Int, IntVal = i64, CsExpr = i64.ToString(CultureInfo.InvariantCulture) + "L" };
            case TypeKind.U32:
                uint u32 = Convert.ToUInt32(val, CultureInfo.InvariantCulture);
                return new DefaultValueModel { Kind = DefaultKind.Int, IntVal = u32, CsExpr = u32.ToString(CultureInfo.InvariantCulture) + "u" };
            case TypeKind.U64:
                ulong u64 = Convert.ToUInt64(val, CultureInfo.InvariantCulture);
                return u64 <= long.MaxValue
                    ? new DefaultValueModel { Kind = DefaultKind.Int, IntVal = (long)u64, CsExpr = u64.ToString(CultureInfo.InvariantCulture) + "UL" }
                    : new DefaultValueModel { Kind = DefaultKind.UInt, UIntVal = u64, CsExpr = u64.ToString(CultureInfo.InvariantCulture) + "UL" };
            case TypeKind.F32:
                float f32 = Convert.ToSingle(val, CultureInfo.InvariantCulture);
                if (float.IsNaN(f32) || float.IsInfinity(f32))
                {
                    _diagnostics.Add(Diagnostic.Create(Diagnostics.UnsupportedType, location, type.CsType, param.Name, "floating-point default value must be finite"));
                    return null;
                }
                return new DefaultValueModel { Kind = DefaultKind.Float, FloatVal = f32, CsExpr = f32.ToString("R", CultureInfo.InvariantCulture) + "f" };
            case TypeKind.F64:
                double f64 = Convert.ToDouble(val, CultureInfo.InvariantCulture);
                if (double.IsNaN(f64) || double.IsInfinity(f64))
                {
                    _diagnostics.Add(Diagnostic.Create(Diagnostics.UnsupportedType, location, type.CsType, param.Name, "floating-point default value must be finite"));
                    return null;
                }
                return new DefaultValueModel { Kind = DefaultKind.Float, FloatVal = f64, CsExpr = f64.ToString("R", CultureInfo.InvariantCulture) + "d" };
            case TypeKind.String:
                string s = Convert.ToString(val, CultureInfo.InvariantCulture) ?? string.Empty;
                return new DefaultValueModel { Kind = DefaultKind.String, StringVal = s, CsExpr = SchemaHelpers.CsString(s) };
            case TypeKind.Enum:
                int ev = Convert.ToInt32(val, CultureInfo.InvariantCulture);
                var enumModel = _model.Enums.FirstOrDefault(e => e.Name == inner.Name);
                var member = enumModel?.Members.FirstOrDefault(m => m.Value == ev);
                if (member is null)
                {
                    _diagnostics.Add(Diagnostic.Create(Diagnostics.UnsupportedType, location, inner.CsType, param.Name, $"unknown enum default discriminant {ev}"));
                    return null;
                }
                return new DefaultValueModel
                {
                    Kind = DefaultKind.EnumVariant,
                    EnumName = inner.Name,
                    EnumMember = member.Name,
                    EnumIntValue = ev,
                    CsExpr = $"{inner.CsType}.{member.Name}",
                };
            default:
                _diagnostics.Add(Diagnostic.Create(Diagnostics.UnsupportedType, location, type.CsType, param.Name, "default value is not supported for this type"));
                return null;
        }
    }

    /// <summary>Reserves a unique IR type name and validates it does not collide with built-ins.</summary>
    /// <param name="rawName">C# type simple name.</param>
    /// <param name="location">Diagnostic location on collision.</param>
    /// <returns>Allocated IR name.</returns>
    private string AllocateIrName(string rawName, Location location)
    {
        if (SchemaHelpers.BuiltinNames.Contains(rawName) || !SchemaHelpers.IsValidIdent(rawName))
        {
            _diagnostics.Add(Diagnostic.Create(Diagnostics.UnsupportedType, location, rawName, rawName, "type name collides with a Vivarium builtin or is invalid"));
            return rawName;
        }
        if (!_usedIrNames.Add(rawName))
        {
            _diagnostics.Add(Diagnostic.Create(Diagnostics.UnsupportedType, location, rawName, rawName, "duplicate IR type name across contract types"));
        }
        return rawName;
    }

    /// <summary>Creates a primitive <see cref="TypeRef"/> descriptor.</summary>
    /// <param name="kind">Wire primitive kind.</param>
    /// <param name="csType">C# type keyword or fully qualified name.</param>
    /// <param name="isValueType">True for value types.</param>
    /// <returns>Initialized primitive type reference.</returns>
    private static TypeRef Primitive(TypeKind kind, string csType, bool isValueType) =>
        new() { Kind = kind, CsType = csType, IsValueType = isValueType };

    /// <summary>Strips a trailing <c>Async</c> suffix from a C# method name when deriving wire names.</summary>
    /// <param name="name">C# method name.</param>
    /// <returns>Name with trailing <c>Async</c> removed when longer than five characters.</returns>
    private static string StripAsyncSuffix(string name) =>
        name.Length > 5 && name.EndsWith("Async", StringComparison.Ordinal)
            ? name.Substring(0, name.Length - 5)
            : name;

    /// <summary>Finds an attribute matching <paramref name="metadataName"/> on a symbol.</summary>
    /// <param name="symbol">Target symbol.</param>
    /// <param name="metadataName">Fully qualified attribute type name.</param>
    /// <returns>Matching attribute data, or null when absent.</returns>
    private static AttributeData? FindAttr(ISymbol symbol, string metadataName) =>
        symbol.GetAttributes().FirstOrDefault(a => a.AttributeClass?.ToDisplayString() == metadataName);

    /// <summary>Reads a named string argument from an attribute.</summary>
    /// <param name="attr">Attribute metadata.</param>
    /// <param name="name">Property name.</param>
    /// <returns>String value, or null if absent.</returns>
    private static string? GetNamedString(AttributeData attr, string name)
    {
        foreach (var kv in attr.NamedArguments)
        {
            if (kv.Key == name)
            {
                return kv.Value.Value as string;
            }
        }
        return null;
    }

    /// <summary>Reads the first constructor string argument if present.</summary>
    /// <param name="attr">Optional attribute metadata.</param>
    /// <returns>First constructor string argument, or null.</returns>
    private static string? GetNamedOrCtorString(AttributeData? attr)
    {
        if (attr is null || attr.ConstructorArguments.Length == 0)
        {
            return null;
        }
        return attr.ConstructorArguments[0].Value as string;
    }

    /// <summary>Reads a named <see cref="ITypeSymbol"/> argument from an attribute.</summary>
    /// <param name="attr">Attribute metadata.</param>
    /// <param name="name">Property name.</param>
    /// <returns>Type symbol value, or null if absent.</returns>
    private static ITypeSymbol? GetNamedType(AttributeData attr, string name)
    {
        foreach (var kv in attr.NamedArguments)
        {
            if (kv.Key == name)
            {
                return kv.Value.Value as ITypeSymbol;
            }
        }
        return null;
    }

    /// <summary>Parses <c>&lt;summary&gt;</c> and <c>&lt;param&gt;</c> XML documentation comments from a symbol.</summary>
    /// <param name="symbol">Symbol whose XML doc comments should be parsed.</param>
    /// <returns>Summary text and map of parameter names to documentation strings.</returns>
    private static (string? Summary, Dictionary<string, string> Params) ParseXmlDocs(ISymbol symbol)
    {
        var paramsMap = new Dictionary<string, string>(StringComparer.Ordinal);
        string? xml = symbol.GetDocumentationCommentXml();
        if (string.IsNullOrWhiteSpace(xml))
        {
            return (null, paramsMap);
        }
        try
        {
            var doc = XDocument.Parse(xml);
            var sumEl = doc.Root?.Element("summary");
            string? summary = sumEl is null ? null : NormalizeWhitespace(sumEl.Value);
            foreach (var pEl in doc.Root?.Elements("param") ?? Enumerable.Empty<XElement>())
            {
                string? name = pEl.Attribute("name")?.Value;
                if (!string.IsNullOrEmpty(name))
                {
                    paramsMap[name!] = NormalizeWhitespace(pEl.Value);
                }
            }
            return (string.IsNullOrEmpty(summary) ? null : summary, paramsMap);
        }
        catch
        {
            return (null, paramsMap);
        }
    }

    /// <summary>Collapses runs of whitespace in extracted XML documentation strings.</summary>
    /// <param name="text">Raw XML element text.</param>
    /// <returns>Trimmed single-line text.</returns>
    private static string NormalizeWhitespace(string text)
    {
        var parts = text.Split((char[]?)null, StringSplitOptions.RemoveEmptyEntries);
        return string.Join(" ", parts);
    }
}
