#include "source/common/stats/allocator.h"

#include <algorithm>
#include <cstdint>

#include "envoy/stats/sink.h"
#include "envoy/stats/stats.h"

#include "source/common/common/hash.h"
#include "source/common/common/lock_guard.h"
#include "source/common/common/logger.h"
#include "source/common/common/thread.h"
#include "source/common/common/thread_annotations.h"
#include "source/common/common/utility.h"
#include "source/common/stats/metric_impl.h"
#include "source/common/stats/stat_merger.h"
#include "source/common/stats/symbol_table.h"

#include "absl/container/flat_hash_set.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Stats {

const char Allocator::DecrementToZeroSyncPoint[] = "decrement-zero";

Allocator::TagExtractedNameInternTable::Chunk::Chunk() {
  for (auto& entry : entries) {
    entry.store(nullptr, std::memory_order_relaxed);
  }
}

Allocator::TagExtractedNameInternTable::TagExtractedNameInternTable() {
  for (auto& chunk : chunks_) {
    chunk.store(nullptr, std::memory_order_relaxed);
  }
}

Allocator::TagExtractedNameInternTable::~TagExtractedNameInternTable() {
  ASSERT(name_to_id_.empty());
  for (const auto& entry : entries_) {
    ASSERT(entry.ref_count == 0);
    ASSERT(!entry.storage.has_value());
  }
  for (auto& chunk : chunks_) {
    delete chunk.load(std::memory_order_relaxed);
  }
}

uint16_t Allocator::TagExtractedNameInternTable::intern(StatName name, StatName tag_extracted_name,
                                                        SymbolTable& symbol_table) {
  if (tag_extracted_name.empty()) {
    return EmptyTagExtractedName;
  }
  // Full stat names are unique across live metrics in Allocator, so untagged stats
  // (tag_extracted_name == name) cannot share a slot with other untagged stats. Delegating to
  // statName() avoids consuming table capacity while still avoiding a duplicate in StatNameList.
  if (tag_extracted_name == name) {
    return SameAsStatName;
  }

  auto iter = name_to_id_.find(tag_extracted_name);
  if (iter != name_to_id_.end()) {
    const uint16_t id = iter->second;
    ASSERT(entries_[id].ref_count > 0);
    ++entries_[id].ref_count;
    return id;
  }

  // Prefer recycled slot IDs before growing entries_; fall back to MetricImpl once at capacity.
  uint16_t id;
  if (!free_ids_.empty()) {
    id = free_ids_.back();
    free_ids_.pop_back();
  } else if (entries_.size() < MaxInternedTagExtractedNames) {
    id = static_cast<uint16_t>(entries_.size());
    entries_.emplace_back();
  } else {
    return NotInterned;
  }

  Entry& entry = entries_[id];
  ASSERT(entry.ref_count == 0);
  ASSERT(!entry.storage.has_value());
  // StatNameStorage owns its encoded bytes on the heap via unique_ptr, so later re-allocations of
  // entries_ do not move bytes; pointers stored in chunks_ and keys in name_to_id_ stay valid.
  entry.storage.emplace(tag_extracted_name, symbol_table);
  entry.ref_count = 1;

  const uint8_t* bytes = entry.storage->bytes();
  const uint32_t chunk_idx = id >> ChunkShift;
  const uint32_t slot_idx = id & (ChunkSize - 1);
  // All mutations are serialized by Allocator::mutex_, so the load here can be relaxed. Publish
  // the new storage bytes with release ordering so lock-free acquire loads in get() observe both
  // the chunk pointer and the initialized StatNameStorage bytes.
  Chunk* chunk = chunks_[chunk_idx].load(std::memory_order_relaxed);
  if (chunk == nullptr) {
    chunk = new Chunk();
    chunk->entries[slot_idx].store(bytes, std::memory_order_relaxed);
    chunks_[chunk_idx].store(chunk, std::memory_order_release);
  } else {
    chunk->entries[slot_idx].store(bytes, std::memory_order_release);
  }

  // Key name_to_id_ on the interned storage rather than the caller's transient tag_extracted_name.
  auto inserted = name_to_id_.emplace(entry.storage->statName(), id);
  ASSERT(inserted.second);
  return id;
}

void Allocator::TagExtractedNameInternTable::release(uint16_t id, SymbolTable& symbol_table) {
  if (id >= MaxInternedTagExtractedNames) {
    return;
  }
  Entry& entry = entries_[id];
  ASSERT(entry.ref_count > 0);
  if (--entry.ref_count > 0) {
    return;
  }

  const size_t erased = name_to_id_.erase(entry.storage->statName());
  ASSERT(erased == 1);

  Chunk* chunk = chunks_[id >> ChunkShift].load(std::memory_order_relaxed);
  ASSERT(chunk != nullptr);
  chunk->entries[id & (ChunkSize - 1)].store(nullptr, std::memory_order_relaxed);

  entry.storage->free(symbol_table);
  entry.storage.reset();
  free_ids_.push_back(id);
}

Allocator::~Allocator() {
  ASSERT(counters_.empty());
  ASSERT(gauges_.empty());

#ifndef NDEBUG
  // Move deleted stats into the sets for the ASSERTs in removeFromSetLockHeld to function.
  for (auto& counter : deleted_counters_) {
    auto insertion = counters_.insert(counter.get());
    // Assert that there were no duplicates.
    ASSERT(insertion.second);
  }
  for (auto& gauge : deleted_gauges_) {
    auto insertion = gauges_.insert(gauge.get());
    // Assert that there were no duplicates.
    ASSERT(insertion.second);
  }
  for (auto& text_readout : deleted_text_readouts_) {
    auto insertion = text_readouts_.insert(text_readout.get());
    // Assert that there were no duplicates.
    ASSERT(insertion.second);
  }
#endif
}

#ifndef ENVOY_CONFIG_COVERAGE
void Allocator::debugPrint() {
  Thread::LockGuard lock(mutex_);
  for (Counter* counter : counters_) {
    ENVOY_LOG_MISC(info, "counter: {}", symbolTable().toString(counter->statName()));
  }
  for (Gauge* gauge : gauges_) {
    ENVOY_LOG_MISC(info, "gauge: {}", symbolTable().toString(gauge->statName()));
  }
}
#endif

// Counter, Gauge and TextReadout inherit from RefcountInterface and
// Metric. MetricImpl takes care of most of the Metric API, but we need to cover
// symbolTable() here, which we don't store directly, but get it via the alloc,
// which we need in order to clean up the counter and gauge maps in that class
// when they are destroyed.
//
// We implement the RefcountInterface API to avoid weak counter and destructor overhead in
// shared_ptr.
template <class BaseClass> class StatsSharedImpl : public MetricImpl<BaseClass> {
public:
  StatsSharedImpl(StatName name, Allocator& alloc, StatName tag_extracted_name,
                  StatNameTagSpan stat_name_tags, uint16_t tag_extracted_name_id)
      : MetricImpl<BaseClass>(name,
                              tag_extracted_name_id ==
                                      Allocator::TagExtractedNameInternTable::NotInterned
                                  ? tag_extracted_name
                                  : StatName(),
                              stat_name_tags, alloc.symbolTable()),
        alloc_(alloc), tag_extracted_name_id_(tag_extracted_name_id) {}

  ~StatsSharedImpl() override {
    // MetricImpl must be explicitly cleared() before destruction, otherwise it
    // will not be able to access the SymbolTable& to free the symbols. An RAII
    // alternative would be to store the SymbolTable reference in the
    // MetricImpl, costing 8 bytes per stat.
    this->clear(symbolTable());
  }

  // Metric
  SymbolTable& symbolTable() final { return alloc_.symbolTable(); }
  StatName tagExtractedStatName() const override {
    if (tag_extracted_name_id_ < Allocator::MaxInternedTagExtractedNames) {
      // The tag-extracted name was interned.
      return alloc_.internedTagExtractedStatName(tag_extracted_name_id_);
    }
    if (tag_extracted_name_id_ == Allocator::TagExtractedNameInternTable::SameAsStatName) {
      return MetricImpl<BaseClass>::statName();
    }
    if (tag_extracted_name_id_ == Allocator::TagExtractedNameInternTable::EmptyTagExtractedName) {
      return StatName();
    }
    // Fall through to decoding the tag-extracted name in the usual way.
    return MetricImpl<BaseClass>::tagExtractedStatName();
  }
  bool used() const override { return flags_ & Metric::Flags::Used; }
  void markUnused() override { flags_ &= ~Metric::Flags::Used; }
  bool hidden() const override { return flags_ & Metric::Flags::Hidden; }
  bool noTagExtraction() const override { return flags_ & Metric::Flags::NoTagExtraction; }
  void markAsNoTagExtraction() override { flags_ |= Metric::Flags::NoTagExtraction; }

  // RefcountInterface
  void incRefCount() override { ref_count_.fetch_add(1, std::memory_order_relaxed); }
  bool decRefCount() override {
    // See tryDecRefCountFastPath() in refcount_ptr.h for the interleaving
    // analysis of the lock-free fast path.
    if (tryDecRefCountFastPath(ref_count_)) {
      return false;
    }
    // Another thread may call incRefCount at this point. The lock path still does the right thing
    // because the stat is not freed if ref_count_ is not 0.
    Thread::LockGuard lock(alloc_.mutex_);
    if (--ref_count_ == 0) {
      alloc_.sync().syncPoint(Allocator::DecrementToZeroSyncPoint);
      removeFromSetLockHeld();
      alloc_.releaseTagExtractedNameLockHeld(tag_extracted_name_id_);
      return true;
    }
    return false;
  }
  uint32_t use_count() const override { return ref_count_.load(std::memory_order_relaxed); }

  /**
   * We must atomically remove the counter/gauges from the allocator's sets when
   * our ref-count decrement hits zero. The counters and gauges are held in
   * distinct sets so we virtualize this removal helper.
   */
  virtual void removeFromSetLockHeld() ABSL_EXCLUSIVE_LOCKS_REQUIRED(alloc_.mutex_) PURE;

protected:
  Allocator& alloc_;

  // ref_count_ can be incremented as an atomic, without taking a new lock, as
  // the critical 0->1 transition occurs in makeCounter and makeGauge, which
  // already hold the lock. Increment also occurs when copying shared pointers,
  // but these are always in transition to ref-count 2 or higher, and thus
  // cannot race with a decrement to zero.
  //
  // Non-final decrements also avoid the lock, using a CAS loop that can never
  // reach zero. However, we must hold alloc_.mutex_ for a decrement that may
  // hit zero, so that we can atomically remove the stat from alloc_.counters_
  // or alloc_.gauges_; see decRefCount().
  std::atomic<uint32_t> ref_count_{0};

  std::atomic<uint16_t> flags_{0};

  // Index into Allocator::tag_extracted_names_, or one of its sentinel values.
  // Stored in the 2-byte padding after flags_ so StatsSharedImpl does not grow.
  const uint16_t tag_extracted_name_id_;
};

static_assert(sizeof(StatsSharedImpl<Counter>) ==
              sizeof(MetricImpl<Counter>) + sizeof(Allocator*) + sizeof(std::atomic<uint32_t>) +
                  sizeof(std::atomic<uint16_t>) + sizeof(uint16_t));

class CounterImpl : public StatsSharedImpl<Counter> {
public:
  CounterImpl(StatName name, Allocator& alloc, StatName tag_extracted_name,
              StatNameTagSpan stat_name_tags, uint16_t tag_extracted_name_id)
      : StatsSharedImpl(name, alloc, tag_extracted_name, stat_name_tags, tag_extracted_name_id) {}

  void removeFromSetLockHeld() ABSL_EXCLUSIVE_LOCKS_REQUIRED(alloc_.mutex_) override {
    const size_t count = alloc_.counters_.erase(statName());
    ASSERT(count == 1);
    alloc_.sinked_counters_.erase(this);
  }

  // Stats::Counter
  void add(uint64_t amount) override {
    // Note that a reader may see a new value but an old pending_increment_ or
    // used(). From a system perspective this should be eventually consistent.
    value_ += amount;
    pending_increment_ += amount;
    flags_ |= Flags::Used;
  }
  void inc() override { add(1); }
  uint64_t latch() override { return pending_increment_.exchange(0); }
  void reset() override { value_ = 0; }
  uint64_t value() const override { return value_; }

private:
  std::atomic<uint64_t> value_{0};
  std::atomic<uint64_t> pending_increment_{0};
};

class GaugeImpl : public StatsSharedImpl<Gauge> {
public:
  GaugeImpl(StatName name, Allocator& alloc, StatName tag_extracted_name,
            StatNameTagSpan stat_name_tags, ImportMode import_mode, uint16_t tag_extracted_name_id)
      : StatsSharedImpl(name, alloc, tag_extracted_name, stat_name_tags, tag_extracted_name_id) {
    switch (import_mode) {
    case ImportMode::Accumulate:
      flags_ |= Flags::LogicAccumulate;
      break;
    case ImportMode::NeverImport:
      flags_ |= Flags::NeverImport;
      break;
    case ImportMode::Uninitialized:
      // Note that we don't clear any flag bits for import_mode==Uninitialized,
      // as we may have an established import_mode when this stat was created in
      // an alternate scope. See
      // https://github.com/envoyproxy/envoy/issues/7227.
      break;
    case ImportMode::HiddenAccumulate:
      flags_ |= Flags::Hidden;
      flags_ |= Flags::LogicAccumulate;
      break;
    }
  }

  void removeFromSetLockHeld() override ABSL_EXCLUSIVE_LOCKS_REQUIRED(alloc_.mutex_) {
    const size_t count = alloc_.gauges_.erase(statName());
    ASSERT(count == 1);
    alloc_.sinked_gauges_.erase(this);
  }

  // Stats::Gauge
  void add(uint64_t amount) override {
    child_value_ += amount;
    flags_ |= Flags::Used;
  }
  void dec() override { sub(1); }
  void inc() override { add(1); }
  void set(uint64_t value) override {
    child_value_ = value;
    flags_ |= Flags::Used;
  }
  void sub(uint64_t amount) override {
    ASSERT(child_value_ >= amount);
    ASSERT(used() || amount == 0);
    child_value_ -= amount;
  }
  uint64_t value() const override { return child_value_ + parent_value_; }

  // TODO(diazalan): Rename importMode and to more generic name
  ImportMode importMode() const override {
    if (flags_ & Flags::NeverImport) {
      return ImportMode::NeverImport;
    } else if ((flags_ & Flags::Hidden) && (flags_ & Flags::LogicAccumulate)) {
      return ImportMode::HiddenAccumulate;
    } else if (flags_ & Flags::LogicAccumulate) {
      return ImportMode::Accumulate;
    }
    return ImportMode::Uninitialized;
  }

  // TODO(diazalan): Rename mergeImportMode and to more generic name
  void mergeImportMode(ImportMode import_mode) override {
    ImportMode current = importMode();
    if (current == import_mode) {
      return;
    }

    switch (import_mode) {
    case ImportMode::Uninitialized:
      // mergeImportNode(ImportMode::Uninitialized) is called when merging an
      // existing stat with importMode() == Accumulate or NeverImport.
      break;
    case ImportMode::Accumulate:
      ASSERT(current == ImportMode::Uninitialized);
      flags_ |= Flags::LogicAccumulate;
      break;
    case ImportMode::NeverImport:
      ASSERT(current == ImportMode::Uninitialized);
      // A previous revision of Envoy may have transferred a gauge that it
      // thought was Accumulate. But the new version thinks it's NeverImport, so
      // we clear the accumulated value.
      parent_value_ = 0;
      flags_ &= ~Flags::Used;
      flags_ |= Flags::NeverImport;
      break;
    case ImportMode::HiddenAccumulate:
      ASSERT(current == ImportMode::Uninitialized);
      flags_ |= Flags::Hidden;
      flags_ |= Flags::LogicAccumulate;
      break;
    }
  }

  void setParentValue(uint64_t value) override { parent_value_ = value; }

private:
  std::atomic<uint64_t> parent_value_{0};
  std::atomic<uint64_t> child_value_{0};
};

class TextReadoutImpl : public StatsSharedImpl<TextReadout> {
public:
  TextReadoutImpl(StatName name, Allocator& alloc, StatName tag_extracted_name,
                  StatNameTagSpan stat_name_tags, uint16_t tag_extracted_name_id)
      : StatsSharedImpl(name, alloc, tag_extracted_name, stat_name_tags, tag_extracted_name_id) {}

  void removeFromSetLockHeld() ABSL_EXCLUSIVE_LOCKS_REQUIRED(alloc_.mutex_) override {
    const size_t count = alloc_.text_readouts_.erase(statName());
    ASSERT(count == 1);
    alloc_.sinked_text_readouts_.erase(this);
  }

  // Stats::TextReadout
  void set(absl::string_view value) override {
    std::string value_copy(value);
    absl::MutexLock lock(mutex_);
    value_ = std::move(value_copy);
    flags_ |= Flags::Used;
  }
  std::string value() const override {
    absl::MutexLock lock(mutex_);
    return value_;
  }

private:
  mutable absl::Mutex mutex_;
  std::string value_ ABSL_GUARDED_BY(mutex_);
};

CounterSharedPtr Allocator::findCounter(StatName name) const {
  Thread::LockGuard lock(mutex_);
  auto iter = counters_.find(name);
  return iter != counters_.end() ? CounterSharedPtr(*iter) : nullptr;
}

GaugeSharedPtr Allocator::findGauge(StatName name) const {
  Thread::LockGuard lock(mutex_);
  auto iter = gauges_.find(name);
  return iter != gauges_.end() ? GaugeSharedPtr(*iter) : nullptr;
}

TextReadoutSharedPtr Allocator::findTextReadout(StatName name) const {
  Thread::LockGuard lock(mutex_);
  auto iter = text_readouts_.find(name);
  return iter != text_readouts_.end() ? TextReadoutSharedPtr(*iter) : nullptr;
}

CounterSharedPtr Allocator::makeCounter(StatName name, StatName tag_extracted_name,
                                        StatNameTagSpan stat_name_tags) {
  Thread::LockGuard lock(mutex_);
  ASSERT(!gauges_.contains(name));
  ASSERT(!text_readouts_.contains(name));
  auto iter = counters_.find(name);
  if (iter != counters_.end()) {
    return {*iter};
  }
  auto counter = CounterSharedPtr(makeCounterInternal(name, tag_extracted_name, stat_name_tags));
  counters_.insert(counter.get());
  // Add counter to sinked_counters_ if it matches the sink predicate.
  if (sink_predicates_ != nullptr && sink_predicates_->includeCounter(*counter)) {
    auto val = sinked_counters_.insert(counter.get());
    ASSERT(val.second);
  }
  return counter;
}

GaugeSharedPtr Allocator::makeGauge(StatName name, StatName tag_extracted_name,
                                    StatNameTagSpan stat_name_tags, Gauge::ImportMode import_mode) {
  Thread::LockGuard lock(mutex_);
  ASSERT(!counters_.contains(name));
  ASSERT(!text_readouts_.contains(name));
  auto iter = gauges_.find(name);
  if (iter != gauges_.end()) {
    return {*iter};
  }
  const uint16_t tag_extracted_name_id = internTagExtractedNameLockHeld(name, tag_extracted_name);
  auto gauge = GaugeSharedPtr(new GaugeImpl(name, *this, tag_extracted_name, stat_name_tags,
                                            import_mode, tag_extracted_name_id));
  gauges_.insert(gauge.get());
  // Add gauge to sinked_gauges_ if it matches the sink predicate.
  if (sink_predicates_ != nullptr && sink_predicates_->includeGauge(*gauge)) {
    auto val = sinked_gauges_.insert(gauge.get());
    ASSERT(val.second);
  }
  return gauge;
}

TextReadoutSharedPtr Allocator::makeTextReadout(StatName name, StatName tag_extracted_name,
                                                StatNameTagSpan stat_name_tags) {
  Thread::LockGuard lock(mutex_);
  ASSERT(!counters_.contains(name));
  ASSERT(!gauges_.contains(name));
  auto iter = text_readouts_.find(name);
  if (iter != text_readouts_.end()) {
    return {*iter};
  }
  const uint16_t tag_extracted_name_id = internTagExtractedNameLockHeld(name, tag_extracted_name);
  auto text_readout = TextReadoutSharedPtr(
      new TextReadoutImpl(name, *this, tag_extracted_name, stat_name_tags, tag_extracted_name_id));
  text_readouts_.insert(text_readout.get());
  // Add text_readout to sinked_text_readouts_ if it matches the sink predicate.
  if (sink_predicates_ != nullptr && sink_predicates_->includeTextReadout(*text_readout)) {
    auto val = sinked_text_readouts_.insert(text_readout.get());
    ASSERT(val.second);
  }
  return text_readout;
}

bool Allocator::isMutexLockedForTest() {
  bool locked = mutex_.tryLock();
  if (locked) {
    mutex_.unlock();
  }
  return !locked;
}

size_t Allocator::internedTagExtractedNameCountForTest() const {
  Thread::LockGuard lock(mutex_);
  return tag_extracted_names_.size();
}

Counter* Allocator::makeCounterInternal(StatName name, StatName tag_extracted_name,
                                        StatNameTagSpan stat_name_tags) {
  // Always invoked from makeCounter() while mutex_ is held (including via test overrides such as
  // NotifyingAllocator::makeCounterInternal).
  const uint16_t tag_extracted_name_id = [this, name,
                                          tag_extracted_name]() ABSL_NO_THREAD_SAFETY_ANALYSIS {
    return internTagExtractedNameLockHeld(name, tag_extracted_name);
  }();
  return new CounterImpl(name, *this, tag_extracted_name, stat_name_tags, tag_extracted_name_id);
}

void Allocator::forEachCounter(SizeFn f_size, StatFn<Counter> f_stat) const {
  Thread::LockGuard lock(mutex_);
  if (f_size != nullptr) {
    f_size(counters_.size());
  }
  for (auto& counter : counters_) {
    f_stat(*counter);
  }
}

void Allocator::forEachGauge(SizeFn f_size, StatFn<Gauge> f_stat) const {
  Thread::LockGuard lock(mutex_);
  if (f_size != nullptr) {
    f_size(gauges_.size());
  }
  for (auto& gauge : gauges_) {
    f_stat(*gauge);
  }
}

void Allocator::forEachTextReadout(SizeFn f_size, StatFn<TextReadout> f_stat) const {
  Thread::LockGuard lock(mutex_);
  if (f_size != nullptr) {
    f_size(text_readouts_.size());
  }
  for (auto& text_readout : text_readouts_) {
    f_stat(*text_readout);
  }
}

void Allocator::forEachSinkedCounter(SizeFn f_size, StatFn<Counter> f_stat) const {
  if (sink_predicates_ != nullptr) {
    Thread::LockGuard lock(mutex_);
    f_size(sinked_counters_.size());
    for (auto counter : sinked_counters_) {
      f_stat(*counter);
    }
  } else {
    forEachCounter(f_size, f_stat);
  }
}

void Allocator::forEachSinkedGauge(SizeFn f_size, StatFn<Gauge> f_stat) const {
  if (sink_predicates_ != nullptr) {
    Thread::LockGuard lock(mutex_);
    f_size(sinked_gauges_.size());
    for (auto gauge : sinked_gauges_) {
      f_stat(*gauge);
    }
  } else {
    forEachGauge(f_size, [&f_stat](Gauge& gauge) {
      if (!gauge.hidden()) {
        f_stat(gauge);
      }
    });
  }
}

void Allocator::forEachSinkedTextReadout(SizeFn f_size, StatFn<TextReadout> f_stat) const {
  if (sink_predicates_ != nullptr) {
    Thread::LockGuard lock(mutex_);
    f_size(sinked_text_readouts_.size());
    for (auto text_readout : sinked_text_readouts_) {
      f_stat(*text_readout);
    }
  } else {
    forEachTextReadout(f_size, f_stat);
  }
}

void Allocator::setSinkPredicates(std::unique_ptr<SinkPredicates>&& sink_predicates) {
  Thread::LockGuard lock(mutex_);
  ASSERT(sink_predicates_ == nullptr);
  sink_predicates_ = std::move(sink_predicates);
  sinked_counters_.clear();
  sinked_gauges_.clear();
  sinked_text_readouts_.clear();
  // Add counters to the set of sinked counters.
  for (auto& counter : counters_) {
    if (sink_predicates_->includeCounter(*counter)) {
      sinked_counters_.emplace(counter);
    }
  }
  // Add gauges to the set of sinked gauges.
  for (auto& gauge : gauges_) {
    if (sink_predicates_->includeGauge(*gauge)) {
      sinked_gauges_.insert(gauge);
    }
  }
  // Add text_readouts to the set of sinked text readouts.
  for (auto& text_readout : text_readouts_) {
    if (sink_predicates_->includeTextReadout(*text_readout)) {
      sinked_text_readouts_.insert(text_readout);
    }
  }
}

void Allocator::markCounterForDeletion(const CounterSharedPtr& counter) {
  Thread::LockGuard lock(mutex_);
  auto iter = counters_.find(counter->statName());
  if (iter == counters_.end()) {
    // This has already been marked for deletion.
    return;
  }
  ASSERT(counter.get() == *iter);
  // Duplicates are ASSERTed in ~Allocator. These might occur if there was
  // a race bug in reference counting, causing a stat to be double-deleted.
  deleted_counters_.emplace_back(*iter);
  counters_.erase(iter);
  sinked_counters_.erase(counter.get());
}

void Allocator::markGaugeForDeletion(const GaugeSharedPtr& gauge) {
  Thread::LockGuard lock(mutex_);
  auto iter = gauges_.find(gauge->statName());
  if (iter == gauges_.end()) {
    // This has already been marked for deletion.
    return;
  }
  ASSERT(gauge.get() == *iter);
  // Duplicates are ASSERTed in ~Allocator.
  deleted_gauges_.emplace_back(*iter);
  gauges_.erase(iter);
  sinked_gauges_.erase(gauge.get());
}

void Allocator::markTextReadoutForDeletion(const TextReadoutSharedPtr& text_readout) {
  Thread::LockGuard lock(mutex_);
  auto iter = text_readouts_.find(text_readout->statName());
  if (iter == text_readouts_.end()) {
    // This has already been marked for deletion.
    return;
  }
  ASSERT(text_readout.get() == *iter);
  // Duplicates are ASSERTed in ~Allocator.
  deleted_text_readouts_.emplace_back(*iter);
  text_readouts_.erase(iter);
  sinked_text_readouts_.erase(text_readout.get());
}

} // namespace Stats
} // namespace Envoy
