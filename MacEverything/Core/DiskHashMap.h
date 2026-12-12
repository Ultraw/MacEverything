#pragma once
#include "DiskVector.h"
#include <functional>
#include <string_view>

// Open addressing on a derived disk array. Full keys are always compared;
// a hash collision is never treated as equality. External engine locking applies.
template<class K, class V> class DiskHashMap {
public:
    struct Entry { K first{}; V second{}; };
private:
    struct Slot { Entry entry{}; uint8_t state = 0; }; // 0 empty, 1 live, 2 deleted
public:
    template<bool Const> class Iterator {
        using Owner = std::conditional_t<Const, const DiskHashMap, DiskHashMap>;
        Owner* owner_ = nullptr;
        size_t position_ = 0;
        friend class DiskHashMap;
        Iterator(Owner* owner, size_t pos) : owner_(owner), position_(pos) { skip(); }
        void skip() { while (position_ < owner_->slots_.size() && owner_->slots_[position_].state != 1) ++position_; }
    public:
        auto& operator*() const { return owner_->slots_[position_].entry; }
        auto* operator->() const { return &**this; }
        Iterator& operator++() { ++position_; skip(); return *this; }
        bool operator==(const Iterator& rhs) const { return owner_ == rhs.owner_ && position_ == rhs.position_; }
        bool operator!=(const Iterator& rhs) const { return !(*this == rhs); }
    };
    using iterator = Iterator<false>;
    using const_iterator = Iterator<true>;
    size_t size() const { return count_; }
    bool empty() const { return !count_; }
    size_t heapBytes() const { return slots_.heapBytes(); }
    size_t mappedBytes() const { return slots_.mappedBytes(); }
    bool flush() const { return slots_.flush(); }
    void clear() { slots_.clear(); count_ = deleted_ = 0; }
    iterator begin() { return {this, 0}; }
    iterator end() { return {this, slots_.size()}; }
    const_iterator begin() const { return {this, 0}; }
    const_iterator end() const { return {this, slots_.size()}; }
    iterator find(const K& key) { return {this, position(key)}; }
    const_iterator find(const K& key) const { return {this, position(key)}; }
    void reserve(size_t count) {
        size_t capacity = 16;
        if (count > std::numeric_limits<size_t>::max() / 2) throw std::length_error("DiskHashMap capacity overflow");
        while (capacity < count * 2) {
            if (capacity > std::numeric_limits<size_t>::max() / 2) throw std::length_error("DiskHashMap capacity overflow");
            capacity *= 2;
        }
        if (capacity > slots_.size()) rehash(capacity);
    }
    V& operator[](const K& key) {
        auto found = position(key);
        if (found != slots_.size()) return slots_[found].entry.second;
        if (slots_.empty() || (count_ + deleted_ + 1) * 10 > slots_.size() * 7)
            rehash(slots_.empty() ? 16 : (count_ * 10 < slots_.size() * 3 ? slots_.size() : slots_.size() * 2));
        size_t p = hash(key) & (slots_.size() - 1);
        while (slots_[p].state == 1) p = (p + 1) & (slots_.size()-1);
        if (slots_[p].state == 2) --deleted_;
        slots_[p].entry = {key, V{}}; slots_[p].state = 1; ++count_;
        return slots_[p].entry.second;
    }
    void erase(iterator it) {
        if (it == end()) return;
        slots_[it.position_].state = 2; --count_; ++deleted_;
    }
    DiskHashMap() = default;
    DiskHashMap(const DiskHashMap&) = default;
    DiskHashMap& operator=(const DiskHashMap&) = default;
    DiskHashMap(DiskHashMap&& rhs) noexcept { swap(rhs); }
    DiskHashMap& operator=(DiskHashMap&& rhs) noexcept { if (this != &rhs) { DiskHashMap moved(std::move(rhs)); swap(moved); } return *this; }
    void swap(DiskHashMap& rhs) noexcept { slots_.swap(rhs.slots_); std::swap(count_,rhs.count_); std::swap(deleted_,rhs.deleted_); }
private:
    static size_t hash(const K& key) {
        uint64_t h = static_cast<uint64_t>(std::hash<K>{}(key));
        h ^= h >> 30; h *= 0xbf58476d1ce4e5b9ULL; h ^= h >> 27;
        h *= 0x94d049bb133111ebULL; return h ^ (h >> 31);
    }
    size_t position(const K& key) const {
        if (slots_.empty()) return 0;
        size_t p = hash(key) & (slots_.size()-1);
        for (size_t scanned = 0; scanned < slots_.size(); ++scanned) {
            const auto& slot = slots_[p];
            if (!slot.state) break;
            if (slot.state == 1 && slot.entry.first == key) return p;
            p = (p+1) & (slots_.size()-1);
        }
        return slots_.size();
    }
    void rehash(size_t capacity) {
        DiskHashMap replacement;
        replacement.slots_.resize(capacity);
        for (const auto& entry : *this) replacement[entry.first] = entry.second;
        replacement.flush(); swap(replacement);
    }
    DiskVector<Slot> slots_;
    size_t count_ = 0, deleted_ = 0;
};

// Directory string keys live in a file-backed arena. Hash chains retain exact
// byte comparisons (including embedded NUL), unlike hash-only deduplication.
class DiskStringMap {
    struct Row { uint64_t offset; uint32_t length, next, second; };
public:
    struct const_iterator {
        const Row* row = nullptr;
        const Row* operator->() const { return row; }
        bool operator==(const const_iterator& rhs) const { return row == rhs.row; }
        bool operator!=(const const_iterator& rhs) const { return row != rhs.row; }
    };
    size_t size() const { return rows_.size(); }
    size_t heapBytes() const { return heads_.heapBytes()+rows_.heapBytes()+keys_.heapBytes(); }
    size_t mappedBytes() const { return heads_.mappedBytes()+rows_.mappedBytes()+keys_.mappedBytes(); }
    bool flush() const { return heads_.flush() && rows_.flush() && keys_.flush(); }
    void clear() { heads_.clear(); rows_.clear(); keys_.clear(); }
    void reserve(size_t n) { heads_.reserve(n); rows_.reserve(n); }
    const_iterator end() const { return {}; }
    const_iterator find(std::string_view key) const {
        auto head = heads_.find(hash(key));
        if (head == heads_.end()) return end();
        for (uint32_t i = head->second; i != UINT32_MAX; i = rows_[i].next) {
            const auto& row = rows_[i];
            if (row.length == key.size() && (key.empty() || std::memcmp(keys_.data()+row.offset,key.data(),key.size())==0)) return {&row};
        }
        return end();
    }
    uint32_t* findValue(std::string_view key) {
        const auto found = find(key);
        return found == end() ? nullptr : &const_cast<Row*>(found.row)->second;
    }
    uint32_t& operator[](std::string_view key) {
        if (auto* existing = findValue(key)) return *existing;
        if (key.size() > UINT32_MAX || rows_.size() >= UINT32_MAX) throw std::length_error("DiskStringMap limit");
        uint64_t h = hash(key); auto old = heads_.find(h);
        const uint32_t next = old == heads_.end() ? UINT32_MAX : old->second;
        const uint64_t offset = keys_.size();
        if (!key.empty()) keys_.insert(keys_.end(),key.begin(),key.end());
        rows_.push_back({offset,static_cast<uint32_t>(key.size()),next,0});
        heads_[h] = static_cast<uint32_t>(rows_.size()-1);
        return rows_.back().second;
    }
private:
    static uint64_t hash(std::string_view key) {
        uint64_t h=14695981039346656037ULL;
        for (unsigned char c : key) { h ^= c; h *= 1099511628211ULL; } return h;
    }
    DiskHashMap<uint64_t,uint32_t> heads_;
    DiskVector<Row> rows_;
    DiskVector<char> keys_;
};
