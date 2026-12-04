#include <openssl/evp.h>

#include <memory>
#include <optional>
#include <vector>

#include "envoy/buffer/buffer.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/assert.h"
#include "source/common/http/session_idle_list.h"
#include "source/common/listener_manager/connection_handler_impl.h"
#include "source/common/network/listen_socket_impl.h"
#include "source/common/quic/envoy_quic_alarm_factory.h"
#include "source/common/quic/envoy_quic_clock.h"
#include "source/common/quic/envoy_quic_connection_helper.h"
#include "source/common/quic/envoy_quic_dispatcher.h"
#include "source/common/quic/envoy_quic_server_session.h"
#include "source/common/quic/envoy_quic_utils.h"
#include "source/common/quic/quic_server_transport_socket_factory.h"
#include "source/common/runtime/extensible_runtime.h"
#include "source/common/singleton/threadsafe_singleton.h"
#include "source/extensions/quic/crypto_stream/envoy_quic_crypto_server_stream.h"
#include "source/server/configuration_impl.h"

#include "test/common/quic/test_proof_source.h"
#include "test/common/quic/test_utils.h"
#include "test/mocks/config/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/ssl/mocks.h"
#include "test/test_common/environment.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "quiche/quic/core/deterministic_connection_id_generator.h"
#include "quiche/quic/core/quic_dispatcher.h"
#include "quiche/quic/core/quic_packets.h"
#include "quiche/quic/test_tools/crypto_test_utils.h"
#include "quiche/quic/test_tools/quic_dispatcher_peer.h"
#include "quiche/quic/test_tools/quic_test_utils.h"

using testing::AnyNumber;
using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace Quic {

namespace {
const size_t kNumSessionsToCreatePerLoopForTests = 16;
}

class EnvoyQuicDispatcherTest : public testing::TestWithParam<Network::Address::IpVersion>,
                                protected Logger::Loggable<Logger::Id::main> {
public:
  EnvoyQuicDispatcherTest()
      : version_(GetParam()), api_(Api::createApiForTest(time_system_)),
        dispatcher_(api_->allocateDispatcher("test_thread")),
        listen_socket_(std::make_unique<Network::NetworkListenSocket<
                           Network::NetworkSocketTrait<Network::Socket::Type::Datagram>>>(
            Network::Test::getCanonicalLoopbackAddress(version_), nullptr,
            /*bind*/ true)),
        connection_helper_(*dispatcher_), proof_source_(new TestProofSource()),
        crypto_config_(quic::QuicCryptoServerConfig::TESTING, quic::QuicRandom::GetInstance(),
                       std::unique_ptr<TestProofSource>(proof_source_),
                       quic::KeyExchangeSource::Default()),
        version_manager_(quic::CurrentSupportedHttp3Versions()),
        quic_version_(version_manager_.GetSupportedVersions()[0]),
        listener_stats_({ALL_LISTENER_STATS(POOL_COUNTER(listener_config_.listenerScope()),
                                            POOL_GAUGE(listener_config_.listenerScope()),
                                            POOL_HISTOGRAM(listener_config_.listenerScope()))}),
        per_worker_stats_({ALL_PER_HANDLER_LISTENER_STATS(
            POOL_COUNTER_PREFIX(listener_config_.listenerScope(), "worker."),
            POOL_GAUGE_PREFIX(listener_config_.listenerScope(), "worker."))}),
        quic_stat_names_(listener_config_.listenerScope().symbolTable()),
        connection_handler_(*dispatcher_, std::nullopt),
        connection_id_generator_(quic::kQuicDefaultConnectionIdLength),
        envoy_quic_dispatcher_(
            &crypto_config_, quic_config_, &version_manager_,
            std::make_unique<EnvoyQuicConnectionHelper>(*dispatcher_),
            std::make_unique<EnvoyQuicAlarmFactory>(*dispatcher_, *connection_helper_.GetClock()),
            quic::kQuicDefaultConnectionIdLength, connection_handler_, listener_config_,
            listener_stats_, per_worker_stats_, *dispatcher_, *listen_socket_, quic_stat_names_,
            crypto_stream_factory_, connection_id_generator_, std::nullopt,
            std::make_unique<Http::SessionIdleList>(*dispatcher_, listener_stats_)),
        connection_id_(quic::test::TestConnectionId(1)),
        transport_socket_factory_(*QuicServerTransportSocketFactory::create(
            /*enable_early_data=*/true, /*enable_resumption=*/true,
            listener_config_.listenerScope(),
            std::make_unique<NiceMock<Ssl::MockServerContextConfig>>(), ssl_context_manager_)) {
    auto writer = new testing::NiceMock<quic::test::MockPacketWriter>();
    envoy_quic_dispatcher_.InitializeWithWriter(writer);
    EXPECT_CALL(*writer, WritePacket(_, _, _, _, _, _))
        .WillRepeatedly(Return(quic::WriteResult(quic::WRITE_STATUS_OK, 0)));
    EXPECT_CALL(proof_source_->filterChain(), transportSocketFactory())
        .WillRepeatedly(ReturnRef(*transport_socket_factory_));
    EXPECT_CALL(listener_config_, filterChainManager())
        .WillRepeatedly(ReturnRef(filter_chain_manager_));
  }

  void SetUp() override {
    // Advance time a bit because QuicTime regards 0 as uninitialized timestamp.
    time_system_.advanceTimeAndRun(std::chrono::milliseconds(100), *dispatcher_,
                                   Event::Dispatcher::RunType::NonBlock);
    EXPECT_CALL(listener_config_, perConnectionBufferLimitBytes())
        .WillRepeatedly(Return(1024 * 1024));
  }

  void TearDown() override {
    quic::QuicBufferedPacketStore* buffered_packets =
        quic::test::QuicDispatcherPeer::GetBufferedPackets(&envoy_quic_dispatcher_);
    EXPECT_FALSE(buffered_packets->HasChlosBuffered());
    EXPECT_FALSE(buffered_packets->HasBufferedPackets(connection_id_));

    envoy_quic_dispatcher_.Shutdown();
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

  // Creates a single QUIC session whose network filter chain registers `callbacks` as connection
  // callbacks, so that drain notifications delivered to the session can be observed.
  void setUpSessionWithConnectionCallbacks(Network::ConnectionCallbacks& callbacks,
                                           std::shared_ptr<Network::MockReadFilter> read_filter) {
    // Capture the callbacks by address: `callbacks` is a reference parameter that does not outlive
    // this call, while the lambda does.
    drain_filter_factory_.push_back(
        std::make_unique<Config::TestExtensionConfigProvider<Network::FilterFactoryCb>>(
            [cb = &callbacks, read_filter](Network::FilterManager& filter_manager) {
              filter_manager.addReadFilter(read_filter);
              read_filter->callbacks_->connection().addConnectionCallbacks(*cb);
            }));
    EXPECT_CALL(filter_chain_manager_, findFilterChain(_, _))
        .WillRepeatedly(Return(&proof_source_->filterChain()));
    EXPECT_CALL(proof_source_->filterChain(), networkFilterFactories())
        .WillRepeatedly(ReturnRef(drain_filter_factory_));
    EXPECT_CALL(listener_config_.filter_chain_factory_, createQuicListenerFilterChain(_))
        .WillRepeatedly(Return(true));
    EXPECT_CALL(listener_config_.filter_chain_factory_, createNetworkFilterChain(_, _))
        .WillOnce([](Network::Connection& connection,
                     const Filter::NetworkFilterFactoriesList& filter_factories) {
          Server::Configuration::FilterChainUtility::buildFilterChain(connection, filter_factories);
          return true;
        });
    EXPECT_CALL(*read_filter, onNewConnection())
        // Stop iteration to avoid calling getRead/WriteBuffer().
        .WillOnce(Return(Network::FilterStatus::StopIteration));

    const quic::QuicSocketAddress peer_addr(version_ == Network::Address::IpVersion::v4
                                                ? quic::QuicIpAddress::Loopback4()
                                                : quic::QuicIpAddress::Loopback6(),
                                            54321);
    envoy_quic_dispatcher_.ProcessBufferedChlos(kNumSessionsToCreatePerLoopForTests);
    processValidChloPacket(peer_addr);
  }

  void processValidChloPacket(const quic::QuicSocketAddress& peer_addr) {
    // Create a Quic Crypto or TLS1.3 CHLO packet.
    EnvoyQuicClock clock(*dispatcher_);
    std::vector<Buffer::OwnedImpl> payloads =
        generateChloPacketsToSend(quic_version_, quic_config_, connection_id_);
    for (Buffer::OwnedImpl& payload : payloads) {
      Buffer::RawSliceVector slice = payload.getRawSlices();
      ASSERT(slice.size() == 1);
      auto encrypted_packet = std::make_unique<quic::QuicEncryptedPacket>(
          static_cast<char*>(slice[0].mem_), slice[0].len_);
      std::unique_ptr<quic::QuicReceivedPacket> received_packet =
          std::unique_ptr<quic::QuicReceivedPacket>(
              quic::test::ConstructReceivedPacket(*encrypted_packet, clock.Now()));

      envoy_quic_dispatcher_.ProcessPacket(
          envoyIpAddressToQuicSocketAddress(
              listen_socket_->connectionInfoProvider().localAddress()->ip()),
          peer_addr, *received_packet);
    }
  }

  void processValidChloPacketAndCheckStatus(bool should_buffer) {
    quic::QuicSocketAddress peer_addr(version_ == Network::Address::IpVersion::v4
                                          ? quic::QuicIpAddress::Loopback4()
                                          : quic::QuicIpAddress::Loopback6(),
                                      54321);
    quic::QuicBufferedPacketStore* buffered_packets =
        quic::test::QuicDispatcherPeer::GetBufferedPackets(&envoy_quic_dispatcher_);
    if (!should_buffer) {
      // Set QuicDispatcher::new_sessions_allowed_per_event_loop_ to
      // |kNumSessionsToCreatePerLoopForTests| so that received CHLOs can be
      // processed immediately.
      envoy_quic_dispatcher_.ProcessBufferedChlos(kNumSessionsToCreatePerLoopForTests);
      EXPECT_FALSE(buffered_packets->HasChlosBuffered());
      EXPECT_FALSE(buffered_packets->HasBufferedPackets(connection_id_));
    }

    processValidChloPacket(peer_addr);
    if (should_buffer) {
      // Incoming CHLO packet is buffered, because ProcessPacket() is called before
      // ProcessBufferedChlos().
      EXPECT_TRUE(buffered_packets->HasChlosBuffered());
      EXPECT_TRUE(buffered_packets->HasBufferedPackets(connection_id_));

      // Process the buffered CHLO now.
      envoy_quic_dispatcher_.ProcessBufferedChlos(kNumSessionsToCreatePerLoopForTests);
    }

    EXPECT_FALSE(buffered_packets->HasChlosBuffered());
    EXPECT_FALSE(buffered_packets->HasBufferedPackets(connection_id_));

    // A new QUIC connection is created and its filter installed based on self and peer address.
    EXPECT_EQ(1u, envoy_quic_dispatcher_.NumSessions());
    const quic::QuicSession* session =
        quic::test::QuicDispatcherPeer::FindSession(&envoy_quic_dispatcher_, connection_id_);
    ASSERT(session != nullptr);
    EXPECT_TRUE(session->IsEncryptionEstablished());
    EXPECT_EQ(1u, connection_handler_.numConnections());
    auto envoy_connection = static_cast<const EnvoyQuicServerSession*>(session);
    EXPECT_EQ("test.example.com", envoy_connection->requestedServerName());
    EXPECT_EQ(peer_addr, envoyIpAddressToQuicSocketAddress(
                             envoy_connection->connectionInfoProvider().remoteAddress()->ip()));
    ASSERT(envoy_connection->connectionInfoProvider().localAddress() != nullptr);
    EXPECT_EQ(*listen_socket_->connectionInfoProvider().localAddress(),
              *envoy_connection->connectionInfoProvider().localAddress());
    EXPECT_EQ(64 * 1024, envoy_connection->max_inbound_header_list_size());
  }

  class PreparedFilterChainMocks {
  public:
    PreparedFilterChainMocks(EnvoyQuicDispatcherTest& test) {
      filter_factory_.push_back(
          std::make_unique<Config::TestExtensionConfigProvider<Network::FilterFactoryCb>>(
              [&](Network::FilterManager& filter_manager) {
                filter_manager.addReadFilter(read_filter_);
                read_filter_->callbacks_->connection().addConnectionCallbacks(
                    network_connection_callbacks_);
                read_filter_->callbacks_->connection().setConnectionStats(
                    {read_total_, read_current_, write_total_, write_current_, nullptr, nullptr});
              }));
      EXPECT_CALL(test.listener_config_, filterChainManager())
          .WillOnce(ReturnRef(filter_chain_manager_));
      EXPECT_CALL(filter_chain_manager_, findFilterChain(_, _))
          .WillOnce(
              [&test](const Network::ConnectionSocket& socket, const StreamInfo::StreamInfo&) {
                EXPECT_EQ("h3", socket.requestedApplicationProtocols()[0]);
                EXPECT_EQ("test.example.com", socket.requestedServerName());
                return &test.proof_source_->filterChain();
              });
      EXPECT_CALL(test.proof_source_->filterChain(), networkFilterFactories())
          .WillOnce(ReturnRef(filter_factory_));
      EXPECT_CALL(test.listener_config_, filterChainFactory()).Times(2u);
      EXPECT_CALL(test.listener_config_.filter_chain_factory_, createQuicListenerFilterChain(_))
          .WillRepeatedly(Return(true));
      EXPECT_CALL(test.listener_config_.filter_chain_factory_, createNetworkFilterChain(_, _))
          .WillOnce([](Network::Connection& connection,
                       const Filter::NetworkFilterFactoriesList& filter_factories) {
            EXPECT_EQ(1u, filter_factories.size());
            Server::Configuration::FilterChainUtility::buildFilterChain(connection,
                                                                        filter_factories);
            dynamic_cast<EnvoyQuicServerSession&>(connection)
                .set_max_inbound_header_list_size(64 * 1024);
            return true;
          });
      EXPECT_CALL(*read_filter_, onNewConnection())
          // Stop iteration to avoid calling getRead/WriteBuffer().
          .WillOnce(Return(Network::FilterStatus::StopIteration));
      EXPECT_CALL(network_connection_callbacks_, onEvent(Network::ConnectionEvent::LocalClose));
      EXPECT_CALL(write_total_, add(_)).Times(AnyNumber());
    }

  private:
    Network::MockFilterChainManager filter_chain_manager_;
    std::shared_ptr<Network::MockReadFilter> read_filter_{new Network::MockReadFilter()};
    Network::MockConnectionCallbacks network_connection_callbacks_;
    testing::StrictMock<Stats::MockCounter> read_total_;
    testing::StrictMock<Stats::MockGauge> read_current_;
    // Currently QUIC only populates write_total_.
    testing::NiceMock<Stats::MockCounter> write_total_;
    testing::StrictMock<Stats::MockGauge> write_current_;

    Filter::NetworkFilterFactoriesList filter_factory_;
  };

  void processValidChloPacketAndInitializeFilters(bool should_buffer) {
    PreparedFilterChainMocks mocks(*this);
    processValidChloPacketAndCheckStatus(should_buffer);
    // Shutdown() to close the connection.
    envoy_quic_dispatcher_.Shutdown();
  }
  Http::SessionIdleList* getIdleList() {
    return dynamic_cast<Http::SessionIdleList*>(envoy_quic_dispatcher_.idle_session_list());
  }

  void createSession(uint16_t client_port) {
    connection_id_ = quic::test::TestConnectionId(client_port);
    quic::QuicSocketAddress peer_addr(version_ == Network::Address::IpVersion::v4
                                          ? quic::QuicIpAddress::Loopback4()
                                          : quic::QuicIpAddress::Loopback6(),
                                      client_port);
    processValidChloPacket(peer_addr);
  }

protected:
  Network::Address::IpVersion version_;
  Event::SimulatedTimeSystemHelper time_system_;
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  Network::SocketPtr listen_socket_;
  EnvoyQuicConnectionHelper connection_helper_;
  TestProofSource* proof_source_;
  quic::QuicCryptoServerConfig crypto_config_;
  quic::QuicConfig quic_config_;
  quic::QuicVersionManager version_manager_;
  quic::ParsedQuicVersion quic_version_;
  testing::NiceMock<Network::MockListenerConfig> listener_config_;
  Server::ListenerStats listener_stats_;
  Server::PerHandlerListenerStats per_worker_stats_;
  QuicStatNames quic_stat_names_;
  Server::ConnectionHandlerImpl connection_handler_;
  EnvoyQuicCryptoServerStreamFactoryImpl crypto_stream_factory_;
  quic::DeterministicConnectionIdGenerator connection_id_generator_;
  EnvoyQuicDispatcher envoy_quic_dispatcher_;
  quic::QuicConnectionId connection_id_;
  testing::NiceMock<Ssl::MockContextManager> ssl_context_manager_;
  std::unique_ptr<QuicServerTransportSocketFactory> transport_socket_factory_;
  testing::NiceMock<Network::MockFilterChainManager> filter_chain_manager_;
  Filter::NetworkFilterFactoriesList empty_filter_factory_;
  // Used by setUpSessionWithConnectionCallbacks(); a fixture member so the factories outlive the
  // session they build.
  Filter::NetworkFilterFactoriesList drain_filter_factory_;
};

INSTANTIATE_TEST_SUITE_P(EnvoyQuicDispatcherTests, EnvoyQuicDispatcherTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(EnvoyQuicDispatcherTest, CreateNewConnectionUponCHLO) {
  processValidChloPacketAndInitializeFilters(false);
}

TEST_P(EnvoyQuicDispatcherTest, CloseConnectionDuringNetworkFilterInstallation) {
  Network::MockFilterChainManager filter_chain_manager;
  std::shared_ptr<Network::MockReadFilter> read_filter(new Network::MockReadFilter());
  Network::MockConnectionCallbacks network_connection_callbacks;
  testing::StrictMock<Stats::MockCounter> read_total;
  testing::StrictMock<Stats::MockGauge> read_current;
  testing::NiceMock<Stats::MockCounter> write_total;
  EXPECT_CALL(write_total, add(_)).Times(AnyNumber());
  testing::StrictMock<Stats::MockGauge> write_current;

  Filter::NetworkFilterFactoriesList filter_factory;
  filter_factory.push_back(
      std::make_unique<Config::TestExtensionConfigProvider<Network::FilterFactoryCb>>(
          [&](Network::FilterManager& filter_manager) {
            filter_manager.addReadFilter(read_filter);
            read_filter->callbacks_->connection().addConnectionCallbacks(
                network_connection_callbacks);
            read_filter->callbacks_->connection().setConnectionStats(
                {read_total, read_current, write_total, write_current, nullptr, nullptr});
            // This will not close connection right away, but during processing the first packet.
            read_filter->callbacks_->connection().close(Network::ConnectionCloseType::NoFlush);
          }));

  EXPECT_CALL(listener_config_, filterChainManager()).WillOnce(ReturnRef(filter_chain_manager));
  EXPECT_CALL(filter_chain_manager, findFilterChain(_, _))
      .WillOnce(Return(&proof_source_->filterChain()));
  EXPECT_CALL(proof_source_->filterChain(), networkFilterFactories())
      .WillOnce(ReturnRef(filter_factory));
  EXPECT_CALL(listener_config_, filterChainFactory()).Times(2u);
  EXPECT_CALL(listener_config_.filter_chain_factory_, createQuicListenerFilterChain(_))
      .WillRepeatedly(Return(true));
  EXPECT_CALL(listener_config_.filter_chain_factory_, createNetworkFilterChain(_, _))
      .WillOnce([](Network::Connection& connection,
                   const Filter::NetworkFilterFactoriesList& filter_factories) {
        EXPECT_EQ(1u, filter_factories.size());
        Server::Configuration::FilterChainUtility::buildFilterChain(connection, filter_factories);
        return true;
      });
  EXPECT_CALL(*read_filter, onNewConnection())
      // Stop iteration to avoid calling getRead/WriteBuffer().
      .WillOnce(Return(Network::FilterStatus::StopIteration));

  EXPECT_CALL(network_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  // Set QuicDispatcher::new_sessions_allowed_per_event_loop_ to
  // |kNumSessionsToCreatePerLoopForTests| so that received CHLOs can be
  // processed immediately.
  envoy_quic_dispatcher_.ProcessBufferedChlos(kNumSessionsToCreatePerLoopForTests);
  quic::QuicSocketAddress peer_addr(version_ == Network::Address::IpVersion::v4
                                        ? quic::QuicIpAddress::Loopback4()
                                        : quic::QuicIpAddress::Loopback6(),
                                    54321);

  processValidChloPacket(peer_addr);
}

TEST_P(EnvoyQuicDispatcherTest, CloseConnectionDuringListenerFilterInstallation) {
  Network::MockFilterChainManager filter_chain_manager;

  EXPECT_CALL(listener_config_, filterChainFactory());
  // Failure in creating listener filter chain should pause network filter chain installation as
  // well.
  EXPECT_CALL(listener_config_.filter_chain_factory_, createQuicListenerFilterChain(_))
      .WillRepeatedly(Return(false));
  EXPECT_CALL(listener_config_.filter_chain_factory_, createNetworkFilterChain(_, _)).Times(0u);

  // Set QuicDispatcher::new_sessions_allowed_per_event_loop_ to
  // |kNumSessionsToCreatePerLoopForTests| so that received CHLOs can be
  // processed immediately.
  envoy_quic_dispatcher_.ProcessBufferedChlos(kNumSessionsToCreatePerLoopForTests);
  quic::QuicSocketAddress peer_addr(version_ == Network::Address::IpVersion::v4
                                        ? quic::QuicIpAddress::Loopback4()
                                        : quic::QuicIpAddress::Loopback6(),
                                    54321);

  processValidChloPacket(peer_addr);
  EXPECT_EQ(0u, envoy_quic_dispatcher_.NumSessions());
}

TEST_P(EnvoyQuicDispatcherTest, ExtensibleRuntimeProviderNotifiedBeforeListenerFilters) {
  auto provider = std::make_unique<testing::NiceMock<ExtensibleRuntime::MockProvider>>();
  ExtensibleRuntime::MockProvider* provider_ptr = provider.get();
  ScopedInjectableLoader<ExtensibleRuntime::Provider> scoped_provider(std::move(provider));

  bool provider_notified = false;
  EXPECT_CALL(*provider_ptr, onConnectionAccepted(_, _))
      .WillOnce([&provider_notified](const Network::ConnectionSocket& socket,
                                     StreamInfo::StreamInfo& stream_info) {
        EXPECT_EQ("h3", socket.requestedApplicationProtocols()[0]);
        EXPECT_EQ(&socket.connectionInfoProvider(), &stream_info.downstreamAddressProvider());
        provider_notified = true;
      });

  EXPECT_CALL(listener_config_, filterChainFactory());
  // The provider should be notified before the listener filter chain is created. Fail the listener
  // filter chain so that no session is created.
  EXPECT_CALL(listener_config_.filter_chain_factory_, createQuicListenerFilterChain(_))
      .WillOnce([&provider_notified](Network::QuicListenerFilterManager&) {
        EXPECT_TRUE(provider_notified);
        return false;
      });

  // Set QuicDispatcher::new_sessions_allowed_per_event_loop_ to
  // |kNumSessionsToCreatePerLoopForTests| so that received CHLOs can be
  // processed immediately.
  envoy_quic_dispatcher_.ProcessBufferedChlos(kNumSessionsToCreatePerLoopForTests);
  quic::QuicSocketAddress peer_addr(version_ == Network::Address::IpVersion::v4
                                        ? quic::QuicIpAddress::Loopback4()
                                        : quic::QuicIpAddress::Loopback6(),
                                    54321);

  processValidChloPacket(peer_addr);
  EXPECT_EQ(0u, envoy_quic_dispatcher_.NumSessions());
}

TEST_P(EnvoyQuicDispatcherTest, CreateNewConnectionUponBufferedCHLO) {
  processValidChloPacketAndInitializeFilters(true);
}

std::unique_ptr<quic::QuicEncryptedPacket> encryptPacket(const quic::QuicReceivedPacket& packet) {
  return std::make_unique<quic::QuicEncryptedPacket>(packet.data(), packet.length());
}

std::unique_ptr<quic::QuicEncryptedPacket>
testEncryptedPacket(quic::ParsedQuicVersion quic_version,
                    const quic::QuicConnectionId& connection_id, const std::string& data) {
  quic::ParsedQuicVersionVector versions(quic::test::SupportedVersions(quic_version));
  return std::unique_ptr<quic::QuicEncryptedPacket>(quic::test::ConstructEncryptedPacket(
      connection_id, quic::EmptyQuicConnectionId(), true, false, 1, data, true,
      quic::CONNECTION_ID_PRESENT, quic::CONNECTION_ID_ABSENT, quic::PACKET_4BYTE_PACKET_NUMBER,
      &versions));
}

std::unique_ptr<quic::QuicReceivedPacket>
wrapPacket(const quic::QuicEncryptedPacket& encrypted_packet, EnvoyQuicClock& clock) {
  return std::unique_ptr<quic::QuicReceivedPacket>(
      quic::test::ConstructReceivedPacket(encrypted_packet, clock.Now()));
}

TEST_P(EnvoyQuicDispatcherTest, ProcessPacketReturnsFalseForNonDispatchedPacket) {
  EnvoyQuicClock clock(*dispatcher_);
  quic::QuicSocketAddress self_addr = envoyIpAddressToQuicSocketAddress(
      listen_socket_->connectionInfoProvider().localAddress()->ip());
  quic::QuicSocketAddress peer_addr(version_ == Network::Address::IpVersion::v4
                                        ? quic::QuicIpAddress::Loopback4()
                                        : quic::QuicIpAddress::Loopback6(),
                                    54321);
  // Stop accepting new connections before the CHLO.
  envoy_quic_dispatcher_.StopAcceptingNewConnections();
  // Both the CHLO and the subsequent packet for the same connection should be treated
  // as not dispatched.
  auto chlo_packet = wrapPacket(*encryptPacket(*quic::test::GetFirstFlightOfPackets(
                                    quic_version_, quic_config_, connection_id_)[0]),
                                clock);
  EXPECT_FALSE(envoy_quic_dispatcher_.processPacket(self_addr, peer_addr, *chlo_packet));
  auto packet = wrapPacket(*testEncryptedPacket(quic_version_, connection_id_, "hello"), clock);
  EXPECT_FALSE(envoy_quic_dispatcher_.processPacket(self_addr, peer_addr, *packet));
}

TEST_P(EnvoyQuicDispatcherTest, ProcessPacketReturnsTrueForDispatchedPacket) {
  EnvoyQuicClock clock(*dispatcher_);
  PreparedFilterChainMocks mocks(*this);
  quic::QuicSocketAddress self_addr = envoyIpAddressToQuicSocketAddress(
      listen_socket_->connectionInfoProvider().localAddress()->ip());
  quic::QuicSocketAddress peer_addr(version_ == Network::Address::IpVersion::v4
                                        ? quic::QuicIpAddress::Loopback4()
                                        : quic::QuicIpAddress::Loopback6(),
                                    54321);
  std::vector<std::unique_ptr<quic::QuicReceivedPacket>> chlo_packets =
      quic::test::GetFirstFlightOfPackets(quic_version_, quic_config_, connection_id_);
  for (const auto& packet : chlo_packets) {
    auto wrapped_packet = wrapPacket(*encryptPacket(*packet), clock);
    EXPECT_TRUE(envoy_quic_dispatcher_.processPacket(self_addr, peer_addr, *wrapped_packet));
  }
  auto packet = wrapPacket(*testEncryptedPacket(quic_version_, connection_id_, "hello"), clock);
  EXPECT_TRUE(envoy_quic_dispatcher_.processPacket(self_addr, peer_addr, *packet));
  envoy_quic_dispatcher_.ProcessBufferedChlos(kNumSessionsToCreatePerLoopForTests);
  envoy_quic_dispatcher_.Shutdown();
}

TEST_P(EnvoyQuicDispatcherTest, ProcessPacketReturnsTrueForDispatchedPacketOnExistingConnection) {
  EnvoyQuicClock clock(*dispatcher_);
  PreparedFilterChainMocks mocks(*this);
  quic::QuicSocketAddress self_addr = envoyIpAddressToQuicSocketAddress(
      listen_socket_->connectionInfoProvider().localAddress()->ip());
  quic::QuicSocketAddress peer_addr(version_ == Network::Address::IpVersion::v4
                                        ? quic::QuicIpAddress::Loopback4()
                                        : quic::QuicIpAddress::Loopback6(),
                                    54321);
  std::vector<std::unique_ptr<quic::QuicReceivedPacket>> chlo_packets =
      quic::test::GetFirstFlightOfPackets(quic_version_, quic_config_, connection_id_);
  for (const auto& packet : chlo_packets) {
    auto wrapped_packet = wrapPacket(*encryptPacket(*packet), clock);
    EXPECT_TRUE(envoy_quic_dispatcher_.processPacket(self_addr, peer_addr, *wrapped_packet));
  }
  envoy_quic_dispatcher_.ProcessBufferedChlos(kNumSessionsToCreatePerLoopForTests);
  // Stop accepting new connections after processing the CHLO.
  envoy_quic_dispatcher_.StopAcceptingNewConnections();
  // Another packet for the existing connection should still be dispatched successfully.
  auto packet = wrapPacket(*testEncryptedPacket(quic_version_, connection_id_, "hello"), clock);
  EXPECT_TRUE(envoy_quic_dispatcher_.processPacket(self_addr, peer_addr, *packet));
  envoy_quic_dispatcher_.Shutdown();
}

// A draining dispatcher (not accepting) forwards packets for unknown connections, but a
// connection it closed itself is in its time-wait list and must stay with the time-wait manager,
// which re-sends the stored CONNECTION_CLOSE. Forwarding it would make the hot restart child,
// which never knew the connection, answer with a stateless reset.
TEST_P(EnvoyQuicDispatcherTest, ProcessPacketHandlesTimeWaitConnectionLocallyWhenNotAccepting) {
  EnvoyQuicClock clock(*dispatcher_);
  PreparedFilterChainMocks mocks(*this);
  quic::QuicSocketAddress self_addr = envoyIpAddressToQuicSocketAddress(
      listen_socket_->connectionInfoProvider().localAddress()->ip());
  quic::QuicSocketAddress peer_addr(version_ == Network::Address::IpVersion::v4
                                        ? quic::QuicIpAddress::Loopback4()
                                        : quic::QuicIpAddress::Loopback6(),
                                    54321);
  std::vector<std::unique_ptr<quic::QuicReceivedPacket>> chlo_packets =
      quic::test::GetFirstFlightOfPackets(quic_version_, quic_config_, connection_id_);
  for (const auto& packet : chlo_packets) {
    auto wrapped_packet = wrapPacket(*encryptPacket(*packet), clock);
    EXPECT_TRUE(envoy_quic_dispatcher_.processPacket(self_addr, peer_addr, *wrapped_packet));
  }
  envoy_quic_dispatcher_.ProcessBufferedChlos(kNumSessionsToCreatePerLoopForTests);
  ASSERT_EQ(1u, envoy_quic_dispatcher_.NumSessions());

  // Close the connection ourselves: its ID moves to the time-wait list with a CONNECTION_CLOSE.
  quic::QuicSession* session = const_cast<quic::QuicSession*>(
      quic::test::QuicDispatcherPeer::FindSession(&envoy_quic_dispatcher_, connection_id_));
  ASSERT_NE(session, nullptr);
  session->connection()->CloseConnection(
      quic::QUIC_NO_ERROR, "closed by test",
      quic::ConnectionCloseBehavior::SEND_CONNECTION_CLOSE_PACKET);
  quic::QuicTimeWaitListManager* time_wait_list_manager =
      quic::test::QuicDispatcherPeer::GetTimeWaitListManager(&envoy_quic_dispatcher_);
  ASSERT_TRUE(time_wait_list_manager->IsConnectionIdInTimeWait(connection_id_));

  envoy_quic_dispatcher_.StopAcceptingNewConnections();
  // A late packet for the closed connection is handled here (not reported as non-dispatched).
  auto packet = wrapPacket(*testEncryptedPacket(quic_version_, connection_id_, "hello"), clock);
  EXPECT_TRUE(envoy_quic_dispatcher_.processPacket(self_addr, peer_addr, *packet));
  // A packet for a connection this dispatcher never had is still forwarded.
  const quic::QuicConnectionId unknown_id = quic::test::TestConnectionId(4242);
  auto unknown_packet = wrapPacket(*testEncryptedPacket(quic_version_, unknown_id, "hello"), clock);
  EXPECT_FALSE(envoy_quic_dispatcher_.processPacket(self_addr, peer_addr, *unknown_packet));
  envoy_quic_dispatcher_.Shutdown();
}

// The time-wait carve-out is behind a runtime guard; without it every unknown connection ID is
// forwarded, time-wait or not.
TEST_P(EnvoyQuicDispatcherTest, ProcessPacketForwardsTimeWaitConnectionWhenGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.quic_hot_restart_time_wait_before_forward", "false"}});
  EnvoyQuicClock clock(*dispatcher_);
  PreparedFilterChainMocks mocks(*this);
  quic::QuicSocketAddress self_addr = envoyIpAddressToQuicSocketAddress(
      listen_socket_->connectionInfoProvider().localAddress()->ip());
  quic::QuicSocketAddress peer_addr(version_ == Network::Address::IpVersion::v4
                                        ? quic::QuicIpAddress::Loopback4()
                                        : quic::QuicIpAddress::Loopback6(),
                                    54321);
  std::vector<std::unique_ptr<quic::QuicReceivedPacket>> chlo_packets =
      quic::test::GetFirstFlightOfPackets(quic_version_, quic_config_, connection_id_);
  for (const auto& packet : chlo_packets) {
    auto wrapped_packet = wrapPacket(*encryptPacket(*packet), clock);
    EXPECT_TRUE(envoy_quic_dispatcher_.processPacket(self_addr, peer_addr, *wrapped_packet));
  }
  envoy_quic_dispatcher_.ProcessBufferedChlos(kNumSessionsToCreatePerLoopForTests);
  quic::QuicSession* session = const_cast<quic::QuicSession*>(
      quic::test::QuicDispatcherPeer::FindSession(&envoy_quic_dispatcher_, connection_id_));
  ASSERT_NE(session, nullptr);
  session->connection()->CloseConnection(
      quic::QUIC_NO_ERROR, "closed by test",
      quic::ConnectionCloseBehavior::SEND_CONNECTION_CLOSE_PACKET);
  envoy_quic_dispatcher_.StopAcceptingNewConnections();
  auto packet = wrapPacket(*testEncryptedPacket(quic_version_, connection_id_, "hello"), clock);
  EXPECT_FALSE(envoy_quic_dispatcher_.processPacket(self_addr, peer_addr, *packet));
  envoy_quic_dispatcher_.Shutdown();
}

TEST_P(EnvoyQuicDispatcherTest, CloseWithGivenFilterChain) {
  Network::MockFilterChainManager filter_chain_manager;
  std::shared_ptr<Network::MockReadFilter> read_filter(new Network::MockReadFilter());
  Network::MockConnectionCallbacks network_connection_callbacks;
  testing::StrictMock<Stats::MockCounter> read_total;
  testing::StrictMock<Stats::MockGauge> read_current;
  testing::NiceMock<Stats::MockCounter> write_total;
  EXPECT_CALL(write_total, add(_)).Times(AnyNumber());
  testing::StrictMock<Stats::MockGauge> write_current;

  Filter::NetworkFilterFactoriesList filter_factory;
  filter_factory.push_back(
      std::make_unique<Config::TestExtensionConfigProvider<Network::FilterFactoryCb>>(
          [&](Network::FilterManager& filter_manager) {
            filter_manager.addReadFilter(read_filter);
            read_filter->callbacks_->connection().addConnectionCallbacks(
                network_connection_callbacks);
            read_filter->callbacks_->connection().setConnectionStats(
                {read_total, read_current, write_total, write_current, nullptr, nullptr});
          }));

  EXPECT_CALL(listener_config_, filterChainManager()).WillOnce(ReturnRef(filter_chain_manager));
  EXPECT_CALL(filter_chain_manager, findFilterChain(_, _))
      .WillOnce(Return(&proof_source_->filterChain()));
  EXPECT_CALL(proof_source_->filterChain(), networkFilterFactories())
      .WillOnce(ReturnRef(filter_factory));
  EXPECT_CALL(listener_config_, filterChainFactory()).Times(2u);
  EXPECT_CALL(listener_config_.filter_chain_factory_, createQuicListenerFilterChain(_))
      .WillRepeatedly(Return(true));
  EXPECT_CALL(listener_config_.filter_chain_factory_, createNetworkFilterChain(_, _))
      .WillOnce([](Network::Connection& connection,
                   const Filter::NetworkFilterFactoriesList& filter_factories) {
        EXPECT_EQ(1u, filter_factories.size());
        Server::Configuration::FilterChainUtility::buildFilterChain(connection, filter_factories);
        return true;
      });
  EXPECT_CALL(*read_filter, onNewConnection())
      // Stop iteration to avoid calling getRead/WriteBuffer().
      .WillOnce(Return(Network::FilterStatus::StopIteration));

  quic::QuicSocketAddress peer_addr(version_ == Network::Address::IpVersion::v4
                                        ? quic::QuicIpAddress::Loopback4()
                                        : quic::QuicIpAddress::Loopback6(),
                                    54321);
  // Set QuicDispatcher::new_sessions_allowed_per_event_loop_ to
  // |kNumSessionsToCreatePerLoopForTests| so that received CHLOs can be
  // processed immediately.
  envoy_quic_dispatcher_.ProcessBufferedChlos(kNumSessionsToCreatePerLoopForTests);

  processValidChloPacket(peer_addr);

  EXPECT_CALL(network_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  envoy_quic_dispatcher_.closeConnectionsWithFilterChain(&proof_source_->filterChain());
}

TEST_P(EnvoyQuicDispatcherTest, DrainConnectionsWithGivenFilterChains) {
  std::shared_ptr<Network::MockReadFilter> read_filter(new Network::MockReadFilter());
  Network::MockConnectionCallbacks network_connection_callbacks;
  setUpSessionWithConnectionCallbacks(network_connection_callbacks, read_filter);

  // The session belonging to the drained filter chain is notified, and is NOT closed.
  const MonotonicTime start_time = dispatcher_->timeSource().monotonicTime();
  Network::ConnectionDrainEvent observed;
  EXPECT_CALL(network_connection_callbacks, onDrain(_))
      .WillOnce([&observed](Network::ConnectionDrainEvent event) { observed = event; });
  EXPECT_CALL(network_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose)).Times(0);
  const std::list<const Network::FilterChain*> filter_chains{&proof_source_->filterChain()};
  envoy_quic_dispatcher_.drainConnectionsWithFilterChains(
      filter_chains, Network::ConnectionDrainEvent{start_time, Server::DrainStrategy::Immediate});
  EXPECT_EQ(start_time, observed.start_time);
  EXPECT_EQ(Server::DrainStrategy::Immediate, observed.strategy);

  // A filter chain with no sessions is skipped rather than treated as an error.
  Network::MockFilterChain unrelated_filter_chain;
  const std::list<const Network::FilterChain*> unrelated{&unrelated_filter_chain};
  EXPECT_CALL(network_connection_callbacks, onDrain(_)).Times(0);
  envoy_quic_dispatcher_.drainConnectionsWithFilterChains(unrelated,
                                                          Network::ConnectionDrainEvent{});

  EXPECT_CALL(network_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  envoy_quic_dispatcher_.closeConnectionsWithFilterChain(&proof_source_->filterChain());
}

TEST_P(EnvoyQuicDispatcherTest, DrainAllConnectionsNotifiesEverySession) {
  std::shared_ptr<Network::MockReadFilter> read_filter(new Network::MockReadFilter());
  Network::MockConnectionCallbacks network_connection_callbacks;
  setUpSessionWithConnectionCallbacks(network_connection_callbacks, read_filter);

  const MonotonicTime start_time = dispatcher_->timeSource().monotonicTime();
  Network::ConnectionDrainEvent observed;
  EXPECT_CALL(network_connection_callbacks, onDrain(_))
      .WillOnce([&observed](Network::ConnectionDrainEvent event) { observed = event; });
  EXPECT_CALL(network_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose)).Times(0);
  envoy_quic_dispatcher_.drainAllConnections(
      Network::ConnectionDrainEvent{start_time, Server::DrainStrategy::Gradual});
  EXPECT_EQ(start_time, observed.start_time);
  EXPECT_EQ(Server::DrainStrategy::Gradual, observed.strategy);

  // The first event wins: a second notification (a server drain escalating from InboundOnly to
  // All) is dropped rather than re-notifying sessions. The WillOnce() above fails the test if
  // onDrain() fires again.
  envoy_quic_dispatcher_.drainAllConnections(Network::ConnectionDrainEvent{
      start_time + std::chrono::seconds(30), Server::DrainStrategy::Immediate});

  EXPECT_CALL(network_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  envoy_quic_dispatcher_.closeConnectionsWithFilterChain(&proof_source_->filterChain());
}

// A drain callback is allowed to synchronously close its session. Closing the last session of a
// filter chain erases the whole entry from connections_by_filter_chain_ (see
// EnvoyQuicServerSession::OnConnectionClosed()), so the drain must not be iterating that list.
TEST_P(EnvoyQuicDispatcherTest, DrainCallbackClosingSessionIsSafe) {
  std::shared_ptr<Network::MockReadFilter> read_filter(new Network::MockReadFilter());
  Network::MockConnectionCallbacks network_connection_callbacks;
  setUpSessionWithConnectionCallbacks(network_connection_callbacks, read_filter);

  EXPECT_CALL(network_connection_callbacks, onDrain(_))
      .WillOnce([read_filter](Network::ConnectionDrainEvent) {
        read_filter->callbacks_->connection().close(Network::ConnectionCloseType::NoFlush);
      });
  EXPECT_CALL(network_connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  envoy_quic_dispatcher_.drainAllConnections(Network::ConnectionDrainEvent{});
}

TEST_P(EnvoyQuicDispatcherTest, EnvoyQuicCryptoServerStreamHelper) {
  const quic::CryptoHandshakeMessage crypto_message;
  const quic::QuicSocketAddress client_address;
  const quic::QuicSocketAddress peer_address;
  const quic::QuicSocketAddress self_address;

  EnvoyQuicCryptoServerStreamHelper helper;
  EXPECT_ENVOY_BUG(helper.CanAcceptClientHello(crypto_message, client_address, peer_address,
                                               self_address, nullptr),
                   "Unexpected call to CanAcceptClientHello");
}

TEST_P(EnvoyQuicDispatcherTest, TerminateIdleSessionsWhenSaturated) {
  EXPECT_CALL(filter_chain_manager_, findFilterChain(_, _))
      .WillRepeatedly(Return(&proof_source_->filterChain()));
  EXPECT_CALL(listener_config_.filter_chain_factory_, createQuicListenerFilterChain(_))
      .WillRepeatedly(Return(true));
  EXPECT_CALL(listener_config_.filter_chain_factory_, createNetworkFilterChain(_, _))
      .WillRepeatedly(Return(true));
  EXPECT_CALL(proof_source_->filterChain(), networkFilterFactories())
      .WillRepeatedly(ReturnRef(empty_filter_factory_));

  envoy_quic_dispatcher_.ProcessBufferedChlos(kNumSessionsToCreatePerLoopForTests);
  createSession(50000);
  createSession(50001);
  createSession(50002);
  EXPECT_EQ(3u, envoy_quic_dispatcher_.NumSessions());

  getIdleList()->set_max_sessions_to_terminate_in_one_round(1);
  getIdleList()->set_max_sessions_to_terminate_in_one_round_when_saturated(2);
  // Set a large enough gap to verify it's ignored when saturated (which uses 10s).
  getIdleList()->set_min_time_before_termination_allowed(absl::Hours(1));
  time_system_.advanceTimeAndRun(std::chrono::seconds(10), *dispatcher_,
                                 Event::Dispatcher::RunType::NonBlock);
  envoy_quic_dispatcher_.closeIdleQuicConnections(/*is_saturated=*/true);
  EXPECT_EQ(2u, listener_stats_.downstream_cx_overload_close_idle_.value());
  EXPECT_EQ(1u, envoy_quic_dispatcher_.NumSessions());
  envoy_quic_dispatcher_.closeIdleQuicConnections(/*is_saturated=*/true);
  EXPECT_EQ(3u, listener_stats_.downstream_cx_overload_close_idle_.value());
  EXPECT_EQ(0u, envoy_quic_dispatcher_.NumSessions());
}

TEST_P(EnvoyQuicDispatcherTest, TerminateIdleSessionsScaling) {
  EXPECT_CALL(filter_chain_manager_, findFilterChain(_, _))
      .WillRepeatedly(Return(&proof_source_->filterChain()));
  EXPECT_CALL(listener_config_.filter_chain_factory_, createQuicListenerFilterChain(_))
      .WillRepeatedly(Return(true));
  EXPECT_CALL(listener_config_.filter_chain_factory_, createNetworkFilterChain(_, _))
      .WillRepeatedly(Return(true));
  EXPECT_CALL(proof_source_->filterChain(), networkFilterFactories())
      .WillRepeatedly(ReturnRef(empty_filter_factory_));

  envoy_quic_dispatcher_.ProcessBufferedChlos(kNumSessionsToCreatePerLoopForTests);
  createSession(50000);
  createSession(50001);
  createSession(50002);
  EXPECT_EQ(3u, envoy_quic_dispatcher_.NumSessions());

  getIdleList()->set_max_sessions_to_terminate_in_one_round(1);
  getIdleList()->set_max_sessions_to_terminate_in_one_round_when_saturated(2);
  getIdleList()->set_min_time_before_termination_allowed(absl::Milliseconds(10));
  // No time has passed, no session should be closed.
  EXPECT_EQ(3u, envoy_quic_dispatcher_.NumSessions());

  // Sessions have not reach the minimal idle time yet.
  envoy_quic_dispatcher_.closeIdleQuicConnections(/*is_saturated=*/false);
  EXPECT_EQ(0u, listener_stats_.downstream_cx_overload_close_idle_.value());
  EXPECT_EQ(3u, envoy_quic_dispatcher_.NumSessions());

  // Advance time to make sessions idle.
  time_system_.advanceTimeAndRun(std::chrono::milliseconds(10), *dispatcher_,
                                 Event::Dispatcher::RunType::NonBlock);
  envoy_quic_dispatcher_.closeIdleQuicConnections(/*is_saturated=*/false);
  EXPECT_EQ(1u, listener_stats_.downstream_cx_overload_close_idle_.value());
  EXPECT_EQ(2u, envoy_quic_dispatcher_.NumSessions());
}

} // namespace Quic
} // namespace Envoy
