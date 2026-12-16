#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <iterator>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "envoy/common/callback.h"
#include "envoy/event/dispatcher.h"
#include "envoy/event/timer.h"

#include "source/common/common/assert.h"
#include "source/common/event/deferred_task.h"

#include "absl/container/node_hash_map.h"

namespace Envoy {
namespace Config {

/**
 * The requests that wait on the main thread for an on-demand discovery (a virtual host over VHDS, a
 * scope's route configuration over SRDS, a cluster, ...) to be answered by the management server,
 * each resolved with a `Result`.
 *
 * The requests are grouped by a key, the resource they wait for. Requests for the same resource
 * that arrive while the first is in flight join it and share its timeout, like the clusters
 * on-demand discovery does: the timer is started by the first request that has a timeout, joiners
 * only wait for what remains of it, and when it expires every request with a timeout is resolved
 * with the timeout result of the queue. A request that arrives after that starts a new timeout. The
 * discovery itself is not cancelled: the subscription is kept, so a late answer is still applied.
 *
 * A request that stopped waiting, e.g. because the stream that asked for it is gone, is removed
 * from the queue right away: the requester holds the handle that goes with its request, and
 * destroying it, from any thread, withdraws the request.
 *
 * The queue lives on the main thread, and so do the callbacks, which are expected to post the
 * result to the worker the request came from.
 */
template <class Result> class OnDemandRequestQueue {
public:
  using Callback = std::function<void(Result)>;

private:
  struct Request;
  using Requests = std::list<Request>;

public:
  // The link between a request and its handle, which is created on the thread of the requester
  // while the request is queued on the main thread. Only the queue uses what is in it, on the main
  // thread.
  struct Registration {
    OnDemandRequestQueue* queue_{nullptr};
    // Set once the request left the queue, so that its handle does not have to be posted to the
    // main thread to withdraw it.
    std::atomic<bool> done_{false};
    // The group of the request, and the request within it.
    std::string key_;
    typename Requests::iterator request_;
  };
  using RegistrationSharedPtr = std::shared_ptr<Registration>;

  /**
   * @return the handle for a request that will be queued with `registration`. Destroying it
   * withdraws the request, or does nothing once the request was resolved. It can be destroyed on
   * any thread.
   */
  static Common::CallbackHandlePtr createHandle(Event::Dispatcher& main_thread_dispatcher,
                                                RegistrationSharedPtr registration) {
    return std::make_unique<Handle>(main_thread_dispatcher, std::move(registration));
  }

  /**
   * @param timeout_result what the requests that have a timeout are resolved with when it expires.
   */
  OnDemandRequestQueue(Event::Dispatcher& main_thread_dispatcher, Result timeout_result)
      : dispatcher_(main_thread_dispatcher), timeout_result_(std::move(timeout_result)) {}

  ~OnDemandRequestQueue() {
    for (auto& [key, group] : groups_) {
      for (auto& request : group.requests_) {
        release(request);
      }
    }
  }

  /**
   * Queues a request for `key`.
   * @param registration the registration of the request's handle, if it has one.
   * @param timeout how long the request may wait for the key to be answered, if it is bounded.
   */
  void add(const std::string& key, Callback callback, RegistrationSharedPtr registration,
           std::optional<std::chrono::milliseconds> timeout) {
    Group& group = groups_[key];
    group.requests_.push_back({std::move(callback), timeout.has_value(), std::move(registration)});
    if (auto& registered = group.requests_.back().registration_; registered != nullptr) {
      registered->queue_ = this;
      registered->key_ = key;
      registered->request_ = std::prev(group.requests_.end());
    }
    ++size_;
    if (timeout.has_value() && (group.timer_ == nullptr || !group.timer_->enabled())) {
      armTimer(key, group, *timeout);
    }
  }

  /** Resolves, and removes, the requests for `key`. */
  void resolve(const std::string& key, const Result& result) {
    const auto it = groups_.find(key);
    if (it == groups_.end()) {
      return;
    }
    Requests requests = std::move(it->second.requests_);
    size_ -= requests.size();
    eraseGroup(it);
    run(requests, result);
  }

  /**
   * Resolves, and removes, the requests of each key for which `decide` returns a result. The
   * requests of the other keys keep waiting.
   */
  void resolveIf(const std::function<std::optional<Result>(const std::string& key)>& decide) {
    std::vector<std::pair<Requests, Result>> resolved;
    for (auto it = groups_.begin(); it != groups_.end();) {
      std::optional<Result> result = decide(it->first);
      if (!result.has_value()) {
        ++it;
        continue;
      }
      size_ -= it->second.requests_.size();
      resolved.emplace_back(std::move(it->second.requests_), std::move(*result));
      auto erased = it++;
      eraseGroup(erased);
    }
    // The callbacks run once the queue is consistent again.
    for (auto& [requests, result] : resolved) {
      run(requests, result);
    }
  }

  /** Resolves, and removes, all the requests. */
  void resolveAll(const Result& result) {
    Requests requests;
    for (auto it = groups_.begin(); it != groups_.end();) {
      requests.splice(requests.end(), it->second.requests_);
      auto erased = it++;
      eraseGroup(erased);
    }
    size_ = 0;
    run(requests, result);
  }

  /**
   * Hands all the requests over to `successor`, which takes over their keys and handles. A request
   * that has a timeout keeps the remainder of it if `successor` has not started one for the same
   * key.
   */
  void transferTo(OnDemandRequestQueue& successor) {
    for (auto it = groups_.begin(); it != groups_.end();) {
      Group& from = it->second;
      Group& to = successor.groups_[it->first];
      const bool armed = from.timer_ != nullptr && from.timer_->enabled();
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
          from.deadline_ - dispatcher_.timeSource().monotonicTime());
      while (!from.requests_.empty()) {
        // Splicing keeps the position of the request valid, which its handle refers to.
        to.requests_.splice(to.requests_.end(), from.requests_, from.requests_.begin());
        if (auto& registration = to.requests_.back().registration_; registration != nullptr) {
          registration->queue_ = &successor;
        }
        ++successor.size_;
      }
      if (armed && (to.timer_ == nullptr || !to.timer_->enabled())) {
        successor.armTimer(it->first, to, std::max(remaining, std::chrono::milliseconds(0)));
      }
      auto erased = it++;
      eraseGroup(erased);
    }
    size_ = 0;
  }

  bool empty() const { return size_ == 0; }
  size_t size() const { return size_; }

private:
  struct Request {
    Callback callback_;
    // Whether the request has a timeout, and is resolved as timed out when its group's expires.
    bool bounded_;
    RegistrationSharedPtr registration_;
  };
  struct Group {
    Requests requests_;
    // Created with the first timeout, and reused for the next ones.
    Event::TimerPtr timer_;
    std::chrono::steady_clock::time_point deadline_;
  };
  using Groups = absl::node_hash_map<std::string, Group>;

  class Handle : public Common::CallbackHandle {
  public:
    Handle(Event::Dispatcher& main_thread_dispatcher, RegistrationSharedPtr registration)
        : dispatcher_(main_thread_dispatcher), registration_(std::move(registration)) {}
    ~Handle() override {
      if (registration_->done_) {
        return;
      }
      // The request was queued by a task posted earlier, so it is there by the time this runs.
      dispatcher_.post([registration = std::move(registration_)] {
        if (registration->queue_ != nullptr) {
          registration->queue_->cancel(*registration);
        }
      });
    }

  private:
    Event::Dispatcher& dispatcher_;
    RegistrationSharedPtr registration_;
  };

  static void release(Request& request) {
    if (request.registration_ != nullptr) {
      request.registration_->queue_ = nullptr;
      request.registration_->done_ = true;
    }
  }

  void cancel(Registration& registration) {
    const auto it = groups_.find(registration.key_);
    ASSERT(it != groups_.end());
    it->second.requests_.erase(registration.request_);
    --size_;
    registration.queue_ = nullptr;
    registration.done_ = true;
    if (it->second.requests_.empty()) {
      eraseGroup(it);
    }
  }

  void armTimer(const std::string& key, Group& group, std::chrono::milliseconds timeout) {
    if (group.timer_ == nullptr) {
      group.timer_ = dispatcher_.createTimer([this, key] { onTimeout(key); });
    }
    group.deadline_ = dispatcher_.timeSource().monotonicTime() + timeout;
    group.timer_->enableTimer(timeout);
  }

  void onTimeout(const std::string& key) {
    const auto it = groups_.find(key);
    if (it == groups_.end()) {
      return;
    }
    Requests timed_out;
    for (auto request = it->second.requests_.begin(); request != it->second.requests_.end();) {
      const auto next = std::next(request);
      if (request->bounded_) {
        timed_out.splice(timed_out.end(), it->second.requests_, request);
      }
      request = next;
    }
    size_ -= timed_out.size();
    if (it->second.requests_.empty()) {
      eraseGroup(it, true);
    }
    run(timed_out, timeout_result_);
  }

  // Removes the group. `from_timer` is whether it is the group's own timer that is running, which
  // is then destroyed once it has returned.
  void eraseGroup(typename Groups::iterator it, bool from_timer = false) {
    if (from_timer && it->second.timer_ != nullptr) {
      // The task is a std::function, which needs a copyable target.
      Event::DeferredTaskUtil::deferredRun(
          dispatcher_, [timer = std::shared_ptr<Event::Timer>(std::move(it->second.timer_))] {});
    }
    groups_.erase(it);
  }

  void run(Requests& requests, const Result& result) {
    for (auto& request : requests) {
      release(request);
      request.callback_(result);
    }
  }

  Event::Dispatcher& dispatcher_;
  const Result timeout_result_;
  Groups groups_;
  size_t size_{0};
};

} // namespace Config
} // namespace Envoy
