#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "envoy/event/dispatcher.h"
#include "envoy/event/timer.h"
#include "envoy/http/filter.h"

#include "absl/container/flat_hash_map.h"

namespace Envoy {
namespace Router {

/**
 * The requests that wait on the main thread for an on-demand route discovery (a virtual host over
 * VHDS, or a scope's route configuration over SRDS) to be answered by the management server.
 *
 * The requests are grouped by a key, the resource they wait for. Requests for the same resource
 * that arrive while the first is in flight join it and share its timeout, like the clusters
 * on-demand discovery does: the timer is started by the first request that has a timeout, joiners
 * only wait for what remains of it, and when it expires every request with a timeout is resolved as
 * timed out. A request that arrives after that starts a new timeout. The discovery itself is not
 * cancelled: the subscription is kept, so a late answer is still applied.
 *
 * A request that carries a `requester` is dropped, without being resolved, once the requester has
 * expired, i.e. the stream that asked for it is gone, instead of staying queued until its key is
 * answered, which may be never. Such requests are removed lazily, when the queue has doubled in
 * size since the last scan, so queueing stays amortized O(1).
 *
 * Not thread safe: it lives on the main thread, and the callbacks run on it. A callback is expected
 * to post the result to the worker the request came from.
 */
class OnDemandRequestQueue {
public:
  using Result = Http::RouteConfigUpdateResult;
  using Callback = std::function<void(Result)>;
  // Identifies the stream that waits, as a weak_ptr of the object that keeps it alive.
  using Requester = std::optional<std::weak_ptr<void>>;

  // The size at which the queue is first scanned for expired requests.
  static constexpr size_t MinPruneThreshold = 64;

  explicit OnDemandRequestQueue(Event::Dispatcher& main_thread_dispatcher)
      : dispatcher_(main_thread_dispatcher) {}

  /**
   * Queues a request for `key`.
   * @param timeout how long the request may wait for the key to be answered, if it is bounded.
   */
  void add(const std::string& key, Callback callback, Requester requester,
           std::optional<std::chrono::milliseconds> timeout);

  /** Resolves, and removes, the requests for `key`. */
  void resolve(const std::string& key, Result result);

  /**
   * Resolves, and removes, the requests of each key for which `decide` returns a result. The
   * requests of the other keys keep waiting.
   */
  void resolveIf(const std::function<std::optional<Result>(const std::string& key)>& decide);

  /** Resolves, and removes, all the requests. */
  void resolveAll(Result result);

  /**
   * Hands all the requests over to `successor`, which takes over their keys. A request that has
   * a timeout keeps the remainder of it if `successor` has not started one for the same key.
   */
  void transferTo(OnDemandRequestQueue& successor);

  bool empty() const { return size_ == 0; }
  size_t size() const { return size_; }

private:
  struct Request {
    Callback callback_;
    Requester requester_;
    // Whether the request has a timeout, and is resolved as timed out when its group's expires.
    bool bounded_;
    bool expired() const { return requester_.has_value() && requester_->expired(); }
  };
  struct Group {
    std::vector<Request> requests_;
    // Created with the first timeout, and reused for the next ones.
    Event::TimerPtr timer_;
    std::chrono::steady_clock::time_point deadline_;
  };
  using Groups = absl::flat_hash_map<std::string, Group>;

  void armTimer(const std::string& key, Group& group, std::chrono::milliseconds timeout);
  void onTimeout(const std::string& key);
  // Removes the group. `from_timer` is whether it is the group's own timer that is running, which
  // is then destroyed once it has returned.
  void eraseGroup(Groups::iterator it, bool from_timer = false);
  void run(std::vector<Request>& requests, Result result);
  void pruneExpired();

  Event::Dispatcher& dispatcher_;
  Groups groups_;
  size_t size_{0};
  size_t prune_threshold_{MinPruneThreshold};
};

} // namespace Router
} // namespace Envoy
