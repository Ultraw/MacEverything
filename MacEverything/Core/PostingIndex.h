#pragma once
#include "DiskVector.h"
#include "PostingList.h"
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>

// Bulk-built dictionaries outlive their builders. Put their hash nodes and buckets
// in stable, file-backed pool chunks so short-lived scan allocations cannot pin
// malloc pages between the nodes. No pointers are reused across engine lifetimes.
class PostingPoolStorage {
    struct Slots {
        std::vector<DiskVector<unsigned char>> chunks;
        unsigned char* next = nullptr;
        void* free = nullptr;
        size_t remaining = 0;
        size_t live = 0;
    };
    mutable std::mutex mutex_;
    std::unordered_map<size_t, Slots> slots_;
    std::unordered_map<void*, DiskVector<unsigned char>> arrays_;

    static size_t stride(size_t bytes) {
        constexpr size_t alignment = alignof(std::max_align_t);
        return (std::max(bytes, sizeof(void*)) + alignment - 1) / alignment * alignment;
    }
    template<class Fn> void forEachBlock(Fn visit) const {
        for (const auto& [_, slots] : slots_)
            for (const auto& block : slots.chunks) visit(block);
        for (const auto& [_, block] : arrays_) visit(block);
    }
public:
    void* allocate(size_t bytes, bool single) {
        std::lock_guard lock(mutex_);
        if (!single) {
            DiskVector<unsigned char> block(bytes);
            auto* address = block.data();
            arrays_.emplace(address, std::move(block));
            return address;
        }
        const auto width = stride(bytes);
        auto& slots = slots_[width];
        if (slots.free) {
            ++slots.live;
            void* address = slots.free;
            std::memcpy(&slots.free, address, sizeof(void*));
            return address;
        }
        if (!slots.remaining) {
            const size_t chunkSize = slots.chunks.empty() ? 16384 : 524288;
            auto& block = slots.chunks.emplace_back(std::max(width, chunkSize));
            slots.next = block.data();
            slots.remaining = block.size() / width;
        }
        ++slots.live;
        void* address = slots.next;
        slots.next += width;
        --slots.remaining;
        return address;
    }
    void deallocate(void* address, size_t bytes, bool single) noexcept {
        std::lock_guard lock(mutex_);
        if (!single) {
            arrays_.erase(address);
            return;
        }
        auto it = slots_.find(stride(bytes));
        auto& slots = it->second;
        if (--slots.live == 0) {
            slots_.erase(it);
        } else {
            std::memcpy(address, &slots.free, sizeof(void*));
            slots.free = address;
        }
    }
    bool flush() const {
        std::lock_guard lock(mutex_);
        bool ok = true;
        forEachBlock([&](const auto& block) { if (!block.flush()) ok = false; });
        return ok;
    }
    std::pair<size_t, size_t> bytes() const {
        std::lock_guard lock(mutex_);
        size_t heap = 0, mapped = 0;
        forEachBlock([&](const auto& block) { heap += block.heapBytes(); mapped += block.mappedBytes(); });
        return {heap, mapped};
    }
};

template<class T> class PostingAllocator {
    template<class> friend class PostingAllocator;
public:
    using value_type = T;
    using propagate_on_container_move_assignment = std::true_type;
    using propagate_on_container_swap = std::true_type;
    PostingAllocator() = default;
    explicit PostingAllocator(bool mapped) : storage_(mapped ? std::make_shared<PostingPoolStorage>() : nullptr) {}
    template<class U> PostingAllocator(const PostingAllocator<U>& other) noexcept : storage_(other.storage_) {}
    PostingAllocator select_on_container_copy_construction() const { return PostingAllocator(bool(storage_)); }
    T* allocate(size_t n) {
        if (!storage_ || n == 0 || alignof(T) > alignof(std::max_align_t)) return std::allocator<T>{}.allocate(n);
        if (n > SIZE_MAX / sizeof(T)) throw std::bad_array_new_length();
        return static_cast<T*>(storage_->allocate(n * sizeof(T), n == 1));
    }
    void deallocate(T* p, size_t n) noexcept {
        if (storage_ && n && alignof(T) <= alignof(std::max_align_t)) storage_->deallocate(p, n * sizeof(T), n == 1);
        else std::allocator<T>{}.deallocate(p, n);
    }
    template<class U> bool operator==(const PostingAllocator<U>& rhs) const noexcept { return storage_ == rhs.storage_; }
    const PostingPoolStorage* storage() const noexcept { return storage_.get(); }
private:
    std::shared_ptr<PostingPoolStorage> storage_;
};

template<class Key>
using PostingIndex = std::unordered_map<Key, PostingList, std::hash<Key>, std::equal_to<Key>,
                                        PostingAllocator<std::pair<const Key, PostingList>>>;

template<class Key>
PostingIndex<Key> makePostingIndex(bool mapped) {
    return PostingIndex<Key>(typename PostingIndex<Key>::allocator_type(mapped));
}
