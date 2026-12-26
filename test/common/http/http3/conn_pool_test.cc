#include <chrono>
#include <memory>

#include "source/common/http/http3/conn_pool.h"
#include "source/common/network/transport_socket_options_impl.h"
#include "source/common/quic/quic_client_transport_socket_factory.h"

#include "test/common/http/common.h"
#include "test/common/quic/test_utils.h"
#include "test/common/upstream/utility.h"
#include "test/mocks/common.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/server/overload_manager.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/ssl/mocks.h"
#include "test/mocks/upstream/cluster_info.h"
#include "test/mocks/upstream/host.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/test_runtime.h"

using testing::NiceMock;
using testing::Return;

namespace Envoy {
namespace Http {
namespace Http3 {

class Http3ConnPoolImplPeer {
public:
  static std::list<Envoy::ConnectionPool::ActiveClientPtr>&
  connectingClients(Http3ConnPoolImpl& pool) {
    return pool.connecting_clients_;
  }
  static std::list<Envoy::ConnectionPool::ActiveClientPtr>&
  earlyDataClients(Http3ConnPoolImpl& pool) {
    return pool.early_data_clients_;
  }
  static std::list<Envoy::ConnectionPool::ActiveClientPtr>& busyClients(Http3ConnPoolImpl& pool) {
    return pool.busy_clients_;
  }
  static std::list<Envoy::ConnectionPool::ActiveClientPtr>& readyClients(Http3ConnPoolImpl& pool) {
    return pool.ready_clients_;
  }
  static quic::QuicServerId& getServerId(Http3ConnPoolImpl& pool) { return pool.server_id_; }
};

class CodecClientNoAutoConnect : public Http::CodecClient {
public:
  CodecClientNoAutoConnect(Http::CodecType type, Network::ClientConnectionPtr&& connection,
                           Http::ClientConnection* codec,
                           Upstream::HostDescriptionConstSharedPtr host,
                           Event::Dispatcher& dispatcher)
      : CodecClient(type, std::move(connection), host, dispatcher) {
    codec_.reset(codec);
  }
  using Http::CodecClient::onMaxStreamsChanged;
};

class MockPoolConnectResultCallback : public PoolConnectResultCallback {
public:
  MOCK_METHOD(void, onHandshakeComplete, ());
  MOCK_METHOD(void, onZeroRttHandshakeFailed, ());
};

class Http3ConnPoolImplTest : public Event::TestUsingSimulatedTime, public testing::Test {
public:
  Http3ConnPoolImplTest() {
    ON_CALL(context_.server_context_, threadLocal()).WillByDefault(ReturnRef(thread_local_));
    EXPECT_CALL(context_.server_context_.ssl_context_manager_, createSslClientContext(_, _))
        .WillRepeatedly(Return(ssl_context_));
    auto client_context_config = std::make_unique<NiceMock<Ssl::MockClientContextConfig>>();
    client_context_config_ = client_context_config.get();
    factory_ =
        *Quic::QuicClientTransportSocketFactory::create(std::move(client_context_config), context_);
    factory_->initialize();
    ON_CALL(mockHost(), hostname()).WillByDefault(testing::ReturnRef(hostname_));
    quic_info_ = Quic::createPersistentQuicInfoForCluster(dispatcher_, mockHost().cluster_,
                                                          context_.server_context_);

    // Create dummy peer sockets for sending the packets to.
    //
    // This is necessary once ClientHello does not fit in a single packet
    // anymore, as on Linux sending the first packet to an unreachable port
    // always succeeds, but sending subsequent packets returns ECONNREFUSED.
    // And that error will ultimately fail the tests.
    dummy_peer_v4_ = std::make_unique<Network::Test::UdpSyncPeer>(Network::Address::IpVersion::v4);
    dummy_peer_v6_ = std::make_unique<Network::Test::UdpSyncPeer>(Network::Address::IpVersion::v6);

    test_address_ = dummy_peer_v4_->localAddress();
    address_list_ = std::make_shared<Upstream::HostDescription::AddressVector>(
        Upstream::HostDescription::AddressVector{dummy_peer_v4_->localAddress(),
                                                 dummy_peer_v6_->localAddress()});
  }

  void initialize() {
    EXPECT_CALL(mockHost(), address()).WillRepeatedly(Return(test_address_));
    EXPECT_CALL(mockHost(), transportSocketFactory()).WillRepeatedly(testing::ReturnRef(*factory_));
    EXPECT_CALL(mockHost().cluster_, connectTimeout())
        .WillRepeatedly(Return(std::chrono::milliseconds(10000)));
    ON_CALL(mockHost(), addressListOrNull).WillByDefault(testing::Return(address_list_));
    new Event::MockSchedulableCallback(&dispatcher_);
    Network::ConnectionSocket::OptionsSharedPtr options =
        std::make_shared<Network::Socket::Options>();
    options->push_back(socket_option_);
    ON_CALL(*mockHost().cluster_.upstream_local_address_selector_,
            getUpstreamLocalAddressImpl(_, _))
        .WillByDefault(
            [](const Network::Address::InstanceConstSharedPtr&,
               OptRef<const Network::TransportSocketOptions>) -> Upstream::UpstreamLocalAddress {
              return Upstream::UpstreamLocalAddress({nullptr, nullptr});
            });
    pool_ = allocateConnPool(dispatcher_, random_, host_, Upstream::ResourcePriority::Default,
                             options, transport_socket_options_, state_, quic_stat_names_, {},
                             *store_.rootScope(),
                             makeOptRef<PoolConnectResultCallback>(connect_result_callback_),
                             quic_info_, {observers_}, overload_manager_, happy_eyeballs_);
    EXPECT_EQ(test_address_->ip()->port(), Http3ConnPoolImplPeer::getServerId(*pool_).port());
  }

  void createNewStream(Network::Address::InstanceConstSharedPtr expected_address = nullptr);

  Upstream::MockHost& mockHost() { return static_cast<Upstream::MockHost&>(*host_); }

  testing::NiceMock<ThreadLocal::MockInstance> thread_local_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  // Shared with the pool, the way the cluster manager shares it.
  std::shared_ptr<Quic::PersistentQuicInfoImpl> quic_info_;
  Upstream::HostSharedPtr host_{new NiceMock<Upstream::MockHost>};
  NiceMock<Random::MockRandomGenerator> random_;
  Upstream::ClusterConnectivityState state_;
  NiceMock<Server::MockOverloadManager> overload_manager_;
  Network::Address::InstanceConstSharedPtr test_address_;
  std::shared_ptr<Upstream::HostDescription::AddressVector> address_list_;
  std::string hostname_;
  NiceMock<Server::Configuration::MockTransportSocketFactoryContext> context_;
  NiceMock<Ssl::MockClientContextConfig>* client_context_config_{nullptr};
  std::unique_ptr<Quic::QuicClientTransportSocketFactory> factory_;
  Network::TransportSocketOptionsConstSharedPtr transport_socket_options_;
  Ssl::ClientContextSharedPtr ssl_context_{new NiceMock<Ssl::MockClientContext>()};
  Stats::IsolatedStoreImpl store_{context_.server_context_.serverScope().symbolTable()};
  Quic::QuicStatNames quic_stat_names_{store_.symbolTable()};
  // Needs to out-live pool_;
  Quic::TestNetworkObserverRegistry observers_;
  std::unique_ptr<Http3ConnPoolImpl> pool_;
  MockPoolConnectResultCallback connect_result_callback_;
  std::shared_ptr<Network::MockSocketOption> socket_option_{new Network::MockSocketOption()};
  absl::Status creation_status_;
  bool happy_eyeballs_ = false;
  std::unique_ptr<Network::Test::UdpSyncPeer> dummy_peer_v4_;
  std::unique_ptr<Network::Test::UdpSyncPeer> dummy_peer_v6_;
};

class MockQuicClientTransportSocketFactory : public Quic::QuicClientTransportSocketFactory {
public:
  MockQuicClientTransportSocketFactory(
      Ssl::ClientContextConfigPtr config,
      Server::Configuration::TransportSocketFactoryContext& factory_context,
      absl::Status& creation_status)
      : Quic::QuicClientTransportSocketFactory(std::move(config), factory_context,
                                               creation_status) {}

  MOCK_METHOD(Envoy::Ssl::ClientContextSharedPtr, sslCtx, ());
};

TEST_F(Http3ConnPoolImplTest, FastFailWithoutSecretsLoaded) {
  MockQuicClientTransportSocketFactory factory{
      std::unique_ptr<Envoy::Ssl::ClientContextConfig>(new NiceMock<Ssl::MockClientContextConfig>),
      context_, creation_status_};

  EXPECT_CALL(factory, sslCtx()).WillRepeatedly(Return(nullptr));

  EXPECT_CALL(mockHost(), address()).WillRepeatedly(Return(test_address_));
  EXPECT_CALL(mockHost(), transportSocketFactory()).WillRepeatedly(testing::ReturnRef(factory));
  // The unique pointer of this object will be returned in createSchedulableCallback_ of
  // dispatcher_, so there is no risk of object leak.
  new Event::MockSchedulableCallback(&dispatcher_);
  Network::ConnectionSocket::OptionsSharedPtr options;
  Network::TransportSocketOptionsConstSharedPtr transport_options;
  ConnectionPool::InstancePtr pool =
      allocateConnPool(dispatcher_, random_, host_, Upstream::ResourcePriority::Default, options,
                       transport_options, state_, quic_stat_names_, {}, *store_.rootScope(),
                       makeOptRef<PoolConnectResultCallback>(connect_result_callback_), quic_info_,
                       {observers_}, overload_manager_);

  EXPECT_EQ(static_cast<Http3ConnPoolImpl*>(pool.get())->instantiateActiveClient(), nullptr);
}

TEST_F(Http3ConnPoolImplTest, FailWithSecretsBecomeEmpty) {
  testing::NiceMock<Stats::MockStore> mock_store;
  ON_CALL(context_, statsScope()).WillByDefault(testing::ReturnRef(*mock_store.rootScope()));

  MockQuicClientTransportSocketFactory factory{
      std::unique_ptr<Envoy::Ssl::ClientContextConfig>(new NiceMock<Ssl::MockClientContextConfig>),
      context_, creation_status_};

  Ssl::ClientContextSharedPtr ssl_context(new NiceMock<Ssl::MockClientContext>());
  EXPECT_CALL(factory, sslCtx())
      .WillOnce(Return(ssl_context))
      .WillOnce(Return(nullptr))
      .WillRepeatedly(Return(ssl_context));

  EXPECT_CALL(mockHost(), address()).WillRepeatedly(Return(test_address_));
  EXPECT_CALL(mockHost(), transportSocketFactory()).WillRepeatedly(testing::ReturnRef(factory));
  new Event::MockSchedulableCallback(&dispatcher_);
  Network::ConnectionSocket::OptionsSharedPtr options;
  Network::TransportSocketOptionsConstSharedPtr transport_options;
  ConnectionPool::InstancePtr pool =
      allocateConnPool(dispatcher_, random_, host_, Upstream::ResourcePriority::Default, options,
                       transport_options, state_, quic_stat_names_, {}, *store_.rootScope(),
                       makeOptRef<PoolConnectResultCallback>(connect_result_callback_), quic_info_,
                       {observers_}, overload_manager_);

  MockResponseDecoder decoder;
  ConnPoolCallbacks callbacks;
  EXPECT_CALL(mock_store.counter_, inc());
  EXPECT_CALL(callbacks.pool_failure_, ready());
  EXPECT_EQ(pool->newStream(decoder, callbacks,
                            {/*can_send_early_data_=*/false,
                             /*can_use_http3_=*/true}),
            nullptr);
  EXPECT_EQ(callbacks.host_, host_);
}

void Http3ConnPoolImplTest::createNewStream(
    Network::Address::InstanceConstSharedPtr expected_address) {
  EXPECT_CALL(mockHost(), address()).WillRepeatedly(Return(test_address_));
  initialize();

  MockResponseDecoder decoder;
  ConnPoolCallbacks callbacks;
  mockHost().cluster_.cluster_socket_options_ = std::make_shared<Network::Socket::Options>();
  std::shared_ptr<Network::MockSocketOption> cluster_socket_option{new Network::MockSocketOption()};
  mockHost().cluster_.cluster_socket_options_->push_back(cluster_socket_option);
  EXPECT_CALL(*mockHost().cluster_.upstream_local_address_selector_,
              getUpstreamLocalAddressImpl(_, _))
      .WillOnce(
          [&](const Network::Address::InstanceConstSharedPtr& address,
              OptRef<const Network::TransportSocketOptions>) -> Upstream::UpstreamLocalAddress {
            if (expected_address != nullptr) {
              EXPECT_EQ(address, expected_address);
            } else if (happy_eyeballs_ && address_list_->size() == 2) {
              EXPECT_EQ(address, (*address_list_)[1]);
            } else {
              EXPECT_EQ(address, test_address_);
            }
            Network::ConnectionSocket::OptionsSharedPtr options =
                std::make_shared<Network::ConnectionSocket::Options>();
            Network::Socket::appendOptions(options, mockHost().cluster_.cluster_socket_options_);
            return Upstream::UpstreamLocalAddress({nullptr, options});
          });
  EXPECT_CALL(*cluster_socket_option, setOption(_, _)).Times(3u);
  EXPECT_CALL(*socket_option_, setOption(_, _)).Times(3u);
  // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
  auto* async_connect_callback = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  ConnectionPool::Cancellable* cancellable = pool_->newStream(decoder, callbacks,
                                                              {/*can_send_early_data_=*/false,
                                                               /*can_use_http3_=*/true});
  EXPECT_NE(nullptr, cancellable);
  async_connect_callback->invokeCallback();

  // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
  std::list<Envoy::ConnectionPool::ActiveClientPtr>& clients =
      Http3ConnPoolImplPeer::connectingClients(*pool_);
  EXPECT_EQ(1u, clients.size());
  EXPECT_EQ(1u, observers_.registeredQuicObservers().size());
  EXPECT_CALL(connect_result_callback_, onHandshakeComplete()).WillOnce([cancellable]() {
    cancellable->cancel(Envoy::ConnectionPool::CancelPolicy::Default);
  });
  pool_->onConnectionEvent(*clients.front(), "", Network::ConnectionEvent::Connected);
}

TEST_F(Http3ConnPoolImplTest, CreationAndNewStream) { createNewStream(); }

// An HTTP/3 pool refuses to open an idle connection and creates none.
TEST_F(Http3ConnPoolImplTest, OpenIdleConnectionNotSupported) {
  initialize();
  EXPECT_EQ(ConnectionPool::OpenIdleConnectionResult::NotSupported, pool_->openIdleConnection());
  EXPECT_TRUE(pool_->isIdle());
}

// The cluster that creates the persistent QUIC info can be removed while one of its HTTP/3 pools
// still has active streams: the pool is only drained, and lives on until they end. Its connections
// keep raw pointers into the info (clock, alarm factory, config), so the pool must keep the info
// alive; otherwise the next write or alarm on such a connection is a use-after-free.
TEST_F(Http3ConnPoolImplTest, PoolKeepsPersistentQuicInfoAliveAfterItsCreatorReleasesIt) {
  std::weak_ptr<Http::PersistentQuicInfo> info = quic_info_;
  initialize();

  // The cluster goes away: its reference to the info is released. The pool, and so its
  // connections, must still be able to use it.
  quic_info_.reset();
  EXPECT_FALSE(info.expired());

  // Once the pool is gone, so is the info.
  pool_.reset();
  EXPECT_TRUE(info.expired());
}

TEST_F(Http3ConnPoolImplTest, CreationAndNewHappyEyeballsStream) {
  happy_eyeballs_ = true;
  createNewStream();
}

TEST_F(Http3ConnPoolImplTest, CreationAndFailHappyEyeballs) {
  address_list_->pop_back();
  happy_eyeballs_ = true;
  createNewStream();
}

TEST_F(Http3ConnPoolImplTest, CreationAndNewHappyEyeballsStreamMultiplePrimaryAddresses) {
  test_address_ = dummy_peer_v6_->localAddress();
  address_list_ = std::make_shared<Upstream::HostDescription::AddressVector>(
      Upstream::HostDescription::AddressVector{
          dummy_peer_v6_->localAddress(),
          *Network::Utility::resolveUrl("tcp://[::2]:443"),
          dummy_peer_v4_->localAddress(),
          *Network::Utility::resolveUrl("tcp://127.0.0.2:443"),
      });
  happy_eyeballs_ = true;
  createNewStream(dummy_peer_v4_->localAddress());
}

TEST_F(Http3ConnPoolImplTest, CreationAndFailHappyEyeballsMultipleSameFamilyAddresses) {
  test_address_ = dummy_peer_v6_->localAddress();
  address_list_ = std::make_shared<Upstream::HostDescription::AddressVector>(
      Upstream::HostDescription::AddressVector{
          dummy_peer_v6_->localAddress(),
          *Network::Utility::resolveUrl("tcp://[::2]:443"),
      });
  happy_eyeballs_ = true;
  createNewStream(dummy_peer_v6_->localAddress());
}

TEST_F(Http3ConnPoolImplTest, FindAlternateFamilyAddressEdgeCases) {
  const auto v4_1 = *Network::Utility::resolveUrl("tcp://127.0.0.1:443");
  const auto v4_2 = *Network::Utility::resolveUrl("tcp://127.0.0.2:443");
  const auto v6_1 = *Network::Utility::resolveUrl("tcp://[::1]:443");
  const auto v6_2 = *Network::Utility::resolveUrl("tcp://[::2]:443");
  const auto pipe = *Network::Utility::resolveUrl("unix:///tmp/test_http3_he.sock");

  // Null address list.
  ON_CALL(mockHost(), addressListOrNull).WillByDefault(Return(nullptr));
  EXPECT_EQ(findAlternateFamilyAddress(mockHost()), nullptr);

  // Single address.
  ON_CALL(mockHost(), addressListOrNull)
      .WillByDefault(Return(std::make_shared<Upstream::HostDescription::AddressVector>(
          Upstream::HostDescription::AddressVector{v6_1})));
  EXPECT_EQ(findAlternateFamilyAddress(mockHost()), nullptr);

  // Non-IP primary address.
  ON_CALL(mockHost(), addressListOrNull)
      .WillByDefault(Return(std::make_shared<Upstream::HostDescription::AddressVector>(
          Upstream::HostDescription::AddressVector{pipe, v4_1})));
  EXPECT_EQ(findAlternateFamilyAddress(mockHost()), nullptr);

  // Non-IP entry followed by no alternate IP family.
  ON_CALL(mockHost(), addressListOrNull)
      .WillByDefault(Return(std::make_shared<Upstream::HostDescription::AddressVector>(
          Upstream::HostDescription::AddressVector{v6_1, pipe})));
  EXPECT_EQ(findAlternateFamilyAddress(mockHost()), nullptr);

  // Non-IP entry between primary IPv6 and secondary IPv4 is skipped.
  ON_CALL(mockHost(), addressListOrNull)
      .WillByDefault(Return(std::make_shared<Upstream::HostDescription::AddressVector>(
          Upstream::HostDescription::AddressVector{v6_1, pipe, v4_1})));
  EXPECT_EQ(findAlternateFamilyAddress(mockHost()), v4_1);

  // Multiple IPv4 addresses followed by multiple IPv6 addresses picks first IPv6.
  ON_CALL(mockHost(), addressListOrNull)
      .WillByDefault(Return(std::make_shared<Upstream::HostDescription::AddressVector>(
          Upstream::HostDescription::AddressVector{v4_1, v4_2, v6_1, v6_2})));
  EXPECT_EQ(findAlternateFamilyAddress(mockHost()), v6_1);
}

TEST_F(Http3ConnPoolImplTest, NewAndCancelStreamBeforeConnect) {
  initialize();

  MockResponseDecoder decoder;
  ConnPoolCallbacks callbacks;
  EXPECT_CALL(*socket_option_, setOption(_, _)).Times(2u);
  auto* async_connect_callback = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  ConnectionPool::Cancellable* cancellable = pool_->newStream(decoder, callbacks,
                                                              {/*can_send_early_data_=*/false,
                                                               /*can_use_http3_=*/true});
  EXPECT_NE(nullptr, cancellable);
  std::list<Envoy::ConnectionPool::ActiveClientPtr>& clients =
      Http3ConnPoolImplPeer::connectingClients(*pool_);
  EXPECT_EQ(1u, clients.size());
  Envoy::ConnectionPool::ActiveClient& client_ref = *clients.front();

  // Cancel the stream before async connect.
  EXPECT_CALL(dispatcher_, deferredDelete_(_));
  cancellable->cancel(Envoy::ConnectionPool::CancelPolicy::CloseExcess);
  EXPECT_TRUE(clients.empty());
  EXPECT_EQ(Envoy::ConnectionPool::ActiveClient::State::Closed, client_ref.state());
  EXPECT_EQ(dispatcher_.to_delete_.front().get(), &client_ref);

  EXPECT_CALL(*async_connect_callback, cancel());
  dispatcher_.to_delete_.clear();
}

TEST_F(Http3ConnPoolImplTest, NewAndDrainClientBeforeConnect) {
  initialize();

  MockResponseDecoder decoder;
  ConnPoolCallbacks callbacks;
  EXPECT_CALL(*socket_option_, setOption(_, _)).Times(3u);
  auto* async_connect_callback = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  ConnectionPool::Cancellable* cancellable = pool_->newStream(decoder, callbacks,
                                                              {/*can_send_early_data_=*/false,
                                                               /*can_use_http3_=*/true});
  EXPECT_NE(nullptr, cancellable);
  std::list<Envoy::ConnectionPool::ActiveClientPtr>& clients =
      Http3ConnPoolImplPeer::connectingClients(*pool_);
  EXPECT_EQ(1u, clients.size());

  pool_->drainConnectionsImpl(Envoy::ConnectionPool::DrainBehavior::DrainAndDelete);

  // Triggering the async connect callback after the client starts draining shouldn't cause crash.
  async_connect_callback->invokeCallback();
  cancellable->cancel(Envoy::ConnectionPool::CancelPolicy::CloseExcess);
}

// A stream limit of zero resumed from cached transport parameters arrives after ConnectedZeroRtt,
// leaving the client Busy before its handshake completes. A limit raised before the handshake
// completes moves the client back to ReadyForEarlyData without attaching the pending stream, which
// waits for Connected.
TEST_F(Http3ConnPoolImplTest, ZeroRttClientWithZeroStreamLimitWaitsForHandshake) {
  initialize();
  // With no request capacity, attaching the stream fails it with Overflow before the codec is
  // used, which shows when the attach happened.
  mockHost().cluster_.resetResourceManager(1024, 1024, 0, 1024, 1024);

  MockResponseDecoder decoder;
  ConnPoolCallbacks callbacks;
  EXPECT_CALL(*socket_option_, setOption(_, _)).Times(3u);
  auto* async_connect_callback = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  ASSERT_NE(nullptr, pool_->newStream(decoder, callbacks,
                                      {/*can_send_early_data_=*/true,
                                       /*can_use_http3_=*/true}));
  async_connect_callback->invokeCallback();

  std::list<Envoy::ConnectionPool::ActiveClientPtr>& clients =
      Http3ConnPoolImplPeer::connectingClients(*pool_);
  ASSERT_EQ(1u, clients.size());
  auto& client = dynamic_cast<ActiveClient&>(*clients.front());

  pool_->onConnectionEvent(client, "", Network::ConnectionEvent::ConnectedZeroRtt);
  EXPECT_EQ(Envoy::ConnectionPool::ActiveClient::State::ReadyForEarlyData, client.state());
  client.onMaxStreamsChanged(0);
  EXPECT_EQ(Envoy::ConnectionPool::ActiveClient::State::Busy, client.state());

  EXPECT_CALL(callbacks.pool_failure_, ready()).Times(0);
  client.onMaxStreamsChanged(1);
  EXPECT_EQ(Envoy::ConnectionPool::ActiveClient::State::ReadyForEarlyData, client.state());
  testing::Mock::VerifyAndClearExpectations(&callbacks.pool_failure_);

  EXPECT_CALL(connect_result_callback_, onHandshakeComplete());
  EXPECT_CALL(callbacks.pool_failure_, ready());
  pool_->onConnectionEvent(client, "", Network::ConnectionEvent::Connected);
  EXPECT_EQ(ConnectionPool::PoolFailureReason::Overflow, callbacks.reason_);
  EXPECT_EQ(0u, mockHost().cluster_.trafficStats()->upstream_rq_0rtt_.value());
}

TEST_F(Http3ConnPoolImplTest, MigrationEnabledNoDrain) {
  quic_info_->migration_config_.migrate_session_on_network_change = true;
  createNewStream();
  EXPECT_FALSE(pool_->isIdle());
  // Draining non-migratable connections should not drain the connection which might be able to
  // migrate.
  pool_->drainConnections(
      Envoy::ConnectionPool::DrainBehavior::DrainExistingNonMigratableConnections);
  EXPECT_FALSE(pool_->isIdle());
}

// These are no-op currently. Just test them to have test coverage.
TEST_F(Http3ConnPoolImplTest, GetNetworkChangeEvents) {
  createNewStream();
  observers_.onNetworkConnected(-1);
  observers_.onNetworkMadeDefault(-1);
  observers_.onNetworkDisconnected(-1);
}

TEST_F(Http3ConnPoolImplTest, ServerIdUsesConfiguredSniWithoutAutoHostSni) {
  hostname_ = "upstream.example.com";
  initialize();
  EXPECT_EQ("default_sni.example.com", Http3ConnPoolImplPeer::getServerId(*pool_).host());
}

TEST_F(Http3ConnPoolImplTest, ServerIdUsesHostnameWithAutoHostSni) {
  ON_CALL(*client_context_config_, autoHostServerNameIndication()).WillByDefault(Return(true));
  hostname_ = "upstream.example.com";
  initialize();
  EXPECT_EQ("upstream.example.com", Http3ConnPoolImplPeer::getServerId(*pool_).host());
}

TEST_F(Http3ConnPoolImplTest, ServerIdUsesConfiguredSniWithAutoHostSniAndNoHostname) {
  ON_CALL(*client_context_config_, autoHostServerNameIndication()).WillByDefault(Return(true));
  initialize();
  EXPECT_EQ("default_sni.example.com", Http3ConnPoolImplPeer::getServerId(*pool_).host());
}

TEST_F(Http3ConnPoolImplTest, ServerIdUsesConfiguredSniWithAutoHostSniAndIpHostname) {
  ON_CALL(*client_context_config_, autoHostServerNameIndication()).WillByDefault(Return(true));
  hostname_ = "127.0.0.1";
  initialize();
  EXPECT_EQ("default_sni.example.com", Http3ConnPoolImplPeer::getServerId(*pool_).host());
}

TEST_F(Http3ConnPoolImplTest, ServerIdUsesServerNameOverrideWithAutoHostSni) {
  ON_CALL(*client_context_config_, autoHostServerNameIndication()).WillByDefault(Return(true));
  hostname_ = "upstream.example.com";
  transport_socket_options_ =
      std::make_shared<Network::TransportSocketOptionsImpl>("override.example.com");
  initialize();
  EXPECT_EQ("override.example.com", Http3ConnPoolImplPeer::getServerId(*pool_).host());
}

TEST_F(Http3ConnPoolImplTest, ServerIdUsesConfiguredSniWithAutoHostSniAndRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.quic_upstream_auto_host_sni", "false"}});
  ON_CALL(*client_context_config_, autoHostServerNameIndication()).WillByDefault(Return(true));
  hostname_ = "upstream.example.com";
  initialize();
  EXPECT_EQ("default_sni.example.com", Http3ConnPoolImplPeer::getServerId(*pool_).host());
}

// Verifies that when a 0-RTT client consumes all cached stream capacity via early data (entering
// State::Busy) and then receives higher negotiated stream capacity from transport parameters
// before the Connected event is raised, onMaxStreamsChanged transitions the client back to
// State::ReadyForEarlyData without triggering an ENVOY_BUG or dispatching additional early data,
// so Connected subsequently dispatches pending streams in FIFO order.
TEST_F(Http3ConnPoolImplTest, OnMaxStreamsChangedWhileBusyBeforeHandshake) {
  EXPECT_CALL(mockHost(), address()).WillRepeatedly(Return(test_address_));
  EXPECT_CALL(mockHost(), transportSocketFactory()).WillRepeatedly(testing::ReturnRef(*factory_));
  EXPECT_CALL(mockHost().cluster_, connectTimeout())
      .WillRepeatedly(Return(std::chrono::milliseconds(10000)));
  // Cap cluster connections at 1 so additional streams queue on this pool rather than opening a
  // second connection while the 0-RTT client is Busy.
  mockHost().cluster_.resetResourceManager(/*cx_limit=*/1, /*pending_rq_limit=*/1024,
                                           /*rq_limit=*/1024, /*retry_limit=*/1,
                                           /*conn_pool_limit=*/1024);

  auto* mock_connection = new NiceMock<Network::MockClientConnection>();
  auto* mock_codec = new NiceMock<Http::MockClientConnection>();
  ON_CALL(*mock_codec, protocol()).WillByDefault(Return(Protocol::Http3));
  CodecClientNoAutoConnect* codec_client = nullptr;

  new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  pool_ = std::make_unique<Http3ConnPoolImpl>(
      host_, Upstream::ResourcePriority::Default, dispatcher_, nullptr, transport_socket_options_,
      random_, state_,
      [&](HttpConnPoolImplBase* pool) -> ::Envoy::ConnectionPool::ActiveClientPtr {
        Upstream::Host::CreateConnectionData data{};
        data.host_description_ = pool->host();
        data.connection_ = Network::ClientConnectionPtr{mock_connection};
        return std::make_unique<ActiveClient>(*pool, data);
      },
      [&](Upstream::Host::CreateConnectionData& data, HttpConnPoolImplBase* pool) {
        auto client = std::make_unique<CodecClientNoAutoConnect>(
            CodecType::HTTP3, std::move(data.connection_), mock_codec, data.host_description_,
            pool->dispatcher());
        codec_client = client.get();
        return client;
      },
      std::vector<Protocol>{Protocol::Http3},
      makeOptRef<PoolConnectResultCallback>(connect_result_callback_), quic_info_,
      OptRef<Quic::EnvoyQuicNetworkObserverRegistry>{observers_}, overload_manager_, false);

  NiceMock<MockRequestEncoder> encoder1;
  NiceMock<MockRequestEncoder> encoder2;
  NiceMock<MockRequestEncoder> encoder3;
  EXPECT_CALL(*mock_codec, newStream(_))
      .WillOnce(testing::ReturnRef(encoder1))
      .WillOnce(testing::ReturnRef(encoder2))
      .WillOnce(testing::ReturnRef(encoder3));

  // Queue the first early-data-safe stream, creating the Connecting client.
  auto* async_connect_callback = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  NiceMock<MockResponseDecoder> decoder1;
  ConnPoolCallbacks callbacks1;
  EXPECT_NE(nullptr, pool_->newStream(decoder1, callbacks1,
                                      {/*can_send_early_data_=*/true, /*can_use_http3_=*/true}));
  ASSERT_EQ(1u, Http3ConnPoolImplPeer::connectingClients(*pool_).size());
  auto& client =
      static_cast<ActiveClient&>(*Http3ConnPoolImplPeer::connectingClients(*pool_).front());

  // Connect and enter 0-RTT with cached initial_max_streams_bidi = 1.
  async_connect_callback->invokeCallback();
  mock_connection->raiseEvent(Network::ConnectionEvent::ConnectedZeroRtt);
  EXPECT_EQ(Envoy::ConnectionPool::ActiveClient::State::ReadyForEarlyData, client.state());
  EXPECT_FALSE(client.hasHandshakeCompleted());

  // Applying cached 0-RTT transport params (1 available stream) attaches stream 1 and drives the
  // client to Busy before the handshake has completed.
  EXPECT_CALL(callbacks1.pool_ready_, ready());
  codec_client->onMaxStreamsChanged(1);
  EXPECT_EQ(Envoy::ConnectionPool::ActiveClient::State::Busy, client.state());
  EXPECT_EQ(0u, client.currentUnusedCapacity());
  EXPECT_FALSE(client.hasHandshakeCompleted());
  EXPECT_EQ(1u, Http3ConnPoolImplPeer::busyClients(*pool_).size());
  EXPECT_EQ(1u, mockHost().cluster_.trafficStats()->upstream_rq_0rtt_.value());

  // Queue a non-early-data stream (e.g. POST) followed by an early-data-safe stream (e.g. GET).
  NiceMock<MockResponseDecoder> decoder_non_early;
  ConnPoolCallbacks callbacks_non_early;
  EXPECT_NE(nullptr, pool_->newStream(decoder_non_early, callbacks_non_early,
                                      {/*can_send_early_data_=*/false, /*can_use_http3_=*/true}));
  NiceMock<MockResponseDecoder> decoder_early2;
  ConnPoolCallbacks callbacks_early2;
  EXPECT_NE(nullptr, pool_->newStream(decoder_early2, callbacks_early2,
                                      {/*can_send_early_data_=*/true, /*can_use_http3_=*/true}));

  // Server's handshake transport parameters advertise 1 additional stream (initial_max_streams=2)
  // in FinishHandshake() -> OnConfigNegotiated(), followed by OnTlsHandshakeComplete()'s explicit
  // OnCanCreateNewOutgoingStream() call right before Connected. Neither call may dispatch queued
  // streams as early data.
  EXPECT_CALL(callbacks_non_early.pool_ready_, ready()).Times(0);
  EXPECT_CALL(callbacks_early2.pool_ready_, ready()).Times(0);
  codec_client->onMaxStreamsChanged(1);
  codec_client->onMaxStreamsChanged(1);

  EXPECT_EQ(Envoy::ConnectionPool::ActiveClient::State::ReadyForEarlyData, client.state());
  EXPECT_FALSE(client.hasHandshakeCompleted());
  EXPECT_EQ(1u, client.currentUnusedCapacity());
  EXPECT_EQ(1u, Http3ConnPoolImplPeer::earlyDataClients(*pool_).size());
  EXPECT_TRUE(Http3ConnPoolImplPeer::readyClients(*pool_).empty());
  EXPECT_EQ(1u, mockHost().cluster_.trafficStats()->upstream_rq_0rtt_.value());

  // Raising Connected completes the handshake, transitions ReadyForEarlyData -> Ready, and
  // dispatches the earlier non-early-data stream ahead of the later early-data stream in FIFO
  // order, consuming the single available slot and driving the client back to Busy.
  EXPECT_CALL(connect_result_callback_, onHandshakeComplete());
  EXPECT_CALL(callbacks_non_early.pool_ready_, ready());
  mock_connection->raiseEvent(Network::ConnectionEvent::Connected);
  EXPECT_TRUE(client.hasHandshakeCompleted());
  EXPECT_EQ(Envoy::ConnectionPool::ActiveClient::State::Busy, client.state());
  EXPECT_EQ(0u, client.currentUnusedCapacity());
  EXPECT_EQ(1u, mockHost().cluster_.trafficStats()->upstream_rq_0rtt_.value());

  // A post-handshake MAX_STREAMS update dispatches the remaining queued stream.
  EXPECT_CALL(callbacks_early2.pool_ready_, ready());
  codec_client->onMaxStreamsChanged(1);
  EXPECT_EQ(Envoy::ConnectionPool::ActiveClient::State::Busy, client.state());
  EXPECT_EQ(0u, client.currentUnusedCapacity());
  EXPECT_EQ(1u, mockHost().cluster_.trafficStats()->upstream_rq_0rtt_.value());

  // A subsequent post-handshake MAX_STREAMS update with no pending streams transitions Busy ->
  // Ready.
  codec_client->onMaxStreamsChanged(1);
  EXPECT_EQ(Envoy::ConnectionPool::ActiveClient::State::Ready, client.state());
  EXPECT_EQ(1u, Http3ConnPoolImplPeer::readyClients(*pool_).size());

  pool_.reset();
}

TEST_F(Http3ConnPoolImplTest,
       OnMaxStreamsChangedWhileBusyBeforeHandshakeWithLegacyEarlyDataTiming) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.fix_http3_early_data_timing", "false"}});

  EXPECT_CALL(mockHost(), address()).WillRepeatedly(Return(test_address_));
  EXPECT_CALL(mockHost(), transportSocketFactory()).WillRepeatedly(testing::ReturnRef(*factory_));
  EXPECT_CALL(mockHost().cluster_, connectTimeout())
      .WillRepeatedly(Return(std::chrono::milliseconds(10000)));
  mockHost().cluster_.resetResourceManager(/*cx_limit=*/1, /*pending_rq_limit=*/1024,
                                           /*rq_limit=*/1024, /*retry_limit=*/1,
                                           /*conn_pool_limit=*/1024);

  auto* mock_connection = new NiceMock<Network::MockClientConnection>();
  auto* mock_codec = new NiceMock<Http::MockClientConnection>();
  ON_CALL(*mock_codec, protocol()).WillByDefault(Return(Protocol::Http3));
  CodecClientNoAutoConnect* codec_client = nullptr;

  new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  pool_ = std::make_unique<Http3ConnPoolImpl>(
      host_, Upstream::ResourcePriority::Default, dispatcher_, nullptr, transport_socket_options_,
      random_, state_,
      [&](HttpConnPoolImplBase* pool) -> ::Envoy::ConnectionPool::ActiveClientPtr {
        Upstream::Host::CreateConnectionData data{};
        data.host_description_ = pool->host();
        data.connection_ = Network::ClientConnectionPtr{mock_connection};
        return std::make_unique<ActiveClient>(*pool, data);
      },
      [&](Upstream::Host::CreateConnectionData& data, HttpConnPoolImplBase* pool) {
        auto client = std::make_unique<CodecClientNoAutoConnect>(
            CodecType::HTTP3, std::move(data.connection_), mock_codec, data.host_description_,
            pool->dispatcher());
        codec_client = client.get();
        return client;
      },
      std::vector<Protocol>{Protocol::Http3},
      makeOptRef<PoolConnectResultCallback>(connect_result_callback_), quic_info_,
      OptRef<Quic::EnvoyQuicNetworkObserverRegistry>{observers_}, overload_manager_, false);

  NiceMock<MockRequestEncoder> encoder1;
  NiceMock<MockRequestEncoder> encoder2;
  NiceMock<MockRequestEncoder> encoder3;
  EXPECT_CALL(*mock_codec, newStream(_))
      .WillOnce(testing::ReturnRef(encoder1))
      .WillOnce(testing::ReturnRef(encoder2))
      .WillOnce(testing::ReturnRef(encoder3));
  // With fix_http3_early_data_timing=false, connect() synchronously raises ConnectedZeroRtt and
  // applies cached transport params (max_streams=1) before async_connect_callback calls
  // onUpstreamReadyForEarlyData().
  EXPECT_CALL(*mock_connection, connecting()).WillOnce(Return(true));
  EXPECT_CALL(*mock_connection, connect()).WillOnce([&]() {
    mock_connection->raiseEvent(Network::ConnectionEvent::ConnectedZeroRtt);
    codec_client->onMaxStreamsChanged(1);
  });

  auto* async_connect_callback = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  NiceMock<MockResponseDecoder> decoder1;
  ConnPoolCallbacks callbacks1;
  EXPECT_NE(nullptr, pool_->newStream(decoder1, callbacks1,
                                      {/*can_send_early_data_=*/true, /*can_use_http3_=*/true}));
  auto& client =
      static_cast<ActiveClient&>(*Http3ConnPoolImplPeer::connectingClients(*pool_).front());

  EXPECT_CALL(callbacks1.pool_ready_, ready());
  async_connect_callback->invokeCallback();
  EXPECT_EQ(Envoy::ConnectionPool::ActiveClient::State::Busy, client.state());
  EXPECT_FALSE(client.hasHandshakeCompleted());
  EXPECT_EQ(1u, mockHost().cluster_.trafficStats()->upstream_rq_0rtt_.value());

  // Queue a non-early-data stream followed by an early-data stream while Busy, then deliver higher
  // server max_streams before Connected.
  NiceMock<MockResponseDecoder> decoder_non_early;
  ConnPoolCallbacks callbacks_non_early;
  EXPECT_NE(nullptr, pool_->newStream(decoder_non_early, callbacks_non_early,
                                      {/*can_send_early_data_=*/false, /*can_use_http3_=*/true}));
  NiceMock<MockResponseDecoder> decoder_early2;
  ConnPoolCallbacks callbacks_early2;
  EXPECT_NE(nullptr, pool_->newStream(decoder_early2, callbacks_early2,
                                      {/*can_send_early_data_=*/true, /*can_use_http3_=*/true}));

  EXPECT_CALL(callbacks_non_early.pool_ready_, ready()).Times(0);
  EXPECT_CALL(callbacks_early2.pool_ready_, ready()).Times(0);
  codec_client->onMaxStreamsChanged(1);
  codec_client->onMaxStreamsChanged(1);
  EXPECT_EQ(Envoy::ConnectionPool::ActiveClient::State::ReadyForEarlyData, client.state());
  EXPECT_FALSE(client.hasHandshakeCompleted());
  EXPECT_EQ(1u, mockHost().cluster_.trafficStats()->upstream_rq_0rtt_.value());

  EXPECT_CALL(connect_result_callback_, onHandshakeComplete());
  EXPECT_CALL(callbacks_non_early.pool_ready_, ready());
  mock_connection->raiseEvent(Network::ConnectionEvent::Connected);
  EXPECT_TRUE(client.hasHandshakeCompleted());
  EXPECT_EQ(Envoy::ConnectionPool::ActiveClient::State::Busy, client.state());
  EXPECT_EQ(1u, mockHost().cluster_.trafficStats()->upstream_rq_0rtt_.value());

  EXPECT_CALL(callbacks_early2.pool_ready_, ready());
  codec_client->onMaxStreamsChanged(1);
  EXPECT_EQ(1u, mockHost().cluster_.trafficStats()->upstream_rq_0rtt_.value());

  pool_.reset();
}

} // namespace Http3
} // namespace Http
} // namespace Envoy
