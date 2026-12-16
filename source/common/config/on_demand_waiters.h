#pragma once

#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "envoy/common/callback.h"
#include "envoy/event/dispatcher.h"
#include "envoy/thread_local/thread_local.h"

#include "source/common/common/assert.h"

#include "absl/container/flat_hash_map.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Config {

/**
 * The part of an on-demand discovery (VHDS, S/RDS, CDS) that lives on a worker thread: the
 * requests waiting for the answer to a key (a domain, a scope, a cluster name). A request is
 * removed by destroying its handle, on its own thread, so a request that gives up (its stream
 * ended, or its timeout expired) leaves nothing behind and no other thread is involved.
 *
 * Only the discovery itself, which is shared by all the workers, is driven from the main thread,
 * see OnDemandWaiterRegistry. This is the structure Upstream::ClusterDiscoveryManager has for
 * on-demand CDS.
 */
template <typename Result>
class ThreadLocalOnDemandWaiters : public ThreadLocal::ThreadLocalObject {
public:
  using Callback = std::function<void(Result)>;

  struct Added {
    // Destroy it to stop waiting; the callback is not called after that.
    Common::CallbackHandlePtr handle_;
    // No other request for the key was waiting on this thread, so this one has to ask for the
    // discovery.
    bool first_for_key_;
  };

  Added add(const std::string& key, Callback callback) {
    auto& list = waiters_[key];
    auto item = std::make_shared<Item>(std::move(callback));
    item->self_ = list.emplace(list.end(), item);
    const bool first = list.size() == 1;
    return {std::make_unique<Handle>(*this, std::weak_ptr<bool>(alive_), key,
                                     std::weak_ptr<Item>(item)),
            first};
  }

  // Calls and drops every callback waiting for the key.
  void complete(absl::string_view key, Result result) {
    auto it = waiters_.find(key);
    if (it == waiters_.end()) {
      return;
    }
    List extracted;
    extracted.swap(it->second);
    waiters_.erase(it);
    for (auto& item : extracted) {
      // The handle must not touch the (extracted) list any more.
      item->self_.reset();
    }
    for (auto& item : extracted) {
      // A callback that ran earlier may have destroyed the handle of this one, which clears it.
      auto callback = std::move(item->callback_);
      if (callback != nullptr) {
        callback(result);
      }
    }
  }

  // Calls and drops every callback, whatever its key.
  void completeAll(Result result) {
    absl::flat_hash_map<std::string, List> all;
    all.swap(waiters_);
    for (auto& entry : all) {
      for (auto& item : entry.second) {
        item->self_.reset();
      }
    }
    for (auto& entry : all) {
      for (auto& item : entry.second) {
        auto callback = std::move(item->callback_);
        if (callback != nullptr) {
          callback(result);
        }
      }
    }
  }

  size_t size() const {
    size_t total = 0;
    for (const auto& entry : waiters_) {
      total += entry.second.size();
    }
    return total;
  }

private:
  struct Item;
  using ItemPtr = std::shared_ptr<Item>;
  using List = std::list<ItemPtr>;
  struct Item {
    explicit Item(Callback callback) : callback_(std::move(callback)) {}
    Callback callback_;
    // Where the item is in the list of its key, unless the list was extracted by complete().
    std::optional<typename List::iterator> self_;
  };

  class Handle : public Common::CallbackHandle {
  public:
    Handle(ThreadLocalOnDemandWaiters& parent, std::weak_ptr<bool> parent_alive, std::string key,
           std::weak_ptr<Item> item)
        : parent_(parent), parent_alive_(std::move(parent_alive)), key_(std::move(key)),
          item_(std::move(item)) {}
    ~Handle() override {
      // The registry can be gone before the request, when its thread shuts down first.
      if (parent_alive_.lock() != nullptr) {
        parent_.erase(key_, item_.lock());
      }
    }

  private:
    ThreadLocalOnDemandWaiters& parent_;
    std::weak_ptr<bool> parent_alive_;
    const std::string key_;
    std::weak_ptr<Item> item_;
  };

  void erase(const std::string& key, ItemPtr item) {
    if (item == nullptr) {
      return;
    }
    item->callback_ = nullptr;
    if (!item->self_.has_value()) {
      return;
    }
    auto it = waiters_.find(key);
    ASSERT(it != waiters_.end());
    it->second.erase(*item->self_);
    item->self_.reset();
    if (it->second.empty()) {
      waiters_.erase(it);
    }
  }

  absl::flat_hash_map<std::string, List> waiters_;
  std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

/**
 * Owned by the main thread object that runs an on-demand discovery. Requests wait on the thread
 * they come from (ThreadLocalOnDemandWaiters), the owner is told about a key on the main thread
 * when the first request for it on a thread arrives, runs the discovery, and calls resolve() when
 * it has the answer, which wakes the requests for the key on every thread.
 *
 * The owner decides what it keeps on the main thread. It only needs to keep one entry per key
 * being discovered, never one per request, since a request that gives up never reaches it.
 */
template <typename Result> class OnDemandWaiterRegistry {
public:
  using Waiters = ThreadLocalOnDemandWaiters<Result>;
  using Callback = typename Waiters::Callback;
  // Runs on the main thread. May run again for a key that is already being discovered, when the
  // requests of one thread gave up and another request comes.
  using RequestHandler = std::function<void(const std::string& key)>;

  OnDemandWaiterRegistry(ThreadLocal::SlotAllocator& tls, Event::Dispatcher& main_dispatcher,
                         RequestHandler on_request)
      : slot_(ThreadLocal::TypedSlot<Waiters>::makeUnique(tls)), main_dispatcher_(main_dispatcher),
        on_request_(std::move(on_request)) {
    slot_->set([](Event::Dispatcher&) { return std::make_shared<Waiters>(); });
  }

  // Called on a worker thread. The callback runs on that thread, once resolve() is called for the
  // key; it does not run if the returned handle was destroyed before.
  Common::CallbackHandlePtr add(const std::string& key, Callback callback) {
    auto waiters = slot_->get();
    ASSERT(waiters.has_value());
    auto added = waiters->add(key, std::move(callback));
    if (added.first_for_key_) {
      main_dispatcher_.post([this, alive = std::weak_ptr<bool>(alive_), key]() {
        if (alive.lock() != nullptr) {
          on_request_(key);
        }
      });
    }
    return std::move(added.handle_);
  }

  // Called on the main thread: the requests waiting for the key on every thread are called with
  // the result, from a later iteration of each thread's event loop.
  void resolve(const std::string& key, Result result) {
    if (slot_->isShutdown()) {
      return;
    }
    slot_->runOnAllThreads([key, result](OptRef<Waiters> waiters) {
      if (waiters.has_value()) {
        waiters->complete(key, result);
      }
    });
  }

  // Called on the main thread by an owner that is going away, so that its requests are not left
  // waiting for an answer that can not come.
  void resolveAll(Result result) {
    if (slot_->isShutdown()) {
      return;
    }
    slot_->runOnAllThreads([result](OptRef<Waiters> waiters) {
      if (waiters.has_value()) {
        waiters->completeAll(result);
      }
    });
  }

private:
  ThreadLocal::TypedSlotPtr<Waiters> slot_;
  Event::Dispatcher& main_dispatcher_;
  RequestHandler on_request_;
  std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

} // namespace Config
} // namespace Envoy
