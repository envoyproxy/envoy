Added ``Stats::Store::evictionGeneration()`` so thread-local extension caches can invalidate metric
pointers after stats eviction clears the calling thread's scope caches and before evicted metrics
are released.
