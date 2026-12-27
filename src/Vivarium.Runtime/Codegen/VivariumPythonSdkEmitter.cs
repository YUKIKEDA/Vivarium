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
            py.Add(string.Empty);
            py.Add(string.Empty);
            py.Add($"class {enumDef.Name}(IntEnum):");

            pyi.Add(string.Empty);
            pyi.Add($"class {enumDef.Name}(IntEnum):");

            bool hasDoc = AppendDocstring(py, enumDef.Summary, "    ");
            AppendDocstring(pyi, enumDef.Summary, "    ");

            if (enumDef.Members.Length == 0)
            {
                py.Add("    pass");
                if (!hasDoc)
                {
                    pyi.Add("    ...");
                }
            }

            foreach (VivariumEnumMemberSchema mem in enumDef.Members)
            {
                string line = string.Create(CultureInfo.InvariantCulture, $"    {mem.Name} = {mem.Value}");
                py.Add(line);
                pyi.Add(line);
            }
        }

        foreach (VivariumDtoSchema dto in schema.Dtos)
        {
            exported.Add(dto.Name);
            py.Add(string.Empty);
            py.Add(string.Empty);
            py.Add("@dataclass(frozen=True, slots=True)");
            py.Add($"class {dto.Name}:");

            pyi.Add(string.Empty);
            pyi.Add("@dataclass(frozen=True, slots=True)");
            pyi.Add($"class {dto.Name}:");

            AppendDocstring(py, dto.Summary, "    ");
            AppendDocstring(pyi, dto.Summary, "    ");

            foreach (VivariumFieldSchema fld in dto.Fields)
            {
                string fname = SanitizePythonIdentifier(fld.PythonName, avoidSelf: true);
                string ann = PyTypeAnnotation(fld.Type);
                if (fld.HasDefault)
                {
                    string dlit = string.IsNullOrEmpty(fld.DefaultPythonLiteral) ? "None" : fld.DefaultPythonLiteral;
                    py.Add($"    {fname}: {ann} = {dlit}");
                    pyi.Add($"    {fname}: {ann} = ...");
                }
                else
                {
                    py.Add($"    {fname}: {ann}");
                    pyi.Add($"    {fname}: {ann}");
                }
            }

            py.Add(string.Empty);
            py.Add("    def to_wire(self) -> dict[str, Any]:");
            pyi.Add("    def to_wire(self) -> dict[str, Any]: ...");

            if (dto.Fields.Length == 0)
            {
                py.Add("        return {}");
            }
            else
            {
                py.Add("        return {");
                foreach (VivariumFieldSchema fld in dto.Fields)
                {
                    string fname = SanitizePythonIdentifier(fld.PythonName, avoidSelf: true);
                    string conv = ToWireExpr($"self.{fname}", fld.Type);
                    py.Add($"            \"{fld.WireName}\": {conv},");
                }

                py.Add("        }");
            }

            py.Add(string.Empty);
            py.Add("    @classmethod");
            py.Add($"    def from_wire(cls, raw: dict[str, Any]) -> {dto.Name}:");
            pyi.Add("    @classmethod");
            pyi.Add($"    def from_wire(cls, raw: dict[str, Any]) -> {dto.Name}: ...");

            if (dto.Fields.Length == 0)
            {
                py.Add("        _ = raw");
                py.Add("        return cls()");
            }
            else
            {
                var argLines = new List<string>();
                foreach (VivariumFieldSchema fld in dto.Fields)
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
                            argLines.Add($"            {fname}=(");
                            argLines.Add($"                {defaultLit}");
                            argLines.Add($"                if \"{fld.WireName}\" not in raw");
                            argLines.Add($"                else {valExpr}");
                            argLines.Add("            ),");
                        }
                    }
                    else if (fld.Type.Nullable)
                    {
                        string rawVar = $"_raw_{fname}";
                        py.Add($"        {rawVar} = raw.get(\"{fld.WireName}\")");
                        string conv = FromWireExpr(rawVar, fld.Type);
                        argLines.Add($"            {fname}={conv},");
                    }
                    else
                    {
                        string conv = FromWireExpr($"raw[\"{fld.WireName}\"]", fld.Type);
                        argLines.Add($"            {fname}={conv},");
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
        py.Add($"__all__ = [{string.Join(", ", allNames.Select(static n => $"\"{n}\""))}]");
        py.Add(string.Empty);
        pyi.Add(string.Empty);

        return (string.Join("\n", py), string.Join("\n", pyi), exported);
    }

    private static (string Py, string Pyi) RenderInitModules(VivariumSchema schema, List<string> exportedTypes)
    {
        List<string> sortedExportedTypes = [.. exportedTypes.OrderBy(static n => n, StringComparer.Ordinal)];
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
            "import os",
            "from typing import Any",
            string.Empty,
            "from ._client import BaseVivariumClient",
            "from ._discovery import SessionRecord, discover_sessions, resolve_connection",
            "from ._errors import (",
            "    VivariumAuthError,",
            "    VivariumCancelledError,",
            "    VivariumDiscoveryError,",
            "    VivariumError,",
            "    VivariumHostError,",
            "    VivariumInvalidParamsError,",
            "    VivariumMethodNotFoundError,",
            "    VivariumRpcError,",
            "    VivariumSharedMemoryError,",
            "    VivariumTransactionError,",
            "    VivariumValidationError,",
            ")",
            "from ._shm import SharedTensor, TensorRef",
            "from ._transaction import TransactionScope",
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
            "from ._client import BaseVivariumClient as BaseVivariumClient",
            "from ._discovery import SessionRecord as SessionRecord",
            "from ._errors import VivariumAuthError as VivariumAuthError",
            "from ._errors import VivariumCancelledError as VivariumCancelledError",
            "from ._errors import VivariumDiscoveryError as VivariumDiscoveryError",
            "from ._errors import VivariumError as VivariumError",
            "from ._errors import VivariumHostError as VivariumHostError",
            "from ._errors import VivariumInvalidParamsError as VivariumInvalidParamsError",
            "from ._errors import VivariumMethodNotFoundError as VivariumMethodNotFoundError",
            "from ._errors import VivariumRpcError as VivariumRpcError",
            "from ._errors import VivariumSharedMemoryError as VivariumSharedMemoryError",
            "from ._errors import VivariumTransactionError as VivariumTransactionError",
            "from ._errors import VivariumValidationError as VivariumValidationError",
            "from ._shm import SharedTensor as SharedTensor",
            "from ._shm import TensorRef as TensorRef",
            "from ._transaction import TransactionScope as TransactionScope",
            "from ._transport import SyncRpcTransport as SyncRpcTransport",
            "from ._transport import VivariumEventMessage as VivariumEventMessage",
        ]);

        if (sortedExportedTypes.Count > 0)
        {
            py.Add($"from .types import {string.Join(", ", sortedExportedTypes)}");
            foreach (string t in sortedExportedTypes)
            {
                pyi.Add($"from .types import {t} as {t}");
            }
        }

        py.Add(string.Empty);
        py.Add($"PACKAGE_NAME = \"{schema.PackageName}\"");
        py.Add($"ENV_PREFIX = \"{schema.EnvPrefix}\"");
        py.Add($"APP_FOLDER_NAME = \"{schema.AppFolderName}\"");

        pyi.Add(string.Empty);
        pyi.Add("PACKAGE_NAME: str");
        pyi.Add("ENV_PREFIX: str");
        pyi.Add("APP_FOLDER_NAME: str");

        var nsClasses = new List<(string Ns, string ClsName)>();
        foreach (KeyValuePair<string, List<VivariumMethodSchema>> kv in byNs)
        {
            string ns = kv.Key;
            string clsName = string.Concat(ns.Split('_', StringSplitOptions.RemoveEmptyEntries)
                .Select(static p => char.ToUpperInvariant(p[0]) + p[1..])) + "Namespace";
            nsClasses.Add((ns, clsName));

            py.Add(string.Empty);
            py.Add(string.Empty);
            py.Add($"class {clsName}:");
            py.Add($"    \"\"\"Operations under the ``{ns}`` CQRS namespace.\"\"\"");
            py.Add(string.Empty);
            py.Add("    def __init__(self, client: BaseVivariumClient) -> None:");
            py.Add("        self._client = client");

            pyi.Add(string.Empty);
            pyi.Add($"class {clsName}:");
            pyi.Add("    def __init__(self, client: BaseVivariumClient) -> None: ...");

            foreach (VivariumMethodSchema m in kv.Value)
            {
                string actionName = SanitizePythonIdentifier(m.ActionName);
                string retAnn = PyTypeAnnotation(m.ReturnType);
                var sigParts = new List<string> { "self" };
                if (m.Parameters.Length > 0)
                {
                    sigParts.Add("*");
                    foreach (VivariumFieldSchema p in m.Parameters)
                    {
                        string pname = SanitizePythonIdentifier(p.PythonName, avoidSelf: true);
                        string pann = PyTypeAnnotation(p.Type);
                        if (p.HasDefault)
                        {
                            string dlit = string.IsNullOrEmpty(p.DefaultPythonLiteral) ? "None" : p.DefaultPythonLiteral;
                            sigParts.Add($"{pname}: {pann} = {dlit}");
                        }
                        else
                        {
                            sigParts.Add($"{pname}: {pann}");
                        }
                    }
                }

                bool hasDoc = !string.IsNullOrWhiteSpace(m.Summary);
                py.Add(string.Empty);
                AppendMethodHeader(py, actionName, sigParts, retAnn, trailingEllipsis: false);
                AppendDocstring(py, m.Summary, "        ");

                AppendMethodHeader(pyi, actionName, sigParts, retAnn, trailingEllipsis: !hasDoc);
                if (hasDoc)
                {
                    AppendDocstring(pyi, m.Summary, "        ");
                }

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
                        py.Add($"            \"{p.WireName}\": {conv},");
                    }

                    py.Add("        }");
                }

                bool hasRet = m.ReturnType is not null;
                string callStmt = string.Equals(m.Kind, "query", StringComparison.Ordinal)
                    ? $"self._client._call_query(\"{m.Method}\", payload)"
                    : $"self._client._call_command(\"{m.Method}\", payload, has_result={(hasRet ? "True" : "False")})";

                if (!hasRet || m.ReturnType is null)
                {
                    py.Add($"        {callStmt}");
                }
                else
                {
                    py.Add($"        raw_res = {callStmt}");
                    py.Add($"        return {FromWireExpr("raw_res", m.ReturnType)}");
                }
            }
        }

        py.Add(string.Empty);
        py.Add(string.Empty);
        py.Add("class AppClient(BaseVivariumClient):");
        py.Add($"    \"\"\"Typed synchronous client for ``{schema.PackageName}``.\"\"\"");
        py.Add(string.Empty);
        py.Add("    def __init__(self, transport: SyncRpcTransport) -> None:");
        py.Add("        super().__init__(transport)");

        pyi.Add(string.Empty);
        pyi.Add("class AppClient(BaseVivariumClient):");
        pyi.Add("    def __init__(self, transport: SyncRpcTransport) -> None: ...");

        foreach ((string ns, string clsName) in nsClasses)
        {
            py.Add($"        self.{ns} = {clsName}(self)");
            pyi.Add($"    {ns}: {clsName}");
        }

        py.AddRange([
            string.Empty,
            string.Empty,
            "def list_sessions(",
            "    *,",
            "    pid: int | None = None,",
            "    window_title: str | None = None,",
            "    session_base_dir: str | os.PathLike[str] | None = None,",
            ") -> list[SessionRecord]:",
            "    \"\"\"Discovers live running host sessions on the current machine.\"\"\"",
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
            ") -> AppClient:",
            "    \"\"\"Connects automatically via environment variables or live session discovery.\"\"\"",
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
            "        return AppClient(SyncRpcTransport.connect_stdio(resolved_token or None))",
            "    return AppClient(SyncRpcTransport.connect_endpoint(resolved_ep, resolved_token))",
        ]);

        pyi.AddRange([
            string.Empty,
            "def list_sessions(",
            "    *,",
            "    pid: int | None = None,",
            "    window_title: str | None = None,",
            "    session_base_dir: str | os.PathLike[str] | None = None,",
            ") -> list[SessionRecord]: ...",
            string.Empty,
            "def connect(",
            "    *,",
            "    endpoint: str | None = None,",
            "    token: str | None = None,",
            "    pid: int | None = None,",
            "    window_title: str | None = None,",
            "    session_base_dir: str | os.PathLike[str] | None = None,",
            ") -> AppClient: ...",
            string.Empty,
        ]);

        var exports = new List<string>
        {
            "APP_FOLDER_NAME",
            "ENV_PREFIX",
            "PACKAGE_NAME",
            "AppClient",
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
            "VivariumRpcError",
            "VivariumSharedMemoryError",
            "VivariumTransactionError",
            "VivariumValidationError",
            "connect",
            "list_sessions",
        };
        exports.AddRange(nsClasses.Select(static c => c.ClsName));
        exports.AddRange(sortedExportedTypes);
        exports = [.. exports.OrderBy(static s => s.All(static c => !char.IsLower(c)) ? 0 : (char.IsUpper(s[0]) ? 1 : 2)).ThenBy(static s => s, StringComparer.Ordinal)];

        py.Add(string.Empty);
        py.Add(string.Empty);
        py.Add("    # Exported public symbols");
        py.RemoveAt(py.Count - 1);
        py.Add($"__all__ = [");
        foreach (string item in exports)
        {
            py.Add($"    \"{item}\",");
        }

        py.Add("]");
        py.Add(string.Empty);

        return (string.Join("\n", py), string.Join("\n", pyi));
    }

    private static void AppendMethodHeader(
        List<string> lines,
        string actionName,
        List<string> sigParts,
        string retAnn,
        bool trailingEllipsis)
    {
        string suffix = trailingEllipsis ? ": ..." : ":";
        string singleLine = $"    def {actionName}({string.Join(", ", sigParts)}) -> {retAnn}{suffix}";
        if (singleLine.Length <= 98)
        {
            lines.Add(singleLine);
            return;
        }

        lines.Add($"    def {actionName}(");
        foreach (string part in sigParts)
        {
            lines.Add($"        {part},");
        }

        lines.Add($"    ) -> {retAnn}{suffix}");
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

    private static bool AppendDocstring(List<string> target, string? summary, string indent)
    {
        if (string.IsNullOrWhiteSpace(summary))
        {
            return false;
        }

        string safe = summary.Trim().Replace("\"\"\"", "'''", StringComparison.Ordinal);
        string[] rawLines = safe
            .Split('\n', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries);

        int maxContentWidth = Math.Max(40, 94 - indent.Length);
        var wrapped = new List<string>();
        foreach (string raw in rawLines)
        {
            WrapLine(raw, maxContentWidth, wrapped);
        }

        if (wrapped.Count == 1 && (indent.Length + wrapped[0].Length + 6) <= 98)
        {
            target.Add($"{indent}\"\"\"{wrapped[0]}\"\"\"");
            return true;
        }

        target.Add($"{indent}\"\"\"");
        foreach (string line in wrapped)
        {
            target.Add($"{indent}{line}");
        }

        target.Add($"{indent}\"\"\"");
        return true;
    }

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
