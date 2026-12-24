#include <atomic>
#include <cstddef>
#include <string>
#include <type_traits>
#include <vector>

#include "envoy/stats/refcount_ptr.h"

#include "test/test_common/thread_factory_for_test.h"

#include "absl/synchronization/notification.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Stats {

class RefcountedString : public std::string, public RefcountHelper {
public:
  explicit RefcountedString(const std::string& s) : std::string(s) {}
};
using SharedString = RefcountPtr<RefcountedString>;

class DerivedRefcountedString : public RefcountedString {};
using DerivedSharedString = RefcountPtr<RefcountedString>;

// Only the stats system may take a reference from a raw pointer, so these must
// not compile outside the friends of RefcountPtr.
static_assert(!std::is_constructible_v<SharedString, RefcountedString*>);
static_assert(!std::is_constructible_v<SharedString, DerivedRefcountedString*>);
static_assert(!std::is_convertible_v<RefcountedString*, SharedString>);
static_assert(!std::is_assignable_v<SharedString&, RefcountedString*>);
static_assert(std::is_constructible_v<SharedString, std::nullptr_t>);
static_assert(std::is_assignable_v<SharedString&, std::nullptr_t>);

TEST(RefcountPtr, Nullptr) {
  SharedString rp1(nullptr);
  EXPECT_FALSE(rp1);
  EXPECT_EQ(nullptr, rp1);
  rp1 = SharedString::make("Hello");
  SharedString rp2 = rp1;
  EXPECT_EQ(2, rp1.use_count());
  rp2 = nullptr; // Drops one of the two references.
  EXPECT_FALSE(rp2);
  EXPECT_EQ(nullptr, rp2);
  EXPECT_EQ(1, rp1.use_count());
  rp1 = nullptr; // Releases the last reference, deleting the string.
  EXPECT_FALSE(rp1);
}

TEST(RefcountPtr, Constructors) {
  SharedString rp1; // Default constructor.
  EXPECT_FALSE(rp1);
  rp1 = SharedString::make("Hello"); // Assign a new object.
  EXPECT_EQ(1, rp1.use_count());
  SharedString rp2(rp1); // Copy-constructor.
  EXPECT_EQ(2, rp1.use_count());
  EXPECT_EQ(2, rp2.use_count());
  EXPECT_EQ(rp1, rp2);
  EXPECT_EQ(*rp1, *rp2);
  *rp1 += ", World!"; // Object is shared, so mutations are shared.
  EXPECT_EQ(rp1, rp2);
  EXPECT_EQ(*rp1, *rp2);
  EXPECT_EQ("Hello, World!", *rp2);
  SharedString rp3(std::move(rp2)); // Move-constructor.
  EXPECT_EQ(2, rp3.use_count());
  EXPECT_EQ("Hello, World!", *rp3);
  EXPECT_NE(rp2, rp3);     // NOLINT -- intentionally testing what happens to a variable post-move.
  EXPECT_EQ(nullptr, rp2); // NOLINT -- ditto
  EXPECT_NE(rp1, rp2);     // NOLINT -- ditto
  EXPECT_EQ(rp1, rp3);
  EXPECT_FALSE(rp2); // NOLINT -- ditto
  EXPECT_TRUE(rp3);
  EXPECT_TRUE(rp1);
  SharedString rp4 = SharedString::make("Hello, World!"); // Construct a new object.
  EXPECT_EQ(*rp4, *rp3);
  EXPECT_NE(rp4, rp3);
  DerivedSharedString rp5(rp4); // Construct across hierarchies.
  EXPECT_EQ(rp5, rp4);
  EXPECT_EQ(*rp5, *rp4);
  SharedString rp6;
  rp6 = std::move(rp4);    // move-assign.
  EXPECT_EQ(nullptr, rp4); // NOLINT -- intentionally testing what happens to a variable post-move.
  EXPECT_EQ(rp5, rp6);
}

TEST(RefcountPtr, Operators) {
  SharedString shared = SharedString::make("Hello, World!");
  RefcountedString* ptr = shared.get();
  EXPECT_TRUE(shared);
  EXPECT_EQ(13, shared->size());
  RefcountedString& ref = *shared;
  EXPECT_EQ(&ref, ptr);
  SharedString shared2 = SharedString::make("Hello, World!");
  EXPECT_NE(&ref, shared2.get());
  SharedString shared3(shared2);
  EXPECT_EQ(shared2, shared3);
  EXPECT_EQ(2, shared2.use_count());
  shared2.reset();
  EXPECT_EQ(nullptr, shared2);
  EXPECT_EQ(1, shared3.use_count());
}

// Reads through references from many threads while the last of them to drop
// its reference deletes the object; every read must happen-before the delete.
// The copies are made sequentially on the main thread (capture-by-value at
// thread creation), so only reads, releases, and the deletion race with each
// other. Meaningful primarily under TSAN, which verifies the release/acquire
// pairing on RefcountHelper's reference count.
TEST(RefcountPtr, ThreadedCopyDropChurn) {
  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();
  const uint32_t num_threads = 8;
  const uint32_t iters = 500;
  for (uint32_t iter = 0; iter < iters; ++iter) {
    SharedString shared = SharedString::make("Hello");
    absl::Notification go;
    std::vector<Thread::ThreadPtr> threads;
    for (uint32_t i = 0; i < num_threads; ++i) {
      threads.push_back(thread_factory.createThread([copy = SharedString(shared), &go]() mutable {
        go.WaitForNotification();
        EXPECT_EQ(5, copy->size());
        copy.reset(); // Possibly the final release, which deletes the string.
      }));
    }
    shared.reset(); // Drop the main thread's reference before releasing the readers.
    go.Notify();
    for (uint32_t i = 0; i < num_threads; ++i) {
      threads[i]->join();
    }
  }
}

// A `RefcountInterface` subclass that inherits the default `decRefCountIfNotLast()`.
class DefaultRefcountString : public std::string, public RefcountInterface {
public:
  explicit DefaultRefcountString(const std::string& s) : std::string(s) {}
  void incRefCount() override { helper_.incRefCount(); }
  bool decRefCount() override { return helper_.decRefCount(); }
  uint32_t use_count() const override { return helper_.use_count(); }

private:
  RefcountHelper helper_;
};

TEST(RefcountPtr, ResetIfNotLast) {
  SharedString shared = SharedString::make("Hello");
  SharedString copy(shared);
  EXPECT_TRUE(copy.resetIfNotLast());
  EXPECT_EQ(nullptr, copy);
  EXPECT_EQ(1, shared.use_count());
  EXPECT_FALSE(shared.resetIfNotLast()); // The last reference is left alone.
  EXPECT_EQ(1, shared.use_count());
  EXPECT_EQ("Hello", *shared);
  EXPECT_TRUE(copy.resetIfNotLast()); // A null pointer is already empty.
}

TEST(RefcountPtr, MoveUpcast) {
  struct CountingBase : public RefcountInterface {
    void incRefCount() override {
      ++inc_calls;
      helper.incRefCount();
    }
    bool decRefCount() override {
      ++dec_calls;
      return helper.decRefCount();
    }
    uint32_t use_count() const override { return helper.use_count(); }

    RefcountHelper helper;
    uint32_t inc_calls{0};
    uint32_t dec_calls{0};
  };
  struct CountingDerived : public CountingBase {};

  auto derived = RefcountPtr<CountingDerived>::make();
  EXPECT_EQ(1, derived.use_count());
  EXPECT_EQ(1, derived->inc_calls);
  EXPECT_EQ(0, derived->dec_calls);

  RefcountPtr<CountingBase> base(std::move(derived));
  EXPECT_EQ(nullptr, derived); // NOLINT(bugprone-use-after-move)
  ASSERT_NE(nullptr, base);
  EXPECT_EQ(1, base.use_count());
  EXPECT_EQ(1, base->inc_calls);
  EXPECT_EQ(0, base->dec_calls);
}

TEST(RefcountPtr, DefaultDecRefCountIfNotLastReturnsFalse) {
  auto shared = RefcountPtr<DefaultRefcountString>::make("Hello");
  RefcountPtr<DefaultRefcountString> copy(shared);
  EXPECT_FALSE(copy.resetIfNotLast());
  EXPECT_NE(nullptr, copy);
  EXPECT_EQ(2, shared.use_count());
}

// Threads holding the only references to an object race to drop them with resetIfNotLast(). However
// the decrements interleave, exactly one thread is left holding the last reference, which it then
// releases. Meaningful primarily under TSAN and ASAN.
TEST(RefcountPtr, ThreadedResetIfNotLast) {
  Thread::ThreadFactory& thread_factory = Thread::threadFactoryForTest();
  const uint32_t num_threads = 8;
  const uint32_t iters = 500;
  for (uint32_t iter = 0; iter < iters; ++iter) {
    SharedString shared = SharedString::make("Hello");
    absl::Notification go;
    std::atomic<uint32_t> num_last{0};
    std::vector<Thread::ThreadPtr> threads;
    for (uint32_t i = 0; i < num_threads; ++i) {
      threads.push_back(
          thread_factory.createThread([copy = SharedString(shared), &go, &num_last]() mutable {
            go.WaitForNotification();
            if (!copy.resetIfNotLast()) {
              ++num_last;
              EXPECT_EQ(1, copy.use_count());
              copy.reset(); // The final release, which deletes the string.
            }
          }));
    }
    shared.reset();
    go.Notify();
    for (uint32_t i = 0; i < num_threads; ++i) {
      threads[i]->join();
    }
    EXPECT_EQ(1, num_last.load()) << "iter=" << iter;
  }
}

} // namespace Stats
} // namespace Envoy
