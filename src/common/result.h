#pragma once

// Error handling without exceptions for everything that can fail at runtime
// (network, servers, user input). Exceptions are reserved for programming errors.

#include <cstdint>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

namespace bf {

enum class ErrorKind {
    Network,             // DNS, connect, TLS, timeout, connection reset. Usually transient.
    Http,                // Unexpected HTTP status (see Error::httpStatus).
    Auth,                // 401/403: wrong keys, wrong region, clock skew, no permission.
    NotFound,            // 404, NoSuchKey, NoSuchBucket.
    PreconditionFailed,  // 412: If-Match failed, i.e. the object changed on the server.
    Parse,               // Malformed server response.
    InvalidArgument,     // Bad configuration or caller input.
    Cancelled,           // Cancelled by the caller.
    Busy,                // A local file is in use (being written by an app). Retry later.
    NotImplemented,
    Internal,
};

const char* ToString(ErrorKind kind);

struct Error {
    ErrorKind kind = ErrorKind::Internal;
    std::string message;
    int httpStatus = 0;
    std::string s3Code;  // e.g. "NoSuchKey", "SignatureDoesNotMatch"
    uint32_t win32 = 0;  // Win32/WinHTTP error code for Network errors

    std::string ToString() const;

    // Whether the same request may succeed if repeated later (used by the retry queue).
    bool IsRetryable() const;
};

struct Ok {};

template <class T = Ok>
class [[nodiscard]] Result {
public:
    Result()
        requires std::is_same_v<T, Ok>
        : v_(std::in_place_index<0>) {}
    Result(T value) : v_(std::in_place_index<0>, std::move(value)) {}
    Result(Error error) : v_(std::in_place_index<1>, std::move(error)) {}

    bool ok() const noexcept { return v_.index() == 0; }
    explicit operator bool() const noexcept { return ok(); }

    T& value() & { return std::get<0>(v_); }
    const T& value() const& { return std::get<0>(v_); }
    T&& value() && { return std::get<0>(std::move(v_)); }

    T* operator->() { return &value(); }
    const T* operator->() const { return &value(); }
    T& operator*() & { return value(); }
    const T& operator*() const& { return value(); }

    const Error& error() const& { return std::get<1>(v_); }
    Error&& error() && { return std::get<1>(std::move(v_)); }

private:
    std::variant<T, Error> v_;
};

using Status = Result<Ok>;

}  // namespace bf
