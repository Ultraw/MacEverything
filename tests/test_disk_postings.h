#pragma once
#include "DiskPostingIndex.h"
#include "PostingListIntersection.h"
#include <set>
#include <random>
#include <thread>
#include <atomic>

inline void runPostingListStorageTests() {
    std::cout << "\n── Part 84: compressed disk postings ──\n";
    {
        auto map = makePostingIndex<uint32_t>(true);
        map[1].insertValue(17);
        auto* const original = &map.at(1);
        for (uint32_t key = 2; key <= 3000; ++key) map[key].insertValue(key);
        map.rehash(17000);
        const auto* pool = map.get_allocator().storage();
        CHECK(pool && pool->bytes().second > 0 && pool->flush());
        CHECK(&map.at(1) == original && original->contains(17));

        const auto retired = reinterpret_cast<uintptr_t>(&map.at(2));
        map.erase(2);
        map[3001].insertValue(22);
        CHECK(reinterpret_cast<uintptr_t>(&map.at(3001)) == retired && !map.at(3001).contains(2));
        auto copy = map;
        CHECK(copy.get_allocator().storage() != pool && copy.size() == map.size());
        copy.at(1).insertValue(23);
        CHECK(!map.at(1).contains(23) && copy.at(1).contains(17));

        auto moved = makePostingIndex<uint32_t>(false);
        moved = std::move(map);
        CHECK(moved.get_allocator().storage() == pool && &moved.at(1) == original);
        auto ordinary = makePostingIndex<uint32_t>(false);
        ordinary[9].insertValue(99);
        ordinary.swap(moved);
        CHECK(ordinary.get_allocator().storage() == pool && &ordinary.at(1) == original &&
              moved.get_allocator().storage() == nullptr && moved.at(9).contains(99));
        ordinary.clear();
        CHECK(copy.get_allocator().storage()->flush() && copy.at(3001).contains(22));
    }
    std::unordered_map<uint32_t, PostingList> index;
    std::set<uint32_t> expected;
    for (uint32_t i = 0; i < 20000; i += 3) {
        index[1].insertValue(i);
        expected.insert(i);
    }
    index[1].insertValue(UINT32_MAX);
    expected.insert(UINT32_MAX);
    CHECK(freezePostingIndex(index));
    CHECK(index[1].mappedBytes() > 0);
    CHECK(index[1].heapBytes() == 0);
    CHECK(index[1].toVector() == std::vector<uint32_t>(expected.begin(), expected.end()));
    CHECK(index[1].contains(UINT32_MAX) && index[1].contains(0));
    CHECK(!index[1].contains(2));
    auto snapshot = index;
    std::mt19937 random(4217);
    for (unsigned i = 0; i < 5000; ++i) {
        const uint32_t value = random() % 25000;
        if (random() & 1) {
            CHECK(index[1].insertValue(value) == expected.insert(value).second);
        } else {
            CHECK(index[1].eraseValue(value) == (expected.erase(value) != 0));
        }
    }
    CHECK(index[1].size() == expected.size());
    CHECK(index[1].toVector() == std::vector<uint32_t>(expected.begin(), expected.end()));
    CHECK(snapshot[1].size() == 6668);
    CHECK(snapshot[1].heapBytes() == 0);
    std::vector<uint32_t> left;
    for (uint32_t i = 0; i < 25000; i += 17) left.push_back(i);
    std::vector<uint32_t> intersection;
    std::set_intersection(left.begin(), left.end(), expected.begin(), expected.end(),
                          std::back_inserter(intersection));
    CHECK(me::intersectSortedPostingLists(left, index[1]) == intersection);
    auto cursor = index[1].begin();
    cursor.advanceTo(22001);
    CHECK(cursor != index[1].end() && *cursor == *expected.lower_bound(22001));
    cursor.advanceTo(UINT32_MAX);
    CHECK(cursor != index[1].end() && *cursor == UINT32_MAX);
    ++cursor;
    CHECK(cursor == index[1].end());
    CHECK(freezePostingIndex(index));
    CHECK(index[1].heapBytes() == 0);
    CHECK(index[1].toVector() == std::vector<uint32_t>(expected.begin(), expected.end()));

    // Multiple readers share the immutable base but never a decoder cursor.
    const PostingList& frozen = snapshot.at(1);
    std::atomic<bool> readersOK{true};
    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i) readers.emplace_back([&] {
        for (uint32_t id = 0; id < 1000; ++id) {
            if (!frozen.contains(id * 3) || frozen.contains(id * 3 + 1)) readersOK = false;
        }
    });
    for (auto& reader : readers) reader.join();
    CHECK(readersOK.load());
    PostingList moved = std::move(index[1]);
    index[1].push_back(42);
    CHECK(index[1].toVector() == std::vector<uint32_t>{42});
    CHECK(moved.toVector() == std::vector<uint32_t>(expected.begin(), expected.end()));

    // A valid unaligned slice and malformed/truncated variants in one private file.
    std::unique_ptr<FILE, decltype(&fclose)> fixture(tmpfile(), fclose);
    CHECK(fixture != nullptr);
    if (fixture) {
        const char prefix = 'x';
        PostingList::Block block{0, 128, 16, 2};
        const uint8_t delta[] = {0x80, 0x01};
        fwrite(&prefix, 1, 1, fixture.get());
        fwrite(&block, sizeof(block), 1, fixture.get());
        fwrite(delta, sizeof(delta), 1, fixture.get());
        PostingList::Block invalid{0, UINT32_MAX, 16, 2};
        const uint8_t overflow[] = {0xff, 0xff, 0xff, 0xff, 0x10};
        fwrite(&invalid, sizeof(invalid), 1, fixture.get());
        fwrite(overflow, sizeof(overflow), 1, fixture.get());
        fflush(fixture.get());
        auto mapping = MappedFile::fromFd(fileno(fixture.get()));
        PostingList checked;
        checked.push_back(99);
        CHECK(!checked.bindMapped(mapping, 1, 17, 2));
        CHECK(!checked.bindMapped(mapping, 19, 21, 2));
        CHECK(!checked.bindMapped(mapping, 99, 18, 2));
        CHECK(checked.toVector() == std::vector<uint32_t>{99});
        CHECK(checked.bindMapped(mapping, 1, 18, 2));
        CHECK(checked.toVector() == (std::vector<uint32_t>{0, 128}));
    }

    std::unordered_map<uint32_t, PostingList> fallback;
    for (uint32_t i = 0; i < 400; ++i) fallback[1].push_back(i);
    CHECK(!freezePostingIndex(fallback, 64, "/nonexistent-me-postings-test-directory"));
    CHECK(fallback[1].size() == 400 && fallback[1].mappedBytes() == 0);
    CHECK(fallback[1].contains(399));
    for (uint32_t count : {0U, 1U, 127U, 128U, 129U, 256U, 257U}) {
        std::unordered_map<uint32_t, PostingList> boundaries;
        for (uint32_t i = 0; i < count; ++i) boundaries[1].push_back(i * 10000000U);
        auto before = boundaries[1].toVector();
        CHECK(freezePostingIndex(boundaries, 1));
        CHECK(boundaries[1].toVector() == before);
        for (uint32_t id : before) CHECK(boundaries[1].contains(id));
    }
}

inline void runDiskPostingEngineTests() {
    SearchEngine asciiEngine;
    std::vector<FileRecord> asciiRecords;
    for (int i = 0; i < 1000; ++i) {
        asciiRecords.push_back({std::string(200, 'a') + std::to_string(i), "/ascii", 1, 1, 100});
    }
    asciiEngine.loadRecords(std::move(asciiRecords));
    CHECK(asciiEngine.memoryBreakdown().pinyinInitialsPoolBytes <= 1000 * sizeof(StringPool::Entry));
    SearchEngine memoryEngine(SearchEngineOptions{.enableDiskBackedPostings = false});
    SearchEngine diskEngine;
    std::vector<FileRecord> records;
    for (int i = 0; i < 4000; ++i) {
        records.push_back({"测试文件_report_" + std::to_string(i) + ".txt", "/fixture/资料", 1, 100, 1000});
    }
    memoryEngine.loadRecords(std::vector<FileRecord>(records));
    diskEngine.loadRecords(std::move(records));
    CHECK(diskEngine.memoryBreakdown().mappedPostingBytes > 0);
    CHECK(memoryEngine.memoryBreakdown().mappedPostingBytes == 0);
    for (int i = 0; i < 300; ++i) {
        const auto path = "/fixture/资料/测试文件_report_" + std::to_string(i) + ".txt";
        memoryEngine.removeByPath(path);
        diskEngine.removeByPath(path);
    }
    for (int i = 0; i < 100; ++i) {
        FileRecord added{"新测试文件_report_" + std::to_string(i) + ".txt", "/fixture/new", 1, 200, 2000};
        memoryEngine.addRecord(FileRecord(added));
        diskEngine.addRecord(std::move(added));
    }
    for (const auto& query : {"report", "测试", "cswj", "path:资料", "ext:txt", "report OR 新测试"}) {
        CHECK(memoryEngine.query(query, 300) == diskEngine.query(query, 300));
    }
    memoryEngine.compactRecords();
    diskEngine.compactRecords();
    CHECK(memoryEngine.query("report", 100) == diskEngine.query("report", 100));
    CHECK(diskEngine.memoryBreakdown().mappedPostingBytes > 0);
}

inline void runDiskPostingTests() {
    runPostingListStorageTests();
    runDiskPostingEngineTests();
}
