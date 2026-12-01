#include <windows.h>

#include <shlwapi.h>
#include <wrl/client.h>
#include <xmllite.h>

#include "storage/s3_xml.h"

#include <charconv>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <vector>

#include "common/datetime.h"
#include "common/strings.h"
#include "storage/uri.h"

#pragma comment(lib, "xmllite.lib")
#pragma comment(lib, "shlwapi.lib")

namespace bf::storage {
namespace {

using Microsoft::WRL::ComPtr;
using Path = std::vector<std::wstring>;

// Calls onEnd(path, text) when each element closes, where path is the element names from the
// root (namespaces ignored) and text the element's own character data.
Status WalkXml(std::string_view xml, const std::function<void(const Path&, const std::wstring&)>& onEnd) {
    ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(xml.data()), static_cast<UINT>(xml.size())));
    if (!stream) return Error{ErrorKind::Internal, "SHCreateMemStream failed"};

    ComPtr<IXmlReader> reader;
    HRESULT hr = CreateXmlReader(__uuidof(IXmlReader), reinterpret_cast<void**>(reader.GetAddressOf()), nullptr);
    if (FAILED(hr)) return Error{ErrorKind::Internal, "CreateXmlReader failed"};
    reader->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit);
    hr = reader->SetInput(stream.Get());
    if (FAILED(hr)) return Error{ErrorKind::Internal, "IXmlReader::SetInput failed"};

    Path path;
    std::vector<std::wstring> text;
    XmlNodeType type = XmlNodeType_None;
    while ((hr = reader->Read(&type)) == S_OK) {
        switch (type) {
            case XmlNodeType_Element: {
                const wchar_t* name = nullptr;
                reader->GetLocalName(&name, nullptr);
                path.emplace_back(name ? name : L"");
                text.emplace_back();
                if (reader->IsEmptyElement()) {  // <Prefix/> produces no EndElement node
                    onEnd(path, text.back());
                    path.pop_back();
                    text.pop_back();
                }
                break;
            }
            case XmlNodeType_Text:
            case XmlNodeType_CDATA:
            case XmlNodeType_Whitespace:
                if (!text.empty()) {
                    const wchar_t* value = nullptr;
                    UINT length = 0;
                    reader->GetValue(&value, &length);
                    text.back().append(value, length);
                }
                break;
            case XmlNodeType_EndElement:
                if (!path.empty()) {
                    onEnd(path, text.back());
                    path.pop_back();
                    text.pop_back();
                }
                break;
            default:
                break;
        }
    }
    if (FAILED(hr)) {
        char buf[16];
        std::snprintf(buf, sizeof buf, "%08lX", static_cast<unsigned long>(hr));
        return Error{ErrorKind::Parse, std::string("malformed XML (HRESULT 0x") + buf + ")"};
    }
    return {};
}

bool Is(const Path& path, std::initializer_list<const wchar_t*> names) {
    if (path.size() != names.size()) return false;
    size_t i = 0;
    for (const wchar_t* n : names) {
        if (path[i++] != n) return false;
    }
    return true;
}

std::string StripQuotes(std::string s) {
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') return s.substr(1, s.size() - 2);
    return s;
}

}  // namespace

Result<ListPage> ParseListObjectsV2(std::string_view xml) {
    ListPage page;
    ObjectInfo current;
    bool urlEncoded = false;
    std::wstring root;
    std::optional<Error> fieldError;

    auto status = WalkXml(xml, [&](const Path& path, const std::wstring& wtext) {
        if (root.empty()) root = path.front();
        if (path.front() != L"ListBucketResult") return;
        const std::string text = WideToUtf8(wtext);

        if (Is(path, {L"ListBucketResult", L"IsTruncated"})) {
            page.isTruncated = text == "true";
        } else if (Is(path, {L"ListBucketResult", L"NextContinuationToken"})) {
            page.nextContinuationToken = text;
        } else if (Is(path, {L"ListBucketResult", L"EncodingType"})) {
            urlEncoded = text == "url";
        } else if (Is(path, {L"ListBucketResult", L"Contents", L"Key"})) {
            current.key = text;
        } else if (Is(path, {L"ListBucketResult", L"Contents", L"Size"})) {
            const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), current.size);
            if (ec != std::errc{} && !fieldError) fieldError = Error{ErrorKind::Parse, "bad <Size>: " + text};
        } else if (Is(path, {L"ListBucketResult", L"Contents", L"ETag"})) {
            current.etag = StripQuotes(text);
        } else if (Is(path, {L"ListBucketResult", L"Contents", L"LastModified"})) {
            if (auto tp = ParseIso8601(text)) {
                current.lastModified = *tp;
            } else if (!fieldError) {
                fieldError = Error{ErrorKind::Parse, "bad <LastModified>: " + text};
            }
        } else if (Is(path, {L"ListBucketResult", L"Contents", L"StorageClass"})) {
            current.storageClass = text;
        } else if (Is(path, {L"ListBucketResult", L"Contents"})) {
            page.objects.push_back(std::move(current));
            current = {};
        } else if (Is(path, {L"ListBucketResult", L"CommonPrefixes", L"Prefix"})) {
            page.commonPrefixes.push_back(text);
        }
    });
    if (!status) return std::move(status).error();
    if (root != L"ListBucketResult") {
        return Error{ErrorKind::Parse, "expected <ListBucketResult>, got <" + WideToUtf8(root) + ">"};
    }
    if (fieldError) return *fieldError;

    if (urlEncoded) {  // EncodingType may come after the entries, so decode at the end
        for (auto& o : page.objects) o.key = UriDecode(o.key, true);
        for (auto& p : page.commonPrefixes) p = UriDecode(p, true);
    }
    return page;
}

namespace {

// Reads <Root><Field>..</Field></Root>; an <Error> body becomes an error (S3 sometimes sends it
// with status 200 for long-running operations).
Result<std::string> ParseSingleField(std::string_view xml, const wchar_t* rootName, const wchar_t* field,
                                     const char* operation) {
    if (auto error = ParseS3Error(xml)) {
        Error e{ErrorKind::Http, std::string(operation) + " failed: " + error->code + ": " + error->message};
        e.httpStatus = 200;
        e.s3Code = error->code;
        return e;
    }
    std::wstring root;
    std::string value;
    auto status = WalkXml(xml, [&](const Path& path, const std::wstring& text) {
        if (root.empty()) root = path.front();
        if (path.size() == 2 && path[0] == rootName && path[1] == field) value = StripQuotes(WideToUtf8(text));
    });
    if (!status) return std::move(status).error();
    if (root != rootName) {
        return Error{ErrorKind::Parse, "expected <" + WideToUtf8(rootName) + ">, got <" + WideToUtf8(root) + ">"};
    }
    if (value.empty()) return Error{ErrorKind::Parse, "missing <" + WideToUtf8(field) + "> in " + operation + " response"};
    return value;
}

}  // namespace

Result<std::string> ParseCopyObjectResult(std::string_view xml) {
    return ParseSingleField(xml, L"CopyObjectResult", L"ETag", "CopyObject");
}

Result<std::string> ParseInitiateMultipartUpload(std::string_view xml) {
    return ParseSingleField(xml, L"InitiateMultipartUploadResult", L"UploadId", "CreateMultipartUpload");
}

Result<std::string> ParseCompleteMultipartUpload(std::string_view xml) {
    return ParseSingleField(xml, L"CompleteMultipartUploadResult", L"ETag", "CompleteMultipartUpload");
}

std::string BuildCompleteMultipartUpload(const std::vector<std::string>& partEtags) {
    std::string xml = "<CompleteMultipartUpload>";
    for (size_t i = 0; i < partEtags.size(); ++i) {
        // ETags are hex (+ "-N"), so no XML escaping is needed; quotes as S3 returned them.
        xml += "<Part><PartNumber>" + std::to_string(i + 1) + "</PartNumber><ETag>\"" + partEtags[i] +
               "\"</ETag></Part>";
    }
    xml += "</CompleteMultipartUpload>";
    return xml;
}

std::optional<S3ErrorInfo> ParseS3Error(std::string_view xml) {
    if (xml.empty()) return std::nullopt;
    S3ErrorInfo info;
    bool isError = false;
    auto status = WalkXml(xml, [&](const Path& path, const std::wstring& text) {
        if (path.front() != L"Error") return;
        isError = true;
        if (Is(path, {L"Error", L"Code"})) info.code = WideToUtf8(text);
        if (Is(path, {L"Error", L"Message"})) info.message = WideToUtf8(text);
        if (Is(path, {L"Error", L"RequestId"})) info.requestId = WideToUtf8(text);
    });
    if (!status || !isError) return std::nullopt;
    return info;
}

}  // namespace bf::storage
