#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
#include <unordered_map>
#include <algorithm>
#include <stdexcept>
#include "MappedFile.h"
#include "DiskVector.h"

/// Contiguous memory pool for strings.
/// Immutable mapped bytes plus a small owned append buffer. Entry offsets address
/// their logical concatenation; strings never cross the segment boundary.
/// Each string is referenced by an Entry {offset, length}.
/// Supports append, tombstone (length=0), and compaction.
class StringPool {
public:
    struct Entry {
        uint32_t offset;
        uint16_t length;
        // Explicit padding keeps sizeof(Entry)==8 for the on-disk format while
        // ensuring the bytes serialized to disk are deterministic (no stale heap
        // disclosure). Aggregate init {offset, length} zero-initializes this.
        uint16_t padding = 0;
    };

    StringPool() = default;
    StringPool(StringPool&& other) noexcept { swap(other); }
    StringPool& operator=(StringPool&& other) noexcept {
        if (this != &other) { StringPool moved(std::move(other)); swap(moved); }
        return *this;
    }
    StringPool(const StringPool&) = default;
    StringPool& operator=(const StringPool&) = default;

    /// Append a string to the pool. Returns the entry index.
    uint32_t append(const char* data, uint16_t len) {
        if (rawSize() > UINT32_MAX - static_cast<size_t>(len) || entries_.size() >= UINT32_MAX)
            throw std::length_error("StringPool exceeds v6 offset capacity");
        uint32_t idx = static_cast<uint32_t>(entries_.size());
        uint32_t off = static_cast<uint32_t>(rawSize());
        if (len) buffer_.insert(buffer_.end(), data, data + len);
        entries_.push_back({off, len});
        return idx;
    }

    /// Append from C string literal.
    uint32_t append(const char* s) {
        size_t len = std::strlen(s);
        return append(s, static_cast<uint16_t>(std::min<size_t>(len, UINT16_MAX)));
    }

    /// Append from std::string.
    uint32_t append(const std::string& s) {
        return append(s.data(), static_cast<uint16_t>(std::min<size_t>(s.size(), UINT16_MAX)));
    }

    /// Append from string_view.
    uint32_t append(std::string_view sv) {
        return append(sv.data(), static_cast<uint16_t>(std::min<size_t>(sv.size(), UINT16_MAX)));
    }

    /// Mark entry as tombstoned. Buffer space is not reclaimed.
    void tombstone(size_t idx) {
        if (idx < entries_.size()) {
            entries_[idx].length = 0;
        }
    }

    /// Whether an entry's [offset, offset+length) range fits inside bufferSize.
    /// Uses 64-bit arithmetic to avoid uint32 wrap-around for corrupt offsets.
    static bool entryInBounds(const Entry& e, size_t bufferSize) {
        return static_cast<uint64_t>(e.offset) + static_cast<uint64_t>(e.length)
            <= static_cast<uint64_t>(bufferSize);
    }

    /// Pointer to the string data for entry idx.
    const char* data(size_t idx) const {
        if (idx >= entries_.size()) return "";
        auto& e = entries_[idx];
        if (!validEntry(e)) return "";
        return pointerFor(e);
    }

    /// Length of entry idx (0 if tombstoned or out-of-bounds).
    uint16_t length(size_t idx) const {
        if (idx >= entries_.size()) return 0;
        auto& e = entries_[idx];
        if (!validEntry(e)) return 0;
        return e.length;
    }

    /// Whether entry idx is live (not tombstoned and not corrupt).
    bool isLive(size_t idx) const {
        return idx < entries_.size() && entries_[idx].length > 0 &&
               validEntry(entries_[idx]);
    }

    /// Get a string_view for entry idx.
    std::string_view view(size_t idx) const {
        if (idx >= entries_.size()) return {};
        auto& e = entries_[idx];
        if (!validEntry(e)) return {};
        return {pointerFor(e), e.length};
    }

    /// Get a std::string copy for entry idx.
    std::string str(size_t idx) const {
        if (idx >= entries_.size()) return {};
        auto& e = entries_[idx];
        if (!validEntry(e)) return {};
        return std::string(pointerFor(e), e.length);
    }

    /// Enumerate contiguous segments with their logical offsets. Never copies
    /// the mapped base, even after incremental additions.
    template<class Fn> void forEachRawChunk(Fn&& fn) const {
        if (mappedSize_) fn(mapping_->data() + mappedOffset_, mappedSize_, size_t{0});
        if (!buffer_.empty()) fn(buffer_.data(), buffer_.size(), mappedSize_);
    }

    /// File-backed bytes, reported separately from heap capacity.
    size_t mappedBytes() const { return mappedSize_ + buffer_.mappedBytes() + entries_.mappedBytes(); }

    bool flush() const { return buffer_.flush() && entries_.flush(); }

    /// Total size of the raw buffer in bytes.
    size_t rawSize() const { return mappedSize_ + buffer_.size(); }

    /// Allocated capacity of the raw buffer in bytes.
    size_t rawCapacity() const { return buffer_.heapBytes(); }

    /// Pointer to entries array.
    const Entry* entries() const { return entries_.data(); }

    /// Number of entries (including tombstoned).
    uint32_t entryCount() const { return static_cast<uint32_t>(entries_.size()); }

    /// Allocated capacity of the entry table.
    size_t entryCapacity() const { return entries_.heapBytes() / sizeof(Entry); }

    /// Pre-allocate buffer and entry storage.
    void reserve(size_t totalBytes, size_t entryCount) {
        buffer_.reserve(totalBytes > mappedSize_ ? totalBytes - mappedSize_ : 0);
        entries_.reserve(entryCount);
    }

    /// Bulk-load from a vector of strings. Clears existing content.
    void loadBulk(const std::vector<std::string>& strings) {
        clear();
        size_t totalLen = 0;
        for (const auto& s : strings) totalLen += s.size();
        buffer_.reserve(totalLen);
        entries_.reserve(strings.size());
        for (const auto& s : strings) {
            append(s);
        }
    }

    /// Construct pool directly from raw binary data (copy-based bulk load).
    /// Used by v5 persistence to restore a StringPool from on-disk buffer+entries.
    void loadRaw(const char* buffer, size_t bufferSize,
                 const Entry* entries, uint32_t entryCount) {
        clear();
        if (bufferSize) buffer_.assign(buffer, buffer + bufferSize);
        if (entryCount) entries_.assign(entries, entries + entryCount);
    }

    /// Move-based bulk load (zero-copy from pre-read vectors).
    /// Used by v6 persistence for direct I/O without intermediate copies.
    void loadRaw(DiskVector<char>&& buffer, DiskVector<Entry>&& entries) {
        clear();
        buffer_ = std::move(buffer);
        entries_ = std::move(entries);
    }

    /// Install an immutable base without copying its bytes. Entry metadata
    /// stays owned so tombstones cannot modify a shared snapshot or the file.
    bool loadMapped(std::shared_ptr<const MappedFile> mapping, size_t offset,
                    size_t bytes, std::vector<Entry> entries) {
        return loadMappedStorage(std::move(mapping), offset, bytes, DiskVector<Entry>(std::move(entries)));
    }

    bool loadMappedStorage(std::shared_ptr<const MappedFile> mapping, size_t offset,
                           size_t bytes, DiskVector<Entry>&& entries) {
        if (!mapping || offset > mapping->size() || bytes > mapping->size() - offset ||
            bytes > UINT32_MAX || entries.size() > UINT32_MAX) return false;
        for (const auto& entry : entries) if (!entryInBounds(entry, bytes)) return false;
        DiskVector<char>().swap(buffer_);
        entries_ = std::move(entries);
        mapping_ = std::move(mapping);
        mappedOffset_ = offset;
        mappedSize_ = bytes;
        return true;
    }

    /// Rebase the unchanged logical bytes after an atomic rewrite. The caller
    /// verifies the generation; mutable entries (including tombstones) stay put.
    bool rebaseMapped(std::shared_ptr<const MappedFile> mapping, size_t offset) {
        const size_t bytes = rawSize();
        if (!mapping || offset > mapping->size() || bytes > mapping->size() - offset) return false;
        mapping_ = std::move(mapping);
        mappedOffset_ = offset;
        mappedSize_ = bytes;
        DiskVector<char>().swap(buffer_);
        return true;
    }

    /// Clear all entries and buffer.
    void clear() {
        mapping_.reset();
        mappedOffset_ = mappedSize_ = 0;
        buffer_.clear();
        entries_.clear();
    }

    /// Create a compacted copy containing only live entries matching liveMask.
    /// Defined after class body (CompactResult uses StringPool by value).
    struct CompactResult;
    CompactResult compact(const std::vector<bool>& liveMask) const;

private:
    bool validEntry(const Entry& e) const {
        if (!entryInBounds(e, rawSize())) return false;
        return e.offset >= mappedSize_ ||
               static_cast<uint64_t>(e.offset) + e.length <= mappedSize_;
    }
    const char* pointerFor(const Entry& e) const {
        if (e.length == 0) return "";
        return e.offset < mappedSize_ ? mapping_->data() + mappedOffset_ + e.offset
                                     : buffer_.data() + (e.offset - mappedSize_);
    }
    void swap(StringPool& other) noexcept {
        buffer_.swap(other.buffer_);
        entries_.swap(other.entries_);
        mapping_.swap(other.mapping_);
        std::swap(mappedOffset_, other.mappedOffset_);
        std::swap(mappedSize_, other.mappedSize_);
    }
    std::shared_ptr<const MappedFile> mapping_;
    size_t mappedOffset_ = 0;
    size_t mappedSize_ = 0;
    DiskVector<char> buffer_;
    DiskVector<Entry> entries_;
};

/// Result of compaction — defined outside class so StringPool is complete.
struct StringPool::CompactResult {
    StringPool compacted;
    std::vector<uint32_t> remap; // remap[oldIdx] = newIdx, UINT32_MAX if not live
};

inline StringPool::CompactResult StringPool::compact(const std::vector<bool>& liveMask) const {
    CompactResult result;
    result.remap.assign(entries_.size(), UINT32_MAX);
    size_t liveBytes = 0;
    size_t liveCount = 0;
    for (size_t i = 0; i < entries_.size(); i++) {
        if (i < liveMask.size() && liveMask[i] && entries_[i].length > 0 &&
            validEntry(entries_[i])) {
            liveBytes += entries_[i].length;
            liveCount++;
        }
    }
    result.compacted.reserve(liveBytes, liveCount);
    for (size_t i = 0; i < entries_.size(); i++) {
        if (i < liveMask.size() && liveMask[i] && entries_[i].length > 0 &&
            validEntry(entries_[i])) {
            uint32_t newIdx = result.compacted.append(
                pointerFor(entries_[i]), entries_[i].length);
            result.remap[i] = newIdx;
        }
    }
    return result;
}
