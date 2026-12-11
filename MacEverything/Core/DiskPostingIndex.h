#pragma once
#include "PostingList.h"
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
inline bool encode(FILE* file, const PostingList& list, size_t& offset, size_t& bytes) {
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
    std::vector<Pending> pending;
    for (auto& [_, list] : index) {
        if (!list.empty() && list.size() >= minimumCount) {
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
