#pragma once
// Included by MacSearchBridge.mm. Keep the query window independent of the CLI
// result limit. File metadata is copied in small batches outside of SwiftUI.
#include <algorithm>
#include "DiskRecordStore.h"

@interface MEFileResult ()
@property (nonatomic) uint64_t inode;
@property (nonatomic) int32_t device;
@property (nonatomic) BOOL offline;
@property (nonatomic) uint32_t recordID;
@property (nonatomic) uint32_t score;
@property (nonatomic, copy) NSString *sortPath;
@property (nonatomic, copy) NSString *sortText;
@property (nonatomic, strong) NSDate *created;
@end

@implementation MEFileResult

- (instancetype)initWithName:(NSString *)name
                        path:(NSString *)path
                        type:(uint8_t)type
                        size:(uint64_t)size
                     modTime:(time_t)modTime {
    self = [super init];
    if (self) {
        _name = [name copy];
        _path = [path copy];
        _type = type;
        _size = size;
        _modTime = modTime;
    }
    return self;
}

@end

@implementation MEVolumeReader {
@public
    std::shared_ptr<SearchEngine> source;
    std::vector<uint32_t> ids;
    uint64_t generation;
}
- (NSUInteger)count { return ids.size(); }
- (NSArray<MEFileResult *> *)batchAt:(NSUInteger)offset {
    if (!source || offset >= ids.size()) return @[];
    std::vector<uint32_t> batch(ids.begin()+offset, ids.begin()+std::min(offset+1024, ids.size()));
    NSMutableArray *rows = [NSMutableArray arrayWithCapacity:batch.size()];
    bool ok = source->forEachRecordWithPathIfGeneration(batch, generation,
        [&](uint32_t, const FileRecord& r, const std::string& path) {
            MEFileResult *row = [[MEFileResult alloc] initWithName:MEStringFromUTF8(r.name)
                path:MEStringFromUTF8(path) type:r.type size:r.size modTime:r.modTime];
            row.device = r.devId;
            [rows addObject:row];
        });
    return ok && rows.count == batch.size() ? rows : nil;
}
@end

@implementation MEVolumeIndex {
@public
    std::shared_ptr<SearchEngine> index;
    DiskRecordStore records;
}
- (BOOL)appendName:(NSString *)name path:(NSString *)path type:(uint8_t)type
              size:(uint64_t)size modified:(time_t)modified {
    try {
        records.push_back({name.UTF8String, path.UTF8String, type, size, modified});
        return YES;
    } catch (const std::exception&) { return NO; }
}
- (BOOL)finish {
    try {
        records.flush();
        index = std::make_shared<SearchEngine>();
        index->loadStoredRecords(std::move(records));
        return YES;
    } catch (const std::exception&) { return NO; }
}
@end

@implementation MEDesktopPage {
@public
    std::weak_ptr<SearchEngine> owner;
    uint64_t epoch;
    NSArray *criteria;
    NSArray<MEFileResult *> *hits;
    NSUInteger matched;
    BOOL patched;
}
- (NSArray<MEFileResult *> *)rows { return hits; }
- (NSUInteger)total { return matched; }
- (BOOL)incremental { return patched; }
@end

static MEDesktopPage *MECollectWindow(const std::shared_ptr<SearchEngine>& live,
        NSString *query, uint32_t limit, uint64_t session, NSString *field, BOOL ascending,
        NSString *filter, MEDesktopPage *previous, NSArray<MEVolumeIndex *> *archives,
        NSArray<NSString *> *maskedRoots) {
    if (!limit) return nil;
    const bool relevance = [field isEqual:@"relevance"];
    const bool size = [field isEqual:@"size"], modified = [field isEqual:@"modified"];
    const bool created = [field isEqual:@"created"], byPath = [field isEqual:@"path"];
    const bool byExt = [field isEqual:@"ext"];
    const bool single = archives.count == 0 && maskedRoots.count == 0;
    NSArray *criteria = @[query, field, @(ascending), filter, @(limit), NSLocale.currentLocale.localeIdentifier];
    DesktopDelta liveRequest;
    auto cancelled = [&] {
        return liveRequest.token && liveRequest.token->load(std::memory_order_relaxed) != liveRequest.generation;
    };
    auto before = [&](MEFileResult *a, MEFileResult *b) {
        if (relevance) {
            if (a.offline != b.offline) return !a.offline;
            if (a.score != b.score) return a.score < b.score;
            return a.recordID < b.recordID;
        }
        if (!byPath && (a.type == 2) != (b.type == 2)) return a.type == 2;
        NSInteger cmp;
        if (size) cmp = (a.size > b.size) - (a.size < b.size);
        else if (modified) cmp = (a.modTime > b.modTime) - (a.modTime < b.modTime);
        else if (created) {
            if ((a.created == nil) != (b.created == nil)) return a.created != nil;
            cmp = a.created ? [a.created compare:b.created] : NSOrderedSame;
        } else cmp = [a.sortText localizedCaseInsensitiveCompare:b.sortText];
        if (cmp != NSOrderedSame) return ascending ? cmp < 0 : cmp > 0;
        cmp = [a.sortPath localizedCaseInsensitiveCompare:b.sortPath];
        if (cmp != NSOrderedSame) return cmp < 0;
        if (a.offline != b.offline) return !a.offline;
        return a.recordID < b.recordID;
    };

    for (int attempt = 0; attempt < 3 && !cancelled(); ++attempt) {
        MEDesktopPage *page = [MEDesktopPage new];
        page->criteria = criteria;
        page->owner = live;
        std::vector<MEFileResult *> best, retained;
        bool retry = false;
        auto trim = [&] {
            if (best.size() > limit) {
                std::nth_element(best.begin(), best.begin()+limit, best.end(), before);
                best.resize(limit);
            }
        };
        for (NSUInteger v = 0; v <= archives.count; ++v) {
            auto engine = v ? archives[v-1]->index : live;
            if (!engine) continue;
            const auto generation = engine->compactionGeneration();
            DesktopDelta offlineRequest;
            auto& delta = v ? offlineRequest : liveRequest;
            delta.since = 0;
            if (single && !created && previous && previous->owner.lock() == live &&
                [previous->criteria isEqual:criteria] && previous.total == previous.rows.count)
                delta.since = previous->epoch;
            QueryTimingInfo timing;
            auto ids = engine->query(query.UTF8String, 0, true, timing, v ? 0 : session, v ? nullptr : &delta);
            if (cancelled()) return nil;
            if (single && delta.reusable) page->epoch = delta.epoch;
            if (delta.incremental) {
                page->patched = YES;
                for (MEFileResult *old in previous.rows) {
                    if (!std::binary_search(delta.edited.begin(), delta.edited.end(), old.recordID))
                        retained.push_back(old);
                }
                page->matched = retained.size();
            }
            // Relevance already arrives ordered. Keep only IDs until a row is needed.
            const bool countIDs = !filter.length && !maskedRoots.count && !delta.incremental;
            if (countIDs) {
                page->matched += ids.size();
                if (relevance && ids.size() > limit) ids.resize(limit);
                if ((size || modified) && ids.size() > limit &&
                    !engine->narrowByMetadata(ids, limit, size, ascending, generation)) {
                    retry = true;
                    break;
                }
            }
            for (size_t startID = 0; startID < ids.size(); startID += 1024) {
                if (cancelled()) return nil;
                @autoreleasepool {
                    std::vector<uint32_t> part(ids.begin()+startID, ids.begin()+std::min(ids.size(),startID+1024));
                    std::vector<MEFileResult *> block;
                    size_t position = startID;
                    bool stable = engine->forEachRecordWithPathIfGeneration(part, generation,
                        [&](uint32_t id, const FileRecord& r, const std::string& path) {
                            MEFileResult *row = [[MEFileResult alloc] initWithName:MEStringFromUTF8(r.name)
                                path:MEStringFromUTF8(path) type:r.type size:r.size modTime:r.modTime];
                            row.inode = r.inode;
                            row.device = r.devId;
                            row.recordID = id;
                            row.offline = v != 0;
                            if (relevance) row.score = delta.reusable ? delta.scores[position] : uint32_t(position);
                            ++position;
                            block.push_back(row);
                        });
                    if (!stable || block.size() != part.size()) { retry = true; break; }
                    for (MEFileResult *row : block) {
                        NSString *path = [row.path stringByAppendingPathComponent:row.name];
                        if (filter.length && ![path localizedCaseInsensitiveContainsString:filter]) continue;
                        if (!v && maskedRoots.count) {
                            bool masked = false;
                            for (NSString *root in maskedRoots) {
                                if ([path hasPrefix:root]) { masked = true; break; }
                            }
                            if (masked) continue;
                        }
                        if (!countIDs) ++page->matched;
                        if (!relevance) row.sortPath = path;
                        if (byPath) row.sortText = path;
                        else if (byExt) row.sortText = row.type == 2 ? @"" : row.name.pathExtension;
                        else if (created && !v)
                            row.created = [[NSFileManager.defaultManager attributesOfItemAtPath:path error:nil] fileCreationDate];
                        else if (!modified && !size) row.sortText = row.name;
                        best.push_back(row);
                        if (best.size() >= 2ULL * limit) trim();
                    }
                }
            }
            if (retry || generation != engine->compactionGeneration()) { retry = true; break; }
        }
        if (retry) { previous = nil; continue; }
        trim();
        std::sort(best.begin(), best.end(), before);
        if (!retained.empty()) {
            auto boundary = retained.size();
            retained.insert(retained.end(), best.begin(), best.end());
            std::inplace_merge(retained.begin(), retained.begin()+boundary, retained.end(), before);
            best.swap(retained);
            if (best.size() > limit) best.resize(limit);
        }
        NSMutableArray *result = [NSMutableArray arrayWithCapacity:best.size()];
        for (auto row : best) [result addObject:row];
        page->hits = [result copy];
        return page;
    }
    return nil;
}
