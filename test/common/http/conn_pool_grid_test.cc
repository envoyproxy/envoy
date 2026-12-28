#include <memory>

#include "envoy/http/http_server_properties_cache.h"

#include "source/common/http/conn_pool_grid.h"
#include "source/common/http/http_server_properties_cache_impl.h"
#include "source/common/upstream/transport_socket_match_impl.h"

#include "test/common/http/common.h"
#include "test/common/quic/test_utils.h"
#include "test/common/upstream/utility.h"
#include "test/mocks/common.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/http/conn_pool.h"
#include "test/mocks/http/stream_decoder.h"
#include "test/mocks/http/stream_encoder.h"
#include "test/mocks/network/connection.h"
#include "test/mocks/server/overload_manager.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/ssl/mocks.h"
#include "test/mocks/upstream/cluster_info.h"
#include "test/test_common/logging.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/threadsafe_singleton_injector.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using Envoy::Event::MockTimer;
using testing::_;
using testing::AnyNumber;
using testing::Return;
using testing::StrictMock;

namespace Envoy {
namespace Http {

class ConnectivityGridForTest : public ConnectivityGrid {
public:
  using ConnectivityGrid::ConnectivityGrid;
  using ConnectivityGrid::getOrCreateHttp2Pool;
  using ConnectivityGrid::getOrCreateHttp3Pool;

  static bool hasHttp3FailedRecently(const ConnectivityGrid& grid) {
    return grid.getHttp3StatusTracker().hasHttp3FailedRecently();
  }

  // Helper method to expose getOrCreateHttp3Pool() for non-test grids
  static ConnectionPool::Instance* forceGetOrCreateHttp3Pool(ConnectivityGrid& grid) {
    return grid.getOrCreateHttp3Pool();
  }
  // Helper method to expose getOrCreateHttp2Pool() for non-test grids
  static ConnectionPool::Instance* forceGetOrCreateHttp2Pool(ConnectivityGrid& grid) {
    return grid.getOrCreateHttp2Pool();
  }

  std::string getOriginHostname() { return origin_.hostname_; }

  ConnectionPool::InstancePtr createHttp3Pool(bool alternate) override {
    if (!alternate) {
      return createMockPool("http3");
    }
    ASSERT(!http3_alternate_pool_);
    ConnectionPool::InstancePtr ret = createMockPool("alternate");
    ON_CALL(*static_cast<ConnectionPool::MockInstance*>(ret.get()), newStream(_, _, _))
        .WillByDefault(
            [&](Http::ResponseDecoder&, ConnectionPool::Callbacks& callbacks,
                const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
              if (!alternate_immediate_) {
                callbacks_.push_back(&callbacks);
                return cancel_;
              }
              if (alternate_failure_) {
                callbacks.onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                        "reason", host());
              } else {
                callbacks.onPoolReady(*encoder_, host(), *info_, std::nullopt);
              }
              return nullptr;
            });
    return ret;
  }
  ConnectionPool::InstancePtr createHttp2Pool() override { return createMockPool("http2"); }

  void createHttp3AlternatePool() {
    ConnectionPool::MockInstance* instance = new NiceMock<ConnectionPool::MockInstance>();
    setupPool(*instance);
    http3_alternate_pool_.reset(instance);
    pools_.push_back(instance);
    EXPECT_CALL(*instance, protocolDescription())
        .Times(AnyNumber())
        .WillRepeatedly(Return("alternate"));
  }

  ConnectionPool::InstancePtr createMockPool(absl::string_view type) {
    ConnectionPool::MockInstance* instance = new NiceMock<ConnectionPool::MockInstance>();
    ON_CALL(*instance, newStream(_, _, _))
        .WillByDefault([&, &grid = *this](Http::ResponseDecoder&,
                                          ConnectionPool::Callbacks& callbacks,
                                          const ConnectionPool::Instance::StreamOptions& options)
                           -> ConnectionPool::Cancellable* {
          if (ConnectivityGridForTest::hasHttp3FailedRecently(grid)) {
            EXPECT_FALSE(options.can_send_early_data_);
          }
          if (immediate_success_) {
            callbacks.onPoolReady(*encoder_, host(), *info_, std::nullopt);
            return nullptr;
          }
          if (immediate_failure_) {
            callbacks.onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                    "reason", host());
            return nullptr;
          }
          if (second_pool_immediate_success_) {
            second_pool_immediate_success_ = false;
            immediate_success_ = true;
          }
          callbacks_.push_back(&callbacks);
          return cancel_;
        });
    EXPECT_CALL(*instance, protocolDescription()).Times(AnyNumber()).WillRepeatedly(Return(type));
    return absl::WrapUnique(instance);
  }

  ConnectionPool::MockInstance* http3Pool() {
    return static_cast<ConnectionPool::MockInstance*>(http3_pool_.get());
  }
  ConnectionPool::MockInstance* http2Pool() {
    return static_cast<ConnectionPool::MockInstance*>(http2_pool_.get());
  }
  ConnectionPool::MockInstance* alternate() {
    return static_cast<ConnectionPool::MockInstance*>(http3_alternate_pool_.get());
  }

  ConnectionPool::Callbacks* callbacks(int index = 0) { return callbacks_[index]; }

  size_t callbackSize() { return callbacks_.size(); }

  size_t wrappedCallbackSize() const { return wrapped_callbacks_.size(); }

  void removeCallbacks() { callbacks_.clear(); }

  bool isHttp3Confirmed() const {
    ASSERT(host_->address()->type() == Network::Address::Type::Ip);
    HttpServerPropertiesCache::Origin origin{"https", host_->hostname(),
                                             host_->address()->ip()->port()};
    HttpServerPropertiesCache::Http3StatusTracker& http3_status_tracker =
        alternate_protocols_->getOrCreateHttp3StatusTracker(origin);
    return http3_status_tracker.isHttp3Confirmed();
  }

  StreamInfo::MockStreamInfo* info_;
  NiceMock<MockRequestEncoder>* encoder_;
  void setDestroying() { destroying_ = true; }
  std::vector<ConnectionPool::Callbacks*> callbacks_;
  NiceMock<Envoy::ConnectionPool::MockCancellable>* cancel_;
  NiceMock<Server::MockOverloadManager> overload_manager_;
  bool immediate_success_{};
  bool immediate_failure_{};
  bool second_pool_immediate_success_{};

  bool alternate_immediate_{true};
  bool alternate_failure_{true};
};

namespace {

class ConnectivityGridTest : public Event::TestUsingSimulatedTime, public testing::Test {
public:
  ConnectivityGridTest()
      : transport_socket_options_(
            std::make_shared<Network::TransportSocketOptionsImpl>("hostname")),
        options_({Http::Protocol::Http11, Http::Protocol::Http2, Http::Protocol::Http3}),
        alternate_protocols_(std::make_shared<HttpServerPropertiesCacheImpl>(
            dispatcher_, std::vector<std::string>(), nullptr, 10)),
        quic_stat_names_(store_.symbolTable()) {
    ON_CALL(factory_context_.server_context_, threadLocal())
        .WillByDefault(ReturnRef(thread_local_));
    // Make sure we test happy eyeballs code.
    address_list_ = {*Network::Utility::resolveUrl("tcp://127.0.0.1:9000"),
                     *Network::Utility::resolveUrl("tcp://[::]:9000")};
  }

  void initialize() {
    quic_connection_persistent_info_ =
#ifdef ENVOY_ENABLE_QUIC
        Quic::createPersistentQuicInfoForCluster(dispatcher_, *cluster_,
                                                 factory_context_.server_context_);
#else
        std::make_unique<PersistentQuicInfo>();
#endif
    const auto primary_address = address_list_.empty()
                                     ? *Network::Utility::resolveUrl("tcp://127.0.0.1:9000")
                                     : address_list_.front();
    host_ = std::shared_ptr<Upstream::HostImpl>(*Upstream::HostImpl::create(
        cluster_, host_impl_hostname_, primary_address, nullptr, nullptr, 1,
        std::make_shared<const envoy::config::core::v3::Locality>(),
        envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 0,
        envoy::config::core::v3::UNKNOWN, address_list_));

    grid_ = std::make_unique<ConnectivityGridForTest>(
        dispatcher_, random_, host_, Upstream::ResourcePriority::Default, socket_options_,
        transport_socket_options_, state_, simTime(), alternate_protocols_, options_,
        quic_stat_names_, *store_.rootScope(), quic_connection_persistent_info_, registry_,
        overload_manager_);
    grid_->cancel_ = &cancel_;
    grid_->info_ = &info_;
    grid_->encoder_ = &encoder_;
  }

  HttpServerPropertiesCacheSharedPtr
  maybeCreateHttpServerPropertiesCacheImpl(bool use_alternate_protocols) {
    HttpServerPropertiesCacheSharedPtr cache;
    if (!use_alternate_protocols) {
      return nullptr;
    }
    return std::make_shared<HttpServerPropertiesCacheImpl>(dispatcher_, std::vector<std::string>(),
                                                           nullptr, 10);
  }

  void addHttp3AlternateProtocol(std::optional<std::chrono::microseconds> rtt = {}) {
    std::vector<HttpServerPropertiesCacheImpl::AlternateProtocol> protocols = {
        {"h3", "", origin_.port_, dispatcher_.timeSource().monotonicTime() + Seconds(5)}};
    alternate_protocols_->setAlternatives(origin_, protocols);
    if (rtt.has_value()) {
      alternate_protocols_->setSrtt(origin_, rtt.value());
    }
    alternate_protocols_->getOrCreateHttp3StatusTracker(origin_);
  }

  HttpServerPropertiesCacheImpl::Origin origin_{"https", "hostname", 9000};
  const Network::ConnectionSocket::OptionsSharedPtr socket_options_;
  Network::TransportSocketOptionsConstSharedPtr transport_socket_options_;
  ConnectivityGrid::ConnectivityOptions options_;
  Upstream::ClusterConnectivityState state_;
  std::shared_ptr<Upstream::MockClusterInfo> cluster_{new NiceMock<Upstream::MockClusterInfo>()};
  NiceMock<Random::MockRandomGenerator> random_;
  HttpServerPropertiesCacheSharedPtr alternate_protocols_;
  NiceMock<Server::Configuration::MockTransportSocketFactoryContext> factory_context_;
  Stats::IsolatedStoreImpl store_{factory_context_.server_context_.serverScope().symbolTable()};
  Quic::QuicStatNames quic_stat_names_;
  PersistentQuicInfoPtr quic_connection_persistent_info_;
  NiceMock<Envoy::ConnectionPool::MockCancellable> cancel_;
  std::shared_ptr<Upstream::HostImpl> host_;
  Upstream::HostDescriptionImpl::AddressVector address_list_;
  NiceMock<Server::MockOverloadManager> overload_manager_;

  NiceMock<ConnPoolCallbacks> callbacks_;
  NiceMock<MockResponseDecoder> decoder_;

  StreamInfo::MockStreamInfo info_;
  NiceMock<MockRequestEncoder> encoder_;
  testing::NiceMock<ThreadLocal::MockInstance> thread_local_;
  NiceMock<Event::MockDispatcher> dispatcher_;

  Quic::TestNetworkObserverRegistry registry_;
  std::unique_ptr<ConnectivityGridForTest> grid_;
  std::string host_impl_hostname_ = "hostname";
};

TEST_F(ConnectivityGridTest, HostnameFromTransportSocketFactory) {
  Network::MockTransportSocketFactory factory;
  Upstream::MockTransportSocketMatcher* transport_socket_matcher =
      dynamic_cast<Upstream::MockTransportSocketMatcher*>(
          cluster_->transport_socket_matcher_.get());
  EXPECT_CALL(*transport_socket_matcher, resolve(_, _, _))
      .WillOnce(Return(Upstream::TransportSocketMatcher::MatchData(
          factory, transport_socket_matcher->stats_, "test")));
  EXPECT_CALL(factory, clientContextConfig())
      .WillOnce(Return(OptRef<const Ssl::ClientContextConfig>()));
  EXPECT_CALL(factory, defaultServerNameIndication)
      .WillRepeatedly(Return("transport_socket_hostname"));
  host_impl_hostname_ = "custom_hostname";
  transport_socket_options_ = std::make_shared<Network::TransportSocketOptionsImpl>();
  initialize();
  // Without "hostname" in the TransportSocketOptionsImpl, this fails over to
  // the host name in HostNameImpl
  EXPECT_EQ("transport_socket_hostname", grid_->getOriginHostname());
}

TEST_F(ConnectivityGridTest, HostnameFromAutoHostSni) {
  Network::MockTransportSocketFactory factory;
  StrictMock<Ssl::MockClientContextConfig> client_context_config;
  EXPECT_CALL(client_context_config, autoHostServerNameIndication()).WillOnce(Return(true));
  Upstream::MockTransportSocketMatcher* transport_socket_matcher =
      dynamic_cast<Upstream::MockTransportSocketMatcher*>(
          cluster_->transport_socket_matcher_.get());
  EXPECT_CALL(*transport_socket_matcher, resolve(_, _, _))
      .WillOnce(Return(Upstream::TransportSocketMatcher::MatchData(
          factory, transport_socket_matcher->stats_, "test")));
  EXPECT_CALL(factory, clientContextConfig())
      .WillOnce(Return(makeOptRef<const Ssl::ClientContextConfig>(client_context_config)));
  EXPECT_CALL(factory, defaultServerNameIndication)
      .WillRepeatedly(Return("transport_socket_hostname"));
  host_impl_hostname_ = "upstream.example.com";
  transport_socket_options_ = std::make_shared<Network::TransportSocketOptionsImpl>();
  initialize();
  EXPECT_EQ("upstream.example.com", grid_->getOriginHostname());
}

TEST_F(ConnectivityGridTest, NoServerNameOverride) {
  host_impl_hostname_ = "custom_hostname";
  transport_socket_options_ = std::make_shared<Network::TransportSocketOptionsImpl>();
  initialize();
  // Without "hostname" in the TransportSocketOptionsImpl, this fails over to
  // the host name in HostNameImpl
  EXPECT_EQ(host_impl_hostname_, grid_->getOriginHostname());
}

// The grid refuses to open an idle connection and creates no pool.
TEST_F(ConnectivityGridTest, OpenIdleConnectionNotSupported) {
  initialize();
  EXPECT_EQ(ConnectionPool::OpenIdleConnectionResult::NotSupported, grid_->openIdleConnection());
  EXPECT_EQ(grid_->http3Pool(), nullptr);
  EXPECT_EQ(grid_->http2Pool(), nullptr);
}

// Test the first pool successfully connecting.
TEST_F(ConnectivityGridTest, Success) {
  initialize();
  EXPECT_EQ("hostname", grid_->getOriginHostname());
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->newStream(decoder_, callbacks_,
                             {/*can_send_early_data_=*/false,
                              /*can_use_http3_=*/true}),
            nullptr);
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_EQ(grid_->http2Pool(), nullptr);

  // onPoolReady should be passed from the pool back to the original caller.
  ASSERT_NE(grid_->callbacks(), nullptr);
  grid_->onHandshakeComplete();
  EXPECT_TRUE(grid_->isHttp3Confirmed());
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks()->onPoolReady(encoder_, host_, info_, std::nullopt);
}

// Test the first pool successfully connecting under the stack of newStream.
TEST_F(ConnectivityGridTest, ImmediateSuccess) {
  initialize();
  addHttp3AlternateProtocol();
  grid_->immediate_success_ = true;

  EXPECT_CALL(callbacks_.pool_ready_, ready());
  EXPECT_EQ(grid_->newStream(decoder_, callbacks_,
                             {/*can_send_early_data=*/false,
                              /*can_use_http3_=*/true}),
            nullptr);
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_FALSE(grid_->isHttp3Broken());
  EXPECT_FALSE(grid_->isHttp3Confirmed());
}

// Test the first pool failing and the second connecting.
TEST_F(ConnectivityGridTest, DoubleFailureThenSuccessSerial) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  initialize();
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  EXPECT_LOG_CONTAINS("trace", "http3 pool attempting to create a new stream to host 'hostname'",
                      grid_->newStream(decoder_, callbacks_,
                                       {/*can_send_early_data=*/false,
                                        /*can_use_http3_=*/true}));

  EXPECT_NE(grid_->http3Pool(), nullptr);

  // onPoolFailure should not be passed up the first time. Instead the grid
  // should fail over to the second pool.
  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);

  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages(
          {{"trace", "http3 pool failed to create connection to host 'hostname'"},
           {"trace", "alternate pool failed to create connection to host 'hostname'"},
           {"trace", "http2 pool attempting to create a new stream to host 'hostname'"}}),
      grid_->callbacks()->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                        "reason", host_));
  ASSERT_NE(grid_->http2Pool(), nullptr);

  // onPoolReady should be passed from the pool back to the original caller.
  ASSERT_NE(grid_->callbacks(), nullptr);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  EXPECT_LOG_CONTAINS("trace", "http2 pool successfully connected to host 'hostname'",
                      grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt));
  EXPECT_TRUE(grid_->isHttp3Broken());
}

// Test HTTP/3 attempting to use the alternate pool immediately if it's connected and TCP not
// delayed.
TEST_F(ConnectivityGridTest, ThreeParallelConnections) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  // Force HTTP3 to have recently failed. Theoretically this shouldn't happen if
  // the alternate pool is in use (Http3 should not have failed recently if it's
  // working) but test all 3 in parallel just in case some bug allows this to happen.
  grid_->onZeroRttHandshakeFailed();
  EXPECT_TRUE(ConnectivityGridForTest::hasHttp3FailedRecently(*grid_));

  grid_->getOrCreateHttp3Pool();
  grid_->getOrCreateHttp2Pool();
  grid_->createHttp3AlternatePool();

  // Set things up so the H3 pool is unused and the alternate pool is in use.
  // This will force H3 to attempt the alternate pool immediately.
  EXPECT_CALL(*grid_->http3Pool(), hasActiveConnections).WillOnce(Return(false));
  EXPECT_CALL(*grid_->alternate(), hasActiveConnections).WillOnce(Return(true));

  // Expect both pools to get a new stream attempt.
  EXPECT_CALL(*grid_->http3Pool(), newStream).WillOnce(Return(&cancel_));
  EXPECT_CALL(*grid_->alternate(), newStream).WillOnce(Return(&cancel_));
  EXPECT_CALL(*grid_->http2Pool(), newStream).WillOnce(Return(&cancel_));

  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data=*/false,
                    /*can_use_http3_=*/true});
}

TEST_F(ConnectivityGridTest, ParallelConnectionsNoTcpDelayQuicSucceedsFirstThenQuic) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.quic_no_tcp_delay", "true"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages(
          {{"trace", "http3 pool attempting to create a new stream to host 'hostname'"},
           {"trace", "http2 pool attempting to create a new stream to host 'hostname'"}}),
      {
        grid_->newStream(decoder_, callbacks_,
                         {/*can_send_early_data=*/false,
                          /*can_use_http3_=*/true});
      });

  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);
  // Contains QUIC and TCP.
  ASSERT_EQ(grid_->callbackSize(), 2);

  // QUIC finishes first.
  grid_->onHandshakeComplete();
  EXPECT_TRUE(grid_->isHttp3Confirmed());
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  EXPECT_LOG_CONTAINS("trace", "http3 pool successfully connected to host 'hostname'",
                      grid_->callbacks(0)->onPoolReady(encoder_, host_, info_, std::nullopt));
  // The in-flight TCP connection attempt after HTTP/3 pool successfully connected to the host is
  // cancelled.

  grid_->removeCallbacks();

  // Create a new stream now that we have an updated HTTP/3 status.
  EXPECT_LOG_CONTAINS("trace", "http3 pool attempting to create a new stream to host 'hostname'",
                      grid_->newStream(decoder_, callbacks_,
                                       {/*can_send_early_data=*/false,
                                        /*can_use_http3_=*/true}));

  // Because HTTP/3 is confirmed, we skip attempting a TCP connection, so there is only one callback
  // for QUIC.
  ASSERT_EQ(grid_->callbackSize(), 1);
  grid_->onHandshakeComplete();
  EXPECT_TRUE(grid_->isHttp3Confirmed());
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  EXPECT_LOG_CONTAINS("trace", "http3 pool successfully connected to host 'hostname'",
                      grid_->callbacks(0)->onPoolReady(encoder_, host_, info_, std::nullopt));
}

TEST_F(ConnectivityGridTest, ParallelConnectionsNoTcpDelayTcpSucceedsFirstThenQuic) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.quic_no_tcp_delay", "true"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages(
          {{"trace", "http3 pool attempting to create a new stream to host 'hostname'"},
           {"trace", "http2 pool attempting to create a new stream to host 'hostname'"}}),
      {
        grid_->newStream(decoder_, callbacks_,
                         {/*can_send_early_data=*/false,
                          /*can_use_http3_=*/true});
      });

  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);
  // Contains QUIC and TCP.
  ASSERT_EQ(grid_->callbackSize(), 2);

  // TCP finishes first.
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  EXPECT_LOG_CONTAINS("trace", "http2 pool successfully connected to host 'hostname'",
                      grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt));
  // HTTP/3 is still not confirmed and also not marked broken.
  EXPECT_FALSE(grid_->isHttp3Confirmed());
  EXPECT_FALSE(grid_->isHttp3Broken());

  // QUIC finishes second.
  grid_->onHandshakeComplete();
  EXPECT_TRUE(grid_->isHttp3Confirmed());
  EXPECT_LOG_CONTAINS("trace", "http3 pool successfully connected to host 'hostname'",
                      grid_->callbacks(0)->onPoolReady(encoder_, host_, info_, std::nullopt));

  grid_->removeCallbacks();

  // Create a new stream now that we have an updated HTTP/3 status.
  EXPECT_LOG_CONTAINS("trace", "http3 pool attempting to create a new stream to host 'hostname'",
                      grid_->newStream(decoder_, callbacks_,
                                       {/*can_send_early_data=*/false,
                                        /*can_use_http3_=*/true}));

  // Because HTTP/3 is confirmed, we skip attempting a TCP connection.
  ASSERT_EQ(grid_->callbackSize(), 1);
  grid_->onHandshakeComplete();
  EXPECT_TRUE(grid_->isHttp3Confirmed());
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  EXPECT_LOG_CONTAINS("trace", "http3 pool successfully connected to host 'hostname'",
                      grid_->callbacks(0)->onPoolReady(encoder_, host_, info_, std::nullopt));
}

TEST_F(ConnectivityGridTest, ParallelConnectionsNoTcpDelayQuicFailsTcpSucceeds) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.quic_no_tcp_delay", "true"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages(
          {{"trace", "http3 pool attempting to create a new stream to host 'hostname'"},
           {"trace", "http2 pool attempting to create a new stream to host 'hostname'"}}),
      {
        grid_->newStream(decoder_, callbacks_,
                         {/*can_send_early_data=*/false,
                          /*can_use_http3_=*/true});
      });

  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);
  // Contains QUIC and TCP.
  ASSERT_EQ(grid_->callbackSize(), 2);

  // Force QUIC to fail.
  EXPECT_LOG_CONTAINS(
      "trace", "http3 pool failed to create connection to host 'hostname'",
      grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                         "reason", host_));
  // HTTP/3 is still not marked broken yet.
  EXPECT_FALSE(grid_->isHttp3Broken());
  if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.http3_happy_eyeballs")) {
    // Also force the alternate QUIC to fail.
    EXPECT_LOG_CONTAINS(
        "trace", "alternate pool failed to create connection to host 'hostname'",
        grid_->callbacks(2)->onPoolFailure(
            ConnectionPool::PoolFailureReason::LocalConnectionFailure, "reason", host_));
    // HTTP/3 is still not marked broken yet.
    EXPECT_FALSE(grid_->isHttp3Broken());
  }

  // TCP succeeds.
  EXPECT_LOG_CONTAINS("trace", "http2 pool successfully connected to host 'hostname'",
                      grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt));
  // HTTP/3 is now marked broken because HTTP/3 failed and TCP succeeded.
  EXPECT_TRUE(grid_->isHttp3Broken());

  grid_->removeCallbacks();

  // Create a new stream now that we have a broken HTTP/3 status.
  EXPECT_LOG_CONTAINS("trace", "http2 pool attempting to create a new stream to host 'hostname'",
                      grid_->newStream(decoder_, callbacks_,
                                       {/*can_send_early_data=*/false,
                                        /*can_use_http3_=*/true}));

  // Because HTTP/3 is broken, we skip QUIC, so there is only one callback for TCP.
  ASSERT_EQ(grid_->callbackSize(), 1);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  EXPECT_LOG_CONTAINS("trace", "http2 pool successfully connected to host 'hostname'",
                      grid_->callbacks(0)->onPoolReady(encoder_, host_, info_, std::nullopt));
}

// A pending request timeout in the HTTP/3 pool does not show that HTTP/3 fails to connect, so TCP
// succeeding afterwards does not mark HTTP/3 broken.
TEST_F(ConnectivityGridTest, ParallelConnectionsQuicPendingTimeoutTcpSucceeds) {
  TestScopedRuntime scoped_runtime;
  // Without the second QUIC attempt, a QUIC connect failure here would mark HTTP/3 broken.
  scoped_runtime.mergeValues({{"envoy.reloadable_features.quic_no_tcp_delay", "true"},
                              {"envoy.reloadable_features.http3_happy_eyeballs", "false"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data=*/false,
                    /*can_use_http3_=*/true});
  // Contains QUIC and TCP.
  ASSERT_EQ(grid_->callbackSize(), 2);

  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout", host_);

  // HTTP/3 is marked broken only once TCP succeeds, so this is where a connect failure would show.
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_FALSE(grid_->isHttp3Broken());
}

// When TCP serves the request first and the HTTP/3 attempt the grid keeps then ends with a pending
// timeout, HTTP/3 is not marked broken.
TEST_F(ConnectivityGridTest, ParallelConnectionsTcpSucceedsQuicPendingTimeout) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.quic_no_tcp_delay", "true"},
                              {"envoy.reloadable_features.http3_happy_eyeballs", "false"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data=*/false,
                    /*can_use_http3_=*/true});
  ASSERT_EQ(grid_->callbackSize(), 2);

  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt);
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout", host_);
  EXPECT_FALSE(grid_->isHttp3Broken());
}

// When both attempts end with a pending timeout and neither failed to connect, the caller sees the
// pending timeout.
TEST_F(ConnectivityGridTest, ParallelConnectionsBothPendingTimeoutsReportPendingTimeout) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.quic_no_tcp_delay", "true"},
                              {"envoy.reloadable_features.http3_happy_eyeballs", "false"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data=*/false,
                    /*can_use_http3_=*/true});
  ASSERT_EQ(grid_->callbackSize(), 2);

  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout", host_);
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout", host_);
  EXPECT_EQ(ConnectionPool::PoolFailureReason::PendingTimeout, callbacks_.reason_);
}

// A pending timeout does not show that the host failed, so when TCP fails to connect and the HTTP/3
// attempt then ends with a pending timeout, the caller sees the TCP failure, which it can charge
// to the host, and the details keep the pending timeout.
TEST_F(ConnectivityGridTest, ParallelConnectionsTcpFailsQuicPendingTimeoutReportsTcpFailure) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.quic_no_tcp_delay", "true"},
                              {"envoy.reloadable_features.http3_happy_eyeballs", "false"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data=*/false,
                    /*can_use_http3_=*/true});
  ASSERT_EQ(grid_->callbackSize(), 2);

  grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout", host_);
  EXPECT_EQ(ConnectionPool::PoolFailureReason::LocalConnectionFailure, callbacks_.reason_);
  EXPECT_EQ(callbacks_.transport_failure_reason_,
            "reason (with other attempt failure reason 4, QUIC: pending request timeout)");
}

// When HTTP/3 fails to connect and the TCP attempt then ends with a pending timeout, the caller
// sees the HTTP/3 failure, and the TCP pending timeout is no evidence that TCP works, so HTTP/3 is
// not marked broken.
TEST_F(ConnectivityGridTest, ParallelConnectionsQuicTimeoutTcpPendingTimeoutReportsQuicTimeout) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.quic_no_tcp_delay", "true"},
                              {"envoy.reloadable_features.http3_happy_eyeballs", "false"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data=*/false,
                    /*can_use_http3_=*/true});
  ASSERT_EQ(grid_->callbackSize(), 2);

  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::Timeout, "reason", host_);
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout", host_);
  EXPECT_EQ(ConnectionPool::PoolFailureReason::Timeout, callbacks_.reason_);
  EXPECT_EQ(callbacks_.transport_failure_reason_,
            "reason (with other attempt failure reason 4, TCP: pending request timeout)");
  EXPECT_FALSE(grid_->isHttp3Broken());
}

// When TCP ends with a pending timeout and HTTP/3 then fails to connect, the caller sees the HTTP/3
// failure, and HTTP/3 is not marked broken, since TCP did not show that it works.
TEST_F(ConnectivityGridTest, ParallelConnectionsTcpPendingTimeoutQuicTimeoutReportsQuicTimeout) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.quic_no_tcp_delay", "true"},
                              {"envoy.reloadable_features.http3_happy_eyeballs", "false"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data=*/false,
                    /*can_use_http3_=*/true});
  ASSERT_EQ(grid_->callbackSize(), 2);

  grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout", host_);
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::Timeout, "reason", host_);
  EXPECT_EQ(ConnectionPool::PoolFailureReason::Timeout, callbacks_.reason_);
  EXPECT_EQ(callbacks_.transport_failure_reason_,
            "reason (with earlier attempt failure reason 4, TCP: pending request timeout)");
  EXPECT_FALSE(grid_->isHttp3Broken());
}

// When the HTTP/3 attempt ends with a pending timeout and TCP then fails to connect, the caller
// sees the TCP failure.
TEST_F(ConnectivityGridTest, ParallelConnectionsQuicPendingTimeoutTcpFailsReportsTcpFailure) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.quic_no_tcp_delay", "true"},
                              {"envoy.reloadable_features.http3_happy_eyeballs", "false"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data=*/false,
                    /*can_use_http3_=*/true});
  ASSERT_EQ(grid_->callbackSize(), 2);

  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout", host_);
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::RemoteConnectionFailure,
                                     "reason", host_);
  EXPECT_EQ(ConnectionPool::PoolFailureReason::RemoteConnectionFailure, callbacks_.reason_);
  EXPECT_EQ(callbacks_.transport_failure_reason_,
            "reason (with earlier attempt failure reason 4, QUIC: pending request timeout)");
}

// An overflow says nothing about the host's connectivity, so an overflow after a pending request
// timeout stays an overflow, which the router does not retry.
TEST_F(ConnectivityGridTest, ParallelConnectionsQuicPendingTimeoutTcpOverflowReportsOverflow) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.quic_no_tcp_delay", "true"},
                              {"envoy.reloadable_features.http3_happy_eyeballs", "false"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data=*/false,
                    /*can_use_http3_=*/true});
  ASSERT_EQ(grid_->callbackSize(), 2);

  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout", host_);
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::Overflow, "", nullptr);
  EXPECT_EQ(ConnectionPool::PoolFailureReason::Overflow, callbacks_.reason_);
}

// When HTTP/3 fails to connect before TCP starts and TCP then ends with a pending timeout, the
// caller still sees the HTTP/3 failure, though no other attempt was in flight when it failed.
TEST_F(ConnectivityGridTest, SerialQuicFailureTcpPendingTimeoutReportsQuicFailure) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "false"}});

  initialize();
  addHttp3AlternateProtocol();
  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data=*/false,
                    /*can_use_http3_=*/true});
  ASSERT_EQ(grid_->callbackSize(), 1);

  // The HTTP/3 failure starts TCP, with no other attempt in flight.
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);
  ASSERT_NE(grid_->http2Pool(), nullptr);
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout", host_);
  EXPECT_EQ(ConnectionPool::PoolFailureReason::LocalConnectionFailure, callbacks_.reason_);
  EXPECT_EQ(callbacks_.transport_failure_reason_,
            "reason (with other attempt failure reason 4, TCP: pending request timeout)");
  EXPECT_FALSE(grid_->isHttp3Broken());
}

// When the HTTP/3 attempt ends with a pending timeout before TCP starts and TCP then times out
// connecting, the caller sees the TCP connect timeout.
TEST_F(ConnectivityGridTest, SerialQuicPendingTimeoutTcpTimeoutReportsTcpTimeout) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "false"}});

  initialize();
  addHttp3AlternateProtocol();
  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data=*/false,
                    /*can_use_http3_=*/true});
  ASSERT_EQ(grid_->callbackSize(), 1);

  // The HTTP/3 pending timeout starts TCP, with no other attempt in flight.
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout", host_);
  ASSERT_NE(grid_->http2Pool(), nullptr);
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::Timeout, "reason", host_);
  EXPECT_EQ(ConnectionPool::PoolFailureReason::Timeout, callbacks_.reason_);
  // The pending timeout ended before TCP started, so no other attempt was in flight to name it.
  EXPECT_EQ(callbacks_.transport_failure_reason_, "reason");
}

// With HTTP/3 happy eyeballs, a pending request timeout on the first HTTP/3 address is no evidence
// that HTTP/3 fails to connect, so the alternate address failing and TCP then succeeding does not
// mark HTTP/3 broken.
TEST_F(ConnectivityGridTest, ParallelConnectionsQuicPendingTimeoutAlternateFailsTcpSucceeds) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();

  // This timer will be returned and armed as the grid creates the wrapper's failover timer.
  Event::MockTimer* failover_timer = new StrictMock<MockTimer>(&dispatcher_);
  EXPECT_CALL(*failover_timer, enableTimer(std::chrono::milliseconds(300), nullptr)).Times(2);
  EXPECT_CALL(*failover_timer, enabled()).WillRepeatedly(Return(false));

  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data=*/false,
                    /*can_use_http3_=*/true});
  // The failover timer starts the alternate HTTP/3 address and TCP.
  failover_timer->invokeCallback();
  ASSERT_EQ(grid_->callbackSize(), 3);

  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout", host_);
  grid_->callbacks(2)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);
  EXPECT_FALSE(grid_->isHttp3Broken());
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_FALSE(grid_->isHttp3Broken());
}

// With HTTP/3 happy eyeballs, a pending request timeout on the first HTTP/3 address still starts
// the alternate address, as any other HTTP/3 failure does, and that address failing does not mark
// HTTP/3 broken once TCP serves the request.
TEST_F(ConnectivityGridTest, SerialQuicPendingTimeoutStartsAlternateAddress) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data=*/false,
                    /*can_use_http3_=*/true});
  ASSERT_EQ(grid_->callbackSize(), 1);

  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout", host_);
  ASSERT_EQ(grid_->callbackSize(), 2);
  EXPECT_NE(grid_->alternate(), nullptr);
  EXPECT_EQ(grid_->http2Pool(), nullptr);

  // The alternate address failing starts TCP, which then serves the request.
  grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);
  ASSERT_NE(grid_->http2Pool(), nullptr);
  ASSERT_EQ(grid_->callbackSize(), 3);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(2)->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_FALSE(grid_->isHttp3Broken());
}

// With three attempts, a pending timeout between the first HTTP/3 address's connect failure and the
// last attempt's pending timeout does not hide that connect failure from the caller.
TEST_F(ConnectivityGridTest, ParallelConnectionsQuicFailsThenTwoPendingTimeoutsReportsQuicFailure) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();

  // This timer will be returned and armed as the grid creates the wrapper's failover timer.
  Event::MockTimer* failover_timer = new StrictMock<MockTimer>(&dispatcher_);
  EXPECT_CALL(*failover_timer, enableTimer(std::chrono::milliseconds(300), nullptr)).Times(2);
  EXPECT_CALL(*failover_timer, enabled()).WillRepeatedly(Return(false));

  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data=*/false,
                    /*can_use_http3_=*/true});
  // The failover timer starts the alternate HTTP/3 address and TCP.
  failover_timer->invokeCallback();
  ASSERT_EQ(grid_->callbackSize(), 3);

  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::RemoteConnectionFailure,
                                     "reason", host_);
  grid_->callbacks(2)->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout", host_);
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout", host_);
  EXPECT_EQ(ConnectionPool::PoolFailureReason::RemoteConnectionFailure, callbacks_.reason_);
  EXPECT_EQ(callbacks_.transport_failure_reason_,
            "reason (with other attempt failure reason 4, TCP: pending request timeout)");
  EXPECT_FALSE(grid_->isHttp3Broken());
}

// When both HTTP/3 addresses fail to connect and TCP then ends with a pending timeout, the caller
// sees the latest connect failure, as it does when a connect failure ends last.
TEST_F(ConnectivityGridTest, ParallelConnectionsTwoQuicFailuresThenTcpPendingTimeout) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();

  // This timer will be returned and armed as the grid creates the wrapper's failover timer.
  Event::MockTimer* failover_timer = new StrictMock<MockTimer>(&dispatcher_);
  EXPECT_CALL(*failover_timer, enableTimer(std::chrono::milliseconds(300), nullptr)).Times(2);
  EXPECT_CALL(*failover_timer, enabled()).WillRepeatedly(Return(false));

  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data=*/false,
                    /*can_use_http3_=*/true});
  // The failover timer starts the alternate HTTP/3 address and TCP.
  failover_timer->invokeCallback();
  ASSERT_EQ(grid_->callbackSize(), 3);

  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "first reason", host_);
  grid_->callbacks(2)->onPoolFailure(ConnectionPool::PoolFailureReason::RemoteConnectionFailure,
                                     "second reason", host_);
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout", host_);
  EXPECT_EQ(ConnectionPool::PoolFailureReason::RemoteConnectionFailure, callbacks_.reason_);
  EXPECT_EQ(callbacks_.transport_failure_reason_,
            "second reason (with other attempt failure reason 4, TCP: pending request timeout)");
}

TEST_F(ConnectivityGridTest, ParallelConnectionsNoTcpDelayTcpAndQuicFail) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.quic_no_tcp_delay", "true"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages(
          {{"trace", "http3 pool attempting to create a new stream to host 'hostname'"},
           {"trace", "http2 pool attempting to create a new stream to host 'hostname'"}}),
      {
        grid_->newStream(decoder_, callbacks_,
                         {/*can_send_early_data=*/false,
                          /*can_use_http3_=*/true});
      });

  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);
  // Contains QUIC and TCP.
  ASSERT_EQ(grid_->callbackSize(), 2);

  // Force QUIC to fail.
  EXPECT_LOG_CONTAINS(
      "trace", "http3 pool failed to create connection to host 'hostname'",
      grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                         "reason", host_));
  // HTTP/3 is still not marked broken yet.
  EXPECT_FALSE(grid_->isHttp3Broken());
  if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.http3_happy_eyeballs")) {
    // Also force the alternate QUIC to fail.
    EXPECT_LOG_CONTAINS(
        "trace", "alternate pool failed to create connection to host 'hostname'",
        grid_->callbacks(2)->onPoolFailure(
            ConnectionPool::PoolFailureReason::LocalConnectionFailure, "reason", host_));
    // HTTP/3 is still not marked broken yet.
    EXPECT_FALSE(grid_->isHttp3Broken());
  }

  // Force TCP to fail.
  EXPECT_LOG_CONTAINS(
      "trace", "http2 pool failed to create connection to host 'hostname'",
      grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                         "reason", host_));
  // Because TCP failed, HTTP/3 is not marked broken.
  EXPECT_FALSE(grid_->isHttp3Broken());

  grid_->removeCallbacks();

  // Because HTTP/3 status is neither marked confirmed nor broken, we will attempt both HTTP/3 and
  // HTTP/2.
  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages(
          {{"trace", "http3 pool attempting to create a new stream to host 'hostname'"},
           {"trace", "http2 pool attempting to create a new stream to host 'hostname'"}}),
      {
        grid_->newStream(decoder_, callbacks_,
                         {/*can_send_early_data=*/false,
                          /*can_use_http3_=*/true});
      });
}

TEST_F(ConnectivityGridTest, ParallelConnectionsNoTcpDelayTcpFailsQuicSucceeds) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.quic_no_tcp_delay", "true"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  EXPECT_LOG_CONTAINS_ALL_OF(
      Envoy::ExpectedLogMessages(
          {{"trace", "http3 pool attempting to create a new stream to host 'hostname'"},
           {"trace", "http2 pool attempting to create a new stream to host 'hostname'"}}),
      {
        grid_->newStream(decoder_, callbacks_,
                         {/*can_send_early_data=*/false,
                          /*can_use_http3_=*/true});
      });

  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);
  // Contains QUIC and TCP.
  ASSERT_EQ(grid_->callbackSize(), 2);

  // Force TCP to fail.
  EXPECT_LOG_CONTAINS(
      "trace", "http2 pool failed to create connection to host 'hostname'",
      grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                         "reason", host_));
  // QUIC succeeds.
  grid_->onHandshakeComplete();
  EXPECT_TRUE(grid_->isHttp3Confirmed());
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  EXPECT_LOG_CONTAINS("trace", "http3 pool successfully connected to host 'hostname'",
                      grid_->callbacks(0)->onPoolReady(encoder_, host_, info_, std::nullopt));
  EXPECT_TRUE(grid_->isHttp3Confirmed());

  grid_->removeCallbacks();

  // Create a new stream now that we have a confirmed HTTP/3 status.
  EXPECT_LOG_CONTAINS("trace", "http3 pool attempting to create a new stream to host 'hostname'",
                      grid_->newStream(decoder_, callbacks_,
                                       {/*can_send_early_data=*/false,
                                        /*can_use_http3_=*/true}));

  // Because HTTP/3 is confirmed, we skip TCP, so there is only one callback for QUIC.
  ASSERT_EQ(grid_->callbackSize(), 1);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  EXPECT_LOG_CONTAINS("trace", "http3 pool successfully connected to host 'hostname'",
                      grid_->callbacks(0)->onPoolReady(encoder_, host_, info_, std::nullopt));
}

// Same test as above but with the H3 alternate pool succeeding inline no TCP is attempted.
TEST_F(ConnectivityGridTest, ParallelH3NoTcp) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  // Force HTTP3 to have recently failed. Theoretically this shouldn't happen if
  // the alternate pool is in use (Http3 should not have failed recently if it's
  // working) but test all 3 in parallel just in case some bug allows this to happen.
  grid_->onZeroRttHandshakeFailed();
  EXPECT_TRUE(ConnectivityGridForTest::hasHttp3FailedRecently(*grid_));

  grid_->getOrCreateHttp3Pool();
  grid_->getOrCreateHttp2Pool();
  grid_->createHttp3AlternatePool();

  // Set things up so the H3 pool is unused and the alternate pool is in use.
  // This will force H3 to attempt the alternate pool immediately.
  EXPECT_CALL(*grid_->http3Pool(), hasActiveConnections).WillOnce(Return(false));
  EXPECT_CALL(*grid_->alternate(), hasActiveConnections).WillOnce(Return(true));

  // Expect both pools to get a new stream attempt.
  EXPECT_CALL(*grid_->http3Pool(), newStream).WillOnce(Return(&cancel_));
  EXPECT_CALL(*grid_->alternate(), newStream)
      .WillOnce(
          [&](Http::ResponseDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolReady(encoder_, host_, info_, std::nullopt);
            return nullptr;
          });
  EXPECT_CALL(cancel_, cancel(_));
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  EXPECT_CALL(*grid_->http2Pool(), newStream).Times(0);

  EXPECT_EQ(nullptr, grid_->newStream(decoder_, callbacks_,
                                      {/*can_send_early_data=*/false,
                                       /*can_use_http3_=*/true}));
}

// Test all three connections in parallel, H3 failing and TCP connecting.
TEST_F(ConnectivityGridTest, ParallelConnectionsTcpConnects) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  // This timer will be returned and armed as the grid creates the wrapper's failover timer.
  Event::MockTimer* failover_timer = new StrictMock<MockTimer>(&dispatcher_);
  EXPECT_CALL(*failover_timer, enableTimer(std::chrono::milliseconds(300), nullptr)).Times(2);
  EXPECT_CALL(*failover_timer, enabled()).WillRepeatedly(Return(false));

  EXPECT_LOG_CONTAINS("trace", "http3 pool attempting to create a new stream to host 'hostname'",
                      grid_->newStream(decoder_, callbacks_,
                                       {/*can_send_early_data=*/false,
                                        /*can_use_http3_=*/true}));

  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_EQ(grid_->http2Pool(), nullptr);
  EXPECT_EQ(grid_->alternate(), nullptr);

  // The failover timer should kick off H3 alternate and H2
  failover_timer->invokeCallback();
  EXPECT_NE(grid_->http2Pool(), nullptr);
  EXPECT_NE(grid_->alternate(), nullptr);

  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  // Fail the alternate pool. H3 should not be broken.
  grid_->callbacks(2)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);
  EXPECT_FALSE(grid_->isHttp3Broken());

  // Fail the H3 pool. H3 should still not be broken as TCP has not connected.
  grid_->callbacks()->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                    "reason", host_);
  EXPECT_FALSE(grid_->isHttp3Broken());

  // Now TCP connects. H3 should be marked broken.
  // onPoolReady should be passed from the pool back to the original caller.
  ASSERT_NE(grid_->callbacks(), nullptr);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  EXPECT_LOG_CONTAINS("trace", "http2 pool successfully connected to host 'hostname'",
                      grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt));
  EXPECT_TRUE(grid_->isHttp3Broken());
}

// Verify HTTP/3 happy eyeballs attempts the alternate family pool even when the host address list
// has multiple addresses of the primary family (e.g., multiple AAAA records) before the secondary
// family.
TEST_F(ConnectivityGridTest, TimeoutThenAlternateHttp3MultiIpv6BeforeIpv4) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  address_list_ = {*Network::Utility::resolveUrl("tcp://[::1]:9000"),
                   *Network::Utility::resolveUrl("tcp://[::2]:9000"),
                   *Network::Utility::resolveUrl("tcp://127.0.0.1:9000"),
                   *Network::Utility::resolveUrl("tcp://127.0.0.2:9000")};
  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  Event::MockTimer* failover_timer = new StrictMock<MockTimer>(&dispatcher_);
  EXPECT_CALL(*failover_timer, enableTimer(std::chrono::milliseconds(300), nullptr)).Times(2);
  EXPECT_CALL(*failover_timer, enabled()).WillRepeatedly(Return(false));

  EXPECT_NE(nullptr, grid_->newStream(decoder_, callbacks_,
                                      {/*can_send_early_data_=*/false,
                                       /*can_use_http3_=*/true}));
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_EQ(grid_->http2Pool(), nullptr);
  EXPECT_EQ(grid_->alternate(), nullptr);

  // The failover timer should start both H2 and the alternate-family H3 pool.
  failover_timer->invokeCallback();
  EXPECT_NE(grid_->http2Pool(), nullptr);
  EXPECT_NE(grid_->alternate(), nullptr);

  // Alternate H3 succeeds, cancelling the pending primary H3 and H2 attempts.
  EXPECT_CALL(cancel_, cancel(_)).Times(2);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(2)->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_FALSE(grid_->isHttp3Broken());
}

TEST_F(ConnectivityGridTest, ImmediateH3FailureMultiIpv6BeforeIpv4TriesAlternate) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  address_list_ = {*Network::Utility::resolveUrl("tcp://[::1]:9000"),
                   *Network::Utility::resolveUrl("tcp://[::2]:9000"),
                   *Network::Utility::resolveUrl("tcp://127.0.0.1:9000")};
  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();

  EXPECT_NE(nullptr, grid_->newStream(decoder_, callbacks_,
                                      {/*can_send_early_data_=*/false,
                                       /*can_use_http3_=*/true}));
  ASSERT_NE(grid_->http3Pool(), nullptr);

  // Primary H3 failure should immediately attempt the alternate H3 pool rather than skipping to H2.
  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);
  EXPECT_NE(grid_->alternate(), nullptr);
  EXPECT_EQ(grid_->http2Pool(), nullptr);

  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_FALSE(grid_->isHttp3Broken());
}

// Test all three connections in parallel, TCP fails and H3 connecting.
TEST_F(ConnectivityGridTest, ParallelConnectionsTcpFailsFirst) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  // This timer will be returned and armed as the grid creates the wrapper's failover timer.
  Event::MockTimer* failover_timer = new StrictMock<MockTimer>(&dispatcher_);
  EXPECT_CALL(*failover_timer, enableTimer(std::chrono::milliseconds(300), nullptr)).Times(2);
  EXPECT_CALL(*failover_timer, enabled()).WillRepeatedly(Return(false));

  EXPECT_LOG_CONTAINS("trace", "http3 pool attempting to create a new stream to host 'hostname'",
                      grid_->newStream(decoder_, callbacks_,
                                       {/*can_send_early_data=*/false,
                                        /*can_use_http3_=*/true}));

  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_EQ(grid_->http2Pool(), nullptr);
  EXPECT_EQ(grid_->alternate(), nullptr);

  // The failover timer should kick off H3 alternate and H2
  failover_timer->invokeCallback();
  EXPECT_NE(grid_->http2Pool(), nullptr);
  EXPECT_NE(grid_->alternate(), nullptr);

  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  // Fail the H3 pool. H3 should still not be broken as TCP has not connected.
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "handshake timeout1", host_);
  EXPECT_FALSE(grid_->isHttp3Broken());

  // Fail the TCP pool. H3 should still not be broken.
  grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "TCP failure details", host_);
  EXPECT_FALSE(grid_->isHttp3Broken());

  // Now the alternate H3 pool also fail.
  // onPoolFailure should be passed from the pool back to the original caller.
  ASSERT_NE(grid_->callbacks(), nullptr);
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  grid_->callbacks(2)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "handshake timeout2", host_);
  EXPECT_FALSE(grid_->isHttp3Broken());
  // Only the previous TCP failure details will be appended.
  EXPECT_EQ(callbacks_.transport_failure_reason_,
            "handshake timeout2 (with earlier attempt failure reason 1, TCP: TCP failure details)");
}

// Test the first pool failing inline but http/3 happy eyeballs succeeding inline
TEST_F(ConnectivityGridTest, H3HappyEyeballsMeansNoH2Pool) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  // The alternate H3 pool will succeed inline.
  initialize();
  grid_->alternate_failure_ = false;
  grid_->immediate_failure_ = true;
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  EXPECT_CALL(callbacks_.pool_ready_, ready());
  EXPECT_EQ(nullptr, grid_->newStream(decoder_, callbacks_,
                                      {/*can_send_early_data=*/false,
                                       /*can_use_http3_=*/true}));

  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->alternate(), nullptr);
  EXPECT_EQ(grid_->http2Pool(), nullptr);
}

// Test both connections happening in parallel and the second connecting.
TEST_F(ConnectivityGridTest, TimeoutThenSuccessParallelH2Connects) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  initialize();
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  // This timer will be returned and armed as the grid creates the wrapper's failover timer.
  Event::MockTimer* failover_timer = new StrictMock<MockTimer>(&dispatcher_);
  EXPECT_CALL(*failover_timer, enableTimer(std::chrono::milliseconds(300), nullptr)).Times(2);
  EXPECT_CALL(*failover_timer, enabled()).WillRepeatedly(Return(false));

  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data_=*/false,
                    /*can_use_http3_=*/true});
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_TRUE(failover_timer->enabled_);

  // Kick off the second connection.
  failover_timer->invokeCallback();
  EXPECT_NE(grid_->http2Pool(), nullptr);
  // QUIC happy eyeballs fails inline by default but should be tried.
  EXPECT_NE(grid_->alternate(), nullptr);

  // onPoolFailure should not be passed up the first time. Instead the grid
  // should wait on the second pool.
  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  grid_->callbacks()->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                    "reason", host_);

  // onPoolReady should be passed from the pool back to the original caller.
  EXPECT_NE(grid_->callbacks(), nullptr);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_TRUE(grid_->isHttp3Broken());
}

// Test both connections happening in parallel and the second connecting.
TEST_F(ConnectivityGridTest, TimeoutThenSuccessParallelH2ConnectsNoHE) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  address_list_ = {*Network::Utility::resolveUrl("tcp://127.0.0.1:9000"),
                   *Network::Utility::resolveUrl("tcp://127.0.0.1:9001")};
  initialize();
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  // This timer will be returned and armed as the grid creates the wrapper's failover timer.
  Event::MockTimer* failover_timer = new StrictMock<MockTimer>(&dispatcher_);
  EXPECT_CALL(*failover_timer, enableTimer(std::chrono::milliseconds(300), nullptr)).Times(2);
  EXPECT_CALL(*failover_timer, enabled()).WillRepeatedly(Return(false));

  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data_=*/false,
                    /*can_use_http3_=*/true});
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_TRUE(failover_timer->enabled_);

  // Kick off the second connection.
  failover_timer->invokeCallback();
  EXPECT_NE(grid_->http2Pool(), nullptr);
  // Unlike the test above, QUIC happy eyeballs should not be tried because
  // there's only one address family.
  EXPECT_EQ(grid_->alternate(), nullptr);

  // onPoolFailure should not be passed up the first time. Instead the grid
  // should wait on the second pool.
  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  grid_->callbacks()->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                    "reason", host_);

  // onPoolReady should be passed from the pool back to the original caller.
  EXPECT_NE(grid_->callbacks(), nullptr);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_TRUE(grid_->isHttp3Broken());
}

// Test timer is affected by prior rtt.
TEST_F(ConnectivityGridTest, SrttMatters) {
  addHttp3AlternateProtocol(std::chrono::microseconds(2000));
  initialize();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  // This timer will be returned and armed based on prior rtt.
  Event::MockTimer* failover_timer = new StrictMock<MockTimer>(&dispatcher_);
  // 1.5 * 2ms = 3ms
  EXPECT_CALL(*failover_timer, enableTimer(std::chrono::milliseconds(3), nullptr));
  EXPECT_CALL(*failover_timer, enabled()).WillRepeatedly(Return(false));

  auto cancel = grid_->newStream(decoder_, callbacks_,
                                 {/*can_send_early_data_=*/false,
                                  /*can_use_http3_=*/true});
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_TRUE(failover_timer->enabled_);

  // Clean up.
  cancel->cancel(Envoy::ConnectionPool::CancelPolicy::CloseExcess);
}

// Test multiple connections happening in parallel and the first connecting.
TEST_F(ConnectivityGridTest, TimeoutThenSuccessParallelFirstConnects) {
  initialize();
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);
  grid_->alternate_immediate_ = false;

  // This timer will be returned and armed as the grid creates the wrapper's failover timer.
  Event::MockTimer* failover_timer = new NiceMock<MockTimer>(&dispatcher_);

  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data_=*/false,
                    /*can_use_http3_=*/true});
  EXPECT_NE(grid_->http3Pool(), nullptr);

  EXPECT_TRUE(failover_timer->enabled_);

  // Kick off the second and third connections.
  failover_timer->invokeCallback();
  EXPECT_NE(grid_->http2Pool(), nullptr);
  if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.http3_happy_eyeballs")) {
    EXPECT_NE(grid_->alternate(), nullptr);
  }

  // onPoolFailure should not be passed up the first time. Instead the grid
  // should wait on the other pools
  if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.http3_happy_eyeballs")) {
    EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
    grid_->callbacks(2)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                       "reason", host_);
  }

  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);

  // onPoolReady should be passed from the pool back to the original caller.
  EXPECT_NE(grid_->callbacks(0), nullptr);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(0)->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_FALSE(grid_->isHttp3Broken());
}

// Test two connections happening in parallel and the second connecting before
// the first eventually fails.
TEST_F(ConnectivityGridTest, TimeoutThenSuccessParallelSecondConnectsFirstFail) {
  initialize();
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  // This timer will be returned and armed as the grid creates the wrapper's failover timer.
  Event::MockTimer* failover_timer = new NiceMock<MockTimer>(&dispatcher_);

  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data_=*/false,
                    /*can_use_http3_=*/true});
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_TRUE(failover_timer->enabled_);

  // Kick off the second connection.
  failover_timer->invokeCallback();
  EXPECT_NE(grid_->http2Pool(), nullptr);

  // onPoolReady should be passed from the pool back to the original caller.
  EXPECT_NE(grid_->callbacks(1), nullptr);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_FALSE(grid_->isHttp3Broken());

  // onPoolFailure should not be passed up the first time. Instead the grid
  // should wait on the other pool
  EXPECT_NE(grid_->callbacks(0), nullptr);
  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);
  EXPECT_TRUE(grid_->isHttp3Broken());
}

// Tests 1 H3 pool and 1 TCP pool connecting and both fail with TCP fails first.
TEST_F(ConnectivityGridTest, TcpFailsFollowedByH3Failure) {
  initialize();
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  // This timer will be returned and armed as the grid creates the wrapper's failover timer.
  Event::MockTimer* failover_timer = new NiceMock<MockTimer>(&dispatcher_);

  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data_=*/false,
                    /*can_use_http3_=*/true});
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_TRUE(failover_timer->enabled_);

  // Kick off the second connection.
  failover_timer->invokeCallback();
  EXPECT_NE(grid_->http2Pool(), nullptr);

  // TCP pool failed first. Failure shouldn't be propagated to the original caller, but wait for
  // HTTP/3 pool to finish.
  EXPECT_NE(grid_->callbacks(1), nullptr);
  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "network unreachable", host_);
  EXPECT_FALSE(grid_->isHttp3Broken());

  // HTTP/3 pool fails.
  EXPECT_NE(grid_->callbacks(0), nullptr);
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "handshake time out", host_);
  // HTTP/3 shouldn't be marked broken as TCP also failed.
  EXPECT_FALSE(grid_->isHttp3Broken());
  EXPECT_TRUE(alternate_protocols_->findAlternatives(origin_).has_value());
  EXPECT_EQ(callbacks_.transport_failure_reason_,
            "handshake time out (with earlier attempt failure reason 1, TCP: network unreachable)");
}

// Tests one HTTP/2 pool and one HTTP/3 pool connecting and both fail with HTTP/3 failing first.
TEST_F(ConnectivityGridTest, H3FailsFirstFollowedByTcpFailure) {
  initialize();
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  // This timer will be returned and armed as the grid creates the wrapper's
  // failover timer.
  Event::MockTimer* failover_timer = new NiceMock<MockTimer>(&dispatcher_);

  grid_->newStream(decoder_, callbacks_, {/*can_send_early_data_=*/false, /*can_use_http3_=*/true});
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_TRUE(failover_timer->enabled_);

  // Kick off the second connection.
  failover_timer->invokeCallback();
  EXPECT_NE(grid_->http2Pool(), nullptr);

  // HTTP/3 pool fails first. Failure shouldn't be propagated to the original caller, but instead
  // wait for the HTTP/2 pool to finish.
  EXPECT_NE(grid_->callbacks(0), nullptr);
  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "network unreachable", host_);
  EXPECT_FALSE(grid_->isHttp3Broken());

  // HTTP/2 pool fails.
  EXPECT_NE(grid_->callbacks(1), nullptr);
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "handshake time out", host_);

  // HTTP/3 shouldn't be marked broken as TCP also failed.
  EXPECT_FALSE(grid_->isHttp3Broken());
  EXPECT_TRUE(alternate_protocols_->findAlternatives(origin_).has_value());
  EXPECT_EQ(
      callbacks_.transport_failure_reason_,
      "handshake time out (with earlier attempt failure reason 1, QUIC: network unreachable)");
}

// Test both connections happening in parallel and the second connecting before
// the first eventually fails.
TEST_F(ConnectivityGridTest, Http3BrokenWithExpiredHttpServerPropertiesCacheEntry) {
  initialize();
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  // This timer will be returned and armed as the grid creates the wrapper's failover timer.
  Event::MockTimer* failover_timer = new NiceMock<MockTimer>(&dispatcher_);

  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data_=*/false,
                    /*can_use_http3_=*/true});
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_TRUE(failover_timer->enabled_);

  // Kick off the second connection.
  failover_timer->invokeCallback();
  EXPECT_NE(grid_->http2Pool(), nullptr);

  // onPoolReady should be passed from the pool back to the original caller.
  EXPECT_NE(grid_->callbacks(1), nullptr);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_FALSE(grid_->isHttp3Broken());

  // Advance time so that the cache entry expires and alternatives removed by a following fetching.
  simTime().setMonotonicTime(simTime().monotonicTime() + Seconds(10));
  EXPECT_FALSE(alternate_protocols_->findAlternatives(origin_).has_value());

  // onPoolFailure should not be passed up the first time. Instead the grid
  // should wait on the other pool
  EXPECT_NE(grid_->callbacks(0), nullptr);
  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);
  // The Broken state should be cached.
  EXPECT_TRUE(grid_->isHttp3Broken());
  EXPECT_FALSE(alternate_protocols_->findAlternatives(origin_).has_value());

  // Updating the alternatives of the same origin shouldn't change its HTTP/3 status.
  std::vector<HttpServerPropertiesCacheImpl::AlternateProtocol> protocols = {
      {"h3-29", "", origin_.port_, simTime().monotonicTime() + Seconds(5)}};
  alternate_protocols_->setAlternatives(origin_, protocols);
  EXPECT_TRUE(grid_->isHttp3Broken());
}

// Test that newStream() with HTTP/3 disabled.
TEST_F(ConnectivityGridTest, NewStreamWithHttp3Disabled) {
  addHttp3AlternateProtocol();
  initialize();
  grid_->immediate_success_ = true;

  EXPECT_CALL(callbacks_.pool_ready_, ready());
  EXPECT_EQ(grid_->newStream(decoder_, callbacks_,
                             {/*can_send_early_data_=*/false,
                              /*can_use_http3_=*/false}),
            nullptr);
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);
  EXPECT_TRUE(grid_->isHttp3Broken());
}

// Test that newStream() with alternate protocols disabled and TCP connection also fails.
TEST_F(ConnectivityGridTest, NewStreamWithAltSvcDisabledFail) {
  addHttp3AlternateProtocol();
  initialize();
  grid_->immediate_failure_ = true;

  EXPECT_CALL(callbacks_.pool_failure_, ready());
  EXPECT_EQ(grid_->newStream(decoder_, callbacks_,
                             {/*can_send_early_data_=*/false,
                              /*can_use_http3_=*/false}),
            nullptr);
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);
  EXPECT_FALSE(grid_->isHttp3Broken());
}

// Test that when starting with HTTP/2 (e.g. H3 disabled) and TCP connection fails,
// we do not schedule a redundant second TCP attempt.
TEST_F(ConnectivityGridTest, NewStreamWithHttp3DisabledTcpFailsNoDoubleAttempt) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connectivity_grid_prevent_double_h2_scheduled", "true"}});

  addHttp3AlternateProtocol();
  initialize();

  // 1. Start the stream. It will attempt H2.
  auto cancel = grid_->newStream(decoder_, callbacks_,
                                 {/*can_send_early_data_=*/false,
                                  /*can_use_http3_=*/false});
  EXPECT_NE(cancel, nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);

  // 2. Expect no further newStream calls on the H2 pool.
  EXPECT_CALL(*grid_->http2Pool(), newStream(_, _, _)).Times(0);

  // 3. Trigger the failure of the first H2 attempt asynchronously.
  // We expect the failure to be propagated to the original caller.
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);
}

// Test that after the first pool fails, subsequent connections will
// successfully fail over to the second pool (the iterators work as intended)
TEST_F(ConnectivityGridTest, FailureThenSuccessForMultipleConnectionsSerial) {
  initialize();
  addHttp3AlternateProtocol();
  NiceMock<ConnPoolCallbacks> callbacks2;
  NiceMock<MockResponseDecoder> decoder2;
  // Kick off two new streams.
  auto* cancel1 = grid_->newStream(decoder_, callbacks_,
                                   {/*can_send_early_data_=*/false,
                                    /*can_use_http3_=*/true});
  auto* cancel2 = grid_->newStream(decoder2, callbacks2,
                                   {/*can_send_early_data_=*/false,
                                    /*can_use_http3_=*/true});

  // Fail the first connection and verify the second pool is created.
  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  grid_->callbacks()->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                    "reason", host_);
  ASSERT_NE(grid_->http2Pool(), nullptr);

  // Fail the second connection, and verify the second pool gets another newStream call.
  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  EXPECT_CALL(*grid_->http2Pool(), newStream(_, _, _));
  grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);

  // Clean up.
  cancel1->cancel(Envoy::ConnectionPool::CancelPolicy::CloseExcess);
  cancel2->cancel(Envoy::ConnectionPool::CancelPolicy::CloseExcess);
}

// Test triple failure under the stack of newStream.
TEST_F(ConnectivityGridTest, ImmediateDoubleFailure) {
  initialize();
  addHttp3AlternateProtocol();
  grid_->immediate_failure_ = true;
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  EXPECT_EQ(grid_->newStream(decoder_, callbacks_,
                             {/*can_send_early_data_=*/false,
                              /*can_use_http3_=*/true}),
            nullptr);
  EXPECT_FALSE(grid_->isHttp3Broken());
}

// Test both connections happening in parallel and both failing.
TEST_F(ConnectivityGridTest, TimeoutDoubleFailureParallel) {
  initialize();
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  // This timer will be returned and armed as the grid creates the wrapper's failover timer.
  Event::MockTimer* failover_timer = new NiceMock<MockTimer>(&dispatcher_);

  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data_=*/false,
                    /*can_use_http3_=*/true});
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_TRUE(failover_timer->enabled_);

  // Kick off the second connection.
  failover_timer->invokeCallback();
  EXPECT_NE(grid_->http2Pool(), nullptr);

  // onPoolFailure should not be passed up the first time. Instead the grid
  // should wait on the second pool.
  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  grid_->callbacks()->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                    "reason", host_);

  // Failure should be passed from the pool back to the original caller.
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  grid_->callbacks(1)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);
  EXPECT_FALSE(grid_->isHttp3Broken());
}

// Test cancellation
TEST_F(ConnectivityGridTest, TestCancel) {
  initialize();
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  auto cancel = grid_->newStream(decoder_, callbacks_,
                                 {/*can_send_early_data_=*/false,
                                  /*can_use_http3_=*/true});
  EXPECT_NE(grid_->http3Pool(), nullptr);

  // cancel should be passed through the WrapperCallbacks to the connection pool.
  EXPECT_CALL(*grid_->cancel_, cancel(_));
  cancel->cancel(Envoy::ConnectionPool::CancelPolicy::CloseExcess);
}

// Test tearing down the grid with active connections.
TEST_F(ConnectivityGridTest, TestTeardown) {
  initialize();
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  grid_->newStream(decoder_, callbacks_,
                   {/*can_send_early_data_=*/false,
                    /*can_use_http3_=*/true});
  EXPECT_NE(grid_->http3Pool(), nullptr);

  // When the grid is reset, pool failure should be called.
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  grid_.reset();
}

// Make sure drains get sent to all active pools.
TEST_F(ConnectivityGridTest, Drain) {
  initialize();
  addHttp3AlternateProtocol();
  grid_->drainConnections(Envoy::ConnectionPool::DrainBehavior::DrainExistingConnections);

  // Synthetically create a pool.
  grid_->getOrCreateHttp3Pool();
  {
    EXPECT_CALL(*grid_->http3Pool(),
                drainConnections(Envoy::ConnectionPool::DrainBehavior::DrainExistingConnections));
    grid_->drainConnections(Envoy::ConnectionPool::DrainBehavior::DrainExistingConnections);
  }

  grid_->getOrCreateHttp2Pool();
  {
    EXPECT_CALL(*grid_->http3Pool(),
                drainConnections(Envoy::ConnectionPool::DrainBehavior::DrainExistingConnections));
    EXPECT_CALL(*grid_->http2Pool(),
                drainConnections(Envoy::ConnectionPool::DrainBehavior::DrainExistingConnections));
    grid_->drainConnections(Envoy::ConnectionPool::DrainBehavior::DrainExistingConnections);
  }
}

// Make sure drain callbacks work as expected.
TEST_F(ConnectivityGridTest, DrainCallbacks) {
  initialize();
  addHttp3AlternateProtocol();
  // Synthetically create both pools.
  grid_->getOrCreateHttp3Pool();
  grid_->getOrCreateHttp2Pool();

  bool drain_received = false;

  grid_->addIdleCallback([&]() { drain_received = true; });

  // The first time a drain is started, both pools should start draining.
  {
    EXPECT_CALL(*grid_->http3Pool(),
                drainConnections(Envoy::ConnectionPool::DrainBehavior::DrainExistingConnections));
    EXPECT_CALL(*grid_->http2Pool(),
                drainConnections(Envoy::ConnectionPool::DrainBehavior::DrainExistingConnections));
    grid_->drainConnections(Envoy::ConnectionPool::DrainBehavior::DrainExistingConnections);
  }

  grid_->createHttp3AlternatePool();
  // The second time a drain is started, both pools should still be notified.
  {
    EXPECT_CALL(*grid_->http3Pool(),
                drainConnections(Envoy::ConnectionPool::DrainBehavior::DrainAndDelete));
    EXPECT_CALL(*grid_->http2Pool(),
                drainConnections(Envoy::ConnectionPool::DrainBehavior::DrainAndDelete));
    EXPECT_CALL(*grid_->alternate(),
                drainConnections(Envoy::ConnectionPool::DrainBehavior::DrainAndDelete));
    grid_->drainConnections(Envoy::ConnectionPool::DrainBehavior::DrainAndDelete);
  }
  {
    // Notify the grid the second pool has been drained. This should not be
    // passed up to the original callers.
    EXPECT_FALSE(drain_received);
    EXPECT_CALL(*grid_->http2Pool(), isIdle()).WillRepeatedly(Return(true));
    grid_->http2Pool()->idle_cb_();
    EXPECT_FALSE(drain_received);
  }

  {
    // Notify the grid that the remaining pools have been drained. Now that all pools are
    // drained, the original callers should be informed.
    EXPECT_FALSE(drain_received);
    EXPECT_CALL(*grid_->http3Pool(), isIdle()).WillRepeatedly(Return(true));
    EXPECT_CALL(*grid_->alternate(), isIdle()).WillRepeatedly(Return(true));
    grid_->http3Pool()->idle_cb_();
    EXPECT_TRUE(drain_received);
  }
}

// Make sure idle callbacks work as expected.
TEST_F(ConnectivityGridTest, IdleCallbacks) {
  initialize();
  addHttp3AlternateProtocol();
  // Synthetically create both pools.
  grid_->getOrCreateHttp3Pool();
  grid_->getOrCreateHttp2Pool();

  bool idle_received = false;

  grid_->addIdleCallback([&]() { idle_received = true; });
  EXPECT_FALSE(idle_received);

  // Notify the grid the second pool is idle. This should not be
  // passed up to the original callers.
  EXPECT_CALL(*grid_->http2Pool(), isIdle()).WillOnce(Return(true));
  EXPECT_CALL(*grid_->http3Pool(), isIdle()).WillOnce(Return(false));
  grid_->http2Pool()->idle_cb_();
  EXPECT_FALSE(idle_received);

  // Notify the grid that the first pool is idle, the but second no longer is.
  EXPECT_CALL(*grid_->http3Pool(), isIdle()).WillOnce(Return(true));
  EXPECT_CALL(*grid_->http2Pool(), isIdle()).WillOnce(Return(false));
  grid_->http3Pool()->idle_cb_();
  EXPECT_FALSE(idle_received);

  // Notify the grid that both are now idle. This should be passed up
  // to the original caller.
  EXPECT_CALL(*grid_->http3Pool(), isIdle()).WillOnce(Return(true));
  EXPECT_CALL(*grid_->http2Pool(), isIdle()).WillOnce(Return(true));
  grid_->http3Pool()->idle_cb_();
  EXPECT_TRUE(idle_received);
}

// Ensure drain callbacks aren't called during grid teardown.
TEST_F(ConnectivityGridTest, NoDrainOnTeardown) {
  initialize();
  addHttp3AlternateProtocol();
  grid_->getOrCreateHttp3Pool();

  bool drain_received = false;

  {
    grid_->addIdleCallback([&drain_received]() -> void { drain_received = true; });
    grid_->drainConnections(Envoy::ConnectionPool::DrainBehavior::DrainAndDelete);
  }

  grid_->setDestroying(); // Fake being in the destructor.
  grid_->http3Pool()->idle_cb_();
  EXPECT_FALSE(drain_received);
}

// Test that when HTTP/3 is broken then the HTTP/3 pool is skipped.
TEST_F(ConnectivityGridTest, SuccessAfterBroken) {
  initialize();
  addHttp3AlternateProtocol();
  alternate_protocols_
      ->getOrCreateHttp3StatusTracker(HttpServerPropertiesCache::Origin("https", "hostname", 9000))
      .markHttp3Broken();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  EXPECT_LOG_CONTAINS("trace", "HTTP/3 is broken to host 'hostname', skipping.",
                      EXPECT_NE(grid_->newStream(decoder_, callbacks_,
                                                 {/*can_send_early_data_=*/false,
                                                  /*can_use_http3_=*/true}),
                                nullptr));
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);

  // onPoolReady should be passed from the pool back to the original caller.
  ASSERT_NE(grid_->callbacks(), nullptr);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks()->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_TRUE(grid_->isHttp3Broken());
}

// Test the HTTP/3 pool successfully connecting when HTTP/3 is available.
TEST_F(ConnectivityGridTest, SuccessWithAltSvc) {
  initialize();
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  EXPECT_NE(grid_->newStream(decoder_, callbacks_,
                             {/*can_send_early_data_=*/false,
                              /*can_use_http3_=*/true}),
            nullptr);
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_EQ(grid_->http2Pool(), nullptr);

  // onPoolReady should be passed from the pool back to the original caller.
  ASSERT_NE(grid_->callbacks(), nullptr);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks()->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_FALSE(grid_->isHttp3Broken());
}

// Test that when HTTP/3 is not available then the HTTP/3 pool is skipped.
TEST_F(ConnectivityGridTest, SuccessWithoutHttp3) {
  initialize();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  EXPECT_LOG_CONTAINS("trace",
                      "No alternate protocols available for host 'hostname', skipping HTTP/3.",
                      EXPECT_NE(grid_->newStream(decoder_, callbacks_,
                                                 {/*can_send_early_data_=*/false,
                                                  /*can_use_http3_=*/true}),
                                nullptr));
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);

  // onPoolReady should be passed from the pool back to the original caller.
  ASSERT_NE(grid_->callbacks(), nullptr);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks()->onPoolReady(encoder_, host_, info_, std::nullopt);
}

// Test that when HTTP/3 is not available then the HTTP/3 pool is skipped.
TEST_F(ConnectivityGridTest, SuccessWithExpiredHttp3) {
  initialize();
  std::vector<HttpServerPropertiesCacheImpl::AlternateProtocol> protocols = {
      {"h3-29", "", origin_.port_, simTime().monotonicTime() + Seconds(5)}};
  alternate_protocols_->setAlternatives(origin_, protocols);
  simTime().setMonotonicTime(simTime().monotonicTime() + Seconds(10));

  EXPECT_EQ(grid_->http3Pool(), nullptr);

  EXPECT_LOG_CONTAINS("trace",
                      "No alternate protocols available for host 'hostname', skipping HTTP/3.",
                      EXPECT_NE(grid_->newStream(decoder_, callbacks_,
                                                 {/*can_send_early_data_=*/false,
                                                  /*can_use_http3_=*/true}),
                                nullptr));
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);

  // onPoolReady should be passed from the pool back to the original caller.
  ASSERT_NE(grid_->callbacks(), nullptr);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks()->onPoolReady(encoder_, host_, info_, std::nullopt);
}

// Test that when the alternate protocol specifies a different host, then the HTTP/3 pool is
// skipped.
TEST_F(ConnectivityGridTest, SuccessWithoutHttp3NoMatchingHostname) {
  initialize();
  std::vector<HttpServerPropertiesCacheImpl::AlternateProtocol> protocols = {
      {"h3-29", "otherhostname", origin_.port_, simTime().monotonicTime() + Seconds(5)}};
  alternate_protocols_->setAlternatives(origin_, protocols);

  EXPECT_EQ(grid_->http3Pool(), nullptr);

  EXPECT_LOG_CONTAINS("trace", "HTTP/3 is not available to host 'hostname', skipping.",
                      EXPECT_NE(grid_->newStream(decoder_, callbacks_,
                                                 {/*can_send_early_data_=*/false,
                                                  /*can_use_http3_=*/true}),
                                nullptr));
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);

  // onPoolReady should be passed from the pool back to the original caller.
  ASSERT_NE(grid_->callbacks(), nullptr);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks()->onPoolReady(encoder_, host_, info_, std::nullopt);
}

// Test that when the alternate protocol specifies a different port, then the HTTP/3 pool is
// skipped.
TEST_F(ConnectivityGridTest, SuccessWithoutHttp3NoMatchingPort) {
  initialize();
  std::vector<HttpServerPropertiesCacheImpl::AlternateProtocol> protocols = {
      {"h3-29", "", origin_.port_ + 1, simTime().monotonicTime() + Seconds(5)}};
  alternate_protocols_->setAlternatives(origin_, protocols);

  EXPECT_EQ(grid_->http3Pool(), nullptr);

  EXPECT_LOG_CONTAINS("trace", "HTTP/3 is not available to host 'hostname', skipping.",
                      EXPECT_NE(grid_->newStream(decoder_, callbacks_,
                                                 {/*can_send_early_data_=*/false,
                                                  /*can_use_http3_=*/true}),
                                nullptr));
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);

  // onPoolReady should be passed from the pool back to the original caller.
  ASSERT_NE(grid_->callbacks(), nullptr);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks()->onPoolReady(encoder_, host_, info_, std::nullopt);
}

// Test that when the alternate protocol specifies an invalid ALPN, then the HTTP/3 pool is skipped.
TEST_F(ConnectivityGridTest, SuccessWithoutHttp3NoMatchingAlpn) {
  initialize();
  std::vector<HttpServerPropertiesCacheImpl::AlternateProtocol> protocols = {
      {"http/2", "", origin_.port_, simTime().monotonicTime() + Seconds(5)}};
  alternate_protocols_->setAlternatives(origin_, protocols);

  EXPECT_EQ(grid_->http3Pool(), nullptr);

  EXPECT_LOG_CONTAINS("trace", "HTTP/3 is not available to host 'hostname', skipping.",
                      EXPECT_NE(grid_->newStream(decoder_, callbacks_,
                                                 {/*can_send_early_data_=*/false,
                                                  /*can_use_http3_=*/true}),
                                nullptr));
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);

  // onPoolReady should be passed from the pool back to the original caller.
  ASSERT_NE(grid_->callbacks(), nullptr);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks()->onPoolReady(encoder_, host_, info_, std::nullopt);
}

// Test the TCP pool will be immediately attempted if HTTP/3 has failed before.
TEST_F(ConnectivityGridTest, Http3FailedRecentlyThenSucceeds) {
  initialize();
  addHttp3AlternateProtocol();
  grid_->onZeroRttHandshakeFailed();
  EXPECT_TRUE(ConnectivityGridForTest::hasHttp3FailedRecently(*grid_));
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  // This timer will be returned and armed as the grid creates the wrapper's failover timer.
  Event::MockTimer* failover_timer = new StrictMock<MockTimer>(&dispatcher_);
  EXPECT_CALL(*failover_timer, enabled()).WillOnce(Return(false)).WillOnce(Return(true));
  EXPECT_CALL(*failover_timer, enableTimer(_, _));
  EXPECT_NE(grid_->newStream(decoder_, callbacks_,
                             {/*can_send_early_data_=*/true,
                              /*can_use_http3_=*/true}),
            nullptr);
  EXPECT_NE(grid_->http3Pool(), nullptr);
  // The 2nd pool should be TCP pool and it should have been created together with h3 pool.
  EXPECT_NE(grid_->http2Pool(), nullptr);
  EXPECT_EQ(2u, grid_->callbacks_.size());

  // If failover timer expires, as no more pool to try on.
  failover_timer->invokeCallback();
  EXPECT_EQ(2u, grid_->callbacks_.size());

  // onPoolReady should be passed from the pool back to the original caller.
  ASSERT_NE(grid_->callbacks(0), nullptr);
  ASSERT_NE(grid_->callbacks(1), nullptr);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  EXPECT_CALL(*grid_->cancel_, cancel(_));
  grid_->callbacks(0)->onPoolReady(encoder_, host_, info_, std::nullopt);
  // Getting onPoolReady() from HTTP/3 pool doesn't change H3 status.
  EXPECT_TRUE(ConnectivityGridForTest::hasHttp3FailedRecently(*grid_));
}

// Test the TCP pool will be immediately attempted if HTTP/3 has failed before.
TEST_F(ConnectivityGridTest, Http3FailedRecentlyThenFailsAgain) {
  initialize();
  addHttp3AlternateProtocol();
  grid_->onZeroRttHandshakeFailed();
  EXPECT_TRUE(ConnectivityGridForTest::hasHttp3FailedRecently(*grid_));
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  EXPECT_NE(grid_->newStream(decoder_, callbacks_,
                             {/*can_send_early_data_=*/true,
                              /*can_use_http3_=*/true}),
            nullptr);
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);

  // onPoolReady should be passed from the pool back to the original caller.
  ASSERT_NE(grid_->callbacks(0), nullptr);
  ASSERT_NE(grid_->callbacks(1), nullptr);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt);
  // Getting onPoolReady() from TCP pool alone doesn't change H3 status.
  EXPECT_TRUE(ConnectivityGridForTest::hasHttp3FailedRecently(*grid_));
  // Getting onPoolFailure() from Http3 pool later should mark H3 broken.

  if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.http3_happy_eyeballs")) {
    grid_->createHttp3AlternatePool();
    EXPECT_CALL(*grid_->alternate(), newStream)
        .WillOnce(
            [&](Http::ResponseDecoder&, ConnectionPool::Callbacks& callbacks,
                const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
              grid_->callbacks_.push_back(&callbacks);
              return grid_->cancel_;
            });
  }
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);
  if (!Runtime::runtimeFeatureEnabled("envoy.reloadable_features.http3_happy_eyeballs")) {
    EXPECT_TRUE(grid_->isHttp3Broken());
  } else {
    // Because the alternate pool is outstanding H3 is not broken.
    EXPECT_FALSE(grid_->isHttp3Broken());

    // When H3 alternate connects, there should not be a second up call.
    EXPECT_CALL(callbacks_.pool_ready_, ready()).Times(0);
    grid_->callbacks(2)->onPoolReady(encoder_, host_, info_, std::nullopt);
    EXPECT_FALSE(grid_->isHttp3Broken());
  }
}

// Same as above only the alternate pool connects after TCP.
TEST_F(ConnectivityGridTest, Http3FailedRecentlyThenTCPThenAlternate) {
  initialize();
  addHttp3AlternateProtocol();
  grid_->onZeroRttHandshakeFailed();
  EXPECT_TRUE(ConnectivityGridForTest::hasHttp3FailedRecently(*grid_));
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  EXPECT_NE(grid_->newStream(decoder_, callbacks_,
                             {/*can_send_early_data_=*/true,
                              /*can_use_http3_=*/true}),
            nullptr);
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);

  // onPoolReady should be passed from the pool back to the original caller.
  ASSERT_NE(grid_->callbacks(0), nullptr);
  ASSERT_NE(grid_->callbacks(1), nullptr);
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt);
  // Getting onPoolReady() from TCP pool alone doesn't change H3 status.
  EXPECT_TRUE(ConnectivityGridForTest::hasHttp3FailedRecently(*grid_));
  // Getting onPoolFailure() from Http3 pool later should mark H3 broken.

  if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.http3_happy_eyeballs")) {
    grid_->createHttp3AlternatePool();
    EXPECT_CALL(*grid_->alternate(), newStream)
        .WillOnce(
            [&](Http::ResponseDecoder&, ConnectionPool::Callbacks& callbacks,
                const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
              callbacks.onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                      "reason", host_);
              return nullptr;
            });
  }
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);
  EXPECT_TRUE(grid_->isHttp3Broken());
}

// Verify that once TCP wins while primary HTTP/3 is still pending (via quic_no_tcp_delay), firing
// the failover timer after the caller's ResponseDecoder is destroyed does not start an alternate
// HTTP/3 attempt or leak WrapperCallbacks.
TEST_F(ConnectivityGridTest, TcpReadyThenTimerNoHappyEyeballs) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"},
                              {"envoy.reloadable_features.quic_no_tcp_delay", "true"}});

  initialize();
  addHttp3AlternateProtocol();
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  Event::MockTimer* failover_timer = new NiceMock<MockTimer>(&dispatcher_);
  auto decoder = std::make_unique<NiceMock<MockResponseDecoder>>();

  EXPECT_NE(grid_->newStream(*decoder, callbacks_,
                             {/*can_send_early_data_=*/false,
                              /*can_use_http3_=*/true}),
            nullptr);
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);
  EXPECT_EQ(grid_->alternate(), nullptr);
  ASSERT_EQ(grid_->callbackSize(), 2u);
  EXPECT_EQ(grid_->wrappedCallbackSize(), 1u);

  // TCP wins; WrapperCallbacks stays alive waiting for the pending primary HTTP/3 attempt.
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_EQ(grid_->wrappedCallbackSize(), 1u);

  // Simulate request completion destroying the ResponseDecoder (expiring its handle).
  decoder.reset();

  // Firing the failover timer must not attempt the alternate HTTP/3 pool against a dead decoder.
  failover_timer->invokeCallback();
  EXPECT_EQ(grid_->alternate(), nullptr);
  EXPECT_EQ(grid_->callbackSize(), 2u);
  EXPECT_EQ(grid_->wrappedCallbackSize(), 1u);

  // When the primary HTTP/3 attempt subsequently fails, WrapperCallbacks is cleaned up and HTTP/3
  // is marked broken.
  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);
  EXPECT_EQ(grid_->alternate(), nullptr);
  EXPECT_EQ(grid_->wrappedCallbackSize(), 0u);
  EXPECT_TRUE(grid_->isHttp3Broken());
}

// Verify that once TCP wins after a recent HTTP/3 failure, the primary HTTP/3 attempt failing after
// the caller's ResponseDecoder is destroyed does not start an alternate HTTP/3 attempt or leak
// WrapperCallbacks.
TEST_F(ConnectivityGridTest, TcpReadyThenH3FailsNoHappyEyeballs) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  initialize();
  addHttp3AlternateProtocol();
  grid_->onZeroRttHandshakeFailed();
  EXPECT_TRUE(ConnectivityGridForTest::hasHttp3FailedRecently(*grid_));
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  auto decoder = std::make_unique<NiceMock<MockResponseDecoder>>();
  EXPECT_NE(grid_->newStream(*decoder, callbacks_,
                             {/*can_send_early_data_=*/true,
                              /*can_use_http3_=*/true}),
            nullptr);
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);
  ASSERT_EQ(grid_->callbackSize(), 2u);
  EXPECT_EQ(grid_->wrappedCallbackSize(), 1u);

  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_TRUE(ConnectivityGridForTest::hasHttp3FailedRecently(*grid_));
  EXPECT_EQ(grid_->wrappedCallbackSize(), 1u);

  // Simulate request completion destroying the ResponseDecoder before primary HTTP/3 fails.
  decoder.reset();

  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);
  EXPECT_EQ(grid_->alternate(), nullptr);
  EXPECT_EQ(grid_->callbackSize(), 2u);
  EXPECT_EQ(grid_->wrappedCallbackSize(), 0u);
  EXPECT_TRUE(grid_->isHttp3Broken());
}

// Verify that if the TCP failover attempt succeeds synchronously inside onNextAttemptTimer() and
// destroys the ResponseDecoder inline, no alternate HTTP/3 attempt is started afterwards and
// WrapperCallbacks cleans up when primary HTTP/3 finishes.
TEST_F(ConnectivityGridTest, TimerInlineTcpReadyNoHappyEyeballs) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  initialize();
  addHttp3AlternateProtocol();
  grid_->second_pool_immediate_success_ = true;

  Event::MockTimer* failover_timer = new NiceMock<MockTimer>(&dispatcher_);
  auto decoder = std::make_unique<NiceMock<MockResponseDecoder>>();

  EXPECT_NE(grid_->newStream(*decoder, callbacks_,
                             {/*can_send_early_data_=*/false,
                              /*can_use_http3_=*/true}),
            nullptr);
  EXPECT_NE(grid_->http3Pool(), nullptr);
  EXPECT_EQ(grid_->http2Pool(), nullptr);
  EXPECT_EQ(grid_->alternate(), nullptr);
  ASSERT_EQ(grid_->callbackSize(), 1u);
  EXPECT_EQ(grid_->wrappedCallbackSize(), 1u);

  EXPECT_CALL(callbacks_.pool_ready_, ready()).WillOnce([&]() { decoder.reset(); });
  failover_timer->invokeCallback();
  EXPECT_NE(grid_->http2Pool(), nullptr);
  EXPECT_EQ(grid_->alternate(), nullptr);
  EXPECT_EQ(grid_->wrappedCallbackSize(), 1u);

  // When primary HTTP/3 later connects, the caller is not notified again, the extra stream is
  // reset, and WrapperCallbacks is removed.
  EXPECT_CALL(callbacks_.pool_ready_, ready()).Times(0);
  EXPECT_CALL(encoder_.stream_, resetStream(StreamResetReason::LocalReset));
  grid_->callbacks(0)->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_EQ(grid_->wrappedCallbackSize(), 0u);
  EXPECT_FALSE(grid_->isHttp3Broken());
}

// Verify that when TCP wins while the caller's ResponseDecoder is still alive, firing the failover
// timer still starts the alternate HTTP/3 attempt to warm the pool and avoid marking HTTP/3 broken.
TEST_F(ConnectivityGridTest, TcpReadyWithLiveDecoderStillAttemptsHappyEyeballs) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"},
                              {"envoy.reloadable_features.quic_no_tcp_delay", "true"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();

  Event::MockTimer* failover_timer = new NiceMock<MockTimer>(&dispatcher_);
  auto decoder = std::make_unique<NiceMock<MockResponseDecoder>>();

  EXPECT_NE(grid_->newStream(*decoder, callbacks_,
                             {/*can_send_early_data_=*/false,
                              /*can_use_http3_=*/true}),
            nullptr);
  ASSERT_EQ(grid_->callbackSize(), 2u);
  EXPECT_EQ(grid_->wrappedCallbackSize(), 1u);

  // TCP wins, but the request (and its ResponseDecoder) is still in flight.
  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_EQ(grid_->wrappedCallbackSize(), 1u);

  // Firing the failover timer starts the alternate HTTP/3 attempt since the decoder is still alive.
  failover_timer->invokeCallback();
  EXPECT_NE(grid_->alternate(), nullptr);
  ASSERT_EQ(grid_->callbackSize(), 3u);
  EXPECT_EQ(grid_->wrappedCallbackSize(), 1u);

  // Primary HTTP/3 failing while the alternate HTTP/3 attempt is pending does not mark H3 broken.
  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);
  EXPECT_FALSE(grid_->isHttp3Broken());
  EXPECT_EQ(grid_->wrappedCallbackSize(), 1u);

  // Even if the decoder dies before the alternate HTTP/3 pool connects, the unused stream is
  // locally reset, HTTP/3 stays unbroken, and WrapperCallbacks is cleaned up.
  decoder.reset();
  EXPECT_CALL(callbacks_.pool_ready_, ready()).Times(0);
  EXPECT_CALL(encoder_.stream_, resetStream(StreamResetReason::LocalReset));
  grid_->callbacks(2)->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_EQ(grid_->wrappedCallbackSize(), 0u);
  EXPECT_FALSE(grid_->isHttp3Broken());
}

// Verify that when use_response_decoder_handle is disabled, shouldAttemptSecondHttp3Connection()
// falls back to hasNotifiedCaller() so a dead decoder is not accessed after TCP wins.
TEST_F(ConnectivityGridTest, TcpReadyWithoutDecoderHandleNoHappyEyeballs) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"},
                              {"envoy.reloadable_features.quic_no_tcp_delay", "true"},
                              {"envoy.reloadable_features.use_response_decoder_handle", "false"}});

  initialize();
  addHttp3AlternateProtocol();

  Event::MockTimer* failover_timer = new NiceMock<MockTimer>(&dispatcher_);
  auto decoder = std::make_unique<NiceMock<MockResponseDecoder>>();

  EXPECT_NE(grid_->newStream(*decoder, callbacks_,
                             {/*can_send_early_data_=*/false,
                              /*can_use_http3_=*/true}),
            nullptr);
  ASSERT_EQ(grid_->callbackSize(), 2u);
  EXPECT_EQ(grid_->wrappedCallbackSize(), 1u);

  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt);
  decoder.reset();

  failover_timer->invokeCallback();
  EXPECT_EQ(grid_->alternate(), nullptr);
  EXPECT_EQ(grid_->callbackSize(), 2u);
  EXPECT_EQ(grid_->wrappedCallbackSize(), 1u);

  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);
  EXPECT_EQ(grid_->alternate(), nullptr);
  EXPECT_EQ(grid_->wrappedCallbackSize(), 0u);
  EXPECT_TRUE(grid_->isHttp3Broken());
}

// Verify that when use_response_decoder_handle is disabled, happy eyeballs still runs before the
// caller has been notified.
TEST_F(ConnectivityGridTest, PrimaryH3FailsWithoutDecoderHandleAttemptsHappyEyeballs) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"},
                              {"envoy.reloadable_features.use_response_decoder_handle", "false"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();

  EXPECT_NE(grid_->newStream(decoder_, callbacks_,
                             {/*can_send_early_data_=*/false,
                              /*can_use_http3_=*/true}),
            nullptr);
  ASSERT_EQ(grid_->callbackSize(), 1u);

  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  grid_->callbacks(0)->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                     "reason", host_);
  EXPECT_NE(grid_->alternate(), nullptr);
  ASSERT_EQ(grid_->callbackSize(), 2u);

  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_EQ(grid_->wrappedCallbackSize(), 0u);
  EXPECT_FALSE(grid_->isHttp3Broken());
}

TEST_F(ConnectivityGridTest, Http3FailedH2SuceedsInline) {
  initialize();
  addHttp3AlternateProtocol();
  grid_->onZeroRttHandshakeFailed();
  EXPECT_TRUE(ConnectivityGridForTest::hasHttp3FailedRecently(*grid_));
  EXPECT_EQ(grid_->http3Pool(), nullptr);

  // Force H3 to have no immediate change, but H2 to immediately succeed.
  grid_->second_pool_immediate_success_ = true;
  // Because the second pool immediately succeeded, newStream should return nullptr.
  EXPECT_EQ(grid_->newStream(decoder_, callbacks_,
                             {/*can_send_early_data_=*/true,
                              /*can_use_http3_=*/true}),
            nullptr);
}

#ifdef ENVOY_ENABLE_QUIC

} // namespace
} // namespace Http
} // namespace Envoy

#include "source/common/quic/quic_client_transport_socket_factory.h"
namespace Envoy {
namespace Http {
namespace {

TEST_F(ConnectivityGridTest, RealGrid) {
  initialize();
  testing::InSequence s;
  dispatcher_.allow_null_callback_ = true;
  // Set the cluster up to have a quic transport socket.
  Envoy::Ssl::ClientContextConfigPtr config(new NiceMock<Ssl::MockClientContextConfig>());
  auto factory =
      *Quic::QuicClientTransportSocketFactory::create(std::move(config), factory_context_);
  factory->initialize();
  auto& matcher =
      static_cast<Upstream::MockTransportSocketMatcher&>(*cluster_->transport_socket_matcher_);
  EXPECT_CALL(matcher, resolve(_, _, _))
      .WillRepeatedly(
          Return(Upstream::TransportSocketMatcher::MatchData(*factory, matcher.stats_, "test")));

  ConnectivityGrid grid(
      dispatcher_, random_, Upstream::makeTestHost(cluster_, "tcp://127.0.0.1:9000"),
      Upstream::ResourcePriority::Default, socket_options_, transport_socket_options_, state_,
      simTime(), alternate_protocols_, options_, quic_stat_names_, *store_.rootScope(),
      quic_connection_persistent_info_, {}, overload_manager_);
  EXPECT_EQ("connection grid", grid.protocolDescription());
  EXPECT_FALSE(grid.hasActiveConnections());

  // Create the HTTP/3 pool.
  auto pool1 = ConnectivityGridForTest::forceGetOrCreateHttp3Pool(grid);
  ASSERT_TRUE(pool1 != nullptr);
  EXPECT_EQ("HTTP/3", pool1->protocolDescription());
  EXPECT_FALSE(grid.hasActiveConnections());

  // Create the mixed pool.
  auto pool2 = ConnectivityGridForTest::forceGetOrCreateHttp2Pool(grid);
  ASSERT_TRUE(pool2 != nullptr);
  EXPECT_EQ("HTTP/1 HTTP/2 ALPN", pool2->protocolDescription());
}

TEST_F(ConnectivityGridTest, ConnectionCloseDuringAsyncConnect) {
  initialize();
  EXPECT_CALL(*cluster_, connectTimeout()).WillRepeatedly(Return(std::chrono::seconds(10)));

  testing::InSequence s;
  dispatcher_.allow_null_callback_ = true;
  // Set the cluster up to have a quic transport socket.
  Envoy::Ssl::ClientContextConfigPtr config(new NiceMock<Ssl::MockClientContextConfig>());
  Ssl::ClientContextSharedPtr ssl_context(new NiceMock<Ssl::MockClientContext>());
  EXPECT_CALL(factory_context_.server_context_.ssl_context_manager_, createSslClientContext(_, _))
      .WillOnce(Return(ssl_context));
  auto factory =
      *Quic::QuicClientTransportSocketFactory::create(std::move(config), factory_context_);
  factory->initialize();
  auto& matcher =
      static_cast<Upstream::MockTransportSocketMatcher&>(*cluster_->transport_socket_matcher_);
  EXPECT_CALL(matcher, resolve(_, _, _))
      .WillRepeatedly(
          Return(Upstream::TransportSocketMatcher::MatchData(*factory, matcher.stats_, "test")));

  ConnectivityGrid grid(
      dispatcher_, random_, Upstream::makeTestHost(cluster_, "tcp://127.0.0.1:9000"),
      Upstream::ResourcePriority::Default, socket_options_, transport_socket_options_, state_,
      simTime(), alternate_protocols_, options_, quic_stat_names_, *store_.rootScope(),
      quic_connection_persistent_info_, {}, overload_manager_);

  // Create the HTTP/3 pool.
  auto pool = ConnectivityGridForTest::forceGetOrCreateHttp3Pool(grid);
  ASSERT_TRUE(pool != nullptr);
  EXPECT_EQ("HTTP/3", pool->protocolDescription());

  NiceMock<Api::MockOsSysCalls> os_sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_sys_calls);
  EXPECT_CALL(os_sys_calls, socket(_, _, _)).WillOnce(Return(Api::SysCallSocketResult{1, 0}));
#if defined(__APPLE__) || defined(WIN32)
  EXPECT_CALL(os_sys_calls, setsocketblocking(1, false))
      .WillOnce(Return(Api::SysCallIntResult{1, 0}));
#endif
  EXPECT_CALL(os_sys_calls, setsockopt_(_, _, _, _, _))
      .Times(testing::AnyNumber())
      .WillRepeatedly(Return(0));
  EXPECT_CALL(os_sys_calls, connect(_, _, _)).WillOnce(Return(Api::SysCallIntResult{1, 0}));
  EXPECT_CALL(os_sys_calls, getsockname(_, _, _))
      .WillOnce([](os_fd_t, sockaddr* addr, socklen_t* addrlen) -> Api::SysCallIntResult {
        sockaddr_in* addr_in = reinterpret_cast<sockaddr_in*>(addr);
        addr_in->sin_family = AF_INET;
        addr_in->sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &addr_in->sin_addr.s_addr);
        *addrlen = sizeof(sockaddr_in);
        return Api::SysCallIntResult{0, 0};
      });
  EXPECT_CALL(os_sys_calls, setsockopt_(_, _, _, _, _)).WillRepeatedly(Return(0));
  auto* async_connect_callback = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);

  ConnectionPool::Cancellable* cancel = pool->newStream(decoder_, callbacks_,
                                                        {/*can_send_early_data_=*/false,
                                                         /*can_use_http3_=*/true});
  EXPECT_NE(nullptr, cancel);

  // When there is only 1 slice, the IoHandle's writev method will call the `send` system call.
  EXPECT_CALL(os_sys_calls, send(_, _, _, _)).WillOnce(Return(Api::SysCallSizeResult{-1, 101}));
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  async_connect_callback->invokeCallback();
}

TEST_F(ConnectivityGridTest, DestroyGridWithActiveH2Attempts) {
  Envoy::LogLevelSetter save_levels(spdlog::level::trace);
  initialize();
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.conn_pool_grid_early_return_on_teardown", "true"}});
  EXPECT_CALL(*cluster_, connectTimeout()).WillRepeatedly(Return(std::chrono::seconds(10)));

  dispatcher_.allow_null_callback_ = true;

  NiceMock<Network::MockTransportSocketFactory> tcp_factory;
  EXPECT_CALL(tcp_factory, createTransportSocket(_, _))
      .WillRepeatedly([](Network::TransportSocketOptionsConstSharedPtr,
                         std::shared_ptr<const Upstream::HostDescription>) {
        return std::make_unique<NiceMock<Network::MockTransportSocket>>();
      });

  auto& matcher =
      static_cast<Upstream::MockTransportSocketMatcher&>(*cluster_->transport_socket_matcher_);
  EXPECT_CALL(matcher, resolve(_, _, _))
      .WillRepeatedly(
          Return(Upstream::TransportSocketMatcher::MatchData(tcp_factory, matcher.stats_, "test")));

  auto grid = std::make_unique<ConnectivityGrid>(
      dispatcher_, random_, Upstream::makeTestHost(cluster_, "tcp://127.0.0.1:9000"),
      Upstream::ResourcePriority::Default, socket_options_, transport_socket_options_, state_,
      simTime(), alternate_protocols_, options_, quic_stat_names_, *store_.rootScope(),
      quic_connection_persistent_info_, OptRef<Quic::EnvoyQuicNetworkObserverRegistry>(),
      overload_manager_);

  auto* connection = new NiceMock<Network::MockClientConnection>();
  EXPECT_CALL(dispatcher_, createClientConnection_(_, _, _, _)).WillOnce(Return(connection));

  // H2 connection is initiated synchronously during newStream() since H3 is skipped.
  ConnectionPool::Cancellable* cancel = grid->newStream(decoder_, callbacks_,
                                                        {/*can_send_early_data_=*/false,
                                                         /*can_use_http3_=*/true});
  EXPECT_NE(nullptr, cancel);

  // Destroy the grid while the H2 connection attempt is active.
  // This will:
  // 1. Invoke signalFailureAndDeleteSelf() on the wrapper callbacks, setting
  //    delete_started_ = true and immediately triggering callbacks_.pool_failure_.ready().
  // 2. Destruct the H2 pool, which cancels the pending H2 connection.
  // 3. The cancelled connection naturally triggers the connection attempt failure callback.
  // Without the fix, this failure attempt will call describePool() on the half-destroyed H2 pool
  // and crash. With the fix, it safely returns early because delete_started_ is true.
  EXPECT_CALL(callbacks_.pool_failure_, ready());
  grid.reset();
}

TEST_F(ConnectivityGridTest, ImmediateH3FailureWithPendingHappyEyeballsCancelAvoidsUaf) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  grid_->getOrCreateHttp3Pool();

  EXPECT_CALL(*grid_->http3Pool(), newStream)
      .WillOnce(
          [&](Http::ResponseDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                    "h3 immediate failure", host_);
            return nullptr;
          });

  auto caller_callbacks = std::make_unique<NiceMock<ConnPoolCallbacks>>();
  EXPECT_CALL(caller_callbacks->pool_failure_, ready()).Times(0);
  EXPECT_CALL(caller_callbacks->pool_ready_, ready()).Times(0);

  ConnectionPool::Cancellable* cancel = grid_->newStream(decoder_, *caller_callbacks,
                                                         {/*can_send_early_data_=*/false,
                                                          /*can_use_http3_=*/true});
  ASSERT_NE(cancel, nullptr);
  EXPECT_NE(grid_->alternate(), nullptr);
  EXPECT_EQ(grid_->http2Pool(), nullptr);

  // Downstream resets/cancels while the Happy Eyeballs alternate H3 attempt is still pending,
  // then destroys caller_callbacks.
  EXPECT_CALL(cancel_, cancel(Envoy::ConnectionPool::CancelPolicy::Default));
  cancel->cancel(Envoy::ConnectionPool::CancelPolicy::Default);
  caller_callbacks.reset();
  grid_.reset();
}

TEST_F(ConnectivityGridTest, ImmediateH3FailureWithPendingHappyEyeballsSucceedsLater) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  grid_->getOrCreateHttp3Pool();

  EXPECT_CALL(*grid_->http3Pool(), newStream)
      .WillOnce(
          [&](Http::ResponseDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                    "h3 immediate failure", host_);
            return nullptr;
          });

  ConnectionPool::Cancellable* cancel = grid_->newStream(decoder_, callbacks_,
                                                         {/*can_send_early_data_=*/false,
                                                          /*can_use_http3_=*/true});
  ASSERT_NE(cancel, nullptr);
  ASSERT_NE(grid_->alternate(), nullptr);
  ASSERT_EQ(grid_->callbackSize(), 1);

  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(0)->onPoolReady(encoder_, host_, info_, std::nullopt);
}

TEST_F(ConnectivityGridTest, ImmediateH3FailureWithPendingTcpFallbackCancelAvoidsUaf) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "false"}});

  initialize();
  addHttp3AlternateProtocol();
  grid_->getOrCreateHttp3Pool();

  EXPECT_CALL(*grid_->http3Pool(), newStream)
      .WillOnce(
          [&](Http::ResponseDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                    "h3 immediate failure", host_);
            return nullptr;
          });

  auto caller_callbacks = std::make_unique<NiceMock<ConnPoolCallbacks>>();
  EXPECT_CALL(caller_callbacks->pool_failure_, ready()).Times(0);
  EXPECT_CALL(caller_callbacks->pool_ready_, ready()).Times(0);

  ConnectionPool::Cancellable* cancel = grid_->newStream(decoder_, *caller_callbacks,
                                                         {/*can_send_early_data_=*/false,
                                                          /*can_use_http3_=*/true});
  ASSERT_NE(cancel, nullptr);
  EXPECT_NE(grid_->http2Pool(), nullptr);

  EXPECT_CALL(cancel_, cancel(Envoy::ConnectionPool::CancelPolicy::Default));
  cancel->cancel(Envoy::ConnectionPool::CancelPolicy::Default);
  caller_callbacks.reset();
  grid_.reset();
}

TEST_F(ConnectivityGridTest, ParallelH3AlternateImmediateFailureKeepsHandleAndStartsTcp) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http3_happy_eyeballs", "true"}});

  initialize();
  grid_->alternate_immediate_ = false;
  addHttp3AlternateProtocol();
  grid_->onZeroRttHandshakeFailed();

  grid_->getOrCreateHttp3Pool();
  grid_->getOrCreateHttp2Pool();
  grid_->createHttp3AlternatePool();

  EXPECT_CALL(*grid_->http3Pool(), hasActiveConnections).WillOnce(Return(false));
  EXPECT_CALL(*grid_->alternate(), hasActiveConnections).WillOnce(Return(true));

  NiceMock<Envoy::ConnectionPool::MockCancellable> cancel_h2;
  EXPECT_CALL(*grid_->http3Pool(), newStream).WillOnce(Return(&cancel_));
  EXPECT_CALL(*grid_->alternate(), newStream)
      .WillOnce(
          [&](Http::ResponseDecoder&, ConnectionPool::Callbacks& callbacks,
              const ConnectionPool::Instance::StreamOptions&) -> ConnectionPool::Cancellable* {
            callbacks.onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                    "alternate immediate failure", host_);
            return nullptr;
          });
  EXPECT_CALL(*grid_->http2Pool(), newStream).WillOnce(Return(&cancel_h2));

  auto caller_callbacks = std::make_unique<NiceMock<ConnPoolCallbacks>>();
  ConnectionPool::Cancellable* cancel = grid_->newStream(decoder_, *caller_callbacks,
                                                         {/*can_send_early_data_=*/false,
                                                          /*can_use_http3_=*/true});
  ASSERT_NE(cancel, nullptr);

  EXPECT_CALL(cancel_, cancel(Envoy::ConnectionPool::CancelPolicy::Default));
  EXPECT_CALL(cancel_h2, cancel(Envoy::ConnectionPool::CancelPolicy::Default));
  cancel->cancel(Envoy::ConnectionPool::CancelPolicy::Default);
  caller_callbacks.reset();
  grid_.reset();
}

TEST_F(ConnectivityGridTest, PoolFailureWithNullHostLogsCleanly) {
  initialize();
  addHttp3AlternateProtocol();
  EXPECT_NE(grid_->newStream(decoder_, callbacks_,
                             {/*can_send_early_data_=*/false,
                              /*can_use_http3_=*/true}),
            nullptr);
  ASSERT_NE(grid_->http3Pool(), nullptr);

  EXPECT_CALL(callbacks_.pool_failure_, ready()).Times(0);
  EXPECT_LOG_CONTAINS(
      "trace", "http3 pool failed to create connection to host 'unknown'",
      grid_->callbacks()->onPoolFailure(ConnectionPool::PoolFailureReason::Overflow, "", nullptr));
  ASSERT_NE(grid_->http2Pool(), nullptr);

  EXPECT_CALL(callbacks_.pool_ready_, ready());
  grid_->callbacks(1)->onPoolReady(encoder_, host_, info_, std::nullopt);
  EXPECT_TRUE(grid_->isHttp3Broken());
}

TEST_F(ConnectivityGridTest, RealGridSdsEmptySecretsFailsOverToTcpAndRemainsCancellable) {
  Envoy::LogLevelSetter save_levels(spdlog::level::trace);
  initialize();
  addHttp3AlternateProtocol();
  EXPECT_CALL(*cluster_, connectTimeout()).WillRepeatedly(Return(std::chrono::seconds(10)));
  dispatcher_.allow_null_callback_ = true;

  // Create a QUIC transport socket factory whose secrets aren't loaded yet (sslCtx() == nullptr),
  // so Http3ConnPoolImpl::instantiateActiveClient() returns nullptr synchronously inside
  // newStream() (ConnectionResult::FailedToCreateConnection).
  Envoy::Ssl::ClientContextConfigPtr quic_config(new NiceMock<Ssl::MockClientContextConfig>());
  EXPECT_CALL(factory_context_.server_context_.ssl_context_manager_, createSslClientContext(_, _))
      .WillOnce(Return(nullptr));
  auto quic_factory =
      *Quic::QuicClientTransportSocketFactory::create(std::move(quic_config), factory_context_);
  quic_factory->initialize();

  NiceMock<Network::MockTransportSocketFactory> tcp_factory;
  EXPECT_CALL(tcp_factory, createTransportSocket(_, _))
      .WillRepeatedly([](Network::TransportSocketOptionsConstSharedPtr,
                         std::shared_ptr<const Upstream::HostDescription>) {
        return std::make_unique<NiceMock<Network::MockTransportSocket>>();
      });

  auto& matcher =
      static_cast<Upstream::MockTransportSocketMatcher&>(*cluster_->transport_socket_matcher_);
  EXPECT_CALL(matcher, resolve(_, _, _))
      .WillOnce(Return(
          Upstream::TransportSocketMatcher::MatchData(*quic_factory, matcher.stats_, "quic")))
      .WillRepeatedly(
          Return(Upstream::TransportSocketMatcher::MatchData(tcp_factory, matcher.stats_, "tcp")));

  auto grid = std::make_unique<ConnectivityGrid>(
      dispatcher_, random_, Upstream::makeTestHost(cluster_, "hostname", "tcp://127.0.0.1:9000"),
      Upstream::ResourcePriority::Default, socket_options_, transport_socket_options_, state_,
      simTime(), alternate_protocols_, options_, quic_stat_names_, *store_.rootScope(),
      quic_connection_persistent_info_, OptRef<Quic::EnvoyQuicNetworkObserverRegistry>(),
      overload_manager_);

  auto* tcp_connection = new NiceMock<Network::MockClientConnection>();
  ON_CALL(*tcp_connection, connecting()).WillByDefault(Return(true));
  EXPECT_CALL(dispatcher_, createClientConnection_(_, _, _, _)).WillOnce(Return(tcp_connection));

  auto caller_callbacks = std::make_unique<NiceMock<ConnPoolCallbacks>>();
  EXPECT_CALL(caller_callbacks->pool_failure_, ready()).Times(0);
  EXPECT_CALL(caller_callbacks->pool_ready_, ready()).Times(0);

  ConnectionPool::Cancellable* cancel = grid->newStream(decoder_, *caller_callbacks,
                                                        {/*can_send_early_data_=*/false,
                                                         /*can_use_http3_=*/true});
  ASSERT_NE(cancel, nullptr);

  // Downstream cancels with Default policy (matching UpstreamRequest::resetStream) and destroys
  // caller_callbacks while TCP failover is still connecting, then TCP connection later raises
  // LocalClose — must not touch freed caller_callbacks.
  cancel->cancel(Envoy::ConnectionPool::CancelPolicy::Default);
  caller_callbacks.reset();
  tcp_connection->raiseEvent(Network::ConnectionEvent::LocalClose);
  grid.reset();
}

#endif

} // namespace
} // namespace Http
} // namespace Envoy
