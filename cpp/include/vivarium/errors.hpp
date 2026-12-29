/// @file errors.hpp
/// @brief Standard JSON-RPC 2.0 and Vivarium domain error codes and exception hierarchy.

#pragma once

#include "vivarium/json.hpp"

#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

/// @brief Root namespace for the Vivarium C++20 SDK.
namespace vivarium
{

    /// @brief Standard JSON-RPC 2.0 and Vivarium domain error codes transmitted on the wire.
    namespace error_codes
    {

        /// @brief JSON-RPC 2.0 parse error (-32700) for malformed JSON payloads.
        inline constexpr int parse_error = -32700;
        /// @brief JSON-RPC 2.0 invalid request error (-32600) for malformed RPC envelopes.
        inline constexpr int invalid_request = -32600;
        /// @brief JSON-RPC 2.0 method not found error (-32601) for unknown methods or topics.
        inline constexpr int method_not_found = -32601;
        /// @brief JSON-RPC 2.0 invalid params error (-32602) for parameter decoding or validation failures.
        inline constexpr int invalid_params = -32602;
        /// @brief JSON-RPC 2.0 internal error (-32603) for unexpected host failures.
        inline constexpr int internal_error = -32603;

        /// @brief Vivarium unauthorized error (-32001) when authentication fails or is missing.
        inline constexpr int unauthorized = -32001;
        /// @brief Vivarium domain validation error (-32002) raised by CQRS handlers.
        inline constexpr int validation_error = -32002;
        /// @brief Vivarium cancellation error (-32003) when an operation is cancelled.
        inline constexpr int operation_cancelled = -32003;
        /// @brief Vivarium transaction error (-32004) when a batch or interactive transaction aborts.
        inline constexpr int transaction_aborted = -32004;
        /// @brief Vivarium shared-memory error (-32005) when a lease or tensor descriptor operation fails.
        inline constexpr int shared_memory_error = -32005;

    }  // namespace error_codes

    /// @brief Base exception carrying a structured Vivarium JSON-RPC error code and optional `error.data`.
    class RpcException : public std::runtime_error
    {
    public:
        /// @brief Constructs an RPC exception with the given wire error code, message, and optional JSON payload.
        /// @param[in] error_code JSON-RPC 2.0 or Vivarium domain error code.
        /// @param[in] message Human-readable error message.
        /// @param[in] error_data Optional structured JSON payload serialized as `error.data`.
        RpcException(int error_code, const std::string& message, std::optional<JsonValue> error_data = std::nullopt) :
            std::runtime_error(message),
            error_code_(error_code),
            error_data_(std::move(error_data))
        {
        }

        /// @brief Returns the JSON-RPC error code associated with this exception.
        /// @return Integer wire error code.
        [[nodiscard]] int error_code() const noexcept { return error_code_; }

        /// @brief Returns the optional structured JSON payload serialized as `error.data`.
        /// @return Reference to optional `JsonValue` payload.
        [[nodiscard]] const std::optional<JsonValue>& error_data() const noexcept { return error_data_; }

    private:
        /// @brief Wire error code reported in the JSON-RPC error object.
        int error_code_;
        /// @brief Optional structured JSON payload reported in `error.data`.
        std::optional<JsonValue> error_data_;
    };

    /// @brief Exception thrown by CQRS handlers when domain validation fails (`-32002`).
    class ValidationException final : public RpcException
    {
    public:
        /// @brief Constructs a validation exception with error code `error_codes::validation_error`.
        /// @param[in] message Description of the failed domain invariant.
        /// @param[in] error_data Optional structured JSON validation details.
        explicit ValidationException(const std::string& message, std::optional<JsonValue> error_data = std::nullopt) :
            RpcException(error_codes::validation_error, message, std::move(error_data))
        {
        }
    };

    /// @brief Exception thrown when an unknown RPC method or event topic is requested (`-32601`).
    class MethodNotFoundException final : public RpcException
    {
    public:
        /// @brief Constructs a method-not-found exception for @p method.
        /// @param[in] method Requested RPC method name or event topic.
        explicit MethodNotFoundException(const std::string& method) :
            RpcException(error_codes::method_not_found, "Unknown Vivarium RPC method '" + method + "'."),
            method_name_(method)
        {
        }

        /// @brief Returns the unknown method name that triggered the exception.
        /// @return Reference to the requested method name.
        [[nodiscard]] const std::string& method_name() const noexcept { return method_name_; }

    private:
        /// @brief Unrecognized method or topic name.
        std::string method_name_;
    };

    /// @brief Exception thrown when RPC parameters fail schema decoding (`-32602`).
    class InvalidParamsException final : public RpcException
    {
    public:
        /// @brief Constructs an invalid-parameters exception with error code `error_codes::invalid_params`.
        /// @param[in] message Description of the parameter mismatch or missing field.
        /// @param[in] error_data Optional structured JSON parameter details.
        explicit InvalidParamsException(
            const std::string& message, std::optional<JsonValue> error_data = std::nullopt
        ) :
            RpcException(error_codes::invalid_params, message, std::move(error_data))
        {
        }
    };

    /// @brief Exception thrown when an RPC request is cancelled (`-32003`).
    class OperationCancelledException final : public RpcException
    {
    public:
        /// @brief Constructs a cancellation exception with error code `error_codes::operation_cancelled`.
        /// @param[in] message Optional cancellation reason.
        /// @param[in] error_data Optional structured JSON cancellation details.
        explicit OperationCancelledException(
            const std::string& message = "Operation was cancelled.", std::optional<JsonValue> error_data = std::nullopt
        ) :
            RpcException(error_codes::operation_cancelled, message, std::move(error_data))
        {
        }
    };

    /// @brief Exception thrown when a batch or interactive transaction fails or rolls back (`-32004`).
    class TransactionAbortedException final : public RpcException
    {
    public:
        /// @brief Constructs a transaction-aborted exception with error code `error_codes::transaction_aborted`.
        /// @param[in] message Reason the transaction failed or was rolled back.
        /// @param[in] error_data Optional structured JSON transaction error details.
        explicit TransactionAbortedException(
            const std::string& message, std::optional<JsonValue> error_data = std::nullopt
        ) :
            RpcException(error_codes::transaction_aborted, message, std::move(error_data))
        {
        }
    };

    /// @brief Exception thrown when a shared-memory lease operation fails (`-32005`).
    class SharedMemoryException final : public RpcException
    {
    public:
        /// @brief Constructs a shared-memory exception with error code `error_codes::shared_memory_error`.
        /// @param[in] message Description of the shared-memory error.
        /// @param[in] error_data Optional structured JSON shared-memory error details.
        explicit SharedMemoryException(const std::string& message, std::optional<JsonValue> error_data = std::nullopt) :
            RpcException(error_codes::shared_memory_error, message, std::move(error_data))
        {
        }
    };

}  // namespace vivarium
