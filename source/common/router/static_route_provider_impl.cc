#include "source/common/router/static_route_provider_impl.h"

#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"

#include "source/common/router/route_config_update_receiver_impl.h"

namespace Envoy {
namespace Router {

StaticRouteConfigProviderImpl::StaticRouteConfigProviderImpl(
    const envoy::config::route::v3::RouteConfiguration& config, Rds::ConfigTraits& config_traits,
    Server::Configuration::ServerFactoryContext& factory_context, Init::Manager& init_manager,
    Rds::RouteConfigProviderManager& route_config_provider_manager)
    : base_(config, config_traits, factory_context, init_manager, route_config_provider_manager),
      route_config_provider_manager_(route_config_provider_manager),
      vhds_context_(config.has_vhds()
                        ? std::make_unique<VhdsContext>(config, factory_context, init_manager,
                                                        route_config_provider_manager.protoTraits())
                        : nullptr) {}

StaticRouteConfigProviderImpl::~StaticRouteConfigProviderImpl() {
  route_config_provider_manager_.eraseStaticProvider(this);
}

Rds::ConfigConstSharedPtr StaticRouteConfigProviderImpl::config() const {
  Rds::ConfigConstSharedPtr route_config;
  if (vhds_context_ != nullptr) {
    if (auto config = vhds_context_->tls_.get(); config.has_value()) {
      route_config = config->config_;
    }
  }
  return route_config != nullptr ? route_config : base_.config();
}

const std::optional<RouteConfigProvider::ConfigInfo>&
StaticRouteConfigProviderImpl::configInfo() const {
  if (vhds_context_ == nullptr || !vhds_context_->initialized_) {
    return base_.configInfo();
  }
  return vhds_context_->config_update_info_->configInfo();
}

SystemTime StaticRouteConfigProviderImpl::lastUpdated() const {
  if (vhds_context_ == nullptr || !vhds_context_->initialized_) {
    return base_.lastUpdated();
  }
  return vhds_context_->config_update_info_->lastUpdated();
}

ConfigConstSharedPtr StaticRouteConfigProviderImpl::configCast() const {
  // This should always be the case for StaticRouteConfigProviderImpl's config.
  ASSERT(dynamic_cast<const Config*>(StaticRouteConfigProviderImpl::config().get()));
  return std::static_pointer_cast<const Config>(StaticRouteConfigProviderImpl::config());
}

namespace {

// Cancels a callback that was posted to a dispatcher and has not run yet.
class CancelPostedCallbackHandle : public Common::CallbackHandle {
public:
  explicit CancelPostedCallbackHandle(std::shared_ptr<bool> pending)
      : pending_(std::move(pending)) {}
  ~CancelPostedCallbackHandle() override { *pending_ = false; }

private:
  std::shared_ptr<bool> pending_;
};

} // namespace

Common::CallbackHandlePtr StaticRouteConfigProviderImpl::requestVirtualHostsUpdate(
    const std::string& for_domain, Event::Dispatcher& thread_local_dispatcher,
    Http::RouteConfigUpdatedCallback route_config_updated_cb) {
  if (vhds_context_) {
    return vhds_context_->config_update_info_->requestVirtualHostsUpdate(
        for_domain, std::move(route_config_updated_cb));
  }
  // If no VHDS is configured, immediately notify the callback asynchronously that the
  // virtual host doesn't exist, shielding the filter chain stack from recursive reentrant calls.
  auto pending = std::make_shared<bool>(true);
  thread_local_dispatcher.post([pending, cb = std::move(route_config_updated_cb)] {
    if (*pending) {
      cb(false);
    }
  });
  return std::make_unique<CancelPostedCallbackHandle>(std::move(pending));
}

// TODO(wbpcode): for inline route configuration with VHDS, we assume the route configuration self
// needn't be warmed up for now.
StaticRouteConfigProviderImpl::VhdsContext::VhdsContext(
    const envoy::config::route::v3::RouteConfiguration& config,
    Server::Configuration::ServerFactoryContext& factory_context, Init::Manager& init_manager,
    Rds::ProtoTraits& proto_traits)
    : config_update_info_(std::make_unique<RouteConfigUpdateReceiverImpl>(proto_traits,
                                                                          factory_context, "",
                                                                          /*from_rds=*/false)),
      tls_(factory_context.threadLocal()),
      local_init_target_(
          fmt::format("StaticRouteConfigProvider local-init-target {}", config.name()), []() {}) {
  init_manager.add(local_init_target_);
  config_update_info_->setObserver(*this);

  // Emulate a config-update information gathering using a dynamic RouteConfigurationReceiver. This
  // is also what creates the VHDS subscription and warms up its initial fetch, so the update is
  // only published once the virtual hosts it serves have arrived.
  //
  // TODO(adisuissa): Convert the THROW_IF_NOT_OK to return an absl::StatusOr<> and propagate the
  // result through a StaticRouteConfigProviderImpl create function.
  THROW_IF_NOT_OK(config_update_info_->onRdsUpdate(config, ""));
}

void StaticRouteConfigProviderImpl::VhdsContext::onConfigWarmed() {
  // Update the worker-thread local view of the config (similar to the result of
  // RdsRouteConfigProviderImpl::onConfigUpdate()).
  Rds::ConfigConstSharedPtr parsed_config = config_update_info_->parsedConfiguration();
  tls_.set([parsed_config](Event::Dispatcher&) {
    return std::make_unique<ThreadLocalConfig>(parsed_config);
  });

  initialized_ = true;
  // A route configuration is live now, so whatever warms up with this provider can proceed. This is
  // what makes a listener with an inline route configuration that uses VHDS wait for the initial
  // VHDS fetch.
  local_init_target_.ready();

  config_update_info_->onVhdsConfigPublished();
}

} // namespace Router
} // namespace Envoy
