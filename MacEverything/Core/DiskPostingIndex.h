#pragma once
#include "PostingList.h"
#include "DiskHashMap.h"
#include <span>
#include <unordered_map>
#include <array>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <unistd.h>

namespace posting_detail {
// Only record IDs are written. mkstemp gives 0600 permissions; unlink immediately
// prevents stale files after crashes. The mapping keeps the inode alive.
inline FILE* temporaryFile(const char* directory) {
    std::error_code error;
    auto root = directory ? std::filesystem::path(directory) : std::filesystem::temp_directory_path(error);
    if (error) return nullptr;
    std::string path = (root / "me-postings-XXXXXX").string();
    int fd = mkstemp(path.data());
    if (fd < 0) return nullptr;
    if (unlink(path.c_str()) != 0) { close(fd); return nullptr; }
    FILE* file = fdopen(fd, "w+b");
    if (!file) close(fd);
    return file;
}

// Stream one block at a time; only the small block directory is staged in RAM.
template<class List>
inline bool encode(FILE* file, const List& list, size_t& offset, size_t& bytes) {
    if (list.empty() || list.size() > UINT32_MAX) return false;
    const off_t start = ftello(file);
    if (start < 0) return false;
    offset = static_cast<size_t>(start);
    const size_t count = list.size();
    const size_t blocks = (count + PostingList::kBlockSize - 1) / PostingList::kBlockSize;
    std::vector<PostingList::Block> table(blocks);
    if (fwrite(table.data(), sizeof(PostingList::Block), blocks, file) != blocks) return false;
    auto it = list.begin();
    size_t position = table.size() * sizeof(PostingList::Block);
    for (size_t block = 0; block < blocks; ++block) {
        if (position > UINT32_MAX) return false;
        auto& info = table[block];
        info.count = static_cast<uint32_t>(std::min<size_t>(PostingList::kBlockSize, count - block * PostingList::kBlockSize));
        info.first = *it++;
        info.offset = static_cast<uint32_t>(position);
        uint32_t previous = info.first;
        std::array<uint8_t, PostingList::kBlockSize * 5> encoded{};
        size_t length = 0;
        for (uint32_t i = 1; i < info.count; ++i) {
            const uint32_t value = *it++;
            if (value <= previous) return false;
            uint32_t delta = value - previous;
            previous = value;
            while (delta >= 128) {
                encoded[length++] = static_cast<uint8_t>(delta | 0x80);
                delta >>= 7;
            }
            encoded[length++] = static_cast<uint8_t>(delta);
        }
        info.last = previous;
        if (length && fwrite(encoded.data(), 1, length, file) != length) return false;
        position += length;
    }
    if (fseeko(file, start, SEEK_SET) != 0 ||
        fwrite(table.data(), sizeof(PostingList::Block), blocks, file) != blocks ||
        fseeko(file, 0, SEEK_END) != 0) return false;
    bytes = position;
    return true;
}
} // namespace posting_detail

/// Freeze an offline index under construction (or under an exclusive engine
/// lock). On I/O failure every original list stays intact and queryable.
template<class Map>
bool freezePostingIndex(Map& index, size_t minimumCount, const char* directory) {
    struct Pending { PostingList* list; size_t offset, bytes; uint32_t count; };
    DiskVector<Pending> pending;
    for (auto& [_, list] : index) {
        if (!list.empty() && list.size() >= minimumCount && list.heapBytes() != 0) {
            if (list.size() > UINT32_MAX) return false;
            pending.push_back({&list, 0, 0, static_cast<uint32_t>(list.size())});
        }
    }
    if (pending.empty()) return true;
    std::unique_ptr<FILE, decltype(&fclose)> file(posting_detail::temporaryFile(directory), fclose);
    if (!file) return false;
    for (auto& item : pending) {
        if (!posting_detail::encode(file.get(), *item.list, item.offset, item.bytes)) return false;
    }
    if (fflush(file.get()) != 0 || fsync(fileno(file.get())) != 0) return false;
    auto mapping = MappedFile::fromFd(fileno(file.get()));
    if (!mapping) return false;
    for (const auto& item : pending) {
        if (!PostingList::validMapping(*mapping, item.offset, item.bytes, item.count)) return false;
    }
    for (const auto& item : pending) item.list->adoptValidatedMapping(mapping, item.offset, item.bytes, item.count);
    return true;
}

// Two-pass construction uses one file-backed scratch array rather than growing
// hundreds of MiB of heap vectors and asking malloc to return the freed pages.
// The enumerator emits each (key, ID) once, in increasing ID order per key.
// On any failure the caller can rerun it through the owned-list fallback.
template<class Map, class Enumerate>
bool buildDiskPostingIndex(Map& output, Enumerate enumerate) {
    using Key = typename Map::key_type;
    struct Region { size_t offset = 0, encodedOffset = 0, encodedBytes = 0; uint32_t count = 0, used = 0; };
    // Integer trigram/bigram counts are temporary and can number in the
    // hundreds of thousands. Keep them out of the allocator that owns the
    // long-lived posting nodes. Extension keys still need string ownership.
    using RegionTable = std::conditional_t<std::is_integral_v<Key>, DiskHashMap<Key, Region>,
                                           std::unordered_map<Key, Region>>;
    RegionTable regions;
    bool valid = true;
    enumerate([&](Key key, uint32_t) {
        auto& count = regions[key].count;
        if (count == UINT32_MAX) valid = false; else ++count;
    });
    if (!valid) return false;
    size_t total = 0;
    for (auto& [_, region] : regions) {
        if (region.count > (SIZE_MAX / sizeof(uint32_t)) - total) return false;
        region.offset = total; total += region.count;
    }
    DiskVector<uint32_t> ids(total);
    enumerate([&](Key key, uint32_t id) {
        auto found = regions.find(key);
        if (found == regions.end() || found->second.used == found->second.count) { valid = false; return; }
        auto& region = found->second;
        if (region.used && ids[region.offset + region.used - 1] >= id) valid = false;
        ids[region.offset + region.used++] = id;
    });
    if (!valid || !ids.flush()) return false;
    std::unique_ptr<FILE, decltype(&fclose)> file(posting_detail::temporaryFile(nullptr), fclose);
    if (!file) return false;
    Map result(output.get_allocator());
    result.reserve(regions.size());
    bool hasMapped = false;
    for (auto& [key, region] : regions) {
        if (region.used != region.count) return false;
        auto& list = result[key];
        const auto values = std::span<const uint32_t>(ids.data()+region.offset, region.count);
        (void)list;
        hasMapped = true;
        if (!posting_detail::encode(file.get(), values, region.encodedOffset, region.encodedBytes)) return false;
    }
    if (hasMapped) {
        if (fflush(file.get()) != 0 || fsync(fileno(file.get())) != 0) return false;
        auto mapping = MappedFile::fromFd(fileno(file.get()));
        if (!mapping) return false;
        for (const auto& [key, region] : regions) {
            if (!result[key].bindMapped(mapping, region.encodedOffset, region.encodedBytes, region.count)) return false;
        }
    }
    output.swap(result);
    return true;
}
