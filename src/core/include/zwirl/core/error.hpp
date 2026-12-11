#pragma once

#include <optional>
#include <string>
#include <utility>
#include <variant>

namespace zwirl::core {

enum class ErrorCode {
    Ok = 0,
    InvalidArgument,
    NotFound,
    AlreadyExists,
    IoError,
    DatabaseError,
    CorruptObject,
    CompressionError,
    HashMismatch,
    PermissionDenied,
    InternalError
};

struct Error {
    ErrorCode code{ErrorCode::InternalError};
    std::string message;
};

/// Lightweight C++20 Result<T> type for explicit error propagation.
template <typename T>
class Result {
public:
    Result(T value) : data_(std::move(value)) {}
    Result(Error err) : data_(std::move(err)) {}

    [[nodiscard]] bool ok() const noexcept { return std::holds_alternative<T>(data_); }
    explicit operator bool() const noexcept { return ok(); }

    [[nodiscard]] const T& value() const& { return std::get<T>(data_); }
    [[nodiscard]] T& value() & { return std::get<T>(data_); }
    [[nodiscard]] T&& value() && { return std::get<T>(std::move(data_)); }

    [[nodiscard]] const Error& error() const& { return std::get<Error>(data_); }

private:
    std::variant<T, Error> data_;
};

template <>
class Result<void> {
public:
    Result() : err_(std::nullopt) {}
    Result(Error err) : err_(std::move(err)) {}

    [[nodiscard]] bool ok() const noexcept { return !err_.has_value(); }
    explicit operator bool() const noexcept { return ok(); }

    [[nodiscard]] const Error& error() const& { return *err_; }

private:
    std::optional<Error> err_;
};

inline Result<void> ok() { return Result<void>{}; }
inline Error make_error(ErrorCode code, std::string message) {
    return Error{code, std::move(message)};
}

}  // namespace zwirl::core
