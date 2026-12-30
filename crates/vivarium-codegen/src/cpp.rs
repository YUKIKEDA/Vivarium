//! Zero-dependency C++20 header-only host contract code generator.
//!
//! Emits `vivarium_contract.hpp` in five ordered phases (primitive helpers, enums, topologically
//! sorted struct/union declarations, container `to_json_val` templates, and out-of-line JSON codec
//! definitions) so mutually referencing types compile cleanly without forward-declaration gaps.
//! Also embeds normalized `kSchemaJson` and the pre-generated Python guest SDK via raw string
//! literals with collision-free delimiters.

use std::fmt::Write as _;

use vivarium_schema::{
    DefaultValueIr, EnumIr, MethodIr, MethodKindIr, SchemaIr, StructIr, TypeRefIr, UnionIr,
};

use crate::naming::{to_pascal_case, GeneratedFile};
use crate::python::generate_python_sdk;
use crate::{CodegenError, CodegenOptions};

/// Generates a zero-dependency C++20 contract header (`vivarium_contract.hpp`).
pub fn generate_cpp_host(
    ir: &SchemaIr,
    options: &CodegenOptions,
) -> Result<Vec<GeneratedFile>, CodegenError> {
    // Fall back to the schema package name when no explicit C++ namespace override is configured.
    let ns = options
        .namespace
        .clone()
        .unwrap_or_else(|| ir.package_name.clone());
    // Pre-generate compact IR JSON and Python SDK files for embedding as raw string constants.
    let schema_json = ir.to_json_compact()?;
    let py_files = generate_python_sdk(ir)?;

    let mut out = String::new();
    let _ = writeln!(out, "/// @file vivarium_contract.hpp");
    let _ = writeln!(
        out,
        "/// @brief Auto-generated C++20 host contract for `{}`.",
        ir.package_name
    );
    let _ = writeln!(out, "#pragma once");
    let _ = writeln!(out, "#include <vivarium/vivarium.hpp>");
    let _ = writeln!(
        out,
        "/// @brief Generated types and handler interface for `{}`.",
        ir.package_name
    );
    let _ = writeln!(out, "namespace {ns} {{");
    let _ = writeln!(
        out,
        "inline constexpr const char* kPackageName = {};",
        cpp_str(&ir.package_name)
    );
    let _ = writeln!(
        out,
        "inline constexpr const char* kEnvPrefix = {};",
        cpp_str(&ir.env_prefix)
    );
    let _ = writeln!(
        out,
        "inline constexpr const char* kSchemaJson = {};",
        cpp_raw_str(&schema_json)
    );

    if !ir.events.is_empty() {
        let _ = writeln!(out, "/// @brief Broadcast event topic name constants.");
        let _ = writeln!(out, "namespace events {{");
        for ev in &ir.events {
            let cname = format!("k{}", to_pascal_case(&ev.topic.replace('.', "_")));
            let _ = writeln!(
                out,
                "inline constexpr const char* {cname} = {};",
                cpp_str(&ev.topic)
            );
        }
        let _ = writeln!(out, "}}  // namespace events");
    }

    // Phase 1: Primitive JSON helpers.
    let _ = writeln!(
        out,
        "\ninline vivarium::Json to_json_val(bool v) {{ return vivarium::Json(v); }}\n\
         inline vivarium::Json to_json_val(int32_t v) {{ return vivarium::Json(v); }}\n\
         inline vivarium::Json to_json_val(int64_t v) {{ return vivarium::Json(v); }}\n\
         inline vivarium::Json to_json_val(uint32_t v) {{ return vivarium::Json(v); }}\n\
         inline vivarium::Json to_json_val(uint64_t v) {{ return vivarium::Json(v); }}\n\
         inline vivarium::Json to_json_val(float v) {{ return vivarium::Json(static_cast<double>(v)); }}\n\
         inline vivarium::Json to_json_val(double v) {{ return vivarium::Json(v); }}\n\
         inline vivarium::Json to_json_val(const std::string& v) {{ return vivarium::Json(v); }}\n\
         inline vivarium::Json to_json_val(const std::vector<uint8_t>& v) {{ return vivarium::Json(vivarium::base64_encode(v)); }}\n\
         inline vivarium::Json to_json_val(const vivarium::Json& v) {{ return v; }}\n\
         inline vivarium::Json to_json_val(const vivarium::BlobRef& v) {{ return v.to_json(); }}\n\
         inline vivarium::Json to_json_val(const vivarium::TensorRef& v) {{ return v.to_json(); }}"
    );

    // Phase 2: Enum definitions and their to_json_val overloads.
    for e in &ir.enums {
        let _ = writeln!(out);
        emit_enum(&mut out, e);
    }

    // Phase 3a: Forward-declare all structs and union variant structs + std::variant aliases
    // so container fields (e.g. std::vector<SomeUnion>) can reference later-defined unions.
    for s in &ir.structs {
        let _ = writeln!(out, "struct {};", cpp_raw_ident(&s.name));
    }
    for u in &ir.unions {
        let mut variant_names = Vec::with_capacity(u.variants.len());
        for v in &u.variants {
            let vcls = format!("{}{}", u.name, v.name);
            let _ = writeln!(out, "struct {vcls};");
            variant_names.push(vcls);
        }
        let udoc = u
            .summary
            .as_deref()
            .filter(|s| !s.trim().is_empty())
            .map(str::to_string)
            .unwrap_or_else(|| format!("Discriminated union `{}`.", u.name));
        let _ = writeln!(
            out,
            "/// @brief {}",
            udoc.lines().map(str::trim).collect::<Vec<_>>().join(" ")
        );
        let _ = writeln!(
            out,
            "using {} = std::variant<{}>;",
            u.name,
            variant_names.join(", ")
        );
    }

    // Phase 3b: Topologically ordered struct & union type definitions (no inline JSON bodies yet).
    let ordered_types = topo_sort_types(ir);
    for item in &ordered_types {
        let _ = writeln!(out);
        match item {
            TypeDeclItem::Struct(s) => emit_struct_decl(&mut out, s),
            TypeDeclItem::Union(u) => emit_union_decl(&mut out, u),
        }
    }

    // Phase 4: Container to_json_val templates (after all user types and overloads are declared).
    let _ = writeln!(
        out,
        "\ntemplate <typename T> inline vivarium::Json to_json_val(const std::optional<T>& v) {{ return v ? to_json_val(*v) : vivarium::Json(nullptr); }}\n\
         template <typename T> inline vivarium::Json to_json_val(const std::vector<T>& v) {{ vivarium::Json::Array a; for (const auto& x : v) a.push_back(to_json_val(x)); return vivarium::Json(std::move(a)); }}\n\
         template <typename T> inline vivarium::Json to_json_val(const std::map<std::string, T>& m) {{ vivarium::Json::Object o; for (const auto& [k, x] : m) o[k] = to_json_val(x); return vivarium::Json(std::move(o)); }}"
    );

    // Phase 5: Out-of-line JSON serialization/deserialization bodies.
    for item in &ordered_types {
        let _ = writeln!(out);
        match item {
            TypeDeclItem::Struct(s) => emit_struct_impl(&mut out, s),
            TypeDeclItem::Union(u) => emit_union_impl(&mut out, u),
        }
    }

    // Handler interface
    let iface = format!("{}Handler", to_pascal_case(&ir.package_name));
    let _ = writeln!(
        out,
        "\n/// @brief Host handler interface implementing all RPC methods for `{}`.",
        ir.package_name
    );
    let _ = writeln!(out, "class {iface} {{");
    let _ = writeln!(out, "public:");
    let _ = writeln!(out, "    virtual ~{iface}() = default;");
    for m in &ir.methods {
        let mdoc = m
            .summary
            .as_deref()
            .filter(|s| !s.trim().is_empty())
            .map(str::to_string)
            .unwrap_or_else(|| format!("Handles RPC method `{}`.", m.wire_name));
        let _ = writeln!(
            out,
            "    /// @brief {}",
            mdoc.lines().map(str::trim).collect::<Vec<_>>().join(" ")
        );
        let _ = writeln!(out, "    /// @param[in] ctx Per-request execution context.");
        let fn_name = method_cpp_name(m);
        let ret_ty = m
            .return_type
            .as_ref()
            .map_or_else(|| "void".to_string(), cpp_type);
        let err_ty = m
            .error_type
            .as_ref()
            .cloned()
            .unwrap_or_else(|| "vivarium::RpcError".to_string());
        let mut params = vec!["const vivarium::RequestContext& ctx".to_string()];
        for p in &m.params {
            let pn = cpp_ident(&p.name);
            let pdoc = p
                .summary
                .as_deref()
                .filter(|s| !s.trim().is_empty())
                .map(str::to_string)
                .unwrap_or_else(|| format!("Parameter `{}`.", p.name));
            let _ = writeln!(
                out,
                "    /// @param[in] {pn} {}",
                pdoc.lines().map(str::trim).collect::<Vec<_>>().join(" ")
            );
            params.push(format!("{} {pn}", cpp_param_type(&p.ty)));
        }
        let _ = writeln!(
            out,
            "    virtual vivarium::Expected<{ret_ty}, {err_ty}> {fn_name}({}) = 0;",
            params.join(", ")
        );
    }
    let _ = writeln!(out, "}};");

    // is_query
    let _ = writeln!(out, "\ninline bool is_query(const std::string& method) {{");
    for m in ir.methods.iter().filter(|m| m.kind == MethodKindIr::Query) {
        let _ = writeln!(
            out,
            "    if (method == {}) return true;",
            cpp_str(&m.wire_name)
        );
    }
    let _ = writeln!(out, "    return false;");
    let _ = writeln!(out, "}}");

    // dispatch
    let _ = writeln!(
        out,
        "\ninline vivarium::Expected<vivarium::Json, vivarium::RpcError> dispatch_request(\n\
         \x20   {iface}& handler,\n\
         \x20   const vivarium::RequestContext& ctx,\n\
         \x20   const std::string& method,\n\
         \x20   const vivarium::Json& params) {{"
    );
    for m in &ir.methods {
        let fn_name = method_cpp_name(m);
        let _ = writeln!(out, "    if (method == {}) {{", cpp_str(&m.wire_name));
        let mut args = vec!["ctx".to_string()];
        for p in &m.params {
            let vn = cpp_ident(&p.name);
            let pty = cpp_type(&p.ty);
            let k = cpp_str(&p.name);
            if let Some(def) = &p.default {
                let d_expr = cpp_default_expr(&p.ty, def);
                let is_nullable = matches!(p.ty, TypeRefIr::Option { .. } | TypeRefIr::JsonValue);
                let present_cond = if is_nullable {
                    format!("params.contains({k})")
                } else {
                    format!("(params.contains({k}) && !params.at({k}).is_null())")
                };
                let _ = writeln!(
                    out,
                    "        {pty} {vn} = {present_cond} ? {} : {d_expr};",
                    from_json_expr(&p.ty, &format!("params.at({k})"))
                );
            } else {
                let _ = writeln!(
                    out,
                    "        if (!params.contains({k})) return vivarium::Expected<vivarium::Json, vivarium::RpcError>::err(vivarium::RpcError::make(vivarium::kErrInvalidParams, {}));",
                    cpp_str(&format!("missing parameter '{}'", p.name))
                );
                let _ = writeln!(
                    out,
                    "        {pty} {vn} = {};",
                    from_json_expr(&p.ty, &format!("params.at({k})"))
                );
            }
            args.push(vn);
        }
        let _ = writeln!(
            out,
            "        auto _res = handler.{fn_name}({});",
            args.join(", ")
        );
        if m.error_type.is_some() {
            let _ = writeln!(
                out,
                "        if (!_res) return vivarium::Expected<vivarium::Json, vivarium::RpcError>::err(vivarium::RpcError::domain(\"domain error\", to_json_val(_res.error())));"
            );
        } else {
            let _ = writeln!(
                out,
                "        if (!_res) return vivarium::Expected<vivarium::Json, vivarium::RpcError>::err(_res.error());"
            );
        }
        if m.return_type.is_some() {
            let _ = writeln!(out, "        return to_json_val(_res.value());");
        } else {
            let _ = writeln!(out, "        return vivarium::Json(nullptr);");
        }
        let _ = writeln!(out, "    }}");
    }
    let _ = writeln!(
        out,
        "    return vivarium::Expected<vivarium::Json, vivarium::RpcError>::err(vivarium::RpcError::make(vivarium::kErrMethodNotFound, \"unknown method: \" + method));"
    );
    let _ = writeln!(out, "}}");

    // export_python_sdk
    let _ = writeln!(
        out,
        "\ninline void export_python_sdk(const std::filesystem::path& out_dir) {{"
    );
    for pf in &py_files {
        let _ = writeln!(
            out,
            "    vivarium::write_generated_file(out_dir / {}, {});",
            cpp_str(&pf.relative_path),
            cpp_raw_str(&pf.content)
        );
    }
    let _ = writeln!(out, "}}");
    let _ = writeln!(out, "}}  // namespace {ns}");

    Ok(vec![GeneratedFile {
        relative_path: "vivarium_contract.hpp".to_string(),
        content: out,
    }])
}

/// Emits a scoped `enum class : int32_t` and its integer `to_json_val` overload.
fn emit_enum(out: &mut String, e: &EnumIr) {
    let doc = e
        .summary
        .as_deref()
        .filter(|s| !s.trim().is_empty())
        .map(str::to_string)
        .unwrap_or_else(|| format!("Integer enumeration `{}`.", e.name));
    let _ = writeln!(
        out,
        "/// @brief {}",
        doc.lines().map(str::trim).collect::<Vec<_>>().join(" ")
    );
    let _ = writeln!(out, "enum class {} : int32_t {{", e.name);
    for m in &e.members {
        if let Some(mdoc) = m.summary.as_deref().filter(|s| !s.trim().is_empty()) {
            let _ = writeln!(
                out,
                "    /// @brief {}",
                mdoc.lines().map(str::trim).collect::<Vec<_>>().join(" ")
            );
        }
        let _ = writeln!(out, "    {} = {},", m.name, m.value);
    }
    let _ = writeln!(out, "}};");
    let _ = writeln!(
        out,
        "inline vivarium::Json to_json_val({} v) {{ return vivarium::Json(static_cast<int32_t>(v)); }}",
        e.name
    );
}

/// Borrowed reference to a top-level schema record or tagged union during topological ordering.
enum TypeDeclItem<'a> {
    /// A schema struct declaration.
    Struct(&'a StructIr),
    /// A schema discriminated union declaration.
    Union(&'a UnionIr),
}

/// Recursively collects by-value user-defined struct and union names referenced by `ty`.
fn collect_type_deps(ty: &TypeRefIr, out: &mut Vec<String>) {
    // Container elements (`List`/`Map`) only need Phase 3a forward declarations, so omit them
    // from topological edges to keep mutual struct <-> union container references acyclic.
    match ty {
        TypeRefIr::Struct { name } | TypeRefIr::Union { name } => out.push(name.clone()),
        TypeRefIr::Option { inner } => collect_type_deps(inner, out),
        _ => {}
    }
}

/// Orders structs and unions so every by-value member type is declared before any type containing it.
fn topo_sort_types(ir: &SchemaIr) -> Vec<TypeDeclItem<'_>> {
    use std::collections::{BTreeMap, BTreeSet};
    let mut items: BTreeMap<&str, (TypeDeclItem<'_>, Vec<String>)> = BTreeMap::new();
    // Preserve declaration order as the tie-breaker for independent types.
    let mut order = Vec::new();
    for s in &ir.structs {
        let mut deps = Vec::new();
        for f in &s.fields {
            collect_type_deps(&f.ty, &mut deps);
        }
        order.push(s.name.as_str());
        items.insert(s.name.as_str(), (TypeDeclItem::Struct(s), deps));
    }
    for u in &ir.unions {
        let mut deps = Vec::new();
        for v in &u.variants {
            for f in &v.fields {
                collect_type_deps(&f.ty, &mut deps);
            }
        }
        order.push(u.name.as_str());
        items.insert(u.name.as_str(), (TypeDeclItem::Union(u), deps));
    }
    let mut visited = BTreeSet::new();
    let mut result = Vec::with_capacity(items.len());
    /// Post-order DFS emitter ensuring dependencies precede their dependents (cycles break on `visited`).
    fn visit<'a>(
        name: &'a str,
        items: &BTreeMap<&'a str, (TypeDeclItem<'a>, Vec<String>)>,
        visited: &mut BTreeSet<&'a str>,
        result: &mut Vec<TypeDeclItem<'a>>,
    ) {
        if !visited.insert(name) {
            return;
        }
        if let Some((item, deps)) = items.get(name) {
            for dep in deps {
                if let Some((k, _)) = items.get_key_value(dep.as_str()) {
                    visit(k, items, visited, result);
                }
            }
            result.push(match item {
                TypeDeclItem::Struct(s) => TypeDeclItem::Struct(s),
                TypeDeclItem::Union(u) => TypeDeclItem::Union(u),
            });
        }
    }
    for name in order {
        visit(name, &items, &mut visited, &mut result);
    }
    result
}

/// Emits the C++ struct definition and forward declarations for its JSON codec helpers.
fn emit_struct_decl(out: &mut String, s: &StructIr) {
    let doc = s
        .summary
        .as_deref()
        .filter(|s| !s.trim().is_empty())
        .map(str::to_string)
        .unwrap_or_else(|| format!("Data struct `{}`.", s.name));
    let _ = writeln!(
        out,
        "/// @brief {}",
        doc.lines().map(str::trim).collect::<Vec<_>>().join(" ")
    );
    let _ = writeln!(out, "struct {} {{", s.name);
    for f in &s.fields {
        if let Some(fdoc) = f.summary.as_deref().filter(|s| !s.trim().is_empty()) {
            let _ = writeln!(
                out,
                "    /// @brief {}",
                fdoc.lines().map(str::trim).collect::<Vec<_>>().join(" ")
            );
        }
        let ty = cpp_type(&f.ty);
        let vn = cpp_ident(&f.name);
        if let Some(def) = &f.default {
            let _ = writeln!(out, "    {ty} {vn} = {};", cpp_default_expr(&f.ty, def));
        } else {
            let _ = writeln!(out, "    {ty} {vn}{{}};");
        }
    }
    let _ = writeln!(out, "    vivarium::Json to_json() const;");
    let _ = writeln!(
        out,
        "    static {} from_json(const vivarium::Json& _j);",
        s.name
    );
    let _ = writeln!(out, "}};");
    let _ = writeln!(
        out,
        "inline vivarium::Json to_json_val(const {}& v);",
        s.name
    );
}

/// Emits out-of-line `to_json`, `from_json`, and `to_json_val` definitions for struct `s`.
fn emit_struct_impl(out: &mut String, s: &StructIr) {
    let _ = writeln!(out, "inline vivarium::Json {}::to_json() const {{", s.name);
    let _ = writeln!(out, "    vivarium::Json::Object _o;");
    for f in &s.fields {
        let vn = cpp_ident(&f.name);
        let _ = writeln!(out, "    _o[{}] = to_json_val({vn});", cpp_str(&f.name));
    }
    let _ = writeln!(out, "    return vivarium::Json(std::move(_o));");
    let _ = writeln!(out, "}}");
    let _ = writeln!(
        out,
        "inline {} {}::from_json(const vivarium::Json& _j) {{",
        s.name, s.name
    );
    let _ = writeln!(out, "    {} _out{{}};", s.name);
    for f in &s.fields {
        let vn = cpp_ident(&f.name);
        let k = cpp_str(&f.name);
        let decoded = from_json_expr(&f.ty, &format!("_j.at({k})"));
        let keep_default_on_null =
            f.default.is_some() && !matches!(f.ty, TypeRefIr::Option { .. } | TypeRefIr::JsonValue);
        if keep_default_on_null {
            let _ = writeln!(
                out,
                "    if (_j.contains({k}) && !_j.at({k}).is_null()) _out.{vn} = {decoded};"
            );
        } else {
            let _ = writeln!(out, "    if (_j.contains({k})) _out.{vn} = {decoded};");
        }
    }
    let _ = writeln!(out, "    return _out;");
    let _ = writeln!(out, "}}");
    let _ = writeln!(
        out,
        "inline vivarium::Json to_json_val(const {}& v) {{ return v.to_json(); }}",
        s.name
    );
}

/// Emits per-variant structs and JSON codec forward declarations for `u`.
/// The `std::variant` alias is emitted in Phase 3a so earlier structs can hold containers of `u`.
fn emit_union_decl(out: &mut String, u: &UnionIr) {
    for v in &u.variants {
        let vcls = format!("{}{}", u.name, v.name);
        let vdoc = v
            .summary
            .as_deref()
            .filter(|s| !s.trim().is_empty())
            .map(str::to_string)
            .unwrap_or_else(|| format!("Variant `{}` of `{}`.", v.name, u.name));
        let _ = writeln!(
            out,
            "/// @brief {}",
            vdoc.lines().map(str::trim).collect::<Vec<_>>().join(" ")
        );
        let _ = writeln!(out, "struct {vcls} {{");
        for f in &v.fields {
            let ty = cpp_type(&f.ty);
            let vn = cpp_ident(&f.name);
            if let Some(def) = &f.default {
                let _ = writeln!(out, "    {ty} {vn} = {};", cpp_default_expr(&f.ty, def));
            } else {
                let _ = writeln!(out, "    {ty} {vn}{{}};");
            }
        }
        let _ = writeln!(out, "}};");
    }
    let _ = writeln!(
        out,
        "inline vivarium::Json to_json_val(const {}& _v);",
        u.name
    );
    let _ = writeln!(
        out,
        "inline {} {}_from_json(const vivarium::Json& _j);",
        u.name, u.name
    );
}

/// Emits `std::visit`-based serialization and `"kind"`-tag deserialization for union `u`.
fn emit_union_impl(out: &mut String, u: &UnionIr) {
    let _ = writeln!(
        out,
        "inline vivarium::Json to_json_val(const {}& _v) {{",
        u.name
    );
    let _ = writeln!(
        out,
        "    return std::visit([](const auto& _x) -> vivarium::Json {{"
    );
    let _ = writeln!(out, "        using _T = std::decay_t<decltype(_x)>;");
    let _ = writeln!(out, "        vivarium::Json::Object _o;");
    for (i, v) in u.variants.iter().enumerate() {
        let vcls = format!("{}{}", u.name, v.name);
        let kw = if i == 0 { "if" } else { "else if" };
        let _ = writeln!(
            out,
            "        {kw} constexpr (std::is_same_v<_T, {vcls}>) {{"
        );
        let _ = writeln!(
            out,
            "            _o[\"kind\"] = vivarium::Json({});",
            cpp_str(&v.name)
        );
        for f in &v.fields {
            let vn = cpp_ident(&f.name);
            let _ = writeln!(
                out,
                "            _o[{}] = to_json_val(_x.{vn});",
                cpp_str(&f.name)
            );
        }
        let _ = writeln!(out, "        }}");
    }
    let _ = writeln!(out, "        return vivarium::Json(std::move(_o));");
    let _ = writeln!(out, "    }}, _v);");
    let _ = writeln!(out, "}}");

    let _ = writeln!(
        out,
        "inline {} {}_from_json(const vivarium::Json& _j) {{",
        u.name, u.name
    );
    let _ = writeln!(
        out,
        "    const std::string& _tag = _j.at(\"kind\").as_string();"
    );
    for v in &u.variants {
        let vcls = format!("{}{}", u.name, v.name);
        let _ = writeln!(out, "    if (_tag == {}) {{", cpp_str(&v.name));
        let _ = writeln!(out, "        {vcls} _out{{}};");
        for f in &v.fields {
            let vn = cpp_ident(&f.name);
            let k = cpp_str(&f.name);
            let decoded = from_json_expr(&f.ty, &format!("_j.at({k})"));
            let keep_default_on_null = f.default.is_some()
                && !matches!(f.ty, TypeRefIr::Option { .. } | TypeRefIr::JsonValue);
            if keep_default_on_null {
                let _ = writeln!(
                    out,
                    "        if (_j.contains({k}) && !_j.at({k}).is_null()) _out.{vn} = {decoded};"
                );
            } else {
                let _ = writeln!(out, "        if (_j.contains({k})) _out.{vn} = {decoded};");
            }
        }
        let _ = writeln!(out, "        return _out;");
        let _ = writeln!(out, "    }}");
    }
    let _ = writeln!(
        out,
        "    throw std::runtime_error(\"unknown {} variant: \" + _tag);",
        u.name
    );
    let _ = writeln!(out, "}}");
}

/// Maps a schema [`TypeRefIr`] to its owned C++20 value type spelling.
fn cpp_type(ty: &TypeRefIr) -> String {
    match ty {
        TypeRefIr::Bool => "bool".to_string(),
        TypeRefIr::I32 => "int32_t".to_string(),
        TypeRefIr::I64 => "int64_t".to_string(),
        TypeRefIr::U32 => "uint32_t".to_string(),
        TypeRefIr::U64 => "uint64_t".to_string(),
        TypeRefIr::F32 => "float".to_string(),
        TypeRefIr::F64 => "double".to_string(),
        TypeRefIr::String => "std::string".to_string(),
        TypeRefIr::Bytes => "std::vector<uint8_t>".to_string(),
        TypeRefIr::JsonValue => "vivarium::Json".to_string(),
        TypeRefIr::BlobRef => "vivarium::BlobRef".to_string(),
        TypeRefIr::TensorRef => "vivarium::TensorRef".to_string(),
        TypeRefIr::Enum { name } | TypeRefIr::Struct { name } | TypeRefIr::Union { name } => {
            name.clone()
        }
        TypeRefIr::List { element } => format!("std::vector<{}>", cpp_type(element)),
        TypeRefIr::Map { value } => format!("std::map<std::string, {}>", cpp_type(value)),
        TypeRefIr::Option { inner } => format!("std::optional<{}>", cpp_type(inner)),
    }
}

/// Maps a schema [`TypeRefIr`] to its C++ handler parameter type (by value for scalars, `const T&` otherwise).
fn cpp_param_type(ty: &TypeRefIr) -> String {
    match ty {
        TypeRefIr::Bool
        | TypeRefIr::I32
        | TypeRefIr::I64
        | TypeRefIr::U32
        | TypeRefIr::U64
        | TypeRefIr::F32
        | TypeRefIr::F64
        | TypeRefIr::Enum { .. } => cpp_type(ty),
        _ => format!("const {}&", cpp_type(ty)),
    }
}

/// Formats a schema [`DefaultValueIr`] as a C++20 default initializer matching `ty`.
fn cpp_default_expr(ty: &TypeRefIr, def: &DefaultValueIr) -> String {
    // Emit `std::nullopt` for null defaults; otherwise initialize the inner `T` directly inside `std::optional<T>`.
    if let TypeRefIr::Option { inner } = ty {
        if matches!(def, DefaultValueIr::None) {
            return "std::nullopt".to_string();
        }
        return cpp_default_expr(inner, def);
    }
    match def {
        DefaultValueIr::Bool(b) => b.to_string(),
        DefaultValueIr::Int(v) if *v == i64::MIN => "(-9223372036854775807LL - 1)".to_string(),
        DefaultValueIr::Int(v) => v.to_string(),
        DefaultValueIr::UInt(v) => format!("{v}ULL"),
        DefaultValueIr::Float(v) => {
            if matches!(ty, TypeRefIr::F32) {
                format!("{v}f")
            } else {
                format!("{v}")
            }
        }
        DefaultValueIr::String(s) => format!("std::string({})", cpp_str(s)),
        DefaultValueIr::None => "std::nullopt".to_string(),
        DefaultValueIr::EmptyList => format!("{}{{}}", cpp_type(ty)),
        DefaultValueIr::EnumVariant {
            enum_name, member, ..
        } => format!("{enum_name}::{member}"),
    }
}

/// Builds a C++20 expression decoding `vivarium::Json` expression `expr` into `ty` (Base64 for `bytes`).
fn from_json_expr(ty: &TypeRefIr, expr: &str) -> String {
    // Wrap list and map decoding in immediately invoked lambdas so arbitrarily nested containers
    // stay single expressions usable inside struct field assignments and ternary defaults.
    match ty {
        TypeRefIr::Bool => format!("({expr}).as_bool()"),
        TypeRefIr::I32 => format!("static_cast<int32_t>(({expr}).as_i64())"),
        TypeRefIr::I64 => format!("({expr}).as_i64()"),
        TypeRefIr::U32 => format!("static_cast<uint32_t>(({expr}).as_u64())"),
        TypeRefIr::U64 => format!("({expr}).as_u64()"),
        TypeRefIr::F32 => format!("static_cast<float>(({expr}).as_double())"),
        TypeRefIr::F64 => format!("({expr}).as_double()"),
        TypeRefIr::String => format!("({expr}).as_string()"),
        TypeRefIr::Bytes => format!("vivarium::base64_decode(({expr}).as_string())"),
        TypeRefIr::JsonValue => expr.to_string(),
        TypeRefIr::BlobRef => format!("vivarium::BlobRef::from_json({expr})"),
        TypeRefIr::TensorRef => format!("vivarium::TensorRef::from_json({expr})"),
        TypeRefIr::Enum { name } => format!("static_cast<{name}>(({expr}).as_i64())"),
        TypeRefIr::Struct { name } => format!("{name}::from_json({expr})"),
        TypeRefIr::Union { name } => format!("{name}_from_json({expr})"),
        TypeRefIr::Option { inner } => {
            let inner_dec = from_json_expr(inner, expr);
            let ty_s = cpp_type(ty);
            format!("(({expr}).is_null() ? {ty_s}{{}} : {ty_s}({inner_dec}))")
        }
        TypeRefIr::List { element } => {
            let elem_ty = cpp_type(element);
            let inner_dec = from_json_expr(element, "_it");
            format!(
                "[&]() {{ std::vector<{elem_ty}> _v; for (const auto& _it : ({expr}).as_array()) _v.push_back({inner_dec}); return _v; }}()"
            )
        }
        TypeRefIr::Map { value } => {
            let val_ty = cpp_type(value);
            let inner_dec = from_json_expr(value, "_kv.second");
            format!(
                "[&]() {{ std::map<std::string, {val_ty}> _m; for (const auto& _kv : ({expr}).as_object()) _m[_kv.first] = {inner_dec}; return _m; }}()"
            )
        }
    }
}

/// Formats `s` as a double-quoted C++ string literal with all control characters escaped.
fn cpp_str(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 2);
    out.push('"');
    // C++20 forbids \u0000..\u001f universal-character-names and \xHH absorbs following hex digits,
    // so emit fixed 3-digit octal escapes for control bytes (< 0x20 or DEL).
    for ch in s.chars() {
        match ch {
            '\\' => out.push_str("\\\\"),
            '"' => out.push_str("\\\""),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 || c == '\x7f' => {
                out.push_str(&format!("\\{:03o}", c as u32));
            }
            c => out.push(c),
        }
    }
    out.push('"');
    out
}

/// Formats `s` as a C++ raw string literal `R"delim(...)delim"` whose delimiter does not appear in `s`.
fn cpp_raw_str(s: &str) -> String {
    if s.contains('\0') || s.contains('\r') {
        return cpp_str(s);
    }
    // Pick a delimiter guaranteed not to appear inside `s`.
    let mut delim = "VIV".to_string();
    while s.contains(&format!("){delim}\"")) {
        delim.push('X');
    }
    format!("R\"{delim}({s}){delim}\"")
}

/// Escapes C++20 keywords, alternative tokens, and common C macros while preserving casing.
fn cpp_raw_ident(ident: &str) -> String {
    match ident {
        "alignas" | "alignof" | "and" | "and_eq" | "asm" | "auto" | "bitand" | "bitor" | "bool"
        | "break" | "case" | "catch" | "char" | "char8_t" | "char16_t" | "char32_t" | "class"
        | "compl" | "concept" | "const" | "consteval" | "constexpr" | "constinit"
        | "const_cast" | "continue" | "co_await" | "co_return" | "co_yield" | "decltype"
        | "default" | "delete" | "do" | "double" | "dynamic_cast" | "else" | "enum"
        | "explicit" | "export" | "extern" | "false" | "float" | "for" | "friend" | "goto"
        | "if" | "inline" | "int" | "long" | "mutable" | "namespace" | "new" | "noexcept"
        | "not" | "not_eq" | "nullptr" | "operator" | "or" | "or_eq" | "private" | "protected"
        | "public" | "register" | "reinterpret_cast" | "requires" | "return" | "short"
        | "signed" | "sizeof" | "static" | "static_assert" | "static_cast" | "struct"
        | "switch" | "template" | "this" | "thread_local" | "throw" | "true" | "try"
        | "typedef" | "typeid" | "typename" | "union" | "unsigned" | "using" | "virtual"
        | "void" | "volatile" | "wchar_t" | "while" | "xor" | "xor_eq" | "NULL" | "EOF"
        | "errno" => format!("{ident}_"),
        _ => ident.to_string(),
    }
}

/// Converts `raw` to `snake_case` and appends `_` when it collides with a C++20 reserved keyword.
fn cpp_ident(raw: &str) -> String {
    let s = crate::naming::to_snake_case(raw);
    cpp_raw_ident(&s)
}

/// Computes the keyword-safe `snake_case` C++ virtual method name for `m`.
fn method_cpp_name(m: &MethodIr) -> String {
    if m.namespace.is_empty() {
        cpp_ident(&m.name)
    } else {
        cpp_ident(&format!("{}_{}", m.namespace, m.name))
    }
}
