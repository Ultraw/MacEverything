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
