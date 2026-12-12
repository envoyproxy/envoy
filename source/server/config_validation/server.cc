#include "source/server/config_validation/server.h"

#include <memory>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/runtime/extensible_runtime.h"

#include "source/common/common/utility.h"
#include "source/common/config/utility.h"
#include "source/common/config/well_known_names.h"
#include "source/common/event/real_time_system.h"
#include "source/common/listener_manager/listener_info_impl.h"
#include "source/common/local_info/local_info_impl.h"
#include "source/common/protobuf/utility.h"
#include "source/common/runtime/extensible_runtime.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/stats/tag_producer_impl.h"
#include "source/common/tls/context_manager_impl.h"
#include "source/common/version/version.h"
#include "source/server/admin/admin_factory_context.h"
#include "source/server/listener_manager_factory.h"
#include "source/server/null_overload_manager.h"
#include "source/server/overload_manager_impl.h"
#include "source/server/regex_engine.h"
#include "source/server/utils.h"

namespace Envoy {
namespace Server {

bool validateConfig(const Options& options,
                    const Network::Address::InstanceConstSharedPtr& local_address,
                    ComponentFactory& component_factory, Thread::ThreadFactory& thread_factory,
                    Filesystem::Instance& file_system,
                    const ProcessContextOptRef& process_context) {
  Thread::MutexBasicLockable access_log_lock;
  Stats::IsolatedStoreImpl stats_store;

  TRY_ASSERT_MAIN_THREAD {
    Event::RealTimeSystem time_system;
    ValidationInstance server(options, time_system, local_address, stats_store, access_log_lock,
                              component_factory, thread_factory, file_system, process_context);
    std::cout << "configuration '" << options.configPath() << "' OK" << std::endl;
    server.shutdown();
    return true;
  }
  END_TRY
  catch (const EnvoyException& e) {
    return false;
  }
}

ValidationInstance::ValidationInstance(
    const Options& options, Event::TimeSystem& time_system,
    const Network::Address::InstanceConstSharedPtr& local_address, Stats::IsolatedStoreImpl& store,
    Thread::BasicLockable& access_log_lock, ComponentFactory& component_factory,
    Thread::ThreadFactory& thread_factory, Filesystem::Instance& file_system,
    const ProcessContextOptRef& process_context)
    : options_(options),
      validation_context_(options_.allowUnknownStaticFields(),
                          !options.rejectUnknownDynamicFields(),
                          !options.ignoreUnknownDynamicFields(), options.skipDeprecatedLogs()),
      stats_store_(store),
      api_(new Api::ValidationImpl(thread_factory, store, time_system, file_system,
                                   random_generator_, bootstrap_, process_context)),
      dispatcher_(api_->allocateDispatcher("main_thread")),
      access_log_manager_(options.fileFlushIntervalMsec(), options.fileFlushMinSizeKB(),
                          options.fileBufferMaxSizeKB(), *api_, *dispatcher_, access_log_lock,
                          store),
      grpc_context_(stats_store_.symbolTable()), http_context_(stats_store_.symbolTable()),
      router_context_(stats_store_.symbolTable()), time_system_(time_system),
      server_contexts_(*this), quic_stat_names_(stats_store_.symbolTable()) {

  // Register the server factory context on the main thread.
  Configuration::ServerFactoryContextInstance::initialize(&server_contexts_);

  TRY_ASSERT_MAIN_THREAD { initialize(options, local_address, component_factory); }
  END_TRY
  catch (const EnvoyException& e) {
    ENVOY_LOG(critical, "error initializing configuration '{}': {}", options.configPath(),
              e.what());
    shutdown();

    // Clear the server factory context on the main thread.
    Configuration::ServerFactoryContextInstance::clear();
    throw;
  }
}

ValidationInstance::~ValidationInstance() {
  // Clear the server factory context on the main thread.
  Configuration::ServerFactoryContextInstance::clear();
}

void ValidationInstance::initialize(const Options& options,
                                    const Network::Address::InstanceConstSharedPtr& local_address,
                                    ComponentFactory& component_factory) {
  // See comments on InstanceImpl::initialize() for the overall flow here.
  //
  // For validation, we only do a subset of normal server initialization: everything that could fail
  // on a malformed config (e.g. JSON parsing and all the object construction that follows), but
  // more importantly nothing with observable effects (e.g. binding to ports or shutting down any
  // other Envoy process).
  //
  // If we get all the way through that stripped-down initialization flow, to the point where we'd
  // be ready to serve, then the config has passed validation.
  // Handle configuration that needs to take place prior to the main configuration load.
  THROW_IF_NOT_OK(InstanceUtil::loadBootstrapConfig(
      bootstrap_, options, messageValidationContext().staticValidationVisitor(), *api_));

  if (bootstrap_.has_application_log_config()) {
    THROW_IF_NOT_OK(
        Utility::assertExclusiveLogFormatMethod(options_, bootstrap_.application_log_config()));
    THROW_IF_NOT_OK(Utility::maybeSetApplicationLogFormat(bootstrap_.application_log_config()));
  }

  // Inject regex engine to singleton.
  regex_engine_ = createRegexEngine(
      bootstrap_, messageValidationContext().staticValidationVisitor(), serverFactoryContext());

  auto producer_or_error =
      Stats::TagProducerImpl::createTagProducer(bootstrap_.stats_config(), options_.statsTags());
  THROW_IF_NOT_OK_REF(producer_or_error.status());
  if (!bootstrap_.node().user_agent_build_version().has_version()) {
    *bootstrap_.mutable_node()->mutable_user_agent_build_version() = VersionInfo::buildVersion();
  }

  // The bootstrap field is the only switch for the subscription selectors. A hand-listed client
  // feature would advertise them on an older Envoy that doesn't implement them.
  if (PROTOBUF_GET_WRAPPED_OR_DEFAULT(bootstrap_, enable_xds_subscription_selectors, false)) {
    Config::Utility::addClientFeature(*bootstrap_.mutable_node(),
                                      Config::SubscriptionSelectorsClientFeature);
  } else if (Config::Utility::hasClientFeature(bootstrap_.node(),
                                               Config::SubscriptionSelectorsClientFeature)) {
    throwEnvoyExceptionOrPanic(
        "the envoy.config.xds_subscription_selectors client feature requires "
        "enable_xds_subscription_selectors");
  }

  local_info_ = std::make_unique<LocalInfo::LocalInfoImpl>(
      stats().symbolTable(), bootstrap_.node(), bootstrap_.node_context_params(), local_address,
      options.serviceZone(), options.serviceClusterName(), options.serviceNodeName());

  absl::Status creation_status = absl::OkStatus();
  Configuration::InitialImpl initial_config(bootstrap_, creation_status);
  THROW_IF_NOT_OK_REF(creation_status);
  AdminFactoryContext factory_context(*this, std::make_shared<ListenerInfoImpl>());
  initial_config.initAdminAccessLog(bootstrap_, factory_context);
  admin_ = std::make_unique<Server::ValidationAdmin>(initial_config.admin().address());
  thread_local_.registerThread(*dispatcher_, true);

  // The runtime is created before the bootstrap extensions, as in the main server, since they can
  // use it while they are created.
  runtime_ = component_factory.createRuntime(*this, initial_config);
  ENVOY_BUG(runtime_ != nullptr,
            "Component factory should not return nullptr from createRuntime()");
  validation_context_.setRuntime(runtime());

  if (bootstrap_.layered_runtime().has_extensible_runtime()) {
    const auto& extensible_runtime = bootstrap_.layered_runtime().extensible_runtime();
    auto& factory =
        Config::Utility::getAndCheckFactory<ExtensibleRuntime::ProviderFactory>(extensible_runtime);
    auto config = Config::Utility::translateAnyToFactoryConfig(
        extensible_runtime.typed_config(), messageValidationContext().staticValidationVisitor(),
        factory);
    extensible_runtime_ = factory.createProvider(*config);
    if (extensible_runtime_ != nullptr) {
      ExtensibleRuntime::ProviderSingleton::clear();
      ExtensibleRuntime::ProviderSingleton::initialize(extensible_runtime_.get());
    }
  }

  // The subscription selectors are only implemented by the unified xDS mux. The client feature is
  // set iff they are enabled, and it is what every xDS component reads.
  if (Config::Utility::hasClientFeature(bootstrap_.node(),
                                        Config::SubscriptionSelectorsClientFeature) &&
      !Runtime::runtimeFeatureEnabled("envoy.reloadable_features.unified_mux")) {
    throwEnvoyExceptionOrPanic(
        "enable_xds_subscription_selectors requires envoy.reloadable_features.unified_mux");
  }

  // Create bootstrap extensions to validate their configs and register any providers
  // or singletons needed by downstream config elements.
  // Note: Any lifecycle callbacks are intentionally not invoked as they are serving-time callbacks
  // with side effects not appropriate for validation.
  for (const auto& bootstrap_extension : bootstrap_.bootstrap_extensions()) {
    auto& factory = Config::Utility::getAndCheckFactory<Configuration::BootstrapExtensionFactory>(
        bootstrap_extension);
    auto config = Config::Utility::translateAnyToFactoryConfig(
        bootstrap_extension.typed_config(), messageValidationContext().staticValidationVisitor(),
        factory);
    auto extension_or_error = factory.createBootstrapExtension(*config, serverFactoryContext());
    THROW_IF_NOT_OK_REF(extension_or_error.status());
    bootstrap_extensions_.push_back(std::move(extension_or_error.value()));
  }
  overload_manager_ = THROW_OR_RETURN_VALUE(
      OverloadManagerImpl::create(
          dispatcher(), *stats().rootScope(), threadLocal(), bootstrap_.overload_manager(),
          messageValidationContext().staticValidationVisitor(), *api_, options_, *runtime_),
      std::unique_ptr<OverloadManagerImpl>);
  null_overload_manager_ = std::make_unique<NullOverloadManager>(threadLocal(), false);

  auto& listener_manager_factory =
      Config::Utility::getAndCheckFactoryByName<ListenerManagerFactory>(
          Config::ServerExtensionValues::get().VALIDATION_LISTENER);
  listener_manager_ = listener_manager_factory.createListenerManager(
      *listener_manager_factory.createEmptyConfigProto(), *this, nullptr, *this, false,
      quic_stat_names_);

  THROW_IF_NOT_OK(runtime().onWorkerThreadsRegistered());

  drain_manager_ = component_factory.createDrainManager(*this);
  ENVOY_BUG(drain_manager_ != nullptr,
            "Component factory should not return nullptr from createDrainManager()");

  secret_manager_ = std::make_unique<Secret::SecretManagerImpl>(admin()->getConfigTracker());
  ssl_context_manager_ =
      std::make_unique<Extensions::TransportSockets::Tls::ContextManagerImpl>(server_contexts_);

  http_server_properties_cache_manager_ =
      std::make_unique<Http::HttpServerPropertiesCacheManagerImpl>(
          serverFactoryContext(), messageValidationContext().staticValidationVisitor(),
          thread_local_);

  xds_manager_ = std::make_unique<Config::XdsManagerImpl>(*dispatcher_, *api_, stats_store_,
                                                          *local_info_, validation_context_, *this);

  cluster_manager_factory_ = std::make_unique<Upstream::ValidationClusterManagerFactory>(
      server_contexts_, [this]() -> Network::DnsResolverSharedPtr { return this->dnsResolver(); },
      quic_stat_names_);
  THROW_IF_NOT_OK(config_.initialize(bootstrap_, *this, *cluster_manager_factory_));
  THROW_IF_NOT_OK(runtime().initialize(clusterManager()));

  clusterManager().setInitializedCb([this]() -> void { init_manager_.initialize(init_watcher_); });
}

void ValidationInstance::shutdown() {
  // This normally happens at the bottom of InstanceImpl::run(), but we don't have a run(). We can
  // do an abbreviated shutdown here since there's less to clean up -- for example, no workers to
  // exit.
  thread_local_.shutdownGlobalThreading();
  if (config_.clusterManager() != nullptr) {
    config_.clusterManager()->shutdown();
  }
  thread_local_.shutdownThread();
  dispatcher_->shutdown();
  ExtensibleRuntime::ProviderSingleton::clear();
}

Network::DnsResolverSharedPtr ValidationInstance::dnsResolver() {
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  Network::DnsResolverFactory& dns_resolver_factory =
      Network::createDefaultDnsResolverFactory(typed_dns_resolver_config);
  return THROW_OR_RETURN_VALUE(
      dns_resolver_factory.createDnsResolver(dispatcher(), api(), typed_dns_resolver_config),
      Network::DnsResolverSharedPtr);
}

} // namespace Server
} // namespace Envoy
