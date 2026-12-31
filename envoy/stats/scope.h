#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "envoy/common/optref.h"
#include "envoy/common/pure.h"
#include "envoy/stats/histogram.h"
#include "envoy/stats/refcount_ptr.h"
#include "envoy/stats/stats_matcher.h"
#include "envoy/stats/tag.h"

#include "source/common/stats/symbol_table.h"

namespace Envoy {
namespace Stats {

class Counter;
class Gauge;
class Histogram;
class NullGaugeImpl;
class Scope;
class Store;
class TextReadout;

using CounterOptConstRef = OptRef<const Counter>;
using GaugeOptConstRef = OptRef<const Gauge>;
using HistogramOptConstRef = OptRef<const Histogram>;
using TextReadoutOptConstRef = OptRef<const TextReadout>;
using ConstScopeSharedPtr = std::shared_ptr<const Scope>;
using ScopeSharedPtr = std::shared_ptr<Scope>;

// Settings for limiting the number of counters, gauges and histograms allowed
// in a scope. This currently only supports thread local stats.
struct ScopeStatsLimitSettings {
  // Max number of counters allowed in this scope. std::nullopt means no limit.
  std::optional<uint32_t> max_counters = std::nullopt;
  // Max number of gauges allowed in this scope. std::nullopt means no limit.
  std::optional<uint32_t> max_gauges = std::nullopt;
  // Max number of histograms allowed in this scope. std::nullopt means no limit.
  std::optional<uint32_t> max_histograms = std::nullopt;
};

template <class StatType> using IterateFn = std::function<bool(StatType&)>;

/**
 * A named scope for stats. Scopes are a grouping of stats that can be acted on
 * as a unit if needed (for example to free/delete all of them).
 *
 * Every counters, gauges, histograms, and text-readouts is managed by a Scope.
 *
 * Scopes are managed by shared pointers. This makes it possible for the admin
 * stats handler to safely capture all the scope references and remain robust to
 * other threads deleting those scopes while rendering an admin stats page.
 *
 * It is invalid to allocate a Scope using std::unique_ptr or directly on the
 * stack.
 *
 * We use std::shared_ptr rather than Stats::RefcountPtr, which we use for other
 * stats, because:
 *  * existing uses of shared_ptr<Scope> exist in the Wasm extension and would
 *    need to be rewritten to allow for RefcountPtr<Scope>.
 *  * the main advantage of RefcountPtr is it's smaller per instance by 16
 *    bytes, but there are not typically enough scopes that the extra per-scope
 *    overhead would matter.
 *  * It's a little less coding to use enable_shared_from_this compared to
 *    adding a ref_count to the scope object, for each of its implementations.
 */
class Scope : public std::enable_shared_from_this<Scope> {
public:
  virtual ~Scope() = default;

  /** @return a shared_ptr for this */
  ScopeSharedPtr getShared() { return shared_from_this(); }

  /** @return a const shared_ptr for this */
  ConstScopeSharedPtr getConstShared() const { return shared_from_this(); }

  /**
   * Set a callback to be run when the scope is destroyed.
   *
   * The callback runs inline from the scope destructor, on whichever thread drops the last
   * reference to the scope. That may be a worker thread, and it may happen after the main thread
   * dispatcher (or the server that created the scope) has already been destroyed, for example when
   * the store retains the scope until it is itself destroyed. The callback must therefore be
   * thread-safe and must only capture state that is guaranteed to outlive the scope, and it must
   * not post to or otherwise depend on a dispatcher.
   * @param callback the callback to run.
   */
  virtual void setCleanupCallback(std::function<void()> callback) = 0;

  /**
   * Allocate a new scope. NOTE: The implementation should correctly handle overlapping scopes
   * that point to the same reference counted backing stats. This allows a new scope to be
   * gracefully swapped in while an old scope with the same name is being destroyed.
   *
   * See also scopeFromStatName, which is preferred.
   *
   * @param name supplies the scope's namespace prefix.
   * @param evictable whether unused metrics can be deleted from the scope caches. This requires
   * that the metrics are not stored by reference.
   * @param limits metric limits for counters, gauges and histograms allowed in this scope.
   * @param matcher optional per-scope stats matcher; replaces the store-level matcher when set.
   * NOTE: If the scope specific matcher is set, then the sub scope will inherit the same matcher
   * unless another matcher is explicitly set.
   */
  ScopeSharedPtr createScope(absl::string_view name, bool evictable = false,
                             const ScopeStatsLimitSettings& limits = {},
                             StatsMatcherSharedPtr matcher = nullptr) {
    return createScopeWithTaggedName(name, {}, absl::string_view{}, evictable, limits,
                                     std::move(matcher));
  }

  /**
   * Allocate a new scope, optionally supplying tags and a pre-built tagged name (with tag values
   * interleaved). NOTE: The behavior is implementation-defined for now because both legacy and
   * explicit-tags scopes are still supported.
   *
   * @param base_name supplies the scope's tag-extracted name.
   * @param name_tags tags to associate with (and propagate from) the scope, as string_view pairs.
   * @param tagged_name tagged_name optional explicit flat name with tag values included in the
   * specified order. If tagged_name is empty, the scope implementation may derive the tagged name
   * by joining the base_name and name_tags.
   * @param evictable whether unused metrics can be deleted from the scope caches.
   * @param limits metric limits for counters, gauges and histograms allowed in this scope.
   * @param matcher optional per-scope stats matcher; replaces the store-level matcher when set.
   */
  virtual ScopeSharedPtr createScopeWithTaggedName(absl::string_view base_name,
                                                   TagStringViewSpan name_tags,
                                                   absl::string_view tagged_name,
                                                   bool evictable = false,
                                                   const ScopeStatsLimitSettings& limits = {},
                                                   StatsMatcherSharedPtr matcher = nullptr) PURE;

  /**
   * Allocate a new scope. NOTE: The implementation should correctly handle overlapping scopes
   * that point to the same reference counted backing stats. This allows a new scope to be
   * gracefully swapped in while an old scope with the same name is being destroyed.
   *
   * @param name supplies the scope's namespace prefix.
   * @param evictable whether unused metrics can be deleted from the scope caches. This requires
   * that the metrics are not stored by reference.
   * @param limits metric limits for counters, gauges and histograms allowed in this scope.
   * @param matcher optional per-scope stats matcher; replaces the store-level matcher when set.
   * NOTE: If the scope specific matcher is set, then the sub scope will inherit the same matcher
   * unless another matcher is explicitly set.
   */
  ScopeSharedPtr scopeFromStatName(StatName name, bool evictable = false,
                                   const ScopeStatsLimitSettings& limits = {},
                                   StatsMatcherSharedPtr matcher = nullptr) {
    return scopeFromTaggedName(name, {}, StatName(), evictable, limits, std::move(matcher));
  }

  /**
   * Allocate a new scope from a StatName, optionally supplying tags and a pre-built tagged name
   * (with tag values interleaved). See the `createScopeWithTaggedName` variant for details and
   * notes.
   *
   * @param base_name supplies the scope's tag-extracted name.
   * @param name_tags tags to associate with (and propagate from) the scope.
   * @param tagged_name tagged_name optional explicit flat name with tag values included in the
   * specified order. If tagged_name is empty, the scope implementation may derive the tagged name
   * by joining the base_name and name_tags.
   * @param evictable whether unused metrics can be deleted from the scope caches.
   * @param limits metric limits for counters, gauges and histograms allowed in this scope.
   * @param matcher optional per-scope stats matcher; replaces the store-level matcher when set.
   */
  virtual ScopeSharedPtr scopeFromTaggedName(StatName base_name, StatNameTagSpan name_tags,
                                             StatName tagged_name, bool evictable = false,
                                             const ScopeStatsLimitSettings& limits = {},
                                             StatsMatcherSharedPtr matcher = nullptr) PURE;

  /**
   * Creates a Counter from the tag-extracted name, tags and an optional pre-built tagged name.
   * @param base_name The tag-extracted name of the stat, obtained from the SymbolTable.
   * @param name_tags optionally specified tags.
   * @param tagged_name tagged_name optional explicit flat name with tag values included in the
   * specified order. If tagged_name is empty, the scope implementation may derive the tagged name
   * by joining the base_name and name_tags.
   *
   * @return a counter within the scope's namespace.
   */
  virtual Counter& counterFromTaggedName(StatName base_name,
                                         std::optional<StatNameTagSpan> name_tags,
                                         StatName tagged_name) PURE;

  /**
   * Creates a Gauge from the tag-extracted name, tags and an optional pre-built tagged name.
   * See the `counterFromTaggedName` variant for details and notes on name_tags and tagged_name.
   *
   * @param base_name The tag-extracted name of the stat (no tag values), obtained from the
   * SymbolTable.
   * @param name_tags optionally specified tags.
   * @param tagged_name tagged_name optional explicit flat name with tag values included in the
   * specified order. If tagged_name is empty, the scope implementation may derive the tagged name
   * by joining the base_name and name_tags.
   * @param import_mode Whether hot-restart should accumulate this value.
   * @return a gauge within the scope's namespace.
   */
  virtual Gauge& gaugeFromTaggedName(StatName base_name, std::optional<StatNameTagSpan> name_tags,
                                     StatName tagged_name, Gauge::ImportMode import_mode) PURE;

  /**
   * Creates a Histogram from the tag-extracted name, tags and an optional pre-built tagged name.
   * See the `counterFromTaggedName` variant for details and notes on name_tags and tagged_name.
   *
   * @param base_name The tag-extracted name of the stat (no tag values), obtained from the
   * SymbolTable.
   * @param name_tags optionally specified tags.
   * @param tagged_name tagged_name optional explicit flat name with tag values included in the
   * specified order. If tagged_name is empty, the scope implementation may derive the tagged name
   * by joining the base_name and name_tags.
   * @param unit The unit of measurement.
   * @return a histogram within the scope's namespace with a particular value type.
   */
  virtual Histogram& histogramFromTaggedName(StatName base_name,
                                             std::optional<StatNameTagSpan> name_tags,
                                             StatName tagged_name, Histogram::Unit unit) PURE;

  /**
   * Creates a TextReadout from the tag-extracted name, tags and an optional pre-built tagged name.
   * See the `counterFromTaggedName` variant for details and notes on name_tags and tagged_name.
   *
   * @param base_name The tag-extracted name of the stat (no tag values), obtained from the
   * SymbolTable.
   * @param name_tags optionally specified tags.
   * @param tagged_name tagged_name optional explicit flat name with tag values included in the
   * specified order. If tagged_name is empty, the scope implementation may derive the tagged name
   * by joining the base_name and name_tags.
   * @return a text readout within the scope's namespace.
   */
  virtual TextReadout& textReadoutFromTaggedName(StatName base_name,
                                                 std::optional<StatNameTagSpan> name_tags,
                                                 StatName tagged_name) PURE;

  /**
   * Creates a Counter from the stat name. Tag extraction will be performed on the name.
   * @param name The name of the stat, obtained from the SymbolTable.
   * @return a counter within the scope's namespace.
   */
  Counter& counterFromStatName(const StatName& name) {
    return counterFromTaggedName(name, std::nullopt, StatName());
  }
  /**
   * Creates a Counter from the stat name and tags. If tags are not provided, tag extraction
   * will be performed on the name.
   * @param name The name of the stat, obtained from the SymbolTable.
   * @param tags optionally specified tags.
   * @return a counter within the scope's namespace.
   */
  Counter& counterFromStatNameWithTags(const StatName& name, StatNameTagVectorOptConstRef tags) {
    return counterFromTaggedName(name, toTagSpan(tags), StatName());
  }

  /**
   * Re-materializes a Counter during hot restart stat merging from a fully-resolved stat name
   * together with the tag-extracted name and tags captured from the parent process, WITHOUT
   * re-deriving tags from the name. Counters created with programmatic tags embed their tag
   * values in the flat name; the parent transmits the tag metadata so the child can re-create
   * the counter with identical labels instead of letting the merge create it with empty tags,
   * which would otherwise win the central-cache slot and permanently strip the programmatic
   * tags.
   *
   * Tag-aware scope implementations implement this by delegating to counterFromTaggedName,
   * which retains the metadata. Legacy scope implementations intentionally drop tag metadata on
   * that path (they cannot compose tag-extracted names with their prefix in general), so they
   * instead honor the components, which arrive fully resolved.
   *
   * This assumes the parent and child processes use the same scope implementation across the hot
   * restart: tagged_name is taken verbatim as the child's cache key rather than being re-derived,
   * so a mismatch in how the two processes compose flat names is not supported.
   * @param tagged_name the complete flat stat name (with tag values) recovered from the parent,
   *                  matching what the child independently creates for the same stat.
   * @param base_name the stat name with tag values removed.
   * @param tags the tag name/value pairs.
   * @return a counter within the scope's namespace.
   */
  virtual Counter& counterFromMergedStatName(StatName tagged_name, StatName base_name,
                                             std::optional<StatNameTagSpan> tags) PURE;

  /**
   * TODO(#6667): this variant is deprecated: use counterFromStatName.
   * @param name The name, expressed as a string.
   * @return a counter within the scope's namespace.
   */
  virtual Counter& counterFromString(const std::string& name) PURE;

  /**
   * Creates a Gauge from the stat name. Tag extraction will be performed on the name.
   * @param name The name of the stat, obtained from the SymbolTable.
   * @param import_mode Whether hot-restart should accumulate this value.
   * @return a gauge within the scope's namespace.
   */
  Gauge& gaugeFromStatName(const StatName& name, Gauge::ImportMode import_mode) {
    return gaugeFromTaggedName(name, std::nullopt, StatName(), import_mode);
  }

  /**
   * Creates a Gauge from the stat name and tags. If tags are not provided, tag extraction
   * will be performed on the name.
   * @param name The name of the stat, obtained from the SymbolTable.
   * @param tags optionally specified tags.
   * @param import_mode Whether hot-restart should accumulate this value.
   * @return a gauge within the scope's namespace.
   */
  Gauge& gaugeFromStatNameWithTags(const StatName& name, StatNameTagVectorOptConstRef tags,
                                   Gauge::ImportMode import_mode) {
    return gaugeFromTaggedName(name, toTagSpan(tags), StatName(), import_mode);
  }

  /**
   * Re-materializes a Gauge during hot restart stat merging from a fully-resolved stat name
   * together with the tag-extracted name and tags captured from the parent process, WITHOUT
   * re-deriving tags from the name. See counterFromMergedStatName for the rationale and the
   * implementation contract.
   * @param tagged_name the complete flat stat name (with tag values) recovered from the parent.
   * @param base_name the stat name with tag values removed.
   * @param tags the tag name/value pairs.
   * @param import_mode Whether hot-restart should accumulate this value.
   * @return a gauge within the scope's namespace.
   */
  virtual Gauge& gaugeFromMergedStatName(StatName tagged_name, StatName base_name,
                                         std::optional<StatNameTagSpan> tags,
                                         Gauge::ImportMode import_mode) PURE;

  /**
   * TODO(#6667): this variant is deprecated: use gaugeFromStatName.
   * @param name The name, expressed as a string.
   * @param import_mode Whether hot-restart should accumulate this value.
   * @return a gauge within the scope's namespace.
   */
  virtual Gauge& gaugeFromString(const std::string& name, Gauge::ImportMode import_mode) PURE;

  /**
   * Creates a Histogram from the stat name. Tag extraction will be performed on the name.
   * @param name The name of the stat, obtained from the SymbolTable.
   * @param unit The unit of measurement.
   * @return a histogram within the scope's namespace with a particular value type.
   */
  Histogram& histogramFromStatName(const StatName& name, Histogram::Unit unit) {
    return histogramFromTaggedName(name, std::nullopt, StatName(), unit);
  }

  /**
   * Creates a Histogram from the stat name and tags. If tags are not provided, tag extraction
   * will be performed on the name.
   * @param name The name of the stat, obtained from the SymbolTable.
   * @param tags optionally specified tags.
   * @param unit The unit of measurement.
   * @return a histogram within the scope's namespace with a particular value type.
   */
  Histogram& histogramFromStatNameWithTags(const StatName& name, StatNameTagVectorOptConstRef tags,
                                           Histogram::Unit unit) {
    return histogramFromTaggedName(name, toTagSpan(tags), StatName(), unit);
  }

  /**
   * TODO(#6667): this variant is deprecated: use histogramFromStatName.
   * @param name The name, expressed as a string.
   * @param unit The unit of measurement.
   * @return a histogram within the scope's namespace with a particular value type.
   */
  virtual Histogram& histogramFromString(const std::string& name, Histogram::Unit unit) PURE;

  /**
   * Creates a TextReadout from the stat name. Tag extraction will be performed on the name.
   * @param name The name of the stat, obtained from the SymbolTable.
   * @return a text readout within the scope's namespace.
   */
  TextReadout& textReadoutFromStatName(const StatName& name) {
    return textReadoutFromTaggedName(name, std::nullopt, StatName());
  }

  /**
   * Creates a TextReadout from the stat name and tags. If tags are not provided, tag extraction
   * will be performed on the name.
   * @param name The name of the stat, obtained from the SymbolTable.
   * @param tags optionally specified tags.
   * @return a text readout within the scope's namespace.
   */
  TextReadout& textReadoutFromStatNameWithTags(const StatName& name,
                                               StatNameTagVectorOptConstRef tags) {
    return textReadoutFromTaggedName(name, toTagSpan(tags), StatName());
  }

  /**
   * TODO(#6667): this variant is deprecated: use textReadoutFromStatName.
   * @param name The name, expressed as a string.
   * @return a text readout within the scope's namespace.
   */
  virtual TextReadout& textReadoutFromString(const std::string& name) PURE;

  /**
   * @param The name of the stat, obtained from the SymbolTable.
   * @return a reference to a counter within the scope's namespace, if it exists.
   */
  virtual CounterOptConstRef findCounter(StatName name) const PURE;

  /**
   * @param The name of the stat, obtained from the SymbolTable.
   * @return a reference to a gauge within the scope's namespace, if it exists.
   */
  virtual GaugeOptConstRef findGauge(StatName name) const PURE;

  /**
   * @param The name of the stat, obtained from the SymbolTable.
   * @return a reference to a histogram within the scope's namespace, if it
   * exists.
   */
  virtual HistogramOptConstRef findHistogram(StatName name) const PURE;

  /**
   * @param The name of the stat, obtained from the SymbolTable.
   * @return a reference to a text readout within the scope's namespace, if it exists.
   */
  virtual TextReadoutOptConstRef findTextReadout(StatName name) const PURE;

  /**
   * @return a reference to the symbol table.
   */
  virtual const SymbolTable& constSymbolTable() const PURE;
  virtual SymbolTable& symbolTable() PURE;

  /**
   * @return whether stats may be evicted from this scope while it is alive. If false, holding the
   *         scope is enough to keep its stats alive. Defaults to true, which is always safe;
   *         scopes that never evict can return false to avoid per-stat references in admin /stats.
   */
  virtual bool evictable() const { return true; }

  /**
   * Calls 'fn' for every counter in this scope. Implementations may hold a store
   * mutex while `fn` runs, so `fn` must not create or delete stats, and the
   * passed reference is valid only until `fn` returns. Iteration stops if `fn`
   * returns false.
   *
   * In this and the other iterate() overloads, implementations must pass only
   * stats that they, or their store, hold a counted reference to until `fn`
   * returns, as `fn` may take another reference; see `Stats::ScopeSnapshot`.
   *
   * @param fn Function to be run for every counter, or until fn returns false.
   * @return false if fn(counter) returned false during iteration, true if every counter was hit.
   */
  virtual bool iterate(const IterateFn<Counter>& fn) const PURE;

  /**
   * Calls 'fn' for every gauge in this scope. Implementations may hold a store
   * mutex while `fn` runs, so `fn` must not create or delete stats, and the
   * passed reference is valid only until `fn` returns. Iteration stops if `fn`
   * returns false.
   *
   * @param fn Function to be run for every gauge, or until fn returns false.
   * @return false if fn(gauge) returned false during iteration, true if every gauge was hit.
   */
  virtual bool iterate(const IterateFn<Gauge>& fn) const PURE;

  /**
   * Calls 'fn' for every histogram in this scope. Implementations may hold a
   * store mutex while `fn` runs, so `fn` must not create or delete stats, and
   * the passed reference is valid only until `fn` returns. Iteration stops if
   * `fn` returns false.
   *
   * @param fn Function to be run for every histogram, or until fn returns false.
   * @return false if fn(histogram) returned false during iteration, true if every histogram was
   *         hit.
   */
  virtual bool iterate(const IterateFn<Histogram>& fn) const PURE;

  /**
   * Calls 'fn' for every text readout in this scope. Implementations may hold a
   * store mutex while `fn` runs, so `fn` must not create or delete stats, and
   * the passed reference is valid only until `fn` returns. Iteration stops if
   * `fn` returns false.
   *
   * @param fn Function to be run for every text readout, or until fn returns false.
   * @return false if fn(text_readout) returned false during iteration, true if every text readout
   *         was hit.
   */
  virtual bool iterate(const IterateFn<TextReadout>& fn) const PURE;

  /**
   * @return the aggregated prefix for this scope. A trailing dot is not
   * included, even if one was supplied when creating the scope. If this is a
   * nested scope, it will include names from every level. E.g.
   *     store.createScope("foo").createScope("bar").prefix() will be the StatName "foo.bar"
   */
  virtual StatName prefix() const PURE;

  /**
   * @return a reference to the Store object that owns this scope.
   */
  virtual Store& store() PURE;
  virtual const Store& constStore() const PURE;

  // Converts the legacy optional-vector-reference tag representation accepted by the deprecated
  // *FromStatNameWithTags convenience methods into the span representation taken by the new
  // *FromStatName virtual methods. The returned span aliases the caller-owned vector and must only
  // be used for the duration of the (synchronous) call.
  static std::optional<StatNameTagSpan> toTagSpan(StatNameTagVectorOptConstRef tags) {
    if (tags.has_value()) {
      return StatNameTagSpan(tags.ref());
    }
    return std::nullopt;
  }
};

} // namespace Stats
} // namespace Envoy
