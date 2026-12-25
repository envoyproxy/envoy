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

#include "absl/container/flat_hash_map.h"
#include "absl/container/node_hash_map.h"

namespace Envoy {
namespace Config {

/**
 * The main thread queue of the requests waiting for an on-demand discovery, each resolved with a
 * `Result`.
 *
 * Requests are grouped by the resource they wait for and share the first one's timeout, as in
 * on-demand CDS: it starts the timer, joiners wait for what remains, and on expiry the requests
 * with a timeout resolve with the timeout result. A late answer is still applied.
 *
 * Destroying a request's handle, from any thread, withdraws it and cancels its callback, even one
 * already posted to its worker. A request's callback runs on its worker, with one post per worker
 * for the requests resolved together; without a worker it runs on the main thread.
 */
template <class Result> class OnDemandRequestQueue {
public:
  using Callback = std::function<void(Result)>;

private:
  struct Request;
  using Requests = std::list<Request>;

public:
  // Links a request to its handle.
  struct Registration {
    OnDemandRequestQueue* queue_{nullptr};
    // Set once the request left the queue, so its handle has nothing to post.
    std::atomic<bool> done_{false};
    // Set when the handle is destroyed, on any thread, so a delivery that is already posted to the
    // worker is skipped.
    std::atomic<bool> cancelled_{false};
    std::string key_;
    typename Requests::iterator request_;
  };
  using RegistrationSharedPtr = std::shared_ptr<Registration>;

  /** @return the handle of the request that will be queued with `registration`. */
  static Common::CallbackHandlePtr createHandle(Event::Dispatcher& main_thread_dispatcher,
                                                RegistrationSharedPtr registration) {
    return std::make_unique<Handle>(main_thread_dispatcher, std::move(registration));
  }

  /** @param timeout_result what the requests with a timeout are resolved with on expiry. */
  OnDemandRequestQueue(Event::Dispatcher& main_thread_dispatcher, Result timeout_result)
      : dispatcher_(main_thread_dispatcher), timeout_result_(std::move(timeout_result)) {}

  ~OnDemandRequestQueue() {
    for (auto& [key, group] : groups_) {
      for (auto& request : group.requests_) {
        release(request);
      }
    }
  }

  /** Queues a request for `key` from `worker`, with its handle's registration and timeout. */
  void add(const std::string& key, Event::Dispatcher* worker, Callback callback,
           RegistrationSharedPtr registration, std::optional<std::chrono::milliseconds> timeout) {
    Group& group = groups_[key];
    group.requests_.push_back(
        {worker, std::move(callback), timeout.has_value(), std::move(registration)});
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
    Batch batch;
    collect(requests, result, batch);
    flush(batch);
  }

  /** Resolves the requests of each key for which `decide` returns a result. */
  void resolveIf(const std::function<std::optional<Result>(const std::string& key)>& decide) {
    Batch batch;
    for (auto it = groups_.begin(); it != groups_.end();) {
      std::optional<Result> result = decide(it->first);
      if (!result.has_value()) {
        ++it;
        continue;
      }
      size_ -= it->second.requests_.size();
      collect(it->second.requests_, *result, batch);
      auto erased = it++;
      eraseGroup(erased);
    }
    // Run the callbacks once the queue is consistent.
    flush(batch);
  }

  /** Removes all the requests without resolving them. */
  void clear() {
    for (auto& [key, group] : groups_) {
      for (auto& request : group.requests_) {
        release(request);
      }
    }
    groups_.clear();
    size_ = 0;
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
    Batch batch;
    collect(requests, result, batch);
    flush(batch);
  }

  /** Hands the requests over to `successor`, keeping their timeout unless it has one for the key.
   */
  void transferTo(OnDemandRequestQueue& successor) {
    for (auto it = groups_.begin(); it != groups_.end();) {
      Group& from = it->second;
      Group& to = successor.groups_[it->first];
      const bool armed = from.timer_ != nullptr && from.timer_->enabled();
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
          from.deadline_ - dispatcher_.timeSource().monotonicTime());
      while (!from.requests_.empty()) {
        // Splicing keeps the position the handle refers to valid.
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
    // The worker the callback runs on; null for the main thread.
    Event::Dispatcher* worker_;
    Callback callback_;
    // Whether it times out with its group.
    bool bounded_;
    RegistrationSharedPtr registration_;
  };
  struct Group {
    Requests requests_;
    Event::TimerPtr timer_;
    std::chrono::steady_clock::time_point deadline_;
  };
  using Groups = absl::node_hash_map<std::string, Group>;

  class Handle : public Common::CallbackHandle {
  public:
    Handle(Event::Dispatcher& main_thread_dispatcher, RegistrationSharedPtr registration)
        : dispatcher_(main_thread_dispatcher), registration_(std::move(registration)) {}
    ~Handle() override {
      registration_->cancelled_ = true;
      if (registration_->done_) {
        return;
      }
      // The request was queued by an earlier post, so it is there when this runs.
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
    Batch batch;
    collect(timed_out, timeout_result_, batch);
    flush(batch);
  }

  // `from_timer`: the group's own timer is running, so destroy it after it returns.
  void eraseGroup(typename Groups::iterator it, bool from_timer = false) {
    if (from_timer && it->second.timer_ != nullptr) {
      // std::function needs a copyable target.
      Event::DeferredTaskUtil::deferredRun(
          dispatcher_, [timer = std::shared_ptr<Event::Timer>(std::move(it->second.timer_))] {});
    }
    groups_.erase(it);
  }

  // A callback to run with its result, unless its handle was destroyed meanwhile.
  struct Delivery {
    Callback callback_;
    Result result_;
    RegistrationSharedPtr registration_;

    void run() {
      if (registration_ == nullptr || !registration_->cancelled_) {
        callback_(result_);
      }
    }
  };
  // The deliveries by worker.
  using Batch = absl::flat_hash_map<Event::Dispatcher*, std::vector<Delivery>>;

  void collect(Requests& requests, const Result& result, Batch& batch) {
    for (auto& request : requests) {
      release(request);
      batch[request.worker_].push_back(
          {std::move(request.callback_), result, std::move(request.registration_)});
    }
  }

  // One post per worker.
  void flush(Batch& batch) {
    for (auto& [worker, callbacks] : batch) {
      if (worker == nullptr) {
        for (auto& delivery : callbacks) {
          delivery.run();
        }
        continue;
      }
      worker->post([deliveries = std::make_shared<std::vector<Delivery>>(std::move(callbacks))] {
        for (auto& delivery : *deliveries) {
          delivery.run();
        }
      });
    }
  }

  Event::Dispatcher& dispatcher_;
  const Result timeout_result_;
  Groups groups_;
  size_t size_{0};
};

} // namespace Config
} // namespace Envoy
