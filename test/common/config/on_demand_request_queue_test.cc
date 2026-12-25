#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "source/common/config/on_demand_request_queue.h"

#include "test/mocks/event/mocks.h"
#include "test/test_common/simulated_time_system.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::ElementsAre;
using testing::NiceMock;

namespace Envoy {
namespace Config {
namespace {

using std::chrono::milliseconds;

// Plain strings as results: the queue does not depend on what a request is resolved with.
using Queue = OnDemandRequestQueue<std::string>;

class OnDemandRequestQueueTest : public testing::Test {
protected:
  OnDemandRequestQueueTest() : queue_(dispatcher_, "timeout") {}

  // Records how each request was resolved.
  Queue::Callback recorder(std::string name) {
    return [this, name](std::string result) { resolved_.push_back(name + ":" + result); };
  }

  // Queues a request and returns its handle.
  Common::CallbackHandlePtr addWithHandle(const std::string& key, std::string name,
                                          std::optional<milliseconds> timeout = std::nullopt) {
    auto registration = std::make_shared<Queue::Registration>();
    auto handle = Queue::createHandle(dispatcher_, registration);
    queue_.add(key, nullptr, recorder(std::move(name)), std::move(registration), timeout);
    return handle;
  }

  Event::SimulatedTimeSystem time_system_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  Queue queue_;
  std::vector<std::string> resolved_;
};

TEST_F(OnDemandRequestQueueTest, ResolveRunsTheRequestsOfTheKeyOnly) {
  queue_.add("a", nullptr, recorder("a1"), nullptr, std::nullopt);
  queue_.add("a", nullptr, recorder("a2"), nullptr, std::nullopt);
  queue_.add("b", nullptr, recorder("b1"), nullptr, std::nullopt);
  EXPECT_EQ(3U, queue_.size());

  queue_.resolve("a", "found");
  EXPECT_THAT(resolved_, ElementsAre("a1:found", "a2:found"));
  EXPECT_EQ(1U, queue_.size());

  // Nothing is left for the key.
  queue_.resolve("a", "found");
  EXPECT_EQ(2U, resolved_.size());
  queue_.resolve("b", "missing");
  EXPECT_THAT(resolved_, ElementsAre("a1:found", "a2:found", "b1:missing"));
  EXPECT_TRUE(queue_.empty());
}

TEST_F(OnDemandRequestQueueTest, ResolveIfDecidesPerKey) {
  queue_.add("a", nullptr, recorder("a"), nullptr, std::nullopt);
  queue_.add("b", nullptr, recorder("b"), nullptr, std::nullopt);
  queue_.add("c", nullptr, recorder("c"), nullptr, std::nullopt);

  queue_.resolveIf([](const std::string& key) -> std::optional<std::string> {
    if (key == "a") {
      return "found";
    }
    if (key == "c") {
      return "missing";
    }
    return std::nullopt;
  });
  EXPECT_THAT(resolved_, testing::UnorderedElementsAre("a:found", "c:missing"));
  EXPECT_EQ(1U, queue_.size());

  queue_.resolveAll("found");
  EXPECT_EQ(3U, resolved_.size());
  EXPECT_EQ("b:found", resolved_.back());
  EXPECT_TRUE(queue_.empty());
}

// Requests resolved together get one post per worker, in the order they were queued.
TEST_F(OnDemandRequestQueueTest, ResolvedRequestsGetOnePostPerWorker) {
  NiceMock<Event::MockDispatcher> worker_a;
  NiceMock<Event::MockDispatcher> worker_b;
  queue_.add("a", &worker_a, recorder("a1"), nullptr, std::nullopt);
  queue_.add("a", &worker_b, recorder("b1"), nullptr, std::nullopt);
  queue_.add("a", &worker_a, recorder("a2"), nullptr, std::nullopt);
  queue_.add("b", &worker_a, recorder("a3"), nullptr, std::nullopt);

  EXPECT_CALL(worker_a, post(_));
  EXPECT_CALL(worker_b, post(_));
  queue_.resolveAll("found");
  EXPECT_THAT(resolved_,
              testing::UnorderedElementsAre("a1:found", "b1:found", "a2:found", "a3:found"));
  EXPECT_TRUE(queue_.empty());
}

TEST_F(OnDemandRequestQueueTest, ResolveIfPostsOncePerWorkerAcrossKeys) {
  NiceMock<Event::MockDispatcher> worker;
  queue_.add("a", &worker, recorder("a"), nullptr, std::nullopt);
  queue_.add("b", &worker, recorder("b"), nullptr, std::nullopt);
  queue_.add("c", &worker, recorder("c"), nullptr, std::nullopt);

  EXPECT_CALL(worker, post(_));
  queue_.resolveIf([](const std::string& key) -> std::optional<std::string> {
    return key == "c" ? std::nullopt : std::optional<std::string>("found");
  });
  EXPECT_THAT(resolved_, testing::UnorderedElementsAre("a:found", "b:found"));
  EXPECT_EQ(1U, queue_.size());
}

TEST_F(OnDemandRequestQueueTest, TimedOutRequestsGetOnePostPerWorker) {
  NiceMock<Event::MockDispatcher> worker;
  auto* timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*timer, enabled()).Times(testing::AnyNumber());
  EXPECT_CALL(*timer, enableTimer(milliseconds(100), _));
  queue_.add("a", &worker, recorder("first"), nullptr, milliseconds(100));
  queue_.add("a", &worker, recorder("second"), nullptr, milliseconds(100));

  EXPECT_CALL(worker, post(_));
  timer->invokeCallback();
  EXPECT_THAT(resolved_, ElementsAre("first:timeout", "second:timeout"));
}

// Requests in flight share the first one's timer and time out together.
TEST_F(OnDemandRequestQueueTest, RequestsInFlightShareTheTimeout) {
  auto* timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*timer, enabled()).Times(testing::AnyNumber());
  EXPECT_CALL(*timer, enableTimer(milliseconds(100), _));
  queue_.add("a", nullptr, recorder("first"), nullptr, milliseconds(100));

  // A joiner does not start another timer, even with a longer timeout.
  time_system_.advanceTimeWait(milliseconds(60));
  queue_.add("a", nullptr, recorder("joiner"), nullptr, milliseconds(500));
  // Another key has its own timer.
  auto* other_timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*other_timer, enabled()).Times(testing::AnyNumber());
  EXPECT_CALL(*other_timer, enableTimer(milliseconds(500), _));
  queue_.add("b", nullptr, recorder("other"), nullptr, milliseconds(500));

  timer->invokeCallback();
  EXPECT_THAT(resolved_, ElementsAre("first:timeout", "joiner:timeout"));
  EXPECT_EQ(1U, queue_.size());
}

// A request after the timeout starts a new one.
TEST_F(OnDemandRequestQueueTest, RequestAfterTheTimeoutStartsANewOne) {
  auto* timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*timer, enabled()).Times(testing::AnyNumber());
  EXPECT_CALL(*timer, enableTimer(milliseconds(100), _));
  queue_.add("a", nullptr, recorder("first"), nullptr, milliseconds(100));
  timer->invokeCallback();
  EXPECT_THAT(resolved_, ElementsAre("first:timeout"));
  EXPECT_TRUE(queue_.empty());

  auto* next_timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*next_timer, enabled()).Times(testing::AnyNumber());
  EXPECT_CALL(*next_timer, enableTimer(milliseconds(100), _));
  queue_.add("a", nullptr, recorder("second"), nullptr, milliseconds(100));
  EXPECT_EQ(1U, queue_.size());
  next_timer->invokeCallback();
  EXPECT_THAT(resolved_, ElementsAre("first:timeout", "second:timeout"));
}

// An answer stops the timer.
TEST_F(OnDemandRequestQueueTest, AnswerStopsTheTimer) {
  auto* timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*timer, enabled()).Times(testing::AnyNumber());
  bool timer_destroyed = false;
  timer->timer_destroyed_ = &timer_destroyed;
  EXPECT_CALL(*timer, enableTimer(milliseconds(100), _));
  queue_.add("a", nullptr, recorder("first"), nullptr, milliseconds(100));
  EXPECT_FALSE(timer_destroyed);

  queue_.resolve("a", "found");
  EXPECT_THAT(resolved_, ElementsAre("first:found"));
  EXPECT_TRUE(timer_destroyed);
}

// Requests without a timeout keep waiting when the others time out.
TEST_F(OnDemandRequestQueueTest, UnboundedRequestsOutliveTheTimeout) {
  queue_.add("a", nullptr, recorder("unbounded"), nullptr, std::nullopt);
  auto* timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*timer, enabled()).Times(testing::AnyNumber());
  EXPECT_CALL(*timer, enableTimer(milliseconds(100), _));
  queue_.add("a", nullptr, recorder("bounded"), nullptr, milliseconds(100));

  timer->invokeCallback();
  EXPECT_THAT(resolved_, ElementsAre("bounded:timeout"));
  EXPECT_EQ(1U, queue_.size());

  queue_.resolve("a", "found");
  EXPECT_THAT(resolved_, ElementsAre("bounded:timeout", "unbounded:found"));
}

// Destroying the handle removes the request at once.
TEST_F(OnDemandRequestQueueTest, DestroyingTheHandleWithdrawsTheRequest) {
  auto withdrawn = addWithHandle("a", "withdrawn");
  auto waiting = addWithHandle("a", "waiting");
  auto other_key = addWithHandle("b", "other");
  EXPECT_EQ(3U, queue_.size());

  withdrawn.reset();
  EXPECT_EQ(2U, queue_.size());
  queue_.resolve("a", "found");
  EXPECT_THAT(resolved_, ElementsAre("waiting:found"));

  // The last request of a key takes the key with it.
  other_key.reset();
  EXPECT_TRUE(queue_.empty());
  queue_.resolve("b", "found");
  EXPECT_THAT(resolved_, ElementsAre("waiting:found"));
}

// The handle of a resolved request does not post.
TEST_F(OnDemandRequestQueueTest, HandleOfResolvedRequestDoesNothing) {
  auto handle = addWithHandle("a", "resolved");
  queue_.resolve("a", "found");
  EXPECT_THAT(resolved_, ElementsAre("resolved:found"));

  EXPECT_CALL(dispatcher_, post(_)).Times(0);
  handle.reset();
}

// A handle destroyed while the worker delivery is pending cancels the callback, including from an
// earlier callback of the same delivery.
TEST_F(OnDemandRequestQueueTest, DestroyingTheHandleBeforeWorkerDeliveryCancelsTheCallback) {
  NiceMock<Event::MockDispatcher> worker;
  auto add = [&](Queue::Callback callback) {
    auto registration = std::make_shared<Queue::Registration>();
    auto handle = Queue::createHandle(dispatcher_, registration);
    queue_.add("a", &worker, std::move(callback), std::move(registration), std::nullopt);
    return handle;
  };
  Common::CallbackHandlePtr second;
  auto first = add([this, &second](std::string result) {
    resolved_.push_back("first:" + result);
    // The first callback withdraws the second, which is in the same delivery.
    second.reset();
  });
  second = add(recorder("second"));
  auto third = add(recorder("third"));
  auto cancelled = add(recorder("cancelled"));

  Event::PostCb delivery;
  EXPECT_CALL(worker, post(_)).WillOnce([&delivery](Event::PostCb cb) {
    delivery = std::move(cb);
  });
  queue_.resolve("a", "found");
  EXPECT_TRUE(resolved_.empty());

  // Resolved, so the handle has nothing to withdraw, but the delivery must still skip it.
  EXPECT_CALL(dispatcher_, post(_)).Times(0);
  cancelled.reset();
  delivery();
  EXPECT_THAT(resolved_, ElementsAre("first:found", "third:found"));
}

// A handle that outlives the queue does nothing.
TEST_F(OnDemandRequestQueueTest, HandleOutlivesTheQueue) {
  Common::CallbackHandlePtr handle;
  {
    Queue short_lived(dispatcher_, "timeout");
    auto registration = std::make_shared<Queue::Registration>();
    handle = Queue::createHandle(dispatcher_, registration);
    short_lived.add("a", nullptr, recorder("a"), std::move(registration), std::nullopt);
  }
  handle.reset();
  EXPECT_TRUE(resolved_.empty());
}

// Withdrawn requests do not time out, and the last one stops the timer.
TEST_F(OnDemandRequestQueueTest, WithdrawnRequestsDoNotTimeOut) {
  auto* timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*timer, enabled()).Times(testing::AnyNumber());
  bool timer_destroyed = false;
  timer->timer_destroyed_ = &timer_destroyed;
  EXPECT_CALL(*timer, enableTimer(milliseconds(100), _));
  auto first = addWithHandle("a", "first", milliseconds(100));
  auto second = addWithHandle("a", "second", milliseconds(100));

  first.reset();
  EXPECT_FALSE(timer_destroyed);
  second.reset();
  EXPECT_TRUE(timer_destroyed);
  EXPECT_TRUE(queue_.empty());
  EXPECT_TRUE(resolved_.empty());
}

// Transferred requests keep the rest of their timeout and their handles.
TEST_F(OnDemandRequestQueueTest, TransferKeepsTheRemainingTimeoutAndTheHandles) {
  auto* timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*timer, enabled()).Times(testing::AnyNumber());
  EXPECT_CALL(*timer, enableTimer(milliseconds(100), _));
  auto bounded = addWithHandle("a", "bounded", milliseconds(100));
  auto unbounded = addWithHandle("a", "unbounded");
  time_system_.advanceTimeWait(milliseconds(30));

  Queue successor(dispatcher_, "timeout");
  auto* successor_timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*successor_timer, enabled()).Times(testing::AnyNumber());
  EXPECT_CALL(*successor_timer, enableTimer(milliseconds(70), _));
  queue_.transferTo(successor);
  EXPECT_TRUE(queue_.empty());
  EXPECT_EQ(2U, successor.size());
  EXPECT_TRUE(resolved_.empty());

  // The handle withdraws the request from the queue that holds it now.
  unbounded.reset();
  EXPECT_EQ(1U, successor.size());
  successor_timer->invokeCallback();
  EXPECT_THAT(resolved_, ElementsAre("bounded:timeout"));
}

// A successor that already waits for the key keeps its timeout.
TEST_F(OnDemandRequestQueueTest, TransferJoinsTheTimeoutOfTheSuccessor) {
  Queue successor(dispatcher_, "timeout");
  auto* successor_timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*successor_timer, enabled()).Times(testing::AnyNumber());
  EXPECT_CALL(*successor_timer, enableTimer(milliseconds(200), _));
  successor.add("a", nullptr, recorder("successor"), nullptr, milliseconds(200));

  auto* timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*timer, enabled()).Times(testing::AnyNumber());
  EXPECT_CALL(*timer, enableTimer(milliseconds(100), _));
  queue_.add("a", nullptr, recorder("moved"), nullptr, milliseconds(100));
  queue_.transferTo(successor);

  successor_timer->invokeCallback();
  EXPECT_THAT(resolved_, ElementsAre("successor:timeout", "moved:timeout"));
}

} // namespace
} // namespace Config
} // namespace Envoy
