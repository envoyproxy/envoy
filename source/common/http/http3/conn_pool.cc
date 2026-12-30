#include "source/common/http/http3/conn_pool.h"

#include <cstdint>
#include <memory>

#include "envoy/event/dispatcher.h"
#include "envoy/server/overload/overload_manager.h"

#include "source/common/config/utility.h"
#include "source/common/http/utility.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/utility.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/upstream/upstream_impl.h"

#include "quiche/quic/platform/api/quic_hostname_utils.h"

namespace Envoy {
namespace Http {
namespace Http3 {
namespace {

// Return the primary host address, or if `secondary_address_family` is true, make a best effort
// attempt to return the first address of a different IP address family.
Network::Address::InstanceConstSharedPtr
getHostAddress(std::shared_ptr<const Upstream::HostDescription> host,
               bool secondary_address_family) {
  if (!secondary_address_family) {
    return host->address();
  }
  if (Network::Address::InstanceConstSharedPtr alternate_address =
          findAlternateFamilyAddress(*host);
      alternate_address != nullptr) {
    return alternate_address;
  }
  // This function is only called if the parallel address checks in conn_pool_grid.cc
  // already passed so it should not return here, but if there was a DNS
  // re-resolve between checking the address list in the grid and checking
  // here, we'll fail over here rather than fast-fail the connection.
  return host->address();
}

uint32_t getMaxStreams(const Upstream::ClusterInfo& cluster) {
  return PROTOBUF_GET_WRAPPED_OR_DEFAULT(
      cluster.httpProtocolOptions().http3Options().quic_protocol_options(), max_concurrent_streams,
      100);
}

} // namespace

Network::Address::InstanceConstSharedPtr
findAlternateFamilyAddress(const Upstream::HostDescription& host) {
  Upstream::HostDescription::SharedConstAddressVector list_or_null = host.addressListOrNull();
  if (!list_or_null || list_or_null->size() < 2 || !(*list_or_null)[0]->ip()) {
    return nullptr;
  }
  const Network::Address::IpVersion primary_version = (*list_or_null)[0]->ip()->version();
  for (size_t i = 1; i < list_or_null->size(); ++i) {
    const auto& address = (*list_or_null)[i];
    if (address->ip() && address->ip()->version() != primary_version) {
      return address;
    }
  }
  return nullptr;
}

std::string effectiveSni(const Network::TransportSocketOptionsConstSharedPtr& options,
                         const Upstream::HostDescription& host) {
  if (options && options->serverNameOverride().has_value()) {
    return options->serverNameOverride().value();
  }
  const Network::UpstreamTransportSocketFactory& factory = host.transportSocketFactory();
  OptRef<const Envoy::Ssl::ClientContextConfig> config = factory.clientContextConfig();
  const std::string& hostname = host.hostname();
  // QUICHE does not send an invalid SNI but still verifies the certificate against it, so an
  // invalid hostname such as an IP address falls back to the configured SNI.
  if (config.has_value() && config->autoHostServerNameIndication() &&
      quic::QuicHostnameUtils::IsValidSNI(hostname) &&
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.quic_upstream_auto_host_sni")) {
    return hostname;
  }
  return std::string(factory.defaultServerNameIndication());
}

ActiveClient::ActiveClient(Envoy::Http::HttpConnPoolImplBase& parent,
                           Upstream::Host::CreateConnectionData& data)
    : MultiplexedActiveClientBase(
          parent, getMaxStreams(parent.host()->cluster()), getMaxStreams(parent.host()->cluster()),
          parent.host()->cluster().trafficStats()->upstream_cx_http3_total_, data),
      async_connect_callback_(parent_.dispatcher().createSchedulableCallback([this]() {
        if (state() != Envoy::ConnectionPool::ActiveClient::State::Connecting) {
          return;
        }
        codec_client_->connect();
        if (!Runtime::runtimeFeatureEnabled(
                "envoy.reloadable_features.fix_http3_early_data_timing") &&
            readyForStream()) {
          // This client can send early data, so check if there are any pending streams can be sent
          // as early data.
          parent_.onUpstreamReadyForEarlyData(*this);
        }
      })) {
  ASSERT(codec_client_);
  if (!codec_client_->connectCalled()) {
    // Hasn't called connect() yet, schedule one for the next event loop.
    async_connect_callback_->scheduleCallbackNextIteration();
  }
}

void ActiveClient::onMaxStreamsChanged(uint32_t num_streams) {
  updateCapacity(num_streams);
  if (state() == ActiveClient::State::Busy && currentUnusedCapacity() != 0) {
    if (!hasHandshakeCompleted()) {
      // Handshake transport parameters increased stream capacity in FinishHandshake() before
      // OnTlsHandshakeComplete() raises Connected. Move out of Busy so Connected transitions
      // the client to Ready and dispatches pending streams via onUpstreamReady(), and suppress
      // early-data dispatch on the follow-up onMaxStreamsChanged() in OnTlsHandshakeComplete().
      early_data_capacity_initialized_ = true;
      parent_.transitionActiveClientState(*this, ActiveClient::State::ReadyForEarlyData);
    } else {
      parent_.transitionActiveClientState(*this, ActiveClient::State::Ready);
      // If there's waiting streams, make sure the pool will now serve them.
      parent_.onUpstreamReady();
    }
  } else if (state() == ActiveClient::State::ReadyForEarlyData) {
    const bool should_dispatch_early_data = !early_data_capacity_initialized_;
    early_data_capacity_initialized_ = true;
    if (currentUnusedCapacity() == 0) {
      // With HTTP/3 this happens on a rejected 0-RTT handshake, or on a stream limit of zero
      // resumed from cached transport parameters.
      parent_.transitionActiveClientState(*this, ActiveClient::State::Busy);
    } else if (should_dispatch_early_data &&
               Runtime::runtimeFeatureEnabled(
                   "envoy.reloadable_features.fix_http3_early_data_timing")) {
      parent_.onUpstreamReadyForEarlyData(*this);
    }
  }
}

ConnectionPool::Cancellable* Http3ConnPoolImpl::newStream(Http::ResponseDecoder& response_decoder,
                                                          ConnectionPool::Callbacks& callbacks,
                                                          const Instance::StreamOptions& options) {
  ENVOY_BUG(options.can_use_http3_,
            "Trying to send request over h3 while alternate protocols is disabled.");
  return FixedHttpConnPoolImpl::newStream(response_decoder, callbacks, options);
}

Http3ConnPoolImpl::Http3ConnPoolImpl(
    Upstream::HostConstSharedPtr host, Upstream::ResourcePriority priority,
    Event::Dispatcher& dispatcher, const Network::ConnectionSocket::OptionsSharedPtr& options,
    const Network::TransportSocketOptionsConstSharedPtr& transport_socket_options,
    Random::RandomGenerator& random_generator, Upstream::ClusterConnectivityState& state,
    CreateClientFn client_fn, CreateCodecFn codec_fn, std::vector<Http::Protocol> protocol,
    OptRef<PoolConnectResultCallback> connect_callback, Http::PersistentQuicInfoPtr quic_info,
    OptRef<Quic::EnvoyQuicNetworkObserverRegistry> network_observer_registry,
    Server::OverloadManager& overload_manager, bool attempt_happy_eyeballs)
    : FixedHttpConnPoolImpl(host, priority, dispatcher, options, transport_socket_options,
                            random_generator, state, client_fn, codec_fn, protocol,
                            overload_manager, {}, nullptr),
      quic_info_(std::dynamic_pointer_cast<Quic::PersistentQuicInfoImpl>(std::move(quic_info))),
      server_id_(effectiveSni(transport_socket_options, *host),
                 static_cast<uint16_t>(host_->address()->ip()->port())),
      connect_callback_(connect_callback), attempt_happy_eyeballs_(attempt_happy_eyeballs),
      network_observer_registry_(network_observer_registry) {
  ASSERT(quic_info_ != nullptr);
}

void Http3ConnPoolImpl::onConnected(Envoy::ConnectionPool::ActiveClient&) {
  if (connect_callback_ != std::nullopt) {
    connect_callback_->onHandshakeComplete();
  }
}

void Http3ConnPoolImpl::onConnectFailed(Envoy::ConnectionPool::ActiveClient& client) {
  ASSERT(client.numActiveStreams() == 0);
  if (static_cast<ActiveClient&>(client).hasCreatedStream() && connect_callback_ != std::nullopt) {
    connect_callback_->onZeroRttHandshakeFailed();
  }
}

// Make sure all connections are torn down before quic_info_ is deleted.
Http3ConnPoolImpl::~Http3ConnPoolImpl() { destructAllConnections(); }

std::unique_ptr<Network::ClientConnection>
Http3ConnPoolImpl::createClientConnection(Quic::QuicStatNames& quic_stat_names,
                                          OptRef<Http::HttpServerPropertiesCache> rtt_cache,
                                          Stats::Scope& scope) {
  std::shared_ptr<quic::QuicCryptoClientConfig> crypto_config =
      host_->transportSocketFactory().getCryptoConfig();
  if (crypto_config == nullptr) {
    return nullptr; // no secrets available yet.
  }

  Network::Address::InstanceConstSharedPtr address =
      getHostAddress(host(), attempt_happy_eyeballs_);
  const auto& transport_options = transportSocketOptions();
  auto upstream_local_address_selector = host()->cluster().getUpstreamLocalAddressSelector();
  auto upstream_local_address = upstream_local_address_selector->getUpstreamLocalAddress(
      address, socketOptions(), makeOptRefFromPtr(transport_options.get()));

  return Quic::createQuicNetworkConnection(
      *quic_info_, std::move(crypto_config), server_id_, dispatcher(), address,
      upstream_local_address.address_, quic_stat_names, rtt_cache, scope,
      upstream_local_address.socket_options_, transport_options, connection_id_generator_,
      host_->transportSocketFactory(), network_observer_registry_.ptr());
}

std::unique_ptr<Http3ConnPoolImpl>
allocateConnPool(Event::Dispatcher& dispatcher, Random::RandomGenerator& random_generator,
                 Upstream::HostConstSharedPtr host, Upstream::ResourcePriority priority,
                 const Network::ConnectionSocket::OptionsSharedPtr& options,
                 const Network::TransportSocketOptionsConstSharedPtr& transport_socket_options,
                 Upstream::ClusterConnectivityState& state, Quic::QuicStatNames& quic_stat_names,
                 OptRef<Http::HttpServerPropertiesCache> rtt_cache, Stats::Scope& scope,
                 OptRef<PoolConnectResultCallback> connect_callback,
                 Http::PersistentQuicInfoPtr quic_info,
                 OptRef<Quic::EnvoyQuicNetworkObserverRegistry> network_observer_registry,
                 Server::OverloadManager& overload_manager, bool attempt_happy_eyeballs) {
  return std::make_unique<Http3ConnPoolImpl>(
      host, priority, dispatcher, options, transport_socket_options, random_generator, state,
      [&quic_stat_names, rtt_cache,
       &scope](HttpConnPoolImplBase* pool) -> ::Envoy::ConnectionPool::ActiveClientPtr {
        ENVOY_LOG_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::pool), debug,
                            "Creating Http/3 client");
        // If there's no ssl context, the secrets are not loaded. Fast-fail by returning null.
        auto factory = &pool->host()->transportSocketFactory();
        if (factory->sslCtx() == nullptr) {
          ENVOY_LOG_EVERY_POW_2_TO_LOGGER(Envoy::Logger::Registry::getLog(Envoy::Logger::Id::pool),
                                          warn,
                                          "Failed to create Http/3 client. Transport socket "
                                          "factory is not configured correctly.");
          return nullptr;
        }
        Http3ConnPoolImpl* h3_pool = reinterpret_cast<Http3ConnPoolImpl*>(pool);
        Upstream::Host::CreateConnectionData data{};
        data.host_description_ = pool->host();
        data.connection_ = h3_pool->createClientConnection(quic_stat_names, rtt_cache, scope);
        if (data.connection_ == nullptr) {
          ENVOY_LOG_EVERY_POW_2_TO_LOGGER(
              Envoy::Logger::Registry::getLog(Envoy::Logger::Id::pool), warn,
              "Failed to create Http/3 client. Failed to create quic network connection.");
          return nullptr;
        }
        auto client = std::make_unique<ActiveClient>(*pool, data);
        return client;
      },
      [](Upstream::Host::CreateConnectionData& data, HttpConnPoolImplBase* pool) {
        // Because HTTP/3 codec client connect() can close connection inline and can raise 0-RTT
        // event inline, and both cases need to have network callbacks and http callbacks wired up
        // to propagate the event, so do not call connect() during codec client construction.
        bool auto_connect = false;
        CodecClientPtr codec = std::make_unique<CodecClientProd>(
            CodecType::HTTP3, std::move(data.connection_), data.host_description_,
            pool->dispatcher(), pool->randomGenerator(),
            data.transport_socket_options_ ? data.transport_socket_options_
                                           : pool->transportSocketOptions(),
            auto_connect);
        return codec;
      },
      std::vector<Protocol>{Protocol::Http3}, connect_callback, std::move(quic_info),
      network_observer_registry, overload_manager, attempt_happy_eyeballs);
}

} // namespace Http3
} // namespace Http
} // namespace Envoy
