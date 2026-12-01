#include <windows.h>

#include "storage/upload_source.h"

#include <algorithm>
#include <cstring>

#include "common/strings.h"

namespace bf::storage {

Result<size_t> StringUploadSource::ReadAt(uint64_t offset, std::span<char> buffer) {
    if (offset >= data_.size()) return size_t{0};
    const size_t n = std::min(buffer.size(), data_.size() - static_cast<size_t>(offset));
    std::memcpy(buffer.data(), data_.data() + offset, n);
    return n;
}

Result<size_t> FileUploadSource::ReadAt(uint64_t offset, std::span<char> buffer) {
    if (offset >= size_) return size_t{0};
    // The file position of a synchronous handle is ignored when OVERLAPPED carries the offset.
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(offset);
    ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
    const DWORD want = static_cast<DWORD>(std::min<uint64_t>({buffer.size(), size_ - offset, 1u << 30}));
    DWORD read = 0;
    if (!ReadFile(static_cast<HANDLE>(handle_), buffer.data(), want, &read, &ov)) {
        const DWORD err = GetLastError();
        if (err == ERROR_HANDLE_EOF) return size_t{0};
        Error e{ErrorKind::Internal, "ReadFile failed: " + Win32Message(err)};
        e.win32 = err;
        return e;
    }
    return static_cast<size_t>(read);
}

}  // namespace bf::storage
