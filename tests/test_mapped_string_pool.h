#pragma once
#include "MappedFile.h"
#include <filesystem>
#include <fstream>

inline void runMappedStringPoolTests() {
    std::cout << "\n── Part 83: mapped strings and persistence ──\n";
    const auto dir = std::filesystem::temp_directory_path() /
                     ("me_mapped_" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    const auto blob = dir / "strings";
    { std::ofstream f(blob, std::ios::binary); f << "prefixAlphaBeta"; }
    int fd = open(blob.c_str(), O_RDONLY);
    auto mapping = MappedFile::fromFd(fd);
    close(fd);
    CHECK(mapping && mapping->size() == 15);
    if (!mapping) return;
    StringPool invalidPool;
    invalidPool.append("preserved");
    CHECK(!invalidPool.loadMapped(mapping, 16, 1, {{0, 1}}));
    CHECK(!invalidPool.loadMapped(mapping, 6, 9, {{8, 2}}));
    CHECK(!invalidPool.loadMapped(mapping, 6, 9, {{UINT32_MAX, 2}}));
    CHECK(invalidPool.str(0) == "preserved");
    StringPool pool;
    CHECK(pool.loadMapped(mapping, 6, 9, {{0, 5}, {5, 4}}));
    CHECK(pool.str(0) == "Alpha" && pool.str(1) == "Beta");
    CHECK(pool.rawCapacity() == 0 && pool.mappedBytes() == 9);
    StringPool snapshot = pool;
    pool.append("Gamma");
    pool.tombstone(0);
    CHECK(pool.mappedBytes() == 9 && pool.rawCapacity() < 64);
    CHECK(snapshot.isLive(0) && snapshot.entryCount() == 2);
    CHECK(pool.str(2) == "Gamma" && snapshot.str(0) == "Alpha");
    std::string joined;
    pool.forEachRawChunk([&](const char* data, size_t size, size_t) { joined.append(data, size); });
    CHECK(joined == "AlphaBetaGamma");
    std::filesystem::remove(blob);
    mapping.reset();
    CHECK(snapshot.str(1) == "Beta");
    auto compact = pool.compact({false, true, true});
    CHECK(compact.compacted.str(0) == "Beta" && compact.compacted.str(1) == "Gamma");
    StringPool moved = std::move(pool);
    pool.append("reused");
    CHECK(pool.str(0) == "reused" && moved.str(2) == "Gamma");
    CHECK(moved.mappedBytes() == 9);
    StringPool invalid;
    int newFd = open((dir / "empty").c_str(), O_CREAT | O_RDWR, 0600);
    CHECK(!MappedFile::fromFd(newFd));
    close(newFd);
    CHECK(!invalid.loadMapped({}, 0, 1, {{0, 1}}));

    const char* checkText = "123456789";
    uint32_t crc = IndexWAL::crc32Extend(0, checkText, 3);
    crc = IndexWAL::crc32Extend(crc, checkText + 3, 6);
    CHECK(crc == 0xcbf43926U);
    CHECK(IndexWAL::crc32Extend(crc, nullptr, 0) == crc);

    const auto index = (dir / "index.v6").string();
    SearchEngine source;
    source.loadRecords({{"Alpha.TXT", "/fixture", 1, 100, 1000},
                        {"中文文件.md", "/fixture/sub", 1, 200, 2000}});
    FlatIndexWriter writer(index);
    IndexMetadata meta;
    CHECK(writer.fullRewrite(source, meta));
    CHECK(source.memoryBreakdown().mappedStringBytes > 0);
    auto staleSnapshot = source.snapshotForV6();
    source.addRecord({"Concurrent.txt", "/fixture", 1, 10, 1000});
    int savedFd = open(index.c_str(), O_RDONLY);
    auto savedMapping = MappedFile::fromFd(savedFd);
    close(savedFd);
    CHECK(!source.adoptV6StringStorage(staleSnapshot, savedMapping, {0, 0, 0}));
    CHECK(source.query("concurrent").size() == 1);
    SearchEngine mapped, copied;
    CHECK(writer.load(mapped, nullptr));
    CHECK(writer.load(copied, nullptr, false));
    CHECK(mapped.memoryBreakdown().mappedStringBytes > 0);
    CHECK(copied.memoryBreakdown().mappedStringBytes == 0);
    mapped.completePhase2();
    copied.completePhase2();
    for (const auto& q : {"alpha", "中文", "/fixture/", "ext:txt"}) {
        CHECK(mapped.query(q, 100) == copied.query(q, 100));
    }
    mapped.addRecord({"Added.txt", "/new-directory", 1, 300, 3000});
    mapped.removeByPath("/fixture/Alpha.TXT");
    CHECK(mapped.query("added").size() == 1);
    CHECK(mapped.query("alpha").empty());
    // Slash syntax exercises the segmented SIMD buffer scan, before rebasing.
    CHECK(mapped.query("/added").size() == 1);
    CHECK(mapped.query("/中文").size() == 1);
    CHECK(mapped.query("mdadded").empty());
    // Replacing the mapped file must not invalidate an existing reader/snapshot.
    auto beforeSave = mapped.snapshotForV6();
    CHECK(writer.fullRewrite(mapped, meta));
    auto afterSave = mapped.snapshotForV6();
    CHECK(afterSave.namePool.rawCapacity() == 0);
    CHECK(afterSave.namePool.mappedBytes() == afterSave.namePool.rawSize());
    CHECK(beforeSave.namePool.str(2) == "added.txt");
    CHECK(copied.query("alpha").size() == 1);
    CHECK(mapped.query("added").size() == 1);
    SearchEngine reloaded;
    CHECK(writer.load(reloaded, nullptr));
    reloaded.completePhase2();
    CHECK(reloaded.query("added").size() == 1);
    CHECK(reloaded.query("alpha").empty());
    CHECK(reloaded.query("中文").size() == 1);
    std::filesystem::remove(index);
    CHECK(reloaded.query("中文").size() == 1);
    std::filesystem::remove_all(dir);
}
