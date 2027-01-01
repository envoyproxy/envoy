#include "source/common/quic/active_quic_listener.h"

#include <memory>
#include <utility>
#include <vector>

#include "envoy/common/optref.h"
#include "envoy/extensions/quic/connection_id_generator/v3/envoy_deterministic_connection_id_generator.pb.h"
#include "envoy/extensions/quic/crypto_stream/v3/crypto_stream.pb.h"
#include "envoy/extensions/quic/proof_source/v3/proof_source.pb.h"
#include "envoy/extensions/transport_sockets/quic/v3/quic_transport.pb.h"
#include "envoy/network/exception.h"
#include "envoy/server/overload/overload_manager.h"

#include "source/common/common/logger.h"
#include "source/common/config/utility.h"
#include "source/common/http/session_idle_list.h"
#include "source/common/http/utility.h"
#include "source/common/network/socket_option_impl.h"
#include "source/common/network/udp_listener_impl.h"
#include "source/common/quic/envoy_quic_alarm_factory.h"
#include "source/common/quic/envoy_quic_connection_debug_visitor_factory_interface.h"
#include "source/common/quic/envoy_quic_connection_helper.h"
#include "source/common/quic/envoy_quic_dispatcher.h"
#include "source/common/quic/envoy_quic_packet_writer.h"
#include "source/common/quic/envoy_quic_proof_source.h"
#include "source/common/quic/envoy_quic_utils.h"
#include "source/common/quic/quic_network_connection.h"
#include "source/common/quic/quic_packet_writer_interface.h"
#include "source/common/runtime/runtime_features.h"

namespace Envoy {
namespace Quic {
namespace {

// asString() leaves out the network namespace.
std::string reuseportGroupKey(const Network::Address::Instance& address) {
  return absl::StrCat(address.networkNamespace().value_or(""), "|", address.asString());
}

} // namespace

bool ActiveQuicListenerFactory::disable_kernel_bpf_packet_routing_for_test_ = false;

ActiveQuicListener::ActiveQuicListener(
    Runtime::Loader& runtime, uint32_t worker_index, uint32_t concurrency,
    Event::Dispatcher& dispatcher, Network::UdpConnectionHandler& parent,
    Network::SocketSharedPtr&& listen_socket, Network::ListenerConfig& listener_config,
    const quic::QuicConfig& quic_config, bool kernel_worker_routing,
    const envoy::config::core::v3::RuntimeFeatureFlag& enabled, QuicStatNames& quic_stat_names,
    uint32_t packets_to_read_to_connection_count_ratio,
    EnvoyQuicCryptoServerStreamFactoryInterface& crypto_server_stream_factory,
    EnvoyQuicProofSourceFactoryInterface& proof_source_factory,
    QuicConnectionIdGeneratorPtr&& cid_generator, QuicConnectionIdWorkerSelector worker_selector,
    EnvoyQuicConnectionDebugVisitorFactoryInterfaceOptRef debug_visitor_factory,
    const Extensions::TransportSockets::Tls::CertCompression::Algorithms& cert_compression,
    bool reject_new_connections, bool enable_session_idle_list)
    : Server::ActiveUdpListenerBase(
          worker_index, concurrency, parent, *listen_socket,
          std::make_unique<Network::UdpListenerImpl>(
              dispatcher, listen_socket, *this, dispatcher.timeSource(),
              listener_config.udpListenerConfig()->config().downstream_socket_config()),
          &listener_config),
      dispatcher_(dispatcher),
      version_manager_(reject_new_connections ? quic::ParsedQuicVersionVector()
                                              : quic::CurrentSupportedHttp3Versions()),
      kernel_worker_routing_(kernel_worker_routing),
      packets_to_read_to_connection_count_ratio_(packets_to_read_to_connection_count_ratio),
      crypto_server_stream_factory_(crypto_server_stream_factory),
      connection_id_generator_(std::move(cid_generator)),
      select_connection_id_worker_(std::move(worker_selector)) {
  ASSERT(!GetQuicFlag(quic_header_size_limit_includes_overhead));
  ASSERT(select_connection_id_worker_ != nullptr);

  enabled_.emplace(Runtime::FeatureFlag(enabled, runtime));

  quic::QuicRandom* const random = quic::QuicRandom::GetInstance();
  random->RandBytes(random_seed_, sizeof(random_seed_));
  crypto_config_ = std::make_unique<quic::QuicCryptoServerConfig>(
      absl::string_view(reinterpret_cast<char*>(random_seed_), sizeof(random_seed_)),
      quic::QuicRandom::GetInstance(),
      proof_source_factory.createQuicProofSource(
          listen_socket_, listener_config.filterChainManager(), stats_, dispatcher.timeSource()),
      quic::KeyExchangeSource::Default());
  Extensions::TransportSockets::Tls::CertCompression::registerAlgorithms(
      crypto_config_->ssl_ctx(), Extensions::TransportSockets::Tls::CertCompression::Mode::Compress,
      cert_compression);
  auto connection_helper = std::make_unique<EnvoyQuicConnectionHelper>(dispatcher_);
  crypto_config_->AddDefaultConfig(random, connection_helper->GetClock(),
                                   quic::QuicCryptoServerConfig::ConfigOptions());
  auto alarm_factory =
      std::make_unique<EnvoyQuicAlarmFactory>(dispatcher_, *connection_helper->GetClock());
  // Set the socket to report incoming ECN.
  if (udp_listener_->localAddress() == nullptr || udp_listener_->localAddress()->ip() == nullptr) {
    IS_ENVOY_BUG("UDP Listener does not have local IP address");
  } else {
    int optval = 1;
    socklen_t optlen = sizeof(optval);
    if (udp_listener_->localAddress()->ip()->ipv6() != nullptr) {
      listen_socket_.setSocketOption(IPPROTO_IPV6, IPV6_RECVTCLASS, &optval, optlen);
#ifndef __APPLE__
      // Linux dual-stack sockets require setting IP_RECVTOS separately. Apple
      // sockets will return an error.
      if (!udp_listener_->localAddress()->ip()->ipv6()->v6only()) {
        listen_socket_.setSocketOption(IPPROTO_IP, IP_RECVTOS, &optval, optlen);
      }
#endif // __APPLE__
    } else {
      listen_socket_.setSocketOption(IPPROTO_IP, IP_RECVTOS, &optval, optlen);
    }
  }
  quic_dispatcher_ = std::make_unique<EnvoyQuicDispatcher>(
      crypto_config_.get(), quic_config, &version_manager_, std::move(connection_helper),
      std::move(alarm_factory), quic::kQuicDefaultConnectionIdLength, parent, *config_, stats_,
      per_worker_stats_, dispatcher, listen_socket_, quic_stat_names, crypto_server_stream_factory_,
      *connection_id_generator_, debug_visitor_factory,
      enable_session_idle_list ? std::make_unique<Http::SessionIdleList>(dispatcher, stats_)
                               : nullptr);

  absl::AnyInvocable<void()> on_can_write_cb = [&]() { quic_dispatcher_->OnCanWrite(); };

  // Create quic_packet_writer
  QuicPacketWriterFactory* quic_packet_writer_factory =
      listener_config.udpListenerConfig()->quicPacketWriterFactory();

  if (quic_packet_writer_factory != nullptr) {
    QuicPacketWriterPtr quic_writer = quic_packet_writer_factory->createQuicPacketWriter(
        listen_socket_.ioHandle(), listener_config.listenerScope(), dispatcher,
        std::move(on_can_write_cb), worker_index);
    if (quic_writer != nullptr) {
      quic_packet_writer_ = quic_writer.get();
      quic_dispatcher_->InitializeWithWriter(quic_writer.release());
    } else {
      IS_ENVOY_BUG("quic_packet_writer_factory failed to create quic_writer");
    }
  } else {
    // TODO(panting): This fallback is a temporary migration bridge. We must keep this
    // logic because there is currently no QUIC GSO batch factory implemented to create
    // GSO writers natively. Once a native QuicGsoBatchWriterFactory is implemented
    // and default configurations are migrated, this fallback can be removed.
    // Create udp_packet_writer
    Network::UdpPacketWriterPtr udp_packet_writer =
        listener_config.udpListenerConfig()->packetWriterFactory().createUdpPacketWriter(
            listen_socket_.ioHandle(), listener_config.listenerScope(), dispatcher,
            std::move(on_can_write_cb));
    udp_packet_writer_ = udp_packet_writer.get();

    // Some packet writers (like `UdpGsoBatchWriter`) already directly implement
    // `quic::QuicPacketWriter` and can be used directly here. Other types need
    // `EnvoyQuicPacketWriter` as an adapter.
    auto* quic_packet_writer = dynamic_cast<quic::QuicPacketWriter*>(udp_packet_writer.get());
    if (quic_packet_writer != nullptr) {
      quic_dispatcher_->InitializeWithWriter(quic_packet_writer);
      udp_packet_writer.release();
    } else {
      quic_dispatcher_->InitializeWithWriter(
          new EnvoyQuicPacketWriter(std::move(udp_packet_writer)));
    }
  }

  if (listener_config.udpListenerConfig()) {
    const auto& save_cmsg_configs =
        listener_config.udpListenerConfig()->config().quic_options().save_cmsg_config();
    if (!save_cmsg_configs.empty()) {
      // QUIC only supports a single cmsg config.
      const envoy::config::core::v3::SocketCmsgHeaders save_cmsg_config = save_cmsg_configs.at(0);
      if (save_cmsg_config.has_level()) {
        udp_save_cmsg_config_.level = save_cmsg_config.level().value();
      }
      if (save_cmsg_config.has_type()) {
        udp_save_cmsg_config_.type = save_cmsg_config.type().value();
      }
      udp_save_cmsg_config_.expected_size = save_cmsg_config.expected_size();
    }
  }

  max_sessions_per_event_loop_ =
      PROTOBUF_GET_WRAPPED_OR_DEFAULT(listener_config.udpListenerConfig()->config().quic_options(),
                                      max_sessions_per_event_loop, kNumSessionsToCreatePerLoop);
}

ActiveQuicListener::~ActiveQuicListener() { onListenerShutdown(); }

void ActiveQuicListener::onListenerShutdown() {
  ENVOY_LOG(info, "Quic listener {} shutdown.", config_->name());
  quic_dispatcher_->Shutdown();
  udp_listener_.reset();
}

void ActiveQuicListener::onDataWorker(Network::UdpRecvData&& data) {
  if ((enabled_.has_value() && !enabled_.value().enabled()) || reject_all_) {
    return;
  }

  quic::QuicSocketAddress peer_address(
      envoyIpAddressToQuicSocketAddress(data.addresses_.peer_->ip()));
  quic::QuicSocketAddress self_address(
      envoyIpAddressToQuicSocketAddress(data.addresses_.local_->ip()));
  quic::QuicTime timestamp =
      quic::QuicTime::Zero() +
      quic::QuicTime::Delta::FromMicroseconds(std::chrono::duration_cast<std::chrono::microseconds>(
                                                  data.receive_time_.time_since_epoch())
                                                  .count());
  Buffer::RawSlice slice = data.buffer_->frontSlice();
  ASSERT(data.buffer_->length() == slice.len_);
  // TODO(danzh): pass in TTL and UDP header.
  quic::QuicReceivedPacket packet(reinterpret_cast<char*>(slice.mem_), slice.len_, timestamp,
                                  /*owns_buffer=*/false, /*ttl=*/0, /*ttl_valid=*/false,
                                  reinterpret_cast<char*>(data.saved_cmsg_.frontSlice().mem_),
                                  data.saved_cmsg_.frontSlice().len_,
                                  /*owns_header_buffer*/ false,
                                  getQuicEcnCodepointFromTosByte(data.tos_));
  if (!quic_dispatcher_->processPacket(self_address, peer_address, packet)) {
    if (non_dispatched_udp_packet_handler_.has_value()) {
      non_dispatched_udp_packet_handler_->handle(
          worker_index_, *listen_socket_.connectionInfoProvider().localAddress(), std::move(data));
    }
  }

  if (quic_dispatcher_->HasChlosBuffered()) {
    // If there are any buffered CHLOs, activate a read event for the next event loop to process
    // them.
    udp_listener_->activateRead();
  }
}

void ActiveQuicListener::onReadReady() {
  if (enabled_.has_value() && !enabled_.value().enabled()) {
    ENVOY_LOG(trace, "Quic listener {}: runtime disabled", config_->name());
    return;
  }
  const bool reject_all =
      Runtime::runtimeFeatureEnabled("envoy.reloadable_features.quic_reject_all");
  if (reject_all != reject_all_) {
    reject_all_ = reject_all;
    if (reject_all_) {
      ENVOY_LOG(trace, "Quic listener {}: start rejecting traffic.", config_->name());
    } else {
      ENVOY_LOG(trace, "Quic listener {}: start accepting traffic.", config_->name());
    }
  }
  if (reject_all_) {
    return;
  }

  if (quic_dispatcher_->HasChlosBuffered()) {
    event_loops_with_buffered_chlo_for_test_++;
  }

  quic_dispatcher_->ProcessBufferedChlos(max_sessions_per_event_loop_);

  // If there were more buffered than the limit, schedule again for the next event loop.
  if (quic_dispatcher_->HasChlosBuffered()) {
    udp_listener_->activateRead();
  }
}

void ActiveQuicListener::onWriteReady(const Network::Socket& /*socket*/) {
  quic_dispatcher_->OnCanWrite();
}

void ActiveQuicListener::pauseListening() { quic_dispatcher_->StopAcceptingNewConnections(); }

void ActiveQuicListener::resumeListening() {
  // A hot restart parent being checked for drain must not accept new connections again.
  if (!check_hot_restart_drain_) {
    quic_dispatcher_->StartAcceptingNewConnections();
  }
}

void ActiveQuicListener::shutdownListener(const Network::ExtraShutdownListenerOptions& options) {
  if (options.stop_udp_reading_) {
    // See `ActiveRawUdpListener::shutdownListener()`.
    udp_listener_->disable();
    listen_socket_.close();
    return;
  }
  non_dispatched_udp_packet_handler_ = options.non_dispatched_udp_packet_handler_;

  // Same as pauseListening() because all we want is to stop accepting new
  // connections.
  quic_dispatcher_->StopAcceptingNewConnections();
  if (options.check_hot_restart_drain_) {
    check_hot_restart_drain_ = true;
    if (quic_dispatcher_->flushWriter() && quic_dispatcher_->isDrained()) {
      hot_restart_drain_tracker_.reset();
    }
  }
}

uint32_t ActiveQuicListener::destination(const Network::UdpRecvData& data) const {
  if (kernel_worker_routing_) {
    uint32_t expected_worker_index = select_connection_id_worker_(*data.buffer_, worker_index_);
    if (expected_worker_index != worker_index_) {
      ENVOY_LOG_EVERY_POW_2(error, "Mismatched worker index. expected {}, actual {}",
                            expected_worker_index, worker_index_);
    }

    // Any mismatch should only happen in the very short period when kernel worker routing is being
    // setup. Make it stay on the current worker and ignore the edge case.
    return worker_index_;
  }

  // Taking this path is not as performant as it could be. It means most packets are being
  // delivered by the kernel to the wrong worker, and then redirected to the correct worker.
  return select_connection_id_worker_(*data.buffer_, worker_index_);
}

size_t ActiveQuicListener::numPacketsExpectedPerEventLoop() const {
  // Expect each session to read packets_to_read_to_connection_count_ratio_ number of packets in
  // this read event.
  return quic_dispatcher_->NumSessions() * packets_to_read_to_connection_count_ratio_;
}

void ActiveQuicListener::updateListenerConfig(Network::ListenerConfig& config) {
  config_ = &config;
  dynamic_cast<EnvoyQuicProofSource*>(crypto_config_->proof_source())
      ->updateFilterChainManager(config.filterChainManager());
  quic_dispatcher_->updateListenerConfig(config);
}

void ActiveQuicListener::onFilterChainDraining(
    const std::list<const Network::FilterChain*>& draining_filter_chains) {
  for (auto* filter_chain : draining_filter_chains) {
    closeConnectionsWithFilterChain(filter_chain);
  }
}

void ActiveQuicListener::onFilterChainDrainStart(
    const std::list<const Network::FilterChain*>& draining_filter_chains,
    Network::ConnectionDrainEvent drain_event) {
  quic_dispatcher_->drainConnectionsWithFilterChains(draining_filter_chains, drain_event);
}

void ActiveQuicListener::onListenerDrainStart(Network::ConnectionDrainEvent drain_event) {
  quic_dispatcher_->drainAllConnections(drain_event);
}

void ActiveQuicListener::closeConnectionsWithFilterChain(const Network::FilterChain* filter_chain) {
  quic_dispatcher_->closeConnectionsWithFilterChain(filter_chain);
}

void ActiveQuicListener::onCloseIdleHttpConnections(bool is_saturated) {
  quic_dispatcher_->closeIdleQuicConnections(is_saturated);
}

ActiveQuicListenerFactory::ActiveQuicListenerFactory(
    const envoy::config::listener::v3::QuicProtocolOptions& config, uint32_t concurrency,
    QuicStatNames& quic_stat_names, ProtobufMessage::ValidationVisitor& validation_visitor,
    Server::Configuration::ListenerFactoryContext& context,
    const Extensions::TransportSockets::Tls::CertCompression::Algorithms& cert_compression,
    absl::Status& creation_status)
    : cert_compression_(cert_compression), concurrency_(concurrency), enabled_(config.enabled()),
      quic_stat_names_(quic_stat_names),
      packets_to_read_to_connection_count_ratio_(
          PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, packets_to_read_to_connection_count_ratio,
                                          DEFAULT_PACKETS_TO_READ_PER_CONNECTION)),
      context_(context), reject_new_connections_(config.reject_new_connections()) {
  const int64_t idle_network_timeout_ms =
      config.has_idle_timeout() ? DurationUtil::durationToMilliseconds(config.idle_timeout())
                                : 300000;
  const int64_t minimal_idle_network_timeout_ms = 1;
  quic_config_.SetIdleNetworkTimeout(quic::QuicTime::Delta::FromMilliseconds(
      std::max(minimal_idle_network_timeout_ms, idle_network_timeout_ms)));
  const int64_t max_time_before_crypto_handshake_ms =
      config.has_crypto_handshake_timeout()
          ? DurationUtil::durationToMilliseconds(config.crypto_handshake_timeout())
          : 20000;
  quic_config_.set_max_time_before_crypto_handshake(quic::QuicTime::Delta::FromMilliseconds(
      std::max(quic::kInitialIdleTimeoutSecs * 1000, max_time_before_crypto_handshake_ms)));
  if (PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, send_disable_active_migration, false)) {
    quic_config_.SetDisableConnectionMigration();
  }
  convertQuicConfig(config.quic_protocol_options(), quic_config_);

  // Initialize crypto stream factory.
  envoy::config::core::v3::TypedExtensionConfig crypto_stream_config;
  if (!config.has_crypto_stream_config()) {
    // If not specified, use the quic crypto stream created by QUICHE.
    crypto_stream_config.set_name("envoy.quic.crypto_stream.server.quiche");
    envoy::extensions::quic::crypto_stream::v3::CryptoServerStreamConfig empty_crypto_stream_config;
    std::ignore = crypto_stream_config.mutable_typed_config()->PackFrom(empty_crypto_stream_config);
  } else {
    crypto_stream_config = config.crypto_stream_config();
  }
  crypto_server_stream_factory_ =
      Config::Utility::getAndCheckFactory<EnvoyQuicCryptoServerStreamFactoryInterface>(
          crypto_stream_config);

  // Initialize proof source factory.
  envoy::config::core::v3::TypedExtensionConfig proof_source_config;
  if (!config.has_proof_source_config()) {
    proof_source_config.set_name("envoy.quic.proof_source.filter_chain");
    envoy::extensions::quic::proof_source::v3::ProofSourceConfig empty_proof_source_config;
    std::ignore = proof_source_config.mutable_typed_config()->PackFrom(empty_proof_source_config);
  } else {
    proof_source_config = config.proof_source_config();
  }
  proof_source_factory_ = Config::Utility::getAndCheckFactory<EnvoyQuicProofSourceFactoryInterface>(
      proof_source_config);

  // Initialize connection debug visitor factory if one is configured.
  if (config.has_connection_debug_visitor_config()) {
    auto& factory =
        Config::Utility::getAndCheckFactory<EnvoyQuicConnectionDebugVisitorFactoryFactoryInterface>(
            config.connection_debug_visitor_config());
    ProtobufTypes::MessagePtr message = Config::Utility::translateAnyToFactoryConfig(
        config.connection_debug_visitor_config().typed_config(),
        context_.messageValidationVisitor(), factory);
    connection_debug_visitor_factory_ = factory.createFactory(*message, context_);
  }

  // Initialize connection ID generator factory config for `initializeCidGeneratorAndWorkerRouting`.
  if (!config.has_connection_id_generator_config()) {
    cid_generator_config_.set_name("envoy.quic.deterministic_connection_id_generator");
    envoy::extensions::quic::connection_id_generator::v3::DeterministicConnectionIdGeneratorConfig
        empty_connection_id_generator_config;
    std::ignore = cid_generator_config_.mutable_typed_config()->PackFrom(
        empty_connection_id_generator_config);
  } else {
    cid_generator_config_ = config.connection_id_generator_config();
  }
  has_stateful_packet_routing_ =
      Config::Utility::getAndCheckFactory<EnvoyQuicConnectionIdGeneratorConfigFactory>(
          cid_generator_config_)
          .isStateful();

  if (config.has_server_preferred_address_config()) {
    const envoy::config::core::v3::TypedExtensionConfig& server_preferred_address_config =
        config.server_preferred_address_config();
    auto& server_preferred_address_config_factory =
        Config::Utility::getAndCheckFactory<EnvoyQuicServerPreferredAddressConfigFactory>(
            server_preferred_address_config);
    server_preferred_address_config_ =
        server_preferred_address_config_factory.createServerPreferredAddressConfig(
            *Config::Utility::translateToFactoryConfig(config.server_preferred_address_config(),
                                                       validation_visitor,
                                                       server_preferred_address_config_factory),
            validation_visitor, context_.serverFactoryContext());
  }

  if (!Runtime::runtimeFeatureEnabled("envoy.restart_features.defer_worker_routing_init")) {
    creation_status = has_stateful_packet_routing_
                          ? absl::InvalidArgumentError(fmt::format(
                                "connection_id_generator {} requires "
                                "envoy.restart_features.defer_worker_routing_init to be enabled",
                                cid_generator_config_.name()))
                          : initializeCidGeneratorAndWorkerRouting();
  }
}

absl::Status ActiveQuicListenerFactory::initializeWorkerRouting(
    absl::Span<const Network::ListenSocketFactoryPtr> socket_factories) {
  // Already initialized in the constructor, options were applied via socketOptions().
  ASSERT(Runtime::runtimeFeatureEnabled("envoy.restart_features.defer_worker_routing_init"));

  auto& cid_generator_config_factory =
      Config::Utility::getAndCheckFactory<EnvoyQuicConnectionIdGeneratorConfigFactory>(
          cid_generator_config_);

  for (const auto& factory : socket_factories) {
    absl::StatusOr<EnvoyQuicConnectionIdGeneratorFactoryPtr> cid_generator_factory =
        cid_generator_config_factory.createQuicConnectionIdGeneratorFactoryForReuseportGroup(
            *Config::Utility::translateToFactoryConfig(cid_generator_config_,
                                                       context_.messageValidationVisitor(),
                                                       cid_generator_config_factory),
            context_, *factory);
    RETURN_IF_NOT_OK_REF(cid_generator_factory.status());

    const auto options = std::make_shared<Network::Socket::Options>();
    absl::StatusOr<WorkerRouting> worker_routing =
        createWorkerRouting(std::move(cid_generator_factory.value()), *options);
    RETURN_IF_NOT_OK_REF(worker_routing.status());

    // Server validation creates no sockets.
    if (context_.serverFactoryContext().options().mode() == Server::Mode::Validate) {
      continue;
    }

    for (uint32_t i = 0; i < concurrency_; i++) {
      auto socket = factory->getListenSocket(i);
      if (!Network::Socket::applyOptions(options, *socket,
                                         envoy::config::core::v3::SocketOption::STATE_BOUND)) {
        return absl::InvalidArgumentError(
            fmt::format("cannot apply listener factory socket options on socket: {}",
                        socket->connectionInfoProvider().localAddress()->asString()));
      }
      if (worker_routing->kernel_worker_routing_) {
        RETURN_IF_NOT_OK(worker_routing->cid_generator_factory_->registerWorkerSocket(i, *socket));
      }
    }

    reuseport_group_worker_routing_.emplace(reuseportGroupKey(*factory->localAddress()),
                                            std::move(worker_routing.value()));
  }

  return absl::OkStatus();
}

Network::ConnectionHandler::ActiveUdpListenerPtr ActiveQuicListenerFactory::createActiveUdpListener(
    Runtime::Loader& runtime, uint32_t worker_index, Network::UdpConnectionHandler& parent,
    Network::SocketSharedPtr&& listen_socket_ptr, Event::Dispatcher& dispatcher,
    Network::ListenerConfig& config) {
  ASSERT(crypto_server_stream_factory_.has_value());
  if (server_preferred_address_config_ != nullptr) {
    const EnvoyQuicServerPreferredAddressConfig::Addresses addresses =
        server_preferred_address_config_->getServerPreferredAddresses(
            listen_socket_ptr->connectionInfoProvider().localAddress());
    if (addresses.ipv4_.IsInitialized()) {
      ENVOY_BUG(addresses.ipv4_.host().address_family() == quiche::IpAddressFamily::IP_V4,
                absl::StrCat("Configured IPv4 server's preferred address isn't a v4 address:",
                             addresses.ipv4_.ToString()));
      if (addresses.dnat_ipv4_.IsInitialized()) {
        ENVOY_BUG(
            addresses.dnat_ipv4_.host().address_family() == quiche::IpAddressFamily::IP_V4,
            absl::StrCat("Configured IPv4 server's preferred DNAT address isn't a v4 address:",
                         addresses.dnat_ipv4_.ToString()));
        quic_config_.SetIPv4AlternateServerAddressForDNat(addresses.ipv4_, addresses.dnat_ipv4_);
      } else {
        quic_config_.SetIPv4AlternateServerAddressToSend(addresses.ipv4_);
      }
    }

    if (addresses.ipv6_.IsInitialized()) {
      ENVOY_BUG(addresses.ipv6_.host().address_family() == quiche::IpAddressFamily::IP_V6,
                absl::StrCat("Configured IPv6 server's preferred address isn't a v6 address:",
                             addresses.ipv6_.ToString()));
      if (addresses.dnat_ipv6_.IsInitialized()) {
        ENVOY_BUG(
            addresses.dnat_ipv6_.host().address_family() == quiche::IpAddressFamily::IP_V6,
            absl::StrCat("Configured IPv6 server's preferred DNAT address isn't a v6 address:",
                         addresses.dnat_ipv6_.ToString()));
        quic_config_.SetIPv6AlternateServerAddressForDNat(addresses.ipv6_, addresses.dnat_ipv6_);
      } else {
        quic_config_.SetIPv6AlternateServerAddressToSend(addresses.ipv6_);
      }
    }
  }

  const WorkerRouting& worker_routing =
      workerRouting(*listen_socket_ptr->connectionInfoProvider().localAddress());

  return createActiveQuicListener(
      runtime, worker_index, concurrency_, dispatcher, parent, std::move(listen_socket_ptr), config,
      quic_config_, worker_routing.kernel_worker_routing_, enabled_, quic_stat_names_,
      packets_to_read_to_connection_count_ratio_, crypto_server_stream_factory_.value(),
      proof_source_factory_.value(),
      worker_routing.cid_generator_factory_->createQuicConnectionIdGenerator(worker_index));
}

Network::ConnectionHandler::ActiveUdpListenerPtr
ActiveQuicListenerFactory::createActiveQuicListener(
    Runtime::Loader& runtime, uint32_t worker_index, uint32_t concurrency,
    Event::Dispatcher& dispatcher, Network::UdpConnectionHandler& parent,
    Network::SocketSharedPtr&& listen_socket, Network::ListenerConfig& listener_config,
    const quic::QuicConfig& quic_config, bool kernel_worker_routing,
    const envoy::config::core::v3::RuntimeFeatureFlag& enabled, QuicStatNames& quic_stat_names,
    uint32_t packets_to_read_to_connection_count_ratio,
    EnvoyQuicCryptoServerStreamFactoryInterface& crypto_server_stream_factory,
    EnvoyQuicProofSourceFactoryInterface& proof_source_factory,
    QuicConnectionIdGeneratorPtr&& cid_generator) {
  const QuicConnectionIdWorkerSelector& worker_selector =
      workerRouting(*listen_socket->connectionInfoProvider().localAddress()).worker_selector_;
  bool enable_session_idle_list = false;
  for (const auto& action :
       context_.serverFactoryContext().bootstrap().overload_manager().actions()) {
    if (action.name() == Server::OverloadActionNames::get().CloseIdleHttpConnections) {
      enable_session_idle_list = true;
      break;
    }
  }
  return std::make_unique<ActiveQuicListener>(
      runtime, worker_index, concurrency, dispatcher, parent, std::move(listen_socket),
      listener_config, quic_config, kernel_worker_routing, enabled, quic_stat_names,
      packets_to_read_to_connection_count_ratio, crypto_server_stream_factory, proof_source_factory,
      std::move(cid_generator), worker_selector,
      makeOptRefFromPtr(connection_debug_visitor_factory_.get()), cert_compression_,
      reject_new_connections_, enable_session_idle_list);
}

absl::StatusOr<Extensions::TransportSockets::Tls::CertCompression::Algorithms>
ActiveQuicListenerFactory::certCompressionForListener(
    const envoy::config::listener::v3::Listener& config,
    ProtobufMessage::ValidationVisitor& validation_visitor) {
  using Extensions::TransportSockets::Tls::CertCompression;
  std::optional<CertCompression::Algorithms> result;
  auto add = [&](const envoy::config::listener::v3::FilterChain& filter_chain) -> absl::Status {
    envoy::extensions::transport_sockets::quic::v3::QuicDownstreamTransport quic_transport;
    RETURN_IF_NOT_OK(Config::Utility::translateOpaqueConfig(
        filter_chain.transport_socket().typed_config(), validation_visitor, quic_transport));
    const CertCompression::Algorithms algorithms = CertCompression::enabledAlgorithms(
        quic_transport.downstream_tls_context().common_tls_context().certificate_compression(),
        /*quic=*/true);
    if (result.has_value() && *result != algorithms) {
      return absl::InvalidArgumentError(
          fmt::format("All filter chains of QUIC listener '{}' must use the same "
                      "certificate_compression",
                      config.name()));
    }
    result = algorithms;
    return absl::OkStatus();
  };
  for (const auto& filter_chain : config.filter_chains()) {
    RETURN_IF_NOT_OK(add(filter_chain));
  }
  if (config.has_default_filter_chain()) {
    RETURN_IF_NOT_OK(add(config.default_filter_chain()));
  }
  return result.value_or(CertCompression::enabledAlgorithms({}, /*quic=*/true));
}

absl::Status ActiveQuicListenerFactory::initializeCidGeneratorAndWorkerRouting() {
  ASSERT(legacy_worker_routing_.cid_generator_factory_ == nullptr);

  auto& cid_generator_config_factory =
      Config::Utility::getAndCheckFactory<EnvoyQuicConnectionIdGeneratorConfigFactory>(
          cid_generator_config_);

  EnvoyQuicConnectionIdGeneratorFactoryPtr cid_generator_factory =
      cid_generator_config_factory.createQuicConnectionIdGeneratorFactory(
          *Config::Utility::translateToFactoryConfig(cid_generator_config_,
                                                     context_.messageValidationVisitor(),
                                                     cid_generator_config_factory),
          context_.messageValidationVisitor(), context_);
  absl::StatusOr<WorkerRouting> worker_routing =
      createWorkerRouting(std::move(cid_generator_factory), *options_);
  RETURN_IF_NOT_OK_REF(worker_routing.status());

  legacy_worker_routing_ = std::move(worker_routing.value());
  return absl::OkStatus();
}

absl::StatusOr<ActiveQuicListenerFactory::WorkerRouting>
ActiveQuicListenerFactory::createWorkerRouting(
    EnvoyQuicConnectionIdGeneratorFactoryPtr cid_generator_factory,
    Network::Socket::Options& options) {
  if (disable_kernel_bpf_packet_routing_for_test_ && has_stateful_packet_routing_) {
    return absl::FailedPreconditionError(
        "a stateful connection_id_generator requires kernel packet routing");
  }
  WorkerRouting worker_routing;
  worker_routing.worker_selector_ =
      cid_generator_factory->getCompatibleConnectionIdWorkerSelector(concurrency_);

  if (!disable_kernel_bpf_packet_routing_for_test_) {
    if (concurrency_ > 1 || has_stateful_packet_routing_) {
      absl::StatusOr<Network::Socket::OptionConstSharedPtr> option =
          cid_generator_factory->createCompatibleLinuxBpfSocketOption(concurrency_);
      if (option.ok()) {
        worker_routing.kernel_worker_routing_ = true;
        ASSERT(option.value() != nullptr);
        options.push_back(std::move(option.value()));
      } else if (absl::IsUnimplemented(option.status())) {
        ENVOY_LOG(warn,
                  "Efficient routing of QUIC packets to the correct worker is not supported or "
                  "not implemented by Envoy on this platform or by the configured "
                  "connection_id_generator. QUIC performance may be degraded.");
      } else {
        return option.status();
      }
    } else {
      ENVOY_LOG(info, "Not applying BPF because concurrency is 1");
      worker_routing.kernel_worker_routing_ = true;
    }
  }

  worker_routing.cid_generator_factory_ = std::move(cid_generator_factory);
  return worker_routing;
}

const ActiveQuicListenerFactory::WorkerRouting&
ActiveQuicListenerFactory::workerRouting(const Network::Address::Instance& listen_address) const {
  if (!Runtime::runtimeFeatureEnabled("envoy.restart_features.defer_worker_routing_init")) {
    ASSERT(legacy_worker_routing_.cid_generator_factory_ != nullptr);
    return legacy_worker_routing_;
  }

  auto it = reuseport_group_worker_routing_.find(reuseportGroupKey(listen_address));
  ASSERT(it != reuseport_group_worker_routing_.end());
  return it->second;
}

} // namespace Quic
} // namespace Envoy
