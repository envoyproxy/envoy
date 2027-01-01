#pragma once

#include <atomic>
#include <cstdint>
#include <limits>
#include <string>
#include <tuple>

#include "envoy/event/dispatcher_thread_deletable.h"
#include "envoy/init/manager.h"
#include "envoy/secret/secret_provider.h"
#include "envoy/server/factory_context.h"
#include "envoy/server/overload/load_shed_point.h"
#include "envoy/thread_local/thread_local.h"
#include "envoy/upstream/cluster_manager.h"

#include "source/common/secret/secret_provider_impl.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/dynamic_modules.h"
#include "source/extensions/dynamic_modules/metric_registry.h"
#include "source/extensions/dynamic_modules/scheduler.h"

#include "absl/container/flat_hash_map.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace HttpFilters {

// The default custom stat namespace which prepends all user-defined metrics.
// Note that the prefix is removed from the final output of ``/stats`` endpoints.
// This can be overridden via the ``metrics_namespace`` field in ``DynamicModuleConfig``.
constexpr absl::string_view DefaultMetricsNamespace = "dynamicmodulescustom";

using OnHttpConfigDestroyType = decltype(&envoy_dynamic_module_on_http_filter_config_destroy);
using OnHttpFilterNewType = decltype(&envoy_dynamic_module_on_http_filter_new);

using OnHttpPerRouteConfigDestroyType =
    decltype(&envoy_dynamic_module_on_http_filter_per_route_config_destroy);
using OnHttpFilterRequestHeadersType =
    decltype(&envoy_dynamic_module_on_http_filter_request_headers);
using OnHttpFilterRequestBodyType = decltype(&envoy_dynamic_module_on_http_filter_request_body);
using OnHttpFilterRequestTrailersType =
    decltype(&envoy_dynamic_module_on_http_filter_request_trailers);
using OnHttpFilterResponseHeadersType =
    decltype(&envoy_dynamic_module_on_http_filter_response_headers);
using OnHttpFilterResponseBodyType = decltype(&envoy_dynamic_module_on_http_filter_response_body);
using OnHttpFilterResponseTrailersType =
    decltype(&envoy_dynamic_module_on_http_filter_response_trailers);
using OnHttpFilterStreamCompleteType =
    decltype(&envoy_dynamic_module_on_http_filter_stream_complete);
using OnHttpFilterDestroyType = decltype(&envoy_dynamic_module_on_http_filter_destroy);
using OnHttpFilterHttpCalloutDoneType =
    decltype(&envoy_dynamic_module_on_http_filter_http_callout_done);
using OnHttpFilterHttpStreamHeadersType =
    decltype(&envoy_dynamic_module_on_http_filter_http_stream_headers);
using OnHttpFilterHttpStreamDataType =
    decltype(&envoy_dynamic_module_on_http_filter_http_stream_data);
using OnHttpFilterHttpStreamTrailersType =
    decltype(&envoy_dynamic_module_on_http_filter_http_stream_trailers);
using OnHttpFilterHttpStreamCompleteType =
    decltype(&envoy_dynamic_module_on_http_filter_http_stream_complete);
using OnHttpFilterHttpStreamResetType =
    decltype(&envoy_dynamic_module_on_http_filter_http_stream_reset);
using OnHttpFilterScheduled = decltype(&envoy_dynamic_module_on_http_filter_scheduled);
using OnHttpFilterDownstreamAboveWriteBufferHighWatermark =
    decltype(&envoy_dynamic_module_on_http_filter_downstream_above_write_buffer_high_watermark);
using OnHttpFilterDownstreamBelowWriteBufferLowWatermark =
    decltype(&envoy_dynamic_module_on_http_filter_downstream_below_write_buffer_low_watermark);
using OnHttpFilterUpstreamAboveWriteBufferHighWatermark =
    decltype(&envoy_dynamic_module_on_http_filter_upstream_above_write_buffer_high_watermark);
using OnHttpFilterUpstreamBelowWriteBufferLowWatermark =
    decltype(&envoy_dynamic_module_on_http_filter_upstream_below_write_buffer_low_watermark);
using OnHttpFilterLocalReplyType = decltype(&envoy_dynamic_module_on_http_filter_local_reply);
using OnHttpFilterConfigScheduled = decltype(&envoy_dynamic_module_on_http_filter_config_scheduled);
using OnHttpFilterConfigHttpCalloutDoneType =
    decltype(&envoy_dynamic_module_on_http_filter_config_http_callout_done);
using OnHttpFilterConfigHttpStreamHeadersType =
    decltype(&envoy_dynamic_module_on_http_filter_config_http_stream_headers);
using OnHttpFilterConfigHttpStreamDataType =
    decltype(&envoy_dynamic_module_on_http_filter_config_http_stream_data);
using OnHttpFilterConfigHttpStreamTrailersType =
    decltype(&envoy_dynamic_module_on_http_filter_config_http_stream_trailers);
using OnHttpFilterConfigHttpStreamCompleteType =
    decltype(&envoy_dynamic_module_on_http_filter_config_http_stream_complete);
using OnHttpFilterConfigHttpStreamResetType =
    decltype(&envoy_dynamic_module_on_http_filter_config_http_stream_reset);

/**
 * The children of labeled metrics that one thread has resolved for one filter config, keyed by the
 * metric ID and the label values. A hit returns the child without interning the label values or
 * building the tagged stat name that the stats store needs before its own lookup.
 *
 * Each entry points into the stats scope of the config. That scope is not evictable, so a child
 * lives as long as the scope, and only a filter that holds the config reads an entry. The entries
 * are never dereferenced after the config is destroyed, even when this object outlives it.
 */
class ThreadLocalMetricVecCache final : public ThreadLocal::ThreadLocalObject {
public:
  // A label with unbounded values would otherwise grow the cache on every thread without limit.
  // The cap spans every labeled metric of the config, and an entry stays for the config's life.
  // Once the cache holds this many entries, a label value tuple it does not hold is resolved
  // through the stats store on every call, after a failed lookup. Filling the cache logs one line
  // at debug level, which appears only when debug logging is on at the fill.
  static constexpr size_t MaxEntries = 1024;

  // Bounds the bytes an entry and a caller's key buffer hold, since a label value can be as long as
  // anything a module copies into it, such as a request header. A tuple with a longer key is
  // resolved through the stats store on every call, after a key build that stops at the first
  // label value that does not fit.
  static constexpr size_t MaxKeyLength = 256;

  // The longest label value a key can hold, after the four-byte ID and the value's length byte.
  static constexpr size_t MaxLabelValueLength = MaxKeyLength - sizeof(uint32_t) - 1;
  static_assert(MaxLabelValueLength <= std::numeric_limits<uint8_t>::max(),
                "a cached label value's length must fit in one byte");

  /**
   * Encodes a metric ID and its label values as a lookup key in ``buffer``, so building the key
   * allocates nothing. The key is the ID in four bytes, then each label value after a one-byte
   * length, so two different tuples never share a key. With the short encoding, the stored key of a
   * short tuple fits the string's inline buffer, and a key hashes fewer bytes.
   * @return the key, which points into ``buffer``, or an empty view when the key would be longer
   * than ``MaxKeyLength`` or the ID does not fit in four bytes, in which case the tuple is not
   * cached.
   */
  static absl::string_view makeKey(size_t id,
                                   const envoy_dynamic_module_type_module_buffer* label_values,
                                   size_t label_values_length, char (&buffer)[MaxKeyLength]);

  /**
   * @return the cached child for a key from ``makeKey``, or nullptr.
   */
  template <class MetricType> MetricType* find(absl::string_view key) const {
    const auto& children = std::get<Children<MetricType>>(children_);
    const auto it = children.find(key);
    return it == children.end() ? nullptr : it->second;
  }

  /**
   * Caches a child under a key from ``makeKey``, unless the cache is full.
   * @return true when this insert filled the cache, which happens at most once per cache.
   */
  template <class MetricType> bool insert(absl::string_view key, MetricType& metric) {
    if (size_ < MaxEntries &&
        std::get<Children<MetricType>>(children_).emplace(std::string(key), &metric).second) {
      size_++;
      return size_ == MaxEntries;
    }
    return false;
  }

  /**
   * @return the number of cached children of every metric type.
   */
  size_t sizeForTest() const { return size_; }

private:
  template <class MetricType> using Children = absl::flat_hash_map<std::string, MetricType*>;

  // One map per metric type, so a hit returns the child as its own type without a downcast.
  std::tuple<Children<Stats::Counter>, Children<Stats::Gauge>, Children<Stats::Histogram>>
      children_;
  size_t size_ = 0;
};

/**
 * A config to create http filters based on a dynamic module. This will be owned by multiple
 * filter instances. This resolves and holds the symbols used for the HTTP filters.
 * Each filter instance and the factory callback holds a shared pointer to this config.
 */
class DynamicModuleHttpFilterConfig
    : public std::enable_shared_from_this<DynamicModuleHttpFilterConfig>,
      public Event::DispatcherThreadDeletable,
      public Logger::Loggable<Logger::Id::dynamic_modules> {
public:
  /**
   * Constructor for the config.
   * @param filter_name the name of the filter.
   * @param filter_config the configuration for the module.
   * @param metrics_namespace the namespace prefix for metrics.
   * @param dynamic_module the dynamic module to use.
   * @param stats_scope the stats scope for metric creation.
   * @param context the server factory context.
   * @param init_manager the init manager to register dynamic secret subscriptions with, if any.
   * This is only valid for the duration of ``envoy_dynamic_module_on_http_filter_config_new`` and
   * is cleared afterwards.
   * @param load_shed_point_provider the provider of the load shed points the module can check, if
   * any.
   */
  DynamicModuleHttpFilterConfig(
      const absl::string_view filter_name, const absl::string_view filter_config,
      const absl::string_view metrics_namespace, DynamicModulePtr dynamic_module,
      Stats::Scope& stats_scope, Server::Configuration::ServerFactoryContext& context,
      OptRef<Init::Manager> init_manager = std::nullopt,
      OptRef<Server::LoadShedPointProvider> load_shed_point_provider = std::nullopt);

  ~DynamicModuleHttpFilterConfig() override;

  // The corresponding in-module configuration.
  envoy_dynamic_module_type_http_filter_config_module_ptr in_module_config_ = nullptr;

  // The function pointers for the module related to the HTTP filter. The required ones are resolved
  // during the construction of the config and made sure they are not nullptr after that, except
  // for the hooks the configuration disables. Those are nullptr, and the filter answers them
  // without calling the module. See envoy_dynamic_module_callback_http_filter_config_disable_hooks.

  OnHttpConfigDestroyType on_http_filter_config_destroy_ = nullptr;
  OnHttpFilterNewType on_http_filter_new_ = nullptr;
  OnHttpFilterRequestHeadersType on_http_filter_request_headers_ = nullptr;
  OnHttpFilterRequestBodyType on_http_filter_request_body_ = nullptr;
  OnHttpFilterRequestTrailersType on_http_filter_request_trailers_ = nullptr;
  OnHttpFilterResponseHeadersType on_http_filter_response_headers_ = nullptr;
  OnHttpFilterResponseBodyType on_http_filter_response_body_ = nullptr;
  OnHttpFilterResponseTrailersType on_http_filter_response_trailers_ = nullptr;
  OnHttpFilterStreamCompleteType on_http_filter_stream_complete_ = nullptr;
  OnHttpFilterDestroyType on_http_filter_destroy_ = nullptr;
  OnHttpFilterHttpCalloutDoneType on_http_filter_http_callout_done_ = nullptr;
  OnHttpFilterHttpStreamHeadersType on_http_filter_http_stream_headers_ = nullptr;
  OnHttpFilterHttpStreamDataType on_http_filter_http_stream_data_ = nullptr;
  OnHttpFilterHttpStreamTrailersType on_http_filter_http_stream_trailers_ = nullptr;
  OnHttpFilterHttpStreamCompleteType on_http_filter_http_stream_complete_ = nullptr;
  OnHttpFilterHttpStreamResetType on_http_filter_http_stream_reset_ = nullptr;
  OnHttpFilterScheduled on_http_filter_scheduled_ = nullptr;
  OnHttpFilterDownstreamAboveWriteBufferHighWatermark
      on_http_filter_downstream_above_write_buffer_high_watermark_ = nullptr;
  OnHttpFilterDownstreamBelowWriteBufferLowWatermark
      on_http_filter_downstream_below_write_buffer_low_watermark_ = nullptr;
  // Optional. Both are set only when the configuration enabled them with
  // envoy_dynamic_module_callback_http_filter_config_enable_upstream_watermark, and both are
  // nullptr otherwise, in which case the filter does not subscribe to upstream watermarks.
  OnHttpFilterUpstreamAboveWriteBufferHighWatermark
      on_http_filter_upstream_above_write_buffer_high_watermark_ = nullptr;
  OnHttpFilterUpstreamBelowWriteBufferLowWatermark
      on_http_filter_upstream_below_write_buffer_low_watermark_ = nullptr;
  OnHttpFilterLocalReplyType on_http_filter_local_reply_ = nullptr;
  OnHttpFilterConfigScheduled on_http_filter_config_scheduled_ = nullptr;
  OnHttpFilterConfigHttpCalloutDoneType on_http_filter_config_http_callout_done_ = nullptr;
  OnHttpFilterConfigHttpStreamHeadersType on_http_filter_config_http_stream_headers_ = nullptr;
  OnHttpFilterConfigHttpStreamDataType on_http_filter_config_http_stream_data_ = nullptr;
  OnHttpFilterConfigHttpStreamTrailersType on_http_filter_config_http_stream_trailers_ = nullptr;
  OnHttpFilterConfigHttpStreamCompleteType on_http_filter_config_http_stream_complete_ = nullptr;
  OnHttpFilterConfigHttpStreamResetType on_http_filter_config_http_stream_reset_ = nullptr;

  Envoy::Upstream::ClusterManager& cluster_manager_;
  Event::Dispatcher& main_thread_dispatcher_;
  // Shared with the schedulers of this config. Initialized once the config is held by a shared
  // pointer, before the module can create a scheduler, and cleared at the start of the destructor.
  const DynamicModuleSchedulerTargetSharedPtr<DynamicModuleHttpFilterConfig> scheduler_target_{
      std::make_shared<DynamicModuleSchedulerTarget<DynamicModuleHttpFilterConfig>>()};
  const Stats::ScopeSharedPtr stats_scope_;
  // Shared metrics registry composed from stats_scope_.
  Extensions::DynamicModules::MetricRegistry metrics_;
  // We only allow the module to create stats during envoy_dynamic_module_on_http_filter_config_new,
  // and not later during request handling, so that we don't have to wrap the stat storage in a
  // lock.
  //
  // ``stat_creation_frozen_`` is set by the factory (main thread, before any worker observes
  // this config) and read by the per-request ``define_*`` ABI callbacks (worker thread). The
  // store/load pair establishes the necessary happens-before via release/acquire ordering;
  // pre-fix this was a plain ``bool`` whose load was racy with the publishing store under the
  // C++ memory model, even though steady-state shared_ptr publication usually masked it. An
  // adversarial module spawning a worker thread inside ``on_http_filter_config_new`` could
  // observe the stale ``false`` and reproduce the seed StatNamePool race.
  std::atomic<bool> stat_creation_frozen_{false};

  // Set by the factory once ``envoy_dynamic_module_on_http_filter_config_new`` has returned, after
  // which ``subscribeGenericSecret`` refuses to create new subscriptions. Uses the same
  // release/acquire contract as ``stat_creation_frozen_`` above: subscribing allocates a thread
  // local slot and mutates ``generic_secrets_``, neither of which is safe once a worker can read
  // the config, so a module that spawns its own thread inside ``config_new`` must observe the
  // freeze rather than a stale ``false``.
  std::atomic<bool> secret_subscription_frozen_{false};

  // Set by the factory once ``envoy_dynamic_module_on_http_filter_config_new`` has returned, after
  // which ``disableHooks`` refuses to disable more hooks. Uses the same release/acquire contract as
  // ``stat_creation_frozen_`` above. The factory then reads ``disabled_hooks_`` once and clears the
  // hooks it names, before the configuration reaches any worker.
  std::atomic<bool> hook_disabling_frozen_{false};

  // The hooks that ``disableHooks`` disabled, as a set of
  // ``envoy_dynamic_module_type_http_filter_skippable_hook`` bits. Written only before
  // ``hook_disabling_frozen_`` is set, and then read once by the factory.
  uint64_t disabled_hooks_ = 0;

  // Whether the module exports both upstream watermark hooks, set by the factory before
  // ``envoy_dynamic_module_on_http_filter_config_new`` runs.
  bool upstream_watermark_hooks_exported_ = false;

  // Whether ``enableUpstreamWatermark`` enabled the upstream watermark hooks. Written only before
  // ``hook_disabling_frozen_`` is set, and then read once by the factory.
  bool upstream_watermark_enabled_ = false;

  // Set by the factory once ``envoy_dynamic_module_on_http_filter_config_new`` has returned a
  // configuration, after which ``setRejectionMessage`` refuses to record a message. Uses the same
  // release/acquire contract as ``stat_creation_frozen_`` above.
  std::atomic<bool> rejection_message_frozen_{false};

  // The rejection message that the module set during
  // ``envoy_dynamic_module_on_http_filter_config_new``. The factory appends it to its error if the
  // hook refuses the configuration. Written only before ``rejection_message_frozen_`` is set.
  std::string rejection_message_;

  // The init manager to register dynamic secret subscriptions with, so that a listener does not
  // start serving before its secrets have been delivered. Only valid while the module's
  // ``config_new`` hook is running: the referenced init manager belongs to the filter chain factory
  // context, so the factory clears this right after the hook returns.
  OptRef<Init::Manager> init_manager_;

  // The provider of the load shed points that the module can check. It is empty for upstream
  // filters and when the factory context of the filter bypasses the overload manager.
  const OptRef<Server::LoadShedPointProvider> load_shed_point_provider_;

  bool terminal_filter_ = false;

  // The shared registry holding all module-defined metrics.
  Extensions::DynamicModules::MetricRegistry& metrics() { return metrics_; }
  const Extensions::DynamicModules::MetricRegistry& metrics() const { return metrics_; }

  /**
   * Creates the per-thread caches of labeled metric children, once per config. The ``define_*``
   * callbacks call this when the module defines a labeled metric, which it does during
   * ``envoy_dynamic_module_on_http_filter_config_new``, so a config without one pays nothing.
   */
  void createMetricVecCache();

  /**
   * @return the cache of labeled metric children for the calling thread, or nullptr when the module
   * defined no labeled metric, when the calling thread holds no thread local storage for this
   * config, such as a thread the module started itself, or when the thread's slot entry is empty.
   */
  ThreadLocalMetricVecCache* metricVecCache() {
    if (metric_vec_cache_ == nullptr || !metric_vec_cache_->currentThreadRegistered()) {
      return nullptr;
    }
    // During a worker's thread local teardown the entry is empty once shutdownThread() has reset
    // it, while the thread still counts as registered.
    return metric_vec_cache_->get().ptr();
  }

  /**
   * @return the name of the filter this config was created for.
   */
  const std::string& filterName() const { return filter_name_; }

  /**
   * Subscribes to a generic secret so that the module can read its value by the returned ID.
   *
   * This is only callable during ``envoy_dynamic_module_on_http_filter_config_new``: creating a
   * subscription allocates a thread local slot and touches the secret manager, both of which are
   * main-thread-only, and ``generic_secrets_`` must not be mutated once a worker can read it.
   *
   * @param name the name of the secret. For static secrets this is the name in the bootstrap
   * configuration, and for dynamic secrets the resource name requested from the SDS server.
   * @param sds_config_source the JSON serialized ``envoy.config.core.v3.ConfigSource`` to fetch the
   * secret from, or empty to look the name up among the static secrets.
   * @return a 1-based ID that can be passed to ``getGenericSecretById``, or 0 on failure.
   */
  size_t subscribeGenericSecret(absl::string_view name, absl::string_view sds_config_source);

  /**
   * Adds hooks to those that Envoy does not call for the filters of this configuration.
   *
   * This is only callable during ``envoy_dynamic_module_on_http_filter_config_new``, since the
   * factory applies the set once that hook returns, before any worker can create a filter.
   *
   * @param hooks the set of ``envoy_dynamic_module_type_http_filter_skippable_hook`` bits.
   * @return true if the hooks are disabled, false if none of them is, when called after the
   * configuration was created or when the set holds a bit this Envoy does not define.
   */
  bool disableHooks(uint64_t hooks);

  /**
   * Has the factory set the upstream watermark hooks for every filter of this configuration. See
   * envoy_dynamic_module_callback_http_filter_config_enable_upstream_watermark.
   *
   * This is only callable during ``envoy_dynamic_module_on_http_filter_config_new``, since the
   * factory reads it once that hook returns, before any worker can create a filter.
   *
   * @return true if the hooks are enabled, false when called after the configuration was created
   * or when the module does not export both hooks.
   */
  bool enableUpstreamWatermark();

  /**
   * Records the message that the factory appends to its error if the module refuses this
   * configuration, replacing the one recorded before.
   *
   * This is only callable during ``envoy_dynamic_module_on_http_filter_config_new``, since the
   * factory reads the message once that hook returns.
   *
   * @param message the module's message. It is copied. An empty message is the same as none.
   * @return true if the message is recorded, false if it is not, when called after the
   * configuration was created or off the main thread.
   */
  bool setRejectionMessage(absl::string_view message);

  /**
   * @param id the ID previously returned by ``subscribeGenericSecret``.
   * @return the current value of the secret on the calling thread, or nullptr if the ID does not
   * correspond to a subscribed secret. The value is empty until the first SDS delivery. The
   * returned reference is invalidated by a secret rotation, which happens between events on the
   * calling thread, so it must not be retained across events.
   */
  const std::string* getGenericSecretById(size_t id) const {
    if (id == 0 || id > generic_secrets_.size()) {
      return nullptr;
    }
    return &generic_secrets_[id - 1]->secret();
  }

private:
  Server::Configuration::ServerFactoryContext& server_context_;

  // The name of the filter passed in the constructor.
  const std::string filter_name_;

  // The configuration for the module.
  const std::string filter_config_;

  // The namespace prefix for metrics.
  const std::string metrics_namespace_;

  // The generic secrets subscribed by the module during ``config_new``, indexed by ID - 1. Appended
  // to only while ``secret_subscription_frozen_`` is false, and read-only afterwards, which is what
  // makes the reads from worker threads safe. Each entry keeps its own thread local copy of the
  // value so that a read is a thread local lookup rather than a lock.
  std::vector<Secret::ThreadLocalGenericSecretProviderPtr> generic_secrets_;

  // Set at most once, on the main thread during ``config_new``, and read-only afterwards. The
  // config reaches a worker only through a post queued after the slot's ``set()``, so a worker runs
  // the slot's initializer before any filter of this config, which makes its reads safe.
  ThreadLocal::TypedSlotPtr<ThreadLocalMetricVecCache> metric_vec_cache_;

  // The handle for the module.
  Extensions::DynamicModules::DynamicModulePtr dynamic_module_;

public:
  /**
   * This is called when an event is scheduled via DynamicModuleHttpFilterConfigScheduler::commit.
   */
  void onScheduled(uint64_t event_id);

  /**
   * Sends an HTTP callout to the specified cluster with the given message.
   */
  envoy_dynamic_module_type_http_callout_init_result
  sendHttpCallout(uint64_t* callout_id_out, absl::string_view cluster_name,
                  Http::RequestMessagePtr&& message, uint64_t timeout_milliseconds);

  /**
   * Starts a streamable HTTP callout to the specified cluster with the given message.
   */
  envoy_dynamic_module_type_http_callout_init_result
  startHttpStream(uint64_t* stream_id_out, absl::string_view cluster_name,
                  Http::RequestMessagePtr&& message, bool end_stream,
                  uint64_t timeout_milliseconds);

  /**
   * Resets an ongoing streamable HTTP callout stream.
   */
  void resetHttpStream(uint64_t stream_id);

  /**
   * Sends data on an ongoing streamable HTTP callout stream.
   */
  bool sendStreamData(uint64_t stream_id, Buffer::Instance& data, bool end_stream);

  /**
   * Sends trailers on an ongoing streamable HTTP callout stream.
   */
  bool sendStreamTrailers(uint64_t stream_id, Http::RequestTrailerMapPtr trailers);

private:
  /**
   * Callback for one-shot HTTP callouts initiated from an HTTP filter config.
   */
  class HttpCalloutCallback : public Http::AsyncClient::Callbacks {
  public:
    HttpCalloutCallback(DynamicModuleHttpFilterConfig& config, uint64_t id,
                        Event::Dispatcher& dispatcher)
        : config_(config), callout_id_(id), dispatcher_(dispatcher) {}
    ~HttpCalloutCallback() override = default;

    void onSuccess(const Http::AsyncClient::Request& request,
                   Http::ResponseMessagePtr&& response) override;
    void onFailure(const Http::AsyncClient::Request& request,
                   Http::AsyncClient::FailureReason reason) override;
    void onBeforeFinalizeUpstreamSpan(Envoy::Tracing::Span&,
                                      const Http::ResponseHeaderMap*) override {};
    // Used to cancel the callout if the config is destroyed before completion.
    Http::AsyncClient::Request* request_ = nullptr;

  private:
    DynamicModuleHttpFilterConfig& config_;
    const uint64_t callout_id_{};
    // The dispatcher of the thread that runs the callout.
    Event::Dispatcher& dispatcher_;
  };

  /**
   * Callback for streaming HTTP callouts initiated from an HTTP filter config.
   */
  class HttpStreamCalloutCallback : public Http::AsyncClient::StreamCallbacks,
                                    public Event::DeferredDeletable {
  public:
    HttpStreamCalloutCallback(DynamicModuleHttpFilterConfig& config, uint64_t callout_id,
                              Event::Dispatcher& dispatcher)
        : callout_id_(callout_id), config_(config), dispatcher_(dispatcher) {}
    ~HttpStreamCalloutCallback() override = default;

    void onHeaders(Http::ResponseHeaderMapPtr&& headers, bool end_stream) override;
    void onData(Buffer::Instance& data, bool end_stream) override;
    void onTrailers(Http::ResponseTrailerMapPtr&& trailers) override;
    void onComplete() override;
    void onReset() override;

    Http::AsyncClient::Stream* stream_ = nullptr;
    Http::RequestMessagePtr request_message_ = nullptr;
    Http::RequestTrailerMapPtr request_trailers_ = nullptr;
    const uint64_t callout_id_{};
    bool cleaned_up_ = false;
    // Set when the module resets the stream.
    bool reset_by_module_ = false;

  private:
    DynamicModuleHttpFilterConfig& config_;
    // The dispatcher of the thread that runs the stream.
    Event::Dispatcher& dispatcher_;
  };

  /**
   * This is a helper function to get the `this` pointer as a void pointer which is passed to the
   * various event hooks.
   */
  void* thisAsVoidPtr() { return static_cast<void*>(this); }

  /**
   * Removes the stream and reports its reset to the module.
   */
  void reportHttpStreamReset(uint64_t stream_id);

  uint64_t getNextCalloutId() { return next_callout_id_++; }

  uint64_t next_callout_id_ = 1; // 0 is reserved as an invalid id.

  absl::flat_hash_map<uint64_t, std::unique_ptr<DynamicModuleHttpFilterConfig::HttpCalloutCallback>>
      http_callouts_;
  absl::flat_hash_map<uint64_t,
                      std::unique_ptr<DynamicModuleHttpFilterConfig::HttpStreamCalloutCallback>>
      http_stream_callouts_;
};

using DynamicModuleHttpFilterConfigScheduler =
    DynamicModuleScheduler<DynamicModuleHttpFilterConfig>;

class DynamicModuleHttpPerRouteFilterConfig : public Router::RouteSpecificFilterConfig,
                                              public Event::DispatcherThreadDeletable {
public:
  DynamicModuleHttpPerRouteFilterConfig(
      envoy_dynamic_module_type_http_filter_config_module_ptr config,
      OnHttpPerRouteConfigDestroyType destroy,
      Extensions::DynamicModules::DynamicModulePtr dynamic_module)
      : config_(config), destroy_(destroy), dynamic_module_(std::move(dynamic_module)) {}
  ~DynamicModuleHttpPerRouteFilterConfig() override;

  envoy_dynamic_module_type_http_filter_config_module_ptr config_;

private:
  OnHttpPerRouteConfigDestroyType destroy_;
  Extensions::DynamicModules::DynamicModulePtr dynamic_module_;
};

using DynamicModuleHttpFilterConfigSharedPtr = std::shared_ptr<DynamicModuleHttpFilterConfig>;
using DynamicModuleHttpPerRouteFilterConfigConstSharedPtr =
    std::shared_ptr<const DynamicModuleHttpPerRouteFilterConfig>;

absl::StatusOr<DynamicModuleHttpPerRouteFilterConfigConstSharedPtr>
newDynamicModuleHttpPerRouteConfig(const absl::string_view filter_name,
                                   const absl::string_view filter_config,
                                   Extensions::DynamicModules::DynamicModulePtr dynamic_module,
                                   Event::Dispatcher& main_dispatcher);

/**
 * Creates a new DynamicModuleHttpFilterConfig for given configuration.
 * @param filter_name the name of the filter.
 * @param filter_config the configuration for the module.
 * @param metrics_namespace the namespace prefix for metrics emitted by this module.
 * @param terminal_filter whether the filter is terminal.
 * @param dynamic_module the dynamic module to use.
 * @param stats_scope the stats scope for metric creation.
 * @param context the server factory context.
 * @param init_manager the init manager that dynamic secret subscriptions created by the module are
 * registered with. When absent, such subscriptions start immediately instead of gating the owner's
 * initialization.
 * @param load_shed_point_provider the provider of the load shed points the module can check, if
 * any.
 * @return a shared pointer to the new config object or an error if the module could not be loaded.
 */
absl::StatusOr<DynamicModuleHttpFilterConfigSharedPtr> newDynamicModuleHttpFilterConfig(
    const absl::string_view filter_name, const absl::string_view filter_config,
    const absl::string_view metrics_namespace, const bool terminal_filter,
    Extensions::DynamicModules::DynamicModulePtr dynamic_module, Stats::Scope& stats_scope,
    Server::Configuration::ServerFactoryContext& context,
    OptRef<Init::Manager> init_manager = std::nullopt,
    OptRef<Server::LoadShedPointProvider> load_shed_point_provider = std::nullopt);

} // namespace HttpFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
