#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "source/common/router/on_demand_request_queue.h"

#include "test/mocks/event/mocks.h"
#include "test/test_common/simulated_time_system.h"

#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::NiceMock;

namespace Envoy {
namespace Router {
namespace {

using Result = Http::RouteConfigUpdateResult;
using std::chrono::milliseconds;

class OnDemandRequestQueueTest : public testing::Test {
protected:
  OnDemandRequestQueueTest() : queue_(dispatcher_) {}

  // Records what each request was resolved with, in the order of the resolutions.
  OnDemandRequestQueue::Callback recorder(std::string name) {
    return [this, name](Result result) {
      resolved_.push_back(absl::StrCat(
          name, result.timed_out_ ? ":timeout" : (result.exists_ ? ":found" : ":not_found")));
    };
  }

  Event::SimulatedTimeSystem time_system_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  OnDemandRequestQueue queue_;
  std::vector<std::string> resolved_;
};

TEST_F(OnDemandRequestQueueTest, ResolveRunsTheRequestsOfTheKeyOnly) {
  queue_.add("a", recorder("a1"), std::nullopt, std::nullopt);
  queue_.add("a", recorder("a2"), std::nullopt, std::nullopt);
  queue_.add("b", recorder("b1"), std::nullopt, std::nullopt);
  EXPECT_EQ(3U, queue_.size());

  queue_.resolve("a", Result(true));
  EXPECT_THAT(resolved_, testing::ElementsAre("a1:found", "a2:found"));
  EXPECT_EQ(1U, queue_.size());

  // Nothing is left for the key.
  queue_.resolve("a", Result(true));
  EXPECT_EQ(2U, resolved_.size());
  queue_.resolve("b", Result(false));
  EXPECT_THAT(resolved_, testing::ElementsAre("a1:found", "a2:found", "b1:not_found"));
  EXPECT_TRUE(queue_.empty());
}

TEST_F(OnDemandRequestQueueTest, ResolveIfDecidesPerKey) {
  queue_.add("a", recorder("a"), std::nullopt, std::nullopt);
  queue_.add("b", recorder("b"), std::nullopt, std::nullopt);
  queue_.add("c", recorder("c"), std::nullopt, std::nullopt);

  queue_.resolveIf([](const std::string& key) -> std::optional<Result> {
    if (key == "a") {
      return Result(true);
    }
    if (key == "c") {
      return Result(false);
    }
    return std::nullopt;
  });
  EXPECT_THAT(resolved_, testing::UnorderedElementsAre("a:found", "c:not_found"));
  EXPECT_EQ(1U, queue_.size());

  queue_.resolveAll(Result(true));
  EXPECT_EQ(3U, resolved_.size());
  EXPECT_EQ("b:found", resolved_.back());
  EXPECT_TRUE(queue_.empty());
}

// The first request starts the timer, the requests that join it wait for what remains of it, and
// all of them time out together.
TEST_F(OnDemandRequestQueueTest, RequestsInFlightShareTheTimeout) {
  auto* timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*timer, enableTimer(milliseconds(100), _)).Times(1);
  queue_.add("a", recorder("first"), std::nullopt, milliseconds(100));

  // A joiner does not start another timer, even with a longer timeout.
  time_system_.advanceTimeWait(milliseconds(60));
  queue_.add("a", recorder("joiner"), std::nullopt, milliseconds(500));
  // Another key has its own timer.
  auto* other_timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*other_timer, enableTimer(milliseconds(500), _));
  queue_.add("b", recorder("other"), std::nullopt, milliseconds(500));

  timer->invokeCallback();
  EXPECT_THAT(resolved_, testing::ElementsAre("first:timeout", "joiner:timeout"));
  EXPECT_EQ(1U, queue_.size());
}

// After the timeout the next request waits for a whole new one.
TEST_F(OnDemandRequestQueueTest, RequestAfterTheTimeoutStartsANewOne) {
  auto* timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*timer, enableTimer(milliseconds(100), _));
  queue_.add("a", recorder("first"), std::nullopt, milliseconds(100));
  timer->invokeCallback();
  EXPECT_THAT(resolved_, testing::ElementsAre("first:timeout"));
  EXPECT_TRUE(queue_.empty());

  auto* next_timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*next_timer, enableTimer(milliseconds(100), _));
  queue_.add("a", recorder("second"), std::nullopt, milliseconds(100));
  EXPECT_EQ(1U, queue_.size());
  next_timer->invokeCallback();
  EXPECT_THAT(resolved_, testing::ElementsAre("first:timeout", "second:timeout"));
}

// An answer in time resolves the requests normally and stops the timer.
TEST_F(OnDemandRequestQueueTest, AnswerStopsTheTimer) {
  auto* timer = new Event::MockTimer(&dispatcher_);
  bool timer_destroyed = false;
  timer->timer_destroyed_ = &timer_destroyed;
  EXPECT_CALL(*timer, enableTimer(milliseconds(100), _));
  queue_.add("a", recorder("first"), std::nullopt, milliseconds(100));
  EXPECT_FALSE(timer_destroyed);

  queue_.resolve("a", Result(true));
  EXPECT_THAT(resolved_, testing::ElementsAre("first:found"));
  EXPECT_TRUE(timer_destroyed);
}

// Requests without a timeout keep waiting when the timeout of the others expires.
TEST_F(OnDemandRequestQueueTest, UnboundedRequestsOutliveTheTimeout) {
  queue_.add("a", recorder("unbounded"), std::nullopt, std::nullopt);
  auto* timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*timer, enableTimer(milliseconds(100), _));
  queue_.add("a", recorder("bounded"), std::nullopt, milliseconds(100));

  timer->invokeCallback();
  EXPECT_THAT(resolved_, testing::ElementsAre("bounded:timeout"));
  EXPECT_EQ(1U, queue_.size());

  queue_.resolve("a", Result(true));
  EXPECT_THAT(resolved_, testing::ElementsAre("bounded:timeout", "unbounded:found"));
}

// A request whose requester is gone is never run, neither by an answer nor by a timeout.
TEST_F(OnDemandRequestQueueTest, ExpiredRequestersAreNotRun) {
  auto timer_requester = std::make_shared<int>(0);
  auto answer_requester = std::make_shared<int>(0);
  auto live_requester = std::make_shared<int>(0);
  auto* timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*timer, enableTimer(_, _));
  queue_.add("a", recorder("gone"), std::weak_ptr<void>(timer_requester), milliseconds(100));
  queue_.add("a", recorder("live"), std::weak_ptr<void>(live_requester), milliseconds(100));
  timer_requester.reset();
  timer->invokeCallback();
  EXPECT_THAT(resolved_, testing::ElementsAre("live:timeout"));

  queue_.add("b", recorder("gone"), std::weak_ptr<void>(answer_requester), std::nullopt);
  queue_.add("b", recorder("live"), std::weak_ptr<void>(live_requester), std::nullopt);
  answer_requester.reset();
  queue_.resolve("b", Result(true));
  EXPECT_THAT(resolved_, testing::ElementsAre("live:timeout", "live:found"));
}

// Requests that expired while waiting for an answer that never comes are dropped when the queue has
// doubled, so the queue does not grow without bound.
TEST_F(OnDemandRequestQueueTest, ExpiredRequestsArePrunedAsTheQueueGrows) {
  auto live = std::make_shared<int>(0);
  const size_t threshold = OnDemandRequestQueue::MinPruneThreshold;
  for (size_t i = 0; i < threshold * 10; i++) {
    auto requester = std::make_shared<int>(0);
    queue_.add("a", recorder("x"), std::weak_ptr<void>(requester), std::nullopt);
    // Only one in a hundred stays alive.
    if (i % 100 == 0) {
      queue_.add("a", recorder("live"), std::weak_ptr<void>(live), std::nullopt);
    }
  }
  EXPECT_LT(queue_.size(), threshold * 4);

  queue_.resolve("a", Result(true));
  // Only the requests that are still waiting ran.
  for (const auto& entry : resolved_) {
    EXPECT_EQ("live:found", entry);
  }
  EXPECT_EQ(7U, resolved_.size());
}

// The requests a replaced scope hands over keep the remainder of their timeout.
TEST_F(OnDemandRequestQueueTest, TransferKeepsTheRemainingTimeout) {
  auto* timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*timer, enableTimer(milliseconds(100), _));
  queue_.add("a", recorder("bounded"), std::nullopt, milliseconds(100));
  queue_.add("a", recorder("unbounded"), std::nullopt, std::nullopt);
  time_system_.advanceTimeWait(milliseconds(30));

  OnDemandRequestQueue successor(dispatcher_);
  auto* successor_timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*successor_timer, enableTimer(milliseconds(70), _));
  queue_.transferTo(successor);
  EXPECT_TRUE(queue_.empty());
  EXPECT_EQ(2U, successor.size());
  EXPECT_TRUE(resolved_.empty());

  successor_timer->invokeCallback();
  EXPECT_THAT(resolved_, testing::ElementsAre("bounded:timeout"));
  successor.resolveAll(Result(true));
  EXPECT_THAT(resolved_, testing::ElementsAre("bounded:timeout", "unbounded:found"));
}

// A successor that already waits for the key keeps its own timeout.
TEST_F(OnDemandRequestQueueTest, TransferJoinsTheTimeoutOfTheSuccessor) {
  OnDemandRequestQueue successor(dispatcher_);
  auto* successor_timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*successor_timer, enableTimer(milliseconds(200), _)).Times(1);
  successor.add("a", recorder("successor"), std::nullopt, milliseconds(200));

  auto* timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*timer, enableTimer(milliseconds(100), _));
  queue_.add("a", recorder("moved"), std::nullopt, milliseconds(100));
  queue_.transferTo(successor);

  successor_timer->invokeCallback();
  EXPECT_THAT(resolved_, testing::ElementsAre("successor:timeout", "moved:timeout"));
}

} // namespace
} // namespace Router
} // namespace Envoy
