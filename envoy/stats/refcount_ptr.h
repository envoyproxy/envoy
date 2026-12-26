#pragma once

#include <atomic>
#include <cstddef>
#include <type_traits>
#include <utility>

#include "envoy/common/pure.h"

#include "source/common/common/assert.h"

namespace Envoy {
namespace Server {
class MetricSnapshotImpl;
} // namespace Server

namespace Stats {

class Allocator;
class RefcountPtrTestPeer;
class ScopeSnapshot;
template <class StatType> class StatSnapshot;
class ThreadLocalStoreImpl;

// Implements a reference-counted pointer to a class, so that its external usage
// model is identical to std::shared_ptr, but the reference count itself is held
// in the class. The class is expected to implement three methods:
//    void incRefCount()
//    bool decRefCount()  -- returns true if the reference count goes to zero.
//    uint32_t use_count()
// and may also implement `bool decRefCountIfNotLast()` for `resetIfNotLast()`.
// It may implement them by delegating to RefcountHelper (see below), or by
// inheriting from RefcountInterface (see below).
//
// A new object is wrapped with make(). Taking another reference on an existing
// object from a raw pointer or reference is reserved for the stats system: the
// classes that own stats; `StatSnapshot` and `ScopeSnapshot`, which hold stats
// on behalf of readers; and, temporarily, the server's flush snapshot. Other
// code receives stats by reference, from scope lookups, from
// `Store::forEach*()` and `Scope::iterate()` callbacks, or from a snapshot, so
// it cannot extend the lifetime of a stat it only borrows. The exception is
// `IsolatedStoreImpl`, which never deletes its stats, and lists them as owning
// pointers that must not outlive the store.
//
// TODO(jmarantz): replace this with an absl or std implementation when
// available. See https://github.com/abseil/abseil-cpp/issues/344, issued June
// 26, 2019, and http://wg21.link/p0406, issued 2017. Note that the turnaround
// time for getting an absl API added is measurable in months, and for a std
// API in years.
template <class T> class RefcountPtr {
public:
  RefcountPtr() : ptr_(nullptr) {}
  RefcountPtr(std::nullptr_t) : ptr_(nullptr) {}

  // Constructs a new T from args and returns the first reference to it.
  template <class... Args> static RefcountPtr make(Args&&... args) {
    return RefcountPtr(new T(std::forward<Args>(args)...));
  }

  RefcountPtr(const RefcountPtr& src) : RefcountPtr(src.get()) {}

  // Constructor for up-casting reference-counted pointers. This doesn't change
  // the underlying object; it just upcasts the DerivedClass* in src.ptr_ to a
  // BaseClass* for assignment to this->ptr_. For usage of this to compile,
  // DerivedClass* must be assignable to BaseClass* without explicit casts.
  template <class DerivedClass>
  RefcountPtr(const RefcountPtr<DerivedClass>& src) : RefcountPtr(src.get()) {}

  // Move-constructor for up-casting reference-counted pointers without modifying the refcount.
  template <class DerivedClass, std::enable_if_t<!std::is_same_v<DerivedClass, T> &&
                                                     std::is_convertible_v<DerivedClass*, T*>,
                                                 int> = 0>
  RefcountPtr(RefcountPtr<DerivedClass>&& src) noexcept : ptr_(src.ptr_) {
    src.ptr_ = nullptr;
  }

  // Move-construction is used by absl::flat_hash_map during resizes.
  RefcountPtr(RefcountPtr&& src) noexcept : ptr_(src.ptr_) { src.ptr_ = nullptr; }

  RefcountPtr& operator=(const RefcountPtr& src) {
    if (&src != this && src.ptr_ != ptr_) {
      resetInternal();
      ptr_ = src.get();
      if (ptr_ != nullptr) {
        ptr_->incRefCount();
      }
    }
    return *this;
  }

  // Move-assignment is used during std::vector resizes.
  RefcountPtr& operator=(RefcountPtr&& src) noexcept {
    if (&src != this && src.ptr_ != ptr_) {
      resetInternal();
      ptr_ = src.ptr_;
      src.ptr_ = nullptr;
    }
    return *this;
  }

  ~RefcountPtr() { resetInternal(); }

  // Implements required subset of the shared_ptr API;
  // see https://en.cppreference.com/w/cpp/memory/shared_ptr for details.
  T* operator->() const { return ptr_; }
  T* get() const { return ptr_; }
  T& operator*() const { return *ptr_; }
  operator bool() const { return ptr_ != nullptr; }
  bool operator==(const T* ptr) const { return ptr_ == ptr; }
// In C++20, operator!= can be defaulted and returns !(x == y) or !(y == x).
// Defining it prevents the compiler from considering the reversed-operand
// versions of equality comparisons, so leave it to be defaulted.
#if __cplusplus < 202002L
  bool operator!=(const T* ptr) const { return ptr_ != ptr; }
#endif
  bool operator==(const RefcountPtr& a) const { return ptr_ == a.ptr_; }
  bool operator!=(const RefcountPtr& a) const { return ptr_ != a.ptr_; }
  // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDelete)
  uint32_t use_count() const { return ptr_->use_count(); }
  void reset() {
    resetInternal();
    ptr_ = nullptr;
  }

  /**
   * Drops this reference if it is not the last one to the object, leaving this pointer null.
   * Unlike reset(), this never destroys the object. The object must implement
   * decRefCountIfNotLast(), as RefcountInterface does.
   * @return true if this pointer is now null (it was already null, or a non-last reference was
   *         dropped), or false if this pointer is non-null and may hold the last reference, in
   *         which case nothing changes.
   */
  bool resetIfNotLast() {
    if (ptr_ == nullptr) {
      return true;
    }
    if (ptr_->decRefCountIfNotLast()) {
      ptr_ = nullptr;
      return true;
    }
    return false;
  }

private:
  template <class U> friend class RefcountPtr;
  // The classes that own stats. Histograms are owned by ThreadLocalStoreImpl
  // rather than the Allocator.
  friend class Allocator;
  friend class ThreadLocalStoreImpl;
  // Hold references to stats on behalf of readers, exposing only references to
  // them.
  friend class ScopeSnapshot;
  template <class StatType> friend class StatSnapshot;
  // Lets tests hold stats they inspect; see test/common/stats/stat_test_utility.h.
  friend class RefcountPtrTestPeer;
  // TODO(jmarantz): remove this once
  // https://github.com/envoyproxy/envoy/pull/43958 lands, which makes the flush
  // snapshot hold scopes rather than a reference on every stat. At that point
  // MetricSnapshotImpl can be put into an anonymous namespace.
  friend class Server::MetricSnapshotImpl;

  // Constructing a reference-counted object from a pointer; this is safe to
  // do when the reference-count is held in the object. For example, this code
  // crashes:
  //   {
  //     std::shared_ptr<std::string> a = std::make_shared<std::string>("x");
  //     std::shared_ptr<std::string> b(a.get());
  //   }
  // whereas the analogous code for RefcountPtr works fine.
  RefcountPtr(T* ptr) : ptr_(ptr) {
    if (ptr_ != nullptr) {
      ptr_->incRefCount();
    }
  }

  // Like reset() but does not bother to clear ptr_, as it is about to be
  // overwritten or destroyed.
  void resetInternal() {
    if (ptr_ != nullptr && ptr_->decRefCount()) {
      delete ptr_;
    }
  }

  T* ptr_;
};

// In C++20, reversed-operand versions of comparison operators are considered
// during overload resolution, so these functions are no longer necessary and
// cause segfaults due to attempting to infinitely reverse the operands back and
// forth.
#if __cplusplus < 202002L
template <class T> static bool operator==(std::nullptr_t, const RefcountPtr<T>& a) {
  return a == nullptr; // NOLINT(clang-analyzer-cplusplus.Move)
}
template <class T> static bool operator!=(std::nullptr_t, const RefcountPtr<T>& a) {
  return a != nullptr;
}
#endif

// Helper interface for classes to derive from, enabling implementation of the
// reference-counting methods as part of derived classes. It is not necessary to
// inherit from this interface to wrap a class in RefcountPtr; instead the class
// can just implement the same methods.
class RefcountInterface {
public:
  virtual ~RefcountInterface() = default;

  /**
   * Increments the reference count.
   */
  virtual void incRefCount() PURE;

  /**
   * Decrements the reference count.
   * @return true if the reference count has gone to zero, so the object should be freed.
   */
  virtual bool decRefCount() PURE;

  /**
   * Decrements the reference count unless this may be the last reference, so it never frees the
   * object. Implementations can make this lock-free with tryDecRefCountFastPath(). The default
   * never decrements, which is always correct but leaves every release to decRefCount().
   * @return true if the reference count was decremented, or false if it was left unchanged.
   */
  virtual bool decRefCountIfNotLast() { return false; }

  /**
   * @return the number of references to the object.
   */
  virtual uint32_t use_count() const PURE;
};

// Lock-free release fast path shared by stat implementations whose final
// reference-count decrement must happen under a lock so that the transition
// to zero is atomic with removal from a by-name map (see
// StatsSharedImpl::decRefCount in allocator.cc and
// ParentHistogramImpl::decRefCount in thread_local_store.cc, and the
// discussion introduced in #45821).
//
// Takes a snapshot of the current ref_count. If the snapshot is 1, a
// decrement could free memory, so we return false and the caller must
// decrement under its lock. If the snapshot is > 1, thread interleavings
// resolve as follows:
//
// First case: ref_count is unchanged (ref_count == snapshot).
// compare_exchange_weak succeeds having dropped a non-final reference, and
// we return true.
//
// Second case: ref_count changed and is still > 1. compare_exchange_weak
// fails and reloads the snapshot; the loop restarts.
//
// Third case: ref_count changed and is now <= 1. compare_exchange_weak fails
// and reloads the snapshot; the loop exits and we return false (a decrement
// could free memory; see above).
//
// @return true if a non-final reference was dropped (the caller is done), or
// false if the caller may hold the last reference and must perform the
// decrement under its lock.
inline bool tryDecRefCountFastPath(std::atomic<uint32_t>& ref_count) {
  ASSERT(ref_count >= 1);
  uint32_t ref_count_snapshot = ref_count.load(std::memory_order_relaxed);
  while (ref_count_snapshot > 1) {
    if (ref_count.compare_exchange_weak(ref_count_snapshot, ref_count_snapshot - 1,
                                        std::memory_order_acq_rel)) {
      return true;
    }
  }
  return false;
}

// Delegation helper for RefcountPtr. This can be instantiated in a class, with
// explicit delegation for the four RefcountInterface methods.
struct RefcountHelper {
  // Implements the RefcountInterface API, using the memory orderings from the
  // canonical reference-counting example:
  // https://www.boost.org/doc/libs/1_69_0/doc/html/atomic/usage_examples.html#boost_atomic.usage_examples.example_reference_counters
  //
  // Incrementing needs atomicity but no ordering: no action is taken based on
  // the result, and a new reference can only be created by a thread that
  // already holds a valid one. Decrementing must ensure that all of this
  // thread's accesses to the object happen-before the object's destruction,
  // so each decrement releases, and the final decrement (the one that takes
  // the count to zero and triggers destruction) also acquires. We use an
  // acq_rel read-modify-write rather than the fence-based formulation from
  // the Boost example because TSAN models RMW orderings precisely, while
  // standalone fences are not as well supported. On x86 the difference from
  // the previous sequentially-consistent operations is minimal, but the
  // savings are real on weakly-ordered platforms such as ARM.
  void incRefCount() { ref_count_.fetch_add(1, std::memory_order_relaxed); }
  bool decRefCount() {
    ASSERT(ref_count_ >= 1);
    return ref_count_.fetch_sub(1, std::memory_order_acq_rel) == 1;
  }
  bool decRefCountIfNotLast() { return tryDecRefCountFastPath(ref_count_); }
  uint32_t use_count() const { return ref_count_.load(std::memory_order_relaxed); }

  std::atomic<uint32_t> ref_count_{0};
};

} // namespace Stats
} // namespace Envoy
