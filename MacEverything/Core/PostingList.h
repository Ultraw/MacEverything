#pragma once
#include "MappedFile.h"
#include <algorithm>
#include <cstring>
#include <iterator>
#include <vector>

template<class Map>
bool freezePostingIndex(Map&, size_t minimumCount = 64, const char* directory = nullptr);

// Most frozen lists have no mutable IDs at all. Allocate delta containers only
// when they are used, instead of embedding two vector objects in every key node.
class LazyPostingIds {
public:
    using Iterator = std::vector<uint32_t>::iterator;
    LazyPostingIds() = default;
    LazyPostingIds(const LazyPostingIds& other) {
        if (other.values_) values_ = std::make_unique<std::vector<uint32_t>>(*other.values_);
    }
    LazyPostingIds& operator=(const LazyPostingIds& other) {
        if (this != &other) { LazyPostingIds copy(other); swap(copy); } return *this;
    }
    const std::vector<uint32_t>& vector() const {
        static const std::vector<uint32_t> empty;
        return values_ ? *values_ : empty;
    }
    size_t size() const { return vector().size(); }
    bool empty() const { return vector().empty(); }
    size_t capacity() const { return vector().capacity(); }
    size_t heapBytes() const { return values_ ? sizeof(*values_) + capacity()*sizeof(uint32_t) : 0; }
    uint32_t back() const { return vector().back(); }
    uint32_t operator[](size_t i) const { return vector()[i]; }
    auto begin() const { return vector().begin(); }
    auto end() const { return vector().end(); }
    auto begin() { return writable().begin(); }
    auto end() { return writable().end(); }
    void push_back(uint32_t id) { writable().push_back(id); }
    void insert(Iterator at, uint32_t id) { writable().insert(at,id); }
    void erase(Iterator at) { values_->erase(at); }
    void clear() { values_.reset(); }
    void swap(LazyPostingIds& other) noexcept { values_.swap(other.values_); }
private:
    std::vector<uint32_t>& writable() {
        if (!values_) values_ = std::make_unique<std::vector<uint32_t>>();
        return *values_;
    }
    std::unique_ptr<std::vector<uint32_t>> values_;
};

/// Sorted unique record IDs: an immutable, block-delta encoded base plus small
/// sorted additions/deletions. Readers never expand the entire base into RAM.
/// As with the engine's previous vectors, mutation requires external locking.
class PostingList {
public:
    static constexpr uint32_t kBlockSize = 128;
    struct Block {
        uint32_t first;
        uint32_t last;
        uint32_t offset; // relative to the start of this list, after the block table
        uint32_t count;
    };
    static_assert(sizeof(Block) == 16);

private:
    Block block(size_t index) const {
        Block value;
        std::memcpy(&value, mapping_->data() + offset_ + index * sizeof(Block), sizeof(value));
        return value;
    }
    size_t blockCount() const { return (size_t(baseCount_) + kBlockSize - 1) / kBlockSize; }
    struct BaseCursor {
        const PostingList* list = nullptr;
        uint32_t index = 0;
        uint32_t value = 0;
        size_t byteOffset = 0;
        bool valid() const { return list && index < list->baseCount_; }
        void enterBlock(size_t number) {
            const Block b = list->block(number);
            index = static_cast<uint32_t>(number * kBlockSize);
            value = b.first;
            byteOffset = b.offset;
        }
        explicit BaseCursor(const PostingList* owner = nullptr) : list(owner) {
            if (valid()) enterBlock(0);
        }
        void next() {
            if (!valid() || ++index == list->baseCount_) return;
            if (index % kBlockSize == 0) { enterBlock(index / kBlockSize); return; }
            // bindMapped validated every byte and the backing file is private,
            // read-only and unlinked. No mutable decoder/cache is shared.
            const auto* bytes = reinterpret_cast<const uint8_t*>(list->mapping_->data()) + list->offset_;
            uint32_t delta = 0;
            unsigned shift = 0;
            uint8_t byte;
            do {
                byte = bytes[byteOffset++];
                delta |= uint32_t(byte & 0x7f) << shift;
                shift += 7;
            } while (byte & 0x80);
            value += delta;
        }
        void advanceTo(uint32_t target) {
            if (!valid() || value >= target) return;
            // Skip whole blocks for very skewed intersections and mutations.
            size_t lo = index / kBlockSize, hi = list->blockCount();
            while (lo < hi) {
                const size_t mid = lo + (hi - lo) / 2;
                if (list->block(mid).last < target) lo = mid + 1;
                else hi = mid;
            }
            if (lo == list->blockCount()) { index = list->baseCount_; return; }
            if (lo != index / kBlockSize) enterBlock(lo);
            while (valid() && value < target) next();
        }
    };

public:
    class const_iterator {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = uint32_t;
        using difference_type = std::ptrdiff_t;
        using pointer = const uint32_t*;
        using reference = uint32_t;
        const_iterator() = default;
        uint32_t operator*() const { return current_; }
        const_iterator& operator++() {
            if (!done_) {
                if (fromBase_) base_.next(); else ++added_;
                settle();
            }
            return *this;
        }
        const_iterator operator++(int) { auto copy = *this; ++*this; return copy; }
        bool operator==(const const_iterator& other) const {
            if (owner_ != other.owner_ || done_ != other.done_) return false;
            return done_ || (base_.index == other.base_.index && added_ == other.added_);
        }
        bool operator!=(const const_iterator& other) const { return !(*this == other); }
        void advanceTo(uint32_t target) {
            if (done_ || current_ >= target) return;
            base_.advanceTo(target);
            added_ = std::lower_bound(owner_->values_.begin() + added_, owner_->values_.end(), target)
                     - owner_->values_.begin();
            removed_ = std::lower_bound(owner_->removed_.begin() + removed_, owner_->removed_.end(), target)
                       - owner_->removed_.begin();
            settle();
        }
    private:
        friend class PostingList;
        explicit const_iterator(const PostingList* owner, bool end)
            : owner_(owner), base_(end ? nullptr : owner), done_(end) {
            if (!end) settle();
        }
        void settle() {
            while (base_.valid()) {
                while (removed_ < owner_->removed_.size() && owner_->removed_[removed_] < base_.value) ++removed_;
                if (removed_ == owner_->removed_.size() || owner_->removed_[removed_] != base_.value) break;
                ++removed_;
                base_.next();
            }
            if (added_ < owner_->values_.size() &&
                (!base_.valid() || owner_->values_[added_] < base_.value)) {
                current_ = owner_->values_[added_];
                fromBase_ = false;
            } else if (base_.valid()) {
                current_ = base_.value;
                fromBase_ = true;
            } else done_ = true;
        }
        const PostingList* owner_ = nullptr;
        BaseCursor base_;
        size_t added_ = 0, removed_ = 0;
        uint32_t current_ = 0;
        bool fromBase_ = false, done_ = true;
    };

    PostingList() = default;
    PostingList(const PostingList&) = default;
    PostingList& operator=(const PostingList&) = default;
    PostingList(PostingList&& other) noexcept { swap(other); }
    PostingList& operator=(PostingList&& other) noexcept {
        if (this != &other) { PostingList moved(std::move(other)); swap(moved); }
        return *this;
    }
    const_iterator begin() const { return const_iterator(this, false); }
    const_iterator end() const { return const_iterator(this, true); }
    size_t size() const { return size_t(baseCount_) + values_.size() - removed_.size(); }
    bool empty() const { return size() == 0; }
    size_t capacity() const { return heapBytes() / sizeof(uint32_t); }
    size_t heapBytes() const { return values_.heapBytes() + removed_.heapBytes(); }
    size_t mappedBytes() const { return mapping_ ? byteLength_ : 0; }
    const std::vector<uint32_t>* ownedValues() const { return mapping_ ? nullptr : &values_.vector(); }
    std::vector<uint32_t> toVector() const {
        if (!mapping_) return values_.vector();
        std::vector<uint32_t> result;
        result.reserve(size());
        for (uint32_t id : *this) result.push_back(id);
        return result;
    }
    bool contains(uint32_t value) const {
        if (std::binary_search(values_.begin(), values_.end(), value)) return true;
        return baseContains(value) && !std::binary_search(removed_.begin(), removed_.end(), value);
    }
    bool insertValue(uint32_t value) {
        if (baseContains(value)) {
            auto it = std::lower_bound(removed_.begin(), removed_.end(), value);
            if (it == removed_.end() || *it != value) return false;
            removed_.erase(it);
            return true;
        }
        auto it = std::lower_bound(values_.begin(), values_.end(), value);
        if (it != values_.end() && *it == value) return false;
        values_.insert(it, value);
        return true;
    }
    bool eraseValue(uint32_t value) {
        auto it = std::lower_bound(values_.begin(), values_.end(), value);
        if (it != values_.end() && *it == value) { values_.erase(it); return true; }
        if (!baseContains(value)) return false;
        it = std::lower_bound(removed_.begin(), removed_.end(), value);
        if (it != removed_.end() && *it == value) return false;
        removed_.insert(it, value);
        return true;
    }
    void push_back(uint32_t value) {
        if (!mapping_ && (values_.empty() || values_.back() < value)) values_.push_back(value);
        else insertValue(value);
    }

    /// Validate before dropping owned values. Also rejects malformed varints,
    /// overlapping blocks, unordered IDs and ranges outside the mapped file.
    static bool validMapping(const MappedFile& file, size_t offset, size_t bytes, uint32_t count) {
        if (!count || offset > file.size() || bytes > file.size() - offset) return false;
        const size_t blocks = (size_t(count) + kBlockSize - 1) / kBlockSize;
        if (blocks > bytes / sizeof(Block)) return false;
        const auto* data = reinterpret_cast<const uint8_t*>(file.data()) + offset;
        size_t pos = blocks * sizeof(Block);
        uint32_t previousLast = 0;
        for (size_t i = 0; i < blocks; ++i) {
            Block b;
            std::memcpy(&b, data + i * sizeof(Block), sizeof(b));
            const size_t expected = std::min<size_t>(kBlockSize, count - i * kBlockSize);
            if (b.count != expected || b.offset != pos || b.first > b.last ||
                (i && b.first <= previousLast)) return false;
            uint32_t value = b.first;
            for (uint32_t j = 1; j < b.count; ++j) {
                uint32_t delta = 0;
                bool finished = false;
                for (unsigned shift = 0; shift <= 28; shift += 7) {
                    if (pos >= bytes) return false;
                    const uint8_t byte = data[pos++];
                    if (shift == 28 && byte > 0x0f) return false;
                    delta |= uint32_t(byte & 0x7f) << shift;
                    if (!(byte & 0x80)) { finished = true; break; }
                }
                if (!finished || !delta || delta > UINT32_MAX - value) return false;
                value += delta;
            }
            if (value != b.last) return false;
            previousLast = b.last;
        }
        return pos == bytes;
    }
    bool bindMapped(std::shared_ptr<const MappedFile> mapping, size_t offset,
                    size_t bytes, uint32_t count) {
        if (!mapping || !validMapping(*mapping, offset, bytes, count)) return false;
        adoptValidatedMapping(std::move(mapping), offset, bytes, count);
        return true;
    }
private:
    template<class Map> friend bool freezePostingIndex(Map&, size_t, const char*);
    void adoptValidatedMapping(std::shared_ptr<const MappedFile> mapping, size_t offset,
                               size_t bytes, uint32_t count) {
        mapping_ = std::move(mapping);
        offset_ = offset;
        byteLength_ = bytes;
        baseCount_ = count;
        values_.clear();
        removed_.clear();
    }
    bool baseContains(uint32_t value) const {
        BaseCursor cursor(this);
        cursor.advanceTo(value);
        return cursor.valid() && cursor.value == value;
    }
    void swap(PostingList& other) noexcept {
        mapping_.swap(other.mapping_);
        values_.swap(other.values_);
        removed_.swap(other.removed_);
        std::swap(offset_, other.offset_);
        std::swap(byteLength_, other.byteLength_);
        std::swap(baseCount_, other.baseCount_);
    }
    std::shared_ptr<const MappedFile> mapping_;
    size_t offset_ = 0, byteLength_ = 0;
    uint32_t baseCount_ = 0;
    LazyPostingIds values_, removed_;
};
