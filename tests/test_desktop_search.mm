#import "MacSearchBridge_Internal.h"
#import "DesktopSearch.h"
#include <cassert>
#include <iostream>

// Exercise the exact ObjC++ window used by SearchViewModel, including session cancellation.
int main() {
    @autoreleasepool {
        auto engine = std::make_shared<SearchEngine>();
        std::vector<FileRecord> files;
        for (int i = 0; i < 10050; i++) {
            char name[40];
            snprintf(name, sizeof(name), "review-%03d.pdf", i);
            files.push_back({name, "/Docs", 1, 1, 1704067200 + i * 3600});
        }
        files.push_back({"archive-review-newest.pdf", "/Archive", 1, 102400, 1796947200, 101, 9});
        engine->loadRecords(std::move(files));
        auto search = [&](NSString *keyword, NSString *field, NSString *filter, MEDesktopPage *old) {
            return MECollectWindow(engine,keyword,10000,47,field,NO,filter,old,@[],@[]);
        };
        for (NSString *field in @[@"modified", @"size"]) {
            auto page = search(@"review",field,@"",nil);
            assert(page && page.total == 10051 && page.rows.count == 10000);
            assert(page.rows.firstObject.size == 102400 && page.rows.firstObject.inode == 101);
            auto restricted = search(@"review",field,@"archive",nil);
            assert(restricted.total == 1 && restricted.rows.firstObject.device == 9);
            assert(!search(@"review",field,@"",page).incremental);
        }
        for (NSString *field in @[@"relevance", @"name", @"modified", @"size"]) {
            engine->loadRecords({{"draw-A","/Docs",1,1,1}, {"draw-B","/Docs",1,2,2},
                                 {"other","/Docs",1,3,3}});
            auto initial = search(@"draw",field,@"",nil);
            assert(initial && initial.total == 2);
            assert(engine->removeByPath("/Docs/draw-A"));
            engine->addRecord({"draw-C","/Docs",1,4,4});
            auto patch = search(@"draw",field,@"",initial);
            auto full = search(@"draw",field,@"",nil);
            assert(patch && patch.incremental && patch.total == 2 && patch.total == full.total);
            for (NSUInteger i=0; i<full.total; ++i)
                assert([patch.rows[i].name isEqual:full.rows[i].name]);
            auto unchanged = search(@"draw",field,@"",patch);
            assert(unchanged.incremental && unchanged.total == 2);
            assert(!search(@"draw ext:txt",field,@"",unchanged).incremental);
            engine->loadRecords({{"draw-D","/Docs",1,1,1}});
            auto replaced = search(@"draw",field,@"",patch);
            assert(!replaced.incremental && replaced.total == 1);
        }
        auto archive = [MEVolumeIndex new];
        [archive appendName:@"draw-E" path:@"/Volumes/Archive" type:1 size:33 modified:34];
        [archive finish];
        auto merged = MECollectWindow(engine,@"draw",100,47,@"size",NO,@"",nil,@[archive],@[]);
        assert(merged.total == 2 && merged.rows.firstObject.offline && !merged.rows.lastObject.offline);
        assert([merged.rows.firstObject.name isEqual:@"draw-E"]);
        engine->loadRecords({{"draw-E","/Volumes/Archive",1,1,1}, {"draw-F","/Volumes/Archive2",1,1,1}});
        auto mask = MECollectWindow(engine,@"draw",100,47,@"size",NO,@"",nil,@[archive],@[@"/Volumes/Archive/"]);
        assert(mask.total == 2 && [mask.rows.lastObject.name isEqual:@"draw-F"]);
        auto ids = engine->volumeRecords("/Volumes/Archive");
        assert(ids.size()==1);
        engine->setFilenameScope({"/Volumes/Archive2"}, {});
        assert(engine->volumeRecords("/Volumes/Archive").empty());
        assert(engine->volumeRecords("/Volumes/Archive2").size() == 1);
        engine->setFilenameScope({}, {});
        engine->loadRecords({{"draw-z","/Docs",1,2,1}, {"draw-a","/Docs",1,2,2},
                             {"draw-b","/Docs",1,3,4}, {"draw-dir","/Docs",2,0,4}});
        auto tied = MECollectWindow(engine,@"draw",2,47,@"size",YES,@"",nil,@[],@[]);
        assert(tied.total == 4 && tied.rows.firstObject.type == 2 && [tied.rows.lastObject.name isEqual:@"draw-a"]);
        auto pathOnly = search(@"*", @"name", @"docs", nil);
        assert(pathOnly.total == 4);
        auto old = search(@"draw", @"name", @"", nil);
        for (int i = 0; i < 4100; ++i) engine->addRecord({"other"+std::to_string(i),"/Docs",1,1,1});
        auto expired = search(@"draw", @"name", @"", old);
        assert(expired.total == 4 && !expired.incremental);
        engine->releaseSession(47);
        std::cout << "Desktop search passed: global rank, path filters, live deltas, fallback, volumes.\n";
    }
}
