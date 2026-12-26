# Envoy Stats System

Envoy statistics track numeric metrics on an Envoy instance, optionally spanning
binary program restarts. The metrics are tracked as:

 * Counters: strictly increasing 64-bit integers.
 * Gauges: 64-bit integers that can rise and fall.
 * Histograms: mapping ranges of values to frequency. The ranges are auto-adjusted as
   data accumulates. Unlike counters and gauges, histogram data is not retained across
   binary program restarts.
 * TextReadouts: Unicode strings. Unlike counters and gauges, text readout data
   is not retained across binary program restarts.

In order to support restarting the Envoy binary program without losing counter and gauge
values, they are passed from parent to child in an RPC protocol.
They were previously held in shared memory, which imposed various restrictions.
Unlike the shared memory implementation, the RPC passing *requires a mode-bit specified
when constructing gauges indicating whether it should be accumulated across hot-restarts*.

## Performance and Thread Local Storage

A key tenant of the Envoy architecture is high performance on machines with
large numbers of cores. See
https://blog.envoyproxy.io/envoy-threading-model-a8d44b922310 for details. This
requires lock-free access to stats on the fast path -- when proxying requests.

For stats, this is implemented in
[ThreadLocalStore](https://github.com/envoyproxy/envoy/blob/main/source/common/stats/thread_local_store.h), supporting the following features:

 * Thread local per scope stat caching.
 * Overlapping scopes with proper reference counting (2 scopes with the same name will point to
   the same backing stats).
 * Scope deletion.
 * Lockless in the fast path.

This implementation is complicated so here is a rough overview of the threading model.

 * The store can be used before threading is initialized. This is needed during server init.
 * Scopes can be created from any thread, though in practice they are only created from the main
   thread.
 * Scopes can be deleted from any thread, and they are in practice as scopes are likely to be
   shared across all worker threads.
 * Per thread caches are checked, and if empty, they are populated from the central cache.
 * Scopes are entirely owned by the caller. The store only keeps weak pointers.
 * When a scope is destroyed, a cache flush operation is posted on all threads to flush any
   cached data owned by the destroyed scope.
 * While threading is active, stats are destroyed on the main thread. The stats of a destroyed
   scope are released by the completion callback of its cache flush, which runs on the main thread
   once every thread has flushed its cache. Debug builds assert this in the stat destructors.
   Stores that never initialize threading, such as `IsolatedStoreImpl`, are exempt.
 * Code outside the scopes can hold stat references too. If such code holds the last reference to
   a stat and releases it on another thread, the allocator queues the stat for deletion on the main
   thread. Only eviction is expected to leave such references behind, so debug builds assert when
   the last reference to a stat that no evictable scope has held is released on another thread.
   Code that holds stat references beyond the life of their scopes, such as a bootstrap dynamic
   module stats iterator, should release them on the main thread, or off it with
   `Stats::releaseOnMainThreadIfLast()`, which drops every reference that is not the last one to
   its stat right away and posts only the others to the main thread.
 * Main-thread code, such as a stats sink during a flush, can read stats by reference without
   holding a reference count, but only within the main-thread callback that found them, and only
   if that callback frees no stats. The deferred deleter and scope cleanup completions free stats
   in later main-thread callbacks, so code that keeps a stat across callbacks must hold a
   reference to it.
 * Scopes use a unique incrementing ID for the cache key. This ensures that if a new scope is
   created at the same address as a recently deleted scope, cache references will not accidentally
   reference the old scope which may be about to be cache flushed.
 * Since it's possible to have overlapping scopes, we de-dup stats when counters() or gauges() is
   called since these are very uncommon operations.
 * Overlapping scopes will not share the same backing store. This is to keep things simple,
   it could be done in the future if needed.

### Histogram threading model

Each Histogram implementation will have 2 parts.

 * *main* thread parent which is called `ParentHistogram`.
 * *per-thread* collector which is called `ThreadLocalHistogram`.

Worker threads will write to ParentHistogram which checks whether a TLS
histogram is available. If there is one it will write to it, otherwise creates
new one and writes to it. During the flush process the following sequence is
followed.

 * The main thread starts the flush process by posting a message to every worker which tells the
   worker to swap its *active* histogram with its *backup* histogram. This is achieved via a call
   to the `beginMerge` method.
 * Each TLS histogram has 2 histograms it makes use of, swapping back and forth. It manages a
   current_active index via which it writes to the correct histogram.
 * When all workers have done, the main thread continues with the flush process where the
   *actual* merging happens.
 * As the active histograms are swapped in TLS histograms, on the main thread, we can be sure
   that no worker is writing into the *backup* histogram.
 * The main thread now goes through all histograms, collect them across each worker and
   accumulates in to *interval* histograms.
 * Finally the main *interval* histogram is merged to *cumulative* histogram.

Pictorially this looks like:

![Histogram Stat Flush](histogram.png)

`ParentHistogram`s are held weakly a set in ThreadLocalStore. Like other stats,
they keep an embedded reference count and are removed from the set and destroyed
when the last strong reference disappears. Consequently, a decrement that may
drop the last reference must hold a lock for the set, so that removal from the
set is atomic with the final decrement; non-final decrements take a lock-free
fast path. A similar process occurs for
other types of stats, but in those cases it is taken care of in `AllocatorImpl`.
There are strong references to `ParentHistograms` in TlsCacheEntry::parent_histograms_.

Thread-local `TlsHistogram`s are created on behalf of a `ParentHistogram`
whenever accessed from a worker thread. They are strongly referenced in the
`ParentHistogram` as well as in a cache in the `ThreadLocalStore`, to help
maintain data continuity as scopes are re-created during operation.

## Stat naming infrastructure and memory consumption

Stat names are replicated in several places in various forms.

 * Held with the stat values, in `CounterImpl`, `GaugeImpl` and `TextReadoutImpl`, which are defined in
   [allocator.cc](https://github.com/envoyproxy/envoy/blob/main/source/common/stats/allocator.cc)
 * In [MetricImpl](https://github.com/envoyproxy/envoy/blob/main/source/common/stats/metric_impl.h)
   in a transformed state, with tags extracted into vectors of name/value strings.
 * In static strings across the codebase where stats are referenced
 * In a [set of
   regexes](https://github.com/envoyproxy/envoy/blob/main/source/common/config/well_known_names.cc)
   used to perform tag extraction.

There are stat maps in `ThreadLocalStore` for capturing all stats in a scope,
and each per-thread caches. However, they don't duplicate the stat names.
Instead, they reference the `StatName` held in the `CounterImpl` or `GaugeImpl`, and thus
are relatively cheap; effectively those maps are all pointer-to-pointer.

For this to be safe, cache lookups from locally scoped strings must use `.find`
rather than `operator[]`, as the latter would insert a pointer to a temporary as
the key. If the `.find` fails, the actual stat must be constructed first, and
then inserted into the map using its key storage. This strategy saves
duplication of the keys, but costs an extra map lookup on each miss.

### Naming Representation

When stored as flat strings, stat names can dominate Envoy memory usage when
there are a large number of clusters. Stat names typically combine a small
number of keywords, cluster names, host names, and response codes, separated by
`.`. For example `CLUSTER.upstream_cx_connect_attempts_exceeded`. There may be
thousands of clusters, and roughly 100 stats per cluster. Thus, the number
of combinations can be large. It is significantly more efficient to symbolize
each `.`-delimited token and represent stats as arrays of symbols.

The transformation between flattened string and symbolized form is CPU-intensive
at scale. It requires parsing, encoding, and lookups in a shared map, which must
be mutex-protected. To avoid adding latency and CPU overhead while serving
requests, the tokens can be symbolized and saved in context classes, such as
[Http::CodeStatsImpl](https://github.com/envoyproxy/envoy/blob/main/source/common/http/codes.h).
Symbolization can occur on startup or when new hosts or clusters are configured
dynamically. Users of stats that are allocated dynamically per cluster, host,
etc, must explicitly store partial stat-names their class instances, which later
can be composed dynamically at runtime in order to fully elaborate counters,
gauges, etc, without taking symbol-table locks, via `SymbolTable::join()`.

### `StatNamePool` and `StatNameSet`

These two helper classes evolved to make it easy to deploy the symbol table API
across the codebase.

`StatNamePool` provides pooled allocation for any number of
`StatName` objects, and is intended to be held in a data structure alongside the
`const StatName` member variables. Most names should be established during
process initializion or in response to xDS updates.

`StatNameSet` provides some associative lookups at runtime. The associations
should be created before the set is used for requests, via
`StatNameSet::rememberBuiltin`. This is useful in scenarios where stat-names are
derived from data in a request, but there are limited set of known tokens, such
as SSL ciphers or Redis commands.

### Dynamic stat tokens

While stats are usually composed of tokens that are known at compile-time, there
are scenarios where the names are newly discovered from data in requests. To
avoid taking locks in this case, tokens can be formed dynamically using
`StatNameDynamicStorage` or `StatNameDynamicPool`. In this case we lose
substring sharing but we avoid taking locks. Dynamically generated tokens can
be combined with symbolized tokens from `StatNameSet` or `StatNamePool` using
`SymbolTable::join()`.

Relative to using symbolized tokens, The cost of using dynamic tokens is:

 * the StatName must be allocated and populated from the string data every time
   `StatNameDynamicPool::add()` is called or `StatNameDynamicStorage` is constructed.
 * the resulting `StatName`s are as long as the string, rather than benefiting from
   a symbolized representation, which is typically 4 bytes or less per token.

However, the cost of using dynamic tokens is on par with the cost of not using
a StatName system at all, only adding one re-encoding. And it is hard to quantify
the benefit of avoiding mutex contention when there are large numbers of threads.

### Symbol Table Memory Layout

Below is a diagram
[(source)](https://docs.google.com/drawings/d/1eG6CHSUFQ5zkk-j-kcFCUay2-D_ktF39Tbzql5ypUDc/edit)
showing the memory layout for a few scenarios of constructing and joining symbolized
`StatName` and dynamic `StatName`.

![Symbol Table Memory Diagram](symtab.png)

### Symbol Contention Risk

There are several ways to create hot-path contention looking up stats by name,
and there is no bulletproof way to prevent it from occurring.
 * The [stats macros](https://github.com/envoyproxy/envoy/blob/main/envoy/stats/stats_macros.h) may be used in a data structure which is constructed in response to requests. In this
   scenario, consider factoring out the symbolization phase using MAKE_STAT_NAMES_STRUCT
   in a factory or context during startup, and using MAKE_STATS_STRUCT in the hot-path and during
   control-plane updates, so that we do not need to take symbol-table locks. As an example, see
   [ClusterInfoImpl::generateStats](https://github.com/envoyproxy/envoy/blob/8188e232a9e0b15111d30f4724cbc7bf77d3964a/source/common/upstream/upstream_impl.cc#L641)
   and its
   [MAKE_STAT_NAMES_STRUCT](https://github.com/envoyproxy/envoy/blob/8188e232a9e0b15111d30f4724cbc7bf77d3964a/include/envoy/upstream/upstream.h#L646).
   invocation.
 * An explicit symbol-table lookup, via `StatNamePool` or `StatNameSet` can be
   made in the hot path.

It is difficult to search for those scenarios in the source code or prevent them
with a format-check, but we can determine whether symbol-table lookups are
occurring during via an admin endpoint that shows 20 recent lookups by name, at
`ENVOY_HOST:ADMIN_PORT/stats?recentlookups`.

### Symbol Table Class Overview

Class | Superclass | Description
-----| ---------- | ---------
SymbolTable | | Holds a table of dot-separated names with shared tokens
StatName | | Provides an API and a view into a StatName (dynamic or symbolized). Like absl::string_view, the backing store must be separately maintained.
StatNameStorageBase | | Holds storage (an array of bytes) for a dynamic or symbolized StatName
StatNameStorage  | StatNameStorageBase | Holds storage for a symbolized StatName. Must be explicitly freed (not just destructed).
StatNameManagedStorage | StatNameStorage | Like StatNameStorage, but is 8 bytes larger, and can be destructed without free().
StatNameDynamicStorage | StatNameStorageBase | Holds StatName storage for a dynamic (not symbolized) StatName.
StatNamePool | | Holds backing store for any number of symbolized StatNames.
StatNameDynamicPool | | Holds backing store for any number of dynamic StatNames.
StatNameList | | Provides packed backing store for an ordered collection of StatNames, that are only accessed sequentially. Used for MetricImpl.
StatNameStorageSet | | Implements a set of StatName with lookup via StatName. Used for rejected stats.
StatNameSet | | Implements a set of StatName with lookup via string_view. Used to remember well-known names during startup, e.g. Redis commands.

### Hot Restart

Continuity of stat counters and gauges over hot-restart is supported. This occurs via
a sequence of RPCs from parent to child, issued while child is in lame-duck. These
RPCs contain a map of stat-name strings to values.

One implementation complexity is that when decoding these names in the child, we
must know which segments of the stat names were encoded dynamically. This is
implemented by sending an auxiliary map of stat-name strings to lists of spans,
where the spans identify dynamic segments.

Dynamic segments are rare, used only by Dynamo, Mongo, IP Tagging Filter, Fault
Filter, and `x-envoy-upstream-alt-stat-name` as of this writing. So in most
cases this dynamic-segment map is empty.

## Tags and Tag Extraction

TBD

## Disabling statistics by substring or regex

TBD

## Stats Memory Tests

Regardless of the underlying data structures used to implement statistics,
memory usage will grow with the number of hosts and clusters. When a PR is
issued that adds new per-host or per-cluster stats, this will have a
multiplicative effect on consumed memory. This can become significant for
deployments with O(10k) clusters or hosts.

To improve visibility for this memory growth, there are [memory-usage
integration
tests](https://github.com/envoyproxy/envoy/blob/main/test/integration/stats_integration_test.cc).

If a PR fails the tests in that file due to unexpected memory consumption, it
gives the author and reviewer an opportunity to consider the cost/value of the
new stats. If the test fails because the new byte-count is lower, then all
that's needed is to lock in the improvement by updating the expected values. If
the new per-cluster or per-host memory consumption is higher, then we must
decide whether the value from the added stats justify the overhead for all Envoy
deployments. In either case, we must update the golden values and add a comment
to the table in the test indicating the memory impact of each PR.

Developers trying to can iterate through changes in these tests locally with:

```bash
  bazel test -c opt --test_env=ENVOY_MEMORY_TEST_EXACT=true \
      test/integration:stats_integration_test
```

## Debugging Symbol Table Assertions

If you are visiting this section because you saw a message like:

```bash
[...][16][critical][assert] [source/common/stats/symbol_table.cc:341] assert failure:
decode_search != decode_map_.end(). Details: Please see
https://github.com/envoyproxy/envoy/blob/main/source/docs/stats.md#debugging-symbol-table-assertions
```
then you have come to the right place.

In production, there is generally one `SymbolTable` per process, except in the 3
or 4 places where IsolatedStoreImpl is deliberately instantiated. In those scenarios,
we don't expect names from these stores to be joined together.

In tests, however, most of the Envoy mock structures do not allow any context to
be passed into constructors. So each mock structure instance that requires a
symbol table must instantiate its own. This is fine if they are truly isolated,
but in a number of scenarios, StatNames from different structures are joined
together during stat construction. Comingling of StatNames from different symbol
tables does not work, and the first evidence of this is usually an assertion on
the `decode_map_` lookup in SymbolTableImpl::incRefCount.

To avoid this assertion, we must ensure that the symbols being combined all come
from the same symbol table. To facilitate this, a test-only global singleton can
be instantiated, via either `Stats::TestUtil::TestSymbolTable` or
`Stats::TestUtil::TestStore`. All such structures use a singleton symbol-table
whose lifetime is a single test method. This should resolve the assertion.


Deferred Initialization of Stats
================================

When :ref:`enable_deferred_creation_stats <envoy_v3_api_field_config.bootstrap.v3.Bootstrap.deferred_stat_options>`
is enabled in Bootstrap, for stats that are deferred creation compatible, the actual stats struct creation
is deferred to first access of any member of that stats, i.e. instantiation only happens when an invocation on operator "*" or "->" happens.
