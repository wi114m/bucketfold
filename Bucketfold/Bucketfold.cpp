// Bucketfold entry point. For now it only reports its version (stage 0 skeleton).

#include <windows.h>

#include <cstdio>
#include <string_view>

#include "common/version.h"

int wmain(int argc, wchar_t** argv) {
    std::printf("Bucketfold %.*s\n", static_cast<int>(bf::kVersion.size()), bf::kVersion.data());

    if (argc > 1 && std::wstring_view(argv[1]) == L"--version") {
        return 0;
    }

    std::puts("Skeleton build: nothing else to do yet.");
    return 0;
}
