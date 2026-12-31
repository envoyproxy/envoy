#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "envoy/common/optref.h"
#include "envoy/common/pure.h"
#include "envoy/event/dispatcher.h"
#include "envoy/stats/histogram.h"
#include "envoy/stats/scope.h"
#include "envoy/stats/stats.h"
#include "envoy/stats/stats_matcher.h"
#include "envoy/stats/tag_producer.h"
#include "envoy/thread_local/thread_local.h"

namespace Envoy {
namespace Stats {

class Sink;
class SinkPredicates;
class StatNamePool;

/**
 * Registry of per-dispatcher queues for deferring off-main-thread release of stat references
 * captured in snapshots. Owned by a store so concurrent snapshot releases from the same store
 * coalesce onto one queue per dispatcher and share a per-iteration release budget.
 */
class SnapshotReleaseRegistry {
public:
  virtual ~SnapshotReleaseRegistry() = default;

  /**
   * Enqueues `stats` to be released on `dispatcher`, draining at most `chunk_size` references per
   * event-loop iteration.
   */
  virtual void enqueue(Event::Dispatcher& dispatcher, std::vector<RefcountPtr<Metric>>&& stats,
                       size_t chunk_size) PURE;
};
using SnapshotReleaseRegistrySharedPtr = std::shared_ptr<SnapshotReleaseRegistry>;

/**
 * Store keeps track of all Scopes created in it, and the Scopes manage
 * individual stats. Each stat is defined in a scope. There is a single root
 * scope created in the Store, and more sub-scopes can be created. Scopes do not
 * own the scopes created underneath; they are managed by the return
 * SharePtr. However, sub-scopes combine the prefixes from their parental chain.
 *
 * Stores enable iteration over all stats in its transitively owned Scopes,
 *
 * There is typically one Store instance in a test or binary, though Isolated
 * Stores can be created in some scenarios. Stores are typically allocated
 * as part of other objects or via std::unique_ptr.
 *
 * In contrast, Scopes are managed via shared_ptr, unique nickname
 * ScopeSharedPtr, and should not be directly instantiated or allocated via
 * std::unique_ptr.
 *
 * A reference to the root-scope held by the Store until it shuts down. Holding
 * onto a reference to the root-scope's shared_ptr that outlives the Store is
 * not allowed.
 */
class Store {
public:
  virtual ~Store() = default;

  /**
   * @return the root scope (creating it if necessary)
   */
  virtual ScopeSharedPtr rootScope() PURE;

  /**
   * @return the root scope (creating it if necessary)
   */
  virtual ConstScopeSharedPtr constRootScope() const PURE;

  /**
   * @return The symbol table.
   **/
  virtual const SymbolTable& constSymbolTable() const PURE;

  /**
   * @return The symbol table.
   **/
  virtual SymbolTable& symbolTable() PURE;

  /**
   * Deliver an individual histogram value to all registered sinks.
   */
  virtual void deliverHistogramToSinks(const Histogram& histogram, uint64_t value) PURE;

  /**
   * Iterate over all stats. Note, that implementations can potentially hold on
   * to a mutex that will deadlock if the passed in functors try to create or
   * delete a stat. Also note that holding onto the stat or scope reference
   * after forEach* is not supported, as scope/stat deletions can occur in any
   * thread. Implementation locks ensures the stat/scope is valid until the
   * f_stat returns. To read the stats of a store after the iteration, such as
   * across main-thread callbacks or with no stats lock held, capture them in a
   * `Stats::StatSnapshot` or `Stats::StoreSnapshot`.
   *
   * @param f_size functor that is provided the current number of all
   * stats. Note that this is called only once, prior to any calls to f_stat.
   * @param f_stat functor that is provided one stat at a time from the stats
   * container.
   */
  virtual void forEachCounter(SizeFn f_size, StatFn<Counter> f_stat) const PURE;
  virtual void forEachGauge(SizeFn f_size, StatFn<Gauge> f_stat) const PURE;
  virtual void forEachTextReadout(SizeFn f_size, StatFn<TextReadout> f_stat) const PURE;
  virtual void forEachHistogram(SizeFn f_size, StatFn<ParentHistogram> f_stat) const PURE;
  virtual void forEachScope(SizeFn f_size, StatFn<const Scope> f_stat) const PURE;

  /**
   * Delete unused metrics from all the evictable scope caches, and mark the rest as unused.
   */
  virtual void evictUnused() PURE;

  /**
   * Returns the calling thread's eviction generation. It advances after that thread's scope
   * caches have been cleared by an eviction pass, before the pass releases its metrics on the
   * main thread. Passes that evict no metrics do not advance the generation.
   *
   * Thread-local consumers can compare this value before using cached metric pointers and discard
   * their cache when it changes. Across dispatcher callbacks, holding a `ScopeSharedPtr` keeps
   * stats alive only for non-evictable scopes; holding evictable stats across callbacks requires a
   * snapshot such as `StatSnapshot`, `StoreSnapshot`, or `ScopeSnapshot` (or re-checking
   * `evictionGeneration()` and looking up the stat again on change). Generations are local to each
   * thread and must not be compared across threads.
   *
   * @return uint64_t the generation, or zero for stores without eviction notifications and before
   * threading is initialized. After threading shuts down it returns the maximum uint64_t value, so
   * a thread's generation never decreases and caches filled before shutdown are discarded.
   */
  virtual uint64_t evictionGeneration() const { return 0; }

  /**
   * @return a null counter that will ignore increments and always return 0.
   */
  virtual Counter& nullCounter() PURE;

  /**
   * @return a null gauge that will ignore set() calls and always return 0.
   */
  virtual Gauge& nullGauge() PURE;

  /**
   * Iterate over all stats that need to be flushed to sinks. Note, that implementations can
   * potentially hold on to a mutex that will deadlock if the passed in functors try to create
   * or delete a stat.
   * @param f_size functor that is provided the number of all stats that will be flushed to sinks.
   * Note that this is called only once, prior to any calls to f_stat.
   * @param f_stat functor that is provided one stat that will be flushed to sinks, at a time.
   */
  virtual void forEachSinkedCounter(SizeFn f_size, StatFn<Counter> f_stat) const PURE;
  virtual void forEachSinkedGauge(SizeFn f_size, StatFn<Gauge> f_stat) const PURE;
  virtual void forEachSinkedTextReadout(SizeFn f_size, StatFn<TextReadout> f_stat) const PURE;
  virtual void forEachSinkedHistogram(SizeFn f_size, StatFn<ParentHistogram> f_stat) const PURE;

  /**
   * Calls 'fn' for every stat. Note that in the case of overlapping scopes, the
   * implementation may call fn more than one time for each stat. Implementations
   * may hold a store mutex while `fn` runs, so `fn` must not create or delete
   * stats, and the passed reference is valid only until `fn` returns. Iteration
   * stops if `fn` returns false.
   *
   * @param fn Function to be run for every stat, or until fn returns false.
   * @return false if fn returned false during iteration, true if every stat was hit.
   */
  virtual bool iterate(const IterateFn<Counter>& fn) const PURE;
  virtual bool iterate(const IterateFn<Gauge>& fn) const PURE;
  virtual bool iterate(const IterateFn<Histogram>& fn) const PURE;
  virtual bool iterate(const IterateFn<TextReadout>& fn) const PURE;

  // Delegate some methods to the root scope; these are exposed to make it more
  // convenient to use stats_macros.h. We may consider dropping them if desired,
  // when we resolve #24007 or in the next follow-up.
  Counter& counterFromString(const std::string& name) {
    return rootScope()->counterFromString(name);
  }
  Gauge& gaugeFromString(const std::string& name, Gauge::ImportMode import_mode) {
    return rootScope()->gaugeFromString(name, import_mode);
  }
  TextReadout& textReadoutFromString(const std::string& name) {
    return rootScope()->textReadoutFromString(name);
  }
  Histogram& histogramFromString(const std::string& name, Histogram::Unit unit) {
    return rootScope()->histogramFromString(name, unit);
  }

  /**
   * @return a scope of the given name.
   */
  ScopeSharedPtr createScope(absl::string_view name, bool evictable = false,
                             const ScopeStatsLimitSettings& limits = {},
                             StatsMatcherSharedPtr matcher = nullptr) {
    return rootScope()->createScope(name, evictable, limits, std::move(matcher));
  }
  ScopeSharedPtr createScopeWithTaggedName(absl::string_view base_name, TagStringViewSpan name_tags,
                                           absl::string_view tagged_name, bool evictable = false,
                                           const ScopeStatsLimitSettings& limits = {},
                                           StatsMatcherSharedPtr matcher = nullptr) {
    return rootScope()->createScopeWithTaggedName(base_name, name_tags, tagged_name, evictable,
                                                  limits, std::move(matcher));
  }

  /**
   * Extracts tags from the name and appends them to the provided StatNameTagVector.
   *     The StatName for the extracted tags will be saved in the provided pool.
   * @param name The stat name.
   * @param pool The pool to create the tags in.
   * @param stat_tags The stat name tags vector to append the tags to.
   */
  virtual void extractAndAppendTags(StatName name, StatNamePool& pool,
                                    StatNameTagVector& stat_tags) PURE;

  /**
   * Extracts tags from the name and appends them to the provided StatNameTagVector.
   *     The StatName for the extracted tags will be saved in the provided pool.
   * @param name The stat name.
   * @param pool The pool to create the tags in.
   * @param stat_tags The stat name tags vector to append the tags to.
   */
  virtual void extractAndAppendTags(absl::string_view name, StatNamePool& pool,
                                    StatNameTagVector& stat_tags) PURE;

  /**
   * Returns the store's registry for deferring off-main-thread snapshot stat releases. Every call
   * returns the same one, so that the store's snapshots share a per-iteration release budget. See
   * `Stats::createSnapshotReleaseRegistry()`. A store may return null only if it never drops its
   * references to its stats while it is alive, as then a snapshot never holds the last reference.
   */
  virtual SnapshotReleaseRegistrySharedPtr snapshotReleaseRegistry() const PURE;

  /**
   * Returns the configured fixed tags (which don't depend on the name of the stat). These are
   * not stored in the individual metrics; exporters add them to every metric they emit. The
   * returned reference stays valid until the tag producer is replaced.
   */
  virtual const TagVector& fixedTags() const PURE;
};

using StorePtr = std::unique_ptr<Store>;

/**
 * Callback invoked when a store's mergeHistogram() runs.
 */
using PostMergeCb = std::function<void()>;

/**
 * The root of the stat store.
 */
class StoreRoot : public Store {
public:
  /**
   * Add a sink that is used for stat flushing.
   */
  virtual void addSink(Sink& sink) PURE;

  /**
   * Set the given tag producer to control tags.
   */
  virtual void setTagProducer(TagProducerPtr&& tag_producer) PURE;

  /**
   * Attach a StatsMatcher to this StoreRoot to prevent the initialization of stats according to
   * some ruleset.
   * @param stats_matcher a StatsMatcher to attach to this StoreRoot.
   */
  virtual void setStatsMatcher(StatsMatcherPtr&& stats_matcher) PURE;

  /**
   * Attach a HistogramSettings to this StoreRoot to generate histogram configurations
   * according to some ruleset.
   */
  virtual void setHistogramSettings(HistogramSettingsConstPtr&& histogram_settings) PURE;

  /**
   * Selects whether scopes created by this store use the explicit-tags logic, which propagates
   * scope-level tags onto every stat. Must be called during single-threaded startup, before
   * scopes other than the root scope are created and before initializeThreading(); flipping it
   * afterwards is unsupported.
   */
  virtual void setUseExplicitTags(bool use_explicit_tags) PURE;

  /**
   * Initialize the store for threading. This will be called once after all worker threads have
   * been initialized. At this point the store can initialize itself for multi-threaded operation.
   */
  virtual void initializeThreading(Event::Dispatcher& main_thread_dispatcher,
                                   ThreadLocal::Instance& tls) PURE;

  /**
   * Shutdown threading support in the store. This is called once when the server is about to shut
   * down.
   */
  virtual void shutdownThreading() PURE;

  /**
   * Called during the flush process to merge all the thread local histograms. The passed in
   * callback will be called on the main thread, but it will happen after the method returns
   * which means that the actual flush process will happen on the main thread after this method
   * returns. It is expected that only one merge runs at any time and concurrent calls to this
   * method would be asserted.
   */
  virtual void mergeHistograms(PostMergeCb merge_complete_cb) PURE;

  /**
   * Set predicates for filtering stats to be flushed to sinks.
   * Note that if the sink predicates object is set, we do not send non-sink stats over to the
   * child process during hot restart. This will result in the admin stats console being wrong
   * during hot restart.
   */
  virtual void setSinkPredicates(std::unique_ptr<SinkPredicates>&& sink_predicates) PURE;

  virtual OptRef<SinkPredicates> sinkPredicates() PURE;
};

using StoreRootPtr = std::unique_ptr<StoreRoot>;

} // namespace Stats
} // namespace Envoy
