#pragma once
#include "DiskRecordStore.h"
#include "FileSystemWatcher.h"
#include <mutex>
#include <array>

// One scheduled consumer, any number of callback producers. Paths and stamps
// live in disk staging, never in one dispatch block per incoming callback.
class EventInbox {
    mutable std::mutex mutex_;
    DiskRecordStore records_;
    size_t head_=0;
    bool scheduled_=false;
public:
    struct Batch {
        uint64_t generation=0, revision=0, engine=0;
        bool replay=false;
        std::vector<FileSystemWatcher::Event> events;
    };
    bool push(uint64_t generation,uint64_t revision,uint64_t engine,bool replay,
              const std::vector<FileSystemWatcher::Event>& events) {
        std::lock_guard lock(mutex_);
        const std::array<uint64_t,3> stamp{generation,revision,engine};
        try { for(const auto& e:events) records_.push_back({std::string(reinterpret_cast<const char*>(stamp.data()),sizeof(stamp)),e.path,uint8_t(replay),e.flags,0});
        records_.flush();
        } catch(...) {records_.clear();head_=0;throw;}
        if(scheduled_) return false;
        scheduled_=true; return true;
    }
    bool pop(Batch& batch) {
        std::lock_guard lock(mutex_);
        if(head_==records_.size()) { records_.clear();head_=0;scheduled_=false;return false; }
        batch=Batch{};
        auto first=records_[head_];std::array<uint64_t,3> stamp{};
        std::memcpy(stamp.data(),first.name.data(),sizeof(stamp));
        batch.generation=stamp[0];batch.revision=stamp[1];batch.engine=stamp[2];batch.replay=first.type;
        while(head_<records_.size() && batch.events.size()<512) {
            auto row=records_[head_];
            if(row.name!=first.name || row.type!=first.type)break;
            batch.events.push_back({std::move(row.path),uint32_t(row.size)});++head_;
        }
        return true;
    }
    size_t heapBytes() const { std::lock_guard lock(mutex_);return records_.heapBytes(); }
};
