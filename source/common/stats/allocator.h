#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <optional>
#include <vector>

#include "envoy/stats/sink.h"
#include "envoy/stats/stats.h"

#include "source/common/common/non_copyable.h"
#include "source/common/common/thread.h"
#include "source/common/common/thread_synchronizer.h"
#include "source/common/stats/metric_impl.h"
#include "source/common/stats/symbol_table.h"

#include "absl/container/flat_hash_set.h"

namespace Envoy {
namespace Stats {

/**
 * Helper class for Store to manage memory for statistics.
 */
class Allocator {
public:
  static const char DecrementToZeroSyncPoint[];

  Allocator(SymbolTable& symbol_table) : symbol_table_(symbol_table) {}
  virtual ~Allocator();

  /**
   * Finds an existing stat by its full name without creating one. Stats marked for deletion are
   * skipped. These take the allocator's lock, so never call them from a forEach functor or a sink
   * predicate.
   * @param name the full name of the stat.
   * @return a shared pointer to the stat, or nullptr when no stat of that type has this name.
   */
  CounterSharedPtr findCounter(StatName name) const;
  GaugeSharedPtr findGauge(StatName name) const;
  TextReadoutSharedPtr findTextReadout(StatName name) const;

  /**
   * @param name the full name of the stat.
   * @param tag_extracted_name the name of the stat with tag-values stripped out.
   * @param tags the tag values.
   * @return CounterSharedPtr a counter.
   */
  CounterSharedPtr makeCounter(StatName name, StatName tag_extracted_name,
                               StatNameTagSpan stat_name_tags);

  /**
   * @param name the full name of the stat.
   * @param tag_extracted_name the name of the stat with tag-values stripped out.
   * @param stat_name_tags the tag values.
   * @return GaugeSharedPtr a gauge.
   */
  GaugeSharedPtr makeGauge(StatName name, StatName tag_extracted_name,
                           StatNameTagSpan stat_name_tags, Gauge::ImportMode import_mode);

  /**
   * @param name the full name of the stat.
   * @param tag_extracted_name the name of the stat with tag-values stripped out.
   * @param tags the tag values.
   * @return TextReadoutSharedPtr a text readout.
   */
  TextReadoutSharedPtr makeTextReadout(StatName name, StatName tag_extracted_name,
                                       StatNameTagSpan stat_name_tags);
  SymbolTable& symbolTable() { return symbol_table_; }
  const SymbolTable& constSymbolTable() const { return symbol_table_; }

  /**
   * Iterate over all stats. Note, that implementations can potentially hold on to a mutex that
   * will deadlock if the passed in functors try to create or delete a stat.
   * @param f_size functor that is provided the current number of all stats. Note that this is
   * called only once, prior to any calls to f_stat.
   * @param f_stat functor that is provided one stat at a time from the stats container.
   */
  void forEachCounter(SizeFn, StatFn<Counter>) const;
  void forEachGauge(SizeFn, StatFn<Gauge>) const;
  void forEachTextReadout(SizeFn, StatFn<TextReadout>) const;

  /**
   * Iterate over all stats that need to be flushed to sinks. Note, that implementations can
   * potentially hold on to a mutex that will deadlock if the passed in functors try to create
   * or delete a stat.
   * @param f_size functor that is provided the number of all stats that will be flushed to sinks.
   * Note that this is called only once, prior to any calls to f_stat.
   * @param f_stat functor that is provided one stat that will be flushed to sinks, at a time.
   */
  void forEachSinkedCounter(SizeFn f_size, StatFn<Counter> f_stat) const;
  void forEachSinkedGauge(SizeFn f_size, StatFn<Gauge> f_stat) const;
  void forEachSinkedTextReadout(SizeFn f_size, StatFn<TextReadout> f_stat) const;

  /**
   * Set the predicates to filter stats for sink.
   */
  void setSinkPredicates(std::unique_ptr<SinkPredicates>&& sink_predicates);
#ifndef ENVOY_CONFIG_COVERAGE
  void debugPrint();
#endif

  /**
   * @return a thread synchronizer object used for reproducing a race-condition in tests.
   */
  Thread::ThreadSynchronizer& sync() { return sync_; }

  /**
   * @return whether the allocator's mutex is locked, exposed for testing purposes.
   */
  bool isMutexLockedForTest();

  /**
   * @return the number of currently interned distinct tag-extracted stat names, exposed for
   * testing purposes.
   */
  size_t internedTagExtractedNameCountForTest() const;

  /**
   * Maximum number of distinct tag-extracted stat names interned per Allocator.
   */
  static constexpr uint16_t MaxInternedTagExtractedNames = 8192;

  /**
   * Mark rejected stats as deleted by moving them to a different vector, so they don't show up
   * when iterating over stats, but prevent crashes when trying to access references to them.
   * Note that allocating a stat with the same name after calling this will
   * return a new stat. Hence callers should seek to avoid this situation, as is
   * done in ThreadLocalStore.
   */
  void markCounterForDeletion(const CounterSharedPtr& counter);
  void markGaugeForDeletion(const GaugeSharedPtr& gauge);
  void markTextReadoutForDeletion(const TextReadoutSharedPtr& text_readout);

protected:
  virtual Counter* makeCounterInternal(StatName name, StatName tag_extracted_name,
                                       StatNameTagSpan stat_name_tags);

private:
  template <class BaseClass> friend class StatsSharedImpl;
  friend class CounterImpl;
  friend class GaugeImpl;
  friend class TextReadoutImpl;

  // A mutex is needed here to protect both the stats_ object from both
  // alloc() and free() operations. Although alloc() operations are called under existing locking,
  // free() operations are made from the destructors of the individual stat objects, which are not
  // protected by locks.
  mutable Thread::MutexBasicLockable mutex_;

  StatSet<Counter> counters_ ABSL_GUARDED_BY(mutex_);
  StatSet<Gauge> gauges_ ABSL_GUARDED_BY(mutex_);
  StatSet<TextReadout> text_readouts_ ABSL_GUARDED_BY(mutex_);

  template <typename StatType> using StatPointerSet = absl::flat_hash_set<StatType*>;
  // Stat pointers that participate in the flush to sink process.
  StatPointerSet<Counter> sinked_counters_ ABSL_GUARDED_BY(mutex_);
  StatPointerSet<Gauge> sinked_gauges_ ABSL_GUARDED_BY(mutex_);
  StatPointerSet<TextReadout> sinked_text_readouts_ ABSL_GUARDED_BY(mutex_);

  // Bounded, reference-counted table of canonical tag-extracted StatNames.
  //
  // Many metrics typically share a small set of distinct tag-extracted names. Interning them lets
  // StatsSharedImpl::tagExtractedStatName() resolve a 16-bit ID (stored in existing padding after
  // flags_) through a cache-resident table without chasing each metric's StatNameList::storage_
  // buffer, and avoids duplicating the tag-extracted name inside each metric's StatNameList.
  //
  // Mutations (intern/release) happen under Allocator::mutex_. Lookups by ID are lock-free:
  // entries are stored in lazily allocated fixed-size chunks whose pointers are never invalidated,
  // and a slot's storage remains live for as long as any metric holds a reference to its ID.
  class TagExtractedNameInternTable : NonCopyable {
  public:
    static constexpr uint32_t ChunkShift = 8;
    static constexpr uint32_t ChunkSize = 1u << ChunkShift;
    static constexpr uint32_t MaxChunks = MaxInternedTagExtractedNames / ChunkSize;
    // Sentinel: tag-extracted name equals statName(); resolved via MetricImpl::statName().
    static constexpr uint16_t SameAsStatName = 0xFFFD;
    // Sentinel: tag-extracted name is empty; resolved directly to StatName().
    static constexpr uint16_t EmptyTagExtractedName = 0xFFFE;
    // Sentinel: intern table was full; stored in and resolved via MetricImpl.
    static constexpr uint16_t NotInterned = 0xFFFF;
    static_assert(MaxInternedTagExtractedNames == ChunkSize * MaxChunks);
    static_assert(MaxInternedTagExtractedNames <= SameAsStatName);

    TagExtractedNameInternTable();
    ~TagExtractedNameInternTable();

    uint16_t intern(StatName name, StatName tag_extracted_name, SymbolTable& symbol_table);
    void release(uint16_t id, SymbolTable& symbol_table);
    size_t size() const { return name_to_id_.size(); }

    StatName get(uint16_t id) const {
      ASSERT(id < MaxInternedTagExtractedNames);
      const Chunk* chunk = chunks_[id >> ChunkShift].load(std::memory_order_acquire);
      ASSERT(chunk != nullptr);
      const uint8_t* bytes = chunk->entries[id & (ChunkSize - 1)].load(std::memory_order_acquire);
      ASSERT(bytes != nullptr);
      return StatName(bytes);
    }

  private:
    struct Chunk {
      Chunk();
      std::array<std::atomic<const uint8_t*>, ChunkSize> entries;
    };

    struct Entry {
      std::optional<StatNameStorage> storage;
      uint32_t ref_count{0};
    };

    // Lock-free lookup table; chunk pointers are written once (on lazy allocation) and deleted
    // only in ~TagExtractedNameInternTable().
    std::array<std::atomic<Chunk*>, MaxChunks> chunks_;

    // Metadata guarded externally by Allocator::mutex_.
    std::vector<Entry> entries_;
    std::vector<uint16_t> free_ids_;
    StatNameHashMap<uint16_t> name_to_id_;
  };

  uint16_t internTagExtractedNameLockHeld(StatName name, StatName tag_extracted_name)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
    return tag_extracted_names_.intern(name, tag_extracted_name, symbol_table_);
  }

  void releaseTagExtractedNameLockHeld(uint16_t id) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
    tag_extracted_names_.release(id, symbol_table_);
  }

  StatName internedTagExtractedStatName(uint16_t id) const { return tag_extracted_names_.get(id); }

  // Predicates used to filter stats to be flushed.
  std::unique_ptr<SinkPredicates> sink_predicates_;
  SymbolTable& symbol_table_;

  // Declared before deleted_*_ so it outlives stats released during Allocator destruction.
  TagExtractedNameInternTable tag_extracted_names_;

  Thread::ThreadSynchronizer sync_;

  // Retain storage for deleted stats; these are no longer in maps because
  // the matcher-pattern was established after they were created. Since the
  // stats are held by reference in code that expects them to be there, we
  // can't actually delete the stats.
  //
  // It seems like it would be better to have each client that expects a stat
  // to exist to hold it as (e.g.) a CounterSharedPtr rather than a Counter&
  // but that would be fairly complex to change.
  std::vector<CounterSharedPtr> deleted_counters_ ABSL_GUARDED_BY(mutex_);
  std::vector<GaugeSharedPtr> deleted_gauges_ ABSL_GUARDED_BY(mutex_);
  std::vector<TextReadoutSharedPtr> deleted_text_readouts_ ABSL_GUARDED_BY(mutex_);
};

} // namespace Stats
} // namespace Envoy
