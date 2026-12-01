// Bucketfold entry point: command-line interface.
//
// Profiles (one bucket each) live in %APPDATA%\Bucketfold\config.json; their access keys only in
// Windows Credential Manager. `bucketfold run` serves all profiles until Ctrl+C (stage 6 adds a
// tray app that does the same in the background).

#include <windows.h>

#include <objbase.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common/datetime.h"
#include "common/log.h"
#include "common/strings.h"
#include "common/version.h"
#include "config/config.h"
#include "config/credentials.h"
#include "core/cfapi/cloud_provider.h"
#include "core/cfapi/sync_root.h"
#include "core/mount_manager.h"
#include "storage/memory_provider.h"
#include "storage/s3_provider.h"
#include "storage/winhttp_transport.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

namespace {

using namespace bf;
using namespace bf::storage;

void PrintUsage() {
    std::puts(
        "Usage:\n"
        "  bucketfold profile add <name> --endpoint <url> --bucket <bucket> [options]\n"
        "        --region <r>       default us-east-1 (Cloudflare R2: auto)\n"
        "        --path-style 0|1   default 1 (path-style); 0 = virtual-hosted\n"
        "        --trash-days <n>   keep deleted files in the bucket trash (default 30, 0 = off)\n"
        "        --folder <path>    default %USERPROFILE%\\Bucketfold - <name>\n"
        "        --no-check         save without testing the connection\n"
        "      Keys are asked for interactively and stored in Windows Credential Manager.\n"
        "      --endpoint demo:// creates a profile backed by built-in sample files.\n"
        "  bucketfold profile list\n"
        "  bucketfold profile keys <name>             replace the stored access keys\n"
        "  bucketfold profile remove <name>           unregister the folder and delete its keys\n"
        "  bucketfold run                             show all profiles in Explorer until Ctrl+C\n"
        "\n"
        "  bucketfold ls [--profile <name>] [-r] [prefix]\n"
        "  bucketfold head [--profile <name>] <key>\n"
        "  bucketfold get [--profile <name>] <key> <file> [offset [len]]\n"
        "\n"
        "  bucketfold mount --demo | unmount --demo   standalone demo with test controls\n"
        "  bucketfold --version\n"
        "\n"
        "Environment: BF_LOG = debug | info | warn | error\n"
        "Config: %APPDATA%\\Bucketfold\\config.json   Log and sync state: %LOCALAPPDATA%\\Bucketfold\\");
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

std::wstring TempDirectory() {
    wchar_t temp[MAX_PATH];
    return std::wstring(temp, GetTempPathW(MAX_PATH, temp));
}

// ---------------------------------------------------------------------------------------------
// Arguments: positional values plus "--name value" options and "--flag" switches.

struct Args {
    std::vector<std::string> positional;
    std::map<std::string, std::string> options;

    static Args Parse(const std::vector<std::string>& argv, size_t from, const std::vector<std::string>& switches) {
        Args a;
        for (size_t i = from; i < argv.size(); ++i) {
            const std::string& s = argv[i];
            if (s.starts_with("--")) {
                const std::string name = s.substr(2);
                const bool isSwitch = std::find(switches.begin(), switches.end(), name) != switches.end();
                if (isSwitch || i + 1 >= argv.size()) {
                    a.options[name] = "1";
                } else {
                    a.options[name] = argv[++i];
                }
            } else {
                a.positional.push_back(s);
            }
        }
        return a;
    }
    std::string Get(const std::string& name, std::string fallback = {}) const {
        auto it = options.find(name);
        return it == options.end() ? fallback : it->second;
    }
    bool Has(const std::string& name) const { return options.contains(name); }
};

// Reads a line from the console; with hidden = true the typed characters are not echoed.
// Works with redirected input too (for scripts: `type keys.txt | bucketfold profile keys x`).
std::string ReadLine(const char* prompt, bool hidden) {
    std::fputs(prompt, stderr);
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (!GetConsoleMode(in, &mode)) {
        std::string line;
        std::getline(std::cin, line);
        return std::string(TrimAscii(StripUtf8Bom(line)));
    }
    if (hidden) SetConsoleMode(in, mode & ~ENABLE_ECHO_INPUT);
    std::wstring buffer(1024, L'\0');
    DWORD read = 0;
    ReadConsoleW(in, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr);
    if (hidden) {
        SetConsoleMode(in, mode);
        std::fputs("\n", stderr);
    }
    buffer.resize(read);
    std::string line = std::string(TrimAscii(WideToUtf8(buffer)));
    SecureZeroMemory(buffer.data(), buffer.size() * sizeof(wchar_t));
    return line;
}

// ---------------------------------------------------------------------------------------------
// Demo storage

std::shared_ptr<MemoryStorageProvider> MakeDemoStorage(bool writeDump) {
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

    if (writeDump) {
        // The demo "bucket" lives in memory; after each change write its contents to a text file
        // so uploads, deletes and renames can be checked from outside.
        const std::wstring dumpPath = TempDirectory() + L"bucketfold-demo-store.txt";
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
    }
    return s;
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

// ---------------------------------------------------------------------------------------------
// Storage for a profile

std::shared_ptr<WinHttpTransport> SharedTransport() {
    // One WinHTTP session for every profile: connections are pooled per host inside it.
    static std::shared_ptr<WinHttpTransport> transport = [] {
        WinHttpOptions options;
        options.userAgent = L"Bucketfold/" + Utf8ToWide(kVersion);
        auto t = WinHttpTransport::Create(options);
        return t ? std::move(*t) : nullptr;
    }();
    return transport;
}

Result<std::shared_ptr<IStorageProvider>> CreateStorage(const config::Profile& p, const config::S3Keys& keys) {
    if (p.IsDemo()) return std::shared_ptr<IStorageProvider>(MakeDemoStorage(false));
    auto transport = SharedTransport();
    if (!transport) return Error{ErrorKind::Network, "WinHTTP is not available"};
    S3Config c{p.endpoint, p.region, p.bucket, p.pathStyle};
    auto s3 = S3Provider::Create(std::move(c), {keys.accessKeyId, keys.secretAccessKey, {}}, transport);
    if (!s3) return std::move(s3).error();
    return std::shared_ptr<IStorageProvider>(std::move(*s3));
}

Result<config::AppConfig> LoadConfig() {
    return config::LoadConfig(config::DefaultConfigPath());
}

// The profile named by --profile, or the only one there is.
Result<config::Profile> PickProfile(const config::AppConfig& cfg, const Args& args) {
    const std::string wanted = args.Get("profile");
    if (!wanted.empty()) {
        if (const auto* p = cfg.Find(wanted)) return *p;
        return Error{ErrorKind::NotFound, "no profile '" + wanted + "' (see: bucketfold profile list)"};
    }
    if (cfg.profiles.size() == 1) return cfg.profiles.front();
    return Error{ErrorKind::InvalidArgument,
                 cfg.profiles.empty() ? "no profiles yet (see: bucketfold profile add)" : "several profiles: pass --profile <name>"};
}

Result<std::shared_ptr<IStorageProvider>> StorageFor(const config::Profile& p) {
    config::S3Keys keys;
    if (!p.IsDemo()) {
        auto loaded = config::LoadKeys(p.id);
        if (!loaded) return std::move(loaded).error();
        keys = std::move(*loaded);
    }
    return CreateStorage(p, keys);
}

// Asks for keys and checks them against the bucket.
Result<config::S3Keys> AskKeys(const config::Profile& p, bool check) {
    config::S3Keys keys;
    keys.accessKeyId = ReadLine("Access key ID: ", false);
    keys.secretAccessKey = ReadLine("Secret access key (not shown): ", true);
    if (keys.accessKeyId.empty() || keys.secretAccessKey.empty()) {
        return Error{ErrorKind::InvalidArgument, "access key ID and secret key are required"};
    }
    if (check) {
        std::fputs("Checking the connection... ", stderr);
        auto storage = CreateStorage(p, keys);
        if (!storage) return std::move(storage).error();
        auto page = (*storage)->List({"", "/", {}, 1});
        if (!page) {
            std::fputs("failed\n", stderr);
            return std::move(page).error();
        }
        std::fputs("OK\n", stderr);
    }
    return keys;
}

// ---------------------------------------------------------------------------------------------
// Commands

int CmdProfileAdd(const Args& args) {
    if (args.positional.size() != 1) {
        PrintUsage();
        return 2;
    }
    auto cfg = LoadConfig();
    if (!cfg) return Fail(cfg.error());

    config::Profile p;
    p.name = args.positional[0];
    p.endpoint = args.Get("endpoint");
    p.bucket = args.Get("bucket", p.IsDemo() ? "demo" : "");
    p.region = args.Get("region", "us-east-1");
    p.pathStyle = args.Get("path-style", "1") != "0";
    p.localPath = args.Get("folder");
    try {
        p.trashRetentionDays = std::stoi(args.Get("trash-days", "30"));
    } catch (const std::exception&) {
        return Fail(Error{ErrorKind::InvalidArgument, "--trash-days must be a number"});
    }
    std::vector<std::string> ids;
    std::vector<std::wstring> paths;
    for (const auto& other : cfg->profiles) {
        ids.push_back(other.id);
        paths.push_back(MountManager::LocalPathFor(other));
    }
    p.id = config::MakeProfileId(p.name, ids);
    if (auto st = config::ValidateNewProfile(*cfg, p, MountManager::LocalPathFor(p), paths); !st) return Fail(st.error());

    if (!p.IsDemo()) {
        auto keys = AskKeys(p, !args.Has("no-check"));
        if (!keys) return Fail(keys.error());
        if (auto st = config::SaveKeys(p.id, *keys); !st) return Fail(st.error());
    }
    cfg->profiles.push_back(p);
    if (auto st = config::SaveConfig(config::DefaultConfigPath(), *cfg); !st) {
        config::DeleteKeys(p.id).ok();
        return Fail(st.error());
    }
    std::printf("Added profile '%s' (id %s). Folder: %s\nKeys are in Credential Manager as %s.\n"
                "Start it with: bucketfold run\n",
                p.name.c_str(), p.id.c_str(), WideToUtf8(MountManager::LocalPathFor(p)).c_str(),
                p.IsDemo() ? "(none needed for demo://)" : WideToUtf8(config::CredentialTarget(p.id)).c_str());
    return 0;
}

int CmdProfileList() {
    auto cfg = LoadConfig();
    if (!cfg) return Fail(cfg.error());
    if (cfg->profiles.empty()) {
        std::puts("No profiles. Add one with: bucketfold profile add <name> --endpoint <url> --bucket <bucket>");
        return 0;
    }
    for (const auto& p : cfg->profiles) {
        const bool hasKeys = p.IsDemo() || config::LoadKeys(p.id).ok();
        std::printf("%s%s  (id %s)\n  endpoint %s  bucket %s  region %s  %s\n  folder   %s\n  keys     %s   trash %d day(s)\n\n",
                    p.name.c_str(), p.enabled ? "" : "  [disabled]", p.id.c_str(), p.endpoint.c_str(), p.bucket.c_str(),
                    p.region.c_str(), p.pathStyle ? "path-style" : "virtual-hosted",
                    WideToUtf8(MountManager::LocalPathFor(p)).c_str(),
                    p.IsDemo() ? "not needed" : (hasKeys ? "stored in Credential Manager" : "MISSING"),
                    p.trashRetentionDays);
    }
    return 0;
}

int CmdProfileKeys(const Args& args) {
    if (args.positional.size() != 1) {
        PrintUsage();
        return 2;
    }
    auto cfg = LoadConfig();
    if (!cfg) return Fail(cfg.error());
    const auto* p = cfg->Find(args.positional[0]);
    if (!p) return Fail(Error{ErrorKind::NotFound, "no profile '" + args.positional[0] + "'"});
    if (p->IsDemo()) return Fail(Error{ErrorKind::InvalidArgument, "demo profiles have no keys"});
    auto keys = AskKeys(*p, !args.Has("no-check"));
    if (!keys) return Fail(keys.error());
    if (auto st = config::SaveKeys(p->id, *keys); !st) return Fail(st.error());
    std::printf("Keys for '%s' updated.\n", p->name.c_str());
    return 0;
}

int CmdProfileRemove(const Args& args) {
    if (args.positional.size() != 1) {
        PrintUsage();
        return 2;
    }
    auto cfg = LoadConfig();
    if (!cfg) return Fail(cfg.error());
    const auto* found = cfg->Find(args.positional[0]);
    if (!found) return Fail(Error{ErrorKind::NotFound, "no profile '" + args.positional[0] + "'"});
    const config::Profile p = *found;
    if (auto st = MountManager::Forget(p); !st) return Fail(st.error());
    if (auto st = config::DeleteKeys(p.id); !st) return Fail(st.error());
    std::erase_if(cfg->profiles, [&](const config::Profile& x) { return x.id == p.id; });
    if (auto st = config::SaveConfig(config::DefaultConfigPath(), *cfg); !st) return Fail(st.error());
    std::printf("Removed profile '%s': folder unregistered, keys deleted.\n"
                "The folder %s was left in place (cloud-only files in it no longer open); delete it if not needed.\n"
                "Nothing was deleted from the bucket.\n",
                p.name.c_str(), WideToUtf8(MountManager::LocalPathFor(p)).c_str());
    return 0;
}

HANDLE g_stopEvent = nullptr;

BOOL WINAPI OnConsoleCtrl(DWORD) {
    SetEvent(g_stopEvent);
    return TRUE;
}

void WaitForCtrlC() {
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SetConsoleCtrlHandler(OnConsoleCtrl, TRUE);
    WaitForSingleObject(g_stopEvent, INFINITE);
}

int CmdRun() {
    auto cfg = LoadConfig();
    if (!cfg) return Fail(cfg.error());
    if (cfg->profiles.empty()) return Fail(Error{ErrorKind::InvalidArgument, "no profiles yet (see: bucketfold profile add)"});

    MountManager manager(CreateStorage);
    manager.MountAll(*cfg);
    size_t mounted = 0;
    for (const auto& s : manager.States()) {
        if (s.mounted) {
            ++mounted;
            std::printf("  [ok]     %-24s %s\n", s.profile.name.c_str(), WideToUtf8(s.localPath).c_str());
        } else {
            std::printf("  [failed] %-24s %s\n", s.profile.name.c_str(), s.error.c_str());
        }
    }
    if (mounted == 0) return 1;
    std::printf("\n%zu profile(s) running. Press Ctrl+C to stop.\n\n", mounted);
    WaitForCtrlC();

    std::puts("Stopping...");
    size_t pending = 0;
    for (const auto& s : manager.States()) pending += s.status.pendingOperations;
    manager.UnmountAll();
    if (pending) std::printf("%zu change(s) not yet synced; they will be sent the next time you run.\n", pending);
    return 0;
}

// Standalone demo (no config needed), with the offline/edit test controls.
config::Profile DemoProfile() {
    config::Profile p;
    p.id = "demo";
    p.name = "Demo";
    p.endpoint = "demo://";
    return p;
}

int CmdMountDemo() {
    auto store = MakeDemoStorage(true);
    DemoControl control(store);
    std::printf("Demo controls: create %s\\offline to cut the network; write a key into edit.txt there to\n"
                "change that object on the \"server\".\n",
                WideToUtf8(control.Directory()).c_str());

    const config::Profile p = DemoProfile();
    // The demo bucket starts fresh every time, so its sync state must as well.
    for (const wchar_t* suffix : {L"", L"-wal", L"-shm"}) DeleteFileW((MountManager::StateDbPathFor(p) + suffix).c_str());
    MountManager manager([store](const config::Profile&, const config::S3Keys&) -> Result<std::shared_ptr<IStorageProvider>> {
        return std::shared_ptr<IStorageProvider>(store);
    });
    if (auto st = manager.Mount(p); !st) return Fail(st.error());
    control.OnBackOnline([&manager] { manager.RetryNow(); });
    std::printf("\nMounted: %s\nOpen it in Explorer (it is also in the navigation pane). Press Ctrl+C to stop.\n\n",
                WideToUtf8(MountManager::LocalPathFor(p)).c_str());
    WaitForCtrlC();
    std::puts("Stopping...");
    control.OnBackOnline({});
    manager.UnmountAll();
    return 0;
}

int CmdUnmountDemo() {
    const config::Profile p = DemoProfile();
    if (auto st = MountManager::Forget(p); !st) return Fail(st.error());
    std::printf("Unregistered %s.\nThe folder %s was left in place; delete it manually if you no longer need it.\n",
                WideToUtf8(MountManager::DisplayNameFor(p)).c_str(), WideToUtf8(MountManager::LocalPathFor(p)).c_str());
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
    auto result = s3.GetRange(request, [&](std::string_view chunk) {
        out.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        return static_cast<bool>(out);
    });
    if (!result) return Fail(result.error());
    std::printf("Downloaded %llu bytes (object size %llu, ETag %s)\n",
                static_cast<unsigned long long>(result->bytesReceived),
                static_cast<unsigned long long>(result->objectSize), result->etag.c_str());
    return 0;
}

int CmdObject(const std::string& cmd, const Args& args) {
    auto cfg = LoadConfig();
    if (!cfg) return Fail(cfg.error());
    auto profile = PickProfile(*cfg, args);
    if (!profile) return Fail(profile.error());
    auto storage = StorageFor(*profile);
    if (!storage) return Fail(storage.error());
    const auto& pos = args.positional;

    if (cmd == "ls") {
        const bool recursive = !pos.empty() && pos[0] == "-r";
        const size_t prefixIndex = recursive ? 1 : 0;
        return CmdList(**storage, pos.size() > prefixIndex ? pos[prefixIndex] : std::string{}, recursive);
    }
    if (cmd == "head" && pos.size() == 1) return CmdHead(**storage, pos[0]);
    if (cmd == "get" && pos.size() >= 2 && pos.size() <= 4) {
        uint64_t offset = 0;
        std::optional<uint64_t> length;
        try {
            if (pos.size() >= 3) offset = std::stoull(pos[2]);
            if (pos.size() == 4) length = std::stoull(pos[3]);
        } catch (const std::exception&) {
            std::fputs("error: offset and length must be numbers\n", stderr);
            return 2;
        }
        return CmdGet(**storage, pos[0], Utf8ToWide(pos[1]), offset, length);
    }
    PrintUsage();
    return 2;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);  // keys and names are UTF-8
    // WinRT (sync root registration) needs COM; MTA so blocking .get() calls are allowed.
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    SetLogLevel(ParseLogLevel(Env(L"BF_LOG", "info")));
    SetLogFile(MountManager::DataDirectory() + L"\\logs\\bucketfold.log");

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
    if (cmd == "run") return CmdRun();
    if (cmd == "mount" && args.size() == 2 && args[1] == "--demo") return CmdMountDemo();
    if (cmd == "unmount" && args.size() == 2 && args[1] == "--demo") return CmdUnmountDemo();
    if (cmd == "profile" && args.size() >= 2) {
        const Args a = Args::Parse(args, 2, {"no-check"});
        if (args[1] == "add") return CmdProfileAdd(a);
        if (args[1] == "list") return CmdProfileList();
        if (args[1] == "keys") return CmdProfileKeys(a);
        if (args[1] == "remove") return CmdProfileRemove(a);
    }
    if (cmd == "ls" || cmd == "head" || cmd == "get") return CmdObject(cmd, Args::Parse(args, 1, {}));
    PrintUsage();
    return 2;
}
