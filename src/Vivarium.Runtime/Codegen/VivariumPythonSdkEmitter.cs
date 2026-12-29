using System.Globalization;
using System.Reflection;
using System.Text;
using System.Text.Json;
using Vivarium.Runtime.Schema;

namespace Vivarium.Runtime.Codegen;

/// <summary>
/// Emits a zero-dependency, <c>ruff</c>- and <c>ty</c>-clean Python SDK package directly from a <see cref="VivariumSchema"/>.
/// </summary>
public static class VivariumPythonSdkEmitter
{
    private static readonly string[] CoreFiles =
    [
        "_errors.py",
        "_transport.py",
        "_discovery.py",
        "_transaction.py",
        "_shm.py",
        "_client.py",
    ];

    private static readonly HashSet<string> PythonKeywords = new(StringComparer.Ordinal)
    {
        "False", "None", "True", "and", "as", "assert", "async", "await", "break",
        "class", "continue", "def", "del", "elif", "else", "except", "finally", "for",
        "from", "global", "if", "import", "in", "is", "lambda", "nonlocal", "not",
        "or", "pass", "raise", "return", "try", "while", "with", "yield",
    };

    private static (int Category, string Lower, string Raw) IsortKey(string s)
    {
        string trimmed = s.TrimStart('_');
        bool isUpperConst = trimmed.Length > 1 &&
                            trimmed.Any(char.IsLetter) &&
                            trimmed.All(static c => !char.IsLetter(c) || char.IsUpper(c));
        int cat = isUpperConst
            ? 0
            : (trimmed.Length > 0 && char.IsUpper(trimmed[0]) ? 1 : 2);
        return (cat, s.ToLowerInvariant(), s);
    }

    private static void AppendTypesImport(List<string> target, List<string> sortedTypes)
    {
        if (sortedTypes.Count == 0)
        {
            return;
        }

        string single = $"from .types import {string.Join(", ", sortedTypes)}";
        if (single.Length <= 100)
        {
            target.Add(single);
            return;
        }

        target.Add("from .types import (");
        foreach (string t in sortedTypes)
        {
            target.Add($"    {t},");
        }

        target.Add(")");
    }

    private static void AppendAllList(List<string> target, IEnumerable<string> names)
    {
        target.Add("__all__ = [");
        foreach (string name in names)
        {
            target.Add($"    \"{name}\",");
        }

        target.Add("]");
    }

    private static string SanitizePythonIdentifier(string name, bool avoidSelf = false)
    {
        if (string.IsNullOrEmpty(name))
        {
            return name;
        }

        if (PythonKeywords.Contains(name) || (avoidSelf && name == "self"))
        {
            return name + "_";
        }

        return name;
    }

    /// <summary>
    /// Parses <paramref name="schemaJson"/> and emits the complete Python package into <c>&lt;outputDirectory&gt;/&lt;packageName&gt;</c>.
    /// </summary>
    public static string EmitFromSchemaJson(string schemaJson, string outputDirectory)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(schemaJson);
        ArgumentException.ThrowIfNullOrWhiteSpace(outputDirectory);

        VivariumSchema schema = JsonSerializer.Deserialize(
            schemaJson,
            VivariumRuntimeJsonContext.Default.VivariumSchema)
            ?? throw new InvalidDataException("Failed to deserialize VivariumSchema JSON.");

        return Emit(schema, outputDirectory);
    }

    /// <summary>
    /// Emits the complete Python SDK package for <paramref name="schema"/> into <c>&lt;outputDirectory&gt;/&lt;packageName&gt;</c>.
    /// </summary>
    public static string Emit(VivariumSchema schema, string outputDirectory)
    {
        ArgumentNullException.ThrowIfNull(schema);
        ArgumentException.ThrowIfNullOrWhiteSpace(outputDirectory);

        string pkgDir = Path.Combine(outputDirectory, schema.PackageName);
        Directory.CreateDirectory(pkgDir);

        Assembly asm = typeof(VivariumPythonSdkEmitter).Assembly;
        foreach (string fileName in CoreFiles)
        {
            string resName = $"Vivarium.SdkCore.{fileName}";
            using Stream resStream = asm.GetManifestResourceStream(resName)
                ?? throw new InvalidOperationException($"Missing embedded Python SDK core resource '{resName}'.");
            using var fs = new FileStream(Path.Combine(pkgDir, fileName), FileMode.Create, FileAccess.Write, FileShare.Read);
            resStream.CopyTo(fs);
        }

        File.WriteAllText(Path.Combine(pkgDir, "py.typed"), string.Empty, new UTF8Encoding(false));

        (string typesPy, string typesPyi, List<string> exportedTypes) = RenderTypesModules(schema);
        File.WriteAllText(Path.Combine(pkgDir, "types.py"), typesPy, new UTF8Encoding(false));
        File.WriteAllText(Path.Combine(pkgDir, "types.pyi"), typesPyi, new UTF8Encoding(false));

        (string initPy, string initPyi) = RenderInitModules(schema, exportedTypes);
        File.WriteAllText(Path.Combine(pkgDir, "__init__.py"), initPy, new UTF8Encoding(false));
        File.WriteAllText(Path.Combine(pkgDir, "__init__.pyi"), initPyi, new UTF8Encoding(false));

        string pyprojectToml = RenderPyProjectToml(schema.PackageName);
        File.WriteAllText(Path.Combine(outputDirectory, "pyproject.toml"), pyprojectToml, new UTF8Encoding(false));

        return pkgDir;
    }

    private static string RenderPyProjectToml(string packageName)
    {
        string distName = packageName.Replace('_', '-');
        string[] lines =
        [
            "[build-system]",
            "requires = [\"setuptools>=68\"]",
            "build-backend = \"setuptools.build_meta\"",
            string.Empty,
            "[project]",
            $"name = \"{distName}\"",
            "version = \"0.1.0\"",
            $"description = \"Auto-generated Vivarium Python SDK for {packageName}.\"",
            "requires-python = \">=3.11\"",
            string.Empty,
            "[tool.setuptools.packages.find]",
            "where = [\".\"]",
            $"include = [\"{packageName}*\"]",
            string.Empty,
            "[tool.setuptools.package-data]",
            $"\"{packageName}\" = [\"py.typed\", \"*.pyi\"]",
        ];
        return string.Join('\n', lines) + "\n";
    }

    private static (string Py, string Pyi, List<string> Exported) RenderTypesModules(VivariumSchema schema)
    {
        var py = new List<string>
        {
            "\"\"\"Auto-generated Vivarium DTOs and Enums.\"\"\"",
            string.Empty,
            "from __future__ import annotations",
            string.Empty,
        };

        var pyi = new List<string>();

        if (schema.Dtos.Length > 0)
        {
            py.Add("from dataclasses import dataclass");
            pyi.Add("from dataclasses import dataclass");
        }

        if (schema.Enums.Length > 0)
        {
            py.Add("from enum import IntEnum");
            pyi.Add("from enum import IntEnum");
        }

        py.Add("from typing import Any");
        py.Add(string.Empty);
        py.Add("from ._shm import TensorRef");

        pyi.Add("from typing import Any");
        pyi.Add(string.Empty);
        pyi.Add("from ._shm import TensorRef as TensorRef");

        var exported = new List<string>();

        foreach (VivariumEnumSchema enumDef in schema.Enums)
        {
            exported.Add(enumDef.Name);
            var memAttrEntries = new List<(string? Head, string Text)>();
            foreach (VivariumEnumMemberSchema mem in enumDef.Members)
            {
                if (!string.IsNullOrWhiteSpace(mem.Summary))
                {
                    memAttrEntries.Add(($"{mem.Name}:", mem.Summary));
                }
            }

            var enumSections = new List<(string Title, List<(string? Head, string Text)> Entries)>();
            if (memAttrEntries.Count > 0)
            {
                enumSections.Add(("Attributes", memAttrEntries));
            }

            List<string> enumDoc = FormatGoogleDocstring(enumDef.Summary, enumSections, "    ");
            py.Add(string.Empty);
            py.Add(string.Empty);
            py.Add($"class {enumDef.Name}(IntEnum):");
            py.AddRange(enumDoc);

            pyi.Add(string.Empty);
            pyi.Add($"class {enumDef.Name}(IntEnum):");
            pyi.AddRange(enumDoc);

            if (enumDef.Members.Length == 0)
            {
                py.Add("    pass");
                if (enumDoc.Count == 0)
                {
                    pyi.Add("    ...");
                }
            }

            foreach (VivariumEnumMemberSchema mem in enumDef.Members)
            {
                string formattedVal = decimal.Truncate(mem.Value).ToString(CultureInfo.InvariantCulture);
                string line = $"    {mem.Name} = {formattedVal}";
                py.Add(line);
                pyi.Add(line);
                List<string> memDoc = FormatDocstring(mem.Summary, "    ");
                py.AddRange(memDoc);
                pyi.AddRange(memDoc);
            }
        }

        foreach (VivariumDtoSchema dto in schema.Dtos)
        {
            exported.Add(dto.Name);
            VivariumFieldSchema[] orderedFields = [.. dto.Fields.OrderBy(static f => f.HasDefault ? 1 : 0)];

            string dtoSummary = (dto.Summary ?? string.Empty).Trim();
            if (dtoSummary.Length == 0)
            {
                dtoSummary = dto.Name.Length <= 48
                    ? $"Data transfer object ``{dto.Name}``."
                    : "Data transfer object.";
            }

            var attrEntries = new List<(string? Head, string Text)>();
            foreach (VivariumFieldSchema fld in orderedFields)
            {
                string fname = SanitizePythonIdentifier(fld.PythonName, avoidSelf: true);
                string fsum = (fld.Summary ?? string.Empty).Trim();
                if (fsum.Length == 0)
                {
                    fsum = fld.WireName.Length <= 48
                        ? $"Field ``{fld.WireName}``."
                        : "Field value.";
                }

                attrEntries.Add(($"{fname}:", fsum));
            }

            var dtoSections = new List<(string Title, List<(string? Head, string Text)> Entries)>();
            if (attrEntries.Count > 0)
            {
                dtoSections.Add(("Attributes", attrEntries));
            }

            List<string> dtoDoc = FormatGoogleDocstring(dtoSummary, dtoSections, "    ");
            py.Add(string.Empty);
            py.Add(string.Empty);
            py.Add("@dataclass(frozen=True, slots=True)");
            py.Add($"class {dto.Name}:");
            py.AddRange(dtoDoc);

            pyi.Add(string.Empty);
            pyi.Add("@dataclass(frozen=True, slots=True)");
            pyi.Add($"class {dto.Name}:");
            pyi.AddRange(dtoDoc);

            foreach (VivariumFieldSchema fld in orderedFields)
            {
                string fname = SanitizePythonIdentifier(fld.PythonName, avoidSelf: true);
                string ann = PyTypeAnnotation(fld.Type);
                if (fld.HasDefault)
                {
                    string dlit = string.IsNullOrEmpty(fld.DefaultPythonLiteral) ? "None" : fld.DefaultPythonLiteral;
                    AppendFieldDecl(py, fname, ann, dlit);
                    AppendFieldDecl(pyi, fname, ann, "...");
                }
                else
                {
                    AppendFieldDecl(py, fname, ann, null);
                    AppendFieldDecl(pyi, fname, ann, null);
                }

                List<string> fldDoc = FormatDocstring(fld.Summary, "    ");
                py.AddRange(fldDoc);
                pyi.AddRange(fldDoc);
            }

            List<string> toWireDoc = FormatGoogleDocstring(
                "Serializes this object into a JSON-RPC wire dictionary.",
                [("Returns", [(null, "Dictionary keyed by camelCase wire property names.")])],
                "        ");
            py.Add(string.Empty);
            py.Add("    def to_wire(self) -> dict[str, Any]:");
            py.AddRange(toWireDoc);
            pyi.Add("    def to_wire(self) -> dict[str, Any]:");
            pyi.AddRange(toWireDoc);

            if (orderedFields.Length == 0)
            {
                py.Add("        return {}");
            }
            else
            {
                py.Add("        return {");
                foreach (VivariumFieldSchema fld in orderedFields)
                {
                    string fname = SanitizePythonIdentifier(fld.PythonName, avoidSelf: true);
                    string conv = ToWireExpr($"self.{fname}", fld.Type);
                    string singleEntry = $"            \"{fld.WireName}\": {conv},";
                    if (singleEntry.Length <= 100)
                    {
                        py.Add(singleEntry);
                    }
                    else
                    {
                        string openKey = $"            \"{fld.WireName}\": (";
                        py.Add(openKey.Length <= 100 ? openKey : $"{openKey}  # noqa: E501");
                        py.AddRange(RenderToWireLines($"self.{fname}", fld.Type, "                "));
                        py.Add("            ),");
                    }
                }

                py.Add("        }");
            }

            string decodedReturn = dto.Name.Length <= 48
                ? $"Decoded ``{dto.Name}`` instance."
                : "Decoded DTO instance.";
            List<string> fromWireDoc = FormatGoogleDocstring(
                "Deserializes an instance from a JSON-RPC wire dictionary.",
                [
                    ("Args", [("raw:", "Dictionary keyed by camelCase wire property names.")]),
                    ("Returns", [(null, decodedReturn)]),
                ],
                "        ");
            py.Add(string.Empty);
            py.Add("    @classmethod");
            AppendFromWireHeader(py, dto.Name, trailingEllipsis: false);
            py.AddRange(fromWireDoc);
            pyi.Add("    @classmethod");
            AppendFromWireHeader(pyi, dto.Name, trailingEllipsis: false);
            pyi.AddRange(fromWireDoc);

            if (orderedFields.Length == 0)
            {
                py.Add("        _ = raw");
                py.Add("        return cls()");
            }
            else
            {
                var argLines = new List<string>();
                foreach (VivariumFieldSchema fld in orderedFields)
                {
                    string fname = SanitizePythonIdentifier(fld.PythonName, avoidSelf: true);
                    string defaultLit = string.IsNullOrEmpty(fld.DefaultPythonLiteral) ? "None" : fld.DefaultPythonLiteral;
                    if (fld.HasDefault && !string.Equals(defaultLit, "None", StringComparison.Ordinal))
                    {
                        string valExpr = FromWireExpr($"raw[\"{fld.WireName}\"]", fld.Type);
                        string singleArg = $"{fname}=({defaultLit} if \"{fld.WireName}\" not in raw else {valExpr}),";
                        if (12 + singleArg.Length <= 100)
                        {
                            argLines.Add($"            {singleArg}");
                        }
                        else
                        {
                            string openArg = $"            {fname}=(";
                            argLines.Add(openArg.Length <= 100 ? openArg : $"{openArg}  # noqa: E501");
                            argLines.Add($"                {defaultLit}");
                            string condLine = $"                if \"{fld.WireName}\" not in raw";
                            if (condLine.Length <= 100)
                            {
                                argLines.Add(condLine);
                            }
                            else
                            {
                                string wnameLine = $"                    \"{fld.WireName}\"";
                                argLines.Add("                if (");
                                argLines.Add(wnameLine.Length <= 100 ? wnameLine : $"{wnameLine}  # noqa: E501");
                                argLines.Add("                    not in raw");
                                argLines.Add("                )");
                            }
                            if (21 + valExpr.Length <= 100)
                            {
                                argLines.Add($"                else {valExpr}");
                            }
                            else
                            {
                                argLines.Add("                else (");
                                argLines.AddRange(RenderFromWireLines($"raw[\"{fld.WireName}\"]", fld.Type, "                    "));
                                argLines.Add("                )");
                            }

                            argLines.Add("            ),");
                        }
                    }
                    else if (fld.Type.Nullable)
                    {
                        string rawVar = $"_raw_{fname}";
                        string rawAssign = $"        {rawVar} = raw.get(\"{fld.WireName}\")";
                        if (rawAssign.Length <= 100)
                        {
                            py.Add(rawAssign);
                        }
                        else
                        {
                            py.Add($"        {rawVar} = raw.get(");
                            py.Add($"            \"{fld.WireName}\"");
                            py.Add("        )");
                        }

                        string conv = FromWireExpr(rawVar, fld.Type);
                        string singleArg = $"            {fname}={conv},";
                        if (singleArg.Length <= 100)
                        {
                            argLines.Add(singleArg);
                        }
                        else
                        {
                            string openArg = $"            {fname}=(";
                            argLines.Add(openArg.Length <= 100 ? openArg : $"{openArg}  # noqa: E501");
                            argLines.AddRange(RenderFromWireLines(rawVar, fld.Type, "                "));
                            argLines.Add("            ),");
                        }
                    }
                    else
                    {
                        string conv = FromWireExpr($"raw[\"{fld.WireName}\"]", fld.Type);
                        string singleArg = $"            {fname}={conv},";
                        if (singleArg.Length <= 100)
                        {
                            argLines.Add(singleArg);
                        }
                        else
                        {
                            string openArg = $"            {fname}=(";
                            argLines.Add(openArg.Length <= 100 ? openArg : $"{openArg}  # noqa: E501");
                            argLines.AddRange(RenderFromWireLines($"raw[\"{fld.WireName}\"]", fld.Type, "                "));
                            argLines.Add("            ),");
                        }
                    }
                }

                py.Add("        return cls(");
                py.AddRange(argLines);
                py.Add("        )");
            }
        }

        var allNames = new List<string> { "TensorRef" };
        allNames.AddRange(exported);
        allNames.Sort(StringComparer.Ordinal);

        py.Add(string.Empty);
        py.Add(string.Empty);
        AppendAllList(py, allNames);
        py.Add(string.Empty);
        pyi.Add(string.Empty);

        return (string.Join("\n", py), string.Join("\n", pyi), exported);
    }

    private static void AppendFromWireHeader(List<string> lines, string dtoName, bool trailingEllipsis)
    {
        string suffix = trailingEllipsis ? ": ..." : ":";
        string single = $"    def from_wire(cls, raw: dict[str, Any]) -> {dtoName}{suffix}";
        if (single.Length <= 100)
        {
            lines.Add(single);
            return;
        }

        lines.Add("    def from_wire(");
        lines.Add("        cls,");
        lines.Add("        raw: dict[str, Any],");
        lines.Add($"    ) -> {dtoName}{suffix}");
    }

    private static (string Py, string Pyi) RenderInitModules(VivariumSchema schema, List<string> exportedTypes)
    {
        List<string> sortedExportedTypes = [.. exportedTypes
            .OrderBy(static s => IsortKey(s).Category)
            .ThenBy(static s => IsortKey(s).Lower, StringComparer.Ordinal)
            .ThenBy(static s => s, StringComparer.Ordinal)];
        var byNs = new SortedDictionary<string, List<VivariumMethodSchema>>(StringComparer.Ordinal);
        bool anyUsesAnyInStub = false;

        foreach (VivariumMethodSchema m in schema.Methods)
        {
            string ns = SanitizePythonIdentifier(string.IsNullOrWhiteSpace(m.Namespace) ? "core" : m.Namespace);
            if (!byNs.TryGetValue(ns, out List<VivariumMethodSchema>? list))
            {
                list = [];
                byNs[ns] = list;
            }

            list.Add(m);
            if (DescriptorUsesAny(m.ReturnType) || m.Parameters.Any(static p => DescriptorUsesAny(p.Type)))
            {
                anyUsesAnyInStub = true;
            }
        }

        var py = new List<string>
        {
            $"\"\"\"Auto-generated Vivarium Python SDK for ``{schema.PackageName}``.\"\"\"",
            string.Empty,
            "from __future__ import annotations",
            string.Empty,
            "import asyncio",
            "import os",
            "from typing import Any",
            string.Empty,
            "from ._client import AsyncBaseVivariumClient, BaseVivariumClient",
            "from ._discovery import SessionRecord, discover_sessions, resolve_connection",
            "from ._errors import (",
            "    VivariumAuthError,",
            "    VivariumCancelledError,",
            "    VivariumDiscoveryError,",
            "    VivariumError,",
            "    VivariumHostError,",
            "    VivariumInvalidParamsError,",
            "    VivariumMethodNotFoundError,",
            "    VivariumProtocolError,",
            "    VivariumRpcError,",
            "    VivariumSharedMemoryError,",
            "    VivariumTransactionError,",
            "    VivariumValidationError,",
            ")",
            "from ._shm import SharedTensor, TensorRef",
            "from ._transaction import AsyncTransactionScope, TransactionScope",
            "from ._transport import SyncRpcTransport, VivariumEventMessage",
        };

        var pyi = new List<string>
        {
            "import os",
        };
        if (anyUsesAnyInStub)
        {
            pyi.Add("from typing import Any");
        }

        pyi.AddRange([
            string.Empty,
            "from ._client import AsyncBaseVivariumClient as AsyncBaseVivariumClient",
            "from ._client import BaseVivariumClient as BaseVivariumClient",
            "from ._discovery import SessionRecord as SessionRecord",
            "from ._errors import VivariumAuthError as VivariumAuthError",
            "from ._errors import VivariumCancelledError as VivariumCancelledError",
            "from ._errors import VivariumDiscoveryError as VivariumDiscoveryError",
            "from ._errors import VivariumError as VivariumError",
            "from ._errors import VivariumHostError as VivariumHostError",
            "from ._errors import VivariumInvalidParamsError as VivariumInvalidParamsError",
            "from ._errors import VivariumMethodNotFoundError as VivariumMethodNotFoundError",
            "from ._errors import VivariumProtocolError as VivariumProtocolError",
            "from ._errors import VivariumRpcError as VivariumRpcError",
            "from ._errors import VivariumSharedMemoryError as VivariumSharedMemoryError",
            "from ._errors import VivariumTransactionError as VivariumTransactionError",
            "from ._errors import VivariumValidationError as VivariumValidationError",
            "from ._shm import SharedTensor as SharedTensor",
            "from ._shm import TensorRef as TensorRef",
            "from ._transaction import AsyncTransactionScope as AsyncTransactionScope",
            "from ._transaction import TransactionScope as TransactionScope",
            "from ._transport import SyncRpcTransport as SyncRpcTransport",
            "from ._transport import VivariumEventMessage as VivariumEventMessage",
        ]);

        AppendTypesImport(py, sortedExportedTypes);
        AppendTypesImport(pyi, sortedExportedTypes);

        py.Add(string.Empty);
        py.Add($"PACKAGE_NAME = \"{schema.PackageName}\"");
        py.Add($"ENV_PREFIX = \"{schema.EnvPrefix}\"");
        py.Add($"APP_FOLDER_NAME = \"{schema.AppFolderName}\"");

        pyi.Add(string.Empty);
        pyi.Add("PACKAGE_NAME: str");
        pyi.Add("ENV_PREFIX: str");
        pyi.Add("APP_FOLDER_NAME: str");

        var nsClasses = new List<(string Ns, string ClsName)>();
        var asyncNsClasses = new List<(string Ns, string ClsName)>();
        foreach (bool isAsync in new[] { false, true })
        {
            foreach (KeyValuePair<string, List<VivariumMethodSchema>> kv in byNs)
            {
                string ns = kv.Key;
                string baseCls = string.Concat(ns.Split('_', StringSplitOptions.RemoveEmptyEntries)
                    .Select(static p => char.ToUpperInvariant(p[0]) + p[1..])) + "Namespace";
                string clsName = isAsync ? $"Async{baseCls}" : baseCls;
                string clientType = isAsync ? "AsyncBaseVivariumClient" : "BaseVivariumClient";
                string awaitPrefix = isAsync ? "await " : string.Empty;
                if (isAsync)
                {
                    asyncNsClasses.Add((ns, clsName));
                }
                else
                {
                    nsClasses.Add((ns, clsName));
                }

                List<string> nsDoc = FormatDocstring(
                    $"{(isAsync ? "Async o" : "O")}perations under the ``{ns}`` CQRS namespace.", "    ");
                List<string> nsInitDoc = FormatGoogleDocstring(
                    "Initializes the namespace proxy.",
                    [("Args", [("client:", $"Owning :class:`{clientType}` instance.")])],
                    "        ");
                py.Add(string.Empty);
                py.Add(string.Empty);
                py.Add($"class {clsName}:");
                py.AddRange(nsDoc);
                py.Add(string.Empty);
                py.Add($"    def __init__(self, client: {clientType}) -> None:");
                py.AddRange(nsInitDoc);
                py.Add("        self._client = client");

                pyi.Add(string.Empty);
                pyi.Add($"class {clsName}:");
                pyi.AddRange(nsDoc);
                pyi.Add($"    def __init__(self, client: {clientType}) -> None:");
                pyi.AddRange(nsInitDoc);

                foreach (VivariumMethodSchema m in kv.Value)
                {
                    string actionName = SanitizePythonIdentifier(m.ActionName);
                    string retAnn = PyTypeAnnotation(m.ReturnType);
                    var sigParts = new List<(string Name, string? Ann, string? DefaultLit)> { ("self", null, null) };
                    if (m.Parameters.Length > 0)
                    {
                        sigParts.Add(("*", null, null));
                        foreach (VivariumFieldSchema p in m.Parameters)
                        {
                            string pname = SanitizePythonIdentifier(p.PythonName, avoidSelf: true);
                            string pann = PyTypeAnnotation(p.Type);
                            if (p.HasDefault)
                            {
                                string dlit = string.IsNullOrEmpty(p.DefaultPythonLiteral) ? "None" : p.DefaultPythonLiteral;
                                sigParts.Add((pname, pann, dlit));
                            }
                            else
                            {
                                sigParts.Add((pname, pann, null));
                            }
                        }
                    }

                    string mSummary = (m.Summary ?? string.Empty).Trim();
                    if (mSummary.Length == 0)
                    {
                        mSummary = m.Method.Length <= 48
                            ? $"Invokes the ``{m.Method}`` {m.Kind} RPC."
                            : $"Invokes this {m.Kind} RPC endpoint.";
                    }

                    var mSections = new List<(string Title, List<(string? Head, string Text)> Entries)>();
                    if (m.Parameters.Length > 0)
                    {
                        var pEntries = new List<(string? Head, string Text)>();
                        foreach (VivariumFieldSchema p in m.Parameters)
                        {
                            string pname = SanitizePythonIdentifier(p.PythonName, avoidSelf: true);
                            string psum = (p.Summary ?? string.Empty).Trim();
                            if (psum.Length == 0)
                            {
                                psum = p.WireName.Length <= 48
                                    ? $"Parameter ``{p.WireName}``."
                                    : "Parameter value.";
                            }

                            pEntries.Add(($"{pname}:", psum));
                        }

                        mSections.Add(("Args", pEntries));
                    }

                    if (m.ReturnType is not null)
                    {
                        string rsum = (m.ReturnSummary ?? string.Empty).Trim();
                        if (rsum.Length == 0)
                        {
                            rsum = "Decoded RPC response payload.";
                        }

                        string? rHead = retAnn.Length <= 48 ? $"{retAnn}:" : null;
                        mSections.Add(("Returns", [(rHead, rsum)]));
                    }

                    mSections.Add((
                        "Raises",
                        [
                            ("VivariumValidationError:", "If domain validation fails (-32002)."),
                            ("VivariumInvalidParamsError:", "If wire parameters are invalid."),
                            ("VivariumCancelledError:", "If the call is cancelled (-32003)."),
                            ("VivariumRpcError:", "If the host returns another JSON-RPC error."),
                        ]));

                    List<string> mDoc = FormatGoogleDocstring(mSummary, mSections, "        ");
                    py.Add(string.Empty);
                    AppendMethodHeader(py, actionName, sigParts, retAnn, trailingEllipsis: false, isAsync: isAsync);
                    py.AddRange(mDoc);

                    AppendMethodHeader(pyi, actionName, sigParts, retAnn, trailingEllipsis: mDoc.Count == 0, isAsync: isAsync);
                    pyi.AddRange(mDoc);

                    if (m.Parameters.Length == 0)
                    {
                        py.Add("        payload: dict[str, Any] = {}");
                    }
                    else
                    {
                        py.Add("        payload: dict[str, Any] = {");
                        foreach (VivariumFieldSchema p in m.Parameters)
                        {
                            string pname = SanitizePythonIdentifier(p.PythonName, avoidSelf: true);
                            string conv = ToWireExpr(pname, p.Type);
                            string singleEntry = $"            \"{p.WireName}\": {conv},";
                            if (singleEntry.Length <= 100)
                            {
                                py.Add(singleEntry);
                            }
                            else
                            {
                                string openKey = $"            \"{p.WireName}\": (";
                                py.Add(openKey.Length <= 100 ? openKey : $"{openKey}  # noqa: E501");
                                py.AddRange(RenderToWireLines(pname, p.Type, "                "));
                                py.Add("            ),");
                            }
                        }

                        py.Add("        }");
                    }

                    bool hasRet = m.ReturnType is not null;
                    string callStmt = string.Equals(m.Kind, "query", StringComparison.Ordinal)
                        ? $"{awaitPrefix}self._client._call_query(\"{m.Method}\", payload)"
                        : $"{awaitPrefix}self._client._call_command(\"{m.Method}\", payload, has_result={(hasRet ? "True" : "False")})";

                    if (!hasRet || m.ReturnType is null)
                    {
                        string singleCall = $"        {callStmt}";
                        if (singleCall.Length <= 100)
                        {
                            py.Add(singleCall);
                        }
                        else if (string.Equals(m.Kind, "query", StringComparison.Ordinal))
                        {
                            py.Add($"        {awaitPrefix}self._client._call_query(");
                            py.Add($"            \"{m.Method}\",");
                            py.Add("            payload,");
                            py.Add("        )");
                        }
                        else
                        {
                            py.Add($"        {awaitPrefix}self._client._call_command(");
                            py.Add($"            \"{m.Method}\",");
                            py.Add("            payload,");
                            py.Add("            has_result=False,");
                            py.Add("        )");
                        }
                    }
                    else
                    {
                        string singleAssign = $"        raw_res = {callStmt}";
                        if (singleAssign.Length <= 100)
                        {
                            py.Add(singleAssign);
                        }
                        else if (string.Equals(m.Kind, "query", StringComparison.Ordinal))
                        {
                            py.Add($"        raw_res = {awaitPrefix}self._client._call_query(");
                            py.Add($"            \"{m.Method}\",");
                            py.Add("            payload,");
                            py.Add("        )");
                        }
                        else
                        {
                            py.Add($"        raw_res = {awaitPrefix}self._client._call_command(");
                            py.Add($"            \"{m.Method}\",");
                            py.Add("            payload,");
                            py.Add("            has_result=True,");
                            py.Add("        )");
                        }

                        string retExpr = FromWireExpr("raw_res", m.ReturnType);
                        string singleRet = $"        return {retExpr}";
                        if (singleRet.Length <= 100)
                        {
                            py.Add(singleRet);
                        }
                        else
                        {
                            py.Add("        return (");
                            py.AddRange(RenderFromWireLines("raw_res", m.ReturnType, "            "));
                            py.Add("        )");
                        }
                    }
                }
            }
        }

        List<(string? Head, string Text)> syncAttrEntries = [.. nsClasses
            .Select(static c => ((string?)$"{c.Ns}:", $"Operations under the ``{c.Ns}`` CQRS namespace."))];
        List<string> syncClientDoc = FormatGoogleDocstring(
            $"Typed synchronous client for ``{schema.PackageName}``.",
            syncAttrEntries.Count > 0 ? [("Attributes", syncAttrEntries)] : [],
            "    ");
        List<string> clientInitDoc = FormatGoogleDocstring(
            "Initializes the typed client.",
            [
                (
                    "Args",
                    [
                        ("transport:", "Connected :class:`SyncRpcTransport` instance."),
                        (
                            "default_timeout:",
                            "Optional default RPC timeout in seconds applied to outgoing calls."),
                    ]),
            ],
            "        ");

        py.Add(string.Empty);
        py.Add(string.Empty);
        py.Add("class AppClient(BaseVivariumClient):");
        py.AddRange(syncClientDoc);
        py.Add(string.Empty);
        py.Add("    def __init__(");
        py.Add("        self,");
        py.Add("        transport: SyncRpcTransport,");
        py.Add("        *,");
        py.Add("        default_timeout: float | None = None,");
        py.Add("    ) -> None:");
        py.AddRange(clientInitDoc);
        py.Add("        super().__init__(transport, default_timeout=default_timeout)");

        pyi.Add(string.Empty);
        pyi.Add("class AppClient(BaseVivariumClient):");
        pyi.AddRange(syncClientDoc);
        pyi.Add("    def __init__(");
        pyi.Add("        self,");
        pyi.Add("        transport: SyncRpcTransport,");
        pyi.Add("        *,");
        pyi.Add("        default_timeout: float | None = None,");
        pyi.Add("    ) -> None:");
        pyi.AddRange(clientInitDoc);

        foreach ((string ns, string clsName) in nsClasses)
        {
            py.Add($"        self.{ns} = {clsName}(self)");
            pyi.Add($"    {ns}: {clsName}");
        }

        List<(string? Head, string Text)> asyncAttrEntries = [.. asyncNsClasses
            .Select(static c => ((string?)$"{c.Ns}:", $"Async operations under the ``{c.Ns}`` CQRS namespace."))];
        List<string> asyncClientDoc = FormatGoogleDocstring(
            $"Typed async client for ``{schema.PackageName}``.",
            asyncAttrEntries.Count > 0 ? [("Attributes", asyncAttrEntries)] : [],
            "    ");

        py.Add(string.Empty);
        py.Add(string.Empty);
        py.Add("class AsyncAppClient(AsyncBaseVivariumClient):");
        py.AddRange(asyncClientDoc);
        py.Add(string.Empty);
        py.Add("    def __init__(");
        py.Add("        self,");
        py.Add("        transport: SyncRpcTransport,");
        py.Add("        *,");
        py.Add("        default_timeout: float | None = None,");
        py.Add("    ) -> None:");
        py.AddRange(clientInitDoc);
        py.Add("        super().__init__(transport, default_timeout=default_timeout)");

        pyi.Add(string.Empty);
        pyi.Add("class AsyncAppClient(AsyncBaseVivariumClient):");
        pyi.AddRange(asyncClientDoc);
        pyi.Add("    def __init__(");
        pyi.Add("        self,");
        pyi.Add("        transport: SyncRpcTransport,");
        pyi.Add("        *,");
        pyi.Add("        default_timeout: float | None = None,");
        pyi.Add("    ) -> None:");
        pyi.AddRange(clientInitDoc);

        foreach ((string ns, string clsName) in asyncNsClasses)
        {
            py.Add($"        self.{ns} = {clsName}(self)");
            pyi.Add($"    {ns}: {clsName}");
        }

        List<string> listSessionsDoc = FormatGoogleDocstring(
            "Discovers live running host sessions on the current machine.",
            [
                (
                    "Args",
                    [
                        ("pid:", "Optional host process ID filter."),
                        ("window_title:", "Optional substring filter matched against the host window title."),
                        ("session_base_dir:", "Optional root directory overriding the OS default discovery path."),
                    ]),
                ("Returns", [(null, "Live :class:`SessionRecord` entries sorted newest first.")]),
            ],
            "    ");
        List<(string? Head, string Text)> connectArgs =
        [
            ("endpoint:", "Optional explicit Named Pipe or Unix Domain Socket path."),
            ("token:", "Optional explicit authentication token."),
            ("pid:", "Optional host process ID filter for session discovery."),
            ("window_title:", "Optional window title substring filter for session discovery."),
            ("session_base_dir:", "Optional root directory overriding the OS default discovery path."),
            ("default_timeout:", "Optional default RPC call timeout in seconds for the returned client."),
        ];
        List<(string? Head, string Text)> connectRaises =
        [
            ("VivariumDiscoveryError:", "If no matching live host session can be found."),
            ("VivariumAuthError:", "If handshake authentication fails (-32001)."),
            ("VivariumProtocolError:", "If the host returns malformed protocol frames."),
            ("VivariumError:", "If establishing the transport connection fails."),
        ];
        string connectSummary =
            $"Connects to a running host using explicit endpoint/token arguments, ``{schema.EnvPrefix}_*`` environment variables, or live session discovery.";
        List<string> connectDoc = FormatGoogleDocstring(
            connectSummary,
            [
                ("Args", connectArgs),
                ("Returns", [(null, "Connected :class:`AppClient` instance.")]),
                ("Raises", connectRaises),
            ],
            "    ");
        List<string> connectAsyncDoc = FormatGoogleDocstring(
            connectSummary,
            [
                ("Args", connectArgs),
                ("Returns", [(null, "Connected :class:`AsyncAppClient` instance.")]),
                ("Raises", connectRaises),
            ],
            "    ");

        py.AddRange([
            string.Empty,
            string.Empty,
            "def list_sessions(",
            "    *,",
            "    pid: int | None = None,",
            "    window_title: str | None = None,",
            "    session_base_dir: str | os.PathLike[str] | None = None,",
            ") -> list[SessionRecord]:",
        ]);
        py.AddRange(listSessionsDoc);
        py.AddRange([
            "    return discover_sessions(",
            "        APP_FOLDER_NAME,",
            "        pid=pid,",
            "        window_title=window_title,",
            "        session_base_dir=session_base_dir,",
            "    )",
            string.Empty,
            string.Empty,
            "def connect(",
            "    *,",
            "    endpoint: str | None = None,",
            "    token: str | None = None,",
            "    pid: int | None = None,",
            "    window_title: str | None = None,",
            "    session_base_dir: str | os.PathLike[str] | None = None,",
            "    default_timeout: float | None = None,",
            ") -> AppClient:",
        ]);
        py.AddRange(connectDoc);
        py.AddRange([
            "    resolved_ep, resolved_token = resolve_connection(",
            "        ENV_PREFIX,",
            "        APP_FOLDER_NAME,",
            "        endpoint=endpoint,",
            "        token=token,",
            "        pid=pid,",
            "        window_title=window_title,",
            "        session_base_dir=session_base_dir,",
            "    )",
            "    if resolved_ep == \"stdio\":",
            "        return AppClient(",
            "            SyncRpcTransport.connect_stdio(resolved_token or None),",
            "            default_timeout=default_timeout,",
            "        )",
            "    return AppClient(",
            "        SyncRpcTransport.connect_endpoint(resolved_ep, resolved_token),",
            "        default_timeout=default_timeout,",
            "    )",
            string.Empty,
            string.Empty,
            "async def connect_async(",
            "    *,",
            "    endpoint: str | None = None,",
            "    token: str | None = None,",
            "    pid: int | None = None,",
            "    window_title: str | None = None,",
            "    session_base_dir: str | os.PathLike[str] | None = None,",
            "    default_timeout: float | None = None,",
            ") -> AsyncAppClient:",
        ]);
        py.AddRange(connectAsyncDoc);
        py.AddRange([
            "    def _connect_blocking() -> SyncRpcTransport:",
            "        resolved_ep, resolved_token = resolve_connection(",
            "            ENV_PREFIX,",
            "            APP_FOLDER_NAME,",
            "            endpoint=endpoint,",
            "            token=token,",
            "            pid=pid,",
            "            window_title=window_title,",
            "            session_base_dir=session_base_dir,",
            "        )",
            "        if resolved_ep == \"stdio\":",
            "            return SyncRpcTransport.connect_stdio(resolved_token or None)",
            "        return SyncRpcTransport.connect_endpoint(resolved_ep, resolved_token)",
            string.Empty,
            "    transport = await asyncio.to_thread(_connect_blocking)",
            "    return AsyncAppClient(transport, default_timeout=default_timeout)",
        ]);

        pyi.AddRange([
            string.Empty,
            "def list_sessions(",
            "    *,",
            "    pid: int | None = None,",
            "    window_title: str | None = None,",
            "    session_base_dir: str | os.PathLike[str] | None = None,",
            ") -> list[SessionRecord]:",
        ]);
        pyi.AddRange(listSessionsDoc);
        pyi.AddRange([
            string.Empty,
            "def connect(",
            "    *,",
            "    endpoint: str | None = None,",
            "    token: str | None = None,",
            "    pid: int | None = None,",
            "    window_title: str | None = None,",
            "    session_base_dir: str | os.PathLike[str] | None = None,",
            "    default_timeout: float | None = None,",
            ") -> AppClient:",
        ]);
        pyi.AddRange(connectDoc);
        pyi.AddRange([
            string.Empty,
            "async def connect_async(",
            "    *,",
            "    endpoint: str | None = None,",
            "    token: str | None = None,",
            "    pid: int | None = None,",
            "    window_title: str | None = None,",
            "    session_base_dir: str | os.PathLike[str] | None = None,",
            "    default_timeout: float | None = None,",
            ") -> AsyncAppClient:",
        ]);
        pyi.AddRange(connectAsyncDoc);
        pyi.Add(string.Empty);

        var exports = new List<string>
        {
            "APP_FOLDER_NAME",
            "ENV_PREFIX",
            "PACKAGE_NAME",
            "AppClient",
            "AsyncAppClient",
            "AsyncBaseVivariumClient",
            "AsyncTransactionScope",
            "BaseVivariumClient",
            "SessionRecord",
            "SharedTensor",
            "SyncRpcTransport",
            "TensorRef",
            "TransactionScope",
            "VivariumAuthError",
            "VivariumCancelledError",
            "VivariumDiscoveryError",
            "VivariumError",
            "VivariumEventMessage",
            "VivariumHostError",
            "VivariumInvalidParamsError",
            "VivariumMethodNotFoundError",
            "VivariumProtocolError",
            "VivariumRpcError",
            "VivariumSharedMemoryError",
            "VivariumTransactionError",
            "VivariumValidationError",
            "connect",
            "connect_async",
            "list_sessions",
        };
        exports.AddRange(nsClasses.Select(static c => c.ClsName));
        exports.AddRange(asyncNsClasses.Select(static c => c.ClsName));
        exports.AddRange(sortedExportedTypes);
        exports = [.. exports
            .OrderBy(static s => IsortKey(s).Category)
            .ThenBy(static s => IsortKey(s).Lower, StringComparer.Ordinal)
            .ThenBy(static s => s, StringComparer.Ordinal)];

        py.Add(string.Empty);
        py.Add(string.Empty);
        AppendAllList(py, exports);
        py.Add(string.Empty);

        pyi.Add(string.Empty);
        AppendAllList(pyi, exports);
        pyi.Add(string.Empty);

        return (string.Join("\n", py), string.Join("\n", pyi));
    }

    private static void AppendFieldDecl(List<string> lines, string fname, string ann, string? defaultLiteral)
    {
        if (defaultLiteral is null)
        {
            string single = $"    {fname}: {ann}";
            if (single.Length <= 100)
            {
                lines.Add(single);
            }
            else
            {
                lines.Add($"    {fname}: (");
                lines.Add($"        {ann}");
                lines.Add("    )");
            }

            return;
        }

        string singleField = $"    {fname}: {ann} = {defaultLiteral}";
        if (singleField.Length <= 100)
        {
            lines.Add(singleField);
        }
        else if (defaultLiteral != "..." && $"    {fname}: {ann} = (".Length <= 100)
        {
            lines.Add($"    {fname}: {ann} = (");
            lines.Add($"        {defaultLiteral}");
            lines.Add("    )");
        }
        else if ($"    ) = {defaultLiteral}".Length <= 100)
        {
            lines.Add($"    {fname}: (");
            lines.Add($"        {ann}");
            lines.Add($"    ) = {defaultLiteral}");
        }
        else
        {
            lines.Add($"    {fname}: (");
            lines.Add($"        {ann}");
            lines.Add("    ) = (");
            lines.Add($"        {defaultLiteral}");
            lines.Add("    )");
        }
    }

    private static void AppendMethodHeader(
        List<string> lines,
        string actionName,
        List<(string Name, string? Ann, string? DefaultLit)> sigParts,
        string retAnn,
        bool trailingEllipsis,
        bool isAsync = false)
    {
        string defKw = isAsync ? "async def" : "def";
        string suffix = trailingEllipsis ? ": ..." : ":";
        var formattedParts = new List<string>(sigParts.Count);
        foreach ((string name, string? ann, string? dlit) in sigParts)
        {
            if (ann is null)
            {
                formattedParts.Add(name);
            }
            else if (dlit is null)
            {
                formattedParts.Add($"{name}: {ann}");
            }
            else
            {
                formattedParts.Add($"{name}: {ann} = {dlit}");
            }
        }

        string singleLine = $"    {defKw} {actionName}({string.Join(", ", formattedParts)}) -> {retAnn}{suffix}";
        if (singleLine.Length <= 98)
        {
            lines.Add(singleLine);
            return;
        }

        string openHeader = $"    {defKw} {actionName}(";
        lines.Add(openHeader.Length <= 100 ? openHeader : $"{openHeader}  # noqa: E501");
        for (int i = 0; i < sigParts.Count; i++)
        {
            (string name, string? ann, string? dlit) = sigParts[i];
            string formatted = formattedParts[i];
            string singleParam = $"        {formatted},";
            if (singleParam.Length <= 100 || ann is null)
            {
                lines.Add(singleParam);
            }
            else if (dlit is null)
            {
                string openParam = $"        {name}: (";
                lines.Add(openParam.Length <= 100 ? openParam : $"{openParam}  # noqa: E501");
                lines.Add($"            {ann}");
                lines.Add("        ),");
            }
            else if ($"        {name}: {ann} = (".Length <= 100)
            {
                lines.Add($"        {name}: {ann} = (");
                lines.Add($"            {dlit}");
                lines.Add("        ),");
            }
            else if ($"        ) = {dlit},".Length <= 100)
            {
                string openParam = $"        {name}: (";
                lines.Add(openParam.Length <= 100 ? openParam : $"{openParam}  # noqa: E501");
                lines.Add($"            {ann}");
                lines.Add($"        ) = {dlit},");
            }
            else
            {
                string openParam = $"        {name}: (";
                lines.Add(openParam.Length <= 100 ? openParam : $"{openParam}  # noqa: E501");
                lines.Add($"            {ann}");
                lines.Add("        ) = (");
                lines.Add($"            {dlit}");
                lines.Add("        ),");
            }
        }

        string retLine = $"    ) -> {retAnn}{suffix}";
        if (retLine.Length <= 100)
        {
            lines.Add(retLine);
        }
        else
        {
            lines.Add("    ) -> (");
            lines.Add($"        {retAnn}");
            lines.Add($"    ){suffix}");
        }
    }

    private static bool DescriptorUsesAny(VivariumTypeDescriptor? desc)
    {
        if (desc is null)
        {
            return false;
        }

        if (desc.Kind == "any")
        {
            return true;
        }

        return DescriptorUsesAny(desc.ElementType);
    }

    private static string PyTypeAnnotation(VivariumTypeDescriptor? desc)
    {
        if (desc is null)
        {
            return "None";
        }

        string baseAnn = desc.Kind switch
        {
            "bool" => "bool",
            "int" => "int",
            "float" => "float",
            "str" => "str",
            "tensor_ref" => "TensorRef",
            "dto" or "enum" => desc.TargetName ?? "Any",
            "array" => $"list[{PyTypeAnnotation(desc.ElementType)}]",
            "dict" => $"dict[str, {PyTypeAnnotation(desc.ElementType)}]",
            _ => "Any",
        };

        return (desc.Nullable && baseAnn != "Any") ? $"{baseAnn} | None" : baseAnn;
    }

    private static string ToWireExpr(string expr, VivariumTypeDescriptor desc)
    {
        if (desc.Kind is "bool" or "int" or "float" or "str" or "any")
        {
            return expr;
        }

        VivariumTypeDescriptor elem = desc.ElementType ?? new VivariumTypeDescriptor("any");
        string core = desc.Kind switch
        {
            "enum" => $"int({expr})",
            "tensor_ref" or "dto" => $"{expr}.to_wire()",
            "array" => $"[{ToWireExpr("_item", elem)} for _item in {expr}]",
            "dict" => $"{{str(_k): {ToWireExpr("_v", elem)} for _k, _v in {expr}.items()}}",
            _ => expr,
        };

        return desc.Nullable ? $"(None if {expr} is None else {core})" : core;
    }

    private static string FromWireExpr(string expr, VivariumTypeDescriptor desc)
    {
        VivariumTypeDescriptor elem = desc.ElementType ?? new VivariumTypeDescriptor("any");
        string core = desc.Kind switch
        {
            "bool" => $"bool({expr})",
            "int" => $"int({expr})",
            "float" => $"float({expr})",
            "str" => $"str({expr})",
            "enum" => $"{desc.TargetName}(int({expr}))",
            "tensor_ref" => $"TensorRef.from_wire({expr})",
            "dto" => $"{desc.TargetName}.from_wire({expr})",
            "array" => $"[{FromWireExpr("_item", elem)} for _item in {expr}]",
            "dict" => $"{{str(_k): {FromWireExpr("_v", elem)} for _k, _v in {expr}.items()}}",
            _ => expr,
        };

        return desc.Nullable ? $"(None if {expr} is None else {core})" : core;
    }

    private static void AppendIfIsNoneLines(List<string> lines, string expr, string indent)
    {
        string single = $"{indent}if {expr} is None";
        if (single.Length <= 100)
        {
            lines.Add(single);
            return;
        }

        string wrapped = $"{indent}    {expr}";
        lines.Add($"{indent}if (");
        lines.Add(wrapped.Length <= 100 ? wrapped : $"{wrapped}  # noqa: E501");
        lines.Add($"{indent}    is None");
        lines.Add($"{indent})");
    }

    private static void AppendForItemLines(List<string> lines, string expr, string indent)
    {
        string single = $"{indent}    for _item in {expr}";
        if (single.Length <= 100)
        {
            lines.Add(single);
            return;
        }

        string wrapped = $"{indent}        {expr}";
        lines.Add($"{indent}    for _item in (");
        lines.Add(wrapped.Length <= 100 ? wrapped : $"{wrapped}  # noqa: E501");
        lines.Add($"{indent}    )");
    }

    private static void AppendForDictItemsLines(List<string> lines, string expr, string indent)
    {
        string single = $"{indent}    for _k, _v in {expr}.items()";
        if (single.Length <= 100)
        {
            lines.Add(single);
            return;
        }

        string wrappedWithItems = $"{indent}        {expr}.items()";
        lines.Add($"{indent}    for _k, _v in (");
        if (wrappedWithItems.Length <= 100)
        {
            lines.Add(wrappedWithItems);
        }
        else
        {
            string wrappedExpr = $"{indent}        {expr}";
            lines.Add(wrappedExpr.Length <= 100 ? wrappedExpr : $"{wrappedExpr}  # noqa: E501");
            lines.Add($"{indent}        .items()");
        }

        lines.Add($"{indent}    )");
    }

    private static List<string> RenderToWireLines(string expr, VivariumTypeDescriptor desc, string indent)
    {
        string single = ToWireExpr(expr, desc);
        if (indent.Length + single.Length <= 100)
        {
            return [$"{indent}{single}"];
        }

        if (desc.Nullable)
        {
            VivariumTypeDescriptor nonNull = desc with { Nullable = false };
            string nonNullSingle = ToWireExpr(expr, nonNull);
            var lines = new List<string>
            {
                $"{indent}None",
            };
            AppendIfIsNoneLines(lines, expr, indent);
            if (indent.Length + 5 + nonNullSingle.Length <= 100)
            {
                lines.Add($"{indent}else {nonNullSingle}");
            }
            else
            {
                List<string> coreLines = RenderToWireLines(expr, nonNull, indent);
                string firstCore = coreLines[0][indent.Length..];
                if (indent.Length + 5 + firstCore.Length <= 100)
                {
                    lines.Add($"{indent}else {firstCore}");
                    for (int i = 1; i < coreLines.Count; i++)
                    {
                        lines.Add(coreLines[i]);
                    }
                }
                else
                {
                    lines.Add($"{indent}else (");
                    lines.AddRange(RenderToWireLines(expr, nonNull, indent + "    "));
                    lines.Add($"{indent})");
                }
            }

            return lines;
        }

        VivariumTypeDescriptor elem = desc.ElementType ?? new VivariumTypeDescriptor("any");
        if (desc.Kind == "array")
        {
            var lines = new List<string> { $"{indent}[" };
            lines.AddRange(RenderToWireLines("_item", elem, indent + "    "));
            AppendForItemLines(lines, expr, indent);
            lines.Add($"{indent}]");
            return lines;
        }

        if (desc.Kind == "dict")
        {
            string innerSingle = ToWireExpr("_v", elem);
            var lines = new List<string> { $"{indent}{{" };
            if (indent.Length + 13 + innerSingle.Length <= 100)
            {
                lines.Add($"{indent}    str(_k): {innerSingle}");
            }
            else
            {
                lines.Add($"{indent}    str(_k): (");
                lines.AddRange(RenderToWireLines("_v", elem, indent + "        "));
                lines.Add($"{indent}    )");
            }

            AppendForDictItemsLines(lines, expr, indent);
            lines.Add($"{indent}}}");
            return lines;
        }

        if (desc.Kind == "enum")
        {
            return
            [
                $"{indent}int(",
                $"{indent}    {expr}",
                $"{indent})",
            ];
        }

        return [$"{indent}{single}"];
    }

    private static List<string> RenderFromWireLines(string expr, VivariumTypeDescriptor desc, string indent)
    {
        string single = FromWireExpr(expr, desc);
        if (indent.Length + single.Length <= 100)
        {
            return [$"{indent}{single}"];
        }

        if (desc.Nullable)
        {
            VivariumTypeDescriptor nonNull = desc with { Nullable = false };
            string nonNullSingle = FromWireExpr(expr, nonNull);
            var lines = new List<string>
            {
                $"{indent}None",
            };
            AppendIfIsNoneLines(lines, expr, indent);
            if (indent.Length + 5 + nonNullSingle.Length <= 100)
            {
                lines.Add($"{indent}else {nonNullSingle}");
            }
            else
            {
                List<string> coreLines = RenderFromWireLines(expr, nonNull, indent);
                string firstCore = coreLines[0][indent.Length..];
                if (indent.Length + 5 + firstCore.Length <= 100)
                {
                    lines.Add($"{indent}else {firstCore}");
                    for (int i = 1; i < coreLines.Count; i++)
                    {
                        lines.Add(coreLines[i]);
                    }
                }
                else
                {
                    lines.Add($"{indent}else (");
                    lines.AddRange(RenderFromWireLines(expr, nonNull, indent + "    "));
                    lines.Add($"{indent})");
                }
            }

            return lines;
        }

        VivariumTypeDescriptor elem = desc.ElementType ?? new VivariumTypeDescriptor("any");
        if (desc.Kind == "array")
        {
            var lines = new List<string> { $"{indent}[" };
            lines.AddRange(RenderFromWireLines("_item", elem, indent + "    "));
            AppendForItemLines(lines, expr, indent);
            lines.Add($"{indent}]");
            return lines;
        }

        if (desc.Kind == "dict")
        {
            string innerSingle = FromWireExpr("_v", elem);
            var lines = new List<string> { $"{indent}{{" };
            if (indent.Length + 13 + innerSingle.Length <= 100)
            {
                lines.Add($"{indent}    str(_k): {innerSingle}");
            }
            else
            {
                lines.Add($"{indent}    str(_k): (");
                lines.AddRange(RenderFromWireLines("_v", elem, indent + "        "));
                lines.Add($"{indent}    )");
            }

            AppendForDictItemsLines(lines, expr, indent);
            lines.Add($"{indent}}}");
            return lines;
        }

        if (desc.Kind == "dto")
        {
            return
            [
                $"{indent}{desc.TargetName}.from_wire(",
                $"{indent}    {expr}",
                $"{indent})",
            ];
        }

        if (desc.Kind == "tensor_ref")
        {
            return
            [
                $"{indent}TensorRef.from_wire(",
                $"{indent}    {expr}",
                $"{indent})",
            ];
        }

        if (desc.Kind == "enum")
        {
            return
            [
                $"{indent}{desc.TargetName}(",
                $"{indent}    int({expr})",
                $"{indent})",
            ];
        }

        if (desc.Kind is "bool" or "int" or "float" or "str")
        {
            return
            [
                $"{indent}{desc.Kind}(",
                $"{indent}    {expr}",
                $"{indent})",
            ];
        }

        return [$"{indent}{single}"];
    }

    private static string SanitizeDocText(string? text)
    {
        string raw = (text ?? string.Empty).Trim();
        if (raw.Length == 0)
        {
            return string.Empty;
        }

        return raw
            .Replace("\r\n", "\n", StringComparison.Ordinal)
            .Replace("\r", "\n", StringComparison.Ordinal)
            .Replace("\\", "\\\\", StringComparison.Ordinal)
            .Replace("\"\"\"", "'''", StringComparison.Ordinal);
    }

    private static List<string> WrapPrefixedEntry(
        string firstPrefix,
        string contPrefix,
        string? head,
        string body,
        int maxCol = 94)
    {
        string safeBody = SanitizeDocText(body);
        string[] paragraphs = safeBody
            .Split('\n', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries);
        string joined = string.Join(" ", paragraphs);
        var result = new List<string>();

        if (head is null)
        {
            if (joined.Length == 0)
            {
                return result;
            }

            int width = Math.Max(40, maxCol - firstPrefix.Length);
            var wrapped = new List<string>();
            WrapLine(joined, width, wrapped);
            for (int i = 0; i < wrapped.Count; i++)
            {
                string prefix = i == 0 ? firstPrefix : contPrefix;
                string full = $"{prefix}{wrapped[i]}";
                result.Add(full.Length <= 100 ? full : $"{full}  # noqa: E501");
            }

            return result;
        }

        if (joined.Length == 0)
        {
            string fullHead = $"{firstPrefix}{head}";
            result.Add(fullHead.Length <= 100 ? fullHead : $"{fullHead}  # noqa: E501");
            return result;
        }

        string[] words = joined.Split(' ', StringSplitOptions.RemoveEmptyEntries);
        string single = $"{firstPrefix}{head} {joined}";
        if (single.Length <= maxCol)
        {
            result.Add(single);
            return result;
        }

        if (firstPrefix.Length + head.Length + 1 + words[0].Length > maxCol)
        {
            string fullHead = $"{firstPrefix}{head}";
            result.Add(fullHead.Length <= 100 ? fullHead : $"{fullHead}  # noqa: E501");
            int width = Math.Max(40, maxCol - contPrefix.Length);
            var wrapped = new List<string>();
            WrapLine(joined, width, wrapped);
            foreach (string ln in wrapped)
            {
                string full = $"{contPrefix}{ln}";
                result.Add(full.Length <= 100 ? full : $"{full}  # noqa: E501");
            }

            return result;
        }

        var current = new StringBuilder();
        current.Append(firstPrefix).Append(head);
        foreach (string word in words)
        {
            if (current.Length + 1 + word.Length <= maxCol)
            {
                current.Append(' ').Append(word);
            }
            else
            {
                string finished = current.ToString();
                result.Add(finished.Length <= 100 ? finished : $"{finished}  # noqa: E501");
                current.Clear();
                current.Append(contPrefix).Append(word);
            }
        }

        string last = current.ToString();
        result.Add(last.Length <= 100 ? last : $"{last}  # noqa: E501");
        return result;
    }

    private static List<string> FormatGoogleDocstring(
        string? summary,
        List<(string Title, List<(string? Head, string Text)> Entries)> sections,
        string indent)
    {
        string safeSummary = SanitizeDocText(summary);
        var bodyLines = new List<string>();
        if (safeSummary.Length > 0)
        {
            int maxContentWidth = Math.Max(40, 94 - indent.Length);
            string[] rawLines = safeSummary
                .Split('\n', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries);
            var wrapped = new List<string>();
            foreach (string raw in rawLines)
            {
                WrapLine(raw, maxContentWidth, wrapped);
            }

            foreach (string line in wrapped)
            {
                string full = $"{indent}{line}";
                bodyLines.Add(full.Length <= 100 ? full : $"{full}  # noqa: E501");
            }
        }

        foreach ((string title, List<(string? Head, string Text)> entries) in sections)
        {
            if (entries.Count == 0)
            {
                continue;
            }

            if (bodyLines.Count > 0)
            {
                bodyLines.Add(string.Empty);
            }

            bodyLines.Add($"{indent}{title}:");
            string firstPrefix = $"{indent}    ";
            string contPrefix = $"{indent}        ";
            foreach ((string? head, string text) in entries)
            {
                bodyLines.AddRange(WrapPrefixedEntry(firstPrefix, contPrefix, head, text, 94));
            }
        }

        if (bodyLines.Count == 0)
        {
            return [];
        }

        if (bodyLines.Count == 1 &&
            !bodyLines[0].EndsWith('"') &&
            (bodyLines[0].Length + 6) <= 98)
        {
            return [$"{indent}\"\"\"{bodyLines[0][indent.Length..]}\"\"\""];
        }

        var output = new List<string>(bodyLines.Count + 2) { $"{indent}\"\"\"" };
        output.AddRange(bodyLines);
        output.Add($"{indent}\"\"\"");
        return output;
    }

    private static List<string> FormatDocstring(string? summary, string indent) =>
        FormatGoogleDocstring(summary, [], indent);

    private static void WrapLine(string text, int maxWidth, List<string> output)
    {
        if (text.Length <= maxWidth)
        {
            output.Add(text);
            return;
        }

        string[] words = text.Split(' ', StringSplitOptions.RemoveEmptyEntries);
        var current = new StringBuilder();
        foreach (string word in words)
        {
            if (current.Length == 0)
            {
                current.Append(word);
            }
            else if (current.Length + 1 + word.Length <= maxWidth)
            {
                current.Append(' ').Append(word);
            }
            else
            {
                output.Add(current.ToString());
                current.Clear();
                current.Append(word);
            }
        }

        if (current.Length > 0)
        {
            output.Add(current.ToString());
        }
    }
}
