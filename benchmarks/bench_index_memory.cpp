// Read-only benchmark: pass an immutable v6 snapshot, optionally followed by
// "copy" to disable mapped strings. Outputs aggregate JSON; no file paths/names.
// Without MAPPED_STRINGS this also builds against the pre-refactor core.
#include "SearchEngine.h"
#include "FlatIndexWriter.h"
#include <mach/mach.h>
#include <sys/resource.h>
#include <chrono>
#include <iostream>

using BenchClock = std::chrono::steady_clock;

static double elapsedMs(BenchClock::time_point start) {
    return std::chrono::duration<double, std::milli>(BenchClock::now() - start).count();
}

static bool report(const char* phase, SearchEngine& engine, double ms) {
    task_vm_info_data_t vm{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO,
                  reinterpret_cast<task_info_t>(&vm), &count) != KERN_SUCCESS) return false;
    struct rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0) return false;
    const auto memory = engine.memoryBreakdown();
    constexpr double mib = 1048576.0;
    std::cout << "{\"phase\":\"" << phase << "\",\"ms\":" << ms
              << ",\"footprint_MiB\":" << vm.phys_footprint / mib
              << ",\"rss_MiB\":" << vm.resident_size / mib
              << ",\"peak_rss_MiB\":" << usage.ru_maxrss / mib
              << ",\"records\":" << engine.recordCount()
              << ",\"live\":" << engine.liveRecordCount()
              << ",\"approx_heap_MiB\":" << memory.totalApproxBytes / mib;
#ifdef MAPPED_STRINGS
    std::cout << ",\"mapped_strings_MiB\":" << memory.mappedStringBytes / mib;
#endif
#ifdef DISK_POSTINGS
    std::cout << ",\"mapped_postings_MiB\":" << memory.mappedPostingBytes / mib
#ifdef DISK_METADATA
              << ",\"mapped_metadata_MiB\":" << memory.mappedMetadataBytes / mib
              << ",\"mapped_path_lookup_MiB\":" << memory.mappedPathLookupBytes / mib
#endif
              << ",\"pinyin_strings_heap_MiB\":" << memory.pinyinInitialsPoolBytes / mib
              << ",\"path_hash_heap_MiB\":" << memory.pathIndexApproxBytes / mib
              << ",\"directory_lookups_heap_MiB\":" << (memory.pathLookupApproxBytes + memory.lowerPathLookupApproxBytes) / mib
              << ",\"name_postings_heap_MiB\":" << memory.nameTrigramPostingBytes / mib;
#endif
    std::cout << "}" << std::endl;
    return true;
}

int main(int argc, char** argv) {
    if (argc < 2 || argc > 3 || (argc == 3 && std::string(argv[2]) != "copy" && std::string(argv[2]) != "heap")) {
        std::cerr << "Usage: benchmark-index-memory <immutable-index.v6> [copy|heap]\n";
        return 2;
    }
    SearchEngineOptions options;
#ifdef DISK_POSTINGS
    options.enableDiskBackedPostings = argc != 3 || std::string(argv[2]) != "heap";
#endif
    SearchEngine engine(options);
    FlatIndexWriter reader(argv[1]);
    auto start = BenchClock::now();
#ifdef MAPPED_STRINGS
    const bool loaded = reader.load(engine, nullptr, argc != 3 || std::string(argv[2]) != "copy");
#else
    const bool loaded = reader.load(engine, nullptr);
#endif
    if (!loaded) return 3;
    if (!report("loaded", engine, elapsedMs(start))) return 5;
    start = BenchClock::now();
    engine.completePhase2();
    if (engine.isPhase2Pending()) {
        std::cerr << "Phase 2 deferred: insufficient memory\n";
        return 4;
    }
    if (!report("indexed", engine, elapsedMs(start))) return 5;

    const char* queries[] = {"项目", "设计", "合同", "readme", "md", "pdf",
                            "ext:pdf", "/documents/", "case:README", "*.pdf",
                            "size:>1mb", "foo OR bar"};
    for (int round = 0; round < 3; ++round) {
        for (size_t q = 0; q < std::size(queries); ++q) {
            start = BenchClock::now();
            const auto results = engine.query(queries[q], 200);
            const double ms = elapsedMs(start);
            uint64_t digest = 14695981039346656037ULL;
            for (uint32_t record : results) {
                digest ^= record;
                digest *= 1099511628211ULL;
            }
            std::cout << "{\"query\":" << q << ",\"round\":" << round
                      << ",\"count\":" << results.size()
                      << ",\"digest\":\"" << digest << "\",\"ms\":" << ms << "}" << std::endl;
        }
    }
    return report("after_queries", engine, 0) ? 0 : 5;
}
