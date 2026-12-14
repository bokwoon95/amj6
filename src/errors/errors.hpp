#pragma once

#include <any>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <vector>

namespace amj::errors {

enum class ErrorCode : std::uint8_t {
    GenericError = 1,
};

[[nodiscard]] std::error_code make_error_code(ErrorCode errorCode);

// Success means both errorCode and exceptionPtr are empty.
// All modules share this type. Module-specific enums use their own error
// categories; detail may hold any copyable module-specific error struct.
// Default construction and copying do not allocate. Creating optional payloads may allocate.
// Treat published errors and their cause chains as immutable and acyclic.
struct Error {
    [[nodiscard]] bool hasValue() const noexcept {
        return errorCode.value() != 0 || exceptionPtr != nullptr;
    }

    // Searches this error and its cause chain for an exact code match.
    [[nodiscard]] bool is(std::error_code targetErrorCode) const;

    // First matching error, or nullptr. Borrowed; must remain alive and unchanged.
    [[nodiscard]] const Error* as(std::error_code targetErrorCode) const;

    // Includes contextual messages, underlying failures, and any captured trace.
    [[nodiscard]] std::string toString() const;

    std::error_code errorCode = {};

    std::exception_ptr exceptionPtr = nullptr;

    std::shared_ptr<const std::string> errorMessage = nullptr;

    std::shared_ptr<const std::any> detail = nullptr;

    std::shared_ptr<const Error> cause = nullptr;

    // (file, line, description); null unless explicitly captured.
    std::shared_ptr<const std::vector<std::tuple<std::string, std::uint_least32_t, std::string>>>
        stacktrace = nullptr;
};

template <typename T>
    requires(std::is_integral_v<T> || std::is_enum_v<T>)
[[nodiscard]] Error code(T value, const std::error_category& category) noexcept {
    return Error{
        .errorCode = std::error_code(static_cast<int>(value), category),
    };
}

[[nodiscard]] Error message(std::string errorMessage);

// Captures at most 30 runtime frames; does nothing if the chain already has a trace.
// Call at the origin of an unexpected failure, not at every propagation site.
// Source locations require debug symbols. Capture/formatting may throw.
[[nodiscard]] Error withStackTrace(Error error);

} // namespace amj::errors

namespace std {

template <> struct is_error_code_enum<amj::errors::ErrorCode> : true_type {};

} // namespace std
