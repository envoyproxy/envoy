#include <memory>

#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/extensions/clusters/redis/v3/redis_cluster.pb.h"
#include "envoy/extensions/clusters/redis/v3/redis_cluster.pb.validate.h"
#include "envoy/extensions/filters/network/redis_proxy/v3/redis_proxy.pb.h"
#include "envoy/extensions/filters/network/redis_proxy/v3/redis_proxy.pb.validate.h"

#include "source/common/network/utility.h"
#include "source/common/upstream/upstream_impl.h"
#include "source/extensions/filters/network/common/redis/utility.h"
#include "source/extensions/filters/network/redis_proxy/conn_pool_impl.h"

#include "test/extensions/clusters/redis/mocks.h"
#include "test/extensions/common/dynamic_forward_proxy/mocks.h"
#include "test/extensions/common/redis/mocks.h"
#include "test/extensions/filters/network/common/redis/mocks.h"
#include "test/extensions/filters/network/common/redis/test_utils.h"
#include "test/extensions/filters/network/redis_proxy/mocks.h"
#include "test/mocks/api/mocks.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/mocks/upstream/cluster.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/mocks/upstream/cluster_update_callbacks.h"
#include "test/mocks/upstream/cluster_update_callbacks_handle.h"
#include "test/mocks/upstream/host.h"
#include "test/mocks/upstream/host_set.h"
#include "test/mocks/upstream/thread_local_cluster.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::AnyNumber;
using testing::ByMove;
using testing::DoAll;
using testing::Eq;
using testing::InSequence;
using testing::Ref;
using testing::Return;
using testing::ReturnNew;
using testing::ReturnRef;
using testing::SaveArg;

using testing::Contains;
using testing::Key;
using testing::UnorderedElementsAre;

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace RedisProxy {
namespace ConnPool {

class RedisConnPoolImplTest : public testing::Test, public Common::Redis::Client::ClientFactory {
public:
  void setup(bool cluster_exists = true, bool hashtagging = true, uint32_t max_unknown_conns = 100,
             const Extensions::Common::DynamicForwardProxy::DnsCacheSharedPtr dns_cache = nullptr,
             uint32_t redis_cx_rate_limit_per_sec = 100,
             Common::Redis::RespProtocolVersion protocol_version =
                 Common::Redis::RespProtocolVersion::Resp2) {
    EXPECT_CALL(cm_, addThreadLocalClusterUpdateCallbacks_(_))
        .WillOnce(DoAll(SaveArgAddress(&update_callbacks_),
                        ReturnNew<Upstream::MockClusterUpdateCallbacksHandle>()));
    if (cluster_exists) {
      cm_.initializeThreadLocalClusters({"fake_cluster"});
    }

    upstream_cx_drained_.value_ = 0;
    ON_CALL(store_, counter(Eq("upstream_cx_drained")))
        .WillByDefault(ReturnRef(upstream_cx_drained_));
    ON_CALL(upstream_cx_drained_, value()).WillByDefault([&]() -> uint64_t {
      return upstream_cx_drained_.value_;
    });
    ON_CALL(upstream_cx_drained_, inc()).WillByDefault([&]() { upstream_cx_drained_.value_++; });

    max_upstream_unknown_connections_reached_.value_ = 0;
    ON_CALL(store_, counter(Eq("max_upstream_unknown_connections_reached")))
        .WillByDefault(ReturnRef(max_upstream_unknown_connections_reached_));
    ON_CALL(max_upstream_unknown_connections_reached_, value()).WillByDefault([&]() -> uint64_t {
      return max_upstream_unknown_connections_reached_.value_;
    });
    ON_CALL(max_upstream_unknown_connections_reached_, inc()).WillByDefault([&]() {
      max_upstream_unknown_connections_reached_.value_++;
    });

    connection_rate_limited_.value_ = 0;
    ON_CALL(store_, counter(Eq("connection_rate_limited")))
        .WillByDefault(ReturnRef(connection_rate_limited_));
    ON_CALL(connection_rate_limited_, value()).WillByDefault([&]() -> uint64_t {
      return connection_rate_limited_.value_;
    });
    ON_CALL(connection_rate_limited_, inc()).WillByDefault([&]() {
      connection_rate_limited_.value_++;
    });

    cluster_refresh_manager_ =
        std::make_shared<NiceMock<Extensions::Common::Redis::MockClusterRefreshManager>>();
    auto redis_command_stats =
        Common::Redis::RedisCommandStats::createRedisCommandStats(store_.symbolTable());
    std::shared_ptr<InstanceImpl> conn_pool_impl = std::make_shared<InstanceImpl>(
        cluster_name_, cm_, *this, tls_,
        Common::Redis::Client::createConnPoolSettings(20, hashtagging, true, max_unknown_conns,
                                                      read_policy_, redis_cx_rate_limit_per_sec),
        api_, store_.rootScope(), redis_command_stats, cluster_refresh_manager_, dns_cache,
        std::nullopt, std::nullopt, /*local_zone=*/"", protocol_version);
    conn_pool_impl->init();
    // Set the authentication password for this connection pool.
    conn_pool_impl->tls_->getTyped<InstanceImpl::ThreadLocalPool>().auth_username_ = auth_username_;
    conn_pool_impl->tls_->getTyped<InstanceImpl::ThreadLocalPool>().auth_password_ = auth_password_;
    conn_pool_ = std::move(conn_pool_impl);
    test_address_ = *Network::Utility::resolveUrl("tcp://127.0.0.1:3000");
  }

  void makeSimpleRequest(bool create_client, const std::string& hash_key, uint64_t hash_value) {
    auto expectHash = [&](const uint64_t hash) {
      return [&, hash](Upstream::LoadBalancerContext* context) -> Upstream::HostConstSharedPtr {
        EXPECT_EQ(context->computeHashKey().value(), hash);
        return cm_.thread_local_cluster_.lb_.host_;
      };
    };

    EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_)).WillOnce(expectHash(hash_value));
    if (create_client) {
      client_ = new NiceMock<Common::Redis::Client::MockClient>();
      EXPECT_CALL(*this, create_(_)).WillOnce(Return(client_));
    }
    Common::Redis::RespValueSharedPtr value = std::make_shared<Common::Redis::RespValue>();
    MockPoolCallbacks callbacks;
    std::list<Common::Redis::Client::ClientCallbacks*> client_callbacks;
    Common::Redis::Client::MockPoolRequest active_request;
    EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
        .WillRepeatedly(Return(test_address_));
    EXPECT_CALL(*client_, makeRequest_(Ref(*value), _))
        .WillOnce(
            [&](const Common::Redis::RespValue&, Common::Redis::Client::ClientCallbacks& callbacks)
                -> Common::Redis::Client::PoolRequest* {
              client_callbacks.push_back(&callbacks);
              return &active_request;
            });
    Common::Redis::Client::PoolRequest* request =
        conn_pool_->makeRequest(hash_key, value, callbacks, transaction_);
    EXPECT_NE(nullptr, request);
    EXPECT_NE(nullptr, client_callbacks.back());

    EXPECT_CALL(active_request, cancel());
    request->cancel();
  }

  void makeRequest(Common::Redis::Client::MockClient* client,
                   Common::Redis::RespValueSharedPtr& value, MockPoolCallbacks& callbacks,
                   Common::Redis::Client::MockPoolRequest& active_request,
                   bool create_client = true) {
    EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
        .WillOnce([&](Upstream::LoadBalancerContext* context) -> Upstream::HostConstSharedPtr {
          EXPECT_EQ(context->computeHashKey().value(), MurmurHash::murmurHash2("hash_key"));
          EXPECT_EQ(context->metadataMatchCriteria(), nullptr);
          EXPECT_EQ(context->downstreamConnection(), nullptr);
          return this->cm_.thread_local_cluster_.lb_.host_;
        });
    if (create_client) {
      EXPECT_CALL(*this, create_(_)).WillOnce(Return(client));
    }
    EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
        .WillRepeatedly(Return(this->test_address_));
    EXPECT_CALL(*client, makeRequest_(Ref(*value), _)).WillOnce(Return(&active_request));
    Common::Redis::Client::PoolRequest* request =
        this->conn_pool_->makeRequest("hash_key", value, callbacks, transaction_);
    EXPECT_NE(nullptr, request);
  }

  // Like makeRequest(), but the request is sent to `host` (the load balancer's host if null), the
  // client returns `client_request` for it, and the pool's handle for the request is returned.
  Common::Redis::Client::PoolRequest* makeRequestWithClientRequest(
      Common::Redis::Client::MockClient* client, Common::Redis::RespValueSharedPtr& value,
      MockPoolCallbacks& callbacks, Common::Redis::Client::PoolRequest* client_request,
      bool create_client = true, Upstream::HostConstSharedPtr host = nullptr) {
    if (host == nullptr) {
      host = cm_.thread_local_cluster_.lb_.host_;
      EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
          .WillRepeatedly(Return(test_address_));
    }
    EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
        .WillOnce([host](Upstream::LoadBalancerContext*) -> Upstream::HostConstSharedPtr {
          return host;
        });
    if (create_client) {
      EXPECT_CALL(*this, create_(_)).WillOnce(Return(client));
    }
    EXPECT_CALL(*client, makeRequest_(Ref(*value), _)).WillOnce(Return(client_request));
    Common::Redis::Client::PoolRequest* request =
        conn_pool_->makeRequest("hash_key", value, callbacks, transaction_);
    EXPECT_NE(nullptr, request);
    return request;
  }

  // Makes `dns_cache` start a lookup of `host_address` that has not completed yet: it returns
  // `handle` and keeps the callbacks to call when the lookup completes in `dns_callbacks`.
  void expectDnsLookupLoading(
      Extensions::Common::DynamicForwardProxy::MockDnsCache& dns_cache,
      const std::string& host_address,
      Extensions::Common::DynamicForwardProxy::MockLoadDnsCacheEntryHandle* handle,
      OptRef<Extensions::Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryCallbacks>&
          dns_callbacks) {
    EXPECT_CALL(dns_cache, loadDnsCacheEntry_(Eq(host_address), 6379, false, _))
        .WillOnce([handle, &dns_callbacks](
                      absl::string_view, uint16_t, bool,
                      Extensions::Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryCallbacks&
                          callbacks) {
          dns_callbacks = callbacks;
          return Extensions::Common::DynamicForwardProxy::MockDnsCache::MockLoadDnsCacheEntryResult{
              Extensions::Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryStatus::Loading,
              handle, std::nullopt};
        });
  }

  Common::Redis::RespValuePtr movedResponse(const std::string& host_address) {
    Common::Redis::RespValuePtr response{new Common::Redis::RespValue()};
    response->type(Common::Redis::RespType::Error);
    response->asString() = "MOVED 1111 " + host_address;
    return response;
  }

  std::string getAuthUsername() {
    InstanceImpl* conn_pool_impl = dynamic_cast<InstanceImpl*>(conn_pool_.get());
    return conn_pool_impl->tls_->getTyped<InstanceImpl::ThreadLocalPool>().auth_username_;
  }

  std::string getAuthPassword() {
    InstanceImpl* conn_pool_impl = dynamic_cast<InstanceImpl*>(conn_pool_.get());
    return conn_pool_impl->tls_->getTyped<InstanceImpl::ThreadLocalPool>().auth_password_;
  }

  absl::node_hash_map<Upstream::HostConstSharedPtr, InstanceImpl::ThreadLocalActiveClientPtr>&
  clientMap() {
    InstanceImpl* conn_pool_impl = dynamic_cast<InstanceImpl*>(conn_pool_.get());
    return conn_pool_impl->tls_->getTyped<InstanceImpl::ThreadLocalPool>().client_map_;
  }

  InstanceImpl::ThreadLocalActiveClient* clientMap(Upstream::HostConstSharedPtr host) {
    InstanceImpl* conn_pool_impl = dynamic_cast<InstanceImpl*>(conn_pool_.get());
    return conn_pool_impl->tls_->getTyped<InstanceImpl::ThreadLocalPool>().client_map_[host].get();
  }

  absl::node_hash_map<std::string, Upstream::HostConstSharedPtr>& hostAddressMap() {
    InstanceImpl* conn_pool_impl = dynamic_cast<InstanceImpl*>(conn_pool_.get());
    return conn_pool_impl->tls_->getTyped<InstanceImpl::ThreadLocalPool>().host_address_map_;
  }

  std::list<Upstream::HostSharedPtr>& createdViaRedirectHosts() {
    InstanceImpl* conn_pool_impl = dynamic_cast<InstanceImpl*>(conn_pool_.get());
    return conn_pool_impl->tls_->getTyped<InstanceImpl::ThreadLocalPool>()
        .created_via_redirect_hosts_;
  }

  std::list<InstanceImpl::ThreadLocalActiveClientPtr>& clientsToDrain() {
    InstanceImpl* conn_pool_impl = dynamic_cast<InstanceImpl*>(conn_pool_.get());
    return conn_pool_impl->tls_->getTyped<InstanceImpl::ThreadLocalPool>().clients_to_drain_;
  }

  InstanceImpl::ThreadLocalPool& threadLocalPool() {
    InstanceImpl* conn_pool_impl = dynamic_cast<InstanceImpl*>(conn_pool_.get());
    return conn_pool_impl->tls_->getTyped<InstanceImpl::ThreadLocalPool>();
  }

  Event::TimerPtr& drainTimer() {
    InstanceImpl* conn_pool_impl = dynamic_cast<InstanceImpl*>(conn_pool_.get());
    return conn_pool_impl->tls_->getTyped<InstanceImpl::ThreadLocalPool>().drain_timer_;
  }

  void drainClients() {
    InstanceImpl* conn_pool_impl = dynamic_cast<InstanceImpl*>(conn_pool_.get());
    conn_pool_impl->tls_->getTyped<InstanceImpl::ThreadLocalPool>().drainClients();
  }

  Stats::Counter& upstreamCxDrained() {
    InstanceImpl* conn_pool_impl = dynamic_cast<InstanceImpl*>(conn_pool_.get());
    return conn_pool_impl->redis_cluster_stats_.upstream_cx_drained_;
  }

  Stats::Counter& maxUpstreamUnknownConnectionsReached() {
    InstanceImpl* conn_pool_impl = dynamic_cast<InstanceImpl*>(conn_pool_.get());
    return conn_pool_impl->redis_cluster_stats_.max_upstream_unknown_connections_reached_;
  }

  Stats::Counter& connectionRateLimited() {
    InstanceImpl* conn_pool_impl = dynamic_cast<InstanceImpl*>(conn_pool_.get());
    return conn_pool_impl->redis_cluster_stats_.connection_rate_limited_;
  }

  Stats::Counter& upstreamResp3HelloFailure() {
    InstanceImpl* conn_pool_impl = dynamic_cast<InstanceImpl*>(conn_pool_.get());
    return conn_pool_impl->redis_cluster_stats_.upstream_resp3_hello_failure_;
  }

  // Common::Redis::Client::ClientFactory
  Common::Redis::Client::ClientPtr
  create(Upstream::HostConstSharedPtr host, Event::Dispatcher&,
         const Common::Redis::Client::ConfigSharedPtr&,
         const Common::Redis::RedisCommandStatsSharedPtr&, Stats::Scope&,
         const std::string& username, const std::string& password, bool is_transaction_client,
         std::optional<envoy::extensions::filters::network::redis_proxy::v3::AwsIam>,
         std::optional<Common::Redis::AwsIamAuthenticator::AwsIamAuthenticatorSharedPtr>,
         Common::Redis::RespProtocolVersion upstream_protocol_version,
         OptRef<Stats::Counter> upstream_resp3_hello_failure) override {
    EXPECT_EQ(auth_username_, username);
    EXPECT_EQ(auth_password_, password);
    last_upstream_protocol_version_ = upstream_protocol_version;
    last_upstream_resp3_hello_failure_ = upstream_resp3_hello_failure.ptr();
    last_is_transaction_client_ = is_transaction_client;
    return Common::Redis::Client::ClientPtr{create_(host)};
  }

  // Captured args from the most recent create() call — used by the plumbing-pin tests below
  // to assert the conn pool forwards the right values to the client factory.
  Common::Redis::RespProtocolVersion last_upstream_protocol_version_{
      Common::Redis::RespProtocolVersion::Resp2};
  bool last_is_transaction_client_{false};
  Stats::Counter* last_upstream_resp3_hello_failure_{nullptr};

  void testReadPolicy(
      envoy::extensions::filters::network::redis_proxy::v3::RedisProxy::ConnPoolSettings::ReadPolicy
          read_policy,
      NetworkFilters::Common::Redis::Client::ReadPolicy expected_read_policy) {
    InSequence s;

    read_policy_ = read_policy;
    setup();

    Common::Redis::RespValueSharedPtr value = std::make_shared<Common::Redis::RespValue>();
    Common::Redis::Client::MockPoolRequest auth_request, active_request, readonly_request;
    MockPoolCallbacks callbacks;
    Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();

    EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
        .WillOnce([&](Upstream::LoadBalancerContext* context) -> Upstream::HostConstSharedPtr {
          EXPECT_EQ(context->computeHashKey().value(), MurmurHash::murmurHash2("hash_key"));
          EXPECT_EQ(context->metadataMatchCriteria(), nullptr);
          EXPECT_EQ(context->downstreamConnection(), nullptr);
          auto redis_context = dynamic_cast<Clusters::Redis::RedisLoadBalancerContext*>(context);
          EXPECT_EQ(redis_context->readPolicy(), expected_read_policy);
          return {cm_.thread_local_cluster_.lb_.host_};
        });
    EXPECT_CALL(*this, create_(_)).WillOnce(Return(client));
    EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
        .WillRepeatedly(Return(test_address_));
    EXPECT_CALL(*client, makeRequest_(Ref(*value), _)).WillOnce(Return(&active_request));
    Common::Redis::Client::PoolRequest* request =
        conn_pool_->makeRequest("hash_key", value, callbacks, transaction_);
    EXPECT_NE(nullptr, request);

    EXPECT_CALL(active_request, cancel());
    EXPECT_CALL(callbacks, onFailure_());
    EXPECT_CALL(*client, close());
    tls_.shutdownThread();
  }

  void respond(MockPoolCallbacks& callbacks, Common::Redis::Client::MockClient* client) {
    EXPECT_CALL(callbacks, onResponse_(_));
    client->client_callbacks_.back()->onResponse(std::make_unique<Common::Redis::RespValue>());
    EXPECT_EQ(0,
              conn_pool_->tls_->getTyped<InstanceImpl::ThreadLocalPool>().pending_requests_.size());
  }

  void verifyInvalidMoveResponse(Common::Redis::Client::MockClient* client,
                                 const std::string& host_address, bool create_client) {
    Common::Redis::RespValueSharedPtr request_value = std::make_shared<Common::Redis::RespValue>();
    Common::Redis::Client::MockPoolRequest active_request;
    MockPoolCallbacks callbacks;
    makeRequest(client, request_value, callbacks, active_request, create_client);
    Common::Redis::RespValuePtr moved_response{new Common::Redis::RespValue()};
    moved_response->type(Common::Redis::RespType::Error);
    moved_response->asString() = "MOVE 1111 " + host_address;
    EXPECT_CALL(callbacks, onResponse_(Ref(moved_response)));
    EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, cluster());
    const auto expected = cm_.thread_local_cluster_.lb_.host_->cluster_.stats_store_
                              .counter("upstream_internal_redirect_failed_total")
                              .value() +
                          1;
    client->client_callbacks_.back()->onRedirection(std::move(moved_response), host_address, false);
    EXPECT_EQ(expected, cm_.thread_local_cluster_.lb_.host_->cluster_.stats_store_
                            .counter("upstream_internal_redirect_failed_total")
                            .value());
  }

  MOCK_METHOD(Common::Redis::Client::Client*, create_, (Upstream::HostConstSharedPtr host));

  NiceMock<Stats::MockStore> store_;
  const std::string cluster_name_{"fake_cluster"};
  NiceMock<Upstream::MockClusterManager> cm_;
  NiceMock<ThreadLocal::MockInstance> tls_;
  std::shared_ptr<InstanceImpl> conn_pool_;
  Upstream::ClusterUpdateCallbacks* update_callbacks_{};
  Common::Redis::Client::MockClient* client_{};
  Network::Address::InstanceConstSharedPtr test_address_;
  std::string auth_username_;
  std::string auth_password_;
  NiceMock<Api::MockApi> api_;
  envoy::extensions::filters::network::redis_proxy::v3::RedisProxy::ConnPoolSettings::ReadPolicy
      read_policy_ = envoy::extensions::filters::network::redis_proxy::v3::RedisProxy::
          ConnPoolSettings::MASTER;
  NiceMock<Stats::MockCounter> upstream_cx_drained_;
  NiceMock<Stats::MockCounter> max_upstream_unknown_connections_reached_;
  NiceMock<Stats::MockCounter> connection_rate_limited_;
  std::shared_ptr<NiceMock<Extensions::Common::Redis::MockClusterRefreshManager>>
      cluster_refresh_manager_;
  Common::Redis::Client::NoOpTransaction transaction_;
};

TEST_F(RedisConnPoolImplTest, Basic) {
  InSequence s;

  setup();

  Common::Redis::RespValueSharedPtr value = std::make_shared<Common::Redis::RespValue>();
  Common::Redis::Client::MockPoolRequest active_request;
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillOnce([&](Upstream::LoadBalancerContext* context) -> Upstream::HostConstSharedPtr {
        EXPECT_EQ(context->computeHashKey().value(), MurmurHash::murmurHash2("hash_key"));
        EXPECT_EQ(context->metadataMatchCriteria(), nullptr);
        EXPECT_EQ(context->downstreamConnection(), nullptr);
        return {cm_.thread_local_cluster_.lb_.host_};
      });
  EXPECT_CALL(*this, create_(_)).WillOnce(Return(client));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
      .WillRepeatedly(Return(test_address_));
  EXPECT_CALL(*client, makeRequest_(Ref(*value), _)).WillOnce(Return(&active_request));
  Common::Redis::Client::PoolRequest* request =
      conn_pool_->makeRequest("hash_key", value, callbacks, transaction_);
  EXPECT_NE(nullptr, request);

  EXPECT_CALL(active_request, cancel());
  EXPECT_CALL(callbacks, onFailure_());
  EXPECT_CALL(*client, close());
  tls_.shutdownThread();
};

TEST_F(RedisConnPoolImplTest, ShardSize) {
  envoy::config::cluster::v3::Cluster::CustomClusterType cluster_type;
  cluster_type.set_name("envoy.clusters.redis");

  EXPECT_CALL(*cm_.thread_local_cluster_.cluster_.info_, clusterType())
      .WillOnce(Return(
          makeOptRef<const envoy::config::cluster::v3::Cluster::CustomClusterType>(cluster_type)));

  InSequence s;

  setup();

  Common::Redis::RespValueSharedPtr value = std::make_shared<Common::Redis::RespValue>();
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();

  uint16_t shard_size = 3;
  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillRepeatedly([&](Upstream::LoadBalancerContext* context) -> Upstream::HostConstSharedPtr {
        EXPECT_EQ(context->metadataMatchCriteria(), nullptr);
        EXPECT_EQ(context->downstreamConnection(), nullptr);
        if (context->computeHashKey() < shard_size) {
          return cm_.thread_local_cluster_.lb_.host_;
        }
        return nullptr;
      });
  EXPECT_CALL(*this, create_(_)).WillRepeatedly(Return(client));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
      .WillRepeatedly(Return(test_address_));
  EXPECT_EQ(conn_pool_->shardSize(), shard_size);

  for (uint16_t i = 0; i < 100; i++) {
    shard_size = i;
    EXPECT_EQ(conn_pool_->shardSize(), shard_size);
  }

  delete client;
  tls_.shutdownThread();
};

TEST_F(RedisConnPoolImplTest, ShardHost) {
  InSequence s;

  setup();

  Common::Redis::RespValueSharedPtr value = std::make_shared<Common::Redis::RespValue>();
  Common::Redis::Client::MockPoolRequest active_request;
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillOnce([&](Upstream::LoadBalancerContext* context) -> Upstream::HostConstSharedPtr {
        EXPECT_EQ(context->computeHashKey().value(), 0);
        EXPECT_EQ(context->metadataMatchCriteria(), nullptr);
        EXPECT_EQ(context->downstreamConnection(), nullptr);
        return cm_.thread_local_cluster_.lb_.host_;
      });
  EXPECT_CALL(*this, create_(_)).WillOnce(Return(client));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
      .WillRepeatedly(Return(test_address_));
  EXPECT_CALL(*client, makeRequest_(Ref(*value), _)).WillOnce(Return(&active_request));
  Common::Redis::Client::PoolRequest* request =
      conn_pool_->makeRequestToShard(0, value, callbacks, transaction_);
  EXPECT_NE(nullptr, request);

  EXPECT_CALL(active_request, cancel());
  EXPECT_CALL(callbacks, onFailure_());
  EXPECT_CALL(*client, close());
  tls_.shutdownThread();
};

TEST_F(RedisConnPoolImplTest, ShardNoHost) {
  InSequence s;

  setup();

  Common::Redis::RespValueSharedPtr value = std::make_shared<Common::Redis::RespValue>();
  MockPoolCallbacks callbacks;

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillOnce([&](Upstream::LoadBalancerContext* context) -> Upstream::HostConstSharedPtr {
        EXPECT_EQ(context->computeHashKey().value(), 0);
        EXPECT_EQ(context->metadataMatchCriteria(), nullptr);
        EXPECT_EQ(context->downstreamConnection(), nullptr);
        return nullptr;
      });
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
      .WillRepeatedly(Return(test_address_));
  Common::Redis::Client::PoolRequest* request =
      conn_pool_->makeRequestToShard(0, value, callbacks, transaction_);
  EXPECT_EQ(nullptr, request);

  tls_.shutdownThread();
};

TEST_F(RedisConnPoolImplTest, ShardSizeDuplicateHosts) {
  envoy::config::cluster::v3::Cluster::CustomClusterType cluster_type;
  cluster_type.set_name("envoy.clusters.redis");

  EXPECT_CALL(*cm_.thread_local_cluster_.cluster_.info_, clusterType())
      .WillOnce(Return(
          makeOptRef<const envoy::config::cluster::v3::Cluster::CustomClusterType>(cluster_type)));

  InSequence s;

  setup();

  Common::Redis::RespValueSharedPtr value = std::make_shared<Common::Redis::RespValue>();
  MockPoolCallbacks callbacks;

  uint16_t max_hosts = 5;
  std::vector<std::shared_ptr<NiceMock<Upstream::MockHost>>> mock_hosts;
  for (uint16_t i = 0; i < max_hosts; i++) {
    mock_hosts.push_back(std::make_shared<NiceMock<Upstream::MockHost>>());
  }

  uint16_t call_count = 0;
  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillRepeatedly([&](Upstream::LoadBalancerContext* context) -> Upstream::HostConstSharedPtr {
        EXPECT_EQ(context->metadataMatchCriteria(), nullptr);
        EXPECT_EQ(context->downstreamConnection(), nullptr);
        return mock_hosts[call_count++ % max_hosts];
      });
  // shardSize() should only count max_hosts, ignoring duplicates
  EXPECT_EQ(conn_pool_->shardSize(), max_hosts);
  EXPECT_GT(call_count, max_hosts);

  tls_.shutdownThread();
};

TEST_F(RedisConnPoolImplTest, ShardSizeGenericLoadBalancer) {
  InSequence s;

  setup();

  std::vector<Upstream::HostSharedPtr> hosts;
  for (uint16_t i = 0; i < 3; i++) {
    hosts.push_back(std::make_shared<NiceMock<Upstream::MockHost>>());
  }
  cm_.thread_local_cluster_.cluster_.priority_set_.getMockHostSet(0)->healthy_hosts_ = hosts;
  cm_.thread_local_cluster_.cluster_.priority_set_.getMockHostSet(0)->hosts_ = hosts;

  // A generic load balancer is never consulted: the shard count is the number of
  // configured healthy hosts.
  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_)).Times(0);
  EXPECT_EQ(conn_pool_->shardSize(), 3);

  tls_.shutdownThread();
};

TEST_F(RedisConnPoolImplTest, ShardSizeGenericLoadBalancerNoHealthyHosts) {
  InSequence s;

  setup();

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_)).Times(0);
  EXPECT_EQ(conn_pool_->shardSize(), 0);

  tls_.shutdownThread();
};

TEST_F(RedisConnPoolImplTest, BasicRespVariant) {
  InSequence s;

  setup();

  Common::Redis::RespValue value;
  Common::Redis::Client::MockPoolRequest active_request;
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillOnce([&](Upstream::LoadBalancerContext* context) -> Upstream::HostConstSharedPtr {
        EXPECT_EQ(context->computeHashKey().value(), MurmurHash::murmurHash2("hash_key"));
        EXPECT_EQ(context->metadataMatchCriteria(), nullptr);
        EXPECT_EQ(context->downstreamConnection(), nullptr);
        return {cm_.thread_local_cluster_.lb_.host_};
      });
  EXPECT_CALL(*this, create_(_)).WillOnce(Return(client));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
      .WillRepeatedly(Return(test_address_));
  EXPECT_CALL(*client, makeRequest_(Eq(value), _)).WillOnce(Return(&active_request));
  Common::Redis::Client::PoolRequest* request =
      conn_pool_->makeRequest("hash_key", ConnPool::RespVariant(value), callbacks, transaction_);
  EXPECT_NE(nullptr, request);

  EXPECT_CALL(active_request, cancel());
  EXPECT_CALL(callbacks, onFailure_());
  EXPECT_CALL(*client, close());
  tls_.shutdownThread();
};

TEST_F(RedisConnPoolImplTest, ShardRequestFailed) {
  InSequence s;

  setup();

  Common::Redis::RespValue value;
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillOnce([&](Upstream::LoadBalancerContext* context) -> Upstream::HostConstSharedPtr {
        EXPECT_EQ(context->computeHashKey().value(), 0);
        EXPECT_EQ(context->metadataMatchCriteria(), nullptr);
        EXPECT_EQ(context->downstreamConnection(), nullptr);
        return cm_.thread_local_cluster_.lb_.host_;
      });
  EXPECT_CALL(*this, create_(_)).WillOnce(Return(client));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
      .WillRepeatedly(Return(test_address_));
  EXPECT_CALL(*client, makeRequest_(Eq(value), _)).WillOnce(Return(nullptr));
  Common::Redis::Client::PoolRequest* request =
      conn_pool_->makeRequestToShard(0, ConnPool::RespVariant(value), callbacks, transaction_);

  // the request should be null and the callback is not called
  EXPECT_EQ(nullptr, request);
  EXPECT_CALL(*client, close());
  tls_.shutdownThread();
};

TEST_F(RedisConnPoolImplTest, ClientRequestFailed) {
  InSequence s;

  setup();

  Common::Redis::RespValue value;
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillOnce([&](Upstream::LoadBalancerContext* context) -> Upstream::HostConstSharedPtr {
        EXPECT_EQ(context->computeHashKey().value(), MurmurHash::murmurHash2("hash_key"));
        EXPECT_EQ(context->metadataMatchCriteria(), nullptr);
        EXPECT_EQ(context->downstreamConnection(), nullptr);
        return {cm_.thread_local_cluster_.lb_.host_};
      });
  EXPECT_CALL(*this, create_(_)).WillOnce(Return(client));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
      .WillRepeatedly(Return(test_address_));
  EXPECT_CALL(*client, makeRequest_(Eq(value), _)).WillOnce(Return(nullptr));
  Common::Redis::Client::PoolRequest* request =
      conn_pool_->makeRequest("hash_key", ConnPool::RespVariant(value), callbacks, transaction_);

  // the request should be null and the callback is not called
  EXPECT_EQ(nullptr, request);
  EXPECT_CALL(*client, close());
  tls_.shutdownThread();
};

TEST_F(RedisConnPoolImplTest, RedisConnectionRateLimited) {
  InSequence s;

  setup(true, true, 100, nullptr, 1);

  Common::Redis::RespValue value;
  Common::Redis::Client::MockPoolRequest active_request;
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();
  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillOnce([&](Upstream::LoadBalancerContext* context) -> Upstream::HostConstSharedPtr {
        EXPECT_EQ(context->computeHashKey().value(), MurmurHash::murmurHash2("hash_key"));
        EXPECT_EQ(context->metadataMatchCriteria(), nullptr);
        EXPECT_EQ(context->downstreamConnection(), nullptr);
        return {cm_.thread_local_cluster_.lb_.host_};
      });
  EXPECT_CALL(*this, create_(_)).WillOnce(Return(client));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
      .WillRepeatedly(Return(test_address_));
  EXPECT_CALL(*client, makeRequest_(Eq(value), _)).WillOnce(Return(&active_request));
  Common::Redis::Client::PoolRequest* request =
      conn_pool_->makeRequest("hash_key", ConnPool::RespVariant(value), callbacks, transaction_);
  EXPECT_NE(nullptr, request);
  EXPECT_EQ(connectionRateLimited().value(), 0);

  // close local and reconnect, should be rate limited and get null
  client->raiseEvent(Network::ConnectionEvent::LocalClose);

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillOnce([&](Upstream::LoadBalancerContext* context) -> Upstream::HostConstSharedPtr {
        EXPECT_EQ(context->computeHashKey().value(), MurmurHash::murmurHash2("hash_key"));
        EXPECT_EQ(context->metadataMatchCriteria(), nullptr);
        EXPECT_EQ(context->downstreamConnection(), nullptr);
        return {cm_.thread_local_cluster_.lb_.host_};
      });
  EXPECT_CALL(*this, create_(_)).Times(0);
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
      .WillRepeatedly(Return(test_address_));
  Common::Redis::Client::PoolRequest* rate_limited_request =
      conn_pool_->makeRequest("hash_key", ConnPool::RespVariant(value), callbacks, transaction_);
  EXPECT_EQ(nullptr, rate_limited_request);
  EXPECT_EQ(connectionRateLimited().value(), 1);

  // wait for a second and rate limiter should recover
  tls_.dispatcher_.globalTimeSystem().advanceTimeWait(std::chrono::seconds(1));
  Common::Redis::Client::MockPoolRequest new_active_request;
  MockPoolCallbacks new_callbacks;
  Common::Redis::Client::MockClient* new_client = new NiceMock<Common::Redis::Client::MockClient>();
  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillOnce([&](Upstream::LoadBalancerContext* context) -> Upstream::HostConstSharedPtr {
        EXPECT_EQ(context->computeHashKey().value(), MurmurHash::murmurHash2("hash_key"));
        EXPECT_EQ(context->metadataMatchCriteria(), nullptr);
        EXPECT_EQ(context->downstreamConnection(), nullptr);
        return {cm_.thread_local_cluster_.lb_.host_};
      });
  EXPECT_CALL(*this, create_(_)).WillOnce(Return(new_client));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
      .WillRepeatedly(Return(test_address_));
  EXPECT_CALL(*new_client, makeRequest_(Eq(value), _)).WillOnce(Return(&new_active_request));
  Common::Redis::Client::PoolRequest* new_request = conn_pool_->makeRequest(
      "hash_key", ConnPool::RespVariant(value), new_callbacks, transaction_);
  EXPECT_NE(nullptr, new_request);
  EXPECT_EQ(connectionRateLimited().value(), 1);

  EXPECT_CALL(active_request, cancel());
  EXPECT_CALL(callbacks, onFailure_());
  EXPECT_CALL(new_active_request, cancel());
  EXPECT_CALL(new_callbacks, onFailure_());
  EXPECT_CALL(*new_client, close());
  tls_.shutdownThread();
};

TEST_F(RedisConnPoolImplTest, BasicWithReadPolicy) {
  testReadPolicy(envoy::extensions::filters::network::redis_proxy::v3::RedisProxy::
                     ConnPoolSettings::PREFER_MASTER,
                 NetworkFilters::Common::Redis::Client::ReadPolicy::PreferPrimary);
  testReadPolicy(
      envoy::extensions::filters::network::redis_proxy::v3::RedisProxy::ConnPoolSettings::REPLICA,
      NetworkFilters::Common::Redis::Client::ReadPolicy::Replica);
  testReadPolicy(envoy::extensions::filters::network::redis_proxy::v3::RedisProxy::
                     ConnPoolSettings::PREFER_REPLICA,
                 NetworkFilters::Common::Redis::Client::ReadPolicy::PreferReplica);
  testReadPolicy(
      envoy::extensions::filters::network::redis_proxy::v3::RedisProxy::ConnPoolSettings::ANY,
      NetworkFilters::Common::Redis::Client::ReadPolicy::Any);
};

TEST_F(RedisConnPoolImplTest, Hashtagging) {
  InSequence s;

  setup();

  Common::Redis::RespValueSharedPtr value = std::make_shared<Common::Redis::RespValue>();
  MockPoolCallbacks callbacks;

  auto expectHashKey = [](const std::string& s) {
    return [s](Upstream::LoadBalancerContext* context) -> Upstream::HostConstSharedPtr {
      EXPECT_EQ(context->computeHashKey().value(), MurmurHash::murmurHash2(s));
      return nullptr;
    };
  };

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_)).WillOnce(expectHashKey("foo"));
  conn_pool_->makeRequest("{foo}.bar", value, callbacks, transaction_);

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_)).WillOnce(expectHashKey("foo{}{bar}"));
  conn_pool_->makeRequest("foo{}{bar}", value, callbacks, transaction_);

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_)).WillOnce(expectHashKey("{bar"));
  conn_pool_->makeRequest("foo{{bar}}zap", value, callbacks, transaction_);

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_)).WillOnce(expectHashKey("bar"));
  conn_pool_->makeRequest("foo{bar}{zap}", value, callbacks, transaction_);

  tls_.shutdownThread();
};

TEST_F(RedisConnPoolImplTest, HashtaggingNotEnabled) {
  InSequence s;

  setup(true, false); // Test with hashtagging not enabled.

  Common::Redis::RespValueSharedPtr value = std::make_shared<Common::Redis::RespValue>();
  MockPoolCallbacks callbacks;

  auto expectHashKey = [](const std::string& s) {
    return [s](Upstream::LoadBalancerContext* context) -> Upstream::HostConstSharedPtr {
      EXPECT_EQ(context->computeHashKey().value(), MurmurHash::murmurHash2(s));
      return nullptr;
    };
  };

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_)).WillOnce(expectHashKey("{foo}.bar"));
  conn_pool_->makeRequest("{foo}.bar", value, callbacks, transaction_);

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_)).WillOnce(expectHashKey("foo{}{bar}"));
  conn_pool_->makeRequest("foo{}{bar}", value, callbacks, transaction_);

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillOnce(expectHashKey("foo{{bar}}zap"));
  conn_pool_->makeRequest("foo{{bar}}zap", value, callbacks, transaction_);

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillOnce(expectHashKey("foo{bar}{zap}"));
  conn_pool_->makeRequest("foo{bar}{zap}", value, callbacks, transaction_);

  tls_.shutdownThread();
};

// ConnPool created when no cluster exists at creation time. Dynamic cluster creation and removal
// work correctly.
TEST_F(RedisConnPoolImplTest, NoClusterAtConstruction) {
  InSequence s;

  setup(false);

  Common::Redis::RespValueSharedPtr value = std::make_shared<Common::Redis::RespValue>();
  MockPoolCallbacks callbacks;
  Common::Redis::Client::PoolRequest* request =
      conn_pool_->makeRequest("hash_key", value, callbacks, transaction_);
  EXPECT_EQ(nullptr, request);

  // Now add the cluster. Request to the cluster should succeed.
  {
    Upstream::ThreadLocalClusterCommand command = [this]() -> Upstream::ThreadLocalCluster& {
      return cm_.thread_local_cluster_;
    };
    update_callbacks_->onClusterAddOrUpdate(cm_.thread_local_cluster_.info()->name(), command);
  }
  // MurmurHash of "foo" is 9631199822919835226U
  makeSimpleRequest(true, "foo", 9631199822919835226U);

  // Remove the cluster. Request to the cluster should fail.
  EXPECT_CALL(*client_, close());
  update_callbacks_->onClusterRemoval("fake_cluster");
  request = conn_pool_->makeRequest("hash_key", value, callbacks, transaction_);
  EXPECT_EQ(nullptr, request);

  // Add a cluster we don't care about.
  NiceMock<Upstream::MockThreadLocalCluster> cluster2;
  cluster2.cluster_.info_->name_ = "cluster2";
  {
    Upstream::ThreadLocalClusterCommand command = [&cluster2]() -> Upstream::ThreadLocalCluster& {
      return cluster2;
    };
    update_callbacks_->onClusterAddOrUpdate(cluster2.cluster_.info()->name(), command);
  }

  // Add the cluster back. Request to the cluster should succeed.
  {
    Upstream::ThreadLocalClusterCommand command = [this]() -> Upstream::ThreadLocalCluster& {
      return cm_.thread_local_cluster_;
    };
    update_callbacks_->onClusterAddOrUpdate(cm_.thread_local_cluster_.info()->name(), command);
  }
  // MurmurHash of "foo" is 9631199822919835226U
  makeSimpleRequest(true, "foo", 9631199822919835226U);

  // Remove a cluster we don't care about. Request to the cluster should succeed.
  update_callbacks_->onClusterRemoval("some_other_cluster");
  // MurmurHash of "foo" is 9631199822919835226U
  makeSimpleRequest(false, "foo", 9631199822919835226U);

  // Update the cluster. This should count as a remove followed by an add. Request to the cluster
  // should succeed.
  EXPECT_CALL(*client_, close());
  {
    Upstream::ThreadLocalClusterCommand command = [this]() -> Upstream::ThreadLocalCluster& {
      return cm_.thread_local_cluster_;
    };
    update_callbacks_->onClusterAddOrUpdate(cm_.thread_local_cluster_.info()->name(), command);
  }
  // MurmurHash of "foo" is 9631199822919835226U
  makeSimpleRequest(true, "foo", 9631199822919835226U);

  // Remove the cluster to make sure we safely destruct with no cluster.
  EXPECT_CALL(*client_, close());
  update_callbacks_->onClusterRemoval("fake_cluster");
}

// ConnPool created when no cluster exists at creation time. Dynamic cluster
// creation and removal work correctly. Username and password are updated with
// dynamic cluster.
TEST_F(RedisConnPoolImplTest, AuthInfoUpdate) {
  InSequence s;

  // Initialize username and password.
  auth_username_ = "testusername";
  auth_password_ = "testpassword";

  setup(false);

  EXPECT_EQ(auth_username_, getAuthUsername());
  EXPECT_EQ(auth_password_, getAuthPassword());

  Common::Redis::RespValueSharedPtr value = std::make_shared<Common::Redis::RespValue>();
  MockPoolCallbacks callbacks;
  Common::Redis::Client::PoolRequest* request =
      conn_pool_->makeRequest("hash_key", value, callbacks, transaction_);
  EXPECT_EQ(nullptr, request);

  // The username and password will be updated to empty when cluster updates
  auth_username_ = "";
  auth_password_ = "";

  // Now add the cluster. Request to the cluster should succeed.
  {
    Upstream::ThreadLocalClusterCommand command = [this]() -> Upstream::ThreadLocalCluster& {
      return cm_.thread_local_cluster_;
    };
    update_callbacks_->onClusterAddOrUpdate(cm_.thread_local_cluster_.info()->name(), command);
  }
  // MurmurHash of "foo" is 9631199822919835226U
  makeSimpleRequest(true, "foo", 9631199822919835226U);

  EXPECT_EQ(auth_username_, getAuthUsername());
  EXPECT_EQ(auth_password_, getAuthPassword());

  // Remove the cluster to make sure we safely destruct with no cluster.
  EXPECT_CALL(*client_, close());
  update_callbacks_->onClusterRemoval("fake_cluster");
}

// This test removes a single host from the ConnPool after learning about 2 hosts from the
// associated load balancer.
TEST_F(RedisConnPoolImplTest, HostRemove) {
  setup();

  MockPoolCallbacks callbacks;
  Common::Redis::RespValueSharedPtr value = std::make_shared<Common::Redis::RespValue>();
  std::shared_ptr<Upstream::MockHost> host1(new Upstream::MockHost());
  std::shared_ptr<Upstream::MockHost> host2(new Upstream::MockHost());
  Common::Redis::Client::MockClient* client1 = new NiceMock<Common::Redis::Client::MockClient>();
  Common::Redis::Client::MockClient* client2 = new NiceMock<Common::Redis::Client::MockClient>();

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillOnce(Return(ByMove(Upstream::HostSelectionResponse{host1})));
  EXPECT_CALL(*this, create_(Eq(host1))).WillOnce(Return(client1));

  Common::Redis::Client::MockPoolRequest active_request1;
  EXPECT_CALL(*host1, address()).WillRepeatedly(Return(test_address_));
  EXPECT_CALL(*client1, makeRequest_(Ref(*value), _)).WillOnce(Return(&active_request1));
  Common::Redis::Client::PoolRequest* request1 =
      conn_pool_->makeRequest("hash_key", value, callbacks, transaction_);
  EXPECT_NE(nullptr, request1);

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillOnce(Return(ByMove(Upstream::HostSelectionResponse{host2})));
  EXPECT_CALL(*this, create_(Eq(host2))).WillOnce(Return(client2));

  Common::Redis::Client::MockPoolRequest active_request2;
  EXPECT_CALL(*host2, address()).WillRepeatedly(Return(test_address_));
  EXPECT_CALL(*client2, makeRequest_(Ref(*value), _)).WillOnce(Return(&active_request2));
  Common::Redis::Client::PoolRequest* request2 =
      conn_pool_->makeRequest("bar", value, callbacks, transaction_);
  EXPECT_NE(nullptr, request2);

  EXPECT_CALL(*client2, close());
  EXPECT_CALL(*host2, address()).WillRepeatedly(Return(test_address_));
  cm_.thread_local_cluster_.cluster_.prioritySet().getMockHostSet(0)->runCallbacks({}, {host2});

  EXPECT_CALL(active_request1, cancel());
  EXPECT_CALL(active_request2, cancel());
  EXPECT_CALL(*client1, close());
  EXPECT_CALL(callbacks, onFailure_()).Times(2);
  tls_.shutdownThread();

  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(host1.get()));
  ASSERT_TRUE(testing::Mock::VerifyAndClearExpectations(host2.get()));
  testing::Mock::AllowLeak(host1.get());
  testing::Mock::AllowLeak(host2.get());
}

// This test removes a host from a ConnPool that was never added in the first place. No errors
// should be encountered.
TEST_F(RedisConnPoolImplTest, HostRemovedNeverAdded) {
  InSequence s;

  setup();

  std::shared_ptr<Upstream::MockHost> host1(new Upstream::MockHost());
  auto host1_test_address = *Network::Utility::resolveUrl("tcp://10.0.0.1:3000");
  EXPECT_CALL(*host1, address()).WillOnce(Return(host1_test_address));
  EXPECT_NO_THROW(cm_.thread_local_cluster_.cluster_.prioritySet().getMockHostSet(0)->runCallbacks(
      {}, {host1}));
  EXPECT_EQ(hostAddressMap().size(), 0);

  tls_.shutdownThread();
}

TEST_F(RedisConnPoolImplTest, DeleteFollowedByClusterUpdateCallback) {
  setup();
  conn_pool_.reset();

  std::shared_ptr<Upstream::Host> host(new Upstream::MockHost());
  cm_.thread_local_cluster_.cluster_.prioritySet().getMockHostSet(0)->runCallbacks({}, {host});
}

TEST_F(RedisConnPoolImplTest, NoHost) {
  InSequence s;

  setup();

  Common::Redis::RespValueSharedPtr value = std::make_shared<Common::Redis::RespValue>();
  MockPoolCallbacks callbacks;
  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillOnce(Return(ByMove(Upstream::HostSelectionResponse{nullptr})));
  Common::Redis::Client::PoolRequest* request =
      conn_pool_->makeRequest("hash_key", value, callbacks, transaction_);
  EXPECT_EQ(nullptr, request);

  tls_.shutdownThread();
}

TEST_F(RedisConnPoolImplTest, RemoteClose) {
  InSequence s;

  setup();

  Common::Redis::RespValueSharedPtr value = std::make_shared<Common::Redis::RespValue>();
  Common::Redis::Client::MockPoolRequest active_request;
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_));
  EXPECT_CALL(*this, create_(_)).WillOnce(Return(client));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
      .WillRepeatedly(Return(test_address_));
  EXPECT_CALL(*client, makeRequest_(Ref(*value), _)).WillOnce(Return(&active_request));
  conn_pool_->makeRequest("hash_key", value, callbacks, transaction_);

  EXPECT_CALL(tls_.dispatcher_, deferredDelete_(_));
  client->runHighWatermarkCallbacks();
  client->runLowWatermarkCallbacks();
  client->raiseEvent(Network::ConnectionEvent::RemoteClose);

  EXPECT_CALL(active_request, cancel());
  EXPECT_CALL(callbacks, onFailure_());
  tls_.shutdownThread();
}

TEST_F(RedisConnPoolImplTest, MakeRequestToHost) {
  Common::Redis::RespValue value;
  Common::Redis::Client::MockPoolRequest active_request1;
  Common::Redis::Client::MockPoolRequest active_request2;
  Common::Redis::Client::MockClientCallbacks callbacks1;
  Common::Redis::Client::MockClientCallbacks callbacks2;
  Common::Redis::Client::MockClient* client1 = new NiceMock<Common::Redis::Client::MockClient>();
  Common::Redis::Client::MockClient* client2 = new NiceMock<Common::Redis::Client::MockClient>();
  Upstream::HostConstSharedPtr host1;
  Upstream::HostConstSharedPtr host2;

  {
    InSequence s;

    setup(false);

    // There is no cluster yet, so makeRequestToHost() should fail.
    EXPECT_EQ(nullptr, conn_pool_->makeRequestToHost("10.0.0.1:3000", value, callbacks1));
    // Add the cluster now.
    {
      Upstream::ThreadLocalClusterCommand command = [this]() -> Upstream::ThreadLocalCluster& {
        return cm_.thread_local_cluster_;
      };
      update_callbacks_->onClusterAddOrUpdate(cm_.thread_local_cluster_.info()->name(), command);
    }

    EXPECT_CALL(*this, create_(_)).WillOnce(DoAll(SaveArg<0>(&host1), Return(client1)));
    EXPECT_CALL(*client1, makeRequest_(Ref(value), Ref(callbacks1)))
        .WillOnce(Return(&active_request1));
    Common::Redis::Client::PoolRequest* request1 =
        conn_pool_->makeRequestToHost("10.0.0.1:3000", value, callbacks1);
    EXPECT_EQ(&active_request1, request1);
    EXPECT_EQ(host1->address()->asString(), "10.0.0.1:3000");

    // IPv6 address returned from Redis server will not have square brackets
    // around it, while Envoy represents Address::Ipv6Instance addresses with square brackets around
    // the address.
    EXPECT_CALL(*this, create_(_)).WillOnce(DoAll(SaveArg<0>(&host2), Return(client2)));
    EXPECT_CALL(*client2, makeRequest_(Ref(value), Ref(callbacks2)))
        .WillOnce(Return(&active_request2));
    Common::Redis::Client::PoolRequest* request2 =
        conn_pool_->makeRequestToHost("2001:470:813B:0:0:0:0:1:3333", value, callbacks2);
    EXPECT_EQ(&active_request2, request2);
    EXPECT_EQ(host2->address()->asString(), "[2001:470:813b::1]:3333");

    // Test with a badly specified host address (no colon, no address, no port).
    EXPECT_EQ(conn_pool_->makeRequestToHost("bad", value, callbacks1), nullptr);
    // Test with a badly specified IPv4 address.
    EXPECT_EQ(conn_pool_->makeRequestToHost("10.0.bad:3000", value, callbacks1), nullptr);
    // Test with a badly specified TCP port.
    EXPECT_EQ(conn_pool_->makeRequestToHost("10.0.0.1:bad", value, callbacks1), nullptr);
    // Test with a TCP port outside of the acceptable range for a 32-bit integer.
    EXPECT_EQ(conn_pool_->makeRequestToHost("10.0.0.1:4294967297", value, callbacks1),
              nullptr); // 2^32 + 1
    // Test with a TCP port outside of the acceptable range for a TCP port (0 .. 65535).
    EXPECT_EQ(conn_pool_->makeRequestToHost("10.0.0.1:65536", value, callbacks1), nullptr);
    // Test with a badly specified IPv6-like address.
    EXPECT_EQ(conn_pool_->makeRequestToHost("bad:ipv6:3000", value, callbacks1), nullptr);
    // Test with a valid IPv6 address and a badly specified TCP port (out of range).
    EXPECT_EQ(conn_pool_->makeRequestToHost("2001:470:813b:::70000", value, callbacks1), nullptr);
  }

  // We cannot guarantee which order close will be called, perform these checks unsequenced
  EXPECT_CALL(*client1, close());
  EXPECT_CALL(*client2, close());
  tls_.shutdownThread();
}

TEST_F(RedisConnPoolImplTest, MakeRequestToHostWithZeroMaxUnknownUpstreamConnectionLimit) {
  InSequence s;

  // Create a ConnPool with a max_upstream_unknown_connections setting of 0.
  setup(true, true, 0);

  Common::Redis::RespValue value;
  Common::Redis::Client::MockClientCallbacks callbacks1;

  // The max_unknown_upstream_connections is set to 0. Request should fail.
  EXPECT_EQ(nullptr, conn_pool_->makeRequestToHost("10.0.0.1:3000", value, callbacks1));
  EXPECT_EQ(maxUpstreamUnknownConnectionsReached().value(), 1);
  tls_.shutdownThread();
}

// This test forces the creation of 2 hosts (one with an IPv4 address, and the other with an IPv6
// address) and pending requests using makeRequestToHost(). After their creation, "new" hosts are
// discovered, and the original hosts are put aside to drain. The test then verifies the drain
// logic.
TEST_F(RedisConnPoolImplTest, HostsAddedAndRemovedWithDraining) {
  setup();

  Common::Redis::RespValue value;
  Common::Redis::Client::MockPoolRequest auth_request1, active_request1;
  Common::Redis::Client::MockPoolRequest auth_request2, active_request2;
  Common::Redis::Client::MockClientCallbacks callbacks1;
  Common::Redis::Client::MockClientCallbacks callbacks2;
  Common::Redis::Client::MockClient* client1 = new NiceMock<Common::Redis::Client::MockClient>();
  Common::Redis::Client::MockClient* client2 = new NiceMock<Common::Redis::Client::MockClient>();
  Upstream::HostConstSharedPtr host1;
  Upstream::HostConstSharedPtr host2;

  EXPECT_CALL(*this, create_(_)).WillOnce(DoAll(SaveArg<0>(&host1), Return(client1)));
  EXPECT_CALL(*client1, makeRequest_(Ref(value), Ref(callbacks1)))
      .WillOnce(Return(&active_request1));
  Common::Redis::Client::PoolRequest* request1 =
      conn_pool_->makeRequestToHost("10.0.0.1:3000", value, callbacks1);
  EXPECT_EQ(&active_request1, request1);
  EXPECT_EQ(host1->address()->asString(), "10.0.0.1:3000");

  // IPv6 address returned from Redis server will not have square brackets
  // around it, while Envoy represents Address::Ipv6Instance addresses with square brackets around
  // the address.
  EXPECT_CALL(*this, create_(_)).WillOnce(DoAll(SaveArg<0>(&host2), Return(client2)));
  EXPECT_CALL(*client2, makeRequest_(Ref(value), Ref(callbacks2)))
      .WillOnce(Return(&active_request2));
  Common::Redis::Client::PoolRequest* request2 =
      conn_pool_->makeRequestToHost("2001:470:813B:0:0:0:0:1:3333", value, callbacks2);
  EXPECT_EQ(&active_request2, request2);
  EXPECT_EQ(host2->address()->asString(), "[2001:470:813b::1]:3333");

  absl::node_hash_map<std::string, Upstream::HostConstSharedPtr>& host_address_map =
      hostAddressMap();
  EXPECT_EQ(host_address_map.size(), 2); // host1 and host2 have been created.
  EXPECT_EQ(host_address_map[host1->address()->asString()], host1);
  EXPECT_EQ(host_address_map[host2->address()->asString()], host2);
  EXPECT_THAT(clientMap(), UnorderedElementsAre(Key(host1), Key(host2)));
  void* host1_active_client = clientMap(host1);
  EXPECT_EQ(createdViaRedirectHosts().size(), 2);
  EXPECT_EQ(clientsToDrain().size(), 0);
  EXPECT_EQ(drainTimer()->enabled(), false);

  std::shared_ptr<Upstream::MockHost> new_host1(new Upstream::MockHost());
  std::shared_ptr<Upstream::MockHost> new_host2(new Upstream::MockHost());
  auto new_host1_test_address = *Network::Utility::resolveUrl("tcp://10.0.0.1:3000");
  auto new_host2_test_address = *Network::Utility::resolveUrl("tcp://[2001:470:813b::1]:3333");
  EXPECT_CALL(*new_host1, address()).WillRepeatedly(Return(new_host1_test_address));
  EXPECT_CALL(*new_host2, address()).WillRepeatedly(Return(new_host2_test_address));
  EXPECT_CALL(*client1, active()).WillOnce(Return(true));
  EXPECT_CALL(*client2, active()).WillOnce(Return(false));
  EXPECT_CALL(*client2, close());

  cm_.thread_local_cluster_.cluster_.prioritySet().getMockHostSet(0)->runCallbacks(
      {new_host1, new_host2}, {});

  host_address_map = hostAddressMap();
  EXPECT_EQ(host_address_map.size(), 2); // new_host1 and new_host2 have been added.
  EXPECT_EQ(host_address_map[new_host1_test_address->asString()], new_host1);
  EXPECT_EQ(host_address_map[new_host2_test_address->asString()], new_host2);
  EXPECT_EQ(clientMap().size(), 0);
  EXPECT_EQ(createdViaRedirectHosts().size(), 0);
  EXPECT_EQ(clientsToDrain().size(), 1); // client2 has already been drained.
  EXPECT_EQ(clientsToDrain().front().get(), host1_active_client); // client1 is still active.
  EXPECT_EQ(drainTimer()->enabled(), true);

  cm_.thread_local_cluster_.cluster_.prioritySet().getMockHostSet(0)->runCallbacks(
      {}, {new_host1, new_host2});

  EXPECT_EQ(host_address_map.size(), 0); // new_host1 and new_host2 have been removed.
  EXPECT_EQ(clientMap().size(), 0);
  EXPECT_EQ(createdViaRedirectHosts().size(), 0);
  EXPECT_EQ(clientsToDrain().size(), 1);
  EXPECT_EQ(clientsToDrain().front().get(), host1_active_client);
  EXPECT_EQ(drainTimer()->enabled(), true);

  EXPECT_CALL(*client1, active()).WillOnce(Return(true));
  drainTimer()->disableTimer();
  drainClients();
  EXPECT_EQ(clientsToDrain().size(), 1); // Nothing happened. client1 is still active.
  EXPECT_EQ(drainTimer()->enabled(), true);

  EXPECT_CALL(*client1, active()).Times(2).WillRepeatedly(Return(false));
  EXPECT_CALL(*client1, close());
  drainTimer()->disableTimer();
  drainClients();
  EXPECT_EQ(clientsToDrain().size(), 0); // client1 has been drained and closed.
  EXPECT_EQ(drainTimer()->enabled(), false);
  EXPECT_EQ(upstreamCxDrained().value(), 1);

  tls_.shutdownThread();
}

// This test creates 2 hosts (one with an IPv4 address, and the other with an IPv6
// address) and pending requests using makeRequestToHost(). After their creation, "new" hosts are
// discovered (added), and the original hosts are put aside to drain. Destructors are then
// called on these not yet drained clients, and the underlying connections should be closed.
TEST_F(RedisConnPoolImplTest, HostsAddedAndEndWithNoDraining) {
  setup();

  Common::Redis::RespValue value;
  Common::Redis::Client::MockPoolRequest auth_request1, active_request1;
  Common::Redis::Client::MockPoolRequest auth_request2, active_request2;
  Common::Redis::Client::MockClientCallbacks callbacks1;
  Common::Redis::Client::MockClientCallbacks callbacks2;
  Common::Redis::Client::MockClient* client1 = new NiceMock<Common::Redis::Client::MockClient>();
  Common::Redis::Client::MockClient* client2 = new NiceMock<Common::Redis::Client::MockClient>();
  Upstream::HostConstSharedPtr host1;
  Upstream::HostConstSharedPtr host2;

  EXPECT_CALL(*this, create_(_)).WillOnce(DoAll(SaveArg<0>(&host1), Return(client1)));
  EXPECT_CALL(*client1, makeRequest_(Ref(value), Ref(callbacks1)))
      .WillOnce(Return(&active_request1));
  Common::Redis::Client::PoolRequest* request1 =
      conn_pool_->makeRequestToHost("10.0.0.1:3000", value, callbacks1);
  EXPECT_EQ(&active_request1, request1);
  EXPECT_EQ(host1->address()->asString(), "10.0.0.1:3000");

  // IPv6 address returned from Redis server will not have square brackets
  // around it, while Envoy represents Address::Ipv6Instance addresses with square brackets around
  // the address.
  EXPECT_CALL(*this, create_(_)).WillOnce(DoAll(SaveArg<0>(&host2), Return(client2)));
  EXPECT_CALL(*client2, makeRequest_(Ref(value), Ref(callbacks2)))
      .WillOnce(Return(&active_request2));
  Common::Redis::Client::PoolRequest* request2 =
      conn_pool_->makeRequestToHost("2001:470:813B:0:0:0:0:1:3333", value, callbacks2);
  EXPECT_EQ(&active_request2, request2);
  EXPECT_EQ(host2->address()->asString(), "[2001:470:813b::1]:3333");

  absl::node_hash_map<std::string, Upstream::HostConstSharedPtr>& host_address_map =
      hostAddressMap();
  EXPECT_EQ(host_address_map.size(), 2); // host1 and host2 have been created.
  EXPECT_EQ(host_address_map[host1->address()->asString()], host1);
  EXPECT_EQ(host_address_map[host2->address()->asString()], host2);
  EXPECT_THAT(clientMap(), UnorderedElementsAre(Key(host1), Key(host2)));
  EXPECT_EQ(createdViaRedirectHosts().size(), 2);
  EXPECT_EQ(clientsToDrain().size(), 0);
  EXPECT_EQ(drainTimer()->enabled(), false);

  std::shared_ptr<Upstream::MockHost> new_host1(new Upstream::MockHost());
  std::shared_ptr<Upstream::MockHost> new_host2(new Upstream::MockHost());
  auto new_host1_test_address = *Network::Utility::resolveUrl("tcp://10.0.0.1:3000");
  auto new_host2_test_address = *Network::Utility::resolveUrl("tcp://[2001:470:813b::1]:3333");
  EXPECT_CALL(*new_host1, address()).WillRepeatedly(Return(new_host1_test_address));
  EXPECT_CALL(*new_host2, address()).WillRepeatedly(Return(new_host2_test_address));
  EXPECT_CALL(*client1, active()).WillOnce(Return(true));
  EXPECT_CALL(*client2, active()).WillOnce(Return(true));

  cm_.thread_local_cluster_.cluster_.prioritySet().getMockHostSet(0)->runCallbacks(
      {new_host1, new_host2}, {});

  host_address_map = hostAddressMap();
  EXPECT_EQ(host_address_map.size(), 2); // new_host1 and new_host2 have been added.
  EXPECT_EQ(host_address_map[new_host1_test_address->asString()], new_host1);
  EXPECT_EQ(host_address_map[new_host2_test_address->asString()], new_host2);
  EXPECT_EQ(clientMap().size(), 0);
  EXPECT_EQ(createdViaRedirectHosts().size(), 0);
  EXPECT_EQ(clientsToDrain().size(), 2); // host1 and host2 have been put aside to drain.
  EXPECT_EQ(drainTimer()->enabled(), true);

  EXPECT_CALL(*client1, close());
  EXPECT_CALL(*client2, close());
  EXPECT_CALL(*client1, active()).WillOnce(Return(true));
  EXPECT_CALL(*client2, active()).WillOnce(Return(true));
  EXPECT_EQ(upstreamCxDrained().value(), 0);

  tls_.shutdownThread();
}

// This test creates 2 hosts (one with an IPv4 address, and the other with an IPv6
// address) and pending requests using makeRequestToHost(). After their creation, "new" hosts are
// discovered (added), and the original hosts are put aside to drain. The cluster is removed and the
// underlying connections should be closed.
TEST_F(RedisConnPoolImplTest, HostsAddedAndEndWithClusterRemoval) {
  setup();

  Common::Redis::RespValue value;
  Common::Redis::Client::MockPoolRequest auth_request1, active_request1;
  Common::Redis::Client::MockPoolRequest auth_request2, active_request2;
  Common::Redis::Client::MockClientCallbacks callbacks1;
  Common::Redis::Client::MockClientCallbacks callbacks2;
  Common::Redis::Client::MockClient* client1 = new NiceMock<Common::Redis::Client::MockClient>();
  Common::Redis::Client::MockClient* client2 = new NiceMock<Common::Redis::Client::MockClient>();
  Upstream::HostConstSharedPtr host1;
  Upstream::HostConstSharedPtr host2;

  EXPECT_CALL(*this, create_(_)).WillOnce(DoAll(SaveArg<0>(&host1), Return(client1)));
  EXPECT_CALL(*client1, makeRequest_(Ref(value), Ref(callbacks1)))
      .WillOnce(Return(&active_request1));
  Common::Redis::Client::PoolRequest* request1 =
      conn_pool_->makeRequestToHost("10.0.0.1:3000", value, callbacks1);
  EXPECT_EQ(&active_request1, request1);
  EXPECT_EQ(host1->address()->asString(), "10.0.0.1:3000");

  // IPv6 address returned from Redis server will not have square brackets
  // around it, while Envoy represents Address::Ipv6Instance addresses with square brackets around
  // the address.
  EXPECT_CALL(*this, create_(_)).WillOnce(DoAll(SaveArg<0>(&host2), Return(client2)));
  EXPECT_CALL(*client2, makeRequest_(Ref(value), Ref(callbacks2)))
      .WillOnce(Return(&active_request2));
  Common::Redis::Client::PoolRequest* request2 =
      conn_pool_->makeRequestToHost("2001:470:813B:0:0:0:0:1:3333", value, callbacks2);
  EXPECT_EQ(&active_request2, request2);
  EXPECT_EQ(host2->address()->asString(), "[2001:470:813b::1]:3333");

  absl::node_hash_map<std::string, Upstream::HostConstSharedPtr>& host_address_map =
      hostAddressMap();
  EXPECT_EQ(host_address_map.size(), 2); // host1 and host2 have been created.
  EXPECT_EQ(host_address_map[host1->address()->asString()], host1);
  EXPECT_EQ(host_address_map[host2->address()->asString()], host2);
  EXPECT_THAT(clientMap(), UnorderedElementsAre(Key(host1), Key(host2)));
  EXPECT_EQ(createdViaRedirectHosts().size(), 2);
  EXPECT_EQ(clientsToDrain().size(), 0);
  EXPECT_EQ(drainTimer()->enabled(), false);

  std::shared_ptr<Upstream::MockHost> new_host1(new Upstream::MockHost());
  std::shared_ptr<Upstream::MockHost> new_host2(new Upstream::MockHost());
  auto new_host1_test_address = *Network::Utility::resolveUrl("tcp://10.0.0.1:3000");
  auto new_host2_test_address = *Network::Utility::resolveUrl("tcp://[2001:470:813b::1]:3333");
  EXPECT_CALL(*new_host1, address()).WillRepeatedly(Return(new_host1_test_address));
  EXPECT_CALL(*new_host2, address()).WillRepeatedly(Return(new_host2_test_address));
  EXPECT_CALL(*client1, active()).WillOnce(Return(true));
  EXPECT_CALL(*client2, active()).WillOnce(Return(true));

  cm_.thread_local_cluster_.cluster_.prioritySet().getMockHostSet(0)->runCallbacks(
      {new_host1, new_host2}, {});

  host_address_map = hostAddressMap();
  EXPECT_EQ(host_address_map.size(), 2); // new_host1 and new_host2 have been added.
  EXPECT_EQ(host_address_map[new_host1_test_address->asString()], new_host1);
  EXPECT_EQ(host_address_map[new_host2_test_address->asString()], new_host2);
  EXPECT_EQ(clientMap().size(), 0);
  EXPECT_EQ(createdViaRedirectHosts().size(), 0);
  EXPECT_EQ(clientsToDrain().size(), 2); // host1 and host2 have been put aside to drain.
  EXPECT_EQ(drainTimer()->enabled(), true);

  EXPECT_CALL(*client1, close());
  EXPECT_CALL(*client2, close());
  EXPECT_CALL(*client1, active()).WillOnce(Return(true));
  EXPECT_CALL(*client2, active()).WillOnce(Return(true));
  update_callbacks_->onClusterRemoval("fake_cluster");

  EXPECT_EQ(hostAddressMap().size(), 0);
  EXPECT_EQ(clientMap().size(), 0);
  EXPECT_EQ(clientsToDrain().size(), 0);
  EXPECT_EQ(upstreamCxDrained().value(), 0);

  tls_.shutdownThread();
}

TEST_F(RedisConnPoolImplTest, MakeRequestToRedisCluster) {

  envoy::config::cluster::v3::Cluster::CustomClusterType cluster_type;
  cluster_type.set_name("envoy.clusters.redis");

  EXPECT_CALL(*cm_.thread_local_cluster_.cluster_.info_, clusterType())
      .WillOnce(Return(
          makeOptRef<const envoy::config::cluster::v3::Cluster::CustomClusterType>(cluster_type)));

  setup();

  makeSimpleRequest(true, "foo", 44950);

  makeSimpleRequest(false, "bar", 37829);

  EXPECT_CALL(*client_, close());
  tls_.shutdownThread();
};

TEST_F(RedisConnPoolImplTest, MakeRequestToRedisClusterHashtag) {

  envoy::config::cluster::v3::Cluster::CustomClusterType cluster_type;
  cluster_type.set_name("envoy.clusters.redis");

  EXPECT_CALL(*cm_.thread_local_cluster_.cluster_.info_, clusterType())
      .WillOnce(Return(
          makeOptRef<const envoy::config::cluster::v3::Cluster::CustomClusterType>(cluster_type)));

  setup();

  makeSimpleRequest(true, "{foo}bar", 44950);

  makeSimpleRequest(false, "foo{bar}", 37829);

  EXPECT_CALL(*client_, close());
  tls_.shutdownThread();
};

TEST_F(RedisConnPoolImplTest, MovedRedirectionSuccess) {
  InSequence s;

  setup();

  Common::Redis::RespValueSharedPtr request_value = std::make_shared<Common::Redis::RespValue>();
  Common::Redis::Client::MockPoolRequest active_request;
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();
  makeRequest(client, request_value, callbacks, active_request);

  Common::Redis::Client::MockPoolRequest active_request2;
  Common::Redis::Client::MockClient* client2 = new NiceMock<Common::Redis::Client::MockClient>();
  Upstream::HostConstSharedPtr host1;

  Common::Redis::RespValuePtr moved_response{new Common::Redis::RespValue()};
  moved_response->type(Common::Redis::RespType::Error);
  moved_response->asString() = "MOVED 1111 10.1.2.3:4000";

  EXPECT_CALL(*this, create_(_)).WillOnce(DoAll(SaveArg<0>(&host1), Return(client2)));
  EXPECT_CALL(*client2, makeRequest_(Ref(*request_value), _)).WillOnce(Return(&active_request2));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, cluster());
  client->client_callbacks_.back()->onRedirection(std::move(moved_response), "10.1.2.3:4000",
                                                  false);
  EXPECT_EQ(host1->address()->asString(), "10.1.2.3:4000");
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.lb_.host_->cluster_.stats_store_
                     .counter("upstream_internal_redirect_succeeded_total")
                     .value());

  respond(callbacks, client2);

  EXPECT_CALL(*client, close());
  tls_.shutdownThread();
}

TEST_F(RedisConnPoolImplTest, MovedRedirectionSuccessWithDNSEntryCached) {
  InSequence s;

  auto dns_cache = std::make_shared<Extensions::Common::DynamicForwardProxy::MockDnsCache>();
  setup(true, true, 100, dns_cache);

  Common::Redis::RespValueSharedPtr request_value = std::make_shared<Common::Redis::RespValue>();
  Common::Redis::Client::MockPoolRequest active_request;
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();
  makeRequest(client, request_value, callbacks, active_request);

  Common::Redis::Client::MockPoolRequest active_request2;
  Common::Redis::Client::MockClient* client2 = new NiceMock<Common::Redis::Client::MockClient>();
  Upstream::HostConstSharedPtr host1;

  Common::Redis::RespValuePtr moved_response{new Common::Redis::RespValue()};
  moved_response->type(Common::Redis::RespType::Error);
  moved_response->asString() = "MOVED 1111 foo:6379";

  // DNS entry is cached.
  auto host_info = std::make_shared<Extensions::Common::DynamicForwardProxy::MockDnsHostInfo>();
  host_info->address_ = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 6379);
  EXPECT_CALL(*dns_cache, loadDnsCacheEntry_(Eq("foo:6379"), 6379, false, _))
      .WillOnce([&](absl::string_view, uint16_t, bool,
                    Extensions::Common::DynamicForwardProxy::DnsCache::
                        LoadDnsCacheEntryCallbacks&) {
        return Extensions::Common::DynamicForwardProxy::MockDnsCache::MockLoadDnsCacheEntryResult{
            Extensions::Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryStatus::InCache,
            nullptr, host_info};
      });
  EXPECT_CALL(*host_info, address()).Times(2);

  EXPECT_CALL(*this, create_(_)).WillOnce(DoAll(SaveArg<0>(&host1), Return(client2)));
  EXPECT_CALL(*client2, makeRequest_(Ref(*request_value), _)).WillOnce(Return(&active_request2));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, cluster());

  client->client_callbacks_.back()->onRedirection(std::move(moved_response), "foo:6379", false);
  EXPECT_EQ(host1->address()->asString(), "1.2.3.4:6379");
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.lb_.host_->cluster_.stats_store_
                     .counter("upstream_internal_redirect_succeeded_total")
                     .value());

  respond(callbacks, client2);

  EXPECT_CALL(*client, close());
  tls_.shutdownThread();
}

TEST_F(RedisConnPoolImplTest, MovedRedirectionFailedWithDNSOverflow) {
  InSequence s;

  auto dns_cache = std::make_shared<Extensions::Common::DynamicForwardProxy::MockDnsCache>();
  setup(true, true, 100, dns_cache);

  Common::Redis::RespValueSharedPtr request_value = std::make_shared<Common::Redis::RespValue>();
  Common::Redis::Client::MockPoolRequest active_request;
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();
  makeRequest(client, request_value, callbacks, active_request);

  Common::Redis::RespValuePtr moved_response{new Common::Redis::RespValue()};
  moved_response->type(Common::Redis::RespType::Error);
  moved_response->asString() = "MOVED 1111 foo:6379";

  // DNS lookup cannot be performed.
  EXPECT_CALL(*dns_cache, loadDnsCacheEntry_(Eq("foo:6379"), 6379, false, _))
      .WillOnce([&](absl::string_view, uint16_t, bool,
                    Extensions::Common::DynamicForwardProxy::DnsCache::
                        LoadDnsCacheEntryCallbacks&) {
        return Extensions::Common::DynamicForwardProxy::MockDnsCache::MockLoadDnsCacheEntryResult{
            Extensions::Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryStatus::Overflow,
            nullptr, std::nullopt};
      });

  EXPECT_CALL(callbacks, onResponse_(_));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, cluster());

  client->client_callbacks_.back()->onRedirection(std::move(moved_response), "foo:6379", false);

  EXPECT_EQ(1UL, cm_.thread_local_cluster_.lb_.host_->cluster_.stats_store_
                     .counter("upstream_internal_redirect_failed_total")
                     .value());

  EXPECT_CALL(*client, close());
  tls_.shutdownThread();
}

TEST_F(RedisConnPoolImplTest, MovedRedirectionSuccessWithDNSEntryViaCallback) {
  InSequence s;

  auto dns_cache = std::make_shared<Extensions::Common::DynamicForwardProxy::MockDnsCache>();
  setup(true, true, 100, dns_cache);

  Common::Redis::RespValueSharedPtr request_value = std::make_shared<Common::Redis::RespValue>();
  Common::Redis::Client::MockPoolRequest active_request;
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();
  makeRequest(client, request_value, callbacks, active_request);

  Common::Redis::Client::MockPoolRequest active_request2;
  Common::Redis::Client::MockClient* client2 = new NiceMock<Common::Redis::Client::MockClient>();
  Upstream::HostConstSharedPtr host1;

  Common::Redis::RespValuePtr moved_response{new Common::Redis::RespValue()};
  moved_response->type(Common::Redis::RespType::Error);
  moved_response->asString() = "MOVED 1111 foo:6379";

  // DNS entry is not cached.
  Extensions::Common::DynamicForwardProxy::MockLoadDnsCacheEntryHandle* handle =
      new Extensions::Common::DynamicForwardProxy::MockLoadDnsCacheEntryHandle();
  OptRef<Extensions::Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryCallbacks>
      saved_callbacks;

  EXPECT_CALL(*dns_cache, loadDnsCacheEntry_(Eq("foo:6379"), 6379, false, _))
      .WillOnce([&](absl::string_view, uint16_t, bool,
                    Extensions::Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryCallbacks&
                        callbacks) {
        saved_callbacks = callbacks;
        return Extensions::Common::DynamicForwardProxy::MockDnsCache::MockLoadDnsCacheEntryResult{
            Extensions::Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryStatus::Loading,
            handle, std::nullopt};
      });

  client->client_callbacks_.back()->onRedirection(std::move(moved_response), "foo:6379", false);

  EXPECT_CALL(*handle, onDestroy());

  auto host_info = std::make_shared<Extensions::Common::DynamicForwardProxy::MockDnsHostInfo>();
  host_info->address_ = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 6379);
  EXPECT_CALL(*host_info, address()).Times(2);

  EXPECT_CALL(*this, create_(_)).WillOnce(DoAll(SaveArg<0>(&host1), Return(client2)));
  EXPECT_CALL(*client2, makeRequest_(Ref(*request_value), _)).WillOnce(Return(&active_request2));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, cluster());

  saved_callbacks->onLoadDnsCacheComplete(host_info);

  EXPECT_EQ(host1->address()->asString(), "1.2.3.4:6379");
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.lb_.host_->cluster_.stats_store_
                     .counter("upstream_internal_redirect_succeeded_total")
                     .value());

  respond(callbacks, client2);

  EXPECT_CALL(*client, close());
  tls_.shutdownThread();
}

TEST_F(RedisConnPoolImplTest, MovedRedirectionFailedWithDNSEntryViaCallback) {
  InSequence s;

  auto dns_cache = std::make_shared<Extensions::Common::DynamicForwardProxy::MockDnsCache>();
  setup(true, true, 100, dns_cache);

  Common::Redis::RespValueSharedPtr request_value = std::make_shared<Common::Redis::RespValue>();
  Common::Redis::Client::MockPoolRequest active_request;
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();
  makeRequest(client, request_value, callbacks, active_request);

  Common::Redis::Client::MockPoolRequest active_request2;
  Upstream::HostConstSharedPtr host1;

  Common::Redis::RespValuePtr moved_response{new Common::Redis::RespValue()};
  moved_response->type(Common::Redis::RespType::Error);
  moved_response->asString() = "MOVED 1111 foo:6379";

  // DNS entry is not cached.
  Extensions::Common::DynamicForwardProxy::MockLoadDnsCacheEntryHandle* handle =
      new Extensions::Common::DynamicForwardProxy::MockLoadDnsCacheEntryHandle();
  OptRef<Extensions::Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryCallbacks>
      saved_callbacks;

  EXPECT_CALL(*dns_cache, loadDnsCacheEntry_(Eq("foo:6379"), 6379, false, _))
      .WillOnce([&](absl::string_view, uint16_t, bool,
                    Extensions::Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryCallbacks&
                        callbacks) {
        saved_callbacks = callbacks;
        return Extensions::Common::DynamicForwardProxy::MockDnsCache::MockLoadDnsCacheEntryResult{
            Extensions::Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryStatus::Loading,
            handle, std::nullopt};
      });

  client->client_callbacks_.back()->onRedirection(std::move(moved_response), "foo:6379", false);

  EXPECT_CALL(*handle, onDestroy());
  EXPECT_CALL(callbacks, onResponse_(_));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, cluster());

  saved_callbacks->onLoadDnsCacheComplete(nullptr);

  EXPECT_EQ(1UL, cm_.thread_local_cluster_.lb_.host_->cluster_.stats_store_
                     .counter("upstream_internal_redirect_failed_total")
                     .value());

  EXPECT_CALL(*client, close());
  tls_.shutdownThread();
}

// Stands in for the request that ClientImpl::makeRequest() returns. ClientImpl::onRespValue() pops
// (and so frees) that request before it passes a MOVED or ASK reply to onRedirection(), so the
// tests below free it at the same point. The pool must not use it after onRedirection().
class ClientRequestReleasedOnReply : public Common::Redis::Client::PoolRequest {
public:
  void cancel() override { canceled_ = true; }

  bool canceled_{false};
};

// When a request is cancelled (e.g. because the downstream connection closed) while the DNS lookup
// of its redirection target is in progress, the pool cancels the lookup and does not call back.
TEST_F(RedisConnPoolImplTest, CancelDuringRedirectionDnsLookupCancelsLookup) {
  auto dns_cache = std::make_shared<Extensions::Common::DynamicForwardProxy::MockDnsCache>();
  setup(true, true, 100, dns_cache);

  Common::Redis::RespValueSharedPtr request_value = std::make_shared<Common::Redis::RespValue>();
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();
  auto client_request = std::make_unique<ClientRequestReleasedOnReply>();
  Common::Redis::Client::PoolRequest* request =
      makeRequestWithClientRequest(client, request_value, callbacks, client_request.get());

  // The redirection target is not in the DNS cache yet.
  auto* handle = new Extensions::Common::DynamicForwardProxy::MockLoadDnsCacheEntryHandle();
  OptRef<Extensions::Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryCallbacks>
      dns_callbacks;
  expectDnsLookupLoading(*dns_cache, "foo:6379", handle, dns_callbacks);
  client_request.reset();
  client->client_callbacks_.back()->onRedirection(movedResponse("foo:6379"), "foo:6379", false);

  bool handle_destroyed = false;
  EXPECT_CALL(*handle, onDestroy()).WillOnce([&handle_destroyed]() { handle_destroyed = true; });
  EXPECT_CALL(callbacks, onResponse_(_)).Times(0);
  EXPECT_CALL(callbacks, onFailure_()).Times(0);
  request->cancel();
  EXPECT_TRUE(handle_destroyed);
  EXPECT_EQ(0, threadLocalPool().pending_requests_.size());

  // The DNS cache only calls back through a load handle that is still alive.
  if (!handle_destroyed) {
    dns_callbacks->onLoadDnsCacheComplete(nullptr);
  }

  EXPECT_CALL(*client, close());
  tls_.shutdownThread();
}

// When the pool is torn down while the DNS lookup of a request's redirection target is in
// progress, the pool cancels the lookup and fails the request, which can no longer complete.
TEST_F(RedisConnPoolImplTest, ShutdownDuringRedirectionDnsLookupFailsRequest) {
  auto dns_cache = std::make_shared<Extensions::Common::DynamicForwardProxy::MockDnsCache>();
  setup(true, true, 100, dns_cache);

  Common::Redis::RespValueSharedPtr request_value = std::make_shared<Common::Redis::RespValue>();
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();
  auto client_request = std::make_unique<ClientRequestReleasedOnReply>();
  makeRequestWithClientRequest(client, request_value, callbacks, client_request.get());

  // The redirection target is not in the DNS cache yet.
  auto* handle = new Extensions::Common::DynamicForwardProxy::MockLoadDnsCacheEntryHandle();
  OptRef<Extensions::Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryCallbacks>
      dns_callbacks;
  expectDnsLookupLoading(*dns_cache, "foo:6379", handle, dns_callbacks);
  client_request.reset();
  client->client_callbacks_.back()->onRedirection(movedResponse("foo:6379"), "foo:6379", false);

  EXPECT_CALL(*handle, onDestroy());
  EXPECT_CALL(callbacks, onFailure_());
  EXPECT_CALL(*client, close());
  tls_.shutdownThread();
}

// A request that is cancelled while the DNS lookup of its redirection target is in progress is
// not answered when the lookup completes, also while an earlier request that is still outstanding
// keeps it in the pool. The request's callbacks may be gone by then.
TEST_F(RedisConnPoolImplTest, CancelledRequestIsNotAnsweredWhenRedirectionDnsLookupCompletes) {
  auto dns_cache = std::make_shared<Extensions::Common::DynamicForwardProxy::MockDnsCache>();
  setup(true, true, 100, dns_cache);

  // Request A is sent to the load balancer's host and stays outstanding.
  Common::Redis::RespValueSharedPtr value_a = std::make_shared<Common::Redis::RespValue>();
  Common::Redis::Client::MockPoolRequest client_request_a;
  MockPoolCallbacks callbacks_a;
  Common::Redis::Client::MockClient* client_a = new NiceMock<Common::Redis::Client::MockClient>();
  makeRequestWithClientRequest(client_a, value_a, callbacks_a, &client_request_a);

  // Request B is sent to another host, over its own connection, so B's reply can arrive before
  // A's. B's callbacks belong to the downstream request, which is freed once B is cancelled.
  // Unlike the real client (see ClientRequestReleasedOnReply), B's client request is kept alive
  // here, so that this test only covers what the pool does after the cancel.
  auto host_b = std::make_shared<NiceMock<Upstream::MockHost>>();
  ON_CALL(*host_b, address())
      .WillByDefault(Return(*Network::Utility::resolveUrl("tcp://127.0.0.1:3001")));
  Common::Redis::RespValueSharedPtr value_b = std::make_shared<Common::Redis::RespValue>();
  Common::Redis::Client::MockPoolRequest client_request_b;
  EXPECT_CALL(client_request_b, cancel()).Times(AnyNumber());
  auto callbacks_b = std::make_unique<MockPoolCallbacks>();
  Common::Redis::Client::MockClient* client_b = new NiceMock<Common::Redis::Client::MockClient>();
  Common::Redis::Client::PoolRequest* request_b = makeRequestWithClientRequest(
      client_b, value_b, *callbacks_b, &client_request_b, true, host_b);

  // B's redirection target is not in the DNS cache yet.
  auto* handle_b = new Extensions::Common::DynamicForwardProxy::MockLoadDnsCacheEntryHandle();
  OptRef<Extensions::Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryCallbacks>
      dns_callbacks_b;
  expectDnsLookupLoading(*dns_cache, "foo:6379", handle_b, dns_callbacks_b);
  client_b->client_callbacks_.back()->onRedirection(movedResponse("foo:6379"), "foo:6379", false);

  // The downstream cancels B and frees B's callbacks.
  bool handle_b_destroyed = false;
  EXPECT_CALL(*handle_b, onDestroy()).WillOnce([&handle_b_destroyed]() {
    handle_b_destroyed = true;
  });
  request_b->cancel();
  callbacks_b.reset();
  EXPECT_TRUE(handle_b_destroyed);

  // The DNS cache only calls back through a load handle that is still alive. A failed lookup
  // makes the pool answer B at once.
  if (!handle_b_destroyed) {
    dns_callbacks_b->onLoadDnsCacheComplete(nullptr);
  }

  // A's reply still reaches A, and no request is left in the pool.
  respond(callbacks_a, client_a);

  EXPECT_CALL(*client_a, close());
  EXPECT_CALL(*client_b, close());
  tls_.shutdownThread();
}

// A request that waits for the DNS lookup of its redirection target stays outstanding while a
// later request completes, and is redirected once the lookup completes.
TEST_F(RedisConnPoolImplTest, RequestWaitingForRedirectionDnsLookupStaysPending) {
  auto dns_cache = std::make_shared<Extensions::Common::DynamicForwardProxy::MockDnsCache>();
  setup(true, true, 100, dns_cache);

  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();
  Common::Redis::RespValueSharedPtr value_a = std::make_shared<Common::Redis::RespValue>();
  MockPoolCallbacks callbacks_a;
  auto client_request_a = std::make_unique<ClientRequestReleasedOnReply>();
  makeRequestWithClientRequest(client, value_a, callbacks_a, client_request_a.get());

  // Request B is sent after A over the same connection.
  Common::Redis::RespValueSharedPtr value_b = std::make_shared<Common::Redis::RespValue>();
  MockPoolCallbacks callbacks_b;
  Common::Redis::Client::MockPoolRequest client_request_b;
  makeRequestWithClientRequest(client, value_b, callbacks_b, &client_request_b, false);

  // A's reply redirects A to a host that is not in the DNS cache yet.
  auto* handle_a = new Extensions::Common::DynamicForwardProxy::MockLoadDnsCacheEntryHandle();
  OptRef<Extensions::Common::DynamicForwardProxy::DnsCache::LoadDnsCacheEntryCallbacks>
      dns_callbacks_a;
  expectDnsLookupLoading(*dns_cache, "foo:6379", handle_a, dns_callbacks_a);
  client_request_a.reset();
  client->client_callbacks_.front()->onRedirection(movedResponse("foo:6379"), "foo:6379", false);

  // B's reply arrives while A waits for the lookup. A is neither failed nor dropped.
  bool handle_a_destroyed = false;
  EXPECT_CALL(*handle_a, onDestroy()).WillOnce([&handle_a_destroyed]() {
    handle_a_destroyed = true;
  });
  EXPECT_CALL(callbacks_b, onResponse_(_));
  client->client_callbacks_.back()->onResponse(std::make_unique<Common::Redis::RespValue>());
  EXPECT_FALSE(handle_a_destroyed);

  // The lookup completes and A is sent to the resolved address. A's reply reaches A.
  auto host_info = std::make_shared<Extensions::Common::DynamicForwardProxy::MockDnsHostInfo>();
  host_info->address_ = Network::Utility::parseInternetAddressNoThrow("1.2.3.4", 6379);
  EXPECT_CALL(*host_info, address()).Times(2);
  Common::Redis::Client::MockPoolRequest client_request_a2;
  Common::Redis::Client::MockClient* client2 = new NiceMock<Common::Redis::Client::MockClient>();
  Upstream::HostConstSharedPtr host2;
  EXPECT_CALL(*this, create_(_)).WillOnce(DoAll(SaveArg<0>(&host2), Return(client2)));
  EXPECT_CALL(*client2, makeRequest_(Ref(*value_a), _)).WillOnce(Return(&client_request_a2));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, cluster());
  dns_callbacks_a->onLoadDnsCacheComplete(host_info);
  EXPECT_TRUE(handle_a_destroyed);
  EXPECT_EQ(host2->address()->asString(), "1.2.3.4:6379");

  respond(callbacks_a, client2);

  EXPECT_CALL(*client, close());
  EXPECT_CALL(*client2, close());
  tls_.shutdownThread();
}

TEST_F(RedisConnPoolImplTest, MovedRedirectionFailure) {
  InSequence s;

  setup();

  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();

  // Test with a badly specified host address (no colon, no address, no port).
  verifyInvalidMoveResponse(client, "bad", true);

  // Test with a badly specified IPv4 address.
  verifyInvalidMoveResponse(client, "10.0.bad:3000", false);

  // Test with a badly specified TCP port.
  verifyInvalidMoveResponse(client, "10.0.bad:3000", false);

  // Test with a TCP port outside of the acceptable range for a 32-bit integer.
  verifyInvalidMoveResponse(client, "10.0.0.1:4294967297", false); // 2^32 + 1

  // Test with a TCP port outside of the acceptable range for a TCP port (0 .. 65535).
  verifyInvalidMoveResponse(client, "10.0.0.1:65536", false);

  // Test with a badly specified IPv6-like address.
  verifyInvalidMoveResponse(client, "bad:ipv6:3000", false);

  // Test with a valid IPv6 address and a badly specified TCP port (out of range).
  verifyInvalidMoveResponse(client, "2001:470:813b:::70000", false);

  // Test an upstream error preventing the request from being sent.
  MockPoolCallbacks callbacks;
  Common::Redis::RespValueSharedPtr request3 = std::make_shared<Common::Redis::RespValue>();
  Common::Redis::Client::MockPoolRequest active_request3;
  Common::Redis::Client::MockClient* client2 = new NiceMock<Common::Redis::Client::MockClient>();
  Upstream::HostConstSharedPtr host1;
  makeRequest(client, request3, callbacks, active_request3, false);
  Common::Redis::RespValuePtr moved_response3{new Common::Redis::RespValue()};
  moved_response3->type(Common::Redis::RespType::Error);
  moved_response3->asString() = "MOVED 1111 10.1.2.3:4000";
  EXPECT_CALL(*this, create_(_)).WillOnce(DoAll(SaveArg<0>(&host1), Return(client2)));
  EXPECT_CALL(*client2, makeRequest_(Ref(*request3), _)).WillOnce(Return(nullptr));
  EXPECT_CALL(callbacks, onResponse_(Ref(moved_response3)));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, cluster());
  client->client_callbacks_.back()->onRedirection(std::move(moved_response3), "10.1.2.3:4000",
                                                  false);
  EXPECT_EQ(host1->address()->asString(), "10.1.2.3:4000");

  EXPECT_CALL(*client, close());
  tls_.shutdownThread();
}

TEST_F(RedisConnPoolImplTest, AskRedirectionSuccess) {
  InSequence s;

  setup();

  Common::Redis::RespValueSharedPtr request_value = std::make_shared<Common::Redis::RespValue>();
  Common::Redis::Client::MockPoolRequest active_request;
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();
  makeRequest(client, request_value, callbacks, active_request);

  Common::Redis::Client::MockPoolRequest ask_request, active_request2;
  Common::Redis::Client::MockClient* client2 = new NiceMock<Common::Redis::Client::MockClient>();
  Upstream::HostConstSharedPtr host1;

  Common::Redis::RespValuePtr ask_response{new Common::Redis::RespValue()};
  ask_response->type(Common::Redis::RespType::Error);
  ask_response->asString() = "ASK 1111 10.1.2.3:4000";
  EXPECT_CALL(*this, create_(_)).WillOnce(DoAll(SaveArg<0>(&host1), Return(client2)));
  // Verify that the request has been properly prepended with an "asking" command.
  EXPECT_CALL(*client2, makeRequest_(Ref(Common::Redis::Utility::AskingRequest::instance()), _))
      .WillOnce(Return(&ask_request));
  EXPECT_CALL(*client2, makeRequest_(Ref(*request_value), _)).WillOnce(Return(&active_request2));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, cluster());
  client->client_callbacks_.back()->onRedirection(std::move(ask_response), "10.1.2.3:4000", true);
  EXPECT_EQ(host1->address()->asString(), "10.1.2.3:4000");
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.lb_.host_->cluster_.stats_store_
                     .counter("upstream_internal_redirect_succeeded_total")
                     .value());

  respond(callbacks, client2);

  EXPECT_CALL(*client, close());
  tls_.shutdownThread();
}

TEST_F(RedisConnPoolImplTest, AskRedirectionFailure) {
  InSequence s;

  setup();

  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();

  // Test an upstream error from trying to send an "asking" command upstream.
  Common::Redis::Client::MockPoolRequest active_request3;
  Common::Redis::RespValueSharedPtr request3 = std::make_shared<Common::Redis::RespValue>();
  Common::Redis::Client::MockClient* client2 = new NiceMock<Common::Redis::Client::MockClient>();
  Upstream::HostConstSharedPtr host1;
  makeRequest(client, request3, callbacks, active_request3);
  Common::Redis::RespValuePtr ask_response3{new Common::Redis::RespValue()};
  ask_response3->type(Common::Redis::RespType::Error);
  ask_response3->asString() = "ASK 1111 10.1.2.3:4000";
  EXPECT_CALL(*this, create_(_)).WillOnce(DoAll(SaveArg<0>(&host1), Return(client2)));
  EXPECT_CALL(*client2, makeRequest_(Ref(Common::Redis::Utility::AskingRequest::instance()), _))
      .WillOnce(Return(nullptr));
  EXPECT_CALL(callbacks, onResponse_(Ref(ask_response3)));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, cluster());
  client->client_callbacks_.back()->onRedirection(std::move(ask_response3), "10.1.2.3:4000", true);
  EXPECT_EQ(host1->address()->asString(), "10.1.2.3:4000");
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.lb_.host_->cluster_.stats_store_
                     .counter("upstream_internal_redirect_failed_total")
                     .value());

  // Test an upstream error from trying to send the original request after the "asking" command is
  // sent successfully.
  Common::Redis::Client::MockPoolRequest active_request4, active_request5;
  Common::Redis::RespValueSharedPtr request4 = std::make_shared<Common::Redis::RespValue>();
  makeRequest(client, request4, callbacks, active_request4, false);
  Common::Redis::RespValuePtr ask_response4{new Common::Redis::RespValue()};
  ask_response4->type(Common::Redis::RespType::Error);
  ask_response4->asString() = "ASK 1111 10.1.2.3:4000";
  EXPECT_CALL(*client2, makeRequest_(Ref(Common::Redis::Utility::AskingRequest::instance()), _))
      .WillOnce(Return(&active_request5));
  EXPECT_CALL(*client2, makeRequest_(Ref(*request4), _)).WillOnce(Return(nullptr));
  EXPECT_CALL(callbacks, onResponse_(Ref(ask_response4)));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, cluster());
  client->client_callbacks_.back()->onRedirection(std::move(ask_response4), "10.1.2.3:4000", true);
  EXPECT_EQ(2UL, cm_.thread_local_cluster_.lb_.host_->cluster_.stats_store_
                     .counter("upstream_internal_redirect_failed_total")
                     .value());

  EXPECT_CALL(*client, close());
  tls_.shutdownThread();
}

TEST_F(RedisConnPoolImplTest, MakeRequestAndRedirectFollowedByDelete) {
  cm_.initializeThreadLocalClusters({"fake_cluster"});
  tls_.defer_delete_ = true;
  cluster_refresh_manager_ =
      std::make_shared<NiceMock<Extensions::Common::Redis::MockClusterRefreshManager>>();
  auto redis_command_stats =
      Common::Redis::RedisCommandStats::createRedisCommandStats(store_.symbolTable());
  conn_pool_ = std::make_shared<InstanceImpl>(
      cluster_name_, cm_, *this, tls_,
      Common::Redis::Client::createConnPoolSettings(20, true, true, 100, read_policy_), api_,
      store_.rootScope(), redis_command_stats, cluster_refresh_manager_, nullptr, std::nullopt,
      std::nullopt, /*local_zone=*/"", Common::Redis::RespProtocolVersion::Resp2);
  conn_pool_->init();

  auto& local_pool = threadLocalPool();
  conn_pool_.reset();

  // Request
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();
  Common::Redis::RespValueSharedPtr value = std::make_shared<Common::Redis::RespValue>();
  Common::Redis::Client::MockPoolRequest active_request;
  MockPoolCallbacks callbacks;
  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillOnce([&](Upstream::LoadBalancerContext* context) -> Upstream::HostConstSharedPtr {
        EXPECT_EQ(context->computeHashKey().value(), MurmurHash::murmurHash2("hash_key"));
        EXPECT_EQ(context->metadataMatchCriteria(), nullptr);
        EXPECT_EQ(context->downstreamConnection(), nullptr);
        return this->cm_.thread_local_cluster_.lb_.host_;
      });
  EXPECT_CALL(*this, create_(_)).WillOnce(Return(client));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
      .WillRepeatedly(Return(this->test_address_));
  EXPECT_CALL(*client, makeRequest_(Ref(*value), _)).WillOnce(Return(&active_request));
  EXPECT_NE(nullptr, local_pool.makeRequest("hash_key", value, callbacks, transaction_));

  // Move redirection.
  Common::Redis::Client::MockPoolRequest active_request2;
  Common::Redis::Client::MockClient* client2 = new NiceMock<Common::Redis::Client::MockClient>();
  Upstream::HostConstSharedPtr host1;
  Common::Redis::RespValuePtr moved_response{new Common::Redis::RespValue()};
  moved_response->type(Common::Redis::RespType::Error);
  moved_response->asString() = "MOVED 1111 10.1.2.3:4000";

  EXPECT_CALL(*this, create_(_)).WillOnce(DoAll(SaveArg<0>(&host1), Return(client2)));
  EXPECT_CALL(*client2, makeRequest_(Ref(*value), _)).WillOnce(Return(&active_request2));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, cluster());
  client->client_callbacks_.back()->onRedirection(std::move(moved_response), "10.1.2.3:4000",
                                                  false);
  EXPECT_EQ(host1->address()->asString(), "10.1.2.3:4000");
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.lb_.host_->cluster_.stats_store_
                     .counter("upstream_internal_redirect_succeeded_total")
                     .value());
  EXPECT_CALL(callbacks, onResponse_(_));
  client2->client_callbacks_.back()->onResponse(std::make_unique<Common::Redis::RespValue>());

  EXPECT_CALL(*client, close());
  tls_.shutdownThread();
}

// Plumbing pin (normal request path): the filter-level RESP version handed to InstanceImpl's
// ctor must flow through ThreadLocalPool::upstream_protocol_version_ into
// client_factory_.create() so ClientImpl can drive the RESP3 init pipeline. The test exercises
// the full propagation — ctor → ThreadLocalPool → factory.create — rather than poking the TLS
// pool's protocol field directly. Client-side HELLO 3 callback contracts (success, failure,
// redirection) live in client_impl_test.cc; the conn pool's only obligation is forwarding.
TEST_F(RedisConnPoolImplTest, ClientFactoryReceivesResp3OnNormalRequestPath) {
  InSequence s;
  setup(/*cluster_exists=*/true, /*hashtagging=*/true, /*max_unknown_conns=*/100,
        /*dns_cache=*/nullptr, /*redis_cx_rate_limit_per_sec=*/100,
        Common::Redis::RespProtocolVersion::Resp3);

  Common::Redis::RespValueSharedPtr value = std::make_shared<Common::Redis::RespValue>();
  Common::Redis::Client::MockPoolRequest active_request;
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillOnce(Return(Upstream::HostSelectionResponse{cm_.thread_local_cluster_.lb_.host_}));
  EXPECT_CALL(*this, create_(_)).WillOnce(Return(client));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
      .WillRepeatedly(Return(test_address_));
  EXPECT_CALL(*client, makeRequest_(Ref(*value), _)).WillOnce(Return(&active_request));
  Common::Redis::Client::PoolRequest* request =
      conn_pool_->makeRequest("hash_key", value, callbacks, transaction_);
  EXPECT_NE(nullptr, request);

  EXPECT_EQ(Common::Redis::RespProtocolVersion::Resp3, last_upstream_protocol_version_);
  EXPECT_FALSE(last_is_transaction_client_);
  // The counter handed to the client factory must be the cluster's
  // upstream_resp3_hello_failure counter (same object, not just non-null).
  EXPECT_EQ(&upstreamResp3HelloFailure(), last_upstream_resp3_hello_failure_);

  EXPECT_CALL(active_request, cancel());
  EXPECT_CALL(callbacks, onFailure_());
  EXPECT_CALL(*client, close());
  tls_.shutdownThread();
}

// Plumbing pin (transaction client path): conn_pool_impl.cc has a second
// client_factory_.create() call inside makeRequestToHost when the request carries an active
// Transaction. A copy-paste regression that left this path on the cluster-level proto enum or
// hard-coded RESP2 would let upstream RESP3 silently break inside MULTI/EXEC; this test pins
// the propagation against the same InstanceImpl ctor argument as the normal path above.
TEST_F(RedisConnPoolImplTest, ClientFactoryReceivesResp3OnTransactionClientPath) {
  InSequence s;
  setup(/*cluster_exists=*/true, /*hashtagging=*/true, /*max_unknown_conns=*/100,
        /*dns_cache=*/nullptr, /*redis_cx_rate_limit_per_sec=*/100,
        Common::Redis::RespProtocolVersion::Resp3);

  Common::Redis::RespValueSharedPtr value = std::make_shared<Common::Redis::RespValue>();
  Common::Redis::Client::MockPoolRequest active_request;
  MockPoolCallbacks callbacks;
  Common::Redis::Client::MockClient* client = new NiceMock<Common::Redis::Client::MockClient>();

  // Drive the transaction-client branch: active_ true, connection_established_ false, one slot.
  Common::Redis::Client::Transaction transaction(nullptr);
  transaction.start();
  transaction.clients_.resize(1);

  EXPECT_CALL(cm_.thread_local_cluster_.lb_, chooseHost(_))
      .WillOnce(Return(Upstream::HostSelectionResponse{cm_.thread_local_cluster_.lb_.host_}));
  EXPECT_CALL(*this, create_(_)).WillOnce(Return(client));
  EXPECT_CALL(*cm_.thread_local_cluster_.lb_.host_, address())
      .WillRepeatedly(Return(test_address_));
  EXPECT_CALL(*client, makeRequest_(Ref(*value), _)).WillOnce(Return(&active_request));
  Common::Redis::Client::PoolRequest* request =
      conn_pool_->makeRequest("hash_key", value, callbacks, transaction);
  EXPECT_NE(nullptr, request);

  EXPECT_EQ(Common::Redis::RespProtocolVersion::Resp3, last_upstream_protocol_version_);
  EXPECT_TRUE(last_is_transaction_client_);
  // The counter handed to the client factory must be the cluster's
  // upstream_resp3_hello_failure counter (same object, not just non-null).
  EXPECT_EQ(&upstreamResp3HelloFailure(), last_upstream_resp3_hello_failure_);

  EXPECT_CALL(active_request, cancel());
  EXPECT_CALL(callbacks, onFailure_());
  // The transaction owns the created client; closing the transaction releases it cleanly.
  transaction.close();
  tls_.shutdownThread();
}

} // namespace ConnPool
} // namespace RedisProxy
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
