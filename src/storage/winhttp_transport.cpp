#include <windows.h>

#include <winhttp.h>

#include "storage/winhttp_transport.h"

#include <algorithm>
#include <memory>
#include <vector>

#pragma comment(lib, "winhttp.lib")

namespace bf::storage {
namespace {

struct HandleCloser {
    void operator()(HINTERNET h) const {
        if (h) WinHttpCloseHandle(h);
    }
};
using UniqueHandle = std::unique_ptr<void, HandleCloser>;

Error NetworkError(const char* call) {
    const DWORD code = GetLastError();
    Error e{ErrorKind::Network, std::string(call) + " failed: " + Win32Message(code)};
    e.win32 = code;
    if (code == ERROR_WINHTTP_SECURE_FAILURE) {
        e.message += ". TLS certificate problem: for a local server without TLS use http://";
    }
    return e;
}

std::vector<HttpHeader> ParseRawHeaders(std::wstring_view raw) {
    // "HTTP/1.1 200 OK\r\nName: value\r\n...\r\n\r\n"; the first line is the status line.
    std::vector<HttpHeader> headers;
    const std::string text = WideToUtf8(raw);
    size_t pos = text.find("\r\n");
    while (pos != std::string::npos) {
        pos += 2;
        const size_t end = text.find("\r\n", pos);
        const std::string_view line(text.data() + pos, (end == std::string::npos ? text.size() : end) - pos);
        if (const size_t colon = line.find(':'); colon != std::string_view::npos) {
            headers.push_back({std::string(TrimAscii(line.substr(0, colon))),
                               std::string(TrimAscii(line.substr(colon + 1)))});
        }
        pos = end;
    }
    return headers;
}

}  // namespace

Result<std::shared_ptr<WinHttpTransport>> WinHttpTransport::Create(const WinHttpOptions& options) {
    // AUTOMATIC_PROXY (Windows 8.1+): follows the system proxy settings and WPAD.
    HINTERNET session = WinHttpOpen(options.userAgent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return NetworkError("WinHttpOpen");
    WinHttpSetTimeouts(session, options.resolveTimeoutMs, options.connectTimeoutMs, options.sendTimeoutMs,
                       options.receiveTimeoutMs);
    return std::shared_ptr<WinHttpTransport>(new WinHttpTransport(session));
}

WinHttpTransport::~WinHttpTransport() {
    WinHttpCloseHandle(session_);
}

Result<HttpResponse> WinHttpTransport::Send(const HttpRequest& request, BodyStream* stream) {
    std::wstring host = Utf8ToWide(request.host);
    if (host.size() > 2 && host.front() == L'[' && host.back() == L']') host = host.substr(1, host.size() - 2);

    UniqueHandle connection(WinHttpConnect(session_, host.c_str(), request.port, 0));
    if (!connection) return NetworkError("WinHttpConnect");

    // The target is already percent-encoded exactly as it was signed; WinHTTP must not touch it.
    DWORD flags = WINHTTP_FLAG_ESCAPE_DISABLE | WINHTTP_FLAG_ESCAPE_DISABLE_QUERY;
    if (request.secure) flags |= WINHTTP_FLAG_SECURE;
    UniqueHandle req(WinHttpOpenRequest(connection.get(), Utf8ToWide(request.method).c_str(),
                                        Utf8ToWide(request.target).c_str(), nullptr, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, flags));
    if (!req) return NetworkError("WinHttpOpenRequest");

    // A redirect to another host would invalidate the signature; S3 answers 301 with an error
    // body (wrong region/endpoint) that the caller should see instead.
    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(req.get(), WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof redirectPolicy);

    std::wstring headerBlock;
    for (const auto& h : request.headers) {
        headerBlock += Utf8ToWide(h.name);
        headerBlock += L": ";
        headerBlock += Utf8ToWide(h.value);
        headerBlock += L"\r\n";
    }

    const wchar_t* extraHeaders = headerBlock.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headerBlock.c_str();
    const DWORD extraHeadersLength = headerBlock.empty() ? 0 : static_cast<DWORD>(-1L);
    if (request.bodySource) {
        // Streaming upload: announce the total length, then push the data with WinHttpWriteData.
        if (request.bodySize > MAXDWORD) {
            return Error{ErrorKind::InvalidArgument, "request body over 4 GB; use a multipart upload"};
        }
        const DWORD total = static_cast<DWORD>(request.bodySize);
        if (!WinHttpSendRequest(req.get(), extraHeaders, extraHeadersLength, WINHTTP_NO_REQUEST_DATA, 0, total, 0)) {
            return NetworkError("WinHttpSendRequest");
        }
        std::vector<char> chunk(256 * 1024);
        for (uint64_t sent = 0; sent < request.bodySize;) {
            const size_t want = static_cast<size_t>(std::min<uint64_t>(chunk.size(), request.bodySize - sent));
            auto got = request.bodySource(sent, std::span(chunk.data(), want));
            if (!got) return std::move(got).error();
            if (*got == 0) return Error{ErrorKind::Internal, "upload source ended before the announced size"};
            DWORD written = 0;
            if (!WinHttpWriteData(req.get(), chunk.data(), static_cast<DWORD>(*got), &written)) {
                return NetworkError("WinHttpWriteData");
            }
            sent += *got;
        }
    } else {
        const DWORD bodySize = static_cast<DWORD>(request.body.size());
        void* body = bodySize ? const_cast<char*>(request.body.data()) : WINHTTP_NO_REQUEST_DATA;
        if (!WinHttpSendRequest(req.get(), extraHeaders, extraHeadersLength, body, bodySize, bodySize, 0)) {
            return NetworkError("WinHttpSendRequest");
        }
    }
    if (!WinHttpReceiveResponse(req.get(), nullptr)) return NetworkError("WinHttpReceiveResponse");

    HttpResponse response;
    DWORD status = 0;
    DWORD size = sizeof status;
    if (!WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)) {
        return NetworkError("WinHttpQueryHeaders(status)");
    }
    response.status = static_cast<int>(status);

    size = 0;
    WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &size,
                        WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && size > 0) {
        std::wstring raw(size / sizeof(wchar_t), L'\0');
        if (WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                                raw.data(), &size, WINHTTP_NO_HEADER_INDEX)) {
            raw.resize(size / sizeof(wchar_t));
            response.headers = ParseRawHeaders(raw);
        }
    }

    BodyAction action = BodyAction::Buffer;
    if (stream && stream->onResponse) action = stream->onResponse(response);
    if (action == BodyAction::Abort) return response;

    std::vector<char> buffer(256 * 1024);
    for (;;) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(req.get(), &available)) return NetworkError("WinHttpQueryDataAvailable");
        if (available == 0) break;  // end of body
        const DWORD toRead = available < buffer.size() ? available : static_cast<DWORD>(buffer.size());
        DWORD read = 0;
        if (!WinHttpReadData(req.get(), buffer.data(), toRead, &read)) return NetworkError("WinHttpReadData");
        if (read == 0) break;
        const std::string_view chunk(buffer.data(), read);
        if (action == BodyAction::Stream) {
            if (!stream->onData(chunk)) return Error{ErrorKind::Cancelled, "download stopped by receiver"};
        } else {
            response.body.append(chunk);
        }
    }
    return response;
}

}  // namespace bf::storage
