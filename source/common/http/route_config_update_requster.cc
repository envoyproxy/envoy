#include "source/common/http/route_config_update_requster.h"

namespace Envoy {
namespace Http {

// TODO(chaoqin-li1123): Make on demand vhds and on demand srds works at the same time.
Common::CallbackHandlePtr RdsRouteConfigUpdateRequester::requestRouteConfigUpdate(
    RouteCache& route_cache, Http::RouteConfigUpdatedCallback route_config_updated_cb,
    std::optional<Router::ConfigConstSharedPtr> route_config, Event::Dispatcher& dispatcher,
    RequestHeaderMap& request_headers) {
  if (route_config.has_value() && route_config.value()->usesVhds()) {
    const absl::string_view host = request_headers.getHostValue();
    if (!host.empty()) {
      return requestVhdsUpdate(absl::AsciiStrToLower(host), dispatcher,
                               std::move(route_config_updated_cb));
    }
  } else if (scope_key_builder_.has_value()) {
    Router::ScopeKeyPtr scope_key = scope_key_builder_->computeScopeKey(request_headers);
    // If scope_key is not null, the scope exists but RouteConfiguration is not initialized.
    if (scope_key != nullptr) {
      return requestSrdsUpdate(route_cache, std::move(scope_key), dispatcher,
                               std::move(route_config_updated_cb));
    }
  }
  // Continue the filter chain if no on demand update is requested.
  route_config_updated_cb(false);
  return nullptr;
}

Common::CallbackHandlePtr RdsRouteConfigUpdateRequester::requestVhdsUpdate(
    const std::string& host_header, Event::Dispatcher& thread_local_dispatcher,
    Http::RouteConfigUpdatedCallback route_config_updated_cb) {
  return route_config_provider_->requestVirtualHostsUpdate(host_header, thread_local_dispatcher,
                                                           std::move(route_config_updated_cb));
}

Common::CallbackHandlePtr RdsRouteConfigUpdateRequester::requestSrdsUpdate(
    RouteCache& route_cache, Router::ScopeKeyPtr scope_key, Event::Dispatcher&,
    Http::RouteConfigUpdatedCallback route_config_updated_cb) {
  // Since inline scope_route_config_provider is not fully implemented and never used,
  // dynamic cast in constructor always succeed and the pointer should not be null here.
  ASSERT(scoped_route_config_provider_ != nullptr);
  // The handle returned to the caller removes this callback, so route_cache (the stream that asked)
  // is still alive whenever it runs.
  return scoped_route_config_provider_->onDemandRdsUpdate(
      std::move(scope_key),
      [cb = std::move(route_config_updated_cb), &route_cache](bool scope_exist) {
        // Refresh the route before continue the filter chain.
        if (scope_exist) {
          route_cache.refreshCachedRoute();
        }
        cb(scope_exist && route_cache.hasCachedRoute());
      });
}

REGISTER_FACTORY(RdsRouteConfigUpdateRequesterFactory, RouteConfigUpdateRequesterFactory);

} // namespace Http
} // namespace Envoy
