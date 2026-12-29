#pragma once

#include "vivarium/dispatcher.hpp"
#include "vivarium/errors.hpp"
#include "vivarium/json.hpp"
#include "vivarium/schema.hpp"
#include "vivarium/tensor_ref.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vivarium
{

    /// Registry collecting transitive DTO and Enum schemas during Contract construction.
    class SchemaCollector
    {
    public:
        void add_enum(const EnumSchema& schema) { enums_by_name_.try_emplace(schema.name, schema); }

        bool begin_dto(const std::string& name) { return visiting_dtos_.insert(name).second; }

        void add_dto(const DtoSchema& schema) { dtos_by_name_.try_emplace(schema.name, schema); }

        [[nodiscard]] std::vector<EnumSchema> take_sorted_enums() const
        {
            std::vector<EnumSchema> out;
            out.reserve(enums_by_name_.size());
            for (const auto& [_, e] : enums_by_name_)
            {
                out.push_back(e);
            }
            std::ranges::sort(out, [](const EnumSchema& a, const EnumSchema& b) { return a.name < b.name; });
            return out;
        }

        [[nodiscard]] std::vector<DtoSchema> take_sorted_dtos() const
        {
            std::vector<DtoSchema> out;
            out.reserve(dtos_by_name_.size());
            for (const auto& [_, d] : dtos_by_name_)
            {
                out.push_back(d);
            }
            std::ranges::sort(out, [](const DtoSchema& a, const DtoSchema& b) { return a.name < b.name; });
            return out;
        }

    private:
        std::unordered_map<std::string, EnumSchema> enums_by_name_;
        std::unordered_map<std::string, DtoSchema> dtos_by_name_;
        std::unordered_set<std::string> visiting_dtos_;
    };

    /// Customization point implemented by primitives, containers, and VIVARIUM_ENUM/VIVARIUM_DTO.
    template <typename T, typename Enable = void> struct TypeCodec;

    namespace detail
    {

        template <typename T>
        inline constexpr bool is_supported_int = std::is_integral_v<T> && !std::is_same_v<std::remove_cv_t<T>, bool>;

        template <typename T> std::int64_t read_int64_strict(const JsonValue& val, std::string_view ctx)
        {
            if (val.is_int64())
            {
                return val.as_int64();
            }
            if (val.is_uint64())
            {
                const std::uint64_t u = val.as_uint64();
                if (u <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
                {
                    return static_cast<std::int64_t>(u);
                }
            }
            throw InvalidParamsException("Expected integer for '" + std::string(ctx) + "'.");
        }

        template <typename T> std::uint64_t read_uint64_strict(const JsonValue& val, std::string_view ctx)
        {
            if (val.is_uint64())
            {
                return val.as_uint64();
            }
            if (val.is_int64() && val.as_int64() >= 0)
            {
                return static_cast<std::uint64_t>(val.as_int64());
            }
            throw InvalidParamsException("Expected unsigned integer for '" + std::string(ctx) + "'.");
        }

        inline double read_double_strict(const JsonValue& val, std::string_view ctx)
        {
            if (val.is_double())
            {
                return val.as_double();
            }
            if (val.is_int64())
            {
                return static_cast<double>(val.as_int64());
            }
            if (val.is_uint64())
            {
                return static_cast<double>(val.as_uint64());
            }
            throw InvalidParamsException("Expected number for '" + std::string(ctx) + "'.");
        }

        inline std::vector<FieldSchema> order_fields_required_first(std::vector<FieldSchema> fields)
        {
            std::vector<FieldSchema> required;
            std::vector<FieldSchema> optional;
            for (FieldSchema& f : fields)
            {
                if (f.has_default)
                {
                    optional.push_back(std::move(f));
                }
                else
                {
                    required.push_back(std::move(f));
                }
            }
            required.insert(
                required.end(), std::make_move_iterator(optional.begin()), std::make_move_iterator(optional.end())
            );
            return required;
        }

    }  // namespace detail

    template <> struct TypeCodec<bool>
    {
        static constexpr bool is_nullable [[maybe_unused]] = false;

        static TypeDescriptor describe(SchemaCollector&) { return TypeDescriptor::make_primitive("bool", false); }

        static JsonValue to_json(bool value) { return JsonValue(value); }

        static bool from_json(const JsonValue& val, std::string_view ctx)
        {
            if (!val.is_bool())
            {
                throw InvalidParamsException("Expected boolean for '" + std::string(ctx) + "'.");
            }
            return val.as_bool();
        }

        static std::string format_python_literal(bool value) { return value ? "True" : "False"; }
    };

    template <typename T> struct TypeCodec<T, std::enable_if_t<detail::is_supported_int<T>>>
    {
        static constexpr bool is_nullable [[maybe_unused]] = false;

        static TypeDescriptor describe(SchemaCollector&) { return TypeDescriptor::make_primitive("int", false); }

        static JsonValue to_json(T value)
        {
            if constexpr (std::is_signed_v<T>)
            {
                return JsonValue(static_cast<std::int64_t>(value));
            }
            else
            {
                return JsonValue(static_cast<std::uint64_t>(value));
            }
        }

        static T from_json(const JsonValue& val, std::string_view ctx)
        {
            if constexpr (std::is_signed_v<T>)
            {
                const std::int64_t v = detail::read_int64_strict<T>(val, ctx);
                if (v < static_cast<std::int64_t>(std::numeric_limits<T>::min())
                    || v > static_cast<std::int64_t>(std::numeric_limits<T>::max()))
                {
                    throw InvalidParamsException("Integer out of range for '" + std::string(ctx) + "'.");
                }
                return static_cast<T>(v);
            }
            else
            {
                const std::uint64_t v = detail::read_uint64_strict<T>(val, ctx);
                if (v > static_cast<std::uint64_t>(std::numeric_limits<T>::max()))
                {
                    throw InvalidParamsException("Unsigned integer out of range for '" + std::string(ctx) + "'.");
                }
                return static_cast<T>(v);
            }
        }

        static std::string format_python_literal(T value) { return std::to_string(value); }
    };

    template <> struct TypeCodec<float>
    {
        static constexpr bool is_nullable [[maybe_unused]] = false;

        static TypeDescriptor describe(SchemaCollector&) { return TypeDescriptor::make_primitive("float", false); }

        static JsonValue to_json(float value) { return JsonValue(static_cast<double>(value)); }

        static float from_json(const JsonValue& val, std::string_view ctx)
        {
            return static_cast<float>(detail::read_double_strict(val, ctx));
        }

        static std::string format_python_literal(float value) { return format_json_float(value); }
    };

    template <> struct TypeCodec<double>
    {
        static constexpr bool is_nullable [[maybe_unused]] = false;

        static TypeDescriptor describe(SchemaCollector&) { return TypeDescriptor::make_primitive("float", false); }

        static JsonValue to_json(double value) { return JsonValue(value); }

        static double from_json(const JsonValue& val, std::string_view ctx)
        {
            return detail::read_double_strict(val, ctx);
        }

        static std::string format_python_literal(double value) { return format_json_double(value); }
    };

    template <> struct TypeCodec<std::string>
    {
        static constexpr bool is_nullable [[maybe_unused]] = false;

        static TypeDescriptor describe(SchemaCollector&) { return TypeDescriptor::make_primitive("str", false); }

        static JsonValue to_json(const std::string& value) { return JsonValue(value); }

        static std::string from_json(const JsonValue& val, std::string_view ctx)
        {
            if (!val.is_string())
            {
                throw InvalidParamsException("Expected string for '" + std::string(ctx) + "'.");
            }
            return val.as_string();
        }

        static std::string format_python_literal(const std::string& value) { return json_escape_string(value); }

        static std::string format_python_literal(std::string_view value) { return json_escape_string(value); }
    };

    template <> struct TypeCodec<TensorRef>
    {
        static constexpr bool is_nullable [[maybe_unused]] = false;

        static TypeDescriptor describe(SchemaCollector&) { return TypeDescriptor::make_primitive("tensor_ref", false); }

        static JsonValue to_json(const TensorRef& value) { return value.to_json(); }

        static TensorRef from_json(const JsonValue& val, std::string_view) { return TensorRef::from_json(val); }
    };

    template <> struct TypeCodec<JsonValue>
    {
        static constexpr bool is_nullable = true;

        static TypeDescriptor describe(SchemaCollector&) { return TypeDescriptor::make_primitive("any", false); }

        static JsonValue to_json(const JsonValue& value) { return value; }

        static JsonValue from_json(const JsonValue& val, std::string_view) { return val; }
    };

    template <typename T> struct TypeCodec<std::optional<T>>
    {
        static constexpr bool is_nullable = true;

        static TypeDescriptor describe(SchemaCollector& collector)
        {
            TypeDescriptor inner = TypeCodec<std::decay_t<T>>::describe(collector);
            inner.nullable = true;
            return inner;
        }

        static JsonValue to_json(const std::optional<T>& value)
        {
            if (!value.has_value())
            {
                return JsonValue(nullptr);
            }
            return TypeCodec<std::decay_t<T>>::to_json(*value);
        }

        static std::optional<T> from_json(const JsonValue& val, std::string_view ctx)
        {
            if (val.is_null())
            {
                return std::nullopt;
            }
            return TypeCodec<std::decay_t<T>>::from_json(val, ctx);
        }

        static std::string format_python_literal(const std::optional<T>& value)
        {
            if (!value.has_value())
            {
                return "None";
            }
            return TypeCodec<std::decay_t<T>>::format_python_literal(*value);
        }
    };

    template <typename T> struct TypeCodec<std::vector<T>>
    {
        static constexpr bool is_nullable [[maybe_unused]] = false;

        static TypeDescriptor describe(SchemaCollector& collector)
        {
            return TypeDescriptor::make_container("array", TypeCodec<std::decay_t<T>>::describe(collector), false);
        }

        static JsonValue to_json(const std::vector<T>& value)
        {
            JsonArray arr;
            arr.reserve(value.size());
            for (const T& item : value)
            {
                arr.push_back(TypeCodec<std::decay_t<T>>::to_json(item));
            }
            return arr;
        }

        static std::vector<T> from_json(const JsonValue& val, std::string_view ctx)
        {
            if (!val.is_array())
            {
                throw InvalidParamsException("Expected array for '" + std::string(ctx) + "'.");
            }
            std::vector<T> out;
            out.reserve(val.as_array().size());
            for (const JsonValue& item : val.as_array())
            {
                out.push_back(TypeCodec<std::decay_t<T>>::from_json(item, ctx));
            }
            return out;
        }
    };

    template <typename V> struct TypeCodec<std::map<std::string, V>>
    {
        static constexpr bool is_nullable [[maybe_unused]] = false;

        static TypeDescriptor describe(SchemaCollector& collector)
        {
            return TypeDescriptor::make_container("dict", TypeCodec<std::decay_t<V>>::describe(collector), false);
        }

        static JsonValue to_json(const std::map<std::string, V>& value)
        {
            JsonObject obj;
            for (const auto& [k, v] : value)
            {
                obj.set(k, TypeCodec<std::decay_t<V>>::to_json(v));
            }
            return obj;
        }

        static std::map<std::string, V> from_json(const JsonValue& val, std::string_view ctx)
        {
            if (!val.is_object())
            {
                throw InvalidParamsException("Expected object for '" + std::string(ctx) + "'.");
            }
            std::map<std::string, V> out;
            for (const auto& [k, v] : val.as_object())
            {
                out.emplace(k, TypeCodec<std::decay_t<V>>::from_json(v, ctx));
            }
            return out;
        }
    };

    template <typename V> struct TypeCodec<std::unordered_map<std::string, V>>
    {
        static constexpr bool is_nullable [[maybe_unused]] = false;

        static TypeDescriptor describe(SchemaCollector& collector)
        {
            return TypeDescriptor::make_container("dict", TypeCodec<std::decay_t<V>>::describe(collector), false);
        }

        static JsonValue to_json(const std::unordered_map<std::string, V>& value)
        {
            JsonObject obj;
            for (const auto& [k, v] : value)
            {
                obj.set(k, TypeCodec<std::decay_t<V>>::to_json(v));
            }
            return obj;
        }

        static std::unordered_map<std::string, V> from_json(const JsonValue& val, std::string_view ctx)
        {
            if (!val.is_object())
            {
                throw InvalidParamsException("Expected object for '" + std::string(ctx) + "'.");
            }
            std::unordered_map<std::string, V> out;
            for (const auto& [k, v] : val.as_object())
            {
                out.emplace(k, TypeCodec<std::decay_t<V>>::from_json(v, ctx));
            }
            return out;
        }
    };

    /// Metadata descriptor binding a DTO struct member pointer to wire/schema names and defaults.
    template <typename OwnerT, typename MemberT> struct FieldDescriptor
    {
        std::string_view name;
        MemberT OwnerT::* member;
        bool has_default = false;
        std::optional<MemberT> default_value;
        std::string_view summary;

        [[nodiscard]] FieldSchema to_schema(SchemaCollector& collector) const
        {
            FieldSchema fs;
            fs.csharp_name = to_pascal_case(name);
            fs.wire_name = to_camel_case(name);
            fs.python_name = to_python_ident(name, /*avoid_self=*/true);
            fs.type = TypeCodec<std::decay_t<MemberT>>::describe(collector);
            fs.has_default = has_default;
            if (has_default && default_value.has_value())
            {
                if constexpr (requires(const std::decay_t<MemberT>& v) {
                                  TypeCodec<std::decay_t<MemberT>>::format_python_literal(v);
                              })
                {
                    fs.default_python_literal = TypeCodec<std::decay_t<MemberT>>::format_python_literal(*default_value);
                }
            }
            if (!summary.empty())
            {
                fs.summary = std::string(summary);
            }
            return fs;
        }

        void write_json(const OwnerT& instance, JsonObject& out) const
        {
            out.set(to_camel_case(name), TypeCodec<std::decay_t<MemberT>>::to_json(instance.*member));
        }

        void read_json(const JsonObject& obj, OwnerT& instance) const
        {
            const std::string wire = to_camel_case(name);
            const JsonValue* val = obj.find(wire);
            if (val == nullptr)
            {
                if (has_default && default_value.has_value())
                {
                    instance.*member = *default_value;
                    return;
                }
                if constexpr (TypeCodec<std::decay_t<MemberT>>::is_nullable)
                {
                    instance.*member = MemberT{};
                    return;
                }
                throw InvalidParamsException("Missing required parameter or property '" + wire + "'.");
            }
            if (val->is_null() && !TypeCodec<std::decay_t<MemberT>>::is_nullable)
            {
                if (has_default && default_value.has_value())
                {
                    instance.*member = *default_value;
                    return;
                }
                throw InvalidParamsException("Property '" + wire + "' must not be null.");
            }
            instance.*member = TypeCodec<std::decay_t<MemberT>>::from_json(*val, wire);
        }
    };

    /// Declares a required DTO or command/query field.
    template <typename OwnerT, typename MemberT>
    [[nodiscard]] FieldDescriptor<OwnerT, MemberT> field(
        std::string_view name, MemberT OwnerT::* member, std::string_view summary = ""
    )
    {
        return FieldDescriptor<OwnerT, MemberT>{name, member, false, std::nullopt, summary};
    }

    /// Declares an optional DTO or command/query field with a typed default value.
    template <typename OwnerT, typename MemberT, typename DefaultT>
    [[nodiscard]] FieldDescriptor<OwnerT, MemberT> field(
        std::string_view name, MemberT OwnerT::* member, DefaultT&& default_val, std::string_view summary = ""
    )
    {
        return FieldDescriptor<OwnerT, MemberT>{
            name, member, true, MemberT(std::forward<DefaultT>(default_val)), summary
        };
    }

    /// Declares an optional std::optional<U> field defaulting to None.
    template <typename OwnerT, typename U>
    [[nodiscard]] FieldDescriptor<OwnerT, std::optional<U>> field(
        std::string_view name, std::optional<U> OwnerT::* member, std::nullopt_t, std::string_view summary = ""
    )
    {
        return FieldDescriptor<OwnerT, std::optional<U>>{
            name, member, true, std::optional<std::optional<U>>(std::optional<U>(std::nullopt)), summary
        };
    }

    /// Describes a named enum entry for VIVARIUM_ENUM.
    template <typename EnumT> struct EnumValueEntry
    {
        std::string_view name;
        EnumT value;
    };

    template <typename EnumT>
    [[nodiscard]] constexpr EnumValueEntry<EnumT> enum_value(std::string_view name, EnumT value)
    {
        return EnumValueEntry<EnumT>{name, value};
    }

    namespace detail
    {

        template <typename TupleT>
        void collect_field_schemas(const TupleT& fields, SchemaCollector& collector, std::vector<FieldSchema>& out)
        {
            std::apply([&](const auto&... f) { (out.push_back(f.to_schema(collector)), ...); }, fields);
        }

        template <typename OwnerT, typename TupleT>
        JsonValue encode_dto_fields(const OwnerT& instance, const TupleT& fields)
        {
            JsonObject obj;
            std::apply([&](const auto&... f) { (f.write_json(instance, obj), ...); }, fields);
            return obj;
        }

        template <typename OwnerT, typename TupleT>
        OwnerT decode_dto_fields(const JsonValue& val, const TupleT& fields, std::string_view ctx)
        {
            if (!val.is_object())
            {
                throw InvalidParamsException("Expected JSON object for '" + std::string(ctx) + "'.");
            }
            OwnerT instance{};
            const JsonObject& obj = val.as_object();
            std::apply([&](const auto&... f) { (f.read_json(obj, instance), ...); }, fields);
            return instance;
        }

        inline void validate_method_name(std::string_view method, std::string& out_ns, std::string& out_action)
        {
            if (method.empty())
            {
                throw std::invalid_argument("Vivarium RPC method name must not be empty.");
            }
            if (method.starts_with("rpc.") || method.starts_with("$/"))
            {
                throw std::invalid_argument(
                    "Vivarium RPC method '" + std::string(method) + "' uses a reserved prefix."
                );
            }
            const std::size_t dot = method.find('.');
            if (dot == std::string_view::npos || dot == 0 || dot + 1 >= method.size())
            {
                throw std::invalid_argument(
                    "Vivarium RPC method '" + std::string(method) + "' must use 'namespace.action' format."
                );
            }
            out_ns = std::string(method.substr(0, dot));
            out_action = std::string(method.substr(dot + 1));
            if (out_action.find('.') != std::string_view::npos)
            {
                throw std::invalid_argument(
                    "Vivarium RPC method '" + std::string(method) + "' must contain exactly one dot."
                );
            }
        }

    }  // namespace detail

    /// Static contract router holding compiled schema, RPC dispatch table, and event encoders.
    class Contract  // NOLINT(bugprone-exception-escape) -- MSVC STL unordered_map move allocates buckets
    {
    public:
        using DispatchFn =
            std::function<std::optional<JsonValue>(const std::optional<JsonValue>&, const CancellationToken&)>;
        using BeginTxFn = std::function<std::unique_ptr<ITransactionScope>(std::string_view, const CancellationToken&)>;
        using EventEncodeFn = std::function<JsonValue(const void*)>;

        [[nodiscard]] const Schema& schema() const noexcept { return schema_; }

        [[nodiscard]] const std::string& schema_json() const noexcept { return schema_json_; }

        [[nodiscard]] const std::string& package_name() const noexcept { return schema_.package_name; }

        [[nodiscard]] const std::string& env_prefix() const noexcept { return schema_.env_prefix; }

        [[nodiscard]] const std::string& app_folder_name() const noexcept { return schema_.app_folder_name; }

        /// Dispatches a JSON-RPC method invocation. Returns std::nullopt for void commands.
        [[nodiscard]] std::optional<JsonValue> dispatch(
            std::string_view method, const std::optional<JsonValue>& params, const CancellationToken& ct
        ) const
        {
            auto it = dispatch_table_.find(std::string(method));
            if (it == dispatch_table_.end())
            {
                throw MethodNotFoundException(std::string(method));
            }
            return it->second(params, ct);
        }

        /// Opens a host-side transaction scope (returns NoOpTransactionScope if unconfigured).
        [[nodiscard]] std::unique_ptr<ITransactionScope> begin_transaction(
            std::string_view label, const CancellationToken& ct
        ) const
        {
            if (!begin_tx_)
            {
                return std::make_unique<NoOpTransactionScope>();
            }
            return begin_tx_(label, ct);
        }

        /// Serializes a registered event payload to JSON.
        template <typename TEvent>
        [[nodiscard]] JsonValue serialize_event(std::string_view topic, const TEvent& payload) const
        {
            auto it = event_encoders_.find(std::string(topic));
            if (it == event_encoders_.end())
            {
                throw MethodNotFoundException(std::string(topic));
            }
            return it->second(static_cast<const void*>(&payload));
        }

    private:
        friend class ContractBuilder;

        Schema schema_;
        std::string schema_json_;
        std::unordered_map<std::string, DispatchFn> dispatch_table_;
        std::unordered_map<std::string, EventEncodeFn> event_encoders_;
        BeginTxFn begin_tx_;
    };

    /// Code-first builder producing a Vivarium Contract and language-neutral schema.
    class ContractBuilder
    {
    public:
        explicit ContractBuilder(
            std::string package_name, std::string env_prefix = {}, std::string app_folder_name = {}
        ) :
            package_name_(std::move(package_name)),
            env_prefix_(env_prefix.empty() ? ascii_to_upper(package_name_) : std::move(env_prefix)),
            app_folder_name_(app_folder_name.empty() ? package_name_ : std::move(app_folder_name))
        {
            if (package_name_.empty())
            {
                throw std::invalid_argument("Vivarium package_name must not be empty.");
            }
        }

        ContractBuilder& transaction_factory(Contract::BeginTxFn factory)
        {
            begin_tx_ = std::move(factory);
            return *this;
        }

        template <typename TCmd, typename Fn>
        ContractBuilder& command(std::string_view method, Fn&& handler, std::string_view summary = "")
        {
            return register_endpoint<TCmd>("command", method, std::forward<Fn>(handler), summary);
        }

        template <typename TQuery, typename Fn>
        ContractBuilder& query(std::string_view method, Fn&& handler, std::string_view summary = "")
        {
            return register_endpoint<TQuery>("query", method, std::forward<Fn>(handler), summary);
        }

        template <typename TEvent> ContractBuilder& event(std::string_view topic, std::string_view summary = "")
        {
            const std::string topic_str(topic);
            if (topic_str.empty())
            {
                throw std::invalid_argument("Event topic must not be empty.");
            }
            if (event_topics_.contains(topic_str))
            {
                throw std::invalid_argument("Duplicate Vivarium event topic '" + topic_str + "'.");
            }
            event_topics_.insert(topic_str);

            EventSchema ev;
            ev.topic = topic_str;
            if (!summary.empty())
            {
                ev.summary = std::string(summary);
            }
            ev.payload_type = TypeCodec<std::decay_t<TEvent>>::describe(collector_);
            events_.push_back(std::move(ev));

            event_encoders_[topic_str] = [](const void* ptr) -> JsonValue
            {
                return TypeCodec<std::decay_t<TEvent>>::to_json(*static_cast<const TEvent*>(ptr));
            };
            return *this;
        }

        [[nodiscard]] Contract build()
        {
            Contract c;
            c.schema_.schema_version = "1.0";
            c.schema_.package_name = package_name_;
            c.schema_.env_prefix = env_prefix_;
            c.schema_.app_folder_name = app_folder_name_;
            c.schema_.enums = collector_.take_sorted_enums();
            c.schema_.dtos = collector_.take_sorted_dtos();

            std::vector<MethodSchema> sorted_methods = methods_;
            std::ranges::sort(
                sorted_methods, [](const MethodSchema& a, const MethodSchema& b)
            {
                if (a.action_name != b.action_name)
                {
                    return a.action_name < b.action_name;
                }
                return a.method < b.method;
            }
            );
            c.schema_.methods = std::move(sorted_methods);

            std::vector<EventSchema> sorted_events = events_;
            std::ranges::sort(sorted_events, [](const EventSchema& a, const EventSchema& b) {
                return a.topic < b.topic;
            });
            c.schema_.events = std::move(sorted_events);

            c.schema_json_ = c.schema_.to_json_string();
            c.dispatch_table_ = dispatch_table_;
            c.event_encoders_ = event_encoders_;
            c.begin_tx_ = begin_tx_;
            return c;
        }

    private:
        template <typename TReq, typename Fn>
        ContractBuilder& register_endpoint(
            std::string_view kind, std::string_view method, Fn&& handler, std::string_view summary
        )
        {
            std::string ns;
            std::string action;
            detail::validate_method_name(method, ns, action);
            const std::string method_str(method);
            if (method_names_.contains(method_str))
            {
                throw std::invalid_argument("Duplicate Vivarium RPC method '" + method_str + "'.");
            }
            method_names_.insert(method_str);

            using RawReq = std::decay_t<TReq>;
            using ResultT = std::invoke_result_t<Fn&, const RawReq&, const CancellationToken&>;

            MethodSchema ms;
            ms.method = method_str;
            ms.ns = std::move(ns);
            ms.action_name = std::move(action);
            ms.kind = std::string(kind);
            if (!summary.empty())
            {
                ms.summary = std::string(summary);
            }

            // Collect only parameter field schemas; top-level request struct itself is omitted from dtos.
            std::vector<FieldSchema> raw_params;
            TypeCodec<RawReq>::collect_parameters(collector_, raw_params);
            ms.parameters = detail::order_fields_required_first(std::move(raw_params));

            if constexpr (!std::is_void_v<ResultT>)
            {
                ms.return_type = TypeCodec<std::decay_t<ResultT>>::describe(collector_);
            }
            methods_.push_back(std::move(ms));

            auto fn_ptr = std::make_shared<std::decay_t<Fn>>(std::forward<Fn>(handler));
            auto method_name = std::make_shared<const std::string>(method_str);
            dispatch_table_[method_str] = [fn_ptr, method_name](
                                              const std::optional<JsonValue>& params_opt, const CancellationToken& ct
                                          ) -> std::optional<JsonValue>
            {
                JsonValue input_obj = params_opt.has_value() ? *params_opt : JsonValue(JsonObject{});
                RawReq req = TypeCodec<RawReq>::from_json(input_obj, *method_name);
                if constexpr (std::is_void_v<ResultT>)
                {
                    (*fn_ptr)(req, ct);
                    return std::nullopt;
                }
                else
                {
                    ResultT res = (*fn_ptr)(req, ct);
                    return TypeCodec<std::decay_t<ResultT>>::to_json(res);
                }
            };
            return *this;
        }

        std::string package_name_;
        std::string env_prefix_;
        std::string app_folder_name_;
        SchemaCollector collector_;
        std::vector<MethodSchema> methods_;
        std::vector<EventSchema> events_;
        std::unordered_set<std::string> method_names_;
        std::unordered_set<std::string> event_topics_;
        std::unordered_map<std::string, Contract::DispatchFn> dispatch_table_;
        std::unordered_map<std::string, Contract::EventEncodeFn> event_encoders_;
        Contract::BeginTxFn begin_tx_;
    };

    /// CQRS-oriented builder binding commands, queries, and transactions to an application instance.
    template <typename TApp> class TypedContractBuilder
    {
    public:
        explicit TypedContractBuilder(
            TApp& app, std::string package_name, std::string env_prefix = {}, std::string app_folder_name = {}
        ) :
            app_(app),
            inner_(std::move(package_name), std::move(env_prefix), std::move(app_folder_name))
        {
            TApp* app_ptr = &app_;
            inner_.transaction_factory([app_ptr](std::string_view label, const CancellationToken& ct)
            { return app_ptr->begin_transaction(label, ct); });
        }

        template <typename TCmd> TypedContractBuilder& command(std::string_view method, std::string_view summary = "")
        {
            TApp* app_ptr = &app_;
            inner_.command<TCmd>(method, [app_ptr](const TCmd& cmd, const CancellationToken& ct) -> decltype(auto) {
                return app_ptr->execute_command(cmd, ct);
            }, summary);
            return *this;
        }

        template <typename TQuery> TypedContractBuilder& query(std::string_view method, std::string_view summary = "")
        {
            TApp* app_ptr = &app_;
            inner_.query<TQuery>(method, [app_ptr](const TQuery& q, const CancellationToken& ct) -> decltype(auto) {
                return app_ptr->execute_query(q, ct);
            }, summary);
            return *this;
        }

        template <typename TEvent> TypedContractBuilder& event(std::string_view topic, std::string_view summary = "")
        {
            inner_.event<TEvent>(topic, summary);
            return *this;
        }

        [[nodiscard]] Contract build() { return inner_.build(); }

    private:
        TApp& app_;
        ContractBuilder inner_;
    };

}  // namespace vivarium

/// Registers an enum type and its named values with Vivarium's schema and JSON codec.
/// Invoke at global namespace scope.
#define VIVARIUM_ENUM(EnumType, SummaryText, ...)                                                             \
    namespace vivarium                                                                                        \
    {                                                                                                         \
        template <> struct TypeCodec<EnumType>                                                                \
        {                                                                                                     \
            static constexpr bool is_nullable [[maybe_unused]] = false;                                       \
            static constexpr std::string_view type_name = #EnumType;                                          \
            static constexpr std::string_view type_summary = SummaryText;                                     \
            static const std::vector<EnumValueEntry<EnumType>>& entries()                                     \
            {                                                                                                 \
                static const std::vector<EnumValueEntry<EnumType>> enum_entries = {__VA_ARGS__};              \
                return enum_entries;                                                                          \
            }                                                                                                 \
            static TypeDescriptor describe(SchemaCollector& collector)                                        \
            {                                                                                                 \
                EnumSchema es;                                                                                \
                es.name = std::string(type_name);                                                             \
                if (!type_summary.empty())                                                                    \
                {                                                                                             \
                    es.summary = std::string(type_summary);                                                   \
                }                                                                                             \
                for (const auto& entry : entries())                                                           \
                {                                                                                             \
                    es.members.push_back(                                                                     \
                        EnumMemberSchema{std::string(entry.name), static_cast<std::int64_t>(entry.value)}     \
                    );                                                                                        \
                }                                                                                             \
                collector.add_enum(std::move(es));                                                            \
                return TypeDescriptor::make_named("enum", std::string(type_name), false);                     \
            }                                                                                                 \
            static JsonValue to_json(EnumType value) { return JsonValue(static_cast<std::int64_t>(value)); }  \
            static EnumType from_json(const JsonValue& val, std::string_view ctx)                             \
            {                                                                                                 \
                return static_cast<EnumType>(detail::read_int64_strict<std::int64_t>(val, ctx));              \
            }                                                                                                 \
            static std::string format_python_literal(EnumType value)                                          \
            {                                                                                                 \
                for (const auto& entry : entries())                                                           \
                {                                                                                             \
                    if (entry.value == value)                                                                 \
                    {                                                                                         \
                        return std::string(type_name) + "." + std::string(entry.name);                        \
                    }                                                                                         \
                }                                                                                             \
                return std::string(type_name) + "(" + std::to_string(static_cast<std::int64_t>(value)) + ")"; \
            }                                                                                                 \
        };                                                                                                    \
    }

/// Helper entry for VIVARIUM_ENUM.
#define VIVARIUM_ENUM_VALUE(EnumType, Member) ::vivarium::enum_value(#Member, EnumType::Member)

/// Registers a DTO/command/query/event struct with 1 or more fields.
/// Invoke at global namespace scope.
#define VIVARIUM_DTO(DtoType, SummaryText, ...)                                                                   \
    namespace vivarium                                                                                            \
    {                                                                                                             \
        template <> struct TypeCodec<DtoType>                                                                     \
        {                                                                                                         \
            static constexpr bool is_nullable [[maybe_unused]] = false;                                           \
            static constexpr std::string_view type_name = #DtoType;                                               \
            static constexpr std::string_view type_summary = SummaryText;                                         \
            static const auto& fields()                                                                           \
            {                                                                                                     \
                static const auto dto_fields = std::make_tuple(__VA_ARGS__);                                      \
                return dto_fields;                                                                                \
            }                                                                                                     \
            static void collect_parameters(SchemaCollector& collector, std::vector<FieldSchema>& out)             \
            {                                                                                                     \
                detail::collect_field_schemas(fields(), collector, out);                                          \
            }                                                                                                     \
            static TypeDescriptor describe(SchemaCollector& collector)                                            \
            {                                                                                                     \
                const std::string name_str(type_name);                                                            \
                if (collector.begin_dto(name_str))                                                                \
                {                                                                                                 \
                    DtoSchema ds;                                                                                 \
                    ds.name = name_str;                                                                           \
                    if (!type_summary.empty())                                                                    \
                    {                                                                                             \
                        ds.summary = std::string(type_summary);                                                   \
                    }                                                                                             \
                    std::vector<FieldSchema> raw_fields;                                                          \
                    detail::collect_field_schemas(fields(), collector, raw_fields);                               \
                    ds.fields = detail::order_fields_required_first(std::move(raw_fields));                       \
                    collector.add_dto(std::move(ds));                                                             \
                }                                                                                                 \
                return TypeDescriptor::make_named("dto", name_str, false);                                        \
            }                                                                                                     \
            static JsonValue to_json(const DtoType& value) { return detail::encode_dto_fields(value, fields()); } \
            static DtoType from_json(const JsonValue& val, std::string_view ctx)                                  \
            {                                                                                                     \
                return detail::decode_dto_fields<DtoType>(val, fields(), ctx);                                    \
            }                                                                                                     \
        };                                                                                                        \
    }

/// Registers an empty DTO/command/query struct with 0 fields.
/// Invoke at global namespace scope.
#define VIVARIUM_EMPTY_DTO(DtoType, SummaryText)                                                          \
    namespace vivarium                                                                                    \
    {                                                                                                     \
        template <> struct TypeCodec<DtoType>                                                             \
        {                                                                                                 \
            static constexpr bool is_nullable [[maybe_unused]] = false;                                   \
            static constexpr std::string_view type_name = #DtoType;                                       \
            static constexpr std::string_view type_summary = SummaryText;                                 \
            static void collect_parameters(SchemaCollector&, std::vector<FieldSchema>&) {}                \
            static TypeDescriptor describe(SchemaCollector& collector)                                    \
            {                                                                                             \
                const std::string name_str(type_name);                                                    \
                if (collector.begin_dto(name_str))                                                        \
                {                                                                                         \
                    DtoSchema ds;                                                                         \
                    ds.name = name_str;                                                                   \
                    if (!type_summary.empty())                                                            \
                    {                                                                                     \
                        ds.summary = std::string(type_summary);                                           \
                    }                                                                                     \
                    collector.add_dto(std::move(ds));                                                     \
                }                                                                                         \
                return TypeDescriptor::make_named("dto", name_str, false);                                \
            }                                                                                             \
            static JsonValue to_json(const DtoType&) { return JsonValue(JsonObject{}); }                  \
            static DtoType from_json(const JsonValue& val, std::string_view ctx)                          \
            {                                                                                             \
                if (!val.is_object())                                                                     \
                {                                                                                         \
                    throw InvalidParamsException("Expected JSON object for '" + std::string(ctx) + "'."); \
                }                                                                                         \
                return DtoType{}; /* NOLINT(bugprone-macro-parentheses) */                                \
            }                                                                                             \
        };                                                                                                \
    }
