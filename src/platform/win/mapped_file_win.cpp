#include "platform/mapped_file.h"
#include "common/utf8.h"

#include <windows.h>

namespace hoverdict {
namespace platform {

struct MappedFile::Impl {
    HANDLE file = INVALID_HANDLE_VALUE;
    HANDLE mapping = nullptr;
};

MappedFile::MappedFile() : impl_(std::make_unique<Impl>()) {}
MappedFile::~MappedFile() { close(); }

void MappedFile::close() {
    if (data_) {
        UnmapViewOfFile(data_);
        data_ = nullptr;
    }
    if (impl_) {
        if (impl_->mapping) {
            CloseHandle(impl_->mapping);
            impl_->mapping = nullptr;
        }
        if (impl_->file != INVALID_HANDLE_VALUE) {
            CloseHandle(impl_->file);
            impl_->file = INVALID_HANDLE_VALUE;
        }
    }
    size_ = 0;
}

bool MappedFile::open(const std::string& pathUtf8) {
    close();
    if (pathUtf8.empty()) return false;
    std::wstring pathW = utf8ToWide(pathUtf8);
    impl_->file = CreateFileW(pathW.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (impl_->file == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(impl_->file, &sz) || sz.QuadPart <= 0) {
        close();
        return false;
    }
    size_ = static_cast<uint64_t>(sz.QuadPart);

    impl_->mapping = CreateFileMappingW(impl_->file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!impl_->mapping) {
        close();
        return false;
    }
    data_ = static_cast<const uint8_t*>(MapViewOfFile(impl_->mapping, FILE_MAP_READ, 0, 0, 0));
    if (!data_) {
        close();
        return false;
    }
    return true;
}

} // namespace platform
} // namespace hoverdict
