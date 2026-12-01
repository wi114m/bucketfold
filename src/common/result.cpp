#include "common/result.h"

namespace bf {

const char* ToString(ErrorKind kind) {
    switch (kind) {
        case ErrorKind::Network: return "network";
        case ErrorKind::Http: return "http";
        case ErrorKind::Auth: return "auth";
        case ErrorKind::NotFound: return "not found";
        case ErrorKind::PreconditionFailed: return "precondition failed";
        case ErrorKind::Parse: return "parse";
        case ErrorKind::InvalidArgument: return "invalid argument";
        case ErrorKind::Cancelled: return "cancelled";
        case ErrorKind::Busy: return "busy";
        case ErrorKind::NotImplemented: return "not implemented";
        case ErrorKind::Internal: return "internal";
    }
    return "unknown";
}

std::string Error::ToString() const {
    std::string s = bf::ToString(kind);
    s += " error";
    if (!message.empty()) {
        s += ": ";
        s += message;
    }
    return s;
}

bool Error::IsRetryable() const {
    switch (kind) {
        case ErrorKind::Network:
        case ErrorKind::Busy:
            return true;
        case ErrorKind::Http:
            if (s3Code == "SlowDown" || s3Code == "RequestTimeout" || s3Code == "InternalError" ||
                s3Code == "ServiceUnavailable") {
                return true;
            }
            return httpStatus == 408 || httpStatus == 429 || httpStatus == 500 || httpStatus == 502 ||
                   httpStatus == 503 || httpStatus == 504;
        default:
            return false;
    }
}

}  // namespace bf
