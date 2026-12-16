#include "source/common/config/on_demand_request_queue.h"

#include <algorithm>
#include <iterator>

#include "source/common/event/deferred_task.h"

namespace Envoy {
namespace Config {

void OnDemandRequestQueue::add(const std::string& key, Callback callback, Requester requester,
                               std::optional<std::chrono::milliseconds> timeout) {
  if (size_ >= prune_threshold_) {
    pruneExpired();
  }
  Group& group = groups_[key];
  group.requests_.push_back({std::move(callback), std::move(requester), timeout.has_value()});
  ++size_;
  if (timeout.has_value() && (group.timer_ == nullptr || !group.timer_->enabled())) {
    armTimer(key, group, *timeout);
  }
}

void OnDemandRequestQueue::armTimer(const std::string& key, Group& group,
                                    std::chrono::milliseconds timeout) {
  if (group.timer_ == nullptr) {
    group.timer_ = dispatcher_.createTimer([this, key] { onTimeout(key); });
  }
  group.deadline_ = dispatcher_.timeSource().monotonicTime() + timeout;
  group.timer_->enableTimer(timeout);
}

void OnDemandRequestQueue::onTimeout(const std::string& key) {
  const auto it = groups_.find(key);
  if (it == groups_.end()) {
    return;
  }
  std::vector<Request> timed_out;
  std::vector<Request> waiting;
  for (auto& request : it->second.requests_) {
    (request.bounded_ ? timed_out : waiting).push_back(std::move(request));
  }
  size_ -= timed_out.size();
  if (waiting.empty()) {
    eraseGroup(it, true);
  } else {
    it->second.requests_ = std::move(waiting);
  }
  run(timed_out, Result::timedOut());
}

void OnDemandRequestQueue::eraseGroup(Groups::iterator it, bool from_timer) {
  if (from_timer && it->second.timer_ != nullptr) {
    // The task is a std::function, which needs a copyable target.
    Event::DeferredTaskUtil::deferredRun(
        dispatcher_, [timer = std::shared_ptr<Event::Timer>(std::move(it->second.timer_))] {});
  }
  groups_.erase(it);
}

void OnDemandRequestQueue::run(std::vector<Request>& requests, Result result) {
  for (auto& request : requests) {
    // Nobody is waiting for an expired one; running it would only post a no-op to its worker.
    if (!request.expired()) {
      request.callback_(result);
    }
  }
}

void OnDemandRequestQueue::resolve(const std::string& key, Result result) {
  const auto it = groups_.find(key);
  if (it == groups_.end()) {
    return;
  }
  std::vector<Request> requests = std::move(it->second.requests_);
  size_ -= requests.size();
  eraseGroup(it);
  run(requests, result);
}

void OnDemandRequestQueue::resolveIf(
    const std::function<std::optional<Result>(const std::string& key)>& decide) {
  std::vector<std::pair<std::vector<Request>, Result>> resolved;
  for (auto it = groups_.begin(); it != groups_.end();) {
    const std::optional<Result> result = decide(it->first);
    if (!result.has_value()) {
      ++it;
      continue;
    }
    size_ -= it->second.requests_.size();
    resolved.emplace_back(std::move(it->second.requests_), *result);
    auto erased = it++;
    eraseGroup(erased);
  }
  // The callbacks run once the queue is consistent again.
  for (auto& [requests, result] : resolved) {
    run(requests, result);
  }
}

void OnDemandRequestQueue::resolveAll(Result result) {
  std::vector<Request> requests;
  for (auto it = groups_.begin(); it != groups_.end();) {
    std::move(it->second.requests_.begin(), it->second.requests_.end(),
              std::back_inserter(requests));
    auto erased = it++;
    eraseGroup(erased);
  }
  size_ = 0;
  prune_threshold_ = MinPruneThreshold;
  run(requests, result);
}

void OnDemandRequestQueue::transferTo(OnDemandRequestQueue& successor) {
  for (auto it = groups_.begin(); it != groups_.end();) {
    Group& from = it->second;
    Group& to = successor.groups_[it->first];
    const bool armed = from.timer_ != nullptr && from.timer_->enabled();
    const auto now = dispatcher_.timeSource().monotonicTime();
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(from.deadline_ - now);
    successor.size_ += from.requests_.size();
    for (auto& request : from.requests_) {
      to.requests_.push_back(std::move(request));
    }
    if (armed && (to.timer_ == nullptr || !to.timer_->enabled())) {
      successor.armTimer(it->first, to, std::max(remaining, std::chrono::milliseconds(0)));
    }
    auto erased = it++;
    eraseGroup(erased);
  }
  size_ = 0;
  prune_threshold_ = MinPruneThreshold;
}

void OnDemandRequestQueue::pruneExpired() {
  for (auto it = groups_.begin(); it != groups_.end();) {
    auto& requests = it->second.requests_;
    size_ -= std::erase_if(requests, [](const Request& request) { return request.expired(); });
    if (requests.empty()) {
      auto erased = it++;
      eraseGroup(erased);
    } else {
      ++it;
    }
  }
  // Scan again once the queue has doubled, not on every addition while all the requests are alive.
  prune_threshold_ = std::max(MinPruneThreshold, 2 * size_);
}

} // namespace Config
} // namespace Envoy
