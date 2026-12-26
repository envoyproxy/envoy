#include "source/extensions/config_subscription/grpc/xds_mux/grpc_mux_impl.h"

#include <memory>
#include <type_traits>

#include "envoy/common/exception.h"
#include "envoy/config/endpoint/v3/endpoint.pb.h"
#include "envoy/service/discovery/v3/discovery.pb.h"

#include "source/common/common/assert.h"
#include "source/common/common/backoff_strategy.h"
#include "source/common/common/macros.h"
#include "source/common/config/dependent_type_urls.h"
#include "source/common/config/resource_name.h"
#include "source/common/config/utility.h"
#include "source/common/config/xds_context_params.h"
#include "source/common/config/xds_resource.h"
#include "source/common/memory/utils.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/singleton/threadsafe_singleton.h"
#include "source/extensions/config_subscription/grpc/eds_resources_cache_impl.h"
#include "source/extensions/config_subscription/grpc/grpc_mux_context.h"

#include "absl/container/flat_hash_set.h"

namespace Envoy {
namespace Config {
namespace XdsMux {

namespace {
class AllMuxesState {
public:
  void insert(ShutdownableMux* mux) { muxes_.insert(mux); }

  void erase(ShutdownableMux* mux) { muxes_.erase(mux); }

  void shutdownAll() {
    for (auto& mux : muxes_) {
      mux->shutdown();
    }
  }

private:
  absl::flat_hash_set<ShutdownableMux*> muxes_;
};
using AllMuxes = ThreadSafeSingleton<AllMuxesState>;

const absl::flat_hash_set<std::string>& wildcardInterest() {
  CONSTRUCT_ON_FIRST_USE(absl::flat_hash_set<std::string>, {std::string(Wildcard)});
}
} // namespace

template <class S, class F, class RQ, class RS>
GrpcMuxImpl<S, F, RQ, RS>::GrpcMuxImpl(std::unique_ptr<F> subscription_state_factory,
                                       GrpcMuxContext& grpc_mux_context)
    : dispatcher_(grpc_mux_context.dispatcher_),
      grpc_stream_(createGrpcStreamObject(std::move(grpc_mux_context.async_client_),
                                          std::move(grpc_mux_context.failover_async_client_),
                                          grpc_mux_context.service_method_, grpc_mux_context.scope_,
                                          std::move(grpc_mux_context.backoff_strategy_),
                                          grpc_mux_context.rate_limit_settings_)),
      subscription_state_factory_(std::move(subscription_state_factory)),
      explicit_wildcard_interest_(
          Runtime::runtimeFeatureEnabled("envoy.restart_features.xds_explicit_wildcard_interest")),
      skip_subsequent_node_(grpc_mux_context.skip_subsequent_node_),
      local_info_(grpc_mux_context.local_info_),
      dynamic_update_callback_handle_(
          grpc_mux_context.local_info_.contextProvider().addDynamicContextUpdateCallback(
              [this](absl::string_view resource_type_url) {
                onDynamicContextUpdate(resource_type_url);
                return absl::OkStatus();
              })),
      config_validators_(std::move(grpc_mux_context.config_validators_)),
      xds_config_tracker_(grpc_mux_context.xds_config_tracker_),
      xds_resources_delegate_(grpc_mux_context.xds_resources_delegate_),
      eds_resources_cache_(std::move(grpc_mux_context.eds_resources_cache_)),
      target_xds_authority_(grpc_mux_context.target_xds_authority_),
      load_stats_reporter_factory_(grpc_mux_context.load_stats_reporter_factory_) {
  THROW_IF_NOT_OK(Config::Utility::checkLocalInfo("ads", grpc_mux_context.local_info_));
  AllMuxes::get().insert(this);
}

template <class S, class F, class RQ, class RS>
std::unique_ptr<GrpcStreamInterface<RQ, RS>> GrpcMuxImpl<S, F, RQ, RS>::createGrpcStreamObject(
    Grpc::RawAsyncClientSharedPtr&& async_client,
    Grpc::RawAsyncClientSharedPtr&& failover_async_client,
    const Protobuf::MethodDescriptor& service_method, Stats::Scope& scope,
    BackOffStrategyPtr&& backoff_strategy, const RateLimitSettings& rate_limit_settings) {
  if (Runtime::runtimeFeatureEnabled("envoy.restart_features.xds_failover_support")) {
    return std::make_unique<GrpcMuxFailover<RQ, RS>>(
        /*primary_stream_creator=*/
        [&async_client, &service_method, &dispatcher = dispatcher_, &scope, &backoff_strategy,
         &rate_limit_settings](
            GrpcStreamCallbacks<RS>* callbacks) -> GrpcStreamInterfacePtr<RQ, RS> {
          return std::make_unique<GrpcStream<RQ, RS>>(
              callbacks, std::move(async_client), service_method, dispatcher, scope,
              std::move(backoff_strategy), rate_limit_settings,
              GrpcStream<RQ, RS>::ConnectedStateValue::FirstEntry);
        },
        /*failover_stream_creator=*/
        failover_async_client
            ? std::make_optional(
                  [&failover_async_client, &service_method, &dispatcher = dispatcher_, &scope,
                   &rate_limit_settings](
                      GrpcStreamCallbacks<RS>* callbacks) -> GrpcStreamInterfacePtr<RQ, RS> {
                    return std::make_unique<GrpcStream<RQ, RS>>(
                        callbacks, std::move(failover_async_client), service_method, dispatcher,
                        scope,
                        // TODO(adisuissa): the backoff strategy for the failover should
                        // be the same as the primary source.
                        std::make_unique<FixedBackOffStrategy>(
                            GrpcMuxFailover<RQ, RS>::DefaultFailoverBackoffMilliseconds),
                        rate_limit_settings, GrpcStream<RQ, RS>::ConnectedStateValue::SecondEntry);
                  })
            : std::nullopt,
        /*grpc_mux_callbacks=*/*this,
        /*dispatch=*/dispatcher_);
  }
  return std::make_unique<GrpcStream<RQ, RS>>(this, std::move(async_client), service_method,
                                              dispatcher_, scope, std::move(backoff_strategy),
                                              rate_limit_settings,
                                              GrpcStream<RQ, RS>::ConnectedStateValue::FirstEntry);
}

template <class S, class F, class RQ, class RS> GrpcMuxImpl<S, F, RQ, RS>::~GrpcMuxImpl() {
  AllMuxes::get().erase(this);
}

template <class S, class F, class RQ, class RS> void GrpcMuxImpl<S, F, RQ, RS>::shutdownAll() {
  AllMuxes::get().shutdownAll();
}

template <class S, class F, class RQ, class RS>
void GrpcMuxImpl<S, F, RQ, RS>::onDynamicContextUpdate(absl::string_view resource_type_url) {
  ENVOY_LOG(debug, "GrpcMuxImpl::onDynamicContextUpdate for {}", resource_type_url);
  auto sub = subscriptions_.find(resource_type_url);
  if (sub == subscriptions_.end()) {
    return;
  }
  sub->second->setDynamicContextChanged();
  trySendDiscoveryRequests();
}

template <class S, class F, class RQ, class RS>
Config::GrpcMuxWatchPtr GrpcMuxImpl<S, F, RQ, RS>::addWatch(
    const std::string& type_url, const absl::flat_hash_set<std::string>& resources,
    SubscriptionCallbacks& callbacks, OpaqueResourceDecoderSharedPtr resource_decoder,
    const SubscriptionOptions& options) {
  auto watch_map = watch_maps_.find(type_url);
  if (watch_map == watch_maps_.end()) {
    // Resource cache is only used for EDS resources.
    EdsResourcesCacheOptRef resources_cache{std::nullopt};
    if (eds_resources_cache_ &&
        (type_url == Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>())) {
      resources_cache = makeOptRefFromPtr(eds_resources_cache_.get());
    }

    // We don't yet have a subscription for type_url! Make one!
    watch_map = watch_maps_
                    .emplace(type_url, std::make_unique<WatchMap>(
                                           type_url, config_validators_.get(), resources_cache,
                                           dispatcher_, std::is_same_v<S, DeltaSubscriptionState>))
                    .first;
    subscriptions_.emplace(type_url, subscription_state_factory_->makeSubscriptionState(
                                         type_url, *watch_maps_[type_url], resource_decoder,
                                         explicit_wildcard_interest_, xds_config_tracker_,
                                         xds_resources_delegate_, target_xds_authority_));
    subscription_ordering_.emplace_back(type_url);
  }

  Watch* watch = watch_map->second->addWatch(callbacks, *resource_decoder);
  // updateWatch() queues a discovery request if any of 'resources' are not yet subscribed.
  updateWatch(type_url, watch, resources, options);
  return std::make_unique<WatchImpl>(type_url, watch, *this, options);
}

// Updates the list of resource names watched by the given watch. If an added name is new across
// the whole subscription, or if a removed name has no other watch interested in it, then the
// subscription will enqueue and attempt to send an appropriate discovery request.
template <class S, class F, class RQ, class RS>
absl::flat_hash_set<std::string>
GrpcMuxImpl<S, F, RQ, RS>::effectiveResources(const absl::flat_hash_set<std::string>& resources,
                                              const SubscriptionOptions& options) {
  // We need to prepare xdstp:// resources for the transport, by normalizing and adding any extra
  // context parameters.
  absl::flat_hash_set<std::string> effective_resources;
  for (const auto& resource : resources) {
    if (XdsResourceIdentifier::hasXdsTpScheme(resource)) {
      auto xdstp_resource_or_error = XdsResourceIdentifier::decodeUrn(resource);
      THROW_IF_NOT_OK_REF(xdstp_resource_or_error.status());
      auto xdstp_resource = xdstp_resource_or_error.value();
      if (options.add_xdstp_node_context_params_) {
        const auto context = XdsContextParams::encodeResource(
            local_info_.contextProvider().nodeContext(), xdstp_resource.context(), {}, {});
        xdstp_resource.mutable_context()->CopyFrom(context);
      }
      XdsResourceIdentifier::EncodeOptions encode_options;
      encode_options.sort_context_params_ = true;
      effective_resources.insert(XdsResourceIdentifier::encodeUrn(xdstp_resource, encode_options));
    } else {
      effective_resources.insert(resource);
    }
  }
  return effective_resources;
}

template <class S, class F, class RQ, class RS>
void GrpcMuxImpl<S, F, RQ, RS>::updateWatch(const std::string& type_url, Watch* watch,
                                            const absl::flat_hash_set<std::string>& resources,
                                            const SubscriptionOptions& options) {
  // An empty set of names asks for every resource of the type. It is tracked as an explicit
  // wildcard, so that the watch map and the subscription state count it like any other name instead
  // of inferring it from an empty interest. The subscription state still sends a lone wildcard in
  // the legacy form (no names) where that is equivalent.
  if (resources.empty() && explicit_wildcard_interest_) {
    setWatchInterest(type_url, watch, wildcardInterest());
    return;
  }
  setWatchInterest(type_url, watch, effectiveResources(resources, options));
}

template <class S, class F, class RQ, class RS>
void GrpcMuxImpl<S, F, RQ, RS>::setWatchInterest(
    const std::string& type_url, Watch* watch,
    const absl::flat_hash_set<std::string>& effective_resources) {
  ENVOY_LOG(debug, "GrpcMuxImpl::updateWatch for {}", type_url);
  ASSERT(watch != nullptr);
  auto& sub = subscriptionStateFor(type_url);
  WatchMap& watch_map = watchMapFor(type_url);

  auto added_removed = watch_map.updateWatchInterest(watch, effective_resources);
  notifyResourcesUnsubscribed(type_url, added_removed.removed_);
  sub.updateSubscriptionInterest(added_removed.added_, added_removed.removed_);

  // Tell the server about our change in interest, if any.
  if (sub.subscriptionUpdatePending()) {
    trySendDiscoveryRequests();
  }
}

template <class S, class F, class RQ, class RS>
void GrpcMuxImpl<S, F, RQ, RS>::updateWatch(
    const std::string& type_url, Watch* watch,
    const absl::flat_hash_set<std::string>& resources_to_add,
    const absl::flat_hash_set<std::string>& resources_to_remove,
    const SubscriptionOptions& options) {
  ASSERT(watch != nullptr);
  auto& sub = subscriptionStateFor(type_url);
  // Additionally update the watch-map routing, then subscribe/unsubscribe to whatever changed
  // across the whole subscription. This keeps the watch map and the subscription consistent.
  auto added_removed = watchMapFor(type_url).updateWatchInterest(
      watch, effectiveResources(resources_to_add, options),
      effectiveResources(resources_to_remove, options));
  notifyResourcesUnsubscribed(type_url, added_removed.removed_);
  sub.updateSubscriptionInterest(added_removed.added_, added_removed.removed_);
  if (sub.subscriptionUpdatePending()) {
    trySendDiscoveryRequests();
  }
}

template <class S, class F, class RQ, class RS>
void GrpcMuxImpl<S, F, RQ, RS>::notifyResourcesUnsubscribed(
    const std::string& type_url, const absl::flat_hash_set<std::string>& removed) {
  if (!xds_config_tracker_.has_value() || removed.empty() || !xds_config_tracker_->enabled()) {
    return;
  }
  ENVOY_LOG(debug, "GrpcMuxImpl::updateWatch calling onResourceUnsubscribed for {} resources",
            removed.size());
  for (absl::string_view resource : removed) {
    // The wildcard is not a resource; the tracker is only told about named resources.
    if (resource == Wildcard) {
      continue;
    }
    xds_config_tracker_->onResourceUnsubscribed(type_url, resource);
  }
}

template <class S, class F, class RQ, class RS>
void GrpcMuxImpl<S, F, RQ, RS>::accept(const std::string& type_url, Watch* watch,
                                       const absl::flat_hash_set<std::string>& patterns) {
  ASSERT(watch != nullptr);
  // Glob interest affects routing only; the subscription sent to the server is left untouched.
  watchMapFor(type_url).accept(watch, patterns);
}

template <class S, class F, class RQ, class RS>
void GrpcMuxImpl<S, F, RQ, RS>::removeWatch(const std::string& type_url, Watch* watch) {
  // Drops every name of the watch, including the wildcard, unlike updateWatch() with no names.
  setWatchInterest(type_url, watch, {});
  WatchMap& watch_map = watchMapFor(type_url);
  watch_map.removeWatch(watch);
  if (!watch_map.hasWatches()) {
    subscriptionStateFor(type_url).onAllWatchesRemoved();
  }
}

template <class S, class F, class RQ, class RS>
ScopedResume GrpcMuxImpl<S, F, RQ, RS>::pause(const std::string& type_url) {
  return pause(std::vector<std::string>{type_url});
}

template <class S, class F, class RQ, class RS>
ScopedResume GrpcMuxImpl<S, F, RQ, RS>::pause(const std::vector<std::string> type_urls) {
  for (const auto& type_url : type_urls) {
    pausable_ack_queue_.pause(type_url);
  }

  return std::make_unique<Cleanup>([this, type_urls]() {
    for (const auto& type_url : type_urls) {
      pausable_ack_queue_.resume(type_url);
      trySendDiscoveryRequests();
    }
  });
}

template <class S, class F, class RQ, class RS>
absl::Status GrpcMuxImpl<S, F, RQ, RS>::updateMuxSource(
    Grpc::RawAsyncClientSharedPtr&& primary_async_client,
    Grpc::RawAsyncClientSharedPtr&& failover_async_client, Stats::Scope& scope,
    BackOffStrategyPtr&& backoff_strategy,
    const envoy::config::core::v3::ApiConfigSource& ads_config_source,
    std::function<std::unique_ptr<Upstream::LoadStatsReporter>()> load_stats_reporter_factory) {
  // Process the rate limit settings.
  absl::StatusOr<RateLimitSettings> rate_limit_settings_or_error =
      Utility::parseRateLimitSettings(ads_config_source);
  RETURN_IF_NOT_OK_REF(rate_limit_settings_or_error.status());

  const Protobuf::MethodDescriptor& service_method =
      *Protobuf::DescriptorPool::generated_pool()->FindMethodByName(methodName());

  // Disconnect from current xDS servers.
  ENVOY_LOG_MISC(info, "Replacing the xDS gRPC mux source");
  grpc_stream_->closeStream();
  grpc_stream_ = createGrpcStreamObject(std::move(primary_async_client),
                                        std::move(failover_async_client), service_method, scope,
                                        std::move(backoff_strategy), *rate_limit_settings_or_error);

  load_stats_reporter_factory_ = std::move(load_stats_reporter_factory);
  if (lrs_server_ != nullptr) {
    lrs_server_.reset();
    maybeCreateLoadStatsReporter();
  }

  // No need to update the config_validators_ as they may contain some state
  // that needs to be kept across different GrpcMux objects.

  // Update the watch map's config validators.
  for (auto& [type_url, watch_map] : watch_maps_) {
    watch_map->setConfigValidators(config_validators_.get());
  }

  // Start the subscriptions over the grpc_stream.
  grpc_stream_->establishNewStream();

  return absl::OkStatus();
}

template <class S, class F, class RQ, class RS>
void GrpcMuxImpl<S, F, RQ, RS>::sendGrpcMessage(RQ& msg_proto, S& sub_state) {
  if (sub_state.dynamicContextChanged() || !anyRequestSentYetInCurrentStream() ||
      !skipSubsequentNode()) {
    msg_proto.mutable_node()->CopyFrom(localInfo().node());
  }
  sendMessage(msg_proto);
  setAnyRequestSentYetInCurrentStream(true);
  sub_state.clearDynamicContextChanged();
}

template <class S, class F, class RQ, class RS>
void GrpcMuxImpl<S, F, RQ, RS>::genericHandleResponse(const std::string& type_url,
                                                      RS& response_proto,
                                                      ControlPlaneStats& control_plane_stats) {
  auto sub = subscriptions_.find(type_url);
  if (sub == subscriptions_.end()) {
    ENVOY_LOG(warn,
              "The server sent an xDS response proto with type_url {}, which we have "
              "not subscribed to. Ignoring.",
              type_url);
    return;
  }

  if (response_proto.has_control_plane()) {
    control_plane_stats.identifier_.set(response_proto.control_plane().identifier());

    if (response_proto.control_plane().identifier() != sub->second->controlPlaneIdentifier()) {
      sub->second->setControlPlaneIdentifier(response_proto.control_plane().identifier());
      ENVOY_LOG(debug, "Receiving gRPC updates for {} from {}", response_proto.type_url(),
                sub->second->controlPlaneIdentifier());
    }
  }

  // Watch callbacks may add a type, which invalidates `sub`; the state itself stays put.
  S& sub_state = *sub->second;
  UpdateAck ack = [&]() {
    ScopedResume resume_dependent_type_urls = pause(Config::dependentTypeUrls(type_url));
    return sub_state.handleResponse(response_proto);
  }();

  pausable_ack_queue_.push(std::move(ack));
  if (!watchMapFor(type_url).hasWatches()) {
    // The last watch may have gone during this update, or before the response arrived.
    sub_state.onAllWatchesRemoved();
  }
  trySendDiscoveryRequests();
  Memory::Utils::tryShrinkHeap();
}

template <class S, class F, class RQ, class RS> void GrpcMuxImpl<S, F, RQ, RS>::start() {
  ASSERT(!started_);
  if (started_) {
    return;
  }
  started_ = true;
  ENVOY_LOG(debug, "GrpcMuxImpl now trying to establish a stream");
  grpc_stream_->establishNewStream();
}

template <class S, class F, class RQ, class RS>
void GrpcMuxImpl<S, F, RQ, RS>::handleEstablishedStream() {
  ENVOY_LOG(debug, "GrpcMuxImpl stream successfully established");
  for (auto& [type_url, subscription_state] : subscriptions_) {
    subscription_state->markStreamFresh(should_send_initial_resource_versions_);
  }
  setAnyRequestSentYetInCurrentStream(false);
  maybeUpdateQueueSizeStat(0);
  pausable_ack_queue_.clear();
  trySendDiscoveryRequests();
}

template <class S, class F, class RQ, class RS>
void GrpcMuxImpl<S, F, RQ, RS>::handleStreamEstablishmentFailure(
    bool next_attempt_may_send_initial_resource_version) {
  ENVOY_LOG(debug, "GrpcMuxImpl stream failed to establish");
  // If this happens while Envoy is still initializing, the onConfigUpdateFailed() we ultimately
  // call on CDS will cause LDS to start up, which adds to subscriptions_ here. So, to avoid a
  // crash, the iteration needs to dance around a little: collect pointers to all
  // SubscriptionStates, call on all those pointers we haven't yet called on, repeat if there are
  // now more SubscriptionStates.
  absl::flat_hash_map<std::string, S*> all_subscribed;
  absl::flat_hash_map<std::string, S*> already_called;
  do {
    for (auto& [type_url, subscription_state] : subscriptions_) {
      all_subscribed[type_url] = subscription_state.get();
    }
    for (auto& sub : all_subscribed) {
      if (already_called.insert(sub).second) { // insert succeeded ==> not already called
        sub.second->handleEstablishmentFailure();
      }
    }
  } while (all_subscribed.size() != subscriptions_.size());
  should_send_initial_resource_versions_ = next_attempt_may_send_initial_resource_version;
}

template <class S, class F, class RQ, class RS>
S& GrpcMuxImpl<S, F, RQ, RS>::subscriptionStateFor(const std::string& type_url) {
  auto sub = subscriptions_.find(type_url);
  RELEASE_ASSERT(sub != subscriptions_.end(),
                 fmt::format("Tried to look up SubscriptionState for non-existent subscription {}.",
                             type_url));
  return *sub->second;
}

template <class S, class F, class RQ, class RS>
WatchMap& GrpcMuxImpl<S, F, RQ, RS>::watchMapFor(const std::string& type_url) {
  auto watch_map = watch_maps_.find(type_url);
  RELEASE_ASSERT(
      watch_map != watch_maps_.end(),
      fmt::format("Tried to look up WatchMap for non-existent subscription {}.", type_url));
  return *watch_map->second;
}

template <class S, class F, class RQ, class RS>
void GrpcMuxImpl<S, F, RQ, RS>::trySendDiscoveryRequests() {
  if (shutdown_) {
    return;
  }

  while (true) {
    // Do any of our subscriptions even want to send a request?
    std::optional<std::string> request_type_if_any = whoWantsToSendDiscoveryRequest();
    if (!request_type_if_any.has_value()) {
      break;
    }
    // If so, which one (by type_url)?
    std::string next_request_type_url = request_type_if_any.value();
    auto& sub = subscriptionStateFor(next_request_type_url);
    ENVOY_LOG(debug, "GrpcMuxImpl wants to send discovery request for {}", next_request_type_url);
    // Try again later if paused/rate limited/stream down.
    if (!canSendDiscoveryRequest(next_request_type_url)) {
      break;
    }
    std::unique_ptr<RQ> request;
    // Get our subscription state to generate the appropriate discovery request, and send.
    if (!pausable_ack_queue_.empty()) {
      // Because ACKs take precedence over plain requests, if there is anything in the queue, it's
      // safe to assume it's of the type_url that we're wanting to send.
      //
      // getNextRequestWithAck() returns a raw unowned pointer, which sendGrpcMessage deletes.
      request = sub.getNextRequestWithAck(pausable_ack_queue_.popFront());
      ENVOY_LOG(debug, "GrpcMuxImpl sent ACK discovery request for {}", next_request_type_url);
    } else {
      // Returns a raw unowned pointer, which sendGrpcMessage deletes.
      request = sub.getNextRequestAckless();
      ENVOY_LOG(debug, "GrpcMuxImpl sent non-ACK discovery request for {}", next_request_type_url);
    }
    ENVOY_LOG(debug, "GrpcMuxImpl skip_subsequent_node: {}", skipSubsequentNode());
    sendGrpcMessage(*request, sub);
  }
  maybeUpdateQueueSizeStat(pausable_ack_queue_.size());
}

// Checks whether external conditions allow sending a discovery request. (Does not check
// whether we *want* to send a discovery request).
template <class S, class F, class RQ, class RS>
bool GrpcMuxImpl<S, F, RQ, RS>::canSendDiscoveryRequest(const std::string& type_url) {
  RELEASE_ASSERT(
      !pausable_ack_queue_.paused(type_url),
      fmt::format("canSendDiscoveryRequest() called on paused type_url {}. Pausedness is "
                  "supposed to be filtered out by whoWantsToSendDiscoveryRequest(). ",
                  type_url));

  if (!grpcStreamAvailable()) {
    ENVOY_LOG(trace, "No stream available to send a discovery request for {}.", type_url);
    return false;
  } else if (!rateLimitAllowsDrain()) {
    ENVOY_LOG(trace, "{} discovery request hit rate limit; will try later.", type_url);
    return false;
  }
  return true;
}

// Checks whether we have something to say in a discovery request, which can be an ACK and/or
// a subscription update. (Does not check whether we *can* send that discovery request).
// Returns the type_url we should send the discovery request for (if any).
// First, prioritizes ACKs over non-ACK subscription interest updates.
// Then, prioritizes non-ACK updates in the order the various types
// of subscriptions were activated.
template <class S, class F, class RQ, class RS>
std::optional<std::string> GrpcMuxImpl<S, F, RQ, RS>::whoWantsToSendDiscoveryRequest() {
  // All ACKs are sent before plain updates. trySendDiscoveryRequests() relies on this. So, choose
  // type_url from pausable_ack_queue_ if possible, before looking at pending updates.
  if (!pausable_ack_queue_.empty()) {
    return pausable_ack_queue_.front().type_url_;
  }
  // If we're looking to send multiple non-ACK requests, send them in the order that their
  // subscriptions were initiated.
  for (const auto& sub_type : subscription_ordering_) {
    auto& sub = subscriptionStateFor(sub_type);
    if (sub.subscriptionUpdatePending() && !pausable_ack_queue_.paused(sub_type)) {
      return sub_type;
    }
  }
  return std::nullopt;
}

template class GrpcMuxImpl<DeltaSubscriptionState, DeltaSubscriptionStateFactory,
                           envoy::service::discovery::v3::DeltaDiscoveryRequest,
                           envoy::service::discovery::v3::DeltaDiscoveryResponse>;
template class GrpcMuxImpl<SotwSubscriptionState, SotwSubscriptionStateFactory,
                           envoy::service::discovery::v3::DiscoveryRequest,
                           envoy::service::discovery::v3::DiscoveryResponse>;

// Delta- and SotW-specific concrete subclasses:
GrpcMuxDelta::GrpcMuxDelta(GrpcMuxContext& grpc_mux_context)
    : GrpcMuxImpl(std::make_unique<DeltaSubscriptionStateFactory>(grpc_mux_context.dispatcher_),
                  grpc_mux_context) {}

GrpcMuxSotw::GrpcMuxSotw(GrpcMuxContext& grpc_mux_context)
    : GrpcMuxImpl(std::make_unique<SotwSubscriptionStateFactory>(
                      grpc_mux_context.dispatcher_, grpc_mux_context.scope_,
                      grpc_mux_context.reuse_unchanged_resources_),
                  grpc_mux_context) {}

Config::GrpcMuxWatchPtr NullGrpcMuxImpl::addWatch(const std::string&,
                                                  const absl::flat_hash_set<std::string>&,
                                                  SubscriptionCallbacks&,
                                                  OpaqueResourceDecoderSharedPtr,
                                                  const SubscriptionOptions&) {
  throwEnvoyExceptionOrPanic("ADS must be configured to support an ADS config source");
}

template <class S, class F, class RQ, class RS>
Upstream::LoadStatsReporter* GrpcMuxImpl<S, F, RQ, RS>::maybeCreateLoadStatsReporter() {
  if (!lrs_server_ && load_stats_reporter_factory_ &&
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.enable_lrs_server_self_ads")) {
    ENVOY_LOG(info, "Creating self-hosted LRS reporter for xDS-gRPC-Mux (target-authority: {})",
              target_xds_authority_);
    lrs_server_ = load_stats_reporter_factory_();
    if (!lrs_server_) {
      ENVOY_LOG(warn,
                "Failed to create self-hosted LRS reporter, not using an xDS-based LRS server");
      return nullptr;
    }
    ENVOY_LOG(
        debug,
        "Successfully created self-hosted LRS reporter for xDS-gRPC-Mux (target-authority: {})",
        target_xds_authority_);
  }
  return lrs_server_.get();
}

template <class S, class F, class RQ, class RS>
Upstream::LoadStatsReporter* GrpcMuxImpl<S, F, RQ, RS>::loadStatsReporter() const {
  return lrs_server_.get();
}

class DeltaGrpcMuxFactory : public MuxFactory {
public:
  std::string name() const override { return "envoy.config_mux.delta_grpc_mux_factory"; }
  void shutdownAll() override { return GrpcMuxDelta::shutdownAll(); }
  std::shared_ptr<GrpcMux>
  create(Grpc::RawAsyncClientSharedPtr&& async_client,
         Grpc::RawAsyncClientSharedPtr&& failover_async_client, Event::Dispatcher& dispatcher,
         Random::RandomGenerator&, Stats::Scope& scope,
         const envoy::config::core::v3::ApiConfigSource& ads_config,
         const LocalInfo::LocalInfo& local_info, CustomConfigValidatorsPtr&& config_validators,
         BackOffStrategyPtr&& backoff_strategy, XdsConfigTrackerOptRef xds_config_tracker,
         XdsResourcesDelegateOptRef,
         std::function<std::unique_ptr<Upstream::LoadStatsReporter>()> load_stats_reporter_factory)
      override {
    absl::StatusOr<RateLimitSettings> rate_limit_settings_or_error =
        Utility::parseRateLimitSettings(ads_config);
    THROW_IF_NOT_OK_REF(rate_limit_settings_or_error.status());
    GrpcMuxContext grpc_mux_context{
        /*async_client_=*/std::move(async_client),
        /*failover_async_client=*/std::move(failover_async_client),
        /*dispatcher_=*/dispatcher,
        /*service_method_=*/
        *Protobuf::DescriptorPool::generated_pool()->FindMethodByName(
            "envoy.service.discovery.v3.AggregatedDiscoveryService.DeltaAggregatedResources"),
        /*local_info_=*/local_info,
        /*rate_limit_settings_=*/rate_limit_settings_or_error.value(),
        /*scope_=*/scope,
        /*config_validators_=*/std::move(config_validators),
        /*xds_resources_delegate_=*/std::nullopt,
        /*xds_config_tracker_=*/xds_config_tracker,
        /*backoff_strategy_=*/std::move(backoff_strategy),
        /*target_xds_authority_=*/"",
        /*eds_resources_cache_=*/std::make_unique<EdsResourcesCacheImpl>(dispatcher),
        /*skip_subsequent_node_=*/ads_config.set_node_on_first_message_only(),
        /*load_stats_reporter_factory_=*/load_stats_reporter_factory};
    return std::make_shared<GrpcMuxDelta>(grpc_mux_context);
  }
};

class SotwGrpcMuxFactory : public MuxFactory {
public:
  std::string name() const override { return "envoy.config_mux.sotw_grpc_mux_factory"; }
  void shutdownAll() override { return GrpcMuxSotw::shutdownAll(); }
  std::shared_ptr<GrpcMux>
  create(Grpc::RawAsyncClientSharedPtr&& async_client,
         Grpc::RawAsyncClientSharedPtr&& failover_async_client, Event::Dispatcher& dispatcher,
         Random::RandomGenerator&, Stats::Scope& scope,
         const envoy::config::core::v3::ApiConfigSource& ads_config,
         const LocalInfo::LocalInfo& local_info, CustomConfigValidatorsPtr&& config_validators,
         BackOffStrategyPtr&& backoff_strategy, XdsConfigTrackerOptRef xds_config_tracker,
         XdsResourcesDelegateOptRef,
         std::function<std::unique_ptr<Upstream::LoadStatsReporter>()> load_stats_reporter_factory)
      override {
    absl::StatusOr<RateLimitSettings> rate_limit_settings_or_error =
        Utility::parseRateLimitSettings(ads_config);
    THROW_IF_NOT_OK_REF(rate_limit_settings_or_error.status());
    GrpcMuxContext grpc_mux_context{
        /*async_client_=*/std::move(async_client),
        /*failover_async_client_=*/std::move(failover_async_client),
        /*dispatcher_=*/dispatcher,
        /*service_method_=*/
        *Protobuf::DescriptorPool::generated_pool()->FindMethodByName(
            "envoy.service.discovery.v3.AggregatedDiscoveryService.StreamAggregatedResources"),
        /*local_info_=*/local_info,
        /*rate_limit_settings_=*/rate_limit_settings_or_error.value(),
        /*scope_=*/scope,
        /*config_validators_=*/std::move(config_validators),
        /*xds_resources_delegate_=*/std::nullopt,
        /*xds_config_tracker_=*/xds_config_tracker,
        /*backoff_strategy_=*/std::move(backoff_strategy),
        /*target_xds_authority_=*/"",
        /*eds_resources_cache_=*/std::make_unique<EdsResourcesCacheImpl>(dispatcher),
        /*skip_subsequent_node_=*/ads_config.set_node_on_first_message_only(),
        /*load_stats_reporter_factory_=*/load_stats_reporter_factory,
        /*reuse_unchanged_resources_=*/ads_config.reuse_unchanged_resources()};
    return std::make_shared<GrpcMuxSotw>(grpc_mux_context);
  }
};

REGISTER_FACTORY(DeltaGrpcMuxFactory, MuxFactory);
REGISTER_FACTORY(SotwGrpcMuxFactory, MuxFactory);

} // namespace XdsMux
} // namespace Config
} // namespace Envoy
