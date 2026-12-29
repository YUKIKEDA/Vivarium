/// @file sdk_emitter_client.cpp
/// @brief Sync/async client, namespace proxy, `__init__.py`/`.pyi`, and `pyproject.toml` generation.

#include <algorithm>
#include <cctype>
#include <map>
#include <vector>

#include "sdk_emitter_internal.hpp"

namespace vivarium::sdk_emitter_internal
{

    /// @brief Appends a sync or async method signature wrapped to ruff line-length limits.
    /// @param[in,out] lines Output line list to append to.
    /// @param[in] action Sanitized Python method name.
    /// @param[in] sig_parts Ordered parameter tokens including `self` and optional `*`.
    /// @param[in] ret_ann Python return type annotation.
    /// @param[in] trailing_ellipsis True to terminate the header with `: ...` for `.pyi` stubs.
    /// @param[in] is_async True to emit `async def` instead of `def`.
    void append_method_header(
        std::vector<std::string>& lines,
        const std::string& action,
        const std::vector<SigPart>& sig_parts,
        const std::string& ret_ann,
        bool trailing_ellipsis,
        bool is_async
    )
    {
        const std::string def_kw = is_async ? "async def" : "def";
        const std::string suffix = trailing_ellipsis ? ": ..." : ":";

        std::vector<std::string> formatted;
        formatted.reserve(sig_parts.size());
        for (const SigPart& p : sig_parts)
        {
            if (!p.ann.has_value())
            {
                formatted.push_back(p.name);
            }
            else if (!p.dlit.has_value())
            {
                formatted.push_back(p.name + ": " + *p.ann);
            }
            else
            {
                formatted.push_back(p.name + ": " + *p.ann + " = " + *p.dlit);
            }
        }

        const std::string single =
            "    " + def_kw + " " + action + "(" + join_strings(formatted, ", ") + ") -> " + ret_ann + suffix;
        // Keep single-line method headers <=98 cols; otherwise expand parameters one per line.
        if (single.size() <= 98)
        {
            lines.push_back(single);
            return;
        }

        const std::string open_header = "    " + def_kw + " " + action + "(";
        lines.push_back(open_header.size() <= 100 ? open_header : open_header + "  # noqa: E501");
        for (std::size_t i = 0; i < sig_parts.size(); ++i)
        {
            const SigPart& p = sig_parts[i];
            const std::string single_param = "        " + formatted[i] + ",";
            if (single_param.size() <= 100 || !p.ann.has_value())
            {
                lines.push_back(single_param);
            }
            else if (!p.dlit.has_value())
            {
                const std::string open_param = "        " + p.name + ": (";
                lines.push_back(open_param.size() <= 100 ? open_param : open_param + "  # noqa: E501");
                lines.push_back("            " + *p.ann);
                lines.push_back("        ),");
            }
            else if (("        " + p.name + ": " + *p.ann + " = (").size() <= 100)
            {
                lines.push_back("        " + p.name + ": " + *p.ann + " = (");
                lines.push_back("            " + *p.dlit);
                lines.push_back("        ),");
            }
            else if (("        ) = " + *p.dlit + ",").size() <= 100)
            {
                const std::string open_param = "        " + p.name + ": (";
                lines.push_back(open_param.size() <= 100 ? open_param : open_param + "  # noqa: E501");
                lines.push_back("            " + *p.ann);
                lines.push_back("        ) = " + *p.dlit + ",");
            }
            else
            {
                const std::string open_param = "        " + p.name + ": (";
                lines.push_back(open_param.size() <= 100 ? open_param : open_param + "  # noqa: E501");
                lines.push_back("            " + *p.ann);
                lines.push_back("        ) = (");
                lines.push_back("            " + *p.dlit);
                lines.push_back("        ),");
            }
        }

        const std::string ret_line = "    ) -> " + ret_ann + suffix;
        if (ret_line.size() <= 100)
        {
            lines.push_back(ret_line);
        }
        else
        {
            lines.push_back("    ) -> (");
            lines.push_back("        " + ret_ann);
            lines.push_back("    )" + suffix);
        }
    }

    /// @brief Renders the generated package's `pyproject.toml` metadata file.
    /// @param[in] package_name Python import package name (underscores are hyphenated for PyPI dist name).
    /// @return LF-terminated `pyproject.toml` contents.
    std::string render_pyproject_toml(const std::string& package_name)
    {
        // PEP 503/setuptools convention: normalize underscores to hyphens in distribution name.
        const std::string dist_name = replace_all(package_name, "_", "-");
        std::vector<std::string> lines = {
            "[build-system]",
            "requires = [\"setuptools>=68\"]",
            "build-backend = \"setuptools.build_meta\"",
            "",
            "[project]",
            "name = \"" + dist_name + "\"",
            "version = \"0.1.0\"",
            "description = \"Auto-generated Vivarium Python SDK for " + package_name + ".\"",
            "requires-python = \">=3.11\"",
            "",
            "[tool.setuptools.packages.find]",
            "where = [\".\"]",
            "include = [\"" + package_name + "*\"]",
            "",
            "[tool.setuptools.package-data]",
            "\"" + package_name + "\" = [\"py.typed\", \"*.pyi\"]",
        };
        return join_lines_lf(lines) + "\n";
    }

    /// @brief Converts a snake_case CQRS namespace into its PascalCase proxy class name.
    /// @param[in] ns Sanitized Python namespace identifier (e.g. `scene_graph`).
    /// @return Class name with `Namespace` suffix (e.g. `SceneGraphNamespace`).
    std::string build_namespace_class_name(const std::string& ns)
    {
        std::string out;
        std::size_t pos = 0;
        while (pos <= ns.size())
        {
            std::size_t sep = ns.find('_', pos);
            std::string_view part = (sep == std::string::npos) ? std::string_view(ns).substr(pos)
                                                               : std::string_view(ns).substr(pos, sep - pos);
            if (!part.empty())
            {
                out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(part[0]))));
                out.append(part.substr(1));
            }
            if (sep == std::string::npos)
            {
                break;
            }
            pos = sep + 1;
        }
        out.append("Namespace");
        return out;
    }

    /// @brief Generates `__init__.py` and `__init__.pyi` with sync/async clients and namespace proxies.
    /// @details Groups RPC methods by CQRS namespace, sorts type imports and `__all__` exports
    /// with `isort_key`, emits keyword-only typed methods, and wires `connect`/`connect_async`
    /// helpers around session discovery and transport creation.
    /// @param[in] schema Parsed contract schema describing package metadata and RPC methods.
    /// @param[in] exported_types Enum and DTO names exported from `types.py`.
    /// @return Pair of rendered `(__init__.py, __init__.pyi)` contents.
    std::pair<std::string, std::string> render_init_modules(
        const Schema& schema, const std::vector<std::string>& exported_types
    )
    {
        const std::string pkg_name = schema.package_name;
        const std::string env_prefix = schema.env_prefix.empty() ? ascii_to_upper(pkg_name) : schema.env_prefix;
        const std::string app_folder = schema.app_folder_name.empty() ? pkg_name : schema.app_folder_name;

        // Sort exported types with isort rules so generated imports stay ruff-clean.
        std::vector<std::string> sorted_types = exported_types;
        std::ranges::sort(sorted_types, [](const std::string& a, const std::string& b) {
            return isort_key(a) < isort_key(b);
        });

        std::map<std::string, std::vector<const MethodSchema*>> by_ns;
        bool any_in_stub = false;
        for (const MethodSchema& m : schema.methods)
        {
            std::string raw_ns = trim_ascii(m.ns).empty() ? "core" : m.ns;
            std::string ns = sanitize_python_ident(raw_ns);
            by_ns[ns].push_back(&m);
            if (m.return_type.has_value() && descriptor_uses_any(&*m.return_type))
            {
                any_in_stub = true;
            }
            for (const FieldSchema& p : m.parameters)
            {
                if (descriptor_uses_any(&p.type))
                {
                    any_in_stub = true;
                }
            }
        }

        std::vector<std::string> py = {
            "\"\"\"Auto-generated Vivarium Python SDK for ``" + pkg_name + "``.\"\"\"",
            "",
            "from __future__ import annotations",
            "",
            "import asyncio",
            "import os",
            "from typing import Any",
            "",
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

        std::vector<std::string> pyi = {"import os"};
        if (any_in_stub)
        {
            pyi.push_back("from typing import Any");
        }
        std::vector<std::string> pyi_core = {
            "",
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
        };
        pyi.insert(pyi.end(), pyi_core.begin(), pyi_core.end());

        append_types_import(py, sorted_types);
        append_types_import(pyi, sorted_types);

        py.push_back("");
        py.push_back("PACKAGE_NAME = \"" + pkg_name + "\"");
        py.push_back("ENV_PREFIX = \"" + env_prefix + "\"");
        py.push_back("APP_FOLDER_NAME = \"" + app_folder + "\"");

        pyi.push_back("");
        pyi.push_back("PACKAGE_NAME: str");
        pyi.push_back("ENV_PREFIX: str");
        pyi.push_back("APP_FOLDER_NAME: str");

        std::vector<std::pair<std::string, std::string>> ns_classes;
        std::vector<std::pair<std::string, std::string>> async_ns_classes;

        // Emit synchronous proxy classes first, then async counterparts for each CQRS namespace.
        for (bool is_async : {false, true})
        {
            for (const auto& [ns, methods] : by_ns)
            {
                const std::string base_cls = build_namespace_class_name(ns);
                const std::string cls_name = is_async ? ("Async" + base_cls) : base_cls;
                const std::string client_type = is_async ? "AsyncBaseVivariumClient" : "BaseVivariumClient";
                const std::string await_prefix = is_async ? "await " : "";
                if (is_async)
                {
                    async_ns_classes.emplace_back(ns, cls_name);
                }
                else
                {
                    ns_classes.emplace_back(ns, cls_name);
                }

                const std::string doc_prefix = is_async ? "Async o" : "O";
                auto ns_doc =
                    format_docstring(str_cat(doc_prefix, "perations under the ``", ns, "`` CQRS namespace."), "    ");
                auto ns_init_doc = format_google_docstring(
                    std::string("Initializes the namespace proxy."),
                    {
                        DocSection{
                                   "Args", {DocEntry{std::string("client:"), "Owning :class:`" + client_type + "` instance."}}
                        }
                },
                    "        "
                );
                py.push_back("");
                py.push_back("");
                py.push_back("class " + cls_name + ":");
                py.insert(py.end(), ns_doc.begin(), ns_doc.end());
                py.push_back("");
                py.push_back(str_cat("    def __init__(self, client: ", client_type, ") -> None:"));
                py.insert(py.end(), ns_init_doc.begin(), ns_init_doc.end());
                py.push_back("        self._client = client");

                pyi.push_back("");
                pyi.push_back(str_cat("class ", cls_name, ":"));
                pyi.insert(pyi.end(), ns_doc.begin(), ns_doc.end());
                pyi.push_back(str_cat("    def __init__(self, client: ", client_type, ") -> None:"));
                pyi.insert(pyi.end(), ns_init_doc.begin(), ns_init_doc.end());

                for (const MethodSchema* m : methods)
                {
                    const std::string action = sanitize_python_ident(m->action_name);
                    const std::string ret_ann =
                        m->return_type.has_value() ? py_type_annotation(&*m->return_type) : "None";

                    std::vector<SigPart> sig_parts;
                    sig_parts.push_back(SigPart{"self", std::nullopt, std::nullopt});
                    // Expose all RPC parameters as keyword-only arguments after '*' for forward compatibility.
                    if (!m->parameters.empty())
                    {
                        sig_parts.push_back(SigPart{"*", std::nullopt, std::nullopt});
                        for (const FieldSchema& p : m->parameters)
                        {
                            const std::string pname = sanitize_python_ident(p.python_name, /*avoid_self=*/true);
                            const std::string pann = py_type_annotation(&p.type);
                            if (p.has_default)
                            {
                                const std::string dlit =
                                    (p.default_python_literal.has_value() && !p.default_python_literal->empty())
                                    ? *p.default_python_literal
                                    : "None";
                                sig_parts.push_back(SigPart{pname, pann, dlit});
                            }
                            else
                            {
                                sig_parts.push_back(SigPart{pname, pann, std::nullopt});
                            }
                        }
                    }

                    std::string m_summary = trimmed_or_empty(m->summary);
                    if (m_summary.empty())
                    {
                        m_summary = m->method.size() <= 48u
                            ? str_cat("Invokes the ``", m->method, "`` ", m->kind, " RPC.")
                            : str_cat("Invokes this ", m->kind, " RPC endpoint.");
                    }
                    std::vector<DocSection> m_sections;
                    if (!m->parameters.empty())
                    {
                        std::vector<DocEntry> p_entries;
                        for (const FieldSchema& p : m->parameters)
                        {
                            const std::string pname = sanitize_python_ident(p.python_name, /*avoid_self=*/true);
                            std::string psum = trimmed_or_empty(p.summary);
                            if (psum.empty())
                            {
                                psum = p.wire_name.size() <= 48u ? str_cat("Parameter ``", p.wire_name, "``.")
                                                                 : "Parameter value.";
                            }
                            p_entries.push_back(DocEntry{pname + ":", std::move(psum)});
                        }
                        m_sections.push_back(DocSection{"Args", std::move(p_entries)});
                    }
                    if (m->return_type.has_value())
                    {
                        std::string rsum = trimmed_or_empty(m->return_summary);
                        if (rsum.empty())
                        {
                            rsum = "Decoded RPC response payload.";
                        }
                        std::optional<std::string> r_head =
                            ret_ann.size() <= 48u ? std::optional<std::string>(ret_ann + ":") : std::nullopt;
                        m_sections.push_back(DocSection{"Returns", {DocEntry{std::move(r_head), std::move(rsum)}}});
                    }
                    m_sections.push_back(
                        DocSection{
                            "Raises",
                            {
                              DocEntry{
                                    std::string("VivariumValidationError:"), "If domain validation fails (-32002)."
                                }, DocEntry{std::string("VivariumInvalidParamsError:"), "If wire parameters are invalid."},
                              DocEntry{std::string("VivariumCancelledError:"), "If the call is cancelled (-32003)."},
                              DocEntry{
                                    std::string("VivariumRpcError:"), "If the host returns another JSON-RPC error."
                                }, }
                    }
                    );
                    auto m_doc = format_google_docstring(m_summary, m_sections, "        ");

                    py.push_back("");
                    append_method_header(py, action, sig_parts, ret_ann, /*trailing_ellipsis=*/false, is_async);
                    py.insert(py.end(), m_doc.begin(), m_doc.end());

                    append_method_header(
                        pyi, action, sig_parts, ret_ann, /*trailing_ellipsis=*/m_doc.empty(), is_async
                    );
                    pyi.insert(pyi.end(), m_doc.begin(), m_doc.end());

                    if (m->parameters.empty())
                    {
                        py.push_back("        payload: dict[str, Any] = {}");
                    }
                    else
                    {
                        py.push_back("        payload: dict[str, Any] = {");
                        for (const FieldSchema& p : m->parameters)
                        {
                            const std::string pname = sanitize_python_ident(p.python_name, /*avoid_self=*/true);
                            const std::string conv = to_wire_expr(pname, p.type);
                            const std::string single_entry = str_cat("            \"", p.wire_name, "\": ", conv, ",");
                            if (single_entry.size() <= 100)
                            {
                                py.push_back(single_entry);
                            }
                            else
                            {
                                const std::string open_key = str_cat("            \"", p.wire_name, "\": (");
                                py.push_back(open_key.size() <= 100 ? open_key : str_cat(open_key, "  # noqa: E501"));
                                auto inner = render_to_wire_lines(pname, p.type, "                ");
                                py.insert(py.end(), inner.begin(), inner.end());
                                py.push_back("            ),");
                            }
                        }
                        py.push_back("        }");
                    }

                    // Dispatch queries vs commands through their corresponding base client helpers.
                    const bool has_ret = m->return_type.has_value();
                    const std::string call_stmt = (m->kind == "query")
                        ? str_cat(await_prefix, "self._client._call_query(\"", m->method, "\", payload)")
                        : str_cat(
                              await_prefix, "self._client._call_command(\"", m->method,
                              "\", payload, has_result=", (has_ret ? "True" : "False"), ")"
                          );

                    if (!has_ret)
                    {
                        const std::string single_call = "        " + call_stmt;
                        if (single_call.size() <= 100)
                        {
                            py.push_back(single_call);
                        }
                        else if (m->kind == "query")
                        {
                            py.push_back("        " + await_prefix + "self._client._call_query(");
                            py.push_back("            \"" + m->method + "\",");
                            py.push_back("            payload,");
                            py.push_back("        )");
                        }
                        else
                        {
                            py.push_back("        " + await_prefix + "self._client._call_command(");
                            py.push_back("            \"" + m->method + "\",");
                            py.push_back("            payload,");
                            py.push_back("            has_result=False,");
                            py.push_back("        )");
                        }
                    }
                    else
                    {
                        const std::string single_assign = "        raw_res = " + call_stmt;
                        if (single_assign.size() <= 100)
                        {
                            py.push_back(single_assign);
                        }
                        else if (m->kind == "query")
                        {
                            py.push_back("        raw_res = " + await_prefix + "self._client._call_query(");
                            py.push_back("            \"" + m->method + "\",");
                            py.push_back("            payload,");
                            py.push_back("        )");
                        }
                        else
                        {
                            py.push_back("        raw_res = " + await_prefix + "self._client._call_command(");
                            py.push_back("            \"" + m->method + "\",");
                            py.push_back("            payload,");
                            py.push_back("            has_result=True,");
                            py.push_back("        )");
                        }

                        const std::string conv_ret = from_wire_expr("raw_res", *m->return_type);
                        const std::string single_ret = "        return " + conv_ret;
                        if (single_ret.size() <= 100)
                        {
                            py.push_back(single_ret);
                        }
                        else
                        {
                            py.push_back("        return (");
                            auto inner = render_from_wire_lines("raw_res", *m->return_type, "            ");
                            py.insert(py.end(), inner.begin(), inner.end());
                            py.push_back("        )");
                        }
                    }
                }
            }
        }

        std::vector<DocEntry> sync_attr_entries;
        sync_attr_entries.reserve(ns_classes.size());
        for (const auto& [ns, _] : ns_classes)
        {
            sync_attr_entries.push_back(
                DocEntry{ns + ":", str_cat("Operations under the ``", ns, "`` CQRS namespace.")}
            );
        }
        std::vector<DocSection> sync_client_sections;
        if (!sync_attr_entries.empty())
        {
            sync_client_sections.push_back(DocSection{"Attributes", std::move(sync_attr_entries)});
        }
        auto sync_client_doc = format_google_docstring(
            str_cat("Typed synchronous client for ``", pkg_name, "``."), sync_client_sections, "    "
        );
        auto client_init_doc = format_google_docstring(
            std::string("Initializes the typed client."),
            {
                DocSection{
                           "Args", {
                        DocEntry{std::string("transport:"), "Connected :class:`SyncRpcTransport` instance."},
                        DocEntry{
                            std::string("default_timeout:"),
                            "Optional default RPC timeout in seconds applied to outgoing calls."
                        },
                    }
                }
        },
            "        "
        );

        py.push_back("");
        py.push_back("");
        py.push_back("class AppClient(BaseVivariumClient):");
        py.insert(py.end(), sync_client_doc.begin(), sync_client_doc.end());
        py.push_back("");
        py.push_back("    def __init__(");
        py.push_back("        self,");
        py.push_back("        transport: SyncRpcTransport,");
        py.push_back("        *,");
        py.push_back("        default_timeout: float | None = None,");
        py.push_back("    ) -> None:");
        py.insert(py.end(), client_init_doc.begin(), client_init_doc.end());
        py.push_back("        super().__init__(transport, default_timeout=default_timeout)");

        pyi.push_back("");
        pyi.push_back("class AppClient(BaseVivariumClient):");
        pyi.insert(pyi.end(), sync_client_doc.begin(), sync_client_doc.end());
        pyi.push_back("    def __init__(");
        pyi.push_back("        self,");
        pyi.push_back("        transport: SyncRpcTransport,");
        pyi.push_back("        *,");
        pyi.push_back("        default_timeout: float | None = None,");
        pyi.push_back("    ) -> None:");
        pyi.insert(pyi.end(), client_init_doc.begin(), client_init_doc.end());

        for (const auto& [ns, cls_name] : ns_classes)
        {
            py.push_back(str_cat("        self.", ns, " = ", cls_name, "(self)"));
            pyi.push_back(str_cat("    ", ns, ": ", cls_name));
        }

        std::vector<DocEntry> async_attr_entries;
        async_attr_entries.reserve(async_ns_classes.size());
        for (const auto& [ns, _] : async_ns_classes)
        {
            async_attr_entries.push_back(
                DocEntry{ns + ":", str_cat("Async operations under the ``", ns, "`` CQRS namespace.")}
            );
        }
        std::vector<DocSection> async_client_sections;
        if (!async_attr_entries.empty())
        {
            async_client_sections.push_back(DocSection{"Attributes", std::move(async_attr_entries)});
        }
        auto async_client_doc = format_google_docstring(
            str_cat("Typed async client for ``", pkg_name, "``."), async_client_sections, "    "
        );

        py.push_back("");
        py.push_back("");
        py.push_back("class AsyncAppClient(AsyncBaseVivariumClient):");
        py.insert(py.end(), async_client_doc.begin(), async_client_doc.end());
        py.push_back("");
        py.push_back("    def __init__(");
        py.push_back("        self,");
        py.push_back("        transport: SyncRpcTransport,");
        py.push_back("        *,");
        py.push_back("        default_timeout: float | None = None,");
        py.push_back("    ) -> None:");
        py.insert(py.end(), client_init_doc.begin(), client_init_doc.end());
        py.push_back("        super().__init__(transport, default_timeout=default_timeout)");

        pyi.push_back("");
        pyi.push_back("class AsyncAppClient(AsyncBaseVivariumClient):");
        pyi.insert(pyi.end(), async_client_doc.begin(), async_client_doc.end());
        pyi.push_back("    def __init__(");
        pyi.push_back("        self,");
        pyi.push_back("        transport: SyncRpcTransport,");
        pyi.push_back("        *,");
        pyi.push_back("        default_timeout: float | None = None,");
        pyi.push_back("    ) -> None:");
        pyi.insert(pyi.end(), client_init_doc.begin(), client_init_doc.end());

        for (const auto& [ns, cls_name] : async_ns_classes)
        {
            py.push_back(str_cat("        self.", ns, " = ", cls_name, "(self)"));
            pyi.push_back(str_cat("    ", ns, ": ", cls_name));
        }

        auto list_sessions_doc = format_google_docstring(
            std::string("Discovers live running host sessions on the current machine."),
            {
                DocSection{
                           "Args",                                                                 {
                                                                 DocEntry{std::string("pid:"), "Optional host process ID filter."},
                                                                 DocEntry{
                                                                 std::string("window_title:"),
                                                                 "Optional substring filter matched against the host window title."
                                                                 },
                                                                 DocEntry{
                                                                 std::string("session_base_dir:"),
                                                                 "Optional root directory overriding the OS default discovery path."
                                                                 },
                                                                 }                      },
                DocSection{
                           "Returns", {DocEntry{std::nullopt, "Live :class:`SessionRecord` entries sorted newest first."}}},
        },
            "    "
        );
        const std::vector<DocEntry> connect_args = {
            DocEntry{std::string("endpoint:"),              "Optional explicit Named Pipe or Unix Domain Socket path."                     },
            DocEntry{           std::string("token:"),                               "Optional explicit authentication token."},
            DocEntry{             std::string("pid:"),                "Optional host process ID filter for session discovery."},
            DocEntry{    std::string("window_title:"),         "Optional window title substring filter for session discovery."},
            DocEntry{
                     std::string("session_base_dir:"),     "Optional root directory overriding the OS default discovery path."},
            DocEntry{
                     std::string("default_timeout:"), "Optional default RPC call timeout in seconds for the returned client." },
        };
        const std::vector<DocEntry> connect_raises = {
            DocEntry{std::string("VivariumDiscoveryError:"),  "If no matching live host session can be found."},
            DocEntry{     std::string("VivariumAuthError:"),     "If handshake authentication fails (-32001)."},
            DocEntry{ std::string("VivariumProtocolError:"),  "If the host returns malformed protocol frames."},
            DocEntry{         std::string("VivariumError:"), "If establishing the transport connection fails."},
        };
        const std::string connect_summary = str_cat(
            "Connects to a running host using explicit endpoint/token arguments, ``", env_prefix,
            "_*`` environment variables, or live session discovery."
        );
        auto connect_doc = format_google_docstring(
            connect_summary,
            {
                DocSection{   "Args",                                                       connect_args},
                DocSection{"Returns", {DocEntry{std::nullopt, "Connected :class:`AppClient` instance."}}},
                DocSection{ "Raises",                                                     connect_raises},
        },
            "    "
        );
        auto connect_async_doc = format_google_docstring(
            connect_summary,
            {
                DocSection{   "Args",                                                            connect_args},
                DocSection{"Returns", {DocEntry{std::nullopt, "Connected :class:`AsyncAppClient` instance."}}},
                DocSection{ "Raises",                                                          connect_raises},
        },
            "    "
        );

        py.insert(
            py.end(),
            {
                "",
                "",
                "def list_sessions(",
                "    *,",
                "    pid: int | None = None,",
                "    window_title: str | None = None,",
                "    session_base_dir: str | os.PathLike[str] | None = None,",
                ") -> list[SessionRecord]:",
            }
        );
        py.insert(py.end(), list_sessions_doc.begin(), list_sessions_doc.end());
        py.insert(
            py.end(),
            {
                "    return discover_sessions(",
                "        APP_FOLDER_NAME,",
                "        pid=pid,",
                "        window_title=window_title,",
                "        session_base_dir=session_base_dir,",
                "    )",
                "",
                "",
                "def connect(",
                "    *,",
                "    endpoint: str | None = None,",
                "    token: str | None = None,",
                "    pid: int | None = None,",
                "    window_title: str | None = None,",
                "    session_base_dir: str | os.PathLike[str] | None = None,",
                "    default_timeout: float | None = None,",
                ") -> AppClient:",
            }
        );
        py.insert(py.end(), connect_doc.begin(), connect_doc.end());
        py.insert(
            py.end(),
            {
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
                "",
                "",
                "async def connect_async(",
                "    *,",
                "    endpoint: str | None = None,",
                "    token: str | None = None,",
                "    pid: int | None = None,",
                "    window_title: str | None = None,",
                "    session_base_dir: str | os.PathLike[str] | None = None,",
                "    default_timeout: float | None = None,",
                ") -> AsyncAppClient:",
            }
        );
        py.insert(py.end(), connect_async_doc.begin(), connect_async_doc.end());
        py.insert(
            py.end(),
            {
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
                "",
                // Offload blocking session discovery and transport setup off the asyncio event loop.
                "    transport = await asyncio.to_thread(_connect_blocking)",
                "    return AsyncAppClient(transport, default_timeout=default_timeout)",
            }
        );

        // Keep stub signatures aligned with runtime defaults while offloading sync discovery off the loop.
        pyi.insert(
            pyi.end(),
            {
                "",
                "def list_sessions(",
                "    *,",
                "    pid: int | None = None,",
                "    window_title: str | None = None,",
                "    session_base_dir: str | os.PathLike[str] | None = None,",
                ") -> list[SessionRecord]:",
            }
        );
        pyi.insert(pyi.end(), list_sessions_doc.begin(), list_sessions_doc.end());
        pyi.insert(
            pyi.end(),
            {
                "",
                "def connect(",
                "    *,",
                "    endpoint: str | None = None,",
                "    token: str | None = None,",
                "    pid: int | None = None,",
                "    window_title: str | None = None,",
                "    session_base_dir: str | os.PathLike[str] | None = None,",
                "    default_timeout: float | None = None,",
                ") -> AppClient:",
            }
        );
        pyi.insert(pyi.end(), connect_doc.begin(), connect_doc.end());
        pyi.insert(
            pyi.end(),
            {
                "",
                "async def connect_async(",
                "    *,",
                "    endpoint: str | None = None,",
                "    token: str | None = None,",
                "    pid: int | None = None,",
                "    window_title: str | None = None,",
                "    session_base_dir: str | os.PathLike[str] | None = None,",
                "    default_timeout: float | None = None,",
                ") -> AsyncAppClient:",
            }
        );
        pyi.insert(pyi.end(), connect_async_doc.begin(), connect_async_doc.end());
        pyi.push_back("");

        std::vector<std::string> all_exports = {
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
        for (const auto& [_, cls_name] : ns_classes)
        {
            all_exports.push_back(cls_name);
        }
        for (const auto& [_, cls_name] : async_ns_classes)
        {
            all_exports.push_back(cls_name);
        }
        all_exports.insert(all_exports.end(), sorted_types.begin(), sorted_types.end());
        std::ranges::sort(all_exports, [](const std::string& a, const std::string& b) {
            return isort_key(a) < isort_key(b);
        });

        py.push_back("");
        py.push_back("");
        append_all_list(py, all_exports);
        py.push_back("");

        pyi.push_back("");
        append_all_list(pyi, all_exports);
        pyi.push_back("");

        return {join_lines_lf(py), join_lines_lf(pyi)};
    }

}  // namespace vivarium::sdk_emitter_internal
