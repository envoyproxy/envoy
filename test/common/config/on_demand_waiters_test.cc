#include <vector>

#include "source/common/config/on_demand_waiters.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/thread_local/mocks.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::NiceMock;

namespace Envoy {
namespace Config {
namespace {

using BoolWaiters = ThreadLocalOnDemandWaiters<bool>;

TEST(ThreadLocalOnDemandWaitersTest, CompleteCallsTheWaitersOfTheKeyOnce) {
  BoolWaiters waiters;
  std::vector<bool> foo;
  std::vector<bool> bar;
  auto first = waiters.add("foo", [&foo](bool result) { foo.push_back(result); });
  auto second = waiters.add("foo", [&foo](bool result) { foo.push_back(result); });
  auto other = waiters.add("bar", [&bar](bool result) { bar.push_back(result); });
  EXPECT_EQ(3U, waiters.size());

  waiters.complete("foo", true);
  EXPECT_EQ((std::vector<bool>{true, true}), foo);
  EXPECT_TRUE(bar.empty());
  EXPECT_EQ(1U, waiters.size());

  // The waiters were dropped by the completion.
  waiters.complete("foo", false);
  EXPECT_EQ(2U, foo.size());

  // Destroying a handle after its waiter completed is a no-op.
  first.handle_.reset();
  second.handle_.reset();
  waiters.complete("bar", false);
  EXPECT_EQ((std::vector<bool>{false}), bar);
  EXPECT_EQ(0U, waiters.size());
}

TEST(ThreadLocalOnDemandWaitersTest, DestroyingTheHandleRemovesTheWaiter) {
  BoolWaiters waiters;
  int called = 0;
  auto added = waiters.add("foo", [&called](bool) { called++; });
  auto kept = waiters.add("foo", [&called](bool) { called += 10; });
  EXPECT_EQ(2U, waiters.size());

  added.handle_.reset();
  EXPECT_EQ(1U, waiters.size());
  waiters.complete("foo", true);
  EXPECT_EQ(10, called);
  EXPECT_EQ(0U, waiters.size());
}

TEST(ThreadLocalOnDemandWaitersTest, FirstForKeyIsPerThreadAndPerPendingBurst) {
  BoolWaiters waiters;
  auto first = waiters.add("foo", [](bool) {});
  EXPECT_TRUE(first.first_for_key_);
  auto second = waiters.add("foo", [](bool) {});
  EXPECT_FALSE(second.first_for_key_);
  EXPECT_TRUE(waiters.add("bar", [](bool) {}).first_for_key_);

  // Once every waiter of the key gave up, the next one has to ask again.
  first.handle_.reset();
  second.handle_.reset();
  EXPECT_EQ(0U, waiters.size());
  EXPECT_TRUE(waiters.add("foo", [](bool) {}).first_for_key_);
}

TEST(ThreadLocalOnDemandWaitersTest, CallbackMayDestroyTheHandleOfALaterWaiter) {
  BoolWaiters waiters;
  int later_called = 0;
  BoolWaiters::Added later;
  auto earlier = waiters.add("foo", [&later](bool) { later.handle_.reset(); });
  later = waiters.add("foo", [&later_called](bool) { later_called++; });

  waiters.complete("foo", true);
  EXPECT_EQ(0, later_called);
  EXPECT_EQ(0U, waiters.size());
}

TEST(ThreadLocalOnDemandWaitersTest, CallbackMayWaitForTheKeyAgain) {
  BoolWaiters waiters;
  int calls = 0;
  BoolWaiters::Added again;
  auto added = waiters.add("foo", [&](bool) {
    calls++;
    again = waiters.add("foo", [&calls](bool) { calls += 10; });
  });

  waiters.complete("foo", true);
  EXPECT_EQ(1, calls);
  EXPECT_EQ(1U, waiters.size());
  waiters.complete("foo", true);
  EXPECT_EQ(11, calls);
}

TEST(ThreadLocalOnDemandWaitersTest, HandleMayOutliveTheWaiters) {
  auto waiters = std::make_unique<BoolWaiters>();
  auto added = waiters->add("foo", [](bool) { FAIL(); });
  waiters.reset();
  // Destroying the handle after its thread's waiters are gone must not touch them.
  added.handle_.reset();
}

class OnDemandWaiterRegistryTest : public testing::Test {
public:
  OnDemandWaiterRegistryTest() {
    ON_CALL(main_dispatcher_, post(testing::_)).WillByDefault([this](Event::PostCb cb) {
      posted_.push_back(std::move(cb));
    });
    registry_ = std::make_unique<OnDemandWaiterRegistry<bool>>(
        tls_, main_dispatcher_, [this](const std::string& key) { requested_.push_back(key); });
  }

  void runPosted() {
    auto posted = std::move(posted_);
    posted_.clear();
    for (auto& cb : posted) {
      cb();
    }
  }

  NiceMock<ThreadLocal::MockInstance> tls_;
  NiceMock<Event::MockDispatcher> main_dispatcher_;
  std::vector<Event::PostCb> posted_;
  std::vector<std::string> requested_;
  std::unique_ptr<OnDemandWaiterRegistry<bool>> registry_;
};

TEST_F(OnDemandWaiterRegistryTest, TheMainThreadIsToldOncePerKeyAndThread) {
  auto first = registry_->add("foo", [](bool) {});
  auto second = registry_->add("foo", [](bool) {});
  auto other = registry_->add("bar", [](bool) {});
  runPosted();
  EXPECT_EQ((std::vector<std::string>{"foo", "bar"}), requested_);
}

TEST_F(OnDemandWaiterRegistryTest, ResolveWakesTheWaitersAndSkipsTheOnesThatGaveUp) {
  std::vector<std::string> woken;
  auto stays = registry_->add("foo", [&woken](bool found) { woken.push_back(found ? "a" : "b"); });
  auto gives_up = registry_->add("foo", [&woken](bool) { woken.push_back("gave up"); });
  gives_up.reset();

  registry_->resolve("foo", true);
  EXPECT_EQ((std::vector<std::string>{"a"}), woken);
}

TEST_F(OnDemandWaiterRegistryTest, ARequestAfterEveryWaiterGaveUpAsksAgain) {
  auto first = registry_->add("foo", [](bool) {});
  first.reset();
  auto second = registry_->add("foo", [](bool) {});
  runPosted();
  EXPECT_EQ((std::vector<std::string>{"foo", "foo"}), requested_);
}

TEST_F(OnDemandWaiterRegistryTest, ARequestPostedBeforeTheRegistryWentAwayIsDropped) {
  auto waiter = registry_->add("foo", [](bool) {});
  registry_.reset();
  runPosted();
  EXPECT_TRUE(requested_.empty());
}

} // namespace
} // namespace Config
} // namespace Envoy
