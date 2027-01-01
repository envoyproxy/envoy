#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/sdk/cpp/sdk_internal_common.h"

#include "gtest/gtest.h"

// The lines that the barrier logged on the catch path.
uint64_t logged_lines = 0;

// Stub the ABI logging callback the barrier calls on the catch path.
extern "C" void envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level,
                                                     envoy_dynamic_module_type_module_buffer,
                                                     envoy_dynamic_module_type_module_buffer,
                                                     uint32_t) {
  ++logged_lines;
}

namespace Envoy {
namespace DynamicModules {
namespace {

TEST(FailClosedTest, ReturnsBodyValueWhenNoThrow) {
  EXPECT_EQ(7, failClosed("t", 42, []() -> int { return 7; }));
}

TEST(FailClosedTest, ReturnsFailValueOnThrow) {
  EXPECT_EQ(42, failClosed("t", 42, []() -> int { throw std::runtime_error("boom"); }));
}

TEST(FailClosedTest, CatchesNonStandardException) {
  EXPECT_EQ(5, failClosed("t", 5, []() -> int { throw 123; }));
}

TEST(FailClosedTest, PointerReturnFailsClosedToNull) {
  EXPECT_EQ(nullptr, failClosed("t", nullptr, []() -> int* { throw std::runtime_error("x"); }));
}

TEST(FailClosedTest, BoolFailValueIsReturnedOnThrow) {
  EXPECT_TRUE(failClosed("t", true, []() -> bool { throw std::runtime_error("x"); }));
}

// A module at its memory limit can fail every hook with a refused allocation, so the barrier logs
// only a few of them, while it logs every other exception.
TEST(FailClosedTest, ThrottlesTheLogOfRefusedAllocations) {
  const uint64_t before = logged_lines;
  for (int i = 0; i < 64; ++i) {
    EXPECT_EQ(42, failClosed("t", 42, []() -> int { throw std::bad_alloc(); }));
  }
  EXPECT_GE(logged_lines - before, 1u);
  EXPECT_LE(logged_lines - before, 7u);

  const uint64_t before_other = logged_lines;
  for (int i = 0; i < 3; ++i) {
    failClosedVoid("t", []() { throw std::runtime_error("x"); });
  }
  EXPECT_EQ(before_other + 3, logged_lines);
}

// A new expression with a bad array length is a bug in the module rather than a refused
// allocation, so the barrier logs each one although the exception derives from std::bad_alloc.
TEST(FailClosedTest, LogsEveryBadArrayNewLength) {
  const uint64_t before = logged_lines;
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(42, failClosed("t", 42, []() -> int { throw std::bad_array_new_length(); }));
    failClosedVoid("t", []() { throw std::bad_array_new_length(); });
  }
  EXPECT_EQ(before + 6, logged_lines);
}

TEST(FailClosedVoidTest, SwallowsExceptionAndDoesNotPropagate) {
  bool ran = false;
  failClosedVoid("t", [&]() {
    ran = true;
    throw std::runtime_error("x");
  });
  EXPECT_TRUE(ran);
}

TEST(FailClosedVoidTest, SwallowsNonStandardException) {
  bool ran = false;
  failClosedVoid("t", [&]() {
    ran = true;
    throw 123;
  });
  EXPECT_TRUE(ran);
}

// The host side of the scheduler under test.
std::vector<uint64_t> committed_ids;
std::function<void()> on_commit;
int deleted_schedulers = 0;

void* newHostScheduler(void* host) { return host; }
void commitHostScheduler(void*, uint64_t id) {
  committed_ids.push_back(id);
  if (on_commit) {
    on_commit();
  }
}
void deleteHostScheduler(void*) { deleted_schedulers++; }

using TestScheduler = SchedulerImplBase<newHostScheduler, commitHostScheduler, deleteHostScheduler>;

class SchedulerTest : public testing::Test {
public:
  void SetUp() override {
    committed_ids.clear();
    on_commit = nullptr;
    deleted_schedulers = 0;
  }
};

TEST_F(SchedulerTest, CloseReleasesATaskThatHoldsTheScheduler) {
  auto scheduler = std::make_shared<TestScheduler>(nullptr);
  auto capture = std::make_shared<int>(0);
  std::weak_ptr<int> weak_capture = capture;
  scheduler->schedule([scheduler, capture = std::move(capture)]() { FAIL(); });
  EXPECT_FALSE(weak_capture.expired());

  scheduler->close();
  EXPECT_TRUE(weak_capture.expired());
  // The event the host still delivers for the task finds nothing to run.
  ASSERT_EQ(1, committed_ids.size());
  scheduler->onScheduled(committed_ids[0]);

  EXPECT_EQ(0, deleted_schedulers);
  scheduler.reset();
  EXPECT_EQ(1, deleted_schedulers);
}

TEST_F(SchedulerTest, ScheduleAfterCloseDropsTheTask) {
  auto scheduler = std::make_shared<TestScheduler>(nullptr);
  scheduler->close();

  auto capture = std::make_shared<int>(0);
  std::weak_ptr<int> weak_capture = capture;
  scheduler->schedule([scheduler, capture = std::move(capture)]() { FAIL(); });
  EXPECT_TRUE(weak_capture.expired());
  EXPECT_TRUE(committed_ids.empty());
}

// The filter can be destroyed on the worker while another thread is between storing its task and
// committing it.
TEST_F(SchedulerTest, CloseDuringACommitReleasesTheTask) {
  auto scheduler = std::make_shared<TestScheduler>(nullptr);
  on_commit = [&]() { scheduler->close(); };

  auto capture = std::make_shared<int>(0);
  std::weak_ptr<int> weak_capture = capture;
  scheduler->schedule([scheduler, capture = std::move(capture)]() { FAIL(); });
  EXPECT_TRUE(weak_capture.expired());
  EXPECT_EQ(1, committed_ids.size());
}

// The caller can hand its last reference to the task it schedules. When the task is dropped before
// the commit returns, that must not destroy the scheduler the commit still uses.
TEST_F(SchedulerTest, SchedulerOutlivesTheCommitOfATaskThatHoldsIt) {
  auto handle_reference = std::make_shared<TestScheduler>(nullptr);
  auto scheduler = handle_reference;
  on_commit = [&]() {
    handle_reference->close();
    handle_reference.reset();
    EXPECT_EQ(0, deleted_schedulers);
  };

  // A move of a std::function can copy a capture that fits its inline buffer, which would leave a
  // reference in the argument of schedule(). The padding makes the stored task hold the only one.
  const std::array<char, 128> padding{};
  TestScheduler& scheduler_reference = *scheduler;
  scheduler_reference.schedule(
      [scheduler = std::move(scheduler), padding]() { FAIL() << padding.size(); });
  EXPECT_EQ(1, committed_ids.size());
  EXPECT_EQ(1, deleted_schedulers);
}

// The destructor of what a task captured is module code, so it must not run under the lock that
// schedule() takes.
TEST_F(SchedulerTest, CloseDestroysTasksOutsideTheLock) {
  TestScheduler scheduler(nullptr);
  bool destroyed = false;
  std::shared_ptr<void> capture(nullptr, [&](void*) {
    destroyed = true;
    scheduler.schedule([]() { FAIL(); });
  });
  scheduler.schedule([capture = std::move(capture)]() { FAIL(); });

  scheduler.close();
  EXPECT_TRUE(destroyed);
  EXPECT_EQ(1, committed_ids.size());
}

// A filter or factory whose destructor runs a function.
struct SchedulerUser {
  explicit SchedulerUser(std::function<void()> on_destroy) : on_destroy_(std::move(on_destroy)) {}
  ~SchedulerUser() { on_destroy_(); }
  const std::function<void()> on_destroy_;
};

// What a task captured can refer to the filter or factory, so its destructor must run first.
TEST_F(SchedulerTest, TasksAreDroppedBeforeTheirUserIsDestroyed) {
  std::vector<std::string> destroyed;
  auto user = std::make_unique<SchedulerUser>([&]() { destroyed.push_back("user"); });
  LazyScheduler<TestScheduler> scheduler;
  std::shared_ptr<void> capture(nullptr, [&](void*) { destroyed.push_back("task"); });
  scheduler.get(nullptr)->schedule([capture = std::move(capture)]() { FAIL(); });

  scheduler.closeAndDestroy(user);
  EXPECT_EQ((std::vector<std::string>{"task", "user"}), destroyed);
}

TEST_F(SchedulerTest, DestructorOfTheUserGetsTheClosedScheduler) {
  std::weak_ptr<int> weak_capture;
  {
    LazyScheduler<TestScheduler> scheduler;
    const Scheduler* first = scheduler.get(nullptr).get();
    auto user = std::make_unique<SchedulerUser>([&]() {
      auto again = scheduler.get(nullptr);
      EXPECT_EQ(first, again.get());
      auto capture = std::make_shared<int>(0);
      weak_capture = capture;
      again->schedule([again, capture]() { FAIL(); });
    });
    scheduler.closeAndDestroy(user);
    EXPECT_TRUE(weak_capture.expired());
    EXPECT_TRUE(committed_ids.empty());
    EXPECT_EQ(0, deleted_schedulers);
  }
  EXPECT_EQ(1, deleted_schedulers);
}

TEST_F(SchedulerTest, SchedulerThatTheDestructorOfTheUserCreatesIsClosed) {
  std::weak_ptr<int> weak_capture;
  {
    LazyScheduler<TestScheduler> scheduler;
    auto user = std::make_unique<SchedulerUser>([&]() {
      auto created = scheduler.get(nullptr);
      auto capture = std::make_shared<int>(0);
      weak_capture = capture;
      created->schedule([created, capture]() { FAIL(); });
    });
    scheduler.closeAndDestroy(user);
    EXPECT_FALSE(weak_capture.expired());
  }
  EXPECT_TRUE(weak_capture.expired());
  EXPECT_EQ(1, deleted_schedulers);
}

} // namespace
} // namespace DynamicModules
} // namespace Envoy
