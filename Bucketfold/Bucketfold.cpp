// Bucketfold entry point.
//
// Until the tray app exists (stage 6) this is a developer CLI. Connection settings come from
// environment variables; this is a test tool only. The real app keeps keys in Windows
// Credential Manager (stage 5).

#include <windows.h>

#include <objbase.h>
#include <shlobj.h>

#include <atomic>
#include <cstdio>
#include <fstream>
#include <thread>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/datetime.h"
#include "common/log.h"
#include "common/strings.h"
#include "common/version.h"
#include "core/cfapi/cloud_provider.h"
#include "core/cfapi/sync_root.h"
#include "storage/memory_provider.h"
#include "storage/s3_provider.h"
#include "storage/winhttp_transport.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

namespace {

using namespace bf;
using namespace bf::storage;

constexpr wchar_t kProviderName[] = L"Bucketfold";

void PrintUsage() {
    std::puts(
        "Usage:\n"
        "  bucketfold --version\n"
        "  bucketfold mount [--demo]                    show the bucket as a folder in Explorer\n"
        "  bucketfold unmount [--demo]                  remove the folder's registration\n"
        "  bucketfold ls [-r] [prefix]                  list one folder level (-r: recursive)\n"
        "  bucketfold head <key>                        show object metadata\n"
        "  bucketfold get <key> <file> [offset [len]]   download (a byte range of) an object\n"
        "\n"
        "--demo uses built-in sample files in memory instead of a real bucket.\n"
        "\n"
        "Connection (environment variables):\n"
        "  BF_ENDPOINT     e.g. http://localhost:9000 or https://s3.eu-central-003.backblazeb2.com\n"
        "  BF_REGION       e.g. us-east-1 (default), auto for Cloudflare R2\n"
        "  BF_BUCKET       bucket name\n"
        "  BF_ACCESS_KEY   access key ID\n"
        "  BF_SECRET_KEY   secret access key\n"
        "  BF_PATH_STYLE   1 = path-style (default), 0 = virtual-hosted\n"
        "  BF_TRASH_DAYS   days deleted files stay in the bucket's .bucketfold-trash/ (default 30, 0 = off)\n"
        "  BF_LOG          debug | info (default) | warn | error\n"
        "\n"
        "Log file and sync state: %LOCALAPPDATA%\\Bucketfold\\");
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

Result<std::unique_ptr<S3Provider>> ConnectS3() {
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

std::shared_ptr<MemoryStorageProvider> MakeDemoStorage() {
    auto s = std::make_shared<MemoryStorageProvider>();
    s->Add("README.txt",
           "Welcome to the Bucketfold demo!\r\n\r\n"
           "Everything in this folder lives in memory inside bucketfold.exe and is downloaded\r\n"
           "on demand, exactly like objects from a real S3 bucket.\r\n");
    s->Add("Documents/notes.md", "# Notes\r\n\r\n- Placeholders appear instantly\r\n- Data arrives on open\r\n");
    s->Add("Documents/Reports/2024/q1.csv", "month,revenue\r\nJan,100\r\nFeb,120\r\nMar,140\r\n");
    s->Add("Documents/Reports/2024/q2.csv", "month,revenue\r\nApr,150\r\nMay,170\r\nJun,190\r\n");
    s->Add("Photos/", "");  // a "folder marker" object, as created by S3 web consoles: not shown as a file
    s->Add("Photos/sunset.txt", "(imagine a sunset here)\r\n");
    s->Add("Unicode/Привіт, світ.txt", "UTF-8 keys work: Привіт, світ! 你好 🌍\r\n");
    s->Add("Unicode/bad:name.txt", "Not a valid Windows name, so it is skipped (see the log).");
    s->Add("Unicode/CON.txt", "Reserved device name, skipped as well.");
    // Deleted files go to a hidden trash folder in the bucket; this one is long expired and is
    // purged when the demo mounts.
    s->Add(".bucketfold-trash/2020-01-01T000000Z/very-old-deleted-file.txt", "deleted in 2020");
    s->Add(".bucketfold-trash/2099-01-01T000000Z/kept.txt", "a trash entry that is not expired");
    for (int i = 1; i <= 1500; ++i) {  // more than one ListObjectsV2 page (1000)
        char name[64];
        std::snprintf(name, sizeof name, "Many/file-%04d.txt", i);
        s->Add(name, "This is file number " + std::to_string(i) + "\r\n");
    }
    std::string big;
    big.reserve(32u << 20);
    for (int block = 0; big.size() < (32u << 20); ++block) {
        char line[64];
        const int n = std::snprintf(line, sizeof line, "Bucketfold demo data, line %08d\n", block);
        big.append(line, static_cast<size_t>(n));
    }
    big.resize(32u << 20);
    s->Add("Big/sample-32MB.txt", std::move(big));
    s->SetBytesPerSecond(8u << 20);  // 8 MB/s, so the progress bar is visible

    // The demo "bucket" lives in memory; after each change write its contents to a text file so
    // uploads, deletes and renames can be checked from outside.
    wchar_t temp[MAX_PATH];
    const std::wstring dumpPath = std::wstring(temp, GetTempPathW(MAX_PATH, temp)) + L"bucketfold-demo-store.txt";
    auto* raw = s.get();  // the store owns the callback; a shared_ptr here would be a cycle
    s->SetOnChange([raw, dumpPath] {
        std::ofstream out(dumpPath, std::ios::trunc);
        size_t many = 0;
        for (const auto& o : raw->Snapshot()) {
            if (o.key.starts_with("Many/")) {
                ++many;
                continue;
            }
            out << o.size << "\t" << o.etag.substr(0, 8) << "\t" << o.key << "\n";
        }
        out << "(+ " << many << " objects under Many/)\n";
    });
    std::printf("Demo store contents are written to %s after each change.\n", WideToUtf8(dumpPath).c_str());
    return s;
}

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR path = nullptr;
    std::wstring result;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &path))) result = path;
    CoTaskMemFree(path);
    return result;
}

std::wstring ProfileDirectory() {
    return KnownFolder(FOLDERID_Profile);
}

// %LOCALAPPDATA%\Bucketfold: logs and sync state (machine-local, not roamed).
std::wstring DataDirectory() {
    return KnownFolder(FOLDERID_LocalAppData) + L"\\Bucketfold";
}

std::wstring TempDirectory() {
    wchar_t temp[MAX_PATH];
    return std::wstring(temp, GetTempPathW(MAX_PATH, temp));
}

// Demo-only test controls, polled twice a second from %TEMP%\bucketfold-demo\:
//   offline   if this file exists, the demo "server" is unreachable
//   edit.txt  contains an object key: the "server" changes that object (as if edited elsewhere)
class DemoControl {
public:
    explicit DemoControl(std::shared_ptr<MemoryStorageProvider> store) : store_(std::move(store)) {
        dir_ = TempDirectory() + L"bucketfold-demo";
        CreateDirectoryW(dir_.c_str(), nullptr);
        DeleteFileW((dir_ + L"\\offline").c_str());
        thread_ = std::thread([this] { Run(); });
    }
    ~DemoControl() {
        stop_ = true;
        thread_.join();
    }
    const std::wstring& Directory() const { return dir_; }
    // A simulated outage ending is not a real network change, so nothing else would wake the queue.
    void OnBackOnline(std::function<void()> f) {
        std::lock_guard lock(mutex_);
        onOnline_ = std::move(f);
    }

private:
    void Run() {
        bool wasOffline = false;
        while (!stop_) {
            const bool offline = GetFileAttributesW((dir_ + L"\\offline").c_str()) != INVALID_FILE_ATTRIBUTES;
            if (offline != wasOffline) {
                store_->SetOffline(offline);
                LogWarn(offline ? "DEMO: server is now OFFLINE" : "DEMO: server is back ONLINE");
                wasOffline = offline;
                std::lock_guard lock(mutex_);
                if (!offline && onOnline_) onOnline_();
            }
            const std::wstring edit = dir_ + L"\\edit.txt";
            if (std::ifstream in(edit); in) {
                std::string key;
                std::getline(in, key);
                in.close();
                DeleteFileW(edit.c_str());
                key = std::string(TrimAscii(key));
                std::string content;
                store_->SetOffline(false);
                const bool found = store_->GetRange({key}, [&](std::string_view c) {
                    content += c;
                    return true;
                }).ok();
                store_->SetOffline(offline);
                if (found) {
                    store_->Add(key, content + "\r\n(changed on the server)\r\n");
                    LogWarn("DEMO: changed '" + key + "' on the server");
                } else {
                    LogWarn("DEMO: no object '" + key + "' to change");
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
    }

    std::shared_ptr<MemoryStorageProvider> store_;
    std::wstring dir_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::mutex mutex_;
    std::function<void()> onOnline_;
};

std::wstring ExePath() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (n < path.size()) {
            path.resize(n);
            return path;
        }
        path.resize(path.size() * 2);
    }
}

struct MountTarget {
    std::wstring account;  // "Demo" or the bucket name
    std::wstring path;
    std::wstring id;
    std::wstring displayName;
};

MountTarget Target(bool demo) {
    MountTarget t;
    t.account = demo ? L"Demo" : Utf8ToWide(Env(L"BF_BUCKET"));
    t.displayName = std::wstring(kProviderName) + L" - " + t.account;
    t.path = ProfileDirectory() + L"\\" + t.displayName;
    t.id = cfapi::MakeSyncRootId(kProviderName, t.account);
    return t;
}

HANDLE g_stopEvent = nullptr;

BOOL WINAPI OnConsoleCtrl(DWORD) {
    SetEvent(g_stopEvent);
    return TRUE;
}

int CmdMount(bool demo) {
    std::shared_ptr<IStorageProvider> storage;
    std::unique_ptr<DemoControl> demoControl;
    if (demo) {
        auto store = MakeDemoStorage();
        demoControl = std::make_unique<DemoControl>(store);
        std::printf("Demo controls: create %s\\offline to cut the network; write a key into edit.txt there to\n"
                    "change that object on the \"server\".\n",
                    WideToUtf8(demoControl->Directory()).c_str());
        storage = std::move(store);
    } else {
        auto s3 = ConnectS3();
        if (!s3) return Fail(s3.error());
        storage = std::shared_ptr<IStorageProvider>(std::move(*s3));
    }
    const MountTarget t = Target(demo);
    if (t.account.empty()) return Fail(Error{ErrorKind::InvalidArgument, "set BF_BUCKET"});

    if (!CreateDirectoryW(t.path.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        return Fail(Error{ErrorKind::Internal, "cannot create " + WideToUtf8(t.path) + ": " + Win32Message(GetLastError())});
    }

    auto registered = cfapi::IsSyncRootRegistered(t.id);
    if (!registered) return Fail(registered.error());
    if (!*registered) {
        cfapi::SyncRootInfo info{t.id, t.path, t.displayName, ExePath() + L",0", Utf8ToWide(kVersion)};
        if (auto st = cfapi::RegisterSyncRoot(info); !st) return Fail(st.error());
        LogInfo("registered sync root " + WideToUtf8(t.id));
    }

    cfapi::ProviderOptions options;
    try {
        options.trashRetentionDays = std::stoi(Env(L"BF_TRASH_DAYS", "30"));
    } catch (const std::exception&) {
        return Fail(Error{ErrorKind::InvalidArgument, "BF_TRASH_DAYS must be a number of days (0 = no trash)"});
    }
    options.stateDbPath = DataDirectory() + L"\\state\\" + t.account + L".db";
    if (demo) {
        // The demo bucket starts fresh every time, so its sync state must as well.
        for (const wchar_t* suffix : {L"", L"-wal", L"-shm"}) DeleteFileW((options.stateDbPath + suffix).c_str());
    }
    cfapi::CloudProvider provider(t.path, storage, options);
    if (auto st = provider.Connect(); !st) return Fail(st.error());
    if (demoControl) demoControl->OnBackOnline([&provider] { provider.RetryNow(); });

    std::printf("\nMounted: %s\nOpen it in Explorer (it is also in the navigation pane). Press Ctrl+C to stop.\n\n",
                WideToUtf8(t.path).c_str());

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SetConsoleCtrlHandler(OnConsoleCtrl, TRUE);
    WaitForSingleObject(g_stopEvent, INFINITE);

    std::puts("Stopping...");
    if (demoControl) demoControl->OnBackOnline({});
    const auto status = provider.GetStatus();
    provider.Disconnect();
    if (status.pendingOperations) {
        std::printf("%zu change(s) not yet synced; they will be sent the next time you mount.\n", status.pendingOperations);
    }
    std::puts("Disconnected. Files that were downloaded stay available; the rest need bucketfold running.");
    return 0;
}

int CmdUnmount(bool demo) {
    const MountTarget t = Target(demo);
    auto registered = cfapi::IsSyncRootRegistered(t.id);
    if (!registered) return Fail(registered.error());
    if (!*registered) {
        std::printf("Not registered: %s\n", WideToUtf8(t.displayName).c_str());
        return 0;
    }
    if (auto st = cfapi::UnregisterSyncRoot(t.id); !st) return Fail(st.error());
    std::printf("Unregistered %s.\nThe folder %s was left in place; delete it manually if you no longer need it.\n",
                WideToUtf8(t.displayName).c_str(), WideToUtf8(t.path).c_str());
    return 0;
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
    const uint64_t total = length.value_or(0);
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
    // WinRT (sync root registration) needs COM; MTA so blocking .get() calls are allowed.
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    SetLogLevel(ParseLogLevel(Env(L"BF_LOG", "info")));
    SetLogFile(DataDirectory() + L"\\logs\\bucketfold.log");

    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.push_back(WideToUtf8(argv[i]));

    if (args.empty()) {
        std::printf("Bucketfold %.*s\n\n", static_cast<int>(kVersion.size()), kVersion.data());
        PrintUsage();
        return 0;
    }
    const std::string& cmd = args[0];
    if (cmd == "--version") {
        std::printf("Bucketfold %.*s\n", static_cast<int>(kVersion.size()), kVersion.data());
        return 0;
    }
    const bool demo = args.size() == 2 && args[1] == "--demo";
    if (cmd == "mount" && (args.size() == 1 || demo)) return CmdMount(demo);
    if (cmd == "unmount" && (args.size() == 1 || demo)) return CmdUnmount(demo);

    if (cmd != "ls" && cmd != "head" && cmd != "get") {
        PrintUsage();
        return 2;
    }
    auto s3 = ConnectS3();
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
