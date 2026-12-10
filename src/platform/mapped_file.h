#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace hoverdict {
namespace platform {

// Read-only memory-mapped file abstraction (Win32 CreateFileMapping / POSIX mmap).
class MappedFile {
public:
    MappedFile();
    ~MappedFile();

    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    bool open(const std::string& pathUtf8);
    void close();

    bool isOpen() const { return data_ != nullptr; }
    const uint8_t* data() const { return data_; }
    uint64_t size() const { return size_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    const uint8_t* data_ = nullptr;
    uint64_t size_ = 0;
};

} // namespace platform
} // namespace hoverdict
