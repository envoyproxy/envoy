#include "source/extensions/filters/http/dynamic_modules/filter_config.h"

#include <algorithm>
#include <cstdint>
#include <limits>

#include "envoy/common/exception.h"
#include "envoy/config/core/v3/config_source.pb.h"
#include "envoy/secret/secret_manager.h"

#include "source/common/common/logger.h"
#include "source/common/common/thread.h"
#include "source/common/protobuf/utility.h"

#include "absl/strings/str_cat.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace HttpFilters {

namespace {

// Deletes a configuration on the main thread, where its destroy hook runs and its callouts and
// streams belong. A worker can release the last reference, for example when a stream outlives a
// configuration update. The main dispatcher outlives every worker, and unlike a posted callback,
// what it is handed for deletion is also deleted when it shuts down.
void deleteOnMainThread(const Event::DispatcherThreadDeletable* config,
                        Event::Dispatcher& main_dispatcher) {
  Event::DispatcherThreadDeletableConstPtr config_to_delete(config);
  if (!Thread::MainThread::isMainOrTestThread()) {
    main_dispatcher.deleteInDispatcherThread(std::move(config_to_delete));
  }
}

} // namespace

absl::string_view
ThreadLocalMetricVecCache::makeKey(size_t id,
                                   const envoy_dynamic_module_type_module_buffer* label_values,
                                   size_t label_values_length, char (&buffer)[MaxKeyLength]) {
  // MetricRegistry::byId bounds an ID by the number of metrics the config defined, so this guard
  // only keeps two IDs from sharing a key for a caller that passes an unchecked ID.
  if (id > std::numeric_limits<uint32_t>::max()) {
    return {};
  }
  const uint32_t key_id = static_cast<uint32_t>(id);
  std::copy_n(reinterpret_cast<const char*>(&key_id), sizeof(key_id), buffer);
  size_t offset = sizeof(key_id);
  for (size_t i = 0; i < label_values_length; i++) {
    // The module owns the buffers, so each length is read once and checked against the room left
    // before the copy. Comparing it with the room, rather than adding it to the offset, keeps a
    // length near SIZE_MAX from wrapping past the check. A key that fits holds no label value
    // longer than MaxLabelValueLength. The single read only bounds the copy. The tags come from a
    // second read, so a module that rewrites a buffer during the call can bind this tuple's key to
    // another of its own tuples, and this thread then counts the tuple there for the config's life.
    const size_t length = label_values[i].length;
    if (length >= MaxKeyLength - offset) {
      return {};
    }
    buffer[offset++] = static_cast<char>(static_cast<uint8_t>(length));
    if (length > 0) {
      std::copy_n(label_values[i].ptr, length, buffer + offset);
      offset += length;
    }
  }
  return {buffer, offset};
}

DynamicModuleHttpFilterConfig::DynamicModuleHttpFilterConfig(
    const absl::string_view filter_name, const absl::string_view filter_config,
    const absl::string_view metrics_namespace,
    Extensions::DynamicModules::DynamicModulePtr dynamic_module, Stats::Scope& stats_scope,
    Server::Configuration::ServerFactoryContext& context, OptRef<Init::Manager> init_manager,
    OptRef<Server::LoadShedPointProvider> load_shed_point_provider)
    : cluster_manager_(context.clusterManager()),
      main_thread_dispatcher_(context.mainThreadDispatcher()),
      // ThreadLocalMetricVecCache keeps raw pointers to this scope's children, so the scope must
      // never evict a stat.
      stats_scope_(
          stats_scope.createScope(absl::StrCat(metrics_namespace, "."), /*evictable=*/false)),
      metrics_(*stats_scope_), init_manager_(init_manager),
      load_shed_point_provider_(load_shed_point_provider), server_context_(context),
      filter_name_(filter_name), filter_config_(filter_config),
      metrics_namespace_(metrics_namespace), dynamic_module_(std::move(dynamic_module)) {}

size_t DynamicModuleHttpFilterConfig::subscribeGenericSecret(absl::string_view name,
                                                             absl::string_view sds_config_source) {
  static constexpr absl::string_view failure_prefix =
      "dynamic module failed to subscribe to the generic secret";

  // Allocating the thread local slot below and reaching into the secret manager are both
  // main-thread-only. The freeze flag stops a module from subscribing after its configuration has
  // been loaded, but not from doing so on its own thread while ``config_new`` runs.
  ASSERT_IS_MAIN_OR_TEST_THREAD();

  // Acquire-load pairs with the release-store in ``newDynamicModuleHttpFilterConfig``. See
  // filter_config.h for the memory-order contract.
  if (secret_subscription_frozen_.load(std::memory_order_acquire)) {
    ENVOY_LOG(error, "{} '{}': secrets can only be subscribed during config initialization",
              failure_prefix, name);
    return 0;
  }
  if (name.empty()) {
    ENVOY_LOG(error, "{}: the name is empty", failure_prefix);
    return 0;
  }

  Secret::GenericSecretConfigProviderSharedPtr provider;
  if (sds_config_source.empty()) {
    // No config source: the name refers to a statically configured secret, mirroring how an
    // ``SdsSecretConfig`` without ``sds_config`` is resolved.
    provider = server_context_.secretManager().findStaticGenericSecretProvider(std::string(name));
    if (provider == nullptr) {
      ENVOY_LOG(error, "{} '{}': no such static secret", failure_prefix, name);
      return 0;
    }
  } else {
#ifdef ENVOY_ENABLE_YAML
    envoy::config::core::v3::ConfigSource sds_config;
    bool has_unknown_field = false;
    if (absl::Status status =
            MessageUtil::loadFromJsonNoThrow(sds_config_source, sds_config, has_unknown_field);
        !status.ok()) {
      ENVOY_LOG(error, "{} '{}': the config source is not a valid ConfigSource JSON: {}",
                failure_prefix, name, status.message());
      return 0;
    }
    // Creating the subscription validates the config source and can throw, e.g. when the config
    // source refers to a cluster that does not exist. This is called from the module via the C ABI,
    // so the exception must not escape this frame.
    // TODO(wbpcode): remove the exception from the findOrCreateGenericSecretProvider
    // and make it return a StatusOr instead, so that the exception handling can be removed here.
    TRY_ASSERT_MAIN_THREAD {
      provider = server_context_.secretManager().findOrCreateGenericSecretProvider(
          sds_config, std::string(name), server_context_, init_manager_, true);
    }
    END_TRY
    CATCH(const EnvoyException& e, {
      ENVOY_LOG(error, "{} '{}': {}", failure_prefix, name, e.what());
      return 0;
    });
    if (provider == nullptr) {
      ENVOY_LOG(error, "{} '{}': failed to create the SDS subscription", failure_prefix, name);
      return 0;
    }
#else
    ENVOY_LOG(error,
              "{} '{}': JSON support is not compiled in, so a config source cannot be "
              "parsed. Use a static secret instead.",
              failure_prefix, name);
    return 0;
#endif
  }

  auto thread_local_provider = Secret::ThreadLocalGenericSecretProvider::create(
      std::move(provider), server_context_.threadLocal(), server_context_.api(),
      server_context_.mainThreadDispatcher());
  if (!thread_local_provider.ok()) {
    ENVOY_LOG(error, "{} '{}': {}", failure_prefix, name, thread_local_provider.status().message());
    return 0;
  }
  generic_secrets_.push_back(std::move(thread_local_provider.value()));
  // IDs are 1-based so that 0 can signal failure to the module.
  return generic_secrets_.size();
}

bool DynamicModuleHttpFilterConfig::disableHooks(uint64_t hooks) {
  // The factory reads the hooks once on the main thread, so a call from another thread would race
  // it.
  if (!Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_http_filter_config_disable_hooks must be called on "
                 "the main thread");
    return false;
  }
  // Acquire-load pairs with the release-store in ``newDynamicModuleHttpFilterConfig``. See
  // filter_config.h for the memory-order contract.
  if (hook_disabling_frozen_.load(std::memory_order_acquire)) {
    ENVOY_LOG(error,
              "dynamic module http filter config '{}' can only disable hooks while it is "
              "created",
              filter_name_);
    return false;
  }
  constexpr uint64_t skippable_hooks =
      envoy_dynamic_module_type_http_filter_skippable_hook_RequestBody |
      envoy_dynamic_module_type_http_filter_skippable_hook_RequestTrailers |
      envoy_dynamic_module_type_http_filter_skippable_hook_ResponseHeaders |
      envoy_dynamic_module_type_http_filter_skippable_hook_ResponseBody |
      envoy_dynamic_module_type_http_filter_skippable_hook_ResponseTrailers |
      envoy_dynamic_module_type_http_filter_skippable_hook_StreamComplete;
  if ((hooks & ~skippable_hooks) != 0) {
    // A bit this Envoy does not define may name a hook it would otherwise call, so a set that holds
    // one disables nothing.
    ENVOY_LOG(
        warn,
        "dynamic module http filter config '{}' asks to disable the hooks {:#x}, which hold a "
        "bit this Envoy does not define, so it disables none",
        filter_name_, hooks);
    return false;
  }
  disabled_hooks_ |= hooks;
  return true;
}

bool DynamicModuleHttpFilterConfig::enableUpstreamWatermark() {
  // The factory reads the request once on the main thread, so a call from another thread would race
  // it.
  if (!Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_http_filter_config_enable_upstream_watermark must "
                 "be called on the main thread");
    return false;
  }
  // The same freeze as ``disableHooks``, since the factory applies both once the module's
  // ``config_new`` hook returns.
  if (hook_disabling_frozen_.load(std::memory_order_acquire)) {
    ENVOY_LOG(error,
              "dynamic module http filter config '{}' can only enable the upstream watermark hooks "
              "while it is created",
              filter_name_);
    return false;
  }
  if (!upstream_watermark_hooks_exported_) {
    ENVOY_LOG(error,
              "dynamic module http filter config '{}' asks for the upstream watermark hooks, which "
              "the module does not both export",
              filter_name_);
    return false;
  }
  upstream_watermark_enabled_ = true;
  return true;
}

bool DynamicModuleHttpFilterConfig::setRejectionMessage(absl::string_view message) {
  // The factory reads the message once on the main thread, so a call from another thread would
  // race it.
  if (!Thread::MainThread::isMainOrTestThread()) {
    IS_ENVOY_BUG("envoy_dynamic_module_callback_http_filter_config_set_rejection_message must be "
                 "called on the main thread");
    return false;
  }
  // Acquire-load pairs with the release-store in ``newDynamicModuleHttpFilterConfig``. See
  // filter_config.h for the memory-order contract.
  if (rejection_message_frozen_.load(std::memory_order_acquire)) {
    ENVOY_LOG(error,
              "dynamic module http filter config '{}' can only set a rejection message while it is "
              "created",
              filter_name_);
    return false;
  }
  rejection_message_ = std::string(message);
  return true;
}

void DynamicModuleHttpFilterConfig::createMetricVecCache() {
  // Allocating a thread local slot is main-thread-only. A module that defines a labeled metric from
  // a thread of its own inside ``config_new`` gets no cache, so every labeled record resolves its
  // child through the stats store, as it does without the cache.
  if (!Thread::MainThread::isMainOrTestThread() || metric_vec_cache_ != nullptr) {
    return;
  }
  metric_vec_cache_ =
      ThreadLocal::TypedSlot<ThreadLocalMetricVecCache>::makeUnique(server_context_.threadLocal());
  metric_vec_cache_->set(
      [](Event::Dispatcher&) { return std::make_shared<ThreadLocalMetricVecCache>(); });
}

DynamicModuleHttpFilterConfig::~DynamicModuleHttpFilterConfig() {
  // Stop the schedulers before the destroy hook, which may join a module thread that is committing
  // an event.
  scheduler_target_->clear();
  // When the initialization of the dynamic module fails, the in_module_config_ is nullptr,
  // and there's nothing to destroy from the module's point of view.
  if (on_http_filter_config_destroy_) {
    (*on_http_filter_config_destroy_)(in_module_config_);
  }
  // Null out in_module_config_ so that pending callout/stream callbacks won't invoke a destroyed
  // module.
  in_module_config_ = nullptr;

  // Cancel all pending one-shot callouts.
  while (!http_callouts_.empty()) {
    auto it = http_callouts_.begin();
    auto callout = std::move(it->second);
    http_callouts_.erase(it);
    if (callout->request_ != nullptr) {
      auto request = callout->request_;
      callout->request_ = nullptr;
      request->cancel();
    }
  }

  // Reset all pending streams.
  while (!http_stream_callouts_.empty()) {
    auto it = http_stream_callouts_.begin();
    auto callout = std::move(it->second);
    http_stream_callouts_.erase(it);
    if (callout->stream_ != nullptr) {
      auto stream = callout->stream_;
      callout->stream_ = nullptr;
      stream->reset();
    }
  }
}

DynamicModuleHttpPerRouteFilterConfig::~DynamicModuleHttpPerRouteFilterConfig() {
  (*destroy_)(config_);
}

absl::StatusOr<DynamicModuleHttpPerRouteFilterConfigConstSharedPtr>
newDynamicModuleHttpPerRouteConfig(const absl::string_view filter_name,
                                   const absl::string_view filter_config,
                                   Extensions::DynamicModules::DynamicModulePtr dynamic_module,
                                   Event::Dispatcher& main_dispatcher) {
  auto constructor =
      dynamic_module
          ->getFunctionPointer<decltype(&envoy_dynamic_module_on_http_filter_per_route_config_new)>(
              "envoy_dynamic_module_on_http_filter_per_route_config_new");
  RETURN_IF_NOT_OK_REF(constructor.status());

  auto destroy = dynamic_module->getFunctionPointer<OnHttpPerRouteConfigDestroyType>(
      "envoy_dynamic_module_on_http_filter_per_route_config_destroy");
  RETURN_IF_NOT_OK_REF(destroy.status());

  const void* filter_config_envoy_ptr = (*constructor.value())(
      {filter_name.data(), filter_name.size()}, {filter_config.data(), filter_config.size()});
  if (filter_config_envoy_ptr == nullptr) {
    return absl::InvalidArgumentError("Failed to initialize per-route dynamic module");
  }

  return DynamicModuleHttpPerRouteFilterConfigConstSharedPtr(
      new DynamicModuleHttpPerRouteFilterConfig(filter_config_envoy_ptr, destroy.value(),
                                                std::move(dynamic_module)),
      [&main_dispatcher](const DynamicModuleHttpPerRouteFilterConfig* config) {
        deleteOnMainThread(config, main_dispatcher);
      });
}

absl::StatusOr<DynamicModuleHttpFilterConfigSharedPtr> newDynamicModuleHttpFilterConfig(
    const absl::string_view filter_name, const absl::string_view filter_config,
    const absl::string_view metrics_namespace, const bool terminal_filter,
    Extensions::DynamicModules::DynamicModulePtr dynamic_module, Stats::Scope& stats_scope,
    Server::Configuration::ServerFactoryContext& context, OptRef<Init::Manager> init_manager,
    OptRef<Server::LoadShedPointProvider> load_shed_point_provider) {
  auto constructor =
      dynamic_module->getFunctionPointer<decltype(&envoy_dynamic_module_on_http_filter_config_new)>(
          "envoy_dynamic_module_on_http_filter_config_new");
  RETURN_IF_NOT_OK_REF(constructor.status());

  auto on_config_destroy = dynamic_module->getFunctionPointer<OnHttpConfigDestroyType>(
      "envoy_dynamic_module_on_http_filter_config_destroy");
  RETURN_IF_NOT_OK_REF(on_config_destroy.status());

  auto on_new_filter = dynamic_module->getFunctionPointer<OnHttpFilterNewType>(
      "envoy_dynamic_module_on_http_filter_new");
  RETURN_IF_NOT_OK_REF(on_new_filter.status());

  auto on_request_headers = dynamic_module->getFunctionPointer<OnHttpFilterRequestHeadersType>(
      "envoy_dynamic_module_on_http_filter_request_headers");
  RETURN_IF_NOT_OK_REF(on_request_headers.status());

  auto on_request_body = dynamic_module->getFunctionPointer<OnHttpFilterRequestBodyType>(
      "envoy_dynamic_module_on_http_filter_request_body");
  RETURN_IF_NOT_OK_REF(on_request_body.status());

  auto on_request_trailers = dynamic_module->getFunctionPointer<OnHttpFilterRequestTrailersType>(
      "envoy_dynamic_module_on_http_filter_request_trailers");
  RETURN_IF_NOT_OK_REF(on_request_trailers.status());

  auto on_response_headers = dynamic_module->getFunctionPointer<OnHttpFilterResponseHeadersType>(
      "envoy_dynamic_module_on_http_filter_response_headers");
  RETURN_IF_NOT_OK_REF(on_response_headers.status());

  auto on_response_body = dynamic_module->getFunctionPointer<OnHttpFilterResponseBodyType>(
      "envoy_dynamic_module_on_http_filter_response_body");
  RETURN_IF_NOT_OK_REF(on_response_body.status());

  auto on_response_trailers = dynamic_module->getFunctionPointer<OnHttpFilterResponseTrailersType>(
      "envoy_dynamic_module_on_http_filter_response_trailers");
  RETURN_IF_NOT_OK_REF(on_response_trailers.status());

  auto on_filter_stream_complete =
      dynamic_module->getFunctionPointer<OnHttpFilterStreamCompleteType>(
          "envoy_dynamic_module_on_http_filter_stream_complete");
  RETURN_IF_NOT_OK_REF(on_filter_stream_complete.status());

  auto on_filter_destroy = dynamic_module->getFunctionPointer<OnHttpFilterDestroyType>(
      "envoy_dynamic_module_on_http_filter_destroy");
  RETURN_IF_NOT_OK_REF(on_filter_destroy.status());

  auto on_http_callout_done = dynamic_module->getFunctionPointer<OnHttpFilterHttpCalloutDoneType>(
      "envoy_dynamic_module_on_http_filter_http_callout_done");
  RETURN_IF_NOT_OK_REF(on_http_callout_done.status());

  auto on_http_stream_headers =
      dynamic_module->getFunctionPointer<OnHttpFilterHttpStreamHeadersType>(
          "envoy_dynamic_module_on_http_filter_http_stream_headers");
  RETURN_IF_NOT_OK_REF(on_http_stream_headers.status());

  auto on_http_stream_data = dynamic_module->getFunctionPointer<OnHttpFilterHttpStreamDataType>(
      "envoy_dynamic_module_on_http_filter_http_stream_data");
  RETURN_IF_NOT_OK_REF(on_http_stream_data.status());

  auto on_http_stream_trailers =
      dynamic_module->getFunctionPointer<OnHttpFilterHttpStreamTrailersType>(
          "envoy_dynamic_module_on_http_filter_http_stream_trailers");
  RETURN_IF_NOT_OK_REF(on_http_stream_trailers.status());

  auto on_http_stream_complete =
      dynamic_module->getFunctionPointer<OnHttpFilterHttpStreamCompleteType>(
          "envoy_dynamic_module_on_http_filter_http_stream_complete");
  RETURN_IF_NOT_OK_REF(on_http_stream_complete.status());

  auto on_http_stream_reset = dynamic_module->getFunctionPointer<OnHttpFilterHttpStreamResetType>(
      "envoy_dynamic_module_on_http_filter_http_stream_reset");
  RETURN_IF_NOT_OK_REF(on_http_stream_reset.status());

  auto on_scheduled = dynamic_module->getFunctionPointer<OnHttpFilterScheduled>(
      "envoy_dynamic_module_on_http_filter_scheduled");
  RETURN_IF_NOT_OK_REF(on_scheduled.status());

  // These are optional. Modules that don't need config-level scheduling or config-level
  // callouts/streams don't need to implement them.
  auto on_config_scheduled = dynamic_module->getFunctionPointer<OnHttpFilterConfigScheduled>(
      "envoy_dynamic_module_on_http_filter_config_scheduled");
  auto on_config_http_callout_done =
      dynamic_module->getFunctionPointer<OnHttpFilterConfigHttpCalloutDoneType>(
          "envoy_dynamic_module_on_http_filter_config_http_callout_done");
  auto on_config_http_stream_headers =
      dynamic_module->getFunctionPointer<OnHttpFilterConfigHttpStreamHeadersType>(
          "envoy_dynamic_module_on_http_filter_config_http_stream_headers");
  auto on_config_http_stream_data =
      dynamic_module->getFunctionPointer<OnHttpFilterConfigHttpStreamDataType>(
          "envoy_dynamic_module_on_http_filter_config_http_stream_data");
  auto on_config_http_stream_trailers =
      dynamic_module->getFunctionPointer<OnHttpFilterConfigHttpStreamTrailersType>(
          "envoy_dynamic_module_on_http_filter_config_http_stream_trailers");
  auto on_config_http_stream_complete =
      dynamic_module->getFunctionPointer<OnHttpFilterConfigHttpStreamCompleteType>(
          "envoy_dynamic_module_on_http_filter_config_http_stream_complete");
  auto on_config_http_stream_reset =
      dynamic_module->getFunctionPointer<OnHttpFilterConfigHttpStreamResetType>(
          "envoy_dynamic_module_on_http_filter_config_http_stream_reset");

  auto on_downstream_above_write_buffer_high_watermark =
      dynamic_module->getFunctionPointer<OnHttpFilterDownstreamAboveWriteBufferHighWatermark>(
          "envoy_dynamic_module_on_http_filter_downstream_above_write_buffer_high_watermark");
  RETURN_IF_NOT_OK_REF(on_downstream_above_write_buffer_high_watermark.status());

  auto on_downstream_below_write_buffer_low_watermark =
      dynamic_module->getFunctionPointer<OnHttpFilterDownstreamBelowWriteBufferLowWatermark>(
          "envoy_dynamic_module_on_http_filter_downstream_below_write_buffer_low_watermark");
  RETURN_IF_NOT_OK_REF(on_downstream_below_write_buffer_low_watermark.status());

  auto on_local_reply = dynamic_module->getFunctionPointer<OnHttpFilterLocalReplyType>(
      "envoy_dynamic_module_on_http_filter_local_reply");

  // Optional, and called only for a configuration that enables them.
  auto on_upstream_above_write_buffer_high_watermark =
      dynamic_module->getFunctionPointer<OnHttpFilterUpstreamAboveWriteBufferHighWatermark>(
          "envoy_dynamic_module_on_http_filter_upstream_above_write_buffer_high_watermark");
  auto on_upstream_below_write_buffer_low_watermark =
      dynamic_module->getFunctionPointer<OnHttpFilterUpstreamBelowWriteBufferLowWatermark>(
          "envoy_dynamic_module_on_http_filter_upstream_below_write_buffer_low_watermark");

  auto config = DynamicModuleHttpFilterConfigSharedPtr(
      new DynamicModuleHttpFilterConfig(filter_name, filter_config, metrics_namespace,
                                        std::move(dynamic_module), stats_scope, context,
                                        init_manager, load_shed_point_provider),
      [](DynamicModuleHttpFilterConfig* config) {
        deleteOnMainThread(config, config->main_thread_dispatcher_);
      });
  config->scheduler_target_->initialize(config->main_thread_dispatcher_, config);
  // Read by enableUpstreamWatermark(), which the module can call from the constructor below.
  config->upstream_watermark_hooks_exported_ = on_upstream_above_write_buffer_high_watermark.ok() &&
                                               on_upstream_below_write_buffer_low_watermark.ok();

  const void* filter_config_envoy_ptr = (*constructor.value())(
      static_cast<void*>(config.get()), {filter_name.data(), filter_name.size()},
      {filter_config.data(), filter_config.size()});
  if (filter_config_envoy_ptr == nullptr) {
    if (!config->rejection_message_.empty()) {
      return absl::InvalidArgumentError(
          absl::StrCat("Failed to initialize dynamic module: ", config->rejection_message_));
    }
    return absl::InvalidArgumentError("Failed to initialize dynamic module");
  }

  config->terminal_filter_ = terminal_filter;
  // Release-store: pairs with the acquire-loads in the per-request ``define_*`` callbacks
  // (in abi_impl.cc) so a worker thread that observes ``stat_creation_frozen_=true`` is
  // guaranteed to also observe all preceding writes to ``config``. Defends against an
  // adversarial module spawning a worker inside ``on_http_filter_config_new`` that reads the
  // flag before the C++-side shared_ptr publication establishes happens-before.
  config->stat_creation_frozen_.store(true, std::memory_order_release);
  // Same contract for secret subscriptions, which are likewise only allowed while the module's
  // ``config_new`` hook is running. The init manager reference does not outlive that hook either.
  config->secret_subscription_frozen_.store(true, std::memory_order_release);
  // Same contract again for disabling hooks, which the code below applies once.
  config->hook_disabling_frozen_.store(true, std::memory_order_release);
  // Same contract again for the rejection message, which only the failure path above reads.
  config->rejection_message_frozen_.store(true, std::memory_order_release);
  config->init_manager_ = std::nullopt;

  config->in_module_config_ = filter_config_envoy_ptr;
  config->on_http_filter_config_destroy_ = on_config_destroy.value();
  config->on_http_filter_new_ = on_new_filter.value();
  config->on_http_filter_request_headers_ = on_request_headers.value();
  config->on_http_filter_request_body_ = on_request_body.value();
  config->on_http_filter_request_trailers_ = on_request_trailers.value();
  config->on_http_filter_response_headers_ = on_response_headers.value();
  config->on_http_filter_response_body_ = on_response_body.value();
  config->on_http_filter_response_trailers_ = on_response_trailers.value();
  config->on_http_filter_stream_complete_ = on_filter_stream_complete.value();
  config->on_http_filter_destroy_ = on_filter_destroy.value();
  config->on_http_filter_http_callout_done_ = on_http_callout_done.value();
  config->on_http_filter_http_stream_headers_ = on_http_stream_headers.value();
  config->on_http_filter_http_stream_data_ = on_http_stream_data.value();
  config->on_http_filter_http_stream_trailers_ = on_http_stream_trailers.value();
  config->on_http_filter_http_stream_complete_ = on_http_stream_complete.value();
  config->on_http_filter_http_stream_reset_ = on_http_stream_reset.value();
  config->on_http_filter_scheduled_ = on_scheduled.value();
  if (on_config_scheduled.ok()) {
    config->on_http_filter_config_scheduled_ = on_config_scheduled.value();
  }
  if (on_config_http_callout_done.ok()) {
    config->on_http_filter_config_http_callout_done_ = on_config_http_callout_done.value();
  }
  if (on_config_http_stream_headers.ok()) {
    config->on_http_filter_config_http_stream_headers_ = on_config_http_stream_headers.value();
  }
  if (on_config_http_stream_data.ok()) {
    config->on_http_filter_config_http_stream_data_ = on_config_http_stream_data.value();
  }
  if (on_config_http_stream_trailers.ok()) {
    config->on_http_filter_config_http_stream_trailers_ = on_config_http_stream_trailers.value();
  }
  if (on_config_http_stream_complete.ok()) {
    config->on_http_filter_config_http_stream_complete_ = on_config_http_stream_complete.value();
  }
  if (on_config_http_stream_reset.ok()) {
    config->on_http_filter_config_http_stream_reset_ = on_config_http_stream_reset.value();
  }
  config->on_http_filter_downstream_above_write_buffer_high_watermark_ =
      on_downstream_above_write_buffer_high_watermark.value();
  config->on_http_filter_downstream_below_write_buffer_low_watermark_ =
      on_downstream_below_write_buffer_low_watermark.value();
  if (on_local_reply.ok()) {
    config->on_http_filter_local_reply_ = on_local_reply.value();
  }
  if (config->upstream_watermark_enabled_) {
    // Once per configuration load, as for disabled hooks, so an operator can see which filters
    // pause on upstream back-pressure.
    ENVOY_LOG_TO_LOGGER(
        Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), info,
        "dynamic module http filter config '{}' enables the upstream watermark hooks", filter_name);
    config->on_http_filter_upstream_above_write_buffer_high_watermark_ =
        on_upstream_above_write_buffer_high_watermark.value();
    config->on_http_filter_upstream_below_write_buffer_low_watermark_ =
        on_upstream_below_write_buffer_low_watermark.value();
  }
  const uint64_t disabled_hooks = config->disabled_hooks_;
  if (disabled_hooks != 0) {
    // Once per configuration load, so an operator can see which hooks Envoy no longer calls.
    ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::dynamic_modules), info,
                        "dynamic module http filter config '{}' disables the hooks {:#x}",
                        filter_name, disabled_hooks);
  }
  if (disabled_hooks & envoy_dynamic_module_type_http_filter_skippable_hook_RequestBody) {
    config->on_http_filter_request_body_ = nullptr;
  }
  if (disabled_hooks & envoy_dynamic_module_type_http_filter_skippable_hook_RequestTrailers) {
    config->on_http_filter_request_trailers_ = nullptr;
  }
  if (disabled_hooks & envoy_dynamic_module_type_http_filter_skippable_hook_ResponseHeaders) {
    config->on_http_filter_response_headers_ = nullptr;
  }
  if (disabled_hooks & envoy_dynamic_module_type_http_filter_skippable_hook_ResponseBody) {
    config->on_http_filter_response_body_ = nullptr;
  }
  if (disabled_hooks & envoy_dynamic_module_type_http_filter_skippable_hook_ResponseTrailers) {
    config->on_http_filter_response_trailers_ = nullptr;
  }
  if (disabled_hooks & envoy_dynamic_module_type_http_filter_skippable_hook_StreamComplete) {
    config->on_http_filter_stream_complete_ = nullptr;
  }
  return config;
}

void DynamicModuleHttpFilterConfig::onScheduled(uint64_t event_id) {
  if (on_http_filter_config_scheduled_) {
    (*on_http_filter_config_scheduled_)(this, in_module_config_, event_id);
  }
}

envoy_dynamic_module_type_http_callout_init_result DynamicModuleHttpFilterConfig::sendHttpCallout(
    uint64_t* callout_id_out, absl::string_view cluster_name, Http::RequestMessagePtr&& message,
    uint64_t timeout_milliseconds) {
  Upstream::ThreadLocalCluster* cluster = cluster_manager_.getThreadLocalCluster(cluster_name);
  if (!cluster) {
    return envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound;
  }
  Http::AsyncClient::RequestOptions options;
  options.setTimeout(std::chrono::milliseconds(timeout_milliseconds));

  const uint64_t callout_id = getNextCalloutId();
  auto http_callout_callback = std::make_unique<DynamicModuleHttpFilterConfig::HttpCalloutCallback>(
      *this, callout_id, cluster->httpAsyncClient().dispatcher());
  DynamicModuleHttpFilterConfig::HttpCalloutCallback& callback = *http_callout_callback;

  auto request = cluster->httpAsyncClient().send(std::move(message), callback, options);
  if (!request) {
    return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
  }

  callback.request_ = request;
  http_callouts_.emplace(callout_id, std::move(http_callout_callback));
  *callout_id_out = callout_id;
  return envoy_dynamic_module_type_http_callout_init_result_Success;
}

void DynamicModuleHttpFilterConfig::HttpCalloutCallback::onSuccess(
    const Http::AsyncClient::Request&, Http::ResponseMessagePtr&& response) {
  DynamicModuleHttpFilterConfig& config = config_;
  const uint64_t callout_id = callout_id_;

  // Get the async client callback out of the map first to ensure it's cleaned up when this function
  // returns.
  auto it = config.http_callouts_.find(callout_id_);
  if (it == config.http_callouts_.end()) {
    return;
  }
  auto callback = std::move(it->second);
  config.http_callouts_.erase(it);

  if (!config.in_module_config_ || !config.on_http_filter_config_http_callout_done_) {
    return;
  }

  absl::InlinedVector<envoy_dynamic_module_type_envoy_http_header, 16> headers_vector;
  headers_vector.reserve(response->headers().size());
  response->headers().iterate([&headers_vector](
                                  const Http::HeaderEntry& header) -> Http::HeaderMap::Iterate {
    headers_vector.emplace_back(envoy_dynamic_module_type_envoy_http_header{
        const_cast<char*>(header.key().getStringView().data()), header.key().getStringView().size(),
        const_cast<char*>(header.value().getStringView().data()),
        header.value().getStringView().size()});
    return Http::HeaderMap::Iterate::Continue;
  });

  Envoy::Buffer::RawSliceVector body = response->body().getRawSlices(std::nullopt);
  config.on_http_filter_config_http_callout_done_(
      config.thisAsVoidPtr(), config.in_module_config_, callout_id,
      envoy_dynamic_module_type_http_callout_result_Success, headers_vector.data(),
      headers_vector.size(), reinterpret_cast<envoy_dynamic_module_type_envoy_buffer*>(body.data()),
      body.size());
}

void DynamicModuleHttpFilterConfig::HttpCalloutCallback::onFailure(
    const Http::AsyncClient::Request&, Http::AsyncClient::FailureReason reason) {
  DynamicModuleHttpFilterConfig& config = config_;
  const uint64_t callout_id = callout_id_;

  // Get the async client callback out of the map first to ensure it's cleaned up when this function
  // returns.
  auto it = config.http_callouts_.find(callout_id_);
  if (it == config.http_callouts_.end()) {
    return;
  }
  auto callback = std::move(it->second);
  config.http_callouts_.erase(it);

  if (!config.in_module_config_ || !config.on_http_filter_config_http_callout_done_) {
    return;
  }

  if (request_) {
    envoy_dynamic_module_type_http_callout_result result;
    switch (reason) {
    case Http::AsyncClient::FailureReason::Reset:
      result = envoy_dynamic_module_type_http_callout_result_Reset;
      break;
    case Http::AsyncClient::FailureReason::ExceedResponseBufferLimit:
      result = envoy_dynamic_module_type_http_callout_result_ExceedResponseBufferLimit;
      break;
    }
    // This can run inside a cluster manager update, so report it from a posted callback.
    dispatcher_.post([weak_config = config.weak_from_this(), callout_id, result]() {
      DynamicModuleHttpFilterConfigSharedPtr config = weak_config.lock();
      if (config == nullptr) {
        return;
      }
      config->on_http_filter_config_http_callout_done_(config->thisAsVoidPtr(),
                                                       config->in_module_config_, callout_id,
                                                       result, nullptr, 0, nullptr, 0);
    });
  }
}

envoy_dynamic_module_type_http_callout_init_result DynamicModuleHttpFilterConfig::startHttpStream(
    uint64_t* stream_id_out, absl::string_view cluster_name, Http::RequestMessagePtr&& message,
    bool end_stream, uint64_t timeout_milliseconds) {
  Upstream::ThreadLocalCluster* cluster = cluster_manager_.getThreadLocalCluster(cluster_name);
  if (cluster == nullptr) {
    return envoy_dynamic_module_type_http_callout_init_result_ClusterNotFound;
  }
  if (!message->headers().Path() || !message->headers().Method() || !message->headers().Host()) {
    return envoy_dynamic_module_type_http_callout_init_result_MissingRequiredHeaders;
  }

  const uint64_t callout_id = getNextCalloutId();
  auto callback = std::make_unique<DynamicModuleHttpFilterConfig::HttpStreamCalloutCallback>(
      *this, callout_id, cluster->httpAsyncClient().dispatcher());

  Http::AsyncClient::StreamOptions options;
  options.setTimeout(std::chrono::milliseconds(timeout_milliseconds));

  Http::AsyncClient::Stream* async_stream = cluster->httpAsyncClient().start(*callback, options);
  if (async_stream == nullptr) {
    return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
  }

  bool has_initial_body = message->body().length() > 0;
  if (has_initial_body) {
    async_stream->sendHeaders(message->headers(), false /* end_stream */);
    if (callback->cleaned_up_) {
      return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
    }
    async_stream->sendData(message->body(), end_stream);
    if (callback->cleaned_up_) {
      return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
    }
  } else {
    async_stream->sendHeaders(message->headers(), end_stream);
    if (callback->cleaned_up_) {
      return envoy_dynamic_module_type_http_callout_init_result_CannotCreateRequest;
    }
  }

  // If no any initial failure happened, we can add the callback to the map and return success.
  // The callback will be responsible for cleaning up the stream when it's done.
  callback->stream_ = async_stream;
  callback->request_message_ = std::move(message);
  http_stream_callouts_.emplace(callout_id, std::move(callback));
  *stream_id_out = callout_id;

  return envoy_dynamic_module_type_http_callout_init_result_Success;
}

void DynamicModuleHttpFilterConfig::resetHttpStream(uint64_t stream_id) {
  auto it = http_stream_callouts_.find(stream_id);
  if (it == http_stream_callouts_.end()) {
    return;
  }
  // Envoy reset the stream and has not reported it yet.
  if (it->second->stream_ == nullptr) {
    reportHttpStreamReset(stream_id);
    return;
  }
  it->second->reset_by_module_ = true;
  it->second->stream_->reset();
}

void DynamicModuleHttpFilterConfig::reportHttpStreamReset(uint64_t stream_id) {
  auto it = http_stream_callouts_.find(stream_id);
  if (it == http_stream_callouts_.end()) {
    return;
  }
  // Get the async client callback out of the map first to ensure it's cleaned up when this function
  // returns.
  auto callback = std::move(it->second);
  http_stream_callouts_.erase(it);

  if (in_module_config_ == nullptr || on_http_filter_config_http_stream_reset_ == nullptr) {
    return;
  }

  on_http_filter_config_http_stream_reset_(
      thisAsVoidPtr(), in_module_config_, stream_id,
      envoy_dynamic_module_type_http_stream_reset_reason_LocalReset);
}

bool DynamicModuleHttpFilterConfig::sendStreamData(uint64_t stream_id, Buffer::Instance& data,
                                                   bool end_stream) {
  auto it = http_stream_callouts_.find(stream_id);
  if (it == http_stream_callouts_.end()) {
    return false;
  }
  // Envoy reset the stream and reports it later, so the data is dropped.
  if (it->second->stream_ == nullptr) {
    return true;
  }
  it->second->stream_->sendData(data, end_stream);
  return true;
}

bool DynamicModuleHttpFilterConfig::sendStreamTrailers(uint64_t stream_id,
                                                       Http::RequestTrailerMapPtr trailers) {
  auto it = http_stream_callouts_.find(stream_id);
  if (it == http_stream_callouts_.end()) {
    return false;
  }
  // Envoy reset the stream and reports it later, so the trailers are dropped.
  if (it->second->stream_ == nullptr) {
    return true;
  }
  it->second->request_trailers_ = std::move(trailers);
  it->second->stream_->sendTrailers(*it->second->request_trailers_);
  return true;
}

void DynamicModuleHttpFilterConfig::HttpStreamCalloutCallback::onHeaders(
    Http::ResponseHeaderMapPtr&& headers, bool end_stream) {
  DynamicModuleHttpFilterConfig& config = config_;
  const uint64_t callout_id = callout_id_;

  // If stream_ is nullptr, that means the stream haven't completed the initialization or it have
  // been reset. In either way, ignore the response.
  if (config.in_module_config_ == nullptr ||
      config.on_http_filter_config_http_stream_headers_ == nullptr || stream_ == nullptr) {
    return;
  }

  absl::InlinedVector<envoy_dynamic_module_type_envoy_http_header, 16> headers_vector;
  headers_vector.reserve(headers->size());
  headers->iterate([&headers_vector](const Http::HeaderEntry& header) -> Http::HeaderMap::Iterate {
    headers_vector.emplace_back(envoy_dynamic_module_type_envoy_http_header{
        const_cast<char*>(header.key().getStringView().data()), header.key().getStringView().size(),
        const_cast<char*>(header.value().getStringView().data()),
        header.value().getStringView().size()});
    return Http::HeaderMap::Iterate::Continue;
  });

  config.on_http_filter_config_http_stream_headers_(
      config.thisAsVoidPtr(), config.in_module_config_, callout_id, headers_vector.data(),
      headers_vector.size(), end_stream);
}

void DynamicModuleHttpFilterConfig::HttpStreamCalloutCallback::onData(Buffer::Instance& data,
                                                                      bool end_stream) {
  DynamicModuleHttpFilterConfig& config = config_;
  const uint64_t callout_id = callout_id_;

  // If stream_ is nullptr, that means the stream haven't completed the initialization or it have
  // been reset. In either way, ignore the response.
  if (config.in_module_config_ == nullptr ||
      config.on_http_filter_config_http_stream_data_ == nullptr || stream_ == nullptr) {
    return;
  }

  const uint64_t length = data.length();
  if (length > 0 || end_stream) {
    std::vector<envoy_dynamic_module_type_envoy_buffer> buffers;
    const auto& slices = data.getRawSlices();
    buffers.reserve(slices.size());
    for (const auto& slice : slices) {
      buffers.push_back({static_cast<char*>(slice.mem_), slice.len_});
    }
    config.on_http_filter_config_http_stream_data_(config.thisAsVoidPtr(), config.in_module_config_,
                                                   callout_id, buffers.data(), buffers.size(),
                                                   end_stream);
  }
}

void DynamicModuleHttpFilterConfig::HttpStreamCalloutCallback::onTrailers(
    Http::ResponseTrailerMapPtr&& trailers) {
  DynamicModuleHttpFilterConfig& config = config_;
  const uint64_t callout_id = callout_id_;

  // If stream_ is nullptr, that means the stream haven't completed the initialization or it have
  // been reset. In either way, ignore the response.
  if (config.in_module_config_ == nullptr ||
      config.on_http_filter_config_http_stream_trailers_ == nullptr || stream_ == nullptr) {
    return;
  }

  absl::InlinedVector<envoy_dynamic_module_type_envoy_http_header, 16> trailers_vector;
  trailers_vector.reserve(trailers->size());
  trailers->iterate([&trailers_vector](
                        const Http::HeaderEntry& header) -> Http::HeaderMap::Iterate {
    trailers_vector.emplace_back(envoy_dynamic_module_type_envoy_http_header{
        const_cast<char*>(header.key().getStringView().data()), header.key().getStringView().size(),
        const_cast<char*>(header.value().getStringView().data()),
        header.value().getStringView().size()});
    return Http::HeaderMap::Iterate::Continue;
  });

  config.on_http_filter_config_http_stream_trailers_(
      config.thisAsVoidPtr(), config.in_module_config_, callout_id, trailers_vector.data(),
      trailers_vector.size());
}

void DynamicModuleHttpFilterConfig::HttpStreamCalloutCallback::onComplete() {
  if (cleaned_up_) {
    return;
  }
  cleaned_up_ = true;

  DynamicModuleHttpFilterConfig& config = config_;
  const uint64_t callout_id = callout_id_;

  // Get the async client callback out of the map first to ensure it's cleaned up when this function
  // returns.
  auto it = config.http_stream_callouts_.find(callout_id);
  if (it == config.http_stream_callouts_.end()) {
    return;
  }
  auto callback = std::move(it->second);
  config.http_stream_callouts_.erase(it);

  // Any in map callback must have a non-null stream_.
  ASSERT(stream_ != nullptr);
  stream_ = nullptr;

  if (config.in_module_config_ == nullptr ||
      config.on_http_filter_config_http_stream_complete_ == nullptr) {
    return;
  }

  config.on_http_filter_config_http_stream_complete_(config.thisAsVoidPtr(),
                                                     config.in_module_config_, callout_id);
}

void DynamicModuleHttpFilterConfig::HttpStreamCalloutCallback::onReset() {
  if (cleaned_up_) {
    return;
  }
  cleaned_up_ = true;

  DynamicModuleHttpFilterConfig& config = config_;
  const uint64_t callout_id = callout_id_;

  if (!config.http_stream_callouts_.contains(callout_id)) {
    return;
  }

  // Any in map callback must have a non-null stream_.
  ASSERT(stream_ != nullptr);
  stream_ = nullptr;

  // The module hears about a reset that it requested before its call returns.
  if (reset_by_module_) {
    config.reportHttpStreamReset(callout_id);
    return;
  }

  // This can run inside a cluster manager update, so report it from a posted callback. Until then
  // the stream stays in the map, so that a reset by the module still reaches it inline.
  dispatcher_.post([weak_config = config.weak_from_this(), callout_id]() {
    DynamicModuleHttpFilterConfigSharedPtr config = weak_config.lock();
    if (config != nullptr) {
      config->reportHttpStreamReset(callout_id);
    }
  });
}

} // namespace HttpFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
