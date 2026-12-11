#pragma once
#ifdef __APPLE__
#include <malloc/malloc.h>
#endif

// Declare before scratch data/locks so reclamation runs after their destruction.
// Bulk builds only: never invoke allocator maintenance on an interactive query.
class ScopedIndexBuildReclaim {
public:
    explicit ScopedIndexBuildReclaim(bool enabled) : enabled_(enabled) {}
    ~ScopedIndexBuildReclaim() {
#ifdef __APPLE__
        if (enabled_) malloc_zone_pressure_relief(nullptr, 0);
#endif
    }
private:
    bool enabled_;
};
