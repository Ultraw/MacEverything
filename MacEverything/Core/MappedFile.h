#pragma once
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <sys/mman.h>
#include <sys/stat.h>

/// Immutable file generation shared by readers. Writers must replace the file
/// using rename, never truncate its inode while a mapping exists.
class MappedFile {
public:
    static std::shared_ptr<const MappedFile> fromFd(int fd) {
        struct stat st{};
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
            static_cast<uint64_t>(st.st_size) > std::numeric_limits<size_t>::max()) return {};
        const size_t size = static_cast<size_t>(st.st_size);
        // Allocate the owner first so an allocation failure cannot leak an mmap.
        auto owner = std::shared_ptr<MappedFile>(new MappedFile(size));
        owner->data_ = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (owner->data_ == MAP_FAILED) return {};
        return owner;
    }
    ~MappedFile() { if (data_ != MAP_FAILED) munmap(data_, size_); }
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
    const char* data() const { return static_cast<const char*>(data_); }
    size_t size() const { return size_; }
private:
    explicit MappedFile(size_t size) : size_(size) {}
    void* data_ = MAP_FAILED;
    size_t size_;
};
