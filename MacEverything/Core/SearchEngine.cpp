#include "SearchEngine.h"
#include "IndexBuildMemory.h"
#include "StringUtils.h"
#include "IndexWAL.h"
#include "Logger.h"
#include <algorithm>
#include <thread>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <unordered_set>
#include "PathUtils.h"

std::string SearchEngine::makeFullPath(std::string_view path, std::string_view name) {
    if (path.empty() || path.back() == '/') {
        std::string result;
        result.reserve(path.size() + name.size());
        result.append(path);
        result.append(name);
        return result;
    }
    std::string result;
    result.reserve(path.size() + 1 + name.size());
    result.append(path);
    result += '/';
    result.append(name);
    return result;
}

uint32_t SearchEngine::internPath(const std::string& path) {
    auto it = pathLookup_.find(path);
    if (it != pathLookup_.end()) return it->second;
    uint32_t pIdx = pathPool_.append(path);
    pathLookup_[path] = pIdx;
    lowerPathLookup_[me::toLower(path)] = pIdx;
    return pIdx;
}

std::vector<uint32_t> SearchEngine::volumeRecords(const std::string& prefix) const {
    std::shared_lock lock(mutex_);
    std::vector<uint32_t> ids;
    for (uint32_t i : prefixRecordCandidatesUnlocked(me::toLower(prefix))) {
        if (!types_[i] || !filenameVisibleUnlocked(i)) continue;
        auto path = makeFullPath(pathPool_.view(pathIndices_[i]), origNamePool_.view(i));
        if (PathUtils::pathContainsOrEquals(prefix, path)) ids.push_back(i);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

// Avoid decoding file names for rows below the window. All ties at the
// boundary still participate in the localized path comparison in the bridge.
bool SearchEngine::narrowByMetadata(std::vector<uint32_t>& ids, size_t limit, bool bySize,
                                    bool ascending, uint64_t generation) const {
    if (!limit || ids.size() <= limit) return true;
    std::shared_lock lock(mutex_);
    if (compactionGen_.load(std::memory_order_relaxed) != generation) return false;
    for (auto id : ids) if (id >= types_.size() || !types_[id]) return false;
    auto narrow = [&](const auto& values) {
        auto before = [&](uint32_t a, uint32_t b) {
            if ((types_[a] == 2) != (types_[b] == 2)) return types_[a] == 2;
            return ascending ? values[a] < values[b] : values[a] > values[b];
        };
        auto boundary = ids.begin() + limit - 1;
        std::nth_element(ids.begin(), boundary, ids.end(), before);
        const auto last = *boundary;
        ids.erase(std::remove_if(boundary + 1, ids.end(),
            [&](uint32_t id) { return before(last, id); }), ids.end());
    };
    if (bySize) narrow(sizes_);
    else narrow(modTimes_);
    return true;
}

void SearchEngine::noteIndexMutationUnlocked(bool invalidate) {
    if (invalidate) {
        edits_.clear();
        editFloor_ = revision() + 1;
    }
    mutationEpoch_.fetch_add(1, std::memory_order_release);
    maybeRepackPostingsUnlocked();
}

void SearchEngine::tombstoneAt(uint32_t idx) {
    types_[idx] = 0;
    markPageDirty(idx);
    sizes_[idx] = 0;
    modTimes_[idx] = 0;
    if (idx < inodes_.size()) inodes_[idx] = 0;
    if (idx < devIds_.size()) devIds_[idx] = 0;
    if (options_.enablePinyinInitials) pinyinInitialsPool_.tombstone(idx);
    namePool_.tombstone(idx);
    origNamePool_.tombstone(idx);
}

SearchEngine::MemoryBreakdown SearchEngine::memoryBreakdown() const {
    std::shared_lock lock(mutex_);
    MemoryBreakdown m;
    auto poolBytes = [](const StringPool& pool) {
        return pool.rawCapacity() + pool.entryCapacity() * sizeof(StringPool::Entry);
    };
    auto postingBytes = [](const auto& index) {
        size_t bytes = 0;
        for (const auto& [_, list] : index) {
            bytes += list.capacity() * sizeof(uint32_t);
        }
        return bytes;
    };
    auto dictionaryBytes = [](const auto& map) {
        if (const auto* pool = map.get_allocator().storage()) return pool->bytes().first;
        return map.bucket_count() * sizeof(void*) + map.size() * (sizeof(*map.begin()) + sizeof(void*));
    };
    auto stringMapBytes = [&](const auto& map) {
        size_t bytes = dictionaryBytes(map);
        for (const auto& [key, _] : map) bytes += key.capacity();
        return bytes;
    };
    auto pathHashMapBytes = [](const auto& map, const auto& collisions) {
        size_t bytes = map.heapBytes();
        bytes += collisions.bucket_count() * sizeof(void*);
        for (const auto& [_, list] : collisions) {
            bytes += sizeof(uint64_t) + sizeof(list) + list.capacity() * sizeof(uint32_t) + sizeof(void*);
        }
        return bytes;
    };
    auto trigramMapBytes = [&](const auto& map) { return dictionaryBytes(map) + postingBytes(map); };
    for (const auto* pool : postingPoolsUnlocked()) {
        if (pool) m.mappedPostingBytes += pool->bytes().second;
    }

    m.mappedStringBytes = origNamePool_.mappedBytes() + namePool_.mappedBytes() +
                          pathPool_.mappedBytes() + pinyinInitialsPool_.mappedBytes();
    m.origNamePoolBytes = poolBytes(origNamePool_);
    m.namePoolBytes = poolBytes(namePool_);
    m.pinyinInitialsPoolBytes = poolBytes(pinyinInitialsPool_);
    m.pathPoolBytes = poolBytes(pathPool_);
    m.pathIndicesBytes = pathIndices_.heapBytes();
    m.filenameScopeBytes = filenameScopeWords_.heapBytes();
    m.typesBytes = types_.heapBytes();
    m.sizesBytes = sizes_.heapBytes();
    m.modTimesBytes = modTimes_.heapBytes();
    m.inodesBytes = inodes_.heapBytes();
    m.devIdsBytes = devIds_.heapBytes();
    m.mappedMetadataBytes = filenameScopeWords_.mappedBytes() + pathIndices_.mappedBytes() + types_.mappedBytes() + sizes_.mappedBytes() +
        modTimes_.mappedBytes() + inodes_.mappedBytes() + devIds_.mappedBytes();
    m.mappedPathLookupBytes = pathIndex_.mappedBytes() + pathLookup_.mappedBytes() + lowerPathLookup_.mappedBytes();
    m.pathIndexEntries = pathIndex_.size();
    for (const auto& [_, list] : pathIndexCollisions_) {
        m.pathIndexEntries += list.size();
    }
    m.pathIndexApproxBytes = pathHashMapBytes(pathIndex_, pathIndexCollisions_);
    m.pathLookupEntries = pathLookup_.size();
    m.pathLookupApproxBytes = pathLookup_.heapBytes();
    m.lowerPathLookupEntries = lowerPathLookup_.size();
    m.lowerPathLookupApproxBytes = lowerPathLookup_.heapBytes();
    for (const auto* index : {&nameTrigramIndex_, &pinyinInitialsTrigramIndex_, &pathTrigramIndex_}) {
        for (const auto& [_, list] : *index) m.mappedPostingBytes += list.mappedBytes();
    }
    for (const auto& [_, list] : cjkBigramIndex_) m.mappedPostingBytes += list.mappedBytes();
    m.nameTrigramEntries = nameTrigramIndex_.size();
    m.nameTrigramApproxBytes = trigramMapBytes(nameTrigramIndex_);
    m.nameTrigramPostingBytes = postingBytes(nameTrigramIndex_);
    m.pinyinTrigramEntries = pinyinInitialsTrigramIndex_.size();
    m.pinyinTrigramApproxBytes = trigramMapBytes(pinyinInitialsTrigramIndex_);
    m.pinyinTrigramPostingBytes = postingBytes(pinyinInitialsTrigramIndex_);
    m.pathTrigramEntries = pathTrigramIndex_.size();
    m.pathTrigramApproxBytes = trigramMapBytes(pathTrigramIndex_);
    m.pathTrigramPostingBytes = postingBytes(pathTrigramIndex_);
    m.pathIdxToRecordsBytes = pathIdxToRecords_.heapBytes();
    m.mappedPathLookupBytes += pathIdxToRecords_.mappedBytes();
    for (const auto& [_, list] : extensionIndex_) m.mappedPostingBytes += list.mappedBytes();
    m.extensionIndexEntries = extensionIndex_.size();
    m.extensionIndexApproxBytes = stringMapBytes(extensionIndex_);
    m.extensionIndexPostingBytes = postingBytes(extensionIndex_);
    m.cjkBigramEntries = cjkBigramIndex_.size();
    m.cjkBigramApproxBytes = dictionaryBytes(cjkBigramIndex_) + postingBytes(cjkBigramIndex_);
    m.cjkBigramPostingBytes = postingBytes(cjkBigramIndex_);

    m.totalApproxBytes =
        m.origNamePoolBytes + m.namePoolBytes + m.pinyinInitialsPoolBytes +
        m.pathPoolBytes + m.pathIndicesBytes + m.filenameScopeBytes +
        m.typesBytes + m.sizesBytes + m.modTimesBytes + m.inodesBytes +
        m.devIdsBytes + m.pathIndexApproxBytes + m.pathLookupApproxBytes +
        m.lowerPathLookupApproxBytes + m.nameTrigramApproxBytes +
        m.pinyinTrigramApproxBytes + m.pathTrigramApproxBytes +
        m.pathIdxToRecordsBytes + m.extensionIndexApproxBytes + m.extensionIndexPostingBytes +
        m.cjkBigramApproxBytes + m.cjkBigramPostingBytes;
    return m;
}

void SearchEngine::pushRecord(FileRecord&& rec) {
    types_.push_back(rec.type);
    sizes_.push_back(rec.size);
    modTimes_.push_back(static_cast<int64_t>(rec.modTime));
    inodes_.push_back(rec.inode);
    devIds_.push_back(rec.devId);
}

void SearchEngine::appendPinyinInitialsForRecordUnlocked(uint32_t idx, const std::string& name) {
    if (!options_.enablePinyinInitials) return;
    if (phase2Pending_.load(std::memory_order_acquire)) return;
    while (pinyinInitialsPool_.entryCount() < idx) {
        pinyinInitialsPool_.append("");
    }
    pinyinInitialsPool_.append(me::mandarinInitialsKey(name));
}

uint64_t SearchEngine::hashLowerFullPath(std::string_view lowerFullPath) {
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : lowerFullPath) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return hash;
}

bool SearchEngine::lowerFullPathMatchesRecordUnlocked(uint32_t idx,
                                                      const std::string& lowerFullPath) const {
    if (idx >= types_.size() || types_[idx] == 0) return false;
    std::string path = lowerPathStr(pathPool_, pathIndices_[idx]);
    auto name = namePool_.view(idx);
    std::string full = makeFullPath(path, name);
    return full == lowerFullPath;
}

uint32_t SearchEngine::findIndexForLowerPathUnlocked(const std::string& lowerFullPath) const {
    if (options_.enablePathIndex) {
        uint64_t hash = hashLowerFullPath(lowerFullPath);
        auto it = pathIndex_.find(hash);
        if (it != pathIndex_.end() &&
            lowerFullPathMatchesRecordUnlocked(it->second, lowerFullPath)) {
            return it->second;
        }
        auto collisionIt = pathIndexCollisions_.find(hash);
        if (collisionIt != pathIndexCollisions_.end()) {
            for (uint32_t idx : collisionIt->second) {
                if (lowerFullPathMatchesRecordUnlocked(idx, lowerFullPath)) return idx;
            }
        }
        return UINT32_MAX;
    }

    // The linear fallback is only needed when the path index is disabled.
    // Falling through here on an indexed miss makes bulk insertion O(n^2).
    for (uint32_t i = 0; i < types_.size(); i++) {
        if (types_[i] == 0) continue;
        std::string path = lowerPathStr(pathPool_, pathIndices_[i]);
        auto name = namePool_.view(i);
        std::string full = makeFullPath(path, name);
        if (full == lowerFullPath) return i;
    }
    return UINT32_MAX;
}

void SearchEngine::setPathIndexUnlocked(const std::string& lowerFullPath, uint32_t idx) {
    if (!options_.enablePathIndex) return;
    uint64_t hash = hashLowerFullPath(lowerFullPath);
    auto it = pathIndex_.find(hash);
    if (it == pathIndex_.end()) {
        pathIndex_[hash] = idx;
        return;
    }
    if (lowerFullPathMatchesRecordUnlocked(it->second, lowerFullPath)) {
        it->second = idx;
        return;
    }
    auto& collisions = pathIndexCollisions_[hash];
    for (uint32_t& existingIdx : collisions) {
        if (lowerFullPathMatchesRecordUnlocked(existingIdx, lowerFullPath)) {
            existingIdx = idx;
            return;
        }
    }
    collisions.push_back(idx);
}

void SearchEngine::erasePathIndexUnlocked(const std::string& lowerFullPath) {
    if (!options_.enablePathIndex) return;
    uint64_t hash = hashLowerFullPath(lowerFullPath);
    auto it = pathIndex_.find(hash);
    if (it != pathIndex_.end() &&
        lowerFullPathMatchesRecordUnlocked(it->second, lowerFullPath)) {
        pathIndex_.erase(it);
        auto collisionIt = pathIndexCollisions_.find(hash);
        if (collisionIt != pathIndexCollisions_.end() && !collisionIt->second.empty()) {
            pathIndex_[hash] = collisionIt->second.back();
            collisionIt->second.pop_back();
            if (collisionIt->second.empty()) pathIndexCollisions_.erase(collisionIt);
        }
        return;
    }
    auto collisionIt = pathIndexCollisions_.find(hash);
    if (collisionIt == pathIndexCollisions_.end()) return;
    auto& collisions = collisionIt->second;
    for (auto vit = collisions.begin(); vit != collisions.end(); ++vit) {
        if (lowerFullPathMatchesRecordUnlocked(*vit, lowerFullPath)) {
            collisions.erase(vit);
            if (collisions.empty()) pathIndexCollisions_.erase(collisionIt);
            return;
        }
    }
}

void SearchEngine::loadRecords(std::vector<FileRecord>&& records) {
    loadRecordSource(records.size(), [&](size_t i){ return std::move(records[i]); });
}
void SearchEngine::loadStoredRecords(DiskRecordStore&& records) {
    loadRecordSource(records.size(), [&](size_t i){ return records[i]; });
    records.clear();
}
void SearchEngine::loadRecordSource(size_t n, const std::function<FileRecord(size_t)>& read) {
    ScopedIndexBuildReclaim reclaim(n >= 100000);
    std::unique_lock lock(mutex_);
    types_.resize(n); sizes_.resize(n); modTimes_.resize(n); inodes_.resize(n); devIds_.resize(n);
    origNamePool_.clear(); namePool_.clear(); pathPool_.clear(); pathLookup_.clear(); lowerPathLookup_.clear();
    pathIndices_.resize(n);
    for(size_t i=0;i<n;++i) {
        auto record=read(i);
        types_[i]=record.type; sizes_[i]=record.size; modTimes_[i]=record.modTime;
        inodes_[i]=record.inode; devIds_[i]=record.devId;
        origNamePool_.append(record.name); namePool_.append(me::toLower(record.name));
        pathIndices_[i]=internPath(record.path);
    }
    uint32_t actualLive = 0;
    pathIndex_.clear();
    pathIndexCollisions_.clear();
    if (options_.enablePathIndex) {
        pathIndex_.reserve(n);
        for (size_t i = 0; i < n; i++) {
            if (types_[i] == 0) continue;
            setPathIndexUnlocked(makeFullPath(lowerPathStr(pathPool_,pathIndices_[i]),namePool_.view(i)), static_cast<uint32_t>(i));
        }

        // Tombstone orphaned duplicates: records not in pathIndex_ as winners
        std::vector<bool> isWinner(n, false);
        for (const auto& [_, idx] : pathIndex_) {
            isWinner[idx] = true;
        }
        for (const auto& [_, list] : pathIndexCollisions_) {
            for (uint32_t idx : list) isWinner[idx] = true;
        }
        for (size_t i = 0; i < n; i++) {
            if (types_[i] == 0) continue;
            if (isWinner[i]) {
                actualLive++;
            } else {
                tombstoneAt(static_cast<uint32_t>(i));
            }
        }
    } else {
        for (size_t i = 0; i < n; i++) {
            if (types_[i] != 0) actualLive++;
        }
    }

    // Build trigram index for fast filename search
    if (options_.enablePinyinInitials) buildPinyinInitialsPoolFromOrigNames();
    else pinyinInitialsPool_.clear();
    buildTrigramIndex();
    if (options_.enablePinyinInitials) buildPinyinInitialsIndex();
    else pinyinInitialsTrigramIndex_.clear();
    // Build path trigram index for fast path-only search
    if (options_.enablePathTrigramIndex) {
        buildPathTrigramIndex();
        rebuildPathIdxToRecords();
    } else {
        pathTrigramIndex_.clear();
        pathIdxToRecords_.clear();
    }
    // Build extension index for fast ext: filter queries
    rebuildFilenameScopeUnlocked();
    flushMappedStorageUnlocked();
    buildExtensionIndex();
    cjkBigramIndex_ = buildCJKBigramIndexFromData(types_, namePool_, options_.enableDiskBackedPostings);
    rebuildRecentCache();

    liveCount_.store(actualLive, std::memory_order_relaxed);

    // Initialize dirty page bitmap (no pages dirty after initial load)
    uint32_t pageCount = (static_cast<uint32_t>(n) + kRecordsPerPage - 1) / kRecordsPerPage;
    dirtyPages_.assign(pageCount, false);
    fullRewriteGeneration_.store(0, std::memory_order_relaxed);
    acknowledgedRewriteGeneration_.store(0, std::memory_order_relaxed);
    noteIndexMutationUnlocked(true);
}

void SearchEngine::loadRecordsV5(std::vector<FileRecord>&& records,
                                  std::vector<std::string>&& lowerNames,
                                  DiskVector<uint32_t>&& pathIndices,
                                  StringPool&& pathDict,
                                  StringPool&& lowerPathDict) {
    std::unique_lock lock(mutex_);

    const size_t n = records.size();

    // Build SoA columns from incoming records
    types_.resize(n);
    sizes_.resize(n);
    modTimes_.resize(n);
    inodes_.resize(n);
    devIds_.resize(n);
    for (size_t i = 0; i < n; i++) {
        types_[i] = records[i].type;
        sizes_[i] = records[i].size;
        modTimes_[i] = static_cast<int64_t>(records[i].modTime);
        inodes_[i] = records[i].inode;
        devIds_[i] = records[i].devId;
    }

    // Build origNamePool_ from original-case names (for v6 persistence)
    {
        std::vector<std::string> origNames(n);
        for (size_t i = 0; i < n; i++) {
            origNames[i] = records[i].name;
        }
        origNamePool_.loadBulk(origNames);
    }

    // Install pre-lowered names directly into namePool_ (skip parallel toLower)
    namePool_.loadBulk(lowerNames);

    // Install pre-built path dictionaries (skip path dedup + internPath loop)
    pathPool_ = std::move(pathDict);
    (void)lowerPathDict; // lowerPathPool_ eliminated -- compute on-the-fly
    pathIndices_ = std::move(pathIndices);

    // Rebuild pathLookup_ and lowerPathLookup_ from pathPool_ entries
    pathLookup_.clear();
    lowerPathLookup_.clear();
    pathLookup_.reserve(pathPool_.entryCount());
    lowerPathLookup_.reserve(pathPool_.entryCount());
    for (uint32_t i = 0; i < pathPool_.entryCount(); i++) {
        if (pathPool_.isLive(i)) {
            pathLookup_[pathPool_.str(i)] = i;
            lowerPathLookup_[lowerPathStr(pathPool_, i)] = i;
        }
    }

    // Build pathIndex_ (lowercase full path -> record index)
    unsigned numThreads = std::thread::hardware_concurrency();
    if (numThreads < 1) numThreads = 1;
    if (numThreads > 32) numThreads = 32;
    size_t chunkSize = (n + numThreads - 1) / numThreads;
    std::vector<std::string> loweredPaths(n);
    {
        std::vector<std::thread> pathThreads;
        pathThreads.reserve(numThreads);
        for (unsigned t = 0; t < numThreads; t++) {
            size_t start = t * chunkSize;
            size_t end = std::min(start + chunkSize, n);
            if (start >= end) break;
            pathThreads.emplace_back([this, &loweredPaths, start, end] {
                for (size_t i = start; i < end; i++) {
                    uint32_t idx = static_cast<uint32_t>(i);
                    loweredPaths[i] = makeFullPath(lowerPathStr(pathPool_, pathIndices_[idx]),
                                                   namePool_.view(idx));
                }
            });
        }
        for (auto& th : pathThreads) th.join();
    }
    uint32_t actualLive = 0;
    pathIndex_.clear();
    pathIndexCollisions_.clear();
    if (options_.enablePathIndex) {
        pathIndex_.reserve(n);
        for (size_t i = 0; i < n; i++) {
            if (types_[i] == 0) continue;
            setPathIndexUnlocked(loweredPaths[i], static_cast<uint32_t>(i));
        }

        // Tombstone orphaned duplicates
        std::vector<bool> isWinner(n, false);
        for (const auto& [_, idx] : pathIndex_) {
            isWinner[idx] = true;
        }
        for (const auto& [_, list] : pathIndexCollisions_) {
            for (uint32_t idx : list) isWinner[idx] = true;
        }
        for (size_t i = 0; i < n; i++) {
            if (types_[i] == 0) continue;
            if (isWinner[i]) {
                actualLive++;
            } else {
                tombstoneAt(static_cast<uint32_t>(i));
            }
        }
    } else {
        for (size_t i = 0; i < n; i++) {
            if (types_[i] != 0) actualLive++;
        }
    }

    // Build trigram index for fast filename search
    buildTrigramIndex();
    if (options_.enablePinyinInitials) {
        buildPinyinInitialsPoolFromOrigNames();
        buildPinyinInitialsIndex();
    } else {
        pinyinInitialsPool_.clear();
        pinyinInitialsTrigramIndex_.clear();
    }
    if (options_.enablePathTrigramIndex) {
        buildPathTrigramIndex();
        rebuildPathIdxToRecords();
    } else {
        pathTrigramIndex_.clear();
        pathIdxToRecords_.clear();
    }
    rebuildFilenameScopeUnlocked();
    flushMappedStorageUnlocked();
    buildExtensionIndex();
    cjkBigramIndex_ = buildCJKBigramIndexFromData(types_, namePool_, options_.enableDiskBackedPostings);
    rebuildRecentCache();

    liveCount_.store(actualLive, std::memory_order_relaxed);

    // Initialize dirty page bitmap
    uint32_t pageCount = (static_cast<uint32_t>(n) + kRecordsPerPage - 1) / kRecordsPerPage;
    dirtyPages_.assign(pageCount, false);
    fullRewriteGeneration_.store(0, std::memory_order_relaxed);
    acknowledgedRewriteGeneration_.store(0, std::memory_order_relaxed);
    noteIndexMutationUnlocked(true);
}

FileRecord SearchEngine::getRecord(uint32_t index) const {
    std::shared_lock lock(mutex_);
    if (index >= types_.size()) return {};
    FileRecord r;
    r.type = types_[index];
    if (r.type == 0) return r;
    r.name = origNamePool_.str(index);
    r.path = pathPool_.str(pathIndices_[index]);
    r.size = sizes_[index];
    r.modTime = static_cast<time_t>(modTimes_[index]);
    r.inode = inodes_[index];
    r.devId = devIds_[index];
    return r;
}

uint32_t SearchEngine::recordCount() const {
    std::shared_lock lock(mutex_);
    return static_cast<uint32_t>(types_.size());
}

uint32_t SearchEngine::addRecord(FileRecord&& record) {
    std::unique_lock lock(mutex_);

    uint32_t idx = static_cast<uint32_t>(types_.size());
    std::string fullPath = makeFullPath(record.path, record.name);
    std::string lowerFull = me::toLower(fullPath);
    std::string lower = me::toLower(record.name);

    appendWALUnlocked(WALOp::Add, fullPath, record);

    // Tombstone existing record at same path to prevent orphaned duplicates
    uint32_t oldIdx = findIndexForLowerPathUnlocked(lowerFull);
    if (oldIdx != UINT32_MAX) {
        time_t oldModTime = static_cast<time_t>(modTimes_[oldIdx]);
        removeTrigramsForRecord(oldIdx);
        removePinyinInitialsForRecord(oldIdx);
        removePathTrigramsForRecord(oldIdx);
        removeExtensionForRecord(oldIdx);
        removeCJKBigramsForRecord(oldIdx, namePool_.data(oldIdx), namePool_.length(oldIdx));
        erasePathIndexUnlocked(lowerFull);
        tombstoneAt(oldIdx);
        liveCount_.fetch_sub(1, std::memory_order_relaxed);
        removeFromRecentCache(oldIdx, oldModTime);
    }

    // Intern path before moving record
    uint32_t pIdx = internPath(record.path);
    if (!phase2Pending_.load(std::memory_order_acquire) &&
        pIdx >= pathIdxToRecords_.size()) {
        ensurePathTrigramsForPathIdx(pIdx);
    }
    record.path.clear();
    record.path.shrink_to_fit();

    origNamePool_.append(record.name);
    appendPinyinInitialsForRecordUnlocked(idx, record.name);
    pushRecord(std::move(record));
    uint32_t nameIdx = namePool_.append(lower);
    (void)nameIdx; // nameIdx == idx since namePool_ grows in lockstep
    appendRecordPathUnlocked(pIdx);
    setPathIndexUnlocked(lowerFull, idx);

    if (!phase2Pending_.load(std::memory_order_acquire)) {
        addTrigramsForRecord(idx, namePool_.data(idx), namePool_.length(idx));
        addPinyinInitialsForRecord(idx);
        addPathTrigramsForRecord(idx);
        addExtensionForRecord(idx);
        addCJKBigramsForRecord(idx, namePool_.data(idx), namePool_.length(idx));
    }

    // Dirty page tracking
    if (idx / kRecordsPerPage >= dirtyPages_.size()) {
        dirtyPages_.resize(idx / kRecordsPerPage + 1, false);
    }
    markPageDirty(idx);

    liveCount_.fetch_add(1, std::memory_order_relaxed);
    addToRecentCache(idx, static_cast<time_t>(modTimes_[idx]));
    noteIndexMutationUnlocked();

    return idx;
}

bool SearchEngine::removeByPathUnlocked(const std::string& fullPath) {
    std::string lowerFull = me::toLower(fullPath);
    uint32_t idx = findIndexForLowerPathUnlocked(lowerFull);
    if (idx == UINT32_MAX) return false;

    appendWALUnlocked(WALOp::Remove, fullPath);

    time_t oldModTime = static_cast<time_t>(modTimes_[idx]);
    removeTrigramsForRecord(idx);
    removePinyinInitialsForRecord(idx);
    removePathTrigramsForRecord(idx);
    removeExtensionForRecord(idx);
    removeCJKBigramsForRecord(idx, namePool_.data(idx), namePool_.length(idx));
    erasePathIndexUnlocked(lowerFull);
    tombstoneAt(idx);

    liveCount_.fetch_sub(1, std::memory_order_relaxed);
    removeFromRecentCache(idx, oldModTime);
    noteIndexMutationUnlocked();

    return true;
}

bool SearchEngine::removeByPath(const std::string& fullPath) {
    std::unique_lock lock(mutex_);
    return removeByPathUnlocked(fullPath);
}

uint32_t SearchEngine::removeByPathPrefix(const std::string& pathPrefix) {
    return removeByPathPrefixCollectingIndices(pathPrefix, nullptr);
}

DiskVector<uint32_t> SearchEngine::prefixRecordCandidatesUnlocked(
        const std::string& lowerPrefix) const {
    auto canonicalPrefix = me::normalizeNFC(lowerPrefix);
    while (canonicalPrefix.size() > 1 && canonicalPrefix.back() == '/') canonicalPrefix.pop_back();
    auto fullScan = [&] {
        DiskVector<uint32_t> result;
        for (uint32_t idx = 0; idx < types_.size(); ++idx) {
            if (types_[idx] == 0) continue;
            std::string fullPath = makeFullPath(
                lowerPathStr(pathPool_, pathIndices_[idx]), namePool_.view(idx));
            fullPath = me::normalizeNFC(fullPath);
            if (fullPath.size() >= canonicalPrefix.size() &&
                fullPath.compare(0, canonicalPrefix.size(), canonicalPrefix) == 0 &&
                (canonicalPrefix == "/" || fullPath.size() == canonicalPrefix.size() ||
                 fullPath[canonicalPrefix.size()] == '/')) {
                result.push_back(idx);
            }
        }
        return result;
    };

    const bool nonAscii = std::any_of(lowerPrefix.begin(), lowerPrefix.end(),
        [](unsigned char c) { return c >= 128; });
    if (!options_.enablePathTrigramIndex || lowerPrefix.size() < 3 ||
        pathTrigramIndex_.empty() ||
        phase2Pending_.load(std::memory_order_acquire) ||
        pathIdxToRecords_.size() < pathPool_.entryCount()) {
        return fullScan();
    }

    if (nonAscii) {
        // Inspect unique parent paths, not every file. Unlike probing just NFC
        // and NFD trigrams this also handles mixed normalization in one path.
        DiskVector<uint32_t> result;
        const auto slash = canonicalPrefix.rfind('/');
        const auto parent = slash == 0 ? std::string("/") : canonicalPrefix.substr(0, slash);
        for (uint32_t pi = 0; pi < pathPool_.entryCount(); ++pi) {
            if (pi >= pathIdxToRecords_.size() || pathIdxToRecords_[pi].empty()) continue;
            const auto directory = me::normalizeNFC(lowerPathStr(pathPool_, pi));
            const bool inside = directory.size() >= canonicalPrefix.size() &&
                directory.compare(0, canonicalPrefix.size(), canonicalPrefix) == 0 &&
                (directory.size() == canonicalPrefix.size() || directory[canonicalPrefix.size()] == '/');
            const auto& records = pathIdxToRecords_[pi];
            if (inside) {
                for (uint32_t idx : records) if (types_[idx] != 0) result.push_back(idx);
            } else if (directory == parent) {
                // The subtree root itself is stored under its parent directory.
                for (uint32_t idx : records) {
                    if (types_[idx] == 0) continue;
                    const auto path = me::normalizeNFC(makeFullPath(directory, namePool_.view(idx)));
                    if (path == canonicalPrefix) result.push_back(idx);
                }
            }
        }
        return result;
    }

    bool allFound = false;
    auto pathCandidates = intersectPostingLists(pathTrigramIndex_, lowerPrefix, allFound);
    if (!allFound) return fullScan();
    DiskVector<uint32_t> result;
    if (allFound) {
        for (uint32_t pathIdx : pathCandidates) {
            if (pathIdx >= pathIdxToRecords_.size()) continue;
            std::string lowerPath = lowerPathStr(pathPool_, pathIdx);
            if (lowerPath.size() < lowerPrefix.size() ||
                lowerPath.compare(0, lowerPrefix.size(), lowerPrefix) != 0 ||
                (lowerPath.size() != lowerPrefix.size() &&
                 lowerPath[lowerPrefix.size()] != '/')) {
                continue;
            }
            const auto& records = pathIdxToRecords_[pathIdx];
            result.insert(result.end(), records.begin(), records.end());
        }
    }

    // Preserve the existing behavior where a prefix may name one exact record,
    // whose parent directory does not itself contain all prefix trigrams.
    uint32_t exactIdx = findIndexForLowerPathUnlocked(lowerPrefix);
    if (exactIdx != UINT32_MAX && exactIdx < types_.size() && types_[exactIdx] != 0) {
        result.push_back(exactIdx);
    }
    if (result.size() > 1) {
        std::sort(result.begin(), result.end());
        auto last = std::unique(result.begin(), result.end());
        result.resize(static_cast<size_t>(last - result.begin()));
    }
    return result;
}

uint32_t SearchEngine::removeByPathPrefixCollectingIndices(const std::string& pathPrefix,
                                                           std::vector<uint32_t>* removedIndices) {
    std::unique_lock lock(mutex_);

    std::string lowerPrefix = me::toLower(pathPrefix);
    uint32_t removed = 0;
    auto removeIdx = [&](uint32_t idx, const std::string& lowerFullPath) {
        if (removedIndices) {
            removedIndices->push_back(idx);
        }
        if (wal_) {
            std::string fullPath = makeFullPath(pathPool_.str(pathIndices_[idx]), origNamePool_.str(idx));
            appendWALUnlocked(WALOp::Remove, fullPath);
        }
        time_t oldModTime = static_cast<time_t>(modTimes_[idx]);
        removeTrigramsForRecord(idx);
        removePinyinInitialsForRecord(idx);
        removePathTrigramsForRecord(idx);
        removeExtensionForRecord(idx);
        removeCJKBigramsForRecord(idx, namePool_.data(idx), namePool_.length(idx));
        erasePathIndexUnlocked(lowerFullPath);
        tombstoneAt(idx);
        liveCount_.fetch_sub(1, std::memory_order_relaxed);
        removeFromRecentCache(idx, oldModTime);
        removed++;
    };

    auto candidates = prefixRecordCandidatesUnlocked(lowerPrefix);
    for (uint32_t idx : candidates) {
        std::string path = makeFullPath(lowerPathStr(pathPool_, pathIndices_[idx]), namePool_.view(idx));
        removeIdx(idx, path);
    }

    if (removed > 0) { noteIndexMutationUnlocked(); maybeRepackPostingsUnlocked(true); }
    return removed;
}

uint32_t SearchEngine::batchRescanPrefix(const std::string& prefix, std::vector<FileRecord>&& records) {
    return rescanRecordSource(prefix,records.size(),[&](size_t i){return std::move(records[i]);});
}
uint32_t SearchEngine::batchRescanStoredPrefix(const std::string& prefix, DiskRecordStore&& records) {
    return rescanRecordSource(prefix,records.size(),[&](size_t i){return records[i];});
}
uint32_t SearchEngine::rescanRecordSource(const std::string& pathPrefix, size_t count,
                                         const std::function<FileRecord(size_t)>& read) {
    std::unique_lock lock(mutex_);

    // ── Phase 1: Tombstone old records matching prefix ──
    // Remove trigrams incrementally for each tombstoned record.
    std::string lowerPrefix = me::toLower(pathPrefix);
    LOG_INFO("SearchEngine", "batchRescanPrefix: prefix='" << pathPrefix
             << "' lowerPrefix='" << lowerPrefix
             << "' totalRecords=" << types_.size()
             << " freshRecords=" << count);
    uint32_t removed = 0;
    auto removeIdx = [&](uint32_t idx, const std::string& lowerFullPath) {
        if (removed < 3) {
            LOG_DEBUG("SearchEngine", "batchRescanPrefix: removing idx=" << idx
                     << " path='" << lowerFullPath << "'");
        }
        if (wal_) {
            std::string fullPath = makeFullPath(pathPool_.str(pathIndices_[idx]), origNamePool_.str(idx));
            appendWALUnlocked(WALOp::Remove, fullPath);
        }
        removeTrigramsForRecord(idx);
        removePinyinInitialsForRecord(idx);
        removePathTrigramsForRecord(idx);
        removeExtensionForRecord(idx);
        removeCJKBigramsForRecord(idx, namePool_.data(idx), namePool_.length(idx));
        erasePathIndexUnlocked(lowerFullPath);
        tombstoneAt(idx);
        liveCount_.fetch_sub(1, std::memory_order_relaxed);
        removed++;
        maybeRepackPostingsUnlocked();
    };

    auto candidates = prefixRecordCandidatesUnlocked(lowerPrefix);
    for (uint32_t idx : candidates) {
        std::string path = makeFullPath(lowerPathStr(pathPool_, pathIndices_[idx]), namePool_.view(idx));
        removeIdx(idx, path);
    }
    LOG_INFO("SearchEngine", "batchRescanPrefix: candidates=" << candidates.size()
             << " removed=" << removed);

    // ── Phase 2: Add fresh records with incremental trigram insertion ──
    for (size_t row=0;row<count;++row) {
        auto record=read(row);
        uint32_t newIdx = static_cast<uint32_t>(types_.size());
        std::string fullPath = makeFullPath(record.path, record.name);
        std::string lower = me::toLower(record.name);

        appendWALUnlocked(WALOp::Update, fullPath, record);

        uint32_t pIdx = internPath(record.path);
        if (!phase2Pending_.load(std::memory_order_acquire) &&
            pIdx >= pathIdxToRecords_.size()) {
            ensurePathTrigramsForPathIdx(pIdx);
        }
        record.path.clear();
        record.path.shrink_to_fit();

        origNamePool_.append(record.name);
        appendPinyinInitialsForRecordUnlocked(newIdx, record.name);
        pushRecord(std::move(record));
        namePool_.append(lower);
        appendRecordPathUnlocked(pIdx);
        setPathIndexUnlocked(me::toLower(fullPath), newIdx);
        if (!phase2Pending_.load(std::memory_order_acquire)) {
            addTrigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
            addPinyinInitialsForRecord(newIdx);
            addPathTrigramsForRecord(newIdx);
            addExtensionForRecord(newIdx);
            addCJKBigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
        }
        if (newIdx / kRecordsPerPage >= dirtyPages_.size()) {
            dirtyPages_.resize(newIdx / kRecordsPerPage + 1, false);
        }
        markPageDirty(newIdx);
        liveCount_.fetch_add(1, std::memory_order_relaxed);
        maybeRepackPostingsUnlocked();
    }

    // ── Phase 3: Rebuild recent cache ──
    rebuildRecentCache();
    noteIndexMutationUnlocked();
    maybeRepackPostingsUnlocked(true);

    return removed;
}

// Adapt upstream differential reconciliation to bounded disk
// staging. Unchanged paths keep IDs and postings; whole-prefix replacement
// remains available through batchRescanPrefix for its existing callers.
DiskVector<uint32_t> SearchEngine::reconcileStoredPrefix(const std::string& prefix,
                                                       const DiskRecordStore& records,
        const std::vector<std::string>& unavailableRoots, DiskStringMap* forceReads,
        const std::function<void()>& beforeInvalidation) {
    std::unique_lock lock(mutex_);
    auto key=[](const std::string& path){return me::normalizeNFC(me::toLower(path));};
    // A fresh path starts without an old ID. Fill its value in place when the
    // old index contains a canonically equivalent spelling.
    DiskStringMap freshPaths;
    freshPaths.reserve(records.size());
    for (auto record : records) freshPaths[key(makeFullPath(record.path, record.name))] = UINT32_MAX;
    freshPaths.flush();
    std::vector<std::string> unavailable;
    for (const auto& root : unavailableRoots) unavailable.push_back(key(root));
    DiskVector<uint32_t> invalidated;
    auto invalidate = [&](uint32_t index) {
        if (invalidated.empty() && beforeInvalidation) beforeInvalidation();
        invalidated.push_back(index);
    };
    bool changed=false;
    for(uint32_t index:prefixRecordCandidatesUnlocked(me::toLower(prefix))) {
        auto full = makeFullPath(pathPool_.view(pathIndices_[index]), origNamePool_.view(index));
        auto canonical = key(full);
        if (auto* oldIndex = freshPaths.findValue(canonical)) {
            *oldIndex = index;
            continue;
        }
        if (std::any_of(unavailable.begin(), unavailable.end(), [&](const auto& root) {
            return PathUtils::pathContainsOrEquals(root, canonical);
        })) continue;
        invalidate(index);removeByPathUnlocked(full);changed=true;
        maybeRepackPostingsUnlocked();
    }
    freshPaths.flush();
    auto sameSpelling = [](std::string_view stored, const std::string& scanned) {
        return stored == scanned || me::normalizeNFC(std::string(stored)) == me::normalizeNFC(scanned);
    };
    for(auto record:records) {
        auto full=makeFullPath(record.path,record.name);
        uint32_t index=findIndexForLowerPathUnlocked(me::toLower(full));
        if(index==UINT32_MAX) {
            auto found = freshPaths.find(key(full));
            if (found != freshPaths.end()) index = found->second;
        }
        if(index!=UINT32_MAX && index<types_.size() && types_[index]) {
            if(types_[index]==record.type && sizes_[index]==record.size && modTimes_[index]==record.modTime &&
               inodes_[index]==record.inode && devIds_[index]==record.devId &&
               sameSpelling(origNamePool_.view(index), record.name) &&
               sameSpelling(pathPool_.view(pathIndices_[index]), record.path)) continue;
            if (forceReads && updateRegularFileMetadataUnlocked(index, full, record)) {
                (*forceReads)[full] = 1;
                changed = true;
                continue;
            }
            invalidate(index);
            const auto previous = makeFullPath(pathPool_.view(pathIndices_[index]), origNamePool_.view(index));
            if (me::toLower(previous) != me::toLower(full)) removeByPathUnlocked(previous);
        }
        updateByPathUnlocked(full,std::move(record));changed=true;
        maybeRepackPostingsUnlocked();
    }
    if(changed){noteIndexMutationUnlocked();maybeRepackPostingsUnlocked(true);flushMappedStorageUnlocked();}
    invalidated.flush();return invalidated;
}

bool SearchEngine::updateRegularFileMetadataUnlocked(uint32_t index, const std::string& path,
                                                     const FileRecord& updated) {
    if (index == UINT32_MAX || types_[index] != 1 || updated.type != 1 ||
        origNamePool_.view(index) != updated.name ||
        pathPool_.view(pathIndices_[index]) != updated.path) {
        return false;
    }

    if (sizes_[index] == updated.size && modTimes_[index] == updated.modTime &&
        inodes_[index] == updated.inode && devIds_[index] == updated.devId) {
        return true;
    }
    appendWALUnlocked(WALOp::Update, path, updated);
    const auto previousModTime = modTimes_[index];
    sizes_[index] = updated.size;
    modTimes_[index] = updated.modTime;
    inodes_[index] = updated.inode;
    devIds_[index] = updated.devId;
    if (previousModTime != updated.modTime) {
        removeFromRecentCache(index, static_cast<time_t>(previousModTime));
        addToRecentCache(index, updated.modTime);
    }
    markPageDirty(index);
    noteIndexMutationUnlocked();
    return true;
}

void SearchEngine::updateByPathUnlocked(const std::string& fullPath, FileRecord&& updated) {
    appendWALUnlocked(WALOp::Update, fullPath, updated);

    // Remove old record if exists (case-insensitive lookup)
    std::string lowerFull = me::toLower(fullPath);
    uint32_t idx = findIndexForLowerPathUnlocked(lowerFull);
    if (idx != UINT32_MAX) {
        time_t oldModTime = static_cast<time_t>(modTimes_[idx]);
        // Clean up trigram index (must happen before tombstoning namePool_)
        removeTrigramsForRecord(idx);
        removePinyinInitialsForRecord(idx);
        removePathTrigramsForRecord(idx);
        removeExtensionForRecord(idx);
        removeCJKBigramsForRecord(idx, namePool_.data(idx), namePool_.length(idx));
        erasePathIndexUnlocked(lowerFull);
        tombstoneAt(idx);
        liveCount_.fetch_sub(1, std::memory_order_relaxed);
        removeFromRecentCache(idx, oldModTime);
    }

    // Add new record
    uint32_t newIdx = static_cast<uint32_t>(types_.size());
    std::string newFullPath = makeFullPath(updated.path, updated.name);
    std::string lower = me::toLower(updated.name);

    // Intern path before moving record
    uint32_t pIdx = internPath(updated.path);
    if (!phase2Pending_.load(std::memory_order_acquire) &&
        pIdx >= pathIdxToRecords_.size()) {
        ensurePathTrigramsForPathIdx(pIdx);
    }
    updated.path.clear();
    updated.path.shrink_to_fit();

    origNamePool_.append(updated.name);
    appendPinyinInitialsForRecordUnlocked(newIdx, updated.name);
    pushRecord(std::move(updated));
    namePool_.append(lower);
    appendRecordPathUnlocked(pIdx);
    setPathIndexUnlocked(me::toLower(newFullPath), newIdx);
    if (!phase2Pending_.load(std::memory_order_acquire)) {
        addTrigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
        addPinyinInitialsForRecord(newIdx);
        addPathTrigramsForRecord(newIdx);
        addExtensionForRecord(newIdx);
        addCJKBigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
    }
    if (newIdx / kRecordsPerPage >= dirtyPages_.size()) {
        dirtyPages_.resize(newIdx / kRecordsPerPage + 1, false);
    }
    markPageDirty(newIdx);
    liveCount_.fetch_add(1, std::memory_order_relaxed);
    addToRecentCache(newIdx, static_cast<time_t>(modTimes_[newIdx]));
    noteIndexMutationUnlocked();
}

void SearchEngine::updateByPath(const std::string& fullPath, FileRecord&& updated) {
    std::unique_lock lock(mutex_);
    updateByPathUnlocked(fullPath, std::move(updated));
}

void SearchEngine::batchMutate(std::vector<MutationOp>&& ops) {
    if (ops.empty()) return;

    // Apply mutations in chunks, releasing mutex_ between chunks so concurrent
    // searches aren't blocked for the whole batch during FSEvents storms. Each
    // op is self-contained, so chunk boundaries stay consistent. 300 keeps the
    // per-chunk lock hold in the sub-millisecond range while bounding the
    // re-lock overhead to a fraction of a percent of total batch time.
    constexpr size_t kChunkSize = 300;
    const size_t total = ops.size();

    for (size_t offset = 0; offset < total; offset += kChunkSize) {
        const size_t end = std::min(offset + kChunkSize, total);
        std::unique_lock lock(mutex_);
        for (size_t i = offset; i < end; ++i) {
            auto& op = ops[i];
            if (op.type == MutationOp::REMOVE) {
                removeByPathUnlocked(op.path);
            } else {
                if (op.retainRegularFileId &&
                    updateRegularFileMetadataUnlocked(
                        findIndexForLowerPathUnlocked(me::toLower(op.path)), op.path, op.record)) {
                    continue;
                }
                updateByPathUnlocked(op.path, std::move(op.record));
            }
        }
    }
}

DiskHashMap<uint32_t, uint32_t> SearchEngine::compactRecords() {
    ScopedIndexBuildReclaim reclaim(liveCount_.load(std::memory_order_relaxed) >= 100000);
    // ── Phase 1: Snapshot under shared_lock ──
    // Queries continue unblocked during snapshot copy.
    DiskVector<uint8_t> snapTypes;
    DiskVector<uint64_t> snapSizes;
    DiskVector<int64_t> snapModTimes;
    DiskVector<uint64_t> snapInodes;
    DiskVector<int32_t> snapDevIds;
    StringPool snapNamePool;
    StringPool snapOrigNamePool;
    DiskVector<uint32_t> snapPathIndices;
    StringPool snapPathPool;
    uint32_t snapSize;
    {
        std::shared_lock lock(mutex_);
        uint32_t live = liveCount_.load(std::memory_order_relaxed);
        if (live == types_.size()) return {}; // nothing to compact
        snapTypes = types_;
        snapSizes = sizes_;
        snapModTimes = modTimes_;
        snapInodes = inodes_;
        snapDevIds = devIds_;
        snapNamePool = namePool_;
        snapOrigNamePool = origNamePool_;
        snapPathIndices = pathIndices_;
        snapPathPool = pathPool_;
        snapSize = static_cast<uint32_t>(types_.size());
    }

    LOG_INFO("SearchEngine", "COW compaction Phase 2: building compacted data from "
             << snapSize << " records");

    // ── Phase 2: Build compacted data (no lock held) ──
    // Mutations (addRecord/removeByPath/updateByPath/batchRescanPrefix) continue
    // on the live data; they will be replayed in Phase 3.
    DiskHashMap<uint32_t, uint32_t> remap;
    remap.reserve(snapSize);
    DiskStringMap snapshotWinners;
    if (options_.enablePathIndex) {
        snapshotWinners.reserve(snapSize);
        for (size_t i = 0; i < snapSize; i++) {
            if (snapTypes[i] == 0) continue;
            std::string fullPathLower = me::toLower(
                makeFullPath(snapPathPool.view(snapPathIndices[i]), snapOrigNamePool.view(i)));
            snapshotWinners[std::move(fullPathLower)] = static_cast<uint32_t>(i);
        }
    }

    DiskVector<uint8_t> cdTypes;
    DiskVector<uint64_t> cdSizes;
    DiskVector<int64_t> cdModTimes;
    DiskVector<uint64_t> cdInodes;
    DiskVector<int32_t> cdDevIds;
    cdTypes.reserve(snapSize);
    cdSizes.reserve(snapSize);
    cdModTimes.reserve(snapSize);
    cdInodes.reserve(snapSize);
    cdDevIds.reserve(snapSize);
    StringPool cdNamePool;
    StringPool cdOrigNamePool;
    StringPool cdPinyinInitialsPool;
    DiskVector<uint32_t> cdPathIndices;
    cdPathIndices.reserve(snapSize);
    StringPool cdPathPool;
    DiskStringMap cdPathLookup;
    DiskStringMap cdLowerPathLookup;
    DiskHashMap<uint64_t, uint32_t> cdPathIndex;
    std::unordered_map<uint64_t, std::vector<uint32_t>> cdPathIndexCollisions;
    if (options_.enablePathIndex) cdPathIndex.reserve(snapSize);

    for (size_t i = 0; i < snapSize; i++) {
        if (snapTypes[i] == 0) continue;
        // Skip orphaned duplicates when the full-path index is available.
        std::string origPath = snapPathPool.str(snapPathIndices[i]);
        std::string snapName = snapOrigNamePool.str(i);
        std::string fullPathLower = me::toLower(makeFullPath(origPath, snapName));
        if (options_.enablePathIndex) {
            auto winnerIt = snapshotWinners.find(fullPathLower);
            if (winnerIt == snapshotWinners.end() || winnerIt->second != static_cast<uint32_t>(i)) continue;
        }
        uint32_t newIdx = static_cast<uint32_t>(cdTypes.size());
        remap[static_cast<uint32_t>(i)] = newIdx;
        // Intern path into compacted pool
        uint32_t newPIdx;
        auto cdPlIt = cdPathLookup.find(origPath);
        if (cdPlIt != cdPathLookup.end()) {
            newPIdx = cdPlIt->second;
        } else {
            newPIdx = cdPathPool.append(origPath);
            cdPathLookup[origPath] = newPIdx;
            cdLowerPathLookup[me::toLower(origPath)] = newPIdx;
        }
        if (options_.enablePathIndex) {
            uint64_t hash = hashLowerFullPath(fullPathLower);
            auto existing = cdPathIndex.find(hash);
            if (existing == cdPathIndex.end()) {
                cdPathIndex[hash] = newIdx;
            } else {
                // Compaction visits records in index order, so exact duplicate paths
                // should keep the last record while true hash collisions go to overflow.
                uint32_t existingIdx = existing->second;
                std::string existingPath = makeFullPath(lowerPathStr(cdPathPool, cdPathIndices[existingIdx]),
                                                        cdNamePool.view(existingIdx));
                if (existingPath == fullPathLower) {
                    existing->second = newIdx;
                } else {
                    auto& collisions = cdPathIndexCollisions[hash];
                    bool replaced = false;
                    for (uint32_t& collisionIdx : collisions) {
                        std::string collisionPath = makeFullPath(lowerPathStr(cdPathPool, cdPathIndices[collisionIdx]),
                                                                 cdNamePool.view(collisionIdx));
                        if (collisionPath == fullPathLower) {
                            collisionIdx = newIdx;
                            replaced = true;
                            break;
                        }
                    }
                    if (!replaced) collisions.push_back(newIdx);
                }
            }
        }
        // Copy name from snapshot pool into compacted pool
        cdOrigNamePool.append(snapOrigNamePool.data(i), snapOrigNamePool.length(i));
        cdNamePool.append(snapNamePool.data(i), snapNamePool.length(i));
        if (options_.enablePinyinInitials) {
            cdPinyinInitialsPool.append(me::mandarinInitialsKey(snapName));
        }
        cdPathIndices.push_back(newPIdx);
        cdTypes.push_back(snapTypes[i]);
        cdSizes.push_back(snapSizes[i]);
        cdModTimes.push_back(snapModTimes[i]);
        cdInodes.push_back(snapInodes[i]);
        cdDevIds.push_back(snapDevIds[i]);
    }
    uint32_t cdLiveCount = static_cast<uint32_t>(cdTypes.size());

    // Build trigram index, path trigram index, extension index, and recent cache outside any lock
    auto cdTrigramIndex = buildTrigramIndexFromData(cdTypes, cdNamePool, options_.enableDiskBackedPostings);
    PostingIndex<Trigram> cdPinyinInitialsTrigramIndex;
    if (options_.enablePinyinInitials) {
        cdPinyinInitialsTrigramIndex = buildTrigramIndexFromData(cdTypes, cdPinyinInitialsPool, options_.enableDiskBackedPostings);
    }
    PostingIndex<Trigram> cdPathTrigramIndex;
    DiskRecordGroups cdPathIdxToRecords;
    if (options_.enablePathTrigramIndex) {
        cdPathTrigramIndex = buildPathTrigramIndexFromData(cdPathPool, options_.enableDiskBackedPostings);
        cdPathIdxToRecords = buildPathIdxToRecordsFromData(cdTypes, cdPathIndices, cdPathPool.entryCount());
    }
    auto cdExtensionIndex = buildExtensionIndexFromData(cdTypes, cdNamePool, options_.enableDiskBackedPostings);
    auto cdCJKBigramIndex = buildCJKBigramIndexFromData(cdTypes, cdNamePool, options_.enableDiskBackedPostings);
    auto cdRecentCache = buildRecentCacheFromData(cdTypes, cdModTimes, kRecentCacheSize);

    LOG_INFO("SearchEngine", "COW compaction Phase 3: swapping data, compacted "
             << snapSize << " -> " << cdLiveCount << " records");

    // ── Phase 3: Swap + replay under unique_lock ──
    // This lock is held only long enough to move data and replay the small
    // number of mutations that occurred during Phase 2 (~milliseconds).
    {
        std::unique_lock lock(mutex_);

        // Move out current (mutated-during-Phase2) state
        auto oldTypes = std::move(types_);
        auto oldSizes = std::move(sizes_);
        auto oldModTimes = std::move(modTimes_);
        auto oldInodes = std::move(inodes_);
        auto oldDevIds = std::move(devIds_);
        auto oldOrigNamePool = std::move(origNamePool_);
        auto oldNamePool = std::move(namePool_);
        auto oldPathIndices = std::move(pathIndices_);
        auto oldPathPool = std::move(pathPool_);
        auto oldPathLookup = std::move(pathLookup_);
        auto oldLowerPathLookup = std::move(lowerPathLookup_);
        pathIndex_.clear();
        pathIndexCollisions_.clear();

        // Install compacted data
        types_ = std::move(cdTypes);
        sizes_ = std::move(cdSizes);
        modTimes_ = std::move(cdModTimes);
        inodes_ = std::move(cdInodes);
        devIds_ = std::move(cdDevIds);
        origNamePool_ = std::move(cdOrigNamePool);
        namePool_ = std::move(cdNamePool);
        pinyinInitialsPool_ = std::move(cdPinyinInitialsPool);
        pathIndices_ = std::move(cdPathIndices);
        pathPool_ = std::move(cdPathPool);
        pathLookup_ = std::move(cdPathLookup);
        lowerPathLookup_ = std::move(cdLowerPathLookup);
        pathIndex_ = std::move(cdPathIndex);
        pathIndexCollisions_ = std::move(cdPathIndexCollisions);
        nameTrigramIndex_ = std::move(cdTrigramIndex);
        pinyinInitialsTrigramIndex_ = std::move(cdPinyinInitialsTrigramIndex);
        pathTrigramIndex_ = std::move(cdPathTrigramIndex);
        pathIdxToRecords_ = std::move(cdPathIdxToRecords);
        extensionIndex_ = std::move(cdExtensionIndex);
        cjkBigramIndex_ = std::move(cdCJKBigramIndex);
        recentCache_ = std::move(cdRecentCache);
        rebuildFilenameScopeUnlocked();

        // Replay new records appended during Phase 2
        uint32_t replayedAdds = 0;
        for (size_t i = snapSize; i < oldTypes.size(); i++) {
            if (oldTypes[i] == 0) continue;
            uint32_t newIdx = static_cast<uint32_t>(types_.size());
            std::string origPath = oldPathPool.str(oldPathIndices[i]);
            uint32_t pIdx = internPath(origPath);
            if (pIdx >= pathIdxToRecords_.size()) {
                ensurePathTrigramsForPathIdx(pIdx);
            }
            std::string origName = oldOrigNamePool.str(i);
            std::string fullPath = me::toLower(makeFullPath(origPath, origName));
            // Copy name from old pool into current pool
            origNamePool_.append(oldOrigNamePool.data(i), oldOrigNamePool.length(i));
            namePool_.append(oldNamePool.data(i), oldNamePool.length(i));
            appendPinyinInitialsForRecordUnlocked(newIdx, origName);
            setPathIndexUnlocked(fullPath, newIdx);
            appendRecordPathUnlocked(pIdx);
            addTrigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
            addPinyinInitialsForRecord(newIdx);
            addToRecentCache(newIdx, static_cast<time_t>(oldModTimes[i]));
            // Push SoA columns for replayed record
            types_.push_back(oldTypes[i]);
            sizes_.push_back(oldSizes[i]);
            modTimes_.push_back(oldModTimes[i]);
            inodes_.push_back(oldInodes[i]);
            devIds_.push_back(oldDevIds[i]);
            addPathTrigramsForRecord(newIdx);
            addExtensionForRecord(newIdx);
            addCJKBigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
            cdLiveCount++;
            replayedAdds++;
        }

        // Replay tombstones: compacted records that were removed during Phase 2
        uint32_t replayedDeletes = 0;
        if (options_.enablePathIndex) {
            for (const auto& [oldIdx, newIdx] : remap) {
                if (oldIdx >= oldTypes.size() || oldTypes[oldIdx] != 0) continue;
                if (newIdx >= types_.size() || types_[newIdx] == 0) continue;
                std::string path = makeFullPath(lowerPathStr(pathPool_, pathIndices_[newIdx]),
                                                namePool_.view(newIdx));
                removeTrigramsForRecord(newIdx);
                removePinyinInitialsForRecord(newIdx);
                removePathTrigramsForRecord(newIdx);
                removeExtensionForRecord(newIdx);
                removeCJKBigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
                time_t oldMod = static_cast<time_t>(modTimes_[newIdx]);
                // An update during Phase 2 appends a replacement with the same path.
                // Do not erase that replacement's mapping while tombstoning the
                // compacted snapshot record.
                if (findIndexForLowerPathUnlocked(path) == newIdx) {
                    erasePathIndexUnlocked(path);
                }
                tombstoneAt(newIdx);
                removeFromRecentCache(newIdx, oldMod);
                cdLiveCount--;
                replayedDeletes++;
            }
        }

        if (!filenameRoots_.empty()) rebuildRecentCache();
        liveCount_.store(cdLiveCount, std::memory_order_relaxed);
        compactionGen_.fetch_add(1, std::memory_order_relaxed);
        noteIndexMutationUnlocked(true);

        LOG_INFO("SearchEngine", "COW compaction done: replayed " << replayedAdds
                 << " adds, " << replayedDeletes << " deletes, live=" << cdLiveCount);
    }

    markFullRewriteNeeded();
    phase2Pending_.store(false, std::memory_order_release);

    { std::shared_lock lock(mutex_); flushMappedStorageUnlocked(); }
    remap.flush();
    return remap;
}

void SearchEngine::attachWAL(std::shared_ptr<IndexWAL> wal) {
    std::unique_lock lock(mutex_);
    wal_ = std::move(wal);
}

void SearchEngine::appendWALUnlocked(WALOp op, const std::string& fullPath,
                                     const FileRecord& record) {
    if (wal_ && !wal_->append(op, fullPath, record)) {
        markFullRewriteNeeded();
        LOG_ERROR("SearchEngine", "WAL append failed; forcing full index rewrite for " << fullPath);
    }
}

void SearchEngine::acknowledgeFullRewrite(uint64_t generation) {
    uint64_t acknowledged = acknowledgedRewriteGeneration_.load(std::memory_order_relaxed);
    while (acknowledged < generation &&
           !acknowledgedRewriteGeneration_.compare_exchange_weak(
               acknowledged, generation, std::memory_order_release, std::memory_order_relaxed)) {}
}

void SearchEngine::detachWAL() {
    std::unique_lock lock(mutex_);
    wal_.reset();
}

void SearchEngine::setFilenameScope(std::vector<std::string> roots,
                                    std::vector<std::string> excludedPaths,
                                    bool includeSystem,
                                    std::vector<std::string> systemAllowedPaths) {
    std::unique_lock lock(mutex_);
    if (filenameRoots_ == roots && filenameExcludedPaths_ == excludedPaths &&
        filenameIncludesSystem_ == includeSystem &&
        filenameSystemAllowedPaths_ == systemAllowedPaths) return;
    filenameRoots_ = std::move(roots);
    filenameExcludedPaths_ = std::move(excludedPaths);
    filenameIncludesSystem_ = includeSystem;
    filenameSystemAllowedPaths_ = std::move(systemAllowedPaths);
    rebuildFilenameScopeUnlocked();
    rebuildRecentCache();
    noteIndexMutationUnlocked(true); // invalidate query narrowing after scope changes
}

void SearchEngine::rebuildFilenameScopeUnlocked() {
    DiskVector<uint16_t> words;
    if (!filenameRoots_.empty()) {
        words.resize((types_.size() + 15) / 16);
        for (size_t index = 0; index < types_.size(); ++index) {
            if (types_[index] && matchesFilenameScopeUnlocked(static_cast<uint32_t>(index))) {
                words[index / 16] |= static_cast<uint16_t>(1u << (index % 16));
            }
        }
    }
    filenameScopeWords_ = std::move(words);
}

void SearchEngine::appendRecordPathUnlocked(uint32_t pathIndex) {
    const auto index = static_cast<uint32_t>(pathIndices_.size());
    pathIndices_.push_back(pathIndex);
    if (filenameRoots_.empty()) return;
    if (index % 16 == 0) filenameScopeWords_.push_back(0);
    if (matchesFilenameScopeUnlocked(index)) {
        filenameScopeWords_.back() |= static_cast<uint16_t>(1u << (index % 16));
    }
}

bool SearchEngine::matchesFilenameScopeUnlocked(uint32_t index) const {
    const auto parent = pathPool_.view(pathIndices_[index]);
    const auto name = origNamePool_.view(index);
    // Compare against the virtual full path without allocating per candidate.
    auto contains = [&](std::string_view root) {
        while (root.size() > 1 && root.back() == '/') root.remove_suffix(1);
        if (root == "/") return !parent.empty() && parent.front() == '/';
        if (parent.size() >= root.size()) {
            return parent.substr(0, root.size()) == root &&
                (parent.size() == root.size() || parent[root.size()] == '/');
        }
        const bool slash = parent.empty() || parent.back() != '/';
        const size_t fullLength = parent.size() + (slash ? 1 : 0) + name.size();
        if (root.size() > fullLength || root.substr(0, parent.size()) != parent) return false;
        size_t offset = parent.size();
        if (slash && root[offset++] != '/') return false;
        auto tail = root.substr(offset);
        return name.substr(0, tail.size()) == tail &&
            (root.size() == fullLength || name[tail.size()] == '/');
    };
    if (std::none_of(filenameRoots_.begin(), filenameRoots_.end(), contains) ||
        std::any_of(filenameExcludedPaths_.begin(), filenameExcludedPaths_.end(), contains)) return false;
    if (filenameIncludesSystem_) return true;
    const bool systemPath = PathUtils::isSystemFilteredPath(parent) ||
        (parent == "/" && name == "System") ||
        (parent == "/private" && name == "var") ||
        (parent.ends_with("/Library") && name == "Caches") ||
        name == ".Spotlight-V100" || name == ".fseventsd" || name == ".Trashes";
    return !systemPath || std::any_of(filenameSystemAllowedPaths_.begin(),
                                      filenameSystemAllowedPaths_.end(), contains);
}

std::vector<uint32_t> SearchEngine::recentIndices(uint32_t count) const {
    std::shared_lock lock(mutex_);
    std::vector<uint32_t> result;
    result.reserve(std::min(count, static_cast<uint32_t>(recentCache_.size())));
    for (const auto& entry : recentCache_) {
        if (result.size() >= count) {
            break;
        }
        if (entry.index >= types_.size() || types_[entry.index] == 0 || !filenameVisibleUnlocked(entry.index)) {
            continue;
        }
        result.push_back(entry.index);
    }
    return result;
}

std::set<SearchEngine::RecentEntry>
SearchEngine::buildRecentCacheFromData(const DiskVector<uint8_t>& types,
                                       const DiskVector<int64_t>& modTimes,
                                       uint32_t cacheSize) {
    std::set<RecentEntry> cache;
    if (!cacheSize) return cache;
    for (uint32_t i = 0; i < types.size(); ++i) {
        if (!types[i]) continue;
        RecentEntry entry{static_cast<time_t>(modTimes[i]), i};
        if (cache.size() == cacheSize && !(entry < *cache.rbegin())) continue;
        cache.insert(entry);
        if (cache.size() > cacheSize) cache.erase(std::prev(cache.end()));
    }
    return cache;
}

void SearchEngine::rebuildRecentCache() {
    if (filenameRoots_.empty()) {
        recentCache_ = buildRecentCacheFromData(types_, modTimes_, kRecentCacheSize);
    } else {
        recentCache_.clear();
        for (uint32_t i = 0; i < types_.size(); ++i) {
            if (!types_[i]) continue;
            RecentEntry entry{static_cast<time_t>(modTimes_[i]), i};
            if (recentCache_.size() == kRecentCacheSize && !(entry < *recentCache_.rbegin())) continue;
            addToRecentCache(i, entry.modTime);
        }
    }
}

void SearchEngine::addToRecentCache(uint32_t idx, time_t modTime) {
    if (!filenameVisibleUnlocked(idx)) return;
    recentCache_.insert({modTime, idx});
    if (recentCache_.size() > kRecentCacheSize) {
        recentCache_.erase(std::prev(recentCache_.end()));
    }
}

void SearchEngine::removeFromRecentCache(uint32_t idx, time_t modTime) {
    recentCache_.erase({modTime, idx});
}

uint32_t SearchEngine::indexForPath(const std::string& fullPath) const {
    std::shared_lock lock(mutex_);
    return findIndexForLowerPathUnlocked(me::toLower(fullPath));
}

std::vector<std::string> SearchEngine::pathsForFileIdentity(uint64_t inode, int32_t devId) const {
    std::vector<std::string> paths;
    if (inode == 0) return paths;

    std::shared_lock lock(mutex_);
    for (uint32_t idx = 0; idx < types_.size(); ++idx) {
        if (types_[idx] == 0 || inodes_[idx] != inode || devIds_[idx] != devId) continue;
        paths.push_back(makeFullPath(pathPool_.str(pathIndices_[idx]), origNamePool_.str(idx)));
    }
    return paths;
}

std::vector<FileRecord> SearchEngine::exportRecords() const {
    std::shared_lock lock(mutex_);
    std::vector<FileRecord> result;
    result.reserve(liveCount_.load(std::memory_order_relaxed));
    for (size_t i = 0; i < types_.size(); i++) {
        if (types_[i] == 0) continue; // skip tombstones
        FileRecord r;
        r.name = origNamePool_.str(i);
        r.type = types_[i];
        r.size = sizes_[i];
        r.modTime = static_cast<time_t>(modTimes_[i]);
        r.inode = inodes_[i];
        r.devId = devIds_[i];
        r.path = pathPool_.str(pathIndices_[i]);
        result.push_back(std::move(r));
    }
    return result;
}

void SearchEngine::replayWALEntries(std::vector<WALEntry>&& entries) {
    if (entries.empty()) return;

    std::unique_lock lock(mutex_);

    for (auto& e : entries) {
        std::string lowerFull = me::toLower(e.fullPath);

        switch (e.op) {
        case WALOp::Add: {
            // If path already exists (duplicate Add), tombstone old record first
            uint32_t oldIdx = findIndexForLowerPathUnlocked(lowerFull);
            if (oldIdx != UINT32_MAX) {
                removeTrigramsForRecord(oldIdx);
                removePinyinInitialsForRecord(oldIdx);
                removePathTrigramsForRecord(oldIdx);
                removeExtensionForRecord(oldIdx);
                removeCJKBigramsForRecord(oldIdx, namePool_.data(oldIdx), namePool_.length(oldIdx));
                erasePathIndexUnlocked(lowerFull);
                tombstoneAt(oldIdx);
                liveCount_.fetch_sub(1, std::memory_order_relaxed);
            }

            uint32_t idx = static_cast<uint32_t>(types_.size());
            std::string lower = me::toLower(e.record.name);
            uint32_t pIdx = internPath(e.record.path);
            if (pIdx >= pathIdxToRecords_.size()) {
                ensurePathTrigramsForPathIdx(pIdx);
            }
            e.record.path.clear();
            e.record.path.shrink_to_fit();

            origNamePool_.append(e.record.name);
            appendPinyinInitialsForRecordUnlocked(idx, e.record.name);
            pushRecord(std::move(e.record));
            namePool_.append(lower);
            appendRecordPathUnlocked(pIdx);
            setPathIndexUnlocked(lowerFull, idx);
            addTrigramsForRecord(idx, namePool_.data(idx), namePool_.length(idx));
            addPinyinInitialsForRecord(idx);
            addPathTrigramsForRecord(idx);
            addExtensionForRecord(idx);
            addCJKBigramsForRecord(idx, namePool_.data(idx), namePool_.length(idx));
            if (idx / kRecordsPerPage >= dirtyPages_.size()) {
                dirtyPages_.resize(idx / kRecordsPerPage + 1, false);
            }
            markPageDirty(idx);
            liveCount_.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        case WALOp::Remove: {
            uint32_t idx = findIndexForLowerPathUnlocked(lowerFull);
            if (idx == UINT32_MAX) break; // silently ignore
            removeTrigramsForRecord(idx);
            removePinyinInitialsForRecord(idx);
            removePathTrigramsForRecord(idx);
            removeExtensionForRecord(idx);
            removeCJKBigramsForRecord(idx, namePool_.data(idx), namePool_.length(idx));
            erasePathIndexUnlocked(lowerFull);
            tombstoneAt(idx);
            liveCount_.fetch_sub(1, std::memory_order_relaxed);
            break;
        }
        case WALOp::Update: {
            // Remove old record if exists
            uint32_t oldIdx = findIndexForLowerPathUnlocked(lowerFull);
            if (oldIdx != UINT32_MAX) {
                removeTrigramsForRecord(oldIdx);
                removePinyinInitialsForRecord(oldIdx);
                removePathTrigramsForRecord(oldIdx);
                removeExtensionForRecord(oldIdx);
                removeCJKBigramsForRecord(oldIdx, namePool_.data(oldIdx), namePool_.length(oldIdx));
                erasePathIndexUnlocked(lowerFull);
                tombstoneAt(oldIdx);
                liveCount_.fetch_sub(1, std::memory_order_relaxed);
            }
            // Add updated record
            uint32_t newIdx = static_cast<uint32_t>(types_.size());
            std::string lower = me::toLower(e.record.name);
            uint32_t pIdx = internPath(e.record.path);
            if (pIdx >= pathIdxToRecords_.size()) {
                ensurePathTrigramsForPathIdx(pIdx);
            }
            e.record.path.clear();
            e.record.path.shrink_to_fit();

            origNamePool_.append(e.record.name);
            appendPinyinInitialsForRecordUnlocked(newIdx, e.record.name);
            pushRecord(std::move(e.record));
            namePool_.append(lower);
            appendRecordPathUnlocked(pIdx);
            setPathIndexUnlocked(lowerFull, newIdx);
            addTrigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
            addPinyinInitialsForRecord(newIdx);
            addPathTrigramsForRecord(newIdx);
            addExtensionForRecord(newIdx);
            addCJKBigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
            if (newIdx / kRecordsPerPage >= dirtyPages_.size()) {
                dirtyPages_.resize(newIdx / kRecordsPerPage + 1, false);
            }
            markPageDirty(newIdx);
            liveCount_.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        }
    }

    rebuildRecentCache();
    noteIndexMutationUnlocked();
}

std::array<const PostingPoolStorage*, 5> SearchEngine::postingPoolsUnlocked() const {
    return {nameTrigramIndex_.get_allocator().storage(), pinyinInitialsTrigramIndex_.get_allocator().storage(),
            pathTrigramIndex_.get_allocator().storage(), extensionIndex_.get_allocator().storage(),
            cjkBigramIndex_.get_allocator().storage()};
}

void SearchEngine::flushMappedStorageUnlocked() const {
    bool ok = filenameScopeWords_.flush() && pathIndices_.flush() && types_.flush() && sizes_.flush() && modTimes_.flush() &&
        inodes_.flush() && devIds_.flush() && origNamePool_.flush() && namePool_.flush() &&
        pathPool_.flush() && pinyinInitialsPool_.flush() && pathLookup_.flush() &&
        lowerPathLookup_.flush() && pathIndex_.flush() && pathIdxToRecords_.flush();
    for (const auto* pool : postingPoolsUnlocked()) if (pool && !pool->flush()) ok = false;
    if (!ok) LOG_WARN("SearchEngine", "Derived mapped storage flush failed; keeping live pages and WAL intact");
}
