#include <windows.h>

#include "storage/demo_store.h"

#include <cstdio>
#include <fstream>

#include "common/log.h"
#include "common/strings.h"

namespace bf::storage {

std::shared_ptr<MemoryStorageProvider> MakeDemoStorage(bool writeDump) {
    auto s = std::make_shared<MemoryStorageProvider>();
    s->Add("README.txt",
           "Welcome to the Bucketfold demo!\r\n\r\n"
           "Everything in this folder lives in memory inside Bucketfold and is downloaded\r\n"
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
        LogInfo("demo store contents are written to " + WideToUtf8(dumpPath) + " after each change");
    }
    return s;
}

}  // namespace bf::storage
