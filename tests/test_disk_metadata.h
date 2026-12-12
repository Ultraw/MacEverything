#pragma once
#include "DiskHashMap.h"
#include "DiskPostingIndex.h"
#include "PathUtils.h"
#include "ServiceEngine.h"
#include "DiskRecordGroups.h"
#include <fstream>
#include <set>
#include <random>
#include <unordered_map>
#include <thread>
#include <atomic>

inline void runDiskMetadataStorageTests() {
    {
        DiskRecordStore combined, first, following;
        first.push_back({"first", "/initial", 1, 100, 10, 7, 3, {14, 25}});
        combined.appendShard(std::move(first));
        CHECK(first.empty() && combined.size() == 1 && combined[0].name == "first");
        auto shardRecord = [](uint32_t i) -> FileRecord {
            // The first batch has no string bytes; the second starts with
            // a path-only row followed by a name-only row.
            auto name = i > 512 ? "图_" + std::to_string(i) : "";
            auto path = i >= 512 && i != 513 ? "/目录/" + std::to_string(i % 19) : "";
            return {name, path, 1, 100 + i, time_t(i), 7000 + i, 3, {time_t(i), long(5 * i)}};
        };
        for (uint32_t i = 0; i < 1027; ++i) following.push_back(shardRecord(i));
        combined.appendShard(std::move(following));
        CHECK(following.empty() && combined.size() == 1028 && combined[0].changeTime.tv_nsec == 25);
        bool joinedInOrder = true;
        for (uint32_t i = 0; i < 1027; ++i) {
            const auto expect = shardRecord(i);
            const auto actual = combined[i + 1];
            joinedInOrder = joinedInOrder && actual.name == expect.name && actual.path == expect.path &&
                actual.type == expect.type && actual.inode == expect.inode && actual.size == expect.size &&
                actual.modTime == expect.modTime && actual.devId == expect.devId &&
                actual.changeTime.tv_sec == expect.changeTime.tv_sec && actual.changeTime.tv_nsec == expect.changeTime.tv_nsec;
        }
        CHECK(joinedInOrder);
    }

    DiskRecordStore staging;
    for(uint32_t i=0;i<20000;++i) staging.push_back({"文件_"+std::to_string(i)+".txt","/fixture/staging",1,i,time_t(i),i,7});
    CHECK(staging.size()==20000 && staging.mappedBytes()>0 && staging.heapBytes()<=128*1024);
    CHECK(staging[19999].name=="文件_19999.txt" && staging[19999].inode==19999 && staging[19999].devId==7);
    staging.flush();
    SearchEngine stagedEngine; stagedEngine.loadStoredRecords(std::move(staging));
    CHECK(stagedEngine.liveRecordCount()==20000 && stagedEngine.query("case:文件_19999.txt").size()==1);
    DiskRecordStore replacement;
    for(uint32_t i=0;i<20000;++i)replacement.push_back({"replacement_"+std::to_string(i)+".txt","/fixture/staging",1,i,0});
    CHECK(stagedEngine.batchRescanStoredPrefix("/fixture/staging",std::move(replacement))==20000);
    CHECK(stagedEngine.liveRecordCount()==20000 && stagedEngine.query("replacement",30000).size()==20000);
    auto unchangedId=stagedEngine.indexForPath("/fixture/staging/replacement_100.txt");
    auto unchangedEpoch=stagedEngine.snapshotForV6().mutationEpoch;
    auto unchanged=stagedEngine.reconcileStoredPrefix("/fixture/staging",replacement);
    CHECK(unchanged.empty() && stagedEngine.indexForPath("/fixture/staging/replacement_100.txt")==unchangedId);
    CHECK(stagedEngine.snapshotForV6().mutationEpoch==unchangedEpoch && stagedEngine.recordCount()==40000);
    DiskRecordStore changedRecords;
    for(uint32_t i=1;i<20000;++i)changedRecords.push_back({"replacement_"+std::to_string(i)+".txt","/fixture/staging",1,i==100?999:i,0});
    changedRecords.push_back({"new_file.txt","/fixture/staging",1,1,0});
    auto invalidated=stagedEngine.reconcileStoredPrefix("/fixture/staging",changedRecords);
    CHECK(invalidated.size()==2 && stagedEngine.liveRecordCount()==20000);
    CHECK(stagedEngine.indexForPath("/fixture/staging/replacement_0.txt")==UINT32_MAX && stagedEngine.query("new_file.txt").size()==1);
    CHECK(stagedEngine.getRecord(stagedEngine.indexForPath("/fixture/staging/replacement_100.txt")).size==999);
    {
        SearchEngine engine;
        const std::string composedDir = "/fixture/Caf\u00e9";
        const std::string composedName = "r\u00e9sum\u00e9.txt";
        FileRecord original{composedName, composedDir, 1, 1024, 20, 123, 7};
        engine.loadRecords({original});
        const auto originalId = engine.indexForPath(composedDir + "/" + composedName);
        const auto originalEpoch = engine.snapshotForV6().mutationEpoch;
        auto scanned = original;
        scanned.name = "re\u0301sume\u0301.txt";
        scanned.path = "/fixture/Cafe\u0301";
        DiskRecordStore equivalent;
        equivalent.push_back(scanned);
        CHECK(engine.reconcileStoredPrefix("/fixture", equivalent).empty());
        CHECK(originalId != UINT32_MAX && engine.indexForPath(composedDir + "/" + composedName) == originalId &&
              engine.snapshotForV6().mutationEpoch == originalEpoch);

        scanned.name[0] = 'R';
        DiskRecordStore renamed;
        renamed.push_back(scanned);
        auto stale = engine.reconcileStoredPrefix("/fixture", renamed);
        auto id = engine.indexForPath(scanned.path + "/" + scanned.name);
        CHECK(stale.size() == 1 && stale[0] == originalId && engine.liveRecordCount() == 1);
        CHECK(id != UINT32_MAX && engine.getRecord(id).name == scanned.name && engine.getRecord(id).path == scanned.path);
    }

    EventInbox inbox; size_t scheduled=0;
    for(uint32_t begin=0;begin<20000;begin+=500) {
        std::vector<FileSystemWatcher::Event> events;
        for(uint32_t i=begin;i<begin+500;++i)events.push_back({"/fixture/events/"+std::to_string(i),i});
        scheduled+=inbox.push(3,begin<10000?4:5,0,true,events);
    }
    CHECK(scheduled==1 && inbox.heapBytes()<=128*1024);
    EventInbox::Batch batch;size_t seen=0;bool ordered=true;
    while(inbox.pop(batch)) {
        ordered=ordered && batch.events.size()<=512 && batch.generation==3 && batch.replay;
        for(const auto& e:batch.events) {
            ordered=ordered && e.path=="/fixture/events/"+std::to_string(seen) && e.flags==seen && batch.revision==(seen<10000?4:5);++seen;
        }
    }
    CHECK(ordered && seen==20000 && inbox.heapBytes()==0);
    CHECK(inbox.push(6,8,0,false,{{"/fixture/reused",7}}));
    CHECK(inbox.pop(batch) && batch.events.size()==1 && batch.generation==6 && !batch.replay);
    CHECK(!inbox.pop(batch));
    EventInbox concurrentInbox;
    std::atomic<unsigned> finished{0};
    std::vector<std::thread> producers;
    for(uint32_t producer=0;producer<4;++producer)producers.emplace_back([&,producer]{
        for(uint32_t block=0;block<10;++block){
            std::vector<FileSystemWatcher::Event> events;
            for(uint32_t i=0;i<100;++i)events.push_back({"/fixture/concurrent",block*100+i});
            concurrentInbox.push(producer,1,0,false,events);
        }
        ++finished;
    });
    std::array<uint32_t,4> next{};bool concurrentOrdered=true;
    for(;;){
        EventInbox::Batch current;
        if(concurrentInbox.pop(current))for(const auto& e:current.events){
            concurrentOrdered=concurrentOrdered && current.generation<4 && e.flags==next[current.generation]++;
        } else if(finished.load()==4)break;
        else std::this_thread::yield();
    }
    for(auto& producer:producers)producer.join();
    CHECK((concurrentOrdered && next==std::array<uint32_t,4>{1000,1000,1000,1000}));
    auto movedStaging=std::move(replacement);replacement.push_back({"reused","/fixture",1,1,0});
    CHECK(replacement.size()==1 && replacement[0].name=="reused" && movedStaging.size()==20000);
    const char* originalTemp=std::getenv("TMPDIR");const std::string savedTemp=originalTemp?originalTemp:"";
    setenv("TMPDIR","/definitely-missing-scan-directory",1);
    bool failedClosed=false;
    try { DiskRecordStore unavailable;for(uint32_t i=0;i<10000;++i)unavailable.push_back({"file","/fixture",1,i,0}); }
    catch(const std::exception&){failedClosed=true;}
    if(originalTemp)setenv("TMPDIR",savedTemp.c_str(),1);else unsetenv("TMPDIR");
    CHECK(failedClosed);

    std::unordered_map<uint32_t,PostingList> postings;
    auto enumerate=[](auto emit) { for(uint32_t i=0;i<10000;++i) emit(i%17,i); };
    CHECK(buildDiskPostingIndex(postings,enumerate));
    bool correct=true;
    for(uint32_t key=0;key<17;++key) {
        std::vector<uint32_t> expected;
        for(uint32_t i=key;i<10000;i+=17) expected.push_back(i);
        if(postings[key].toVector()!=expected || postings[key].mappedBytes()==0) correct=false;
    }
    CHECK(correct);
    auto preserved=postings[0].toVector();
    CHECK(!buildDiskPostingIndex(postings,[](auto emit) { emit(0U,2U); emit(0U,1U); }));
    CHECK(postings[0].toVector()==preserved);
    CHECK(buildDiskPostingIndex(postings,[](auto) {}));
    CHECK(postings.empty());
    const char* profile=std::getenv("MACEVERYTHING_PROFILE_DIR");
    const bool hadProfile=profile!=nullptr; const std::string profileValue=profile?profile:"";
    setenv("MACEVERYTHING_PROFILE_DIR","/tmp/me-fixture-profile",1);
    CHECK(PathUtils::getGUICachePath()=="/tmp/me-fixture-profile/cache");
    CHECK(PathUtils::getDefaultLogPath()=="/tmp/me-fixture-profile/logs");
    CHECK(PathUtils::getDefaultAppSupportPath()=="/tmp/me-fixture-profile/support");
    setenv("MACEVERYTHING_PROFILE_DIR","relative-path",1);
    CHECK(PathUtils::isolatedProfilePath("cache").empty());
    if(hadProfile) setenv("MACEVERYTHING_PROFILE_DIR",profileValue.c_str(),1); else unsetenv("MACEVERYTHING_PROFILE_DIR");
    DiskVector<uint8_t> groupTypes(10000);
    DiskVector<uint32_t> groupPaths(10000);
    std::fill(groupTypes.begin(),groupTypes.end(),1);
    for(size_t i=0;i<groupPaths.size();++i) groupPaths[i]=i%71;
    auto groups=DiskRecordGroups::build(groupTypes,groupPaths,71);
    auto savedGroups=groups;
    std::vector<std::set<uint32_t>> expectedGroups(71);
    for(uint32_t i=0;i<10000;++i) expectedGroups[i%71].insert(i);
    std::mt19937 groupRandom(87);
    for(unsigned i=0;i<8000;++i) {
        uint32_t g=groupRandom()%71, id=groupRandom()%20000;
        if(groupRandom()&1) {groups.insert(g,id);expectedGroups[g].insert(id);}
        else {groups.erase(g,id);expectedGroups[g].erase(id);}
    }
    bool groupMatch=true;
    for(size_t i=0;i<groups.size();++i) if(std::vector<uint32_t>(groups[i].begin(),groups[i].end())!=std::vector<uint32_t>(expectedGroups[i].begin(),expectedGroups[i].end())) groupMatch=false;
    CHECK(groupMatch && savedGroups[0].size()==141);
    auto movedGroups=std::move(groups);groups.insert(0,999);
    CHECK(groups.size()==1 && groups[0][0]==999 && movedGroups.size()==71);
    // Exercise stale-block reclamation while repeatedly growing one group.
    for(uint32_t i=0;i<300000;++i) groups.insert(0,i);
    CHECK(groups[0].size()==300000 && groups[0].front()==0 && groups[0].back()==299999);
    CHECK(groups.mappedBytes()>0 && groups.flush());
    DiskVector<uint64_t> column;
    for (uint64_t i=0;i<30000;++i) column.push_back(i*7);
    CHECK(column.mappedBytes() > 0 && column.heapBytes()==0);
    CHECK(column.flush());
    auto snapshot=column;
    column[123]=42;
    column.push_back(9);
    CHECK(snapshot[123]==861 && snapshot.size()==30000);
    auto moved=std::move(snapshot);
    snapshot.push_back(5);
    CHECK(snapshot.size()==1 && snapshot[0]==5 && moved[29999]==29999*7);
    column.resize(100);
    column.resize(30000);
    CHECK(column[123]==0 && moved[123]==861);
    const auto& immutable=moved;
    std::atomic<bool> valid{true};
    std::thread reader([&] { for(size_t i=0;i<immutable.size();++i) if(immutable[i]!=i*7) valid=false; });
    for(size_t i=0;i<column.size();++i) column[i]=i;
    reader.join();
    CHECK(valid.load());

    DiskHashMap<uint64_t,uint32_t> table;
    std::unordered_map<uint64_t,uint32_t> reference;
    table.reserve(20000);
    std::mt19937 random(931);
    for(uint32_t i=0;i<20000;++i) { table[i]=i+1; reference[i]=i+1; }
    auto old=table;
    for(uint32_t i=0;i<5000;++i) {
        uint64_t key=random()%30000;
        if(random()&1) { table[key]=i; reference[key]=i; }
        else { table.erase(table.find(key)); reference.erase(key); }
    }
    CHECK(table.size()==reference.size());
    bool equal=true;
    for(const auto& [key,value]:reference) { auto it=table.find(key); if(it==table.end() || it->second!=value) equal=false; }
    CHECK(equal);
    size_t visited=0;
    for(const auto& [key,value]:table) { ++visited; if(reference.at(key)!=value) equal=false; }
    CHECK(equal && visited==reference.size());
    CHECK(old.size()==20000 && old.find(123)->second==124);
    auto movedTable=std::move(old); old[0]=88;
    CHECK(old.size()==1 && movedTable.size()==20000);
    CHECK(table.heapBytes()==0 && table.mappedBytes()>0 && table.flush());
    for(uint32_t i=0;i<30000;++i) table.erase(table.find(i));
    CHECK(table.empty());
    for(uint32_t i=0;i<30000;++i) table[i]=i;
    CHECK(table.size()==30000 && table.find(29999)->second==29999);

    DiskStringMap directories;
    directories.reserve(10000);
    for(uint32_t i=0;i<10000;++i) directories["/fixture/目录/"+std::to_string(i)]=i;
    directories[""]=10;
    std::string embedded("a\0b",3);
    directories[embedded]=11;
    directories["a"]=12;
    auto saved=directories;
    directories["/fixture/目录/123"]=900;
    CHECK(saved.find("/fixture/目录/123")->second==123);
    CHECK(directories.find("/fixture/目录/123")->second==900);
    CHECK(directories.find(embedded)->second==11 && directories.find("a")->second==12);
    CHECK(directories.find("")->second==10 && directories.find("missing")==directories.end());
    CHECK(directories.mappedBytes()>0 && directories.flush());
    directories.clear(); directories["again"]=3;
    CHECK(directories.size()==1 && saved.size()==10003);

    // Missing temporary directory must preserve data using the heap fallback.
    const char* original=std::getenv("TMPDIR");
    const bool hadOriginal=original!=nullptr;
    const std::string savedTmp=original?original:"";
    setenv("TMPDIR","/nonexistent/maceverything-storage-test",1);
    DiskVector<uint64_t> fallback;
    fallback.resize(20000); fallback[19999]=777;
    if(hadOriginal) setenv("TMPDIR",savedTmp.c_str(),1); else unsetenv("TMPDIR");
    CHECK(fallback.heapBytes()>=20000*sizeof(uint64_t) && fallback[19999]==777);
    fallback.reserve(40000);
    CHECK(fallback.mappedBytes()>0 && fallback.heapBytes()==0 && fallback[19999]==777);
}

inline void runDiskMetadataTests() {
    std::cout << "\n── Part 85: disk metadata and path lookups ──\n";
    runDiskMetadataStorageTests();
    SearchEngine engine;
    std::vector<FileRecord> records;
    for(int i=0;i<12000;++i) records.push_back({"report_"+std::to_string(i)+".txt","/fixture/dir_"+std::to_string(i),1,static_cast<uint64_t>(i),1000});
    engine.loadRecords(std::move(records));
    const auto memory=engine.memoryBreakdown();
    CHECK(memory.mappedMetadataBytes>0 && memory.mappedPathLookupBytes>0);
    auto snapshot=engine.snapshotForV6();
    engine.removeByPath("/fixture/dir_100/report_100.txt");
    engine.addRecord({"report_added.txt","/fixture/new",1,42,2000});
    CHECK(snapshot.types[100]==1 && snapshot.origNamePool.str(100)=="report_100.txt");
    CHECK(engine.query("report_added").size()==1 && engine.query("case:report_100.txt").empty());
    auto diskRemap = engine.compactRecords();
    CHECK(diskRemap.size()==12000 && diskRemap.heapBytes()==0 && diskRemap.mappedBytes()>0);
    CHECK(engine.liveRecordCount()==12000 && engine.query("report_added").size()==1);

    std::string longPrefix;
    std::mt19937 prefixRandom(654);
    for(int i=0;i<190;++i) longPrefix.push_back('a'+prefixRandom()%26);
    std::vector<FileRecord> replacement;
    for(int i=0;i<12000;++i) replacement.push_back({longPrefix+"_refreshed_"+std::to_string(i)+".txt","/fixture",1,42,2000});
    engine.batchRescanPrefix("/fixture",std::move(replacement));
    CHECK(engine.query("refreshed",20000).size()==12000);
    CHECK(engine.memoryBreakdown().nameTrigramPostingBytes<1024*1024);
    CHECK(engine.memoryBreakdown().mappedPostingBytes>0);

    const auto root=std::filesystem::temp_directory_path()/("me_content_batch_"+std::to_string(getpid()));
    std::filesystem::create_directories(root/"data");
    for(int i=0;i<530;++i) { std::ofstream f(root/"data"/(std::to_string(i)+".txt"));f<<"batch needle "<<i; }
    ServiceConfig config;
    config.scanRoot=(root/"data").string(); config.cachePath=(root/"cache").string();
    config.realtimeMonitoring=false; config.automaticMaintenanceEnabled=false;
    auto service=std::make_unique<ServiceEngine>(config);
    service->safeContentIndex()->setExtensions({"txt"});
    auto complete=dispatch_semaphore_create(0);
    std::atomic<uint32_t> completed{0},progress{0};
    service->onContentIndexComplete=[&](uint32_t count){completed=count;dispatch_semaphore_signal(complete);};
    service->onContentIndexProgress=[&](uint32_t current,uint32_t){progress=current;};
    service->startFullScan([](uint32_t,bool){});
    CHECK(dispatch_semaphore_wait(complete,dispatch_time(DISPATCH_TIME_NOW,30*NSEC_PER_SEC))==0);
    CHECK(completed.load()==530 && progress.load()>=530);
    service->shutdown(); service.reset(); dispatch_release(complete);
    std::filesystem::remove_all(root);
}
