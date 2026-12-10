#include "platform/mapped_file.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace hoverdict {
namespace platform {

struct MappedFile::Impl {
    int fd = -1;
};

MappedFile::MappedFile() : impl_(std::make_unique<Impl>()) {}
MappedFile::~MappedFile() { close(); }

void MappedFile::close() {
    if (data_) {
        munmap(const_cast<uint8_t*>(data_), static_cast<size_t>(size_));
        data_ = nullptr;
    }
    if (impl_ && impl_->fd >= 0) {
        ::close(impl_->fd);
        impl_->fd = -1;
    }
    size_ = 0;
}

bool MappedFile::open(const std::string& pathUtf8) {
    close();
    if (pathUtf8.empty()) return false;

    int fd = ::open(pathUtf8.c_str(), O_RDONLY);
    if (fd < 0) return false;

    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        ::close(fd);
        return false;
    }

    void* view = mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
    if (view == MAP_FAILED) {
        ::close(fd);
        return false;
    }
    madvise(view, static_cast<size_t>(st.st_size), MADV_RANDOM);

    impl_->fd = fd;
    data_ = static_cast<const uint8_t*>(view);
    size_ = static_cast<uint64_t>(st.st_size);
    return true;
}

} // namespace platform
} // namespace hoverdict
