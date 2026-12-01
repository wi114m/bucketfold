#include "storage/s3_provider.h"

#include <algorithm>
#include <charconv>
#include <thread>

#include "common/log.h"
#include "storage/s3_xml.h"

namespace bf::storage {
namespace {

// SHA-256 of an empty body: GET/HEAD/DELETE requests.
constexpr std::string_view kEmptyPayloadHash = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

std::optional<uint64_t> ParseU64(std::string_view s) {
    uint64_t v = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || ptr != s.data() + s.size()) return std::nullopt;
    return v;
}

std::string StripQuotes(std::string_view s) {
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') s = s.substr(1, s.size() - 2);
    return std::string(s);
}

// "bytes 100-199/1000" (total may be "*").
struct ContentRange {
    uint64_t first = 0, last = 0;
    std::optional<uint64_t> total;
};
std::optional<ContentRange> ParseContentRange(std::string_view s) {
    if (!s.starts_with("bytes ")) return std::nullopt;
    s.remove_prefix(6);
    const size_t dash = s.find('-');
    const size_t slash = s.find('/');
    if (dash == std::string_view::npos || slash == std::string_view::npos || dash > slash) return std::nullopt;
    auto first = ParseU64(s.substr(0, dash));
    auto last = ParseU64(s.substr(dash + 1, slash - dash - 1));
    if (!first || !last || *last < *first) return std::nullopt;
    ContentRange r{*first, *last, std::nullopt};
    if (s.substr(slash + 1) != "*") {
        r.total = ParseU64(s.substr(slash + 1));
        if (!r.total) return std::nullopt;
    }
    return r;
}

}  // namespace

Result<std::unique_ptr<S3Provider>> S3Provider::Create(S3Config config, sigv4::Credentials credentials,
                                                       std::shared_ptr<IHttpTransport> transport, Clock clock) {
    if (config.bucket.empty()) return Error{ErrorKind::InvalidArgument, "bucket name is empty"};
    if (config.region.empty()) return Error{ErrorKind::InvalidArgument, "region is empty (use us-east-1 or auto)"};
    if (credentials.accessKeyId.empty() || credentials.secretAccessKey.empty()) {
        return Error{ErrorKind::InvalidArgument, "access key ID or secret key is empty"};
    }
    if (!transport) return Error{ErrorKind::InvalidArgument, "no HTTP transport"};
    auto endpoint = ParseEndpoint(config.endpoint);
    if (!endpoint) return std::move(endpoint).error();
    if (!clock) clock = [] { return std::chrono::system_clock::now(); };
    return std::unique_ptr<S3Provider>(new S3Provider(std::move(config), std::move(*endpoint),
                                                      std::move(credentials), std::move(transport),
                                                      std::move(clock)));
}

S3Provider::S3Provider(S3Config config, Endpoint endpoint, sigv4::Credentials credentials,
                       std::shared_ptr<IHttpTransport> transport, Clock clock)
    : config_(std::move(config)),
      endpoint_(std::move(endpoint)),
      credentials_(std::move(credentials)),
      transport_(std::move(transport)),
      clock_(std::move(clock)) {}

HttpRequest S3Provider::BuildRequest(std::string_view method, std::string_view key,
                                     std::vector<sigv4::QueryParam> query, std::vector<HttpHeader> headers,
                                     std::string_view payloadHash) const {
    Endpoint target = endpoint_;
    std::string path;
    if (config_.pathStyle) {
        path = "/" + UriEncode(config_.bucket, true);
        if (!key.empty()) path += "/" + UriEncode(key, false);
    } else {
        // Note: bucket names with dots break TLS here (*.s3.amazonaws.com wildcard); use path-style.
        target.host = config_.bucket + "." + endpoint_.host;
        path = "/" + UriEncode(key, false);
    }

    const std::string amzDate = FormatAmzDate(clock_());
    headers.push_back({"x-amz-date", amzDate});
    headers.push_back({"x-amz-content-sha256", std::string(payloadHash)});
    if (!credentials_.sessionToken.empty()) headers.push_back({"x-amz-security-token", credentials_.sessionToken});

    // Every header we send is signed (host is added by WinHTTP from host:port, same value).
    sigv4::SigningInput in;
    in.method = std::string(method);
    in.canonicalUri = path;
    in.query = query;
    in.payloadHash = std::string(payloadHash);
    in.amzDate = amzDate;
    in.region = config_.region;
    in.headers.emplace_back("host", target.HostHeader());
    for (const auto& h : headers) in.headers.emplace_back(h.name, h.value);
    const auto signature = sigv4::Sign(in, credentials_);
    headers.push_back({"Authorization", signature.authorization});

    HttpRequest req;
    req.method = std::string(method);
    req.secure = target.secure;
    req.host = target.host;
    req.port = target.port;
    const std::string queryString = sigv4::CanonicalQueryString(query);
    req.target = queryString.empty() ? path : path + "?" + queryString;
    req.headers = std::move(headers);
    return req;
}

Error S3Provider::MapError(const HttpResponse& response, std::string_view key) const {
    Error e;
    e.httpStatus = response.status;
    const auto info = ParseS3Error(response.body);
    if (info) e.s3Code = info->code;

    switch (response.status) {
        case 401:
        case 403: e.kind = ErrorKind::Auth; break;
        case 404: e.kind = ErrorKind::NotFound; break;
        case 412: e.kind = ErrorKind::PreconditionFailed; break;
        default: e.kind = ErrorKind::Http; break;
    }

    e.message = "HTTP " + std::to_string(response.status);
    if (info && !info->code.empty()) e.message += " " + info->code;
    if (info && !info->message.empty()) e.message += ": " + info->message;
    if (!key.empty()) e.message += " [key: " + std::string(key) + "]";

    // Hints for the mistakes people actually make when configuring an S3-compatible service.
    if (e.s3Code == "SignatureDoesNotMatch") {
        e.message += " (check the secret key and the region)";
    } else if (e.s3Code == "InvalidAccessKeyId") {
        e.message += " (check the access key ID)";
    } else if (e.s3Code == "RequestTimeTooSkewed") {
        e.message += " (the computer clock is wrong; sync it)";
    } else if (e.s3Code == "AuthorizationHeaderMalformed" || response.status == 301) {
        e.message += " (wrong region or endpoint for this bucket; try path-style addressing)";
    } else if (e.s3Code == "NoSuchBucket") {
        e.message += " (check the bucket name)";
    }
    return e;
}

Result<ListPage> S3Provider::List(const ListRequest& request) {
    std::vector<sigv4::QueryParam> query{{"list-type", "2"}, {"max-keys", std::to_string(request.maxKeys)}};
    if (!request.prefix.empty()) query.emplace_back("prefix", request.prefix);
    if (!request.delimiter.empty()) query.emplace_back("delimiter", request.delimiter);
    if (!request.continuationToken.empty()) query.emplace_back("continuation-token", request.continuationToken);

    auto response = transport_->Send(BuildRequest("GET", {}, std::move(query), {}, kEmptyPayloadHash), nullptr);
    if (!response) return std::move(response).error();
    if (response->status != 200) return MapError(*response, {});
    return ParseListObjectsV2(response->body);
}

Result<ObjectInfo> S3Provider::Head(std::string_view key) {
    if (key.empty()) return Error{ErrorKind::InvalidArgument, "HEAD needs an object key"};
    auto response = transport_->Send(BuildRequest("HEAD", key, {}, {}, kEmptyPayloadHash), nullptr);
    if (!response) return std::move(response).error();
    if (response->status != 200) return MapError(*response, key);  // HEAD errors have no body

    ObjectInfo info;
    info.key = std::string(key);
    if (auto* v = response->FindHeader("content-length")) info.size = ParseU64(*v).value_or(0);
    if (auto* v = response->FindHeader("etag")) info.etag = StripQuotes(*v);
    if (auto* v = response->FindHeader("last-modified")) info.lastModified = ParseHttpDate(*v).value_or(TimePoint{});
    if (auto* v = response->FindHeader("x-amz-storage-class")) info.storageClass = *v;
    return info;
}

Result<RangeResult> S3Provider::GetRange(const RangeRequest& request, const DataSink& sink) {
    if (request.key.empty()) return Error{ErrorKind::InvalidArgument, "GET needs an object key"};
    if (request.length && *request.length == 0) return RangeResult{};

    std::vector<HttpHeader> headers;
    const bool ranged = request.offset > 0 || request.length.has_value();
    if (ranged) {
        std::string range = "bytes=" + std::to_string(request.offset) + "-";
        if (request.length) range += std::to_string(request.offset + *request.length - 1);
        headers.push_back({"range", range});
    }
    if (!request.ifMatch.empty()) headers.push_back({"if-match", "\"" + request.ifMatch + "\""});

    RangeResult result;
    uint64_t expected = 0;       // bytes the server said it will send
    uint64_t remaining = UINT64_MAX;  // cap when a server ignores Range and sends the whole object
    bool reachedCap = false;
    bool sinkCancelled = false;
    std::optional<Error> protocolError;

    BodyStream stream;
    stream.onResponse = [&](const HttpResponse& head) {
        if (auto* v = head.FindHeader("etag")) result.etag = StripQuotes(*v);
        const auto contentLength = head.FindHeader("content-length");
        if (head.status == 206) {
            const auto* cr = head.FindHeader("content-range");
            const auto parsed = cr ? ParseContentRange(*cr) : std::nullopt;
            if (!parsed || parsed->first != request.offset) {
                protocolError = Error{ErrorKind::Parse, "206 response with bad Content-Range"};
                return BodyAction::Abort;
            }
            expected = parsed->last - parsed->first + 1;
            result.objectSize = parsed->total.value_or(0);
            return BodyAction::Stream;
        }
        if (head.status == 200) {
            // Full object. Only acceptable if we asked from offset 0 (some servers answer a
            // whole-object range with 200); then send the caller just the part it asked for.
            if (request.offset > 0) {
                protocolError = Error{ErrorKind::Http, "server ignored the Range header (HTTP 200)"};
                return BodyAction::Abort;
            }
            result.objectSize = contentLength ? ParseU64(*contentLength).value_or(0) : 0;
            expected = request.length ? std::min(*request.length, result.objectSize) : result.objectSize;
            remaining = expected;
            return BodyAction::Stream;
        }
        return BodyAction::Buffer;  // error body, parsed by MapError
    };
    stream.onData = [&](std::string_view chunk) {
        if (chunk.size() > remaining) chunk = chunk.substr(0, static_cast<size_t>(remaining));
        result.bytesReceived += chunk.size();
        if (remaining != UINT64_MAX) remaining -= chunk.size();
        if (!chunk.empty() && !sink(chunk)) {
            sinkCancelled = true;
            return false;
        }
        if (remaining == 0) {
            reachedCap = true;
            return false;
        }
        return true;
    };

    auto response = transport_->Send(BuildRequest("GET", request.key, {}, std::move(headers), kEmptyPayloadHash),
                                     &stream);
    if (protocolError) return *protocolError;
    if (!response) {
        if (reachedCap) return result;
        if (sinkCancelled) return Error{ErrorKind::Cancelled, "download cancelled"};
        return std::move(response).error();
    }
    if (response->status != 200 && response->status != 206) return MapError(*response, request.key);
    if (result.bytesReceived != expected) {
        return Error{ErrorKind::Network, "connection closed early: received " + std::to_string(result.bytesReceived) +
                                             " of " + std::to_string(expected) + " bytes"};
    }
    return result;
}

Result<PutResult> S3Provider::Put(std::string_view key, IUploadSource& source) {
    if (key.empty()) return Error{ErrorKind::InvalidArgument, "PUT needs an object key"};
    const uint64_t size = source.Size();
    constexpr uint64_t kMaxSinglePut = 5ull << 30;  // S3 limit for one PutObject
    if (size > kMaxSinglePut) return Error{ErrorKind::InvalidArgument, "object over 5 GiB needs a multipart upload"};

    // SigV4 signs the payload hash, which must be known before the first byte is sent, so the
    // data is read twice: once to hash it, once to send it. The caller keeps it from changing
    // in between (the uploader holds the file open with write sharing denied).
    crypto::Sha256 hash;
    std::vector<char> buffer(1 << 20);
    for (uint64_t offset = 0; offset < size;) {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(buffer.size(), size - offset));
        auto n = source.ReadAt(offset, std::span(buffer.data(), want));
        if (!n) return std::move(n).error();
        if (*n == 0) return Error{ErrorKind::Internal, "file shrank while uploading"};
        hash.Update(buffer.data(), *n);
        offset += *n;
    }

    auto request = BuildRequest("PUT", key, {}, {{"content-type", "application/octet-stream"}},
                                crypto::ToHex(hash.Finish()));
    request.bodySize = size;
    request.bodySource = [&source](uint64_t offset, std::span<char> out) { return source.ReadAt(offset, out); };

    auto response = transport_->Send(request, nullptr);
    if (!response) return std::move(response).error();
    if (response->status != 200) return MapError(*response, key);
    PutResult result;
    if (auto* v = response->FindHeader("etag")) result.etag = StripQuotes(*v);
    return result;
}

Result<std::string> S3Provider::HashRange(IUploadSource& source, uint64_t offset, uint64_t length) {
    crypto::Sha256 hash;
    std::vector<char> buffer(1 << 20);
    for (uint64_t done = 0; done < length;) {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(buffer.size(), length - done));
        auto n = source.ReadAt(offset + done, std::span(buffer.data(), want));
        if (!n) return std::move(n).error();
        if (*n == 0) return Error{ErrorKind::Internal, "file shrank while uploading"};
        hash.Update(buffer.data(), *n);
        done += *n;
    }
    return crypto::ToHex(hash.Finish());
}

Result<PutResult> S3Provider::MultipartUpload(std::string_view key, IUploadSource& source, uint64_t partSize,
                                              const ProgressCallback& progress) {
    if (key.empty()) return Error{ErrorKind::InvalidArgument, "multipart upload needs an object key"};
    const uint64_t size = source.Size();
    // S3 rules: parts of at least 5 MiB (except the last), at most 10,000 parts, 5 GiB per part.
    constexpr uint64_t kMinPart = 5ull << 20, kMaxParts = 10'000;
    partSize = std::max({partSize, kMinPart, (size + kMaxParts - 1) / kMaxParts});
    if (partSize > (5ull << 30)) return Error{ErrorKind::InvalidArgument, "object too large for multipart upload"};

    // 1. CreateMultipartUpload: POST /key?uploads
    auto init = transport_->Send(BuildRequest("POST", key, {{"uploads", ""}}, {{"content-type", "application/octet-stream"}},
                                              kEmptyPayloadHash),
                                 nullptr);
    if (!init) return std::move(init).error();
    if (init->status != 200) return MapError(*init, key);
    auto uploadId = ParseInitiateMultipartUpload(init->body);
    if (!uploadId) return std::move(uploadId).error();

    // Unfinished uploads keep their parts (and their storage cost) until aborted.
    auto abort = [&](Error why) -> Error {
        auto r = transport_->Send(BuildRequest("DELETE", key, {{"uploadId", *uploadId}}, {}, kEmptyPayloadHash), nullptr);
        if (!r || (r->status != 204 && r->status != 200)) {
            why.message += " (AbortMultipartUpload also failed; set a bucket lifecycle rule to clean up incomplete uploads)";
        }
        return why;
    };

    // 2. UploadPart for each part, each with its own payload hash and a few local retries.
    std::vector<std::string> etags;
    const uint64_t parts = size == 0 ? 1 : (size + partSize - 1) / partSize;
    for (uint64_t part = 0; part < parts; ++part) {
        const uint64_t offset = part * partSize;
        const uint64_t length = std::min(partSize, size - offset);
        auto hash = HashRange(source, offset, length);
        if (!hash) return abort(std::move(hash).error());

        Result<HttpResponse> response = Error{ErrorKind::Internal, "not sent"};
        for (int attempt = 1; attempt <= 3; ++attempt) {
            auto request = BuildRequest(
                "PUT", key, {{"partNumber", std::to_string(part + 1)}, {"uploadId", *uploadId}}, {}, *hash);
            request.bodySize = length;
            // Never read past this part, whatever buffer size the transport asks with.
            request.bodySource = [&source, offset, length](uint64_t o, std::span<char> out) -> Result<size_t> {
                if (o >= length) return size_t{0};
                return source.ReadAt(offset + o, out.first(static_cast<size_t>(std::min<uint64_t>(out.size(), length - o))));
            };
            response = transport_->Send(request, nullptr);
            if (response && response->status == 200) break;
            const Error e = response ? MapError(*response, key) : response.error();
            if (!e.IsRetryable() || attempt == 3) return abort(e);
            LogWarn("part " + std::to_string(part + 1) + " of " + std::string(key) + " failed, retrying: " + e.ToString());
            std::this_thread::sleep_for(std::chrono::seconds(attempt));
        }
        const auto* etag = response->FindHeader("etag");
        if (!etag) return abort(Error{ErrorKind::Parse, "UploadPart response without ETag"});
        etags.push_back(StripQuotes(*etag));
        if (progress && !progress(offset + length, size)) return abort(Error{ErrorKind::Cancelled, "upload cancelled"});
    }

    // 3. CompleteMultipartUpload: POST /key?uploadId=... with the part list.
    auto request = BuildRequest("POST", key, {{"uploadId", *uploadId}}, {{"content-type", "application/xml"}},
                                crypto::Sha256Hex(BuildCompleteMultipartUpload(etags)));
    request.body = BuildCompleteMultipartUpload(etags);
    auto done = transport_->Send(request, nullptr);
    if (!done) return abort(std::move(done).error());
    if (done->status != 200) return abort(MapError(*done, key));
    auto etag = ParseCompleteMultipartUpload(done->body);
    if (!etag) return abort(std::move(etag).error());
    return PutResult{std::move(*etag)};
}

Status S3Provider::Delete(std::string_view key) {
    if (key.empty()) return Error{ErrorKind::InvalidArgument, "DELETE needs an object key"};
    auto response = transport_->Send(BuildRequest("DELETE", key, {}, {}, kEmptyPayloadHash), nullptr);
    if (!response) return std::move(response).error();
    // S3 answers 204 whether or not the key existed; some compatible servers answer 404.
    if (response->status == 204 || response->status == 200 || response->status == 404) return {};
    return MapError(*response, key);
}

Result<PutResult> S3Provider::Copy(std::string_view sourceKey, std::string_view destinationKey) {
    if (sourceKey.empty() || destinationKey.empty()) return Error{ErrorKind::InvalidArgument, "COPY needs both keys"};
    // Server-side copy, no data passes through us. Limited to 5 GiB per request by S3.
    std::vector<HttpHeader> headers{
        {"x-amz-copy-source", "/" + UriEncode(config_.bucket, true) + "/" + UriEncode(sourceKey, false)}};
    auto response =
        transport_->Send(BuildRequest("PUT", destinationKey, {}, std::move(headers), kEmptyPayloadHash), nullptr);
    if (!response) return std::move(response).error();
    if (response->status != 200) return MapError(*response, sourceKey);
    auto etag = ParseCopyObjectResult(response->body);
    if (!etag) return std::move(etag).error();
    return PutResult{std::move(*etag)};
}

}  // namespace bf::storage
