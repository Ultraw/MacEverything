#pragma once
#include <algorithm>
#include <cstdio>
#include <array>
#include <cerrno>
#include <sys/stat.h>
#include <fcntl.h>
#include <cstring>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>
#include <sys/mman.h>
#include <unistd.h>

// Mutable derived storage, never the durable v6 file. Each copy owns a separate
// unlinked inode, so mutations cannot alter snapshots. Large arrays use the OS
// file cache; small arrays stay on the heap to avoid one mapping per tiny list.
// Call flush() at bulk-build boundaries. WAL/v6 remain the durability layer.
template<class T> class DiskVector {
    static_assert(std::is_trivially_copyable_v<T>);
public:
    using value_type = T;
    using iterator = T*;
    using const_iterator = const T*;
    static constexpr size_t kHeapLimit = 64 * 1024;
    DiskVector() = default;
    explicit DiskVector(size_t n) { resize(n); }
    DiskVector(const DiskVector& other) { assign(other.begin(), other.end()); flush(); }
    DiskVector& operator=(const DiskVector& other) {
        if (this != &other) { DiskVector copy(other); swap(copy); } return *this;
    }
    DiskVector(DiskVector&& other) noexcept { swap(other); }
    DiskVector& operator=(DiskVector&& other) noexcept {
        if (this != &other) { DiskVector moved(std::move(other)); swap(moved); } return *this;
    }
    DiskVector(std::vector<T>&& other) {
        if (other.capacity() * sizeof(T) <= kHeapLimit) heap_ = std::move(other);
        else { assign(other.begin(), other.end()); std::vector<T>().swap(other); flush(); }
    }
    ~DiskVector() { releaseMapping(); }
    size_t size() const { return mapped_ ? size_ : heap_.size(); }
    size_t capacity() const { return mapped_ ? capacity_ : heap_.capacity(); }
    size_t heapBytes() const { return heap_.capacity() * sizeof(T); }
    size_t mappedBytes() const { return mapped_ ? capacity_ * sizeof(T) : 0; }
    bool empty() const { return size() == 0; }
    T* data() { return mapped_ ? mapped_ : heap_.data(); }
    const T* data() const { return mapped_ ? mapped_ : heap_.data(); }
    iterator begin() { return data(); }
    iterator end() { return empty() ? data() : data() + size(); }
    const_iterator begin() const { return data(); }
    const_iterator end() const { return empty() ? data() : data() + size(); }
    T& operator[](size_t i) { return data()[i]; }
    const T& operator[](size_t i) const { return data()[i]; }
    T& back() { return (*this)[size()-1]; }
    const T& back() const { return (*this)[size()-1]; }
    void reserve(size_t n) {
        if (n <= capacity()) return;
        if (n > std::numeric_limits<size_t>::max() / sizeof(T) ||
            n > static_cast<size_t>(std::numeric_limits<off_t>::max()) / sizeof(T))
            throw std::length_error("DiskVector capacity overflow");
        if (!mapped_ && n * sizeof(T) <= kHeapLimit) { heap_.reserve(n); return; }
        int fd = fd_;
        if (fd < 0) fd = temporaryFd();
        if (fd < 0) { fallbackReserve(n); return; }
        if (!allocateFile(fd, n * sizeof(T))) {
            if (fd != fd_) close(fd);
            fallbackReserve(n); return;
        }
        void* region = mmap(nullptr, n * sizeof(T), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (region == MAP_FAILED) {
            if (fd != fd_) close(fd);
            fallbackReserve(n); return;
        }
        if (!mapped_) {
            size_ = heap_.size();
            if (size_) std::memcpy(region, heap_.data(), size_ * sizeof(T));
            std::vector<T>().swap(heap_);
        } else munmap(mapped_, capacity_ * sizeof(T));
        mapped_ = static_cast<T*>(region); capacity_ = n; fd_ = fd;
    }
    void resize(size_t n) {
        const size_t old = size();
        reserve(n > capacity() && capacity() <= std::numeric_limits<size_t>::max()/2 ? std::max(n, capacity()+capacity()/2) : n);
        if (!mapped_) heap_.resize(n);
        else { if (n > old) std::fill(mapped_ + old, mapped_ + n, T{}); size_ = n; }
    }
    void push_back(const T& item) {
        T copy = item; const size_t n = size();
        if (n == capacity()) reserve(n + std::max<size_t>(n / 2, 8));
        if (mapped_) { mapped_[size_++] = copy; } else heap_.push_back(copy);
    }
    template<class It> void assign(It first, It last) {
        if (first == last) { clear(); return; }
        DiskVector replacement;
        const auto n = std::distance(first, last);
        if (n > 0) { replacement.resize(static_cast<size_t>(n)); std::copy(first, last, replacement.begin()); }
        swap(replacement);
    }
    template<class It> void insert(const_iterator where, It first, It last) {
        const size_t pos = empty() ? 0 : static_cast<size_t>(where - begin());
        const size_t n = static_cast<size_t>(std::distance(first, last));
        if (!n) return;
        // As with std::vector range insertion, source must not alias this array.
        const size_t old = size(); resize(old + n);
        std::move_backward(begin() + pos, begin() + old, end());
        std::copy(first, last, begin() + pos);
    }
    void clear() { DiskVector empty; swap(empty); }
    bool flush() const { return !mapped_ || msync(mapped_, capacity_ * sizeof(T), MS_SYNC) == 0; }
    bool flushRange(size_t offset, size_t count) const {
        if(!mapped_ || !count)return true;
        if(offset>size() || count>size()-offset)return false;
        const size_t page=static_cast<size_t>(sysconf(_SC_PAGESIZE));
        const size_t first=(offset*sizeof(T)/page)*page;
        return msync(reinterpret_cast<char*>(mapped_)+first,(offset+count)*sizeof(T)-first,MS_SYNC)==0;
    }
    void swap(DiskVector& other) noexcept {
        heap_.swap(other.heap_); std::swap(mapped_, other.mapped_);
        std::swap(fd_, other.fd_); std::swap(size_, other.size_); std::swap(capacity_, other.capacity_);
    }
    bool operator==(const DiskVector& other) const {
        return size() == other.size() && std::equal(begin(), end(), other.begin());
    }
private:
    static bool allocateFile(int fd, size_t bytes) {
        // Materialize disk space before exposing writable pages: sparse
        // ftruncate alone could SIGBUS on the first write when disk is full.
        struct stat info{};
        if (fstat(fd, &info) != 0 || info.st_size < 0) return false;
        static constexpr std::array<char, 65536> zeros{};
        size_t offset = static_cast<size_t>(info.st_size);
        while (offset < bytes) {
            const size_t n = std::min(bytes - offset, zeros.size());
            ssize_t done = pwrite(fd, zeros.data(), n, static_cast<off_t>(offset));
            if (done < 0 && errno == EINTR) continue;
            if (done <= 0) return false;
            offset += static_cast<size_t>(done);
        }
        return true;
    }
    static int temporaryFd() {
        std::error_code ec;
        auto root = std::filesystem::temp_directory_path(ec);
        if (ec) return -1;
        auto path = (root / "me-array-XXXXXX").string();
        int fd = mkstemp(path.data());
        if (fd >= 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) { close(fd); unlink(path.c_str()); return -1; }
        if (fd >= 0 && unlink(path.c_str()) != 0) { close(fd); return -1; }
        return fd;
    }
    void releaseMapping() {
        if (mapped_) munmap(mapped_, capacity_ * sizeof(T));
        if (fd_ >= 0) close(fd_);
        mapped_ = nullptr; fd_ = -1; size_ = capacity_ = 0;
    }
    void fallbackReserve(size_t n) {
        if (mapped_) {
            std::vector<T> copy; copy.reserve(n); copy.assign(begin(), end());
            releaseMapping(); heap_.swap(copy);
        } else heap_.reserve(n);
    }
    std::vector<T> heap_;
    T* mapped_ = nullptr;
    int fd_ = -1;
    size_t size_ = 0, capacity_ = 0;
};
