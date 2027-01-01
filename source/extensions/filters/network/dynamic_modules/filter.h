#pragma once

#include <atomic>
#include <chrono>
#include <deque>
#include <string>

#include "envoy/access_log/access_log.h"
#include "envoy/event/schedulable_cb.h"
#include "envoy/event/timer.h"
#include "envoy/http/async_client.h"
#include "envoy/network/connection.h"
#include "envoy/network/filter.h"

#include "source/common/common/logger.h"
#include "source/common/network/drain_close_util.h"
#include "source/extensions/dynamic_modules/dynamic_modules.h"
#include "source/extensions/dynamic_modules/scheduler.h"
#include "source/extensions/filters/network/dynamic_modules/filter_config.h"

#include "absl/container/flat_hash_set.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace NetworkFilters {

class DynamicModuleNetworkFilter;
class DynamicModuleNetworkFilterTimer;
using DynamicModuleNetworkFilterSharedPtr = std::shared_ptr<DynamicModuleNetworkFilter>;
using DynamicModuleNetworkFilterWeakPtr = std::weak_ptr<DynamicModuleNetworkFilter>;

/**
 * A network filter that uses a dynamic module. Corresponds to a single TCP connection.
 */
class DynamicModuleNetworkFilter : public Network::Filter,
                                   public Network::ConnectionCallbacks,
                                   public AccessLog::Instance,
                                   public std::enable_shared_from_this<DynamicModuleNetworkFilter>,
                                   public Logger::Loggable<Logger::Id::dynamic_modules> {
public:
  DynamicModuleNetworkFilter(DynamicModuleNetworkFilterConfigSharedPtr config);
  ~DynamicModuleNetworkFilter() override;

  // ---------- Network::ReadFilter ----------
  Network::FilterStatus onData(Buffer::Instance& data, bool end_stream) override;
  Network::FilterStatus onNewConnection() override;
  void initializeReadFilterCallbacks(Network::ReadFilterCallbacks& callbacks) override;

  // ---------- Network::WriteFilter ----------
  Network::FilterStatus onWrite(Buffer::Instance& data, bool end_stream) override;
  void initializeWriteFilterCallbacks(Network::WriteFilterCallbacks& callbacks) override;

  // ---------- Network::ConnectionCallbacks ----------
  void onEvent(Network::ConnectionEvent event) override;
  void onAboveWriteBufferHighWatermark() override;
  void onBelowWriteBufferLowWatermark() override;
  // Records the first drain and schedules the module's drain started event, since the connection
  // can call this while it registers this filter or while the listener iterates its connections.
  void onDrain(Network::ConnectionDrainEvent drain_event) override;

  /**
   * Returns whether the connection should now be drain-closed at the end of an exchange, decided
   * as the HTTP connection manager decides it at the end of a response.
   * A gradual drain draws a random number on every call.
   */
  bool shouldDrainClose();

  /**
   * Returns how long the filter waits before it closes its idle connection proactively, picked at
   * random in the last third of the drain window less the grace period, as the HTTP connection
   * manager picks it. Zero if the connection was not notified of a drain or should not be closed
   * proactively.
   */
  std::chrono::milliseconds proactiveDrainDelay(std::chrono::milliseconds grace_period);

  /**
   * Starts calling the module's write buffer drained event after writes to the transport socket
   * that leave the connection's write buffer empty. The event is scheduled on the worker's
   * dispatcher rather than raised from the write, so it never runs inside another of this filter's
   * hooks.
   * @return false if the connection does not report its write buffer, or has closed.
   */
  bool enableWriteBufferDrainedEvents();

  /**
   * Calls the module's write buffer drained event, if it implements one.
   */
  void onWriteBufferDrained();

  // ---------- AccessLog::Instance ----------
  void log(const Formatter::Context& log_context,
           const StreamInfo::StreamInfo& stream_info) override;

  // Accessors for ABI callbacks.
  Network::ReadFilterCallbacks* readCallbacks() { return read_callbacks_; }
  Network::WriteFilterCallbacks* writeCallbacks() { return write_callbacks_; }
  Buffer::Instance* currentReadBuffer() {
    if (current_read_buffer_ != nullptr) {
      return current_read_buffer_;
    }
    // Outside on_read the connection read buffer stays valid for the connection lifetime, so use it
    // rather than the possibly transient buffer on_read received.
    return read_callbacks_ != nullptr ? read_callbacks_->readBuffer().ptr() : nullptr;
  }
  Buffer::Instance* currentWriteBuffer() { return current_write_buffer_; }

  // Test-only setters for buffer pointers.
  void setCurrentReadBufferForTest(Buffer::Instance* buffer) { current_read_buffer_ = buffer; }
  void setCurrentWriteBufferForTest(Buffer::Instance* buffer) { current_write_buffer_ = buffer; }

  // RAII guard placed at each event hook that can invoke a module filter-state getter. Nested hooks
  // share the outermost scope, so the returned views stay valid until the outermost hook returns
  // and are then cleared.
  class HookScope {
  public:
    explicit HookScope(DynamicModuleNetworkFilter& filter) : filter_(filter) {
      ++filter_.hook_depth_;
    }
    ~HookScope() {
      if (--filter_.hook_depth_ == 0) {
        filter_.filter_state_scratch_.clear();
      }
    }

  private:
    DynamicModuleNetworkFilter& filter_;
  };

  // Test-only accessor for the number of buffered filter-state getter results.
  size_t filterStateScratchSizeForTest() const { return filter_state_scratch_.size(); }

  // Scratch buffer for serialized typed filter-state getter results. A deque keeps stable element
  // addresses, so consecutive getter calls in the same hook stay valid until the hook returns.
  std::deque<std::string> filter_state_scratch_;

  // Depth of nested event hooks. The scratch is cleared when the outermost hook returns.
  uint32_t hook_depth_ = 0;

  /**
   * Creates a disarmed timer on the connection's worker dispatcher. The timer is owned by the
   * module, which deletes it through envoy_dynamic_module_callback_network_filter_timer_delete.
   * @return nullptr if the filter is destroyed or its read filter callbacks are not set yet.
   */
  DynamicModuleNetworkFilterTimer* createTimer();

  /**
   * Forgets a timer that the module deleted. Must be called on the worker thread.
   */
  void removeTimer(DynamicModuleNetworkFilterTimer* timer) { timers_.erase(timer); }

  /**
   * Runs from a timer that fired. Calls the module's timer fired event.
   */
  void onTimerFired(DynamicModuleNetworkFilterTimer& timer);

  // Test-only setter for callbacks.
  void setCallbacksForTest(Network::ReadFilterCallbacks* read_callbacks) {
    read_callbacks_ = read_callbacks;
  }

  /**
   * Continue reading after returning StopIteration.
   */
  void continueReading();

  /**
   * Close the connection.
   */
  void close(Network::ConnectionCloseType close_type);

  /**
   * Write data to the connection.
   */
  void write(Buffer::Instance& data, bool end_stream);

  /**
   * Check if the filter has been destroyed.
   */
  bool isDestroyed() const { return destroyed_; }

  /**
   * Check if the filter has passed the new connection to the module.
   */
  bool newConnectionPassedToModule() const { return new_connection_passed_to_module_; }

  /**
   * Flush the configured access logs with the given type. A periodic flush also snapshots the
   * bytes meters of the connection, as the TCP proxy does.
   */
  void flushAccessLog(AccessLog::AccessLogType access_log_type);

  /**
   * Get the filter configuration.
   */
  const DynamicModuleNetworkFilterConfig& getFilterConfig() const { return *config_; }

  /**
   * Get the connection.
   */
  Network::Connection& connection() { return read_callbacks_->connection(); }

  /**
   * Sends an HTTP callout to the specified cluster with the given message.
   */
  envoy_dynamic_module_type_http_callout_init_result
  sendHttpCallout(uint64_t* callout_id_out, absl::string_view cluster_name,
                  Http::RequestMessagePtr&& message, uint64_t timeout_milliseconds);

  /**
   * Store an integer socket option for the current connection and Surface it back to modules.
   */
  void storeSocketOptionInt(int64_t level, int64_t name,
                            envoy_dynamic_module_type_socket_option_state state, int64_t value);

  /**
   * Store a bytes socket option for the current connection and Surface it back to modules.
   */
  void storeSocketOptionBytes(int64_t level, int64_t name,
                              envoy_dynamic_module_type_socket_option_state state,
                              absl::string_view value);

  /**
   * Retrieve an integer socket option by level/name/state.
   */
  bool tryGetSocketOptionInt(int64_t level, int64_t name,
                             envoy_dynamic_module_type_socket_option_state state,
                             int64_t& value_out) const;

  /**
   * Retrieve a bytes socket option by level/name/state.
   */
  bool tryGetSocketOptionBytes(int64_t level, int64_t name,
                               envoy_dynamic_module_type_socket_option_state state,
                               absl::string_view& value_out) const;

  /**
   * Number of socket options stored for this connection.
   */
  size_t socketOptionCount() const { return socket_options_.size(); }

  /**
   * Fill provided buffer with stored socket options up to options_size.
   */
  void copySocketOptions(envoy_dynamic_module_type_socket_option* options_out, size_t options_size,
                         size_t& options_written) const;

  /**
   * This is called when an event is scheduled via DynamicModuleNetworkFilterScheduler.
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
  const DynamicModuleSchedulerTargetSharedPtr<DynamicModuleNetworkFilter>& ensureSchedulerTarget();

  // Test-only accessor for the scheduler target, which is null until a scheduler is created.
  const DynamicModuleSchedulerTargetSharedPtr<DynamicModuleNetworkFilter>&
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
   * Gives a new connection a stream ID if it has none, arms the flush timer and flushes the start
   * record, as configured.
   */
  void startAccessLogs();

  /**
   * Flushes a periodic access log and rearms the flush timer.
   */
  void onAccessLogFlushInterval();

  /**
   * Helper to get the `this` pointer as a void pointer.
   */
  void* thisAsVoidPtr() { return static_cast<void*>(this); }

  /**
   * Called when filter is destroyed. Forwards the call to the module via on_network_filter_destroy_
   * and resets in_module_filter_ to null. Subsequent calls are a no-op.
   */
  void destroy();

  /**
   * Called from a bytes-sent callback. Schedules the write buffer drained delivery if the write
   * left the connection's write buffer empty.
   */
  void scheduleWriteBufferDrained();

  /**
   * Runs from the dispatcher. Calls the module's write buffer drained event only if the connection
   * is still open, hasn't ended in both directions and still has nothing left to write.
   */
  void deliverWriteBufferDrained();

  /**
   * Posts the module's drain started event to the worker's dispatcher. The posted call holds the
   * filter weakly and calls the module only if the connection is still open.
   */
  void postDrainStarted();

  const DynamicModuleNetworkFilterConfigSharedPtr config_;
  envoy_dynamic_module_type_network_filter_module_ptr in_module_filter_ = nullptr;

  // Worker-thread only; foreign threads must use `dispatcher()`.
  Network::ReadFilterCallbacks* read_callbacks_ = nullptr;
  Network::WriteFilterCallbacks* write_callbacks_ = nullptr;

  // The buffer passed to the active on_read callback, or null outside on_read. Deferred read access
  // resolves the connection read buffer via currentReadBuffer() instead.
  Buffer::Instance* current_read_buffer_ = nullptr;
  // The write buffer for the active on_write callback only. The connection reuses or moves it after
  // on_write, so it is restored when the call returns rather than cached.
  Buffer::Instance* current_write_buffer_ = nullptr;

  bool destroyed_ = false;
  bool write_buffer_drained_events_enabled_ = false;
  // The end of stream this filter has seen in each direction. A connection whose two directions
  // have both ended can still be Open until it closes, so no write buffer drained event is
  // delivered once both are set. A read filter ahead of this one that stops iteration on the last
  // read hides that read's end of stream.
  bool read_end_stream_seen_ = false;
  bool write_end_stream_seen_ = false;

  // The reports and access log flushes of the module have no effect until the filter passes the new
  // connection to it. A TCP proxy later in the chain replaces the upstream info and sets its
  // downstream bytes meter when its callbacks are set, and the stream info asserts that no other
  // downstream bytes meter exists.
  bool new_connection_passed_to_module_ = false;

  // The first drain the connection was notified of. Later ones are ignored, as the connection
  // itself ignores them, so the drain keeps its first start time and strategy. It stays empty
  // while the runtime feature is off.
  std::optional<Network::ConnectionDrainEvent> drain_event_;
  // The drain type of the listener that accepted the connection, read when the read filter
  // callbacks are set. It decides whether a failing health check drain-closes the connection.
  envoy::config::listener::v3::Listener::DrainType drain_type_{
      envoy::config::listener::v3::Listener::DEFAULT};
  // Latched when the filter is created, as the HTTP connection manager latches it. See
  // shouldDrainClose().
  const bool use_connection_event_drain_;

  Event::TimerPtr access_log_flush_timer_;

  // The live timers that the module created. They are disarmed and detached when the filter is
  // destroyed, since the module may delete them after the filter is gone. Worker-thread only.
  absl::flat_hash_set<DynamicModuleNetworkFilterTimer*> timers_;

  // Delivers the write buffer drained event. Created when the module enables the event and reset
  // when the connection closes. Scheduling it again before it runs has no further effect, so the
  // writes before one delivery share it.
  Event::SchedulableCallbackPtr write_buffer_drained_callback_;

  // Worker dispatcher published at callback-init, cleared on destroy. Read via `dispatcher()`.
  std::atomic<Event::Dispatcher*> cached_dispatcher_{nullptr};

  // Shared with the schedulers of this filter. Created when the module creates the first scheduler,
  // initialized once the read filter callbacks are set, and cleared when the filter is destroyed.
  DynamicModuleSchedulerTargetSharedPtr<DynamicModuleNetworkFilter> scheduler_target_;

  uint32_t worker_index_ = 0;

  /**
   * This implementation of the AsyncClient::Callbacks is used to handle the response from the HTTP
   * callout from the parent network filter.
   */
  class HttpCalloutCallback : public Http::AsyncClient::Callbacks {
  public:
    HttpCalloutCallback(std::shared_ptr<DynamicModuleNetworkFilter> filter, uint64_t id)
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
    const std::weak_ptr<DynamicModuleNetworkFilter> filter_;
    const uint64_t callout_id_{};
  };

  uint64_t getNextCalloutId() { return next_callout_id_++; }

  uint64_t next_callout_id_ = 1; // 0 is reserved as an invalid id.

  absl::flat_hash_map<uint64_t, std::unique_ptr<DynamicModuleNetworkFilter::HttpCalloutCallback>>
      http_callouts_;

  struct StoredSocketOption {
    int64_t level;
    int64_t name;
    envoy_dynamic_module_type_socket_option_state state;
    bool is_int;
    int64_t int_value;
    std::string byte_value;
  };

  // A deque keeps element addresses stable as options are appended, so a byte value view handed to
  // a module stays valid until the filter is destroyed as the ABI promises.
  std::deque<StoredSocketOption> socket_options_;
};

/**
 * Wraps an Envoy timer created by a module through
 * envoy_dynamic_module_callback_network_filter_timer_new and deleted through
 * envoy_dynamic_module_callback_network_filter_timer_delete.
 *
 * The timer, its fired callback and its deletion are all confined to the connection's worker
 * thread, so no synchronization is needed. The filter detaches the timer when the filter is
 * destroyed, so a timer that the module deletes later never touches the filter.
 */
class DynamicModuleNetworkFilterTimer {
public:
  explicit DynamicModuleNetworkFilterTimer(DynamicModuleNetworkFilter* filter) : filter_(filter) {}
  ~DynamicModuleNetworkFilterTimer() {
    if (filter_ != nullptr) {
      filter_->removeTimer(this);
    }
  }

  // Separated from construction so the timer callback can capture a stable pointer to this object.
  void setTimer(Event::TimerPtr timer) { timer_ = std::move(timer); }
  Event::Timer& timer() { return *timer_; }
  DynamicModuleNetworkFilter* filter() const { return filter_; }

  // Disarms the timer and stops it from reaching the filter. Called when the filter is destroyed.
  void detach() {
    filter_ = nullptr;
    timer_->disableTimer();
  }
  bool detached() const { return filter_ == nullptr; }

  // Marks the timer as running the module's fired hook, so a delete the hook requests is deferred.
  void beginFiring() { firing_ = true; }
  // Ends the fired hook. Returns true if the module deleted the timer meanwhile, in which case the
  // caller must free it.
  bool endFiring() {
    firing_ = false;
    return delete_pending_;
  }
  // Called when the module deletes the timer. Returns true if the caller must free it now, or false
  // if the deletion is deferred until the fired hook returns, since the module may keep using the
  // timer reference it was given there.
  bool requestDelete() {
    if (firing_) {
      delete_pending_ = true;
      return false;
    }
    return true;
  }

private:
  DynamicModuleNetworkFilter* filter_;
  Event::TimerPtr timer_;
  bool firing_ = false;
  bool delete_pending_ = false;
};

/**
 * This class is used to schedule a network filter event hook from a different thread
 * than the one it was assigned to. This is created via
 * envoy_dynamic_module_callback_network_filter_scheduler_new and deleted via
 * envoy_dynamic_module_callback_network_filter_scheduler_delete.
 */
using DynamicModuleNetworkFilterScheduler = DynamicModuleScheduler<DynamicModuleNetworkFilter>;

} // namespace NetworkFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
