#pragma once

#include <atomic>
#include <chrono>
#include <optional>

#include "envoy/access_log/access_log.h"
#include "envoy/common/random_generator.h"
#include "envoy/event/dispatcher.h"
#include "envoy/network/drain_decision.h"
#include "envoy/server/factory_context.h"
#include "envoy/server/overload/load_shed_point.h"
#include "envoy/stats/scope.h"
#include "envoy/upstream/cluster_manager.h"

#include "source/common/common/statusor.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/dynamic_modules.h"
#include "source/extensions/dynamic_modules/metric_registry.h"
#include "source/extensions/dynamic_modules/scheduler.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace NetworkFilters {

using OnNetworkConfigDestroyType = decltype(&envoy_dynamic_module_on_network_filter_config_destroy);
using OnNetworkFilterNewType = decltype(&envoy_dynamic_module_on_network_filter_new);
using OnNetworkFilterNewConnectionType =
    decltype(&envoy_dynamic_module_on_network_filter_new_connection);
using OnNetworkFilterReadType = decltype(&envoy_dynamic_module_on_network_filter_read);
using OnNetworkFilterWriteType = decltype(&envoy_dynamic_module_on_network_filter_write);
using OnNetworkFilterEventType = decltype(&envoy_dynamic_module_on_network_filter_event);
using OnNetworkFilterDestroyType = decltype(&envoy_dynamic_module_on_network_filter_destroy);
using OnNetworkFilterHttpCalloutDoneType =
    decltype(&envoy_dynamic_module_on_network_filter_http_callout_done);
using OnNetworkFilterScheduledType = decltype(&envoy_dynamic_module_on_network_filter_scheduled);
using OnNetworkFilterConfigScheduledType =
    decltype(&envoy_dynamic_module_on_network_filter_config_scheduled);
using OnNetworkFilterConfigTimerFiredType =
    decltype(&envoy_dynamic_module_on_network_filter_config_timer_fired);
using OnNetworkFilterAboveWriteBufferHighWatermarkType =
    decltype(&envoy_dynamic_module_on_network_filter_above_write_buffer_high_watermark);
using OnNetworkFilterBelowWriteBufferLowWatermarkType =
    decltype(&envoy_dynamic_module_on_network_filter_below_write_buffer_low_watermark);
using OnNetworkFilterWriteBufferDrainedType =
    decltype(&envoy_dynamic_module_on_network_filter_write_buffer_drained);
using OnNetworkFilterTimerFiredType = decltype(&envoy_dynamic_module_on_network_filter_timer_fired);
using OnNetworkFilterDrainStartedType =
    decltype(&envoy_dynamic_module_on_network_filter_drain_started);

// The default custom stat namespace which prepends all user-defined metrics.
// Note that the prefix is removed from the final output of ``/stats`` endpoints.
// This can be overridden via the ``metrics_namespace`` field in ``DynamicModuleConfig``.
constexpr absl::string_view DefaultMetricsNamespace = "dynamicmodulescustom";

class DynamicModuleNetworkFilterConfig;
using DynamicModuleNetworkFilterConfigSharedPtr = std::shared_ptr<DynamicModuleNetworkFilterConfig>;

/**
 * A config to create network filters based on a dynamic module. This will be owned by multiple
 * filter instances. This resolves and holds the symbols used for the network filters.
 * Each filter instance and the factory callback holds a shared pointer to this config.
 *
 * Note: Symbol resolution and in-module config creation are done in the factory function
 * newDynamicModuleNetworkFilterConfig() to provide graceful error handling. The constructor
 * only initializes basic members.
 */
class DynamicModuleNetworkFilterConfig
    : public std::enable_shared_from_this<DynamicModuleNetworkFilterConfig> {
public:
  /**
   * Constructor for the config. Symbol resolution is done in newDynamicModuleNetworkFilterConfig().
   * @param filter_name the name of the filter.
   * @param filter_config the configuration for the module.
   * @param metrics_namespace the namespace prefix for metrics.
   * @param dynamic_module the dynamic module to use.
   * @param cluster_manager the cluster manager for async HTTP callouts.
   * @param stats_scope the stats scope for metrics.
   * @param main_thread_dispatcher the main thread dispatcher for scheduling events.
   * @param load_shed_point_provider the provider of the load shed points the module can check, if
   * any.
   */
  DynamicModuleNetworkFilterConfig(const absl::string_view filter_name,
                                   const absl::string_view filter_config,
                                   const absl::string_view metrics_namespace,
                                   DynamicModulePtr dynamic_module,
                                   Envoy::Upstream::ClusterManager& cluster_manager,
                                   Stats::Scope& stats_scope,
                                   Event::Dispatcher& main_thread_dispatcher,
                                   OptRef<Server::LoadShedPointProvider> load_shed_point_provider);

  ~DynamicModuleNetworkFilterConfig();

  /**
   * This is called when an event is scheduled via DynamicModuleNetworkFilterConfigScheduler.
   */
  void onScheduled(uint64_t event_id);

  // The corresponding in-module configuration.
  envoy_dynamic_module_type_network_filter_config_module_ptr in_module_config_ = nullptr;

  // The function pointers for the module related to the network filter. All of them are resolved
  // during newDynamicModuleNetworkFilterConfig() and made sure they are not nullptr after that.

  OnNetworkConfigDestroyType on_network_filter_config_destroy_ = nullptr;
  OnNetworkFilterNewType on_network_filter_new_ = nullptr;
  OnNetworkFilterNewConnectionType on_network_filter_new_connection_ = nullptr;
  OnNetworkFilterReadType on_network_filter_read_ = nullptr;
  OnNetworkFilterWriteType on_network_filter_write_ = nullptr;
  OnNetworkFilterEventType on_network_filter_event_ = nullptr;
  OnNetworkFilterDestroyType on_network_filter_destroy_ = nullptr;
  OnNetworkFilterHttpCalloutDoneType on_network_filter_http_callout_done_ = nullptr;
  // Optional: modules that don't need scheduling don't need to implement this.
  OnNetworkFilterScheduledType on_network_filter_scheduled_ = nullptr;
  OnNetworkFilterConfigScheduledType on_network_filter_config_scheduled_ = nullptr;
  // Optional: only modules that create config timers need it.
  OnNetworkFilterConfigTimerFiredType on_network_filter_config_timer_fired_ = nullptr;
  // Optional: modules that don't need watermark notifications don't need to implement these.
  OnNetworkFilterAboveWriteBufferHighWatermarkType
      on_network_filter_above_write_buffer_high_watermark_ = nullptr;
  OnNetworkFilterBelowWriteBufferLowWatermarkType
      on_network_filter_below_write_buffer_low_watermark_ = nullptr;
  // Optional: only modules that enable write buffer drained events need it.
  OnNetworkFilterWriteBufferDrainedType on_network_filter_write_buffer_drained_ = nullptr;
  // Optional: only modules that create timers need it.
  OnNetworkFilterTimerFiredType on_network_filter_timer_fired_ = nullptr;
  // Optional, since only modules that act on a connection drain need it.
  OnNetworkFilterDrainStartedType on_network_filter_drain_started_ = nullptr;

  Envoy::Upstream::ClusterManager& cluster_manager_;

  // The main thread dispatcher for scheduling config-level events.
  Event::Dispatcher& main_thread_dispatcher_;

  // Shared with the schedulers of this config. Initialized once the config is held by a shared
  // pointer, before the module can create a scheduler, and cleared at the start of the destructor.
  const DynamicModuleSchedulerTargetSharedPtr<DynamicModuleNetworkFilterConfig> scheduler_target_{
      std::make_shared<DynamicModuleSchedulerTarget<DynamicModuleNetworkFilterConfig>>()};

  // The provider of the load shed points that the module can check. It is empty when the factory
  // context of the filter bypasses the overload manager.
  const OptRef<Server::LoadShedPointProvider> load_shed_point_provider_;

  // The access logs that the filters flush against the connection's stream info. The factory sets
  // them before the configuration is shared with the workers.
  AccessLog::InstanceSharedPtrVector access_logs_;
  // When set, the filters also flush a ``TcpPeriodic`` access log at this interval.
  std::optional<std::chrono::milliseconds> access_log_flush_interval_;
  // Whether the filters flush a ``TcpConnectionStart`` access log on a new connection.
  bool flush_access_log_on_start_ = false;
  // Generates the stream ID that the filters give a connection. The factory always sets it.
  OptRef<Random::RandomGenerator> random_generator_;
  // What the filters decide a drain close from, as the HTTP connection manager does. The factory
  // always sets them. The drain decision belongs to the filter chain, which is freed only after the
  // deferred deletion of its connections and so outlives every filter that reads it.
  OptRef<Server::Configuration::ServerFactoryContext> server_context_;
  OptRef<const Network::DrainDecision> drain_decision_;
  Network::DrainDirection drain_close_scope_ = Network::DrainDirection::All;

  // ----------------------------- Metrics Support -----------------------------
  // The shared registry holding all module-defined metrics.
  Extensions::DynamicModules::MetricRegistry& metrics() { return metrics_; }
  const Extensions::DynamicModules::MetricRegistry& metrics() const { return metrics_; }

  // Owns the scope the registry references. Must precede metrics_ so it initializes first.
  const Stats::ScopeSharedPtr stats_scope_;
  // Shared metrics registry composed from stats_scope_.
  Extensions::DynamicModules::MetricRegistry metrics_;
  // We only allow the module to create stats during the in-module config_new, and not later from
  // worker threads, so that we don't have to wrap the metrics registry pool in a lock.
  bool stat_creation_frozen_ = false;

private:
  // Allow the factory function to access private members for initialization.
  friend absl::StatusOr<std::shared_ptr<DynamicModuleNetworkFilterConfig>>
  newDynamicModuleNetworkFilterConfig(
      const absl::string_view filter_name, const absl::string_view filter_config,
      const absl::string_view metrics_namespace, DynamicModulePtr dynamic_module,
      Envoy::Upstream::ClusterManager& cluster_manager, Stats::Scope& stats_scope,
      Event::Dispatcher& main_thread_dispatcher,
      OptRef<Server::LoadShedPointProvider> load_shed_point_provider);

  // The name of the filter passed in the constructor.
  const std::string filter_name_;

  // The configuration for the module.
  const std::string filter_config_;

  // The handle for the module.
  Extensions::DynamicModules::DynamicModulePtr dynamic_module_;
};

/**
 * This class is used to schedule a network filter config event hook from a different thread
 * than the one it was assigned to. This is created via
 * envoy_dynamic_module_callback_network_filter_config_scheduler_new and deleted via
 * envoy_dynamic_module_callback_network_filter_config_scheduler_delete.
 */
using DynamicModuleNetworkFilterConfigScheduler =
    DynamicModuleScheduler<DynamicModuleNetworkFilterConfig>;

/**
 * Wraps an Envoy timer created by a module through
 * envoy_dynamic_module_callback_network_filter_config_timer_new and deleted through
 * envoy_dynamic_module_callback_network_filter_config_timer_delete.
 *
 * The timer runs on the main thread. It only holds a weak reference to the config, so it never
 * extends the config's lifetime, and its fired callback does nothing once the config is gone.
 */
class DynamicModuleNetworkFilterConfigTimer {
public:
  DynamicModuleNetworkFilterConfigTimer(std::weak_ptr<DynamicModuleNetworkFilterConfig> config,
                                        Event::Dispatcher& main_thread_dispatcher)
      : config_(std::move(config)), main_thread_dispatcher_(main_thread_dispatcher) {}

  // Separated from construction so the timer callback can capture a stable pointer to this object.
  void setTimer(Event::TimerPtr timer) { timer_ = std::move(timer); }

  // The underlying Envoy timer. Empty when the timer was requested off the main thread.
  OptRef<Event::Timer> timer() { return makeOptRefFromPtr(timer_.get()); }

  bool configExpired() const { return config_.expired(); }
  Event::Dispatcher& mainThreadDispatcher() { return main_thread_dispatcher_; }

  // Set by a worker thread that deletes the timer, before it hands the deletion to the main thread.
  // From then on the timer neither fires nor arms, though it is destroyed only later.
  void markDeletedOffMainThread() { deleted_off_main_thread_.store(true); }
  // True once the timer stops firing and arming: its config is gone or a worker deleted it.
  bool inactive() const { return configExpired() || deleted_off_main_thread_.load(); }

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
  // timer reference it was given there. Main thread only.
  bool requestDelete() {
    if (firing_) {
      delete_pending_ = true;
      return false;
    }
    return true;
  }

private:
  std::weak_ptr<DynamicModuleNetworkFilterConfig> config_;
  Event::Dispatcher& main_thread_dispatcher_;
  Event::TimerPtr timer_;
  bool firing_ = false;
  bool delete_pending_ = false;
  std::atomic<bool> deleted_off_main_thread_{false};
};

/**
 * Creates a new DynamicModuleNetworkFilterConfig for given configuration.
 * @param filter_name the name of the filter.
 * @param filter_config the configuration for the module.
 * @param metrics_namespace the namespace prefix for metrics emitted by this module.
 * @param dynamic_module the dynamic module to use.
 * @param cluster_manager the cluster manager for async HTTP callouts.
 * @param stats_scope the stats scope for metrics.
 * @param main_thread_dispatcher the main thread dispatcher for scheduling events.
 * @param load_shed_point_provider the provider of the load shed points the module can check, if
 * any.
 * @return a shared pointer to the new config object or an error if the module could not be loaded.
 */
absl::StatusOr<DynamicModuleNetworkFilterConfigSharedPtr> newDynamicModuleNetworkFilterConfig(
    const absl::string_view filter_name, const absl::string_view filter_config,
    const absl::string_view metrics_namespace,
    Extensions::DynamicModules::DynamicModulePtr dynamic_module,
    Envoy::Upstream::ClusterManager& cluster_manager, Stats::Scope& stats_scope,
    Event::Dispatcher& main_thread_dispatcher,
    OptRef<Server::LoadShedPointProvider> load_shed_point_provider = {});

} // namespace NetworkFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
