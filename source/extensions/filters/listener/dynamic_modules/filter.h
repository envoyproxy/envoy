#pragma once

#include <atomic>
#include <deque>

#include "envoy/http/async_client.h"
#include "envoy/network/filter.h"
#include "envoy/network/listener_filter_buffer.h"

#include "source/common/common/logger.h"
#include "source/extensions/dynamic_modules/dynamic_modules.h"
#include "source/extensions/dynamic_modules/scheduler.h"
#include "source/extensions/filters/listener/dynamic_modules/filter_config.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace ListenerFilters {

class DynamicModuleListenerFilter;
using DynamicModuleListenerFilterSharedPtr = std::shared_ptr<DynamicModuleListenerFilter>;
using DynamicModuleListenerFilterWeakPtr = std::weak_ptr<DynamicModuleListenerFilter>;

/**
 * A listener filter that uses a dynamic module. Corresponds to a single accepted connection.
 */
class DynamicModuleListenerFilter
    : public Network::ListenerFilter,
      public std::enable_shared_from_this<DynamicModuleListenerFilter>,
      public Logger::Loggable<Logger::Id::dynamic_modules> {
public:
  explicit DynamicModuleListenerFilter(DynamicModuleListenerFilterConfigSharedPtr config);
  ~DynamicModuleListenerFilter() override;

  // ---------- Network::ListenerFilter ----------
  Network::FilterStatus onAccept(Network::ListenerFilterCallbacks& cb) override;
  Network::FilterStatus onData(Network::ListenerFilterBuffer& buffer) override;
  void onClose() override;
  size_t maxReadBytes() const override;

  // Accessors for ABI callbacks.
  Network::ListenerFilterCallbacks* callbacks() { return callbacks_; }
  Network::ListenerFilterBuffer* currentBuffer() { return current_buffer_; }
  Network::Address::InstanceConstSharedPtr& cachedOriginalDst() { return cached_original_dst_; }

  // RAII guard placed at each event hook that can invoke a module filter-state getter. Nested hooks
  // share the outermost scope, so the returned views stay valid until the outermost hook returns
  // and are then cleared.
  class HookScope {
  public:
    explicit HookScope(DynamicModuleListenerFilter& filter) : filter_(filter) {
      ++filter_.hook_depth_;
    }
    ~HookScope() {
      if (--filter_.hook_depth_ == 0) {
        filter_.filter_state_scratch_.clear();
      }
    }

  private:
    DynamicModuleListenerFilter& filter_;
  };

  /**
   * Continues the listener filter chain. While the runtime guard
   * `listener_filter_reentrant_continue_guard` is on, the socket defers a continue made from inside
   * onAccept or onData until that hook returns, and ignores one from onClose, so the callbacks stay
   * valid for the rest of the hook. A successful continue from any other hook, such as a scheduled
   * event or an HTTP callout completion, runs at once and can move the socket and the stream info
   * out to the new connection, so the callbacks are dropped and every later callback of the module
   * takes its no-callbacks path. A scheduler created after that stays inactive.
   */
  void continueFilterChain(bool success);

  // Test-only accessor for the number of buffered filter-state getter results.
  size_t filterStateScratchSizeForTest() const { return filter_state_scratch_.size(); }

  // Scratch buffer for serialized typed filter-state getter results. A deque keeps stable element
  // addresses, so consecutive getter calls in the same hook stay valid until the hook returns.
  std::deque<std::string> filter_state_scratch_;

  // Depth of nested event hooks. The scratch is cleared when the outermost hook returns.
  uint32_t hook_depth_ = 0;

  // RAII guard placed at the hooks the listener filter manager calls, onAccept, onData and onClose.
  // The manager defers a continue made while one of them is on the stack.
  class AcceptHookScope {
  public:
    explicit AcceptHookScope(DynamicModuleListenerFilter& filter) : filter_(filter) {
      ++filter_.accept_hook_depth_;
    }
    ~AcceptHookScope() { --filter_.accept_hook_depth_; }

  private:
    DynamicModuleListenerFilter& filter_;
  };

  // Test-only setters.
  void setCallbacksForTest(Network::ListenerFilterCallbacks* callbacks) { callbacks_ = callbacks; }
  void setCurrentBufferForTest(Network::ListenerFilterBuffer* buffer) { current_buffer_ = buffer; }

  /**
   * Check if the filter has been destroyed.
   */
  bool isDestroyed() const { return destroyed_; }

  /**
   * Get the filter configuration.
   */
  const DynamicModuleListenerFilterConfig& getFilterConfig() const { return *config_; }

  /**
   * Sends an HTTP callout to the specified cluster with the given message.
   */
  envoy_dynamic_module_type_http_callout_init_result
  sendHttpCallout(uint64_t* callout_id_out, absl::string_view cluster_name,
                  Http::RequestMessagePtr&& message, uint64_t timeout_milliseconds);

  /**
   * This is called when an event is scheduled via DynamicModuleListenerFilterScheduler.
   */
  void onScheduled(uint64_t event_id);

  /**
   * Returns the worker dispatcher this filter is running on; safe to call from any thread.
   * Returns nullptr until callbacks are wired and after the filter is destroyed.
   */
  Event::Dispatcher* dispatcher() { return cached_dispatcher_.load(std::memory_order_acquire); }

  /**
   * Returns the target that the schedulers of this filter post through, creating it on first use.
   * Must be called on the worker thread of the filter.
   */
  const DynamicModuleSchedulerTargetSharedPtr<DynamicModuleListenerFilter>& ensureSchedulerTarget();

  // Test-only accessor for the scheduler target, which is null until a scheduler is created.
  const DynamicModuleSchedulerTargetSharedPtr<DynamicModuleListenerFilter>&
  schedulerTargetForTest() const {
    return scheduler_target_;
  }

  /**
   * Returns the worker index assigned to this filter.
   */
  uint32_t workerIndex() const { return worker_index_; }

private:
  /**
   * Initializes the in-module filter.
   */
  void initializeInModuleFilter();

  /**
   * Helper to get the `this` pointer as a void pointer.
   */
  void* thisAsVoidPtr() { return static_cast<void*>(this); }

  /**
   * Called when filter is destroyed. Forwards the call to the module via
   * on_listener_filter_destroy_ and resets in_module_filter_ to null. Subsequent calls are a
   * no-op.
   */
  void destroy();

  const DynamicModuleListenerFilterConfigSharedPtr config_;
  envoy_dynamic_module_type_listener_filter_module_ptr in_module_filter_ = nullptr;

  // Worker-thread only; foreign threads must use `dispatcher()`.
  Network::ListenerFilterCallbacks* callbacks_ = nullptr;

  // Current buffer, only valid during onData callback.
  Network::ListenerFilterBuffer* current_buffer_ = nullptr;

  // Cached original destination address to ensure lifetime extends beyond ABI callback.
  Network::Address::InstanceConstSharedPtr cached_original_dst_;

  bool destroyed_ = false;

  // Depth of the hooks the listener filter manager calls, which it defers a continue from.
  uint32_t accept_hook_depth_ = 0;

  // Worker dispatcher published at callback-init, cleared on destroy. Read via `dispatcher()`.
  std::atomic<Event::Dispatcher*> cached_dispatcher_{nullptr};

  // Shared with the schedulers of this filter. Created when the module creates the first scheduler,
  // initialized once the filter accepts the socket, and cleared when the filter is destroyed.
  DynamicModuleSchedulerTargetSharedPtr<DynamicModuleListenerFilter> scheduler_target_;

  uint32_t worker_index_ = 0;

  /**
   * This implementation of the AsyncClient::Callbacks is used to handle the response from the HTTP
   * callout from the parent listener filter.
   */
  class HttpCalloutCallback : public Http::AsyncClient::Callbacks {
  public:
    HttpCalloutCallback(std::shared_ptr<DynamicModuleListenerFilter> filter, uint64_t id)
        : filter_(std::move(filter)), callout_id_(id) {}
    ~HttpCalloutCallback() override = default;

    void onSuccess(const Http::AsyncClient::Request& request,
                   Http::ResponseMessagePtr&& response) override;
    void onFailure(const Http::AsyncClient::Request& request,
                   Http::AsyncClient::FailureReason reason) override;
    void onBeforeFinalizeUpstreamSpan(Envoy::Tracing::Span&,
                                      const Http::ResponseHeaderMap*) override {};
    // This is the request object that is used to send the HTTP callout. It is used to cancel the
    // callout if the filter is destroyed before the callout is completed.
    Http::AsyncClient::Request* request_ = nullptr;

  private:
    const std::weak_ptr<DynamicModuleListenerFilter> filter_;
    const uint64_t callout_id_{};
  };

  uint64_t getNextCalloutId() { return next_callout_id_++; }

  uint64_t next_callout_id_ = 1; // 0 is reserved as an invalid id.

  absl::flat_hash_map<uint64_t, std::unique_ptr<DynamicModuleListenerFilter::HttpCalloutCallback>>
      http_callouts_;
};

/**
 * Adapts a shared_ptr-owned DynamicModuleListenerFilter to the unique_ptr that the listener
 * filter manager requires. Shared ownership is needed because the async HTTP callout and
 * scheduler paths call shared_from_this. Every ListenerFilter method forwards to the filter.
 */
class SharedListenerFilterAdapter : public Network::ListenerFilter {
public:
  explicit SharedListenerFilterAdapter(DynamicModuleListenerFilterSharedPtr filter)
      : filter_(std::move(filter)) {}

  Network::FilterStatus onAccept(Network::ListenerFilterCallbacks& cb) override {
    return filter_->onAccept(cb);
  }
  Network::FilterStatus onData(Network::ListenerFilterBuffer& buffer) override {
    return filter_->onData(buffer);
  }
  void onClose() override { filter_->onClose(); }
  size_t maxReadBytes() const override { return filter_->maxReadBytes(); }

private:
  const DynamicModuleListenerFilterSharedPtr filter_;
};

/**
 * This class is used to schedule a listener filter event hook from a different thread
 * than the one it was assigned to. This is created via
 * envoy_dynamic_module_callback_listener_filter_scheduler_new and deleted via
 * envoy_dynamic_module_callback_listener_filter_scheduler_delete.
 */
using DynamicModuleListenerFilterScheduler = DynamicModuleScheduler<DynamicModuleListenerFilter>;

} // namespace ListenerFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
