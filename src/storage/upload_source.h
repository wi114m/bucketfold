#pragma once

#include <string>

#include "storage/storage_provider.h"

namespace bf::storage {

// Upload from memory (folder markers, tests).
class StringUploadSource final : public IUploadSource {
public:
    explicit StringUploadSource(std::string data) : data_(std::move(data)) {}
    uint64_t Size() const override { return data_.size(); }
    Result<size_t> ReadAt(uint64_t offset, std::span<char> buffer) override;

private:
    std::string data_;
};

// Upload from an open file handle (positional reads; the handle is not owned).
class FileUploadSource final : public IUploadSource {
public:
    FileUploadSource(void* fileHandle, uint64_t size) : handle_(fileHandle), size_(size) {}
    uint64_t Size() const override { return size_; }
    Result<size_t> ReadAt(uint64_t offset, std::span<char> buffer) override;

private:
    void* handle_;  // HANDLE
    uint64_t size_;
};

}  // namespace bf::storage
