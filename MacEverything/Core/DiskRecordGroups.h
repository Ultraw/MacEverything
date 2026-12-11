#pragma once
#include "DiskVector.h"
#include <span>

// Contiguous file-backed directory -> record lists. Group headers and IDs use
// two mappings rather than one heap allocation per directory. Small growth
// leaves slack inside each group; stale blocks are reclaimed with bounded growth slack.
class DiskRecordGroups {
    struct Group { uint64_t offset=0; uint32_t count=0, capacity=0; };
public:
    DiskRecordGroups() = default;
    DiskRecordGroups(const DiskRecordGroups&) = default;
    DiskRecordGroups& operator=(const DiskRecordGroups&) = default;
    DiskRecordGroups(DiskRecordGroups&& other) noexcept { swap(other); }
    DiskRecordGroups& operator=(DiskRecordGroups&& other) noexcept { if(this!=&other){ DiskRecordGroups moved(std::move(other)); swap(moved); } return *this; }
    void swap(DiskRecordGroups& other) noexcept { groups_.swap(other.groups_); values_.swap(other.values_); std::swap(live_,other.live_); }
    size_t size() const { return groups_.size(); }
    void clear() { groups_.clear(); values_.clear(); live_=0; }
    void resize(size_t n) { for(size_t i=n;i<groups_.size();++i) live_-=groups_[i].count; groups_.resize(n); }
    size_t heapBytes() const { return groups_.heapBytes()+values_.heapBytes(); }
    size_t mappedBytes() const { return groups_.mappedBytes()+values_.mappedBytes(); }
    bool flush() const { return groups_.flush() && values_.flush(); }
    std::span<const uint32_t> operator[](size_t i) const {
        const auto& g=groups_[i];
        if(!g.count) return {};
        return {values_.data()+g.offset,g.count};
    }
    static DiskRecordGroups build(const DiskVector<uint8_t>& types,
                                  const DiskVector<uint32_t>& paths, size_t groupCount) {
        if(paths.size()<types.size() || types.size()>UINT32_MAX) throw std::length_error("DiskRecordGroups input size");
        DiskRecordGroups result; result.groups_.resize(groupCount);
        for(size_t i=0;i<types.size();++i) if(types[i] && paths[i]<groupCount) ++result.groups_[paths[i]].capacity;
        uint64_t total=0;
        for(auto& g:result.groups_) { g.offset=total; total+=g.capacity; }
        if(total>SIZE_MAX/sizeof(uint32_t)) throw std::length_error("DiskRecordGroups overflow");
        result.values_.resize(static_cast<size_t>(total)); result.live_=total;
        for(size_t i=0;i<types.size();++i) if(types[i] && paths[i]<groupCount) {
            auto& g=result.groups_[paths[i]];
            result.values_[g.offset+g.count++]=static_cast<uint32_t>(i);
        }
        result.flush(); return result;
    }
    void insert(size_t group, uint32_t id) {
        if(group>=size()) resize(group+1);
        auto list=(*this)[group];
        size_t pos=list.empty()?0:static_cast<size_t>(std::lower_bound(list.begin(),list.end(),id)-list.begin());
        if(pos<list.size() && list[pos]==id) return;
        if(values_.size()>std::max<uint64_t>(262144,live_*4+groups_.size()*4)) compact();
        auto& g=groups_[group];
        if(g.count==g.capacity) {
            const uint64_t offset=values_.size();
            const uint64_t capacity=std::max<uint64_t>(4,uint64_t(g.count)+g.count/2+1);
            if(capacity>UINT32_MAX || offset>SIZE_MAX-capacity) throw std::length_error("DiskRecordGroups overflow");
            values_.resize(static_cast<size_t>(offset+capacity));
            if(g.count) std::copy_n(values_.data()+g.offset,g.count,values_.data()+offset);
            g.offset=offset; g.capacity=static_cast<uint32_t>(capacity);
        }
        auto* start=values_.data()+g.offset;
        std::move_backward(start+pos,start+g.count,start+g.count+1);
        start[pos]=id; ++g.count; ++live_;
    }
    void erase(size_t group,uint32_t id) {
        if(group>=size()) return;
        auto& g=groups_[group]; if(!g.count)return;
        auto* start=values_.data()+g.offset;
        auto* found=std::lower_bound(start,start+g.count,id);
        if(found==start+g.count || *found!=id)return;
        std::move(found+1,start+g.count,found); --g.count; --live_;
    }
private:
    void compact() {
        DiskVector<uint32_t> packed;
        packed.reserve(static_cast<size_t>(live_));
        auto headers=groups_;
        for(auto& g:headers) {
            const auto offset=packed.size();
            const uint64_t capacity=g.count ? std::max<uint64_t>(4,uint64_t(g.count)+g.count/2+1) : 0;
            if(capacity>UINT32_MAX || offset>SIZE_MAX-capacity) throw std::length_error("DiskRecordGroups overflow");
            packed.resize(static_cast<size_t>(offset+capacity));
            if(g.count) std::copy_n(values_.data()+g.offset,g.count,packed.data()+offset);
            g.offset=offset; g.capacity=static_cast<uint32_t>(capacity);
        }
        packed.flush(); headers.flush(); values_.swap(packed); groups_.swap(headers);
    }
    DiskVector<Group> groups_;
    DiskVector<uint32_t> values_;
    uint64_t live_=0;
};
