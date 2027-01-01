#include <cstdlib>
#include <memory>
#include <vector>

#include "envoy/buffer/buffer.h"
#include "envoy/config/listener/v3/quic_config.pb.validate.h"
#include "envoy/network/exception.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/http/utility.h"
#include "source/common/listener_manager/connection_handler_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/listen_socket_impl.h"
#include "source/common/network/socket_option_factory.h"
#include "source/common/network/udp_packet_writer_handler_impl.h"
#include "source/common/network/utility.h"
#include "source/common/quic/active_quic_listener.h"
#include "source/common/quic/envoy_quic_clock.h"
#include "source/common/quic/envoy_quic_packet_writer.h"
#include "source/common/quic/envoy_quic_utils.h"
#include "source/common/quic/quic_packet_writer_interface.h"
#include "source/common/quic/udp_gso_batch_writer.h"
#include "source/common/runtime/runtime_impl.h"
#include "source/extensions/quic/crypto_stream/envoy_quic_crypto_server_stream.h"
#include "source/extensions/quic/proof_source/envoy_quic_proof_source_factory_impl.h"
#include "source/server/configuration_impl.h"
#include "source/server/process_context_impl.h"

#include "test/common/quic/fake_quic_packet_writer.h"
#include "test/common/quic/mock_quic_connection_id_generator_factory.h"
#include "test/common/quic/test_proof_source.h"
#include "test/common/quic/test_utils.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/server/listener_factory_context.h"
#include "test/mocks/ssl/mocks.h"
#include "test/test_common/environment.h"
#include "test/test_common/logging.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/registry.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/time/time.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "quiche/quic/core/crypto/crypto_protocol.h"
#include "quiche/quic/test_tools/crypto_test_utils.h"
#include "quiche/quic/test_tools/quic_crypto_server_config_peer.h"
#include "quiche/quic/test_tools/quic_dispatcher_peer.h"
#include "quiche/quic/test_tools/quic_test_utils.h"

using testing::Return;
using testing::ReturnRef;
using testing::StrictMock;

namespace Envoy {
namespace Quic {

namespace {
constexpr int kECT1 = 1; // This is an Explicit Congestion Notification
                         // code point defined in RFC3168.
} // namespace

namespace {
class TestProcessObject : public ProcessObject {};
} // namespace

// A test quic listener that exits after processing one round of packets.
class TestActiveQuicListener : public ActiveQuicListener {
  using ActiveQuicListener::ActiveQuicListener;

  void onReadReady() override {
    ActiveQuicListener::onReadReady();
    dispatcher().post([this] { dispatcher().exit(); });
  }
};

uint32_t testWorkerSelector(const Buffer::Instance&, uint32_t default_value) {
  return default_value;
}

class TestActiveQuicListenerFactory : public ActiveQuicListenerFactory {
public:
  using ActiveQuicListenerFactory::ActiveQuicListenerFactory;

protected:
  Network::ConnectionHandler::ActiveUdpListenerPtr createActiveQuicListener(
      Runtime::Loader& runtime, uint32_t worker_index, uint32_t concurrency,
      Event::Dispatcher& dispatcher, Network::UdpConnectionHandler& parent,
      Network::SocketSharedPtr&& listen_socket, Network::ListenerConfig& listener_config,
      const quic::QuicConfig& quic_config, bool kernel_worker_routing,
      const envoy::config::core::v3::RuntimeFeatureFlag& enabled, QuicStatNames& quic_stat_names,
      uint32_t packets_to_read_to_connection_count_ratio,
      EnvoyQuicCryptoServerStreamFactoryInterface& crypto_server_stream_factory,
      EnvoyQuicProofSourceFactoryInterface& proof_source_factory,
      QuicConnectionIdGeneratorPtr&& cid_generator) override {
    return std::make_unique<TestActiveQuicListener>(
        runtime, worker_index, concurrency, dispatcher, parent, std::move(listen_socket),
        listener_config, quic_config, kernel_worker_routing, enabled, quic_stat_names,
        packets_to_read_to_connection_count_ratio, crypto_server_stream_factory,
        proof_source_factory, std::move(cid_generator), testWorkerSelector, std::nullopt,
        cert_compression_);
  }
};

class ActiveQuicListenerPeer {
public:
  static EnvoyQuicDispatcher* quicDispatcher(ActiveQuicListener& listener) {
    return listener.quic_dispatcher_.get();
  }

  static quic::QuicCryptoServerConfig& cryptoConfig(ActiveQuicListener& listener) {
    return *listener.crypto_config_;
  }

  static bool enabled(ActiveQuicListener& listener) { return listener.enabled_->enabled(); }

  static Network::Socket& socket(ActiveQuicListener& listener) { return listener.listen_socket_; }

  static uint32_t getMaxSessionsPerEventLoop(ActiveQuicListener& listener) {
    return listener.max_sessions_per_event_loop_;
  }
};

class ActiveQuicListenerFactoryPeer {
public:
  static EnvoyQuicConnectionDebugVisitorFactoryInterfaceOptRef
  debugVisitorFactory(ActiveQuicListenerFactory& factory) {
    return makeOptRefFromPtr(factory.connection_debug_visitor_factory_.get());
  }
  static EnvoyQuicConnectionIdGeneratorFactory*
  cidGeneratorFactory(ActiveQuicListenerFactory& factory,
                      const Network::Address::Instance& address) {
    return factory.workerRouting(address).cid_generator_factory_.get();
  }
  static bool kernelWorkerRouting(ActiveQuicListenerFactory& factory,
                                  const Network::Address::Instance& address) {
    return factory.workerRouting(address).kernel_worker_routing_;
  }
  static const QuicConnectionIdWorkerSelector&
  workerSelector(ActiveQuicListenerFactory& factory, const Network::Address::Instance& address) {
    return factory.workerRouting(address).worker_selector_;
  }
};

class ActiveQuicListenerTest : public testing::TestWithParam<Network::Address::IpVersion> {
protected:
  ActiveQuicListenerTest()
      : version_(GetParam()), api_(Api::createApiForTest(simulated_time_system_)),
        dispatcher_(api_->allocateDispatcher("test_thread")), clock_(*dispatcher_),
        local_address_(Network::Test::getAnyAddress(version_, true)),
        connection_handler_(*dispatcher_, std::nullopt),
        transport_socket_factory_(*Quic::QuicServerTransportSocketFactory::create(
            /*enable_early_data=*/true, /*enable_resumption=*/true, *store_.rootScope(),
            std::make_unique<NiceMock<Ssl::MockServerContextConfig>>(), ssl_context_manager_)),
        quic_version_(quic::CurrentSupportedHttp3Versions()[0]),
        quic_stat_names_(listener_config_.listenerScope().symbolTable()) {}

  template <typename A, typename B>
  std::unique_ptr<A> staticUniquePointerCast(std::unique_ptr<B>&& source) {
    return std::unique_ptr<A>{static_cast<A*>(source.release())};
  }

  void SetUp() override {
    envoy::config::bootstrap::v3::LayeredRuntime config;
    config.add_layers()->mutable_admin_layer();
    listen_socket_ =
        std::make_shared<Network::UdpListenSocket>(local_address_, nullptr, /*bind*/ true);
    listen_socket_->addOptions(Network::SocketOptionFactory::buildIpPacketInfoOptions());
    listen_socket_->addOptions(Network::SocketOptionFactory::buildRxQueueOverFlowOptions());
    ASSERT_TRUE(Network::Socket::applyOptions(listen_socket_->options(), *listen_socket_,
                                              envoy::config::core::v3::SocketOption::STATE_BOUND));
    EXPECT_CALL(*static_cast<Network::MockListenSocketFactory*>(
                    listener_config_.socket_factories_[0].get()),
                getListenSocket(_))
        .WillRepeatedly(Return(listen_socket_));
    EXPECT_CALL(*static_cast<Network::MockListenSocketFactory*>(
                    listener_config_.socket_factories_[0].get()),
                localAddress())
        .WillRepeatedly(ReturnRef(listen_socket_->connectionInfoProvider().localAddress()));

    // Use UdpGsoBatchWriter to perform non-batched writes for the purpose of this test, if it is
    // supported.
    ON_CALL(listener_config_, udpListenerConfig())
        .WillByDefault(Return(Network::UdpListenerConfigOptRef(udp_listener_config_)));
    ON_CALL(udp_listener_config_, packetWriterFactory())
        .WillByDefault(ReturnRef(udp_packet_writer_factory_));
    ON_CALL(udp_packet_writer_factory_, createUdpPacketWriter(_, _, _, _))
        .WillByDefault([&](Network::IoHandle& io_handle, Stats::Scope& scope,
                           Envoy::Event::Dispatcher&,
                           absl::AnyInvocable<void() &&>) -> Network::UdpPacketWriterPtr {
#if UDP_GSO_BATCH_WRITER_COMPILETIME_SUPPORT
          return std::make_unique<Quic::UdpGsoBatchWriter>(io_handle, scope);
#else
          UNREFERENCED_PARAMETER(scope);
          return std::make_unique<Network::UdpDefaultWriter>(io_handle);
#endif
        });
  }

  void initialize() {
    listener_factory_ = createQuicListenerFactory(yamlForQuicConfig());
    EXPECT_CALL(listener_config_, filterChainManager())
        .WillRepeatedly(ReturnRef(filter_chain_manager_));
    EXPECT_OK(listener_factory_->initializeWorkerRouting(listener_config_.socket_factories_));
    quic_listener_ =
        staticUniquePointerCast<ActiveQuicListener>(listener_factory_->createActiveUdpListener(
            scoped_runtime_.loader(), 0, connection_handler_,
            listener_config_.socket_factories_[0]->getListenSocket(0), *dispatcher_,
            listener_config_));
    quic_dispatcher_ = ActiveQuicListenerPeer::quicDispatcher(*quic_listener_);
    quic::QuicCryptoServerConfig& crypto_config =
        ActiveQuicListenerPeer::cryptoConfig(*quic_listener_);
    quic::test::QuicCryptoServerConfigPeer crypto_config_peer(&crypto_config);
    auto proof_source = std::make_unique<TestProofSource>();
    filter_chain_ = &proof_source->filterChain();
    crypto_config_peer.ResetProofSource(std::move(proof_source));
    simulated_time_system_.advanceTimeAndRun(std::chrono::milliseconds(100), *dispatcher_,
                                             Event::Dispatcher::RunType::NonBlock);

    // The state of whether client hellos can be buffered or not is different before and after
    // the first packet processed by the listener. This only matters in tests. Force an event
    // to get it into a consistent state.
    dispatcher_->post([this]() { quic_listener_->onReadReady(); });

    // Run until one read has been processed: the fake listener handles loop exit.
    dispatcher_->run(Event::Dispatcher::RunType::Block);
  }

  Network::ActiveUdpListenerFactoryPtr createQuicListenerFactory(const std::string& yaml) {
    envoy::config::listener::v3::QuicProtocolOptions options;
    TestUtility::loadFromYamlAndValidate(yaml, options);
    absl::Status creation_status = absl::OkStatus();
    auto factory = std::make_unique<TestActiveQuicListenerFactory>(
        options, /*concurrency=*/1, quic_stat_names_, validation_visitor_, context_,
        Extensions::TransportSockets::Tls::CertCompression::enabledAlgorithms({}, true),
        creation_status);
    EXPECT_OK(creation_status);
    return factory;
  }

  void maybeConfigureMocks(int connection_count) {
    EXPECT_CALL(filter_chain_manager_, findFilterChain(_, _))
        .Times(connection_count)
        .WillRepeatedly(Return(filter_chain_));
    EXPECT_CALL(listener_config_, filterChainFactory()).Times(connection_count * 2);
    EXPECT_CALL(listener_config_.filter_chain_factory_, createQuicListenerFilterChain(_))
        .Times(connection_count)
        .WillRepeatedly(Return(true));
    EXPECT_CALL(listener_config_.filter_chain_factory_, createNetworkFilterChain(_, _))
        .Times(connection_count)
        .WillRepeatedly([](Network::Connection& connection,
                           const Filter::NetworkFilterFactoriesList& filter_factories) {
          EXPECT_EQ(1u, filter_factories.size());
          Server::Configuration::FilterChainUtility::buildFilterChain(connection, filter_factories);
          return true;
        });
    EXPECT_CALL(network_connection_callbacks_, onEvent(Network::ConnectionEvent::LocalClose))
        .Times(connection_count);

    testing::Sequence seq;
    for (int i = 0; i < connection_count; ++i) {
      auto read_filter = std::make_shared<Network::MockReadFilter>();
      Filter::NetworkFilterFactoriesList factories;
      factories.push_back(
          std::make_unique<Config::TestExtensionConfigProvider<Network::FilterFactoryCb>>(
              [read_filter, this](Network::FilterManager& filter_manager) {
                filter_manager.addReadFilter(read_filter);
                read_filter->callbacks_->connection().addConnectionCallbacks(
                    network_connection_callbacks_);
              }));

      filter_factories_.push_back(std::move(factories));
      // Stop iteration to avoid calling getRead/WriteBuffer().
      EXPECT_CALL(*read_filter, onNewConnection())
          .WillOnce(Return(Network::FilterStatus::StopIteration));
      read_filters_.push_back(std::move(read_filter));
      // A Sequence must be used to allow multiple EXPECT_CALL().WillOnce()
      // calls for the same object.
      EXPECT_CALL(*filter_chain_, networkFilterFactories())
          .InSequence(seq)
          .WillOnce(ReturnRef(filter_factories_.back()));
      EXPECT_CALL(*filter_chain_, transportSocketFactory())
          .InSequence(seq)
          .WillRepeatedly(ReturnRef(*transport_socket_factory_));
    }
  }

  void sendCHLO(quic::QuicConnectionId connection_id) { sendCHLO(connection_id, false); }

  void sendCHLO(quic::QuicConnectionId connection_id, bool dual_stack) {
    Network::Address::InstanceConstSharedPtr client_address;
    if (dual_stack) {
      client_address = Network::Test::getCanonicalLoopbackAddress(Network::Address::IpVersion::v4);
    } else {
      client_address = Network::Test::getCanonicalLoopbackAddress(version_);
    }
    client_sockets_.push_back(
        std::make_unique<Network::SocketImpl>(Network::Socket::Type::Datagram, client_address,
                                              nullptr, Network::SocketCreationOptions{}));
    // Set outgoing ECN marks on client packets.
    int level = IPPROTO_IP;
    int optname = IP_TOS;
    if (client_address->ip()->version() == Network::Address::IpVersion::v6) {
      level = IPPROTO_IPV6;
      optname = IPV6_TCLASS;
    }
    int value = kECT1;
    client_sockets_.back()->setSocketOption(level, optname, &value, sizeof(value));
    std::vector<Buffer::OwnedImpl> payloads =
        generateChloPacketsToSend(quic_version_, quic_config_, connection_id);
    for (Buffer::OwnedImpl& payload : payloads) {
      Buffer::RawSliceVector slice = payload.getRawSlices();
      ASSERT_EQ(1u, slice.size());
      Network::Address::InstanceConstSharedPtr dest_address;
      if (client_address->ip()->version() == Network::Address::IpVersion::v4) {
        dest_address = std::make_shared<const Network::Address::Ipv4Instance>(
            client_address->ip()->addressAsString(),
            listen_socket_->connectionInfoProvider().localAddress()->ip()->port(),
            &(listen_socket_->connectionInfoProvider().localAddress()->socketInterface()));
      } else {
        dest_address = std::make_shared<const Network::Address::Ipv6Instance>(
            client_address->ip()->addressAsString(),
            listen_socket_->connectionInfoProvider().localAddress()->ip()->port(),
            &(listen_socket_->connectionInfoProvider().localAddress()->socketInterface()));
      }
      // Send a full CHLO to finish 0-RTT handshake.
      auto send_rc = Network::Utility::writeToSocket(client_sockets_.back()->ioHandle(),
                                                     slice.data(), 1, nullptr, *dest_address);
      ASSERT_EQ(slice[0].len_, send_rc.return_value_);
    }
  }

  void readFromClientSockets() {
    for (auto& client_socket : client_sockets_) {
      Buffer::InstancePtr result_buffer(new Buffer::OwnedImpl());
      const uint64_t bytes_to_read = 11;
      uint64_t bytes_read = 0;
      int retry = 0;

      do {
        Api::IoCallUint64Result result =
            client_socket->ioHandle().read(*result_buffer, bytes_to_read - bytes_read);

        if (result.ok()) {
          bytes_read += result.return_value_;
        } else if (retry == 10 || result.err_->getErrorCode() != Api::IoError::IoErrorCode::Again) {
          break;
        }

        if (bytes_read == bytes_to_read) {
          break;
        }

        retry++;
        absl::SleepFor(absl::Milliseconds(10));
      } while (true);
    }
  }

  void TearDown() override {
    if (quic_listener_ != nullptr) {
      quic_listener_->onListenerShutdown();
    }
    // Trigger alarm to fire before listener destruction.
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

protected:
  virtual std::string yamlForQuicConfig() {
    return fmt::format(R"EOF(
    quic_protocol_options:
      initial_connection_window_size: {}
      initial_stream_window_size: {}
    idle_timeout: {}s
    crypto_handshake_timeout: {}s
    enabled:
      default_value: true
      runtime_key: quic.enabled
    packets_to_read_to_connection_count_ratio: 50
    crypto_stream_config:
      name: "envoy.quic.crypto_stream.server.quiche"
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.quic.crypto_stream.v3.CryptoServerStreamConfig
    proof_source_config:
      name: "envoy.quic.proof_source.filter_chain"
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.quic.proof_source.v3.ProofSourceConfig
    save_cmsg_config:
      level: 1
      type: 2
)EOF",
                       connection_window_size_, stream_window_size_, idle_timeout_,
                       handshake_timeout_);
  }

  testing::NiceMock<Server::Configuration::MockListenerFactoryContext> context_;
  TestScopedRuntime scoped_runtime_;
  Network::Address::IpVersion version_;
  Event::SimulatedTimeSystemHelper simulated_time_system_;
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  EnvoyQuicClock clock_;
  Network::Address::InstanceConstSharedPtr local_address_;
  Network::SocketSharedPtr listen_socket_;
  Network::SocketPtr client_socket_;
  std::shared_ptr<Network::MockReadFilter> read_filter_;
  Network::MockConnectionCallbacks network_connection_callbacks_;
  NiceMock<Network::MockUdpListenerConfig> udp_listener_config_;
  NiceMock<Network::MockListenerConfig> listener_config_;
  NiceMock<Network::MockUdpPacketWriterFactory> udp_packet_writer_factory_;
  NiceMock<Ssl::MockContextManager> ssl_context_manager_;
  quic::QuicConfig quic_config_;
  Server::ConnectionHandlerImpl connection_handler_;
  std::unique_ptr<ActiveQuicListener> quic_listener_;
  Network::ActiveUdpListenerFactoryPtr listener_factory_;
  NiceMock<Network::MockListenSocketFactory> socket_factory_;
  EnvoyQuicDispatcher* quic_dispatcher_;

  NiceMock<ThreadLocal::MockInstance> tls_;
  Stats::TestUtil::TestStore store_;
  Random::MockRandomGenerator generator_;
  Random::MockRandomGenerator rand_;
  NiceMock<LocalInfo::MockLocalInfo> local_info_;
  Init::MockManager init_manager_;
  NiceMock<ProtobufMessage::MockValidationVisitor> validation_visitor_;

  std::list<std::unique_ptr<Network::SocketImpl>> client_sockets_;
  std::list<std::shared_ptr<Network::MockReadFilter>> read_filters_;
  Network::MockFilterChainManager filter_chain_manager_;
  // The following two containers must guarantee pointer stability as addresses
  // of elements are saved in expectations before new elements are added.
  std::list<Filter::NetworkFilterFactoriesList> filter_factories_;
  const Network::MockFilterChain* filter_chain_;
  std::unique_ptr<QuicServerTransportSocketFactory> transport_socket_factory_;
  quic::ParsedQuicVersion quic_version_;
  uint32_t connection_window_size_{1024u};
  uint32_t stream_window_size_{1024u};
  float idle_timeout_{5};
  float handshake_timeout_{30};
  QuicStatNames quic_stat_names_;
};

INSTANTIATE_TEST_SUITE_P(ActiveQuicListenerTests, ActiveQuicListenerTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(ActiveQuicListenerTest, ReceiveCHLO) {
  initialize();
#if UDP_GSO_BATCH_WRITER_COMPILETIME_SUPPORT
  EXPECT_TRUE(quic_listener_->udpPacketWriter().isBatchMode());
#else
  EXPECT_FALSE(quic_listener_->udpPacketWriter().isBatchMode());
#endif
  // The listener ignores read error.
  quic_listener_->onReceiveError(Api::IoError::IoErrorCode::InvalidArgument);
  quic::QuicBufferedPacketStore* const buffered_packets =
      quic::test::QuicDispatcherPeer::GetBufferedPackets(quic_dispatcher_);
  maybeConfigureMocks(/* connection_count = */ 1);
  quic::QuicConnectionId connection_id = quic::test::TestConnectionId(1);
  sendCHLO(connection_id);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  EXPECT_FALSE(buffered_packets->HasChlosBuffered());
  EXPECT_NE(0u, quic_dispatcher_->NumSessions());
  EXPECT_EQ(50 * quic_dispatcher_->NumSessions(), quic_listener_->numPacketsExpectedPerEventLoop());
  const quic::QuicSession* session =
      quic::test::QuicDispatcherPeer::FindSession(quic_dispatcher_, connection_id);
  ASSERT(session != nullptr);
  // 1024 is too small for QUICHE, should be adjusted to the minimum supported by QUICHE.
  EXPECT_EQ(quic::kMinimumFlowControlSendWindow, const_cast<quic::QuicSession*>(session)
                                                     ->config()
                                                     ->GetInitialSessionFlowControlWindowToSend());
  EXPECT_EQ(stream_window_size_, const_cast<quic::QuicSession*>(session)
                                     ->config()
                                     ->GetInitialMaxStreamDataBytesIncomingBidirectionalToSend());
  EXPECT_EQ(
      idle_timeout_ * 1000,
      const_cast<quic::QuicSession*>(session)->config()->IdleNetworkTimeout().ToMilliseconds());
  EXPECT_EQ(handshake_timeout_ * 1000, const_cast<quic::QuicSession*>(session)
                                           ->config()
                                           ->max_time_before_crypto_handshake()
                                           .ToMilliseconds());
#ifndef WIN32
  EXPECT_TRUE(
      static_cast<const EnvoyQuicServerConnection*>(session->connection())->actuallyDeferSend());
#endif
  readFromClientSockets();
}

// A hot restart parent's drain check waits for sessions and time-wait state, and keeps the listener
// from accepting new connections.
TEST_P(ActiveQuicListenerTest, HotRestartDrainCheckWaitsForSessionsAndTimeWait) {
  initialize();
  maybeConfigureMocks(/* connection_count = */ 1);
  quic::QuicConnectionId connection_id = quic::test::TestConnectionId(1);
  sendCHLO(connection_id);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  const quic::QuicSession* session =
      quic::test::QuicDispatcherPeer::FindSession(quic_dispatcher_, connection_id);
  ASSERT_NE(session, nullptr);
  readFromClientSockets();
  Network::MockNonDispatchedUdpPacketHandler packet_handler;
  Network::ExtraShutdownListenerOptions options;
  options.non_dispatched_udp_packet_handler_ = packet_handler;
  options.check_hot_restart_drain_ = true;
  quic_listener_->shutdownListener(options);
  EXPECT_TRUE(udp_listener_config_.hot_restart_drain_tracker_->hasPendingWork());
  quic_listener_->resumeListening();
  EXPECT_FALSE(quic_dispatcher_->accept_new_connections());
  const_cast<quic::QuicSession*>(session)->connection()->CloseConnection(
      quic::QUIC_NO_ERROR, "closed by test",
      quic::ConnectionCloseBehavior::SEND_CONNECTION_CLOSE_PACKET);
  EXPECT_EQ(0, quic_dispatcher_->NumSessions());
  EXPECT_FALSE(quic_dispatcher_->isDrained());
  quic_listener_->shutdownListener(options);
  EXPECT_TRUE(udp_listener_config_.hot_restart_drain_tracker_->hasPendingWork());
  simulated_time_system_.advanceTimeAndRun(std::chrono::seconds(300), *dispatcher_,
                                           Event::Dispatcher::RunType::NonBlock);
  quic_listener_->shutdownListener(options);
  EXPECT_TRUE(quic_dispatcher_->isDrained());
  EXPECT_FALSE(udp_listener_config_.hot_restart_drain_tracker_->hasPendingWork());

  Network::ExtraShutdownListenerOptions stop;
  stop.stop_udp_reading_ = true;
  quic_listener_->shutdownListener(stop);
  EXPECT_FALSE(listen_socket_->isOpen());
}

TEST_P(ActiveQuicListenerTest, ReceiveCHLODuringHotRestartShouldForwardPacket) {
  initialize();
  Network::MockNonDispatchedUdpPacketHandler mock_packet_forwarding;
  Network::ExtraShutdownListenerOptions options;
  options.non_dispatched_udp_packet_handler_ = mock_packet_forwarding;
  quic_listener_->shutdownListener(options);
  quic::QuicBufferedPacketStore* const buffered_packets =
      quic::test::QuicDispatcherPeer::GetBufferedPackets(quic_dispatcher_);
  maybeConfigureMocks(/* connection_count = */ 0);
  quic::QuicConnectionId connection_id = quic::test::TestConnectionId(1);
  EXPECT_CALL(mock_packet_forwarding, handle(_, _, _))
      .Times(generateChloPacketsToSend(quic_version_, quic_config_, connection_id).size());
  sendCHLO(connection_id);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  EXPECT_FALSE(buffered_packets->HasChlosBuffered());
  EXPECT_EQ(0u, quic_dispatcher_->NumSessions());
}

TEST_P(ActiveQuicListenerTest, NormalizeTimeouts) {
  idle_timeout_ = 0.0005;      // 0.5ms
  handshake_timeout_ = 0.0009; // 0.9ms

  initialize();
  quic::QuicBufferedPacketStore* const buffered_packets =
      quic::test::QuicDispatcherPeer::GetBufferedPackets(quic_dispatcher_);
  maybeConfigureMocks(/* connection_count = */ 1);
  quic::QuicConnectionId connection_id = quic::test::TestConnectionId(1);
  sendCHLO(connection_id);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  EXPECT_FALSE(buffered_packets->HasChlosBuffered());
  EXPECT_NE(0u, quic_dispatcher_->NumSessions());
  EXPECT_EQ(50 * quic_dispatcher_->NumSessions(), quic_listener_->numPacketsExpectedPerEventLoop());
  const quic::QuicSession* session =
      quic::test::QuicDispatcherPeer::FindSession(quic_dispatcher_, connection_id);
  ASSERT(session != nullptr);
  // 1024 is too small for QUICHE, should be adjusted to the minimum supported by QUICHE.
  EXPECT_EQ(quic::kMinimumFlowControlSendWindow, const_cast<quic::QuicSession*>(session)
                                                     ->config()
                                                     ->GetInitialSessionFlowControlWindowToSend());
  EXPECT_EQ(stream_window_size_, const_cast<quic::QuicSession*>(session)
                                     ->config()
                                     ->GetInitialMaxStreamDataBytesIncomingBidirectionalToSend());
  EXPECT_EQ(
      1u, const_cast<quic::QuicSession*>(session)->config()->IdleNetworkTimeout().ToMilliseconds());
  EXPECT_EQ(5000u, const_cast<quic::QuicSession*>(session)
                       ->config()
                       ->max_time_before_crypto_handshake()
                       .ToMilliseconds());
  readFromClientSockets();
}

TEST_P(ActiveQuicListenerTest, ConfigureReasonableInitialFlowControlWindow) {
  // These initial flow control windows should be accepted by QUIC.
  connection_window_size_ = 64 * 1024;
  stream_window_size_ = 32 * 1024;
  initialize();
  maybeConfigureMocks(/* connection_count = */ 1);
  quic::QuicConnectionId connection_id = quic::test::TestConnectionId(1);
  sendCHLO(connection_id);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  const quic::QuicSession* session =
      quic::test::QuicDispatcherPeer::FindSession(quic_dispatcher_, connection_id);
  ASSERT(session != nullptr);
  EXPECT_EQ(connection_window_size_, const_cast<quic::QuicSession*>(session)
                                         ->config()
                                         ->GetInitialSessionFlowControlWindowToSend());
  EXPECT_EQ(stream_window_size_, const_cast<quic::QuicSession*>(session)
                                     ->config()
                                     ->GetInitialMaxStreamDataBytesIncomingBidirectionalToSend());
  readFromClientSockets();
}

TEST_P(ActiveQuicListenerTest, ProcessBufferedChlos) {
  initialize();
  quic::QuicBufferedPacketStore* const buffered_packets =
      quic::test::QuicDispatcherPeer::GetBufferedPackets(quic_dispatcher_);
  const uint32_t count = (ActiveQuicListener::kNumSessionsToCreatePerLoop * 2) + 1;
  maybeConfigureMocks(count + 1);
  // Create 1 session to increase number of packet to read in the next read event.
  sendCHLO(quic::test::TestConnectionId());
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  EXPECT_NE(0u, quic_dispatcher_->NumSessions());

  // Generate one more CHLO than can be processed immediately.
  for (size_t i = 1; i <= count; ++i) {
    sendCHLO(quic::test::TestConnectionId(i));
  }
  // Wait for 1ms so that as many packets as possible can arrive at the listener.
  absl::SleepFor(absl::Milliseconds(1));
  size_t read_ready = 0;
  // Read all the packets and count how many Read events it took. If all packets
  // arrive within 3 event loops, QUIC stack will defer processing some of them.
  for (; quic_dispatcher_->NumSessions() < count + 1; ++read_ready) {
    dispatcher_->run(Event::Dispatcher::RunType::Block);
  }

  if (read_ready == 3) {
    // The first kNumSessionsToCreatePerLoop were processed immediately, the next
    // kNumSessionsToCreatePerLoop were buffered for the next run of the event loop, and the last
    // one was buffered to the subsequent event loop.
    EXPECT_EQ(2, quic_listener_->eventLoopsWithBufferedChlosForTest());
  }

  for (size_t i = 1; i <= count; ++i) {
    EXPECT_FALSE(buffered_packets->HasBufferedPackets(quic::test::TestConnectionId(i)));
  }
  EXPECT_FALSE(buffered_packets->HasChlosBuffered());
  EXPECT_NE(0u, quic_dispatcher_->NumSessions());
  EXPECT_EQ(50 * quic_dispatcher_->NumSessions(), quic_listener_->numPacketsExpectedPerEventLoop());

  readFromClientSockets();
}

TEST_P(ActiveQuicListenerTest, QuicProcessingDisabledAndEnabled) {
  initialize();
  maybeConfigureMocks(/* connection_count = */ 2);
  EXPECT_TRUE(ActiveQuicListenerPeer::enabled(*quic_listener_));
  sendCHLO(quic::test::TestConnectionId(1));
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  EXPECT_EQ(quic_dispatcher_->NumSessions(), 1);

  scoped_runtime_.mergeValues({{"quic.enabled", " false"}});
  sendCHLO(quic::test::TestConnectionId(2));
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  // If listener was enabled, there should have been session created for active connection.
  EXPECT_EQ(quic_dispatcher_->NumSessions(), 1);
  EXPECT_FALSE(ActiveQuicListenerPeer::enabled(*quic_listener_));

  scoped_runtime_.mergeValues({{"quic.enabled", " true"}});
  sendCHLO(quic::test::TestConnectionId(2));
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  EXPECT_EQ(quic_dispatcher_->NumSessions(), 2);
  EXPECT_TRUE(ActiveQuicListenerPeer::enabled(*quic_listener_));
}

TEST_P(ActiveQuicListenerTest, QuicRejectsAllAndResumes) {
  initialize();
  maybeConfigureMocks(/* connection_count = */ 2);
  EXPECT_FALSE(Runtime::runtimeFeatureEnabled("envoy.reloadable_features.quic_reject_all"));
  sendCHLO(quic::test::TestConnectionId(1));
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  EXPECT_EQ(quic_dispatcher_->NumSessions(), 1);

  // Reject all packet.
  Runtime::maybeSetRuntimeGuard("envoy.reloadable_features.quic_reject_all", true);
  sendCHLO(quic::test::TestConnectionId(2));
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  // No new connection was created.
  EXPECT_EQ(quic_dispatcher_->NumSessions(), 1);

  // Stop rejecting traffic.
  Runtime::maybeSetRuntimeGuard("envoy.reloadable_features.quic_reject_all", false);
  sendCHLO(quic::test::TestConnectionId(2));
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  EXPECT_EQ(quic_dispatcher_->NumSessions(), 2);
  EXPECT_TRUE(ActiveQuicListenerPeer::enabled(*quic_listener_));
}

TEST_P(ActiveQuicListenerTest, EcnReportingIsEnabled) {
  initialize();
  Network::Socket& socket = ActiveQuicListenerPeer::socket(*quic_listener_);
  std::optional<Network::Address::IpVersion> version = socket.ipVersion();
  EXPECT_TRUE(version.has_value());
  int optval = 0;
  socklen_t optlen = sizeof(optval);
  Api::SysCallIntResult rv;
  if (*version == Network::Address::IpVersion::v6) {
    rv = socket.getSocketOption(IPPROTO_IPV6, IPV6_RECVTCLASS, &optval, &optlen);
    EXPECT_EQ(rv.return_value_, 0);
    EXPECT_EQ(optval, 1);
    EXPECT_FALSE(local_address_->ip()->ipv6()->v6only());
#ifdef __APPLE__
    return;
#endif // __APPLE__
  }
  // Check the IPv4 version of the sockopt if the socket is v4 or dual-stack.
  // Platform/ APIs for ECN reporting are poorly documented, but this test
  // should uncover any issues.
  optval = 0;
  rv = socket.getSocketOption(IPPROTO_IP, IP_RECVTOS, &optval, &optlen);
  EXPECT_EQ(rv.return_value_, 0);
  EXPECT_EQ(optval, 1);
}

TEST_P(ActiveQuicListenerTest, EcnReporting) {
  initialize();
  maybeConfigureMocks(/* connection_count = */ 1);
  quic::QuicConnectionId connection_id = quic::test::TestConnectionId(1);
  sendCHLO(connection_id);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  quic::QuicConnection* connection =
      quic::test::QuicDispatcherPeer::GetFirstSessionIfAny(quic_dispatcher_)->connection();
  EXPECT_EQ(connection->connection_id(), quic::test::TestConnectionId(1));
  ASSERT(connection != nullptr);
  const quic::QuicConnectionStats& stats = connection->GetStats();
  EXPECT_EQ(stats.num_ecn_marks_received.ect1, 1);
}

TEST_P(ActiveQuicListenerTest, EcnReportingDualStack) {
  if (local_address_->ip()->version() == Network::Address::IpVersion::v4) {
    return;
  }
  initialize();
  maybeConfigureMocks(/* connection_count = */ 1);
  quic::QuicConnectionId connection_id = quic::test::TestConnectionId(1);
  sendCHLO(connection_id, /*dual_stack=*/true);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  quic::QuicConnection* connection =
      quic::test::QuicDispatcherPeer::GetFirstSessionIfAny(quic_dispatcher_)->connection();
  EXPECT_EQ(connection->connection_id(), quic::test::TestConnectionId(1));
  ASSERT(connection != nullptr);
  const quic::QuicConnectionStats& stats = connection->GetStats();
  EXPECT_EQ(stats.num_ecn_marks_received.ect1, 1);
}

TEST_P(ActiveQuicListenerTest, MaxSessionsPerEventLoopNotConfigured) {
  initialize();
  EXPECT_EQ(ActiveQuicListener::kNumSessionsToCreatePerLoop,
            ActiveQuicListenerPeer::getMaxSessionsPerEventLoop(*quic_listener_));
}

TEST_P(ActiveQuicListenerTest, MaxSessionsPerEventLoopConfigured) {
  const uint32_t max_sessions_per_event_loop = 2;
  envoy::config::listener::v3::UdpListenerConfig udp_listener_config;
  udp_listener_config.mutable_quic_options()->mutable_max_sessions_per_event_loop()->set_value(
      max_sessions_per_event_loop);
  ON_CALL(udp_listener_config_, config()).WillByDefault(ReturnRef(udp_listener_config));
  initialize();
  EXPECT_EQ(max_sessions_per_event_loop,
            ActiveQuicListenerPeer::getMaxSessionsPerEventLoop(*quic_listener_));
}

class ActiveQuicListenerEmptyFlagConfigTest : public ActiveQuicListenerTest {
protected:
  std::string yamlForQuicConfig() override {
    // Do not config flow control windows.
    return R"EOF(
    quic_protocol_options:
      max_concurrent_streams: 10
  )EOF";
  }
};

INSTANTIATE_TEST_SUITE_P(ActiveQuicListenerEmptyFlagConfigTests,
                         ActiveQuicListenerEmptyFlagConfigTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// Quic listener should be enabled by default, if not enabled explicitly in config.
TEST_P(ActiveQuicListenerEmptyFlagConfigTest, ReceiveFullQuicCHLO) {
  initialize();
  quic::QuicBufferedPacketStore* const buffered_packets =
      quic::test::QuicDispatcherPeer::GetBufferedPackets(quic_dispatcher_);
  maybeConfigureMocks(/* connection_count = */ 1);
  quic::QuicConnectionId connection_id = quic::test::TestConnectionId(1);
  sendCHLO(connection_id);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  EXPECT_FALSE(buffered_packets->HasChlosBuffered());
  EXPECT_NE(0u, quic_dispatcher_->NumSessions());
  EXPECT_TRUE(ActiveQuicListenerPeer::enabled(*quic_listener_));
  const quic::QuicSession* session =
      quic::test::QuicDispatcherPeer::FindSession(quic_dispatcher_, connection_id);
  ASSERT(session != nullptr);
  // Check defaults stream and connection flow control window to send.
  EXPECT_EQ(Http3::Utility::OptionsLimits::DEFAULT_INITIAL_CONNECTION_WINDOW_SIZE,
            const_cast<quic::QuicSession*>(session)
                ->config()
                ->GetInitialSessionFlowControlWindowToSend());
  EXPECT_EQ(Http3::Utility::OptionsLimits::DEFAULT_INITIAL_STREAM_WINDOW_SIZE,
            const_cast<quic::QuicSession*>(session)
                ->config()
                ->GetInitialMaxStreamDataBytesIncomingBidirectionalToSend());
  readFromClientSockets();
}

class ActiveQuicListenerFactoryTest : public testing::Test {
protected:
  std::unique_ptr<ActiveQuicListenerFactory>
  createQuicListenerFactory(envoy::config::listener::v3::QuicProtocolOptions options) {
    absl::Status creation_status = absl::OkStatus();
    auto factory = std::make_unique<ActiveQuicListenerFactory>(
        options, /*concurrency=*/1, quic_stat_names_, validation_visitor_, listener_context_,
        Extensions::TransportSockets::Tls::CertCompression::enabledAlgorithms({}, true),
        creation_status);
    EXPECT_OK(creation_status);
    return factory;
  }

  Stats::SymbolTable symbol_table_;
  QuicStatNames quic_stat_names_ = QuicStatNames(symbol_table_);
  NiceMock<ProtobufMessage::MockValidationVisitor> validation_visitor_;
  testing::NiceMock<Server::Configuration::MockListenerFactoryContext> listener_context_;
};

TEST_F(ActiveQuicListenerFactoryTest, NoDebugVisitorConfigured) {
  envoy::config::listener::v3::QuicProtocolOptions options;
  auto factory = createQuicListenerFactory(options);
  EXPECT_EQ(ActiveQuicListenerFactoryPeer::debugVisitorFactory(*factory), std::nullopt);
}

TEST_F(ActiveQuicListenerFactoryTest, DebugVisitorConfigured) {
  envoy::config::listener::v3::QuicProtocolOptions quic_config;
  quic_config.mutable_connection_debug_visitor_config()->set_name(
      "envoy.quic.connection_debug_visitor.mock");
  std::ignore =
      quic_config.mutable_connection_debug_visitor_config()->mutable_typed_config()->PackFrom(
          test::common::config::DummyConfig());
  auto listener_factory = createQuicListenerFactory(quic_config);
  auto debug_visitor_factory =
      ActiveQuicListenerFactoryPeer::debugVisitorFactory(*listener_factory);
  EXPECT_TRUE(debug_visitor_factory.has_value());
}

class ActiveQuicListenerFactoryInitializeWorkerRoutingTest : public ActiveQuicListenerFactoryTest {
protected:
  ActiveQuicListenerFactoryInitializeWorkerRoutingTest() : registration_(config_factory_) {}

  void SetUp() override {
    auto creation_status = absl::OkStatus();
    factory_ = makeFactory(concurrency_, creation_status);
    ASSERT_OK(creation_status);
  }

  std::unique_ptr<ActiveQuicListenerFactory> makeFactory(uint32_t concurrency,
                                                         absl::Status& creation_status) {
    envoy::config::listener::v3::QuicProtocolOptions options;
    options.mutable_connection_id_generator_config()->set_name(
        "envoy.quic.mock_connection_id_generator");
    std::ignore =
        options.mutable_connection_id_generator_config()->mutable_typed_config()->PackFrom(
            test::common::config::DummyConfig());

    return std::make_unique<ActiveQuicListenerFactory>(
        options, concurrency, quic_stat_names_, validation_visitor_, listener_context_,
        Extensions::TransportSockets::Tls::CertCompression::enabledAlgorithms({}, true),
        creation_status);
  }

  StrictMock<MockEnvoyQuicConnectionIdGeneratorFactory>* makeCidGeneratorFactory(
      absl::StatusOr<Network::Socket::OptionConstSharedPtr> option,
      OptRef<Network::ListenSocketFactory> listen_socket_factory = std::nullopt,
      QuicConnectionIdWorkerSelector worker_selector = default_cid_worker_selector_) {
    auto factory = std::make_unique<StrictMock<MockEnvoyQuicConnectionIdGeneratorFactory>>();
    EXPECT_CALL(*factory, createCompatibleLinuxBpfSocketOption(2u)).WillOnce(Return(option));
    EXPECT_CALL(*factory, getCompatibleConnectionIdWorkerSelector(2u))
        .WillOnce(Return(worker_selector));
    EXPECT_CALL(*factory, registerWorkerSocket(_, _))
        .Times(testing::AnyNumber())
        .WillRepeatedly(Return(absl::OkStatus()));

    auto factory_ptr = factory.get();

    if (listen_socket_factory) {
      EXPECT_CALL(config_factory_, createQuicConnectionIdGeneratorFactoryForReuseportGroup(
                                       _, _, testing::Ref(*listen_socket_factory)))
          .WillOnce([factory = factory.release()]() { return absl::WrapUnique(factory); });
    } else {
      EXPECT_CALL(config_factory_, createQuicConnectionIdGeneratorFactory)
          .WillOnce([factory = factory.release()]() { return absl::WrapUnique(factory); });
    }

    return factory_ptr;
  }

  std::vector<Network::SocketSharedPtr> makeSockets() {
    std::vector<Network::SocketSharedPtr> sockets;
    for (size_t i = 0; i < concurrency_; i++) {
      sockets.push_back(std::make_shared<NiceMock<Network::MockListenSocket>>());
    }
    return sockets;
  }

  Network::MockListenSocketFactory*
  makeListenSocketFactory(const std::vector<Network::SocketSharedPtr>& sockets) {
    auto factory = std::make_unique<StrictMock<Network::MockListenSocketFactory>>();
    auto factory_ptr = factory.get();
    socket_factories_.emplace_back(std::move(factory));

    local_addresses_.push_back(std::make_shared<Network::Address::Ipv4Instance>(
        "127.0.0.1", 10000 + socket_factories_.size()));
    EXPECT_CALL(*factory_ptr, localAddress()).WillRepeatedly(ReturnRef(local_addresses_.back()));

    for (size_t i = 0; i < sockets.size(); i++) {
      EXPECT_CALL(*factory_ptr, getListenSocket(i)).WillOnce(Return(sockets[i]));
    }

    return factory_ptr;
  }

  static constexpr auto default_cid_worker_selector_ = [](const Buffer::Instance&, uint32_t) {
    return 77;
  };

  const size_t concurrency_{2};

  std::unique_ptr<ActiveQuicListenerFactory> factory_;

  StrictMock<MockEnvoyQuicConnectionIdGeneratorConfigFactory> config_factory_;
  Registry::InjectFactory<EnvoyQuicConnectionIdGeneratorConfigFactory> registration_;

  std::vector<Network::ListenSocketFactoryPtr> socket_factories_;
  // Must guarantee pointer stability as makeListenSocketFactory binds references to elements.
  std::list<Network::Address::InstanceConstSharedPtr> local_addresses_;
};

TEST_F(ActiveQuicListenerFactoryInitializeWorkerRoutingTest, CreateFactoryAndSetupWorkerRouting) {
  const auto sockets = makeSockets();
  auto* socket_factory = makeListenSocketFactory(sockets);
  const auto& address = *socket_factory->localAddress();

  const auto mock_option = std::make_shared<NiceMock<Network::MockSocketOption>>();
  auto cid_generator_factory = makeCidGeneratorFactory(mock_option, *socket_factory);
  for (size_t i = 0; i < sockets.size(); ++i) {
    EXPECT_CALL(*cid_generator_factory, registerWorkerSocket(i, testing::Ref(*sockets[i])))
        .WillOnce(Return(absl::OkStatus()));
  }

  EXPECT_LOG_NOT_CONTAINS("warn", "Efficient routing of QUIC packets",
                          { ASSERT_OK(factory_->initializeWorkerRouting(socket_factories_)); });

  EXPECT_EQ(ActiveQuicListenerFactoryPeer::cidGeneratorFactory(*factory_, address),
            cid_generator_factory);
  EXPECT_TRUE(factory_->socketOptions()->empty());
  EXPECT_TRUE(ActiveQuicListenerFactoryPeer::kernelWorkerRouting(*factory_, address));

  Buffer::OwnedImpl buffer;
  EXPECT_EQ(ActiveQuicListenerFactoryPeer::workerSelector(*factory_, address)(buffer, 0),
            default_cid_worker_selector_(buffer, 0));
}

TEST_F(ActiveQuicListenerFactoryInitializeWorkerRoutingTest, RegisterWorkerSocketFailure) {
  // Fails at the first socket.
  auto* socket_factory = makeListenSocketFactory({makeSockets().front()});
  auto* cid_generator_factory = makeCidGeneratorFactory(
      std::make_shared<NiceMock<Network::MockSocketOption>>(), *socket_factory);
  EXPECT_CALL(*cid_generator_factory, registerWorkerSocket(0, _))
      .WillOnce(Return(absl::InternalError("test error")));

  const auto status = factory_->initializeWorkerRouting(socket_factories_);
  EXPECT_THAT(status, StatusHelpers::HasStatusCode(absl::StatusCode::kInternal));
  EXPECT_THAT(status, StatusHelpers::HasStatusMessage(testing::HasSubstr("test error")));
}

TEST_F(ActiveQuicListenerFactoryInitializeWorkerRoutingTest, KernelRoutingUnimplementedLogsWarn) {
  auto* socket_factory = makeListenSocketFactory(makeSockets());
  auto* cid_generator_factory =
      makeCidGeneratorFactory(absl::UnimplementedError("test platform"), *socket_factory);
  EXPECT_CALL(*cid_generator_factory, registerWorkerSocket(_, _)).Times(0);

  EXPECT_LOG_CONTAINS("warn", "Efficient routing of QUIC packets",
                      { ASSERT_OK(factory_->initializeWorkerRouting(socket_factories_)); });

  EXPECT_TRUE(factory_->socketOptions()->empty());
  EXPECT_FALSE(ActiveQuicListenerFactoryPeer::kernelWorkerRouting(*factory_,
                                                                  *socket_factory->localAddress()));
}

TEST_F(ActiveQuicListenerFactoryInitializeWorkerRoutingTest, KernelRoutingFailure) {
  auto* socket_factory = makeListenSocketFactory({});
  std::ignore = makeCidGeneratorFactory(absl::InternalError("test error"), *socket_factory);

  auto init_status = absl::OkStatus();
  EXPECT_LOG_NOT_CONTAINS("warn", "Efficient routing of QUIC packets",
                          { init_status = factory_->initializeWorkerRouting(socket_factories_); });

  EXPECT_THAT(init_status, StatusHelpers::HasStatusCode(absl::StatusCode::kInternal));
  EXPECT_THAT(init_status, StatusHelpers::HasStatusMessage(testing::HasSubstr("test error")));
}

TEST_F(ActiveQuicListenerFactoryInitializeWorkerRoutingTest,
       StatefulGeneratorRequiresKernelRouting) {
  config_factory_.is_stateful_ = true;
  auto creation_status = absl::OkStatus();
  factory_ = makeFactory(concurrency_, creation_status);
  EXPECT_OK(creation_status);

  auto* socket_factory = makeListenSocketFactory({});
  EXPECT_CALL(config_factory_, createQuicConnectionIdGeneratorFactoryForReuseportGroup(
                                   _, _, testing::Ref(*socket_factory)))
      .WillOnce([]() {
        return std::make_unique<StrictMock<MockEnvoyQuicConnectionIdGeneratorFactory>>();
      });

  ActiveQuicListenerFactory::setDisableKernelBpfPacketRoutingForTest(true);
  const absl::Status init_status = factory_->initializeWorkerRouting(socket_factories_);
  ActiveQuicListenerFactory::setDisableKernelBpfPacketRoutingForTest(false);
  EXPECT_THAT(init_status, StatusHelpers::HasStatusCode(absl::StatusCode::kFailedPrecondition));
}

TEST_F(ActiveQuicListenerFactoryInitializeWorkerRoutingTest, PostsSocketOptions) {
  const auto mock_option = std::make_shared<NiceMock<Network::MockSocketOption>>();

  std::vector<Network::SocketSharedPtr> sockets;
  for (uint32_t i = 0; i < concurrency_; ++i) {
    sockets.push_back(std::make_shared<NiceMock<Network::MockListenSocket>>());
  }
  std::ignore = makeCidGeneratorFactory(mock_option, *makeListenSocketFactory(sockets));

  std::vector<Network::Socket*> setopt_sockets;
  EXPECT_CALL(*mock_option, setOption(_, envoy::config::core::v3::SocketOption::STATE_BOUND))
      .Times(2)
      .WillRepeatedly([&setopt_sockets](Network::Socket& socket,
                                        envoy::config::core::v3::SocketOption::SocketState) {
        setopt_sockets.push_back(&socket);
        return true;
      });

  EXPECT_OK(factory_->initializeWorkerRouting(socket_factories_));

  EXPECT_EQ(setopt_sockets.size(), sockets.size());
  for (size_t i = 0; i < sockets.size(); ++i) {
    EXPECT_EQ(setopt_sockets[i], sockets[i].get());
  }
}

TEST_F(ActiveQuicListenerFactoryInitializeWorkerRoutingTest, PostsSocketOptionsFailure) {
  const auto mock_option = std::make_shared<NiceMock<Network::MockSocketOption>>();

  std::vector<Network::SocketSharedPtr> sockets;
  sockets.push_back(std::make_shared<NiceMock<Network::MockListenSocket>>());
  std::ignore = makeCidGeneratorFactory(mock_option, *makeListenSocketFactory(sockets));

  EXPECT_CALL(*mock_option, setOption(_, envoy::config::core::v3::SocketOption::STATE_BOUND))
      .WillOnce(Return(false));

  const auto status = factory_->initializeWorkerRouting(socket_factories_);
  EXPECT_THAT(status, StatusHelpers::HasStatusCode(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(status, StatusHelpers::HasStatusMessage(testing::HasSubstr(
                          "cannot apply listener factory socket options on socket: ")));
  EXPECT_THAT(status, StatusHelpers::HasStatusMessage(testing::HasSubstr(
                          sockets.back()->connectionInfoProvider().localAddress()->asString())));
}

// Each reuseport group gets its own connection ID generator factory, so the worker selector and
// kernel worker routing may differ between groups.
TEST_F(ActiveQuicListenerFactoryInitializeWorkerRoutingTest,
       CreatesWorkerRoutingPerReuseportGroup) {
  const auto sockets1 = makeSockets();
  auto* socket_factory1 = makeListenSocketFactory(sockets1);
  const auto option1 = std::make_shared<StrictMock<Network::MockSocketOption>>();
  auto* cid_generator_factory1 = makeCidGeneratorFactory(option1, *socket_factory1);
  for (const auto& socket : sockets1) {
    EXPECT_CALL(*option1, setOption(testing::Ref(*socket),
                                    envoy::config::core::v3::SocketOption::STATE_BOUND))
        .WillOnce(Return(true));
  }

  auto* socket_factory2 = makeListenSocketFactory(makeSockets());
  auto* cid_generator_factory2 =
      makeCidGeneratorFactory(absl::UnimplementedError("test platform"), *socket_factory2,
                              [](const Buffer::Instance&, uint32_t) -> uint32_t { return 1; });

  ASSERT_OK(factory_->initializeWorkerRouting(socket_factories_));

  const auto& address1 = *socket_factory1->localAddress();
  EXPECT_EQ(ActiveQuicListenerFactoryPeer::cidGeneratorFactory(*factory_, address1),
            cid_generator_factory1);
  EXPECT_TRUE(ActiveQuicListenerFactoryPeer::kernelWorkerRouting(*factory_, address1));

  const auto& address2 = *socket_factory2->localAddress();
  EXPECT_EQ(ActiveQuicListenerFactoryPeer::cidGeneratorFactory(*factory_, address2),
            cid_generator_factory2);
  EXPECT_FALSE(ActiveQuicListenerFactoryPeer::kernelWorkerRouting(*factory_, address2));

  Buffer::OwnedImpl buffer;
  EXPECT_EQ(ActiveQuicListenerFactoryPeer::workerSelector(*factory_, address1)(buffer, 0),
            default_cid_worker_selector_(buffer, 0));
  EXPECT_EQ(ActiveQuicListenerFactoryPeer::workerSelector(*factory_, address2)(buffer, 0), 1u);
}

TEST_F(ActiveQuicListenerFactoryInitializeWorkerRoutingTest, ValidateModeSkipsSockets) {
  ON_CALL(listener_context_.server_factory_context_.options_, mode())
      .WillByDefault(Return(Server::Mode::Validate));

  const auto mock_option = std::make_shared<StrictMock<Network::MockSocketOption>>();
  std::ignore = makeCidGeneratorFactory(mock_option, *makeListenSocketFactory({}));

  EXPECT_OK(factory_->initializeWorkerRouting(socket_factories_));
}

TEST_F(ActiveQuicListenerFactoryInitializeWorkerRoutingTest, InitInCtorWhenFlagOff) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.restart_features.defer_worker_routing_init", "false"}});

  auto* socket_factory = makeListenSocketFactory({});
  const auto mock_option = std::make_shared<NiceMock<Network::MockSocketOption>>();
  auto* cid_generator_factory = makeCidGeneratorFactory(mock_option);

  auto creation_status = absl::OkStatus();
  factory_ = makeFactory(concurrency_, creation_status);
  ASSERT_OK(creation_status);

  EXPECT_EQ(ActiveQuicListenerFactoryPeer::cidGeneratorFactory(*factory_,
                                                               *socket_factory->localAddress()),
            cid_generator_factory);

  Buffer::OwnedImpl buffer;
  EXPECT_EQ(ActiveQuicListenerFactoryPeer::workerSelector(
                *factory_, *socket_factory->localAddress())(buffer, 0),
            default_cid_worker_selector_(buffer, 0));
  EXPECT_TRUE(ActiveQuicListenerFactoryPeer::kernelWorkerRouting(*factory_,
                                                                 *socket_factory->localAddress()));
  ASSERT_EQ(factory_->socketOptions()->size(), 1u);
  EXPECT_EQ((*factory_->socketOptions())[0].get(), mock_option.get());
}

TEST_F(ActiveQuicListenerFactoryInitializeWorkerRoutingTest,
       InitInCtorWhenFlagOffUnimplementedLogsWarn) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.restart_features.defer_worker_routing_init", "false"}});

  makeCidGeneratorFactory(absl::UnimplementedError("test platform"));

  auto creation_status = absl::OkStatus();
  EXPECT_LOG_CONTAINS("warn", "Efficient routing of QUIC packets",
                      { factory_ = makeFactory(concurrency_, creation_status); });
  ASSERT_OK(creation_status);
}

TEST_F(ActiveQuicListenerFactoryInitializeWorkerRoutingTest,
       InitInCtorWhenFlagOffKernelRoutingFailure) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.restart_features.defer_worker_routing_init", "false"}});

  makeCidGeneratorFactory(absl::InternalError("test error"));

  auto creation_status = absl::OkStatus();
  EXPECT_LOG_NOT_CONTAINS("warn", "Efficient routing of QUIC packets",
                          { factory_ = makeFactory(concurrency_, creation_status); });
  EXPECT_THAT(creation_status, StatusHelpers::HasStatusCode(absl::StatusCode::kInternal));
  EXPECT_THAT(creation_status, StatusHelpers::HasStatusMessage(testing::HasSubstr("test error")));
}

TEST_F(ActiveQuicListenerFactoryInitializeWorkerRoutingTest,
       InitInCtorWhenFlagOffRejectsStatefulGenerator) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.restart_features.defer_worker_routing_init", "false"}});
  config_factory_.is_stateful_ = true;

  auto creation_status = absl::OkStatus();
  factory_ = makeFactory(concurrency_, creation_status);
  EXPECT_THAT(creation_status, StatusHelpers::HasStatusCode(absl::StatusCode::kInvalidArgument));
}

namespace {

class MockQuicPacketWriterFactory : public QuicPacketWriterFactory {
public:
  MockQuicPacketWriterFactory() = default;
  ~MockQuicPacketWriterFactory() override = default;

  MOCK_METHOD(QuicPacketWriterPtr, createQuicPacketWriter,
              (Network::IoHandle & io_handle, Stats::Scope& scope,
               Envoy::Event::Dispatcher& dispatcher, absl::AnyInvocable<void()> on_can_write_cb,
               uint32_t worker_index),
              (override));
};

} // namespace

TEST_P(ActiveQuicListenerTest, DirectQuicPacketWriterCreation) {
  MockQuicPacketWriterFactory quic_packet_writer_factory;

  // Override the quicPacketWriterFactory mock to return our QUIC factory.
  EXPECT_CALL(udp_listener_config_, quicPacketWriterFactory())
      .WillRepeatedly(Return(&quic_packet_writer_factory));

  // Expect createQuicPacketWriter to be called, and return our dummy writer.
  FakeQuicPacketWriter* raw_writer = nullptr;
  EXPECT_CALL(quic_packet_writer_factory, createQuicPacketWriter(_, _, _, _, _))
      .WillOnce([&raw_writer](Network::IoHandle&, Stats::Scope&, Envoy::Event::Dispatcher&,
                              absl::AnyInvocable<void()>, uint32_t) -> QuicPacketWriterPtr {
        auto writer = std::make_unique<FakeQuicPacketWriter>();
        raw_writer = writer.get();
        return writer;
      });

  // Initialize the listener. This will trigger createQuicPacketWriter.
  initialize();

  // Verify that the dispatcher was initialized with a writer (it shouldn't be null).
  EXPECT_NE(quic_dispatcher_, nullptr);

  // Verify that the listener keeps a member pointing to the created writer.
  EXPECT_EQ(quic_listener_->quicPacketWriter(), raw_writer);
}

TEST_P(ActiveQuicListenerTest, DirectQuicPacketWriterCreationNullWriter) {
  MockQuicPacketWriterFactory quic_packet_writer_factory;

  // Override the quicPacketWriterFactory mock to return our QUIC factory.
  EXPECT_CALL(udp_listener_config_, quicPacketWriterFactory())
      .WillRepeatedly(Return(&quic_packet_writer_factory));

  // Expect createQuicPacketWriter to return nullptr.
  EXPECT_CALL(quic_packet_writer_factory, createQuicPacketWriter(_, _, _, _, _))
      .Times(testing::AnyNumber())
      .WillRepeatedly([]() -> QuicPacketWriterPtr { return nullptr; });

  listener_factory_ = createQuicListenerFactory(yamlForQuicConfig());
  EXPECT_CALL(listener_config_, filterChainManager())
      .WillRepeatedly(ReturnRef(filter_chain_manager_));
  EXPECT_OK(listener_factory_->initializeWorkerRouting(listener_config_.socket_factories_));

  // Creating the listener will trigger IS_ENVOY_BUG.
  EXPECT_ENVOY_BUG(quic_listener_ = staticUniquePointerCast<ActiveQuicListener>(
                       listener_factory_->createActiveUdpListener(
                           scoped_runtime_.loader(), 0, connection_handler_,
                           listener_config_.socket_factories_[0]->getListenSocket(0), *dispatcher_,
                           listener_config_)),
                   "quic_packet_writer_factory failed to create quic_writer");
}

} // namespace Quic
} // namespace Envoy
