#pragma once

#include <stdexcept>
#include <string>

namespace vivarium
{

    /// Standard JSON-RPC 2.0 and Vivarium domain error codes transmitted on the wire.
    namespace error_codes
    {

        inline constexpr int parse_error = -32700;
        inline constexpr int invalid_request = -32600;
        inline constexpr int method_not_found = -32601;
        inline constexpr int invalid_params = -32602;
        inline constexpr int internal_error = -32603;

        inline constexpr int unauthorized = -32001;
        inline constexpr int validation_error = -32002;
        inline constexpr int operation_cancelled = -32003;
        inline constexpr int transaction_aborted = -32004;
        inline constexpr int shared_memory_error = -32005;

    }  // namespace error_codes

    /// Base exception carrying a structured Vivarium JSON-RPC error code.
    class RpcException : public std::runtime_error
    {
    public:
        RpcException(int error_code, const std::string& message) : std::runtime_error(message), error_code_(error_code)
        {
        }

        [[nodiscard]] int error_code() const noexcept { return error_code_; }

    private:
        int error_code_;
    };

    /// Exception thrown by CQRS handlers when domain validation fails (-32002).
    class ValidationException final : public RpcException
    {
    public:
        explicit ValidationException(const std::string& message) : RpcException(error_codes::validation_error, message)
        {
        }
    };

    /// Exception thrown when an unknown RPC method or event topic is requested (-32601).
    class MethodNotFoundException final : public RpcException
    {
    public:
        explicit MethodNotFoundException(const std::string& method) :
            RpcException(error_codes::method_not_found, "Unknown Vivarium RPC method '" + method + "'."),
            method_name_(method)
        {
        }

        [[nodiscard]] const std::string& method_name() const noexcept { return method_name_; }

    private:
        std::string method_name_;
    };

    /// Exception thrown when RPC parameters fail schema decoding (-32602).
    class InvalidParamsException final : public RpcException
    {
    public:
        explicit InvalidParamsException(const std::string& message) : RpcException(error_codes::invalid_params, message)
        {
        }
    };

    /// Exception thrown when an RPC request is cancelled (-32003).
    class OperationCancelledException final : public RpcException
    {
    public:
        explicit OperationCancelledException(const std::string& message = "Operation was cancelled.") :
            RpcException(error_codes::operation_cancelled, message)
        {
        }
    };

    /// Exception thrown when a batch or interactive transaction fails or rolls back (-32004).
    class TransactionAbortedException final : public RpcException
    {
    public:
        explicit TransactionAbortedException(const std::string& message) :
            RpcException(error_codes::transaction_aborted, message)
        {
        }
    };

    /// Exception thrown when a shared-memory lease operation fails (-32005).
    class SharedMemoryException final : public RpcException
    {
    public:
        explicit SharedMemoryException(const std::string& message) :
            RpcException(error_codes::shared_memory_error, message)
        {
        }
    };

}  // namespace vivarium
