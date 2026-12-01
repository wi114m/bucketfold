// Bucketfold entry point.
//
// Until the tray app exists (stage 6) this is a developer CLI for talking to a bucket directly.
// Connection settings come from environment variables; this is a test tool only. The real app
// keeps keys in Windows Credential Manager (stage 5).

#include <windows.h>

#include <cstdio>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "common/datetime.h"
#include "common/strings.h"
#include "common/version.h"
#include "storage/s3_provider.h"
#include "storage/winhttp_transport.h"

namespace {

using namespace bf;
using namespace bf::storage;

void PrintUsage() {
    std::puts(
        "Usage:\n"
        "  bucketfold --version\n"
        "  bucketfold ls [prefix]                       list one folder level\n"
        "  bucketfold ls -r [prefix]                    list recursively\n"
        "  bucketfold head <key>                        show object metadata\n"
        "  bucketfold get <key> <file> [offset [len]]   download (a byte range of) an object\n"
        "\n"
        "Connection (environment variables):\n"
        "  BF_ENDPOINT     e.g. http://localhost:9000 or https://s3.eu-central-003.backblazeb2.com\n"
        "  BF_REGION       e.g. us-east-1 (default), auto for Cloudflare R2\n"
        "  BF_BUCKET       bucket name\n"
        "  BF_ACCESS_KEY   access key ID\n"
        "  BF_SECRET_KEY   secret access key\n"
        "  BF_PATH_STYLE   1 = path-style (default), 0 = virtual-hosted");
}

std::string Env(const wchar_t* name, std::string fallback = {}) {
    wchar_t buffer[4096];
    const DWORD n = GetEnvironmentVariableW(name, buffer, static_cast<DWORD>(std::size(buffer)));
    if (n == 0 || n >= std::size(buffer)) return fallback;
    return WideToUtf8(std::wstring_view(buffer, n));
}

int Fail(const Error& e) {
    std::fprintf(stderr, "error: %s\n", e.ToString().c_str());
    return 1;
}

Result<std::unique_ptr<S3Provider>> Connect() {
    S3Config config;
    config.endpoint = Env(L"BF_ENDPOINT");
    config.region = Env(L"BF_REGION", "us-east-1");
    config.bucket = Env(L"BF_BUCKET");
    config.pathStyle = Env(L"BF_PATH_STYLE", "1") != "0";
    if (config.endpoint.empty() || config.bucket.empty()) {
        return Error{ErrorKind::InvalidArgument, "set BF_ENDPOINT and BF_BUCKET (run without arguments for help)"};
    }
    sigv4::Credentials credentials{Env(L"BF_ACCESS_KEY"), Env(L"BF_SECRET_KEY"), {}};

    WinHttpOptions options;
    options.userAgent = L"Bucketfold/" + Utf8ToWide(kVersion);
    auto transport = WinHttpTransport::Create(options);
    if (!transport) return std::move(transport).error();
    return S3Provider::Create(std::move(config), std::move(credentials), std::move(*transport));
}

int CmdList(IStorageProvider& s3, std::string prefix, bool recursive) {
    ListRequest request;
    request.prefix = std::move(prefix);
    if (recursive) request.delimiter.clear();
    size_t files = 0, folders = 0, pages = 0;
    do {
        auto page = s3.List(request);
        if (!page) return Fail(page.error());
        ++pages;
        for (const auto& p : page->commonPrefixes) {
            std::printf("%-12s %-20s %s\n", "<DIR>", "", p.c_str());
            ++folders;
        }
        for (const auto& o : page->objects) {
            std::printf("%12llu %-20s %s\n", static_cast<unsigned long long>(o.size),
                        FormatIso8601(o.lastModified).c_str(), o.key.c_str());
            ++files;
        }
        request.continuationToken = page->isTruncated ? page->nextContinuationToken : std::string{};
    } while (!request.continuationToken.empty());
    std::printf("\n%zu file(s), %zu folder(s), %zu page(s)\n", files, folders, pages);
    return 0;
}

int CmdHead(IStorageProvider& s3, const std::string& key) {
    auto info = s3.Head(key);
    if (!info) return Fail(info.error());
    std::printf("Key:           %s\nSize:          %llu\nETag:          %s\nLast-Modified: %s\nStorage class: %s\n",
                info->key.c_str(), static_cast<unsigned long long>(info->size), info->etag.c_str(),
                FormatIso8601(info->lastModified).c_str(),
                info->storageClass.empty() ? "(default)" : info->storageClass.c_str());
    return 0;
}

int CmdGet(IStorageProvider& s3, const std::string& key, const std::wstring& file, uint64_t offset,
           std::optional<uint64_t> length) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::fprintf(stderr, "error: cannot create %s\n", WideToUtf8(file).c_str());
        return 1;
    }
    RangeRequest request{key, offset, length, {}};
    uint64_t done = 0;
    int lastPercent = -1;
    uint64_t total = length.value_or(0);
    auto result = s3.GetRange(request, [&](std::string_view chunk) {
        out.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        done += chunk.size();
        if (total > 0) {
            const int percent = static_cast<int>(done * 100 / total);
            if (percent != lastPercent) {
                std::fprintf(stderr, "\r%3d%%  %llu bytes", percent, static_cast<unsigned long long>(done));
                lastPercent = percent;
            }
        }
        return static_cast<bool>(out);
    });
    std::fputs("\n", stderr);
    if (!result) return Fail(result.error());
    std::printf("Downloaded %llu bytes (object size %llu, ETag %s)\n",
                static_cast<unsigned long long>(result->bytesReceived),
                static_cast<unsigned long long>(result->objectSize), result->etag.c_str());
    return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);  // keys are UTF-8

    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.push_back(WideToUtf8(argv[i]));

    if (args.empty()) {
        std::printf("Bucketfold %.*s\n\n", static_cast<int>(kVersion.size()), kVersion.data());
        PrintUsage();
        return 0;
    }
    if (args[0] == "--version") {
        std::printf("Bucketfold %.*s\n", static_cast<int>(kVersion.size()), kVersion.data());
        return 0;
    }

    const std::string& cmd = args[0];
    if (cmd != "ls" && cmd != "head" && cmd != "get") {
        PrintUsage();
        return 2;
    }

    auto s3 = Connect();
    if (!s3) return Fail(s3.error());

    if (cmd == "ls") {
        const bool recursive = args.size() > 1 && args[1] == "-r";
        const size_t prefixIndex = recursive ? 2 : 1;
        return CmdList(**s3, args.size() > prefixIndex ? args[prefixIndex] : std::string{}, recursive);
    }
    if (cmd == "head" && args.size() == 2) return CmdHead(**s3, args[1]);
    if (cmd == "get" && args.size() >= 3 && args.size() <= 5) {
        uint64_t offset = 0;
        std::optional<uint64_t> length;
        try {
            if (args.size() >= 4) offset = std::stoull(args[3]);
            if (args.size() == 5) length = std::stoull(args[4]);
        } catch (const std::exception&) {
            std::fputs("error: offset and length must be numbers\n", stderr);
            return 2;
        }
        return CmdGet(**s3, args[1], argv[3], offset, length);
    }
    PrintUsage();
    return 2;
}
