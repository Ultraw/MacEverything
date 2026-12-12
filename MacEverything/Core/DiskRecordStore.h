#pragma once
#include "DiskVector.h"
#include "FileRecord.h"
#include <iterator>

// Temporary scan/event staging. At most 64 KiB per array stays on the heap;
// growth must reach disk, otherwise fail rather than silently grow without bound.
class DiskRecordStore {
    struct Row { uint64_t offset; uint32_t nameBytes, pathBytes; uint64_t size, inode; int64_t modTime; int32_t devId; uint32_t type; timespec changeTime; };
    DiskVector<Row> rows_;
    DiskVector<char> bytes_;
    mutable size_t flushedRows_=0,flushedBytes_=0;
    template<class T> static void check(const DiskVector<T>& v) {
        if(v.heapBytes()>DiskVector<T>::kHeapLimit) throw std::runtime_error("Scan staging disk unavailable");
    }
public:
    DiskRecordStore()=default;
    DiskRecordStore(const DiskRecordStore&)=default;
    DiskRecordStore& operator=(const DiskRecordStore&)=default;
    DiskRecordStore(DiskRecordStore&& other)noexcept{swap(other);}
    DiskRecordStore& operator=(DiskRecordStore&& other)noexcept{if(this!=&other){DiskRecordStore moved(std::move(other));swap(moved);}return *this;}
    void swap(DiskRecordStore& other)noexcept{rows_.swap(other.rows_);bytes_.swap(other.bytes_);std::swap(flushedRows_,other.flushedRows_);std::swap(flushedBytes_,other.flushedBytes_);}
    size_t size() const { return rows_.size(); }
    bool empty() const { return rows_.empty(); }
    void reserve(size_t) {} // legacy scanner must not reserve large heap arrays
    void clear() { rows_.clear(); bytes_.clear(); flushedRows_=flushedBytes_=0; }
    size_t heapBytes() const { return rows_.heapBytes()+bytes_.heapBytes(); }
    size_t mappedBytes() const { return rows_.mappedBytes()+bytes_.mappedBytes(); }
    void flush() const {
        // Append-only staging: sync only newly written pages, not the growing
        // prefix again for every batch. Heap prefixes are synced on migration.
        if(!rows_.flushRange(flushedRows_,size()-flushedRows_) || !bytes_.flushRange(flushedBytes_,bytes_.size()-flushedBytes_))throw std::runtime_error("Scan staging flush failed");
        if(rows_.mappedBytes())flushedRows_=size();
        if(bytes_.mappedBytes())flushedBytes_=bytes_.size();
    }
    void push_back(const FileRecord& r) {
        if(r.name.size()>UINT32_MAX||r.path.size()>UINT32_MAX) throw std::length_error("Scan path too long");
        Row row{bytes_.size(),uint32_t(r.name.size()),uint32_t(r.path.size()),r.size,r.inode,int64_t(r.modTime),r.devId,r.type,r.changeTime};
        bytes_.insert(bytes_.end(),r.name.begin(),r.name.end()); check(bytes_);
        bytes_.insert(bytes_.end(),r.path.begin(),r.path.end()); check(bytes_);
        rows_.push_back(row); check(rows_);
        if(size()%512==0) flush();
    }
    FileRecord operator[](size_t i) const {
        const auto& r=rows_[i];
        return {r.nameBytes?std::string(bytes_.data()+r.offset,r.nameBytes):std::string{},r.pathBytes?std::string(bytes_.data()+r.offset+r.nameBytes,r.pathBytes):std::string{},uint8_t(r.type),r.size,time_t(r.modTime),r.inode,r.devId,r.changeTime};
    }
    struct Iterator {
        const DiskRecordStore* store; size_t index;
        FileRecord operator*() const { return (*store)[index]; }
        Iterator& operator++(){++index;return *this;}
        bool operator!=(const Iterator& rhs)const{return index!=rhs.index;}
    };
    Iterator begin()const{return {this,0};} Iterator end()const{return {this,size()};}
};
