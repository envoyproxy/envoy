#include <algorithm>
#include <list>
#include <utility>

#include "envoy/extensions/queue_policy/fifo/v3/fifo.pb.h"

#include "source/common/conn_pool/conn_pool_base.h"
#include "source/common/queue_policy/adaptive_lifo_queue.h"
#include "source/common/queue_policy/queue_policy_base.h"

#include "test/common/upstream/utility.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/server/overload_manager.h"
#include "test/mocks/upstream/cluster_info.h"
#include "test/mocks/upstream/host.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/test_runtime.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace ConnectionPool {

using testing::AnyNumber;
using testing::ByMove;
using testing::HasSubstr;
using testing::Return;

class TestActiveClient : public ActiveClient {
public:
  TestActiveClient(ConnPoolImplBase& parent, uint32_t lifetime_stream_limit,
                   uint32_t concurrent_stream_limit, bool supports_early_data)
      : ActiveClient(parent, lifetime_stream_limit, concurrent_stream_limit),
        supports_early_data_(supports_early_data) {}

  void initializeReadFilters() override {}
  void close(Network::ConnectionCloseType, absl::string_view) override {
    onEvent(Network::ConnectionEvent::LocalClose);
  }
  uint64_t id() const override { return 1; }
  bool closingWithIncompleteStream() const override { return false; }
  uint32_t numActiveStreams() const override { return active_streams_; }
  std::optional<Http::Protocol> protocol() const override { return std::nullopt; }
  void onEvent(Network::ConnectionEvent event) override {
    parent_.onConnectionEvent(*this, "", event);
  }

  static void incrementActiveStreams(ActiveClient& client) {
    TestActiveClient* testClient = dynamic_cast<TestActiveClient*>(&client);
    ASSERT_TRUE(testClient != nullptr);
    testClient->active_streams_++;
  }
  uint32_t currentUnusedCapacity() const override {
    if (capacity_override_.has_value()) {
      return capacity_override_.value();
    }
    return ActiveClient::currentUnusedCapacity();
  }

  bool readyForStream() const override {
    if (!supports_early_data_) {
      return ActiveClient::readyForStream();
    }
    return state() == ActiveClient::State::Ready ||
           state() == ActiveClient::State::ReadyForEarlyData;
  }

  bool hasHandshakeCompleted() const override {
    if (!supports_early_data_) {
      return ActiveClient::hasHandshakeCompleted();
    }
    return has_handshake_completed_;
  }

  bool supportsEarlyData() const override { return supports_early_data_; }
  uint32_t active_streams_{};

  std::optional<uint32_t> capacity_override_;

private:
  bool supports_early_data_;
};

class TestPendingStream : public PendingStream {
public:
  TestPendingStream(ConnPoolImplBase& parent, AttachContext& context, bool can_send_early_data)
      : PendingStream(parent, can_send_early_data), context_(context) {}
  AttachContext& context() override { return context_; }
  AttachContext& context_;
};

class TestPendingStreamQueue : public Extensions::QueuePolicy::QueueBase<PendingStream> {
public:
  size_t size() const override { return items_.size(); }

  bool empty() const override { return items_.empty(); }

  void add(PendingStream& item, Extensions::QueuePolicy::QueueItemMetadata) override {
    items_.push_back(&item);
  }

  void remove(PendingStream& item) override {
    const auto entry = std::find(items_.begin(), items_.end(), &item);
    ASSERT(entry != items_.end());
    items_.erase(entry);
  }

  // Use LIFO ordering so connection-pool tests exercise policy-defined ordering.
  const PendingStream& peek() const override { return *items_.back(); }
  PendingStream& peek() override { return *items_.back(); }

  PendingStream& pop() override {
    ASSERT(!items_.empty());
    PendingStream& item = *items_.back();
    items_.pop_back();
    return item;
  }

  PendingStream* peekToDrop(MonotonicTime) override {
    return drop_on_dequeue_ || std::exchange(drop_oldest_once_, false) ? items_.front() : nullptr;
  }

  bool isOverloaded() const override { return items_.size() > 1; }

  bool drop_on_dequeue_{false};
  bool drop_oldest_once_{false};

  void forEach(absl::FunctionRef<bool(PendingStream&)> cb) override {
    for (auto it = items_.begin(); it != items_.end();) {
      PendingStream& item = **it;
      ++it;
      if (!cb(item)) {
        return;
      }
    }
  }

private:
  std::list<PendingStream*> items_;
};

class TestPendingStreamQueueFactory
    : public Extensions::QueuePolicy::QueuePolicyFactory<PendingStream> {
public:
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<envoy::extensions::queue_policy::fifo::v3::FifoQueuePolicyConfig>();
  }

  absl::StatusOr<Extensions::QueuePolicy::QueuePolicyUniquePtr<PendingStream>>
  createQueuePolicy(const Protobuf::Message&, const std::string& stat_prefix,
                    ProtobufMessage::ValidationVisitor&) override {
    stat_prefix_ = stat_prefix;
    auto queue = std::make_unique<TestPendingStreamQueue>();
    queue_ = queue.get();
    return queue;
  }

  std::string name() const override { return "envoy.queue_policy.fifo"; }
  std::string stat_prefix_;
  TestPendingStreamQueue* queue_{};
};

// Creates a resolved queue policy bundle for the test factory, mirroring what
// ClusterInfoImpl produces at cluster configuration load time.
std::unique_ptr<Upstream::ClusterInfo::PendingRqQueuePolicy>
makeTestQueuePolicyBundle(Extensions::QueuePolicy::QueuePolicyFactory<PendingStream>& factory) {
  auto policy = std::make_unique<Upstream::ClusterInfo::PendingRqQueuePolicy>();
  policy->factory_ = &factory;
  policy->config_ =
      std::make_unique<envoy::extensions::queue_policy::fifo::v3::FifoQueuePolicyConfig>();
  policy->stat_prefix_ = "cluster.test_cluster.envoy.queue_policy.fifo";
  return policy;
}

std::shared_ptr<Upstream::MockClusterInfo>
makeClusterWithTestQueuePolicy(TestPendingStreamQueueFactory& factory) {
  auto cluster = std::make_shared<NiceMock<Upstream::MockClusterInfo>>();
  cluster->pending_rq_queue_policy_ = makeTestQueuePolicyBundle(factory);
  cluster->resetResourceManager(1024, 1024, 1024, 1, 1);
  return cluster;
}

class TestConnPoolImplBase : public ConnPoolImplBase {
public:
  using ConnPoolImplBase::ConnPoolImplBase;
  ConnectionPool::Cancellable* newPendingStream(AttachContext& context,
                                                bool can_send_early_data) override {
    auto entry = std::make_unique<TestPendingStream>(*this, context, can_send_early_data);
    return addPendingStream(std::move(entry));
  }
  MOCK_METHOD(ActiveClientPtr, instantiateActiveClient, ());
  MOCK_METHOD(void, onPoolFailure,
              (const Upstream::HostDescriptionConstSharedPtr& n, absl::string_view,
               ConnectionPool::PoolFailureReason, AttachContext&));
  MOCK_METHOD(void, onPoolReady, (ActiveClient&, AttachContext&));
  void setSkipPendingOverflowForTest(bool value) { skip_pending_overflow_on_active_rq_ = value; }
};

class ConnPoolImplBaseTest : public testing::Test {
public:
  ConnPoolImplBaseTest()
      : upstream_ready_cb_(new NiceMock<Event::MockSchedulableCallback>(&dispatcher_)),
        pool_(host_, Upstream::ResourcePriority::Default, dispatcher_, nullptr, nullptr, state_,
              overload_manager_) {
    // Default connections to 1024 because the tests shouldn't be relying on the
    // connection resource limit for most tests.
    cluster_->resetResourceManager(1024, 1024, 1024, 1, 1);
    ON_CALL(pool_, instantiateActiveClient).WillByDefault([&]() -> ActiveClientPtr {
      auto ret = std::make_unique<NiceMock<TestActiveClient>>(
          pool_, stream_limit_, concurrent_streams_, /*supports_early_data=*/false);
      clients_.push_back(ret.get());
      ret->real_host_description_ = descr_;
      return ret;
    });
    ON_CALL(pool_, onPoolReady(_, _)).WillByDefault([](ActiveClient& client, AttachContext&) {
      TestActiveClient::incrementActiveStreams(client);
    });
  }

#define CHECK_STATE(active, pending, capacity)                                                     \
  EXPECT_EQ(state_.pending_streams_, pending);                                                     \
  EXPECT_EQ(state_.active_streams_, active);                                                       \
  EXPECT_EQ(state_.connecting_and_connected_stream_capacity_, capacity)

  uint32_t stream_limit_ = 100;
  uint32_t concurrent_streams_ = 1;
  Upstream::ClusterConnectivityState state_;
  std::shared_ptr<NiceMock<Upstream::MockHostDescription>> descr_{
      new NiceMock<Upstream::MockHostDescription>()};
  std::shared_ptr<Upstream::MockClusterInfo> cluster_{new NiceMock<Upstream::MockClusterInfo>()};
  NiceMock<Event::MockDispatcher> dispatcher_;
  NiceMock<Event::MockSchedulableCallback>* upstream_ready_cb_;
  NiceMock<Server::MockOverloadManager> overload_manager_;
  Upstream::HostSharedPtr host_{Upstream::makeTestHost(cluster_, "tcp://127.0.0.1:80")};
  TestConnPoolImplBase pool_;
  AttachContext context_;
  std::vector<TestActiveClient*> clients_;
};

class ConnPoolImplBaseQueuePolicyTest : public testing::Test {
public:
  ConnPoolImplBaseQueuePolicyTest()
      : upstream_ready_cb_(new NiceMock<Event::MockSchedulableCallback>(&dispatcher_)),
        pool_(host_, Upstream::ResourcePriority::Default, dispatcher_, nullptr, nullptr, state_,
              overload_manager_) {}

  Upstream::ClusterConnectivityState state_;
  TestPendingStreamQueueFactory factory_;
  std::shared_ptr<Upstream::MockClusterInfo> cluster_{makeClusterWithTestQueuePolicy(factory_)};
  NiceMock<Event::MockDispatcher> dispatcher_;
  NiceMock<Event::MockSchedulableCallback>* upstream_ready_cb_;
  NiceMock<Server::MockOverloadManager> overload_manager_;
  Upstream::HostSharedPtr host_{Upstream::makeTestHost(cluster_, "tcp://127.0.0.1:80")};
  TestConnPoolImplBase pool_;
  AttachContext context_;
};

TEST(ConnPoolImplBaseConfigTest, UsesConfiguredQueuePolicy) {
  TestPendingStreamQueueFactory factory;
  auto cluster = std::make_shared<NiceMock<Upstream::MockClusterInfo>>();
  cluster->pending_rq_queue_policy_ = makeTestQueuePolicyBundle(factory);
  cluster->resetResourceManager(1024, 1024, 1024, 1, 1);

  NiceMock<Event::MockDispatcher> dispatcher;
  new NiceMock<Event::MockSchedulableCallback>(&dispatcher);
  NiceMock<Server::MockOverloadManager> overload_manager;
  Upstream::ClusterConnectivityState state;
  Upstream::HostSharedPtr host = Upstream::makeTestHost(cluster, "tcp://127.0.0.1:80");

  TestConnPoolImplBase pool(host, Upstream::ResourcePriority::Default, dispatcher, nullptr, nullptr,
                            state, overload_manager);
  EXPECT_EQ("cluster.test_cluster.envoy.queue_policy.fifo", factory.stat_prefix_);
}

TEST_F(ConnPoolImplBaseQueuePolicyTest, QueueOverloadedGaugeTracksTransitions) {
  EXPECT_EQ(0, cluster_->trafficStats()->upstream_queue_overloaded_.value());

  auto* first = pool_.newPendingStream(context_, /*can_send_early_data=*/false);
  EXPECT_EQ(0, cluster_->trafficStats()->upstream_queue_overloaded_.value());

  AttachContext second_context;
  auto* second = pool_.newPendingStream(second_context, /*can_send_early_data=*/false);
  EXPECT_EQ(1, cluster_->trafficStats()->upstream_queue_overloaded_.value());

  AttachContext third_context;
  auto* third = pool_.newPendingStream(third_context, /*can_send_early_data=*/false);
  EXPECT_EQ(1, cluster_->trafficStats()->upstream_queue_overloaded_.value());

  first->cancel(ConnectionPool::CancelPolicy::Default);
  EXPECT_EQ(1, cluster_->trafficStats()->upstream_queue_overloaded_.value());

  third->cancel(ConnectionPool::CancelPolicy::Default);
  EXPECT_EQ(0, cluster_->trafficStats()->upstream_queue_overloaded_.value());

  second->cancel(ConnectionPool::CancelPolicy::Default);
  EXPECT_EQ(0, cluster_->trafficStats()->upstream_queue_overloaded_.value());
}

TEST_F(ConnPoolImplBaseQueuePolicyTest, PurgeRespectsQueuePolicyOrder) {
  pool_.newPendingStream(context_, /*can_send_early_data=*/false);
  AttachContext second_context;
  pool_.newPendingStream(second_context, /*can_send_early_data=*/false);
  AttachContext third_context;
  pool_.newPendingStream(third_context, /*can_send_early_data=*/false);

  testing::InSequence sequence;
  EXPECT_CALL(pool_, onPoolFailure(testing::_, testing::_,
                                   ConnectionPool::PoolFailureReason::RemoteConnectionFailure,
                                   testing::Ref(third_context)));
  EXPECT_CALL(pool_, onPoolFailure(testing::_, testing::_,
                                   ConnectionPool::PoolFailureReason::RemoteConnectionFailure,
                                   testing::Ref(second_context)));
  EXPECT_CALL(pool_, onPoolFailure(testing::_, testing::_,
                                   ConnectionPool::PoolFailureReason::RemoteConnectionFailure,
                                   testing::Ref(context_)));

  pool_.purgePendingStreams(nullptr, "failure",
                            ConnectionPool::PoolFailureReason::RemoteConnectionFailure);
  EXPECT_EQ(0, state_.pending_streams_);
}

class ConnPoolImplCodelDropTest : public testing::Test {
public:
  ConnPoolImplCodelDropTest()
      : api_(Api::createApiForTest(time_system_)),
        dispatcher_(api_->allocateDispatcher("test_thread")),
        pool_(host_, Upstream::ResourcePriority::Default, *dispatcher_, nullptr, nullptr, state_,
              overload_manager_) {
    ON_CALL(pool_, instantiateActiveClient).WillByDefault([&]() -> ActiveClientPtr {
      auto client = std::make_unique<NiceMock<TestActiveClient>>(pool_, 100, concurrent_streams_,
                                                                 supports_early_data_);
      client_ = client.get();
      client_->real_host_description_ = descr_;
      return client;
    });
  }

  Event::SimulatedTimeSystemHelper time_system_;
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  NiceMock<Server::MockOverloadManager> overload_manager_;
  Upstream::ClusterConnectivityState state_;
  TestPendingStreamQueueFactory factory_;
  std::shared_ptr<Upstream::MockClusterInfo> cluster_{makeClusterWithTestQueuePolicy(factory_)};
  std::shared_ptr<NiceMock<Upstream::MockHostDescription>> descr_{
      new NiceMock<Upstream::MockHostDescription>()};
  Upstream::HostSharedPtr host_{Upstream::makeTestHost(cluster_, "tcp://127.0.0.1:80")};
  TestConnPoolImplBase pool_;
  AttachContext context_;
  TestActiveClient* client_{};
  bool supports_early_data_{false};
  uint32_t concurrent_streams_{1};
};

TEST_F(ConnPoolImplCodelDropTest, DropsPendingStreamAndUpdatesCounts) {
  ASSERT_NE(factory_.queue_, nullptr);
  factory_.queue_->drop_on_dequeue_ = true;
  EXPECT_CALL(pool_, instantiateActiveClient);
  EXPECT_NE(pool_.newStreamImpl(context_, /*can_send_early_data=*/false), nullptr);
  ASSERT_NE(client_, nullptr);
  EXPECT_EQ(state_.pending_streams_, 1);
  EXPECT_CALL(pool_, onPoolReady).Times(0);
  EXPECT_CALL(pool_,
              onPoolFailure(_, HasSubstr("dropped by CoDel"),
                            ConnectionPool::PoolFailureReason::Overflow, testing::Ref(context_)));
  client_->onEvent(Network::ConnectionEvent::Connected);

  EXPECT_EQ(state_.pending_streams_, 0);
  EXPECT_EQ(cluster_->trafficStats()->upstream_rq_pending_active_.value(), 0);
  EXPECT_EQ(cluster_->trafficStats()->upstream_rq_pending_dropped_.value(), 1);
  pool_.drainConnectionsImpl(ConnectionPool::DrainBehavior::DrainAndDelete);
}

TEST_F(ConnPoolImplCodelDropTest, DropsEarlyDataPendingStreamAndUpdatesCounts) {
  supports_early_data_ = true;
  ASSERT_NE(factory_.queue_, nullptr);
  factory_.queue_->drop_on_dequeue_ = true;
  EXPECT_CALL(pool_, instantiateActiveClient);
  EXPECT_NE(pool_.newStreamImpl(context_, /*can_send_early_data=*/true), nullptr);
  ASSERT_NE(client_, nullptr);
  EXPECT_CALL(pool_, onPoolReady).Times(0);
  EXPECT_CALL(pool_,
              onPoolFailure(_, HasSubstr("dropped by CoDel"),
                            ConnectionPool::PoolFailureReason::Overflow, testing::Ref(context_)));
  client_->onEvent(Network::ConnectionEvent::ConnectedZeroRtt);
  pool_.onUpstreamReadyForEarlyData(*client_);

  EXPECT_EQ(state_.pending_streams_, 0);
  EXPECT_EQ(cluster_->trafficStats()->upstream_rq_pending_active_.value(), 0);
  EXPECT_EQ(cluster_->trafficStats()->upstream_rq_pending_dropped_.value(), 1);
  pool_.drainConnectionsImpl(ConnectionPool::DrainBehavior::DrainAndDelete);
}

TEST_F(ConnPoolImplCodelDropTest, DoesNotDropWithoutAnEarlyDataEligibleStream) {
  supports_early_data_ = true;
  factory_.queue_->drop_on_dequeue_ = true;
  EXPECT_CALL(pool_, instantiateActiveClient);
  auto* pending = pool_.newStreamImpl(context_, /*can_send_early_data=*/false);
  ASSERT_NE(pending, nullptr);
  EXPECT_CALL(pool_, onPoolReady).Times(0);
  EXPECT_CALL(pool_, onPoolFailure).Times(0);
  client_->onEvent(Network::ConnectionEvent::ConnectedZeroRtt);
  pool_.onUpstreamReadyForEarlyData(*client_);

  EXPECT_EQ(state_.pending_streams_, 1);
  EXPECT_EQ(cluster_->trafficStats()->upstream_rq_pending_active_.value(), 1);
  EXPECT_EQ(cluster_->trafficStats()->upstream_rq_pending_dropped_.value(), 0);
  if (state_.pending_streams_ > 0) {
    pending->cancel(ConnectionPool::CancelPolicy::Default);
  }
  pool_.drainConnectionsImpl(ConnectionPool::DrainBehavior::DrainAndDelete);
}

TEST_F(ConnPoolImplCodelDropTest, RechecksDropsAfterEachEarlyDataDispatch) {
  supports_early_data_ = true;
  concurrent_streams_ = 3;
  EXPECT_CALL(pool_, instantiateActiveClient);
  EXPECT_NE(pool_.newStreamImpl(context_, /*can_send_early_data=*/false), nullptr);
  AttachContext second_context;
  EXPECT_NE(pool_.newPendingStream(second_context, /*can_send_early_data=*/true), nullptr);
  AttachContext third_context;
  EXPECT_NE(pool_.newPendingStream(third_context, /*can_send_early_data=*/true), nullptr);

  testing::InSequence sequence;
  EXPECT_CALL(pool_, onPoolReady(_, testing::Ref(second_context)))
      .WillOnce([&](ActiveClient& client, AttachContext&) {
        TestActiveClient::incrementActiveStreams(client);
        factory_.queue_->drop_oldest_once_ = true;
      });
  EXPECT_CALL(pool_,
              onPoolFailure(_, HasSubstr("dropped by CoDel"),
                            ConnectionPool::PoolFailureReason::Overflow, testing::Ref(context_)));
  EXPECT_CALL(pool_, onPoolReady(_, testing::Ref(third_context)))
      .WillOnce([](ActiveClient& client, AttachContext&) {
        TestActiveClient::incrementActiveStreams(client);
      });
  client_->onEvent(Network::ConnectionEvent::ConnectedZeroRtt);
  pool_.onUpstreamReadyForEarlyData(*client_);

  EXPECT_EQ(state_.pending_streams_, 0);
  EXPECT_EQ(state_.active_streams_, 2);
  EXPECT_EQ(cluster_->trafficStats()->upstream_rq_pending_active_.value(), 0);
  EXPECT_EQ(cluster_->trafficStats()->upstream_rq_pending_dropped_.value(), 1);
  while (client_->active_streams_ > 0) {
    --client_->active_streams_;
    pool_.onStreamClosed(*client_, false);
  }
  pool_.drainConnectionsImpl(ConnectionPool::DrainBehavior::DrainAndDelete);
}

TEST_F(ConnPoolImplCodelDropTest, NotifiesIdleWhenCodelDropsLastPendingStreamOnDrainingPool) {
  ASSERT_NE(factory_.queue_, nullptr);
  factory_.queue_->drop_on_dequeue_ = true;
  EXPECT_CALL(pool_, instantiateActiveClient);
  EXPECT_NE(pool_.newStreamImpl(context_, /*can_send_early_data=*/false), nullptr);
  ASSERT_NE(client_, nullptr);

  // Start draining for deletion while the stream is still pending.
  // closeIdleConnectionsForDrainingPool() intentionally leaves the connecting client open so it can
  // still serve the pending stream.
  pool_.drainConnectionsImpl(ConnectionPool::DrainBehavior::DrainAndDelete);

  testing::MockFunction<void()> idle_pool_callback;
  EXPECT_CALL(idle_pool_callback, Call());
  pool_.addIdleCallbackImpl(idle_pool_callback.AsStdFunction());

  // CoDel drops the only pending stream once the client becomes ready, without attaching it to
  // anything. Before the fix, onUpstreamReady() never re-checked idle state in this case, so the
  // now-idle client (and the draining pool/host) would leak until the connection idle timeout.
  EXPECT_CALL(pool_, onPoolReady).Times(0);
  EXPECT_CALL(pool_,
              onPoolFailure(_, HasSubstr("dropped by CoDel"),
                            ConnectionPool::PoolFailureReason::Overflow, testing::Ref(context_)));
  client_->onEvent(Network::ConnectionEvent::Connected);

  EXPECT_EQ(state_.pending_streams_, 0);
  EXPECT_EQ(cluster_->trafficStats()->upstream_rq_pending_dropped_.value(), 1);
  pool_.drainConnectionsImpl(ConnectionPool::DrainBehavior::DrainAndDelete);
}

class ConnPoolImplCodelOldestDropTest : public ConnPoolImplCodelDropTest,
                                        public testing::WithParamInterface<bool> {};

TEST_P(ConnPoolImplCodelOldestDropTest, DropsOldestBeforeDispatchingNewest) {
  supports_early_data_ = GetParam();
  factory_.queue_->drop_oldest_once_ = true;
  EXPECT_CALL(pool_, instantiateActiveClient);
  // The oldest request need not be eligible for early data to be shed.
  EXPECT_NE(pool_.newStreamImpl(context_, /*can_send_early_data=*/false), nullptr);
  AttachContext newest_context;
  EXPECT_NE(pool_.newPendingStream(newest_context, /*can_send_early_data=*/true), nullptr);
  EXPECT_EQ(state_.pending_streams_, 2);

  testing::InSequence sequence;
  EXPECT_CALL(pool_,
              onPoolFailure(_, HasSubstr("dropped by CoDel"),
                            ConnectionPool::PoolFailureReason::Overflow, testing::Ref(context_)));
  EXPECT_CALL(pool_, onPoolReady(_, testing::Ref(newest_context)))
      .WillOnce([](ActiveClient& client, AttachContext&) {
        TestActiveClient::incrementActiveStreams(client);
      });
  if (supports_early_data_) {
    client_->onEvent(Network::ConnectionEvent::ConnectedZeroRtt);
    pool_.onUpstreamReadyForEarlyData(*client_);
  } else {
    client_->onEvent(Network::ConnectionEvent::Connected);
  }

  EXPECT_EQ(state_.pending_streams_, 0);
  EXPECT_EQ(state_.active_streams_, 1);
  EXPECT_EQ(cluster_->trafficStats()->upstream_rq_pending_active_.value(), 0);
  EXPECT_EQ(cluster_->trafficStats()->upstream_rq_pending_dropped_.value(), 1);
  EXPECT_EQ(cluster_->trafficStats()->upstream_rq_pending_overflow_.value(), 0);
  --client_->active_streams_;
  pool_.onStreamClosed(*client_, false);
  pool_.drainConnectionsImpl(ConnectionPool::DrainBehavior::DrainAndDelete);
}

TEST_P(ConnPoolImplCodelOldestDropTest, DropCallbackMayCancelAnotherPendingStream) {
  supports_early_data_ = GetParam();
  factory_.queue_->drop_oldest_once_ = true;
  EXPECT_CALL(pool_, instantiateActiveClient);
  EXPECT_NE(pool_.newStreamImpl(context_, /*can_send_early_data=*/false), nullptr);
  AttachContext cancelled_context;
  auto* cancelled = pool_.newPendingStream(cancelled_context, /*can_send_early_data=*/true);
  AttachContext newest_context;
  EXPECT_NE(pool_.newPendingStream(newest_context, /*can_send_early_data=*/true), nullptr);

  testing::InSequence sequence;
  EXPECT_CALL(pool_,
              onPoolFailure(_, HasSubstr("dropped by CoDel"),
                            ConnectionPool::PoolFailureReason::Overflow, testing::Ref(context_)))
      .WillOnce([&](const Upstream::HostDescriptionConstSharedPtr&, absl::string_view,
                    ConnectionPool::PoolFailureReason, AttachContext&) {
        cancelled->cancel(ConnectionPool::CancelPolicy::Default);
        EXPECT_EQ(state_.pending_streams_, 1);
      });
  EXPECT_CALL(pool_, onPoolReady(_, testing::Ref(newest_context)))
      .WillOnce([](ActiveClient& client, AttachContext&) {
        TestActiveClient::incrementActiveStreams(client);
      });
  if (supports_early_data_) {
    client_->onEvent(Network::ConnectionEvent::ConnectedZeroRtt);
    pool_.onUpstreamReadyForEarlyData(*client_);
  } else {
    client_->onEvent(Network::ConnectionEvent::Connected);
  }

  EXPECT_EQ(state_.pending_streams_, 0);
  EXPECT_EQ(cluster_->trafficStats()->upstream_rq_pending_active_.value(), 0);
  EXPECT_EQ(cluster_->trafficStats()->upstream_rq_pending_dropped_.value(), 1);
  EXPECT_EQ(cluster_->trafficStats()->upstream_rq_pending_overflow_.value(), 0);
  --client_->active_streams_;
  pool_.onStreamClosed(*client_, false);
  pool_.drainConnectionsImpl(ConnectionPool::DrainBehavior::DrainAndDelete);
}

INSTANTIATE_TEST_SUITE_P(NormalAndEarlyData, ConnPoolImplCodelOldestDropTest, testing::Bool());

class ConnPoolImplDispatcherBaseTest : public testing::Test {
public:
  ConnPoolImplDispatcherBaseTest()
      : api_(Api::createApiForTest(time_system_)),
        dispatcher_(api_->allocateDispatcher("test_thread")),
        pool_(host_, Upstream::ResourcePriority::Default, *dispatcher_, nullptr, nullptr, state_,
              overload_manager_) {
    // Default connections to 1024 because the tests shouldn't be relying on the
    // connection resource limit for most tests.
    cluster_->resetResourceManager(1024, 1024, 1024, 1, 1);
    ON_CALL(pool_, instantiateActiveClient).WillByDefault([&]() -> ActiveClientPtr {
      auto ret = std::make_unique<NiceMock<TestActiveClient>>(
          pool_, stream_limit_, concurrent_streams_, clients_support_early_data_);
      clients_.push_back(ret.get());
      ret->real_host_description_ = descr_;
      return ret;
    });
    ON_CALL(pool_, onPoolReady(_, _)).WillByDefault([](ActiveClient& client, AttachContext&) {
      TestActiveClient::incrementActiveStreams(client);
    });
  }

  void newConnectingClient() {
    ON_CALL(*cluster_, maxConnectionDuration).WillByDefault(Return(max_connection_duration_opt_));

    // Create a new stream using the pool
    EXPECT_CALL(pool_, instantiateActiveClient);
    pool_.newStreamImpl(context_, /*can_send_early_data=*/false);
    ASSERT_EQ(1, clients_.size());
    EXPECT_EQ(ActiveClient::State::Connecting, clients_.back()->state());

    // Verify that the connection duration timer isn't set yet. This shouldn't happen
    // until after connect.
    EXPECT_EQ(nullptr, clients_.back()->connection_duration_timer_);
  }

  void newActiveClientAndStream(ActiveClient::State expected_state = ActiveClient::State::Busy) {
    // Start with a connecting client
    newConnectingClient();

    // Connect and expect the expected state.
    EXPECT_CALL(pool_, onPoolReady);
    clients_.back()->onEvent(Network::ConnectionEvent::Connected);
    EXPECT_EQ(expected_state, clients_.back()->state());

    // Verify that the connect duration timer is consistent with the max connection duration opt
    if (max_connection_duration_opt_.has_value()) {
      EXPECT_TRUE(clients_.back()->connection_duration_timer_ != nullptr);
      EXPECT_TRUE(clients_.back()->connection_duration_timer_->enabled());
    } else {
      EXPECT_EQ(nullptr, clients_.back()->connection_duration_timer_);
    }
  }

  void newDrainingClient() {
    // Use a stream limit of 1 to force draining. Then, connect and expect draining.
    stream_limit_ = 1;
    newActiveClientAndStream(ActiveClient::State::Draining);
  }

  void newClosedClient() {
    // Start with a draining client. Then, close the stream. This will result in the client being
    // closed.
    newDrainingClient();
    closeStream();
  }

  // Advance time and block until the next event
  void advanceTimeAndRun(uint32_t duration_ms) {
    time_system_.advanceTimeAndRun(std::chrono::milliseconds(duration_ms), *dispatcher_,
                                   Event::Dispatcher::RunType::Block);
  }

  // Close the active stream
  void closeStream() {
    while (clients_.back()->active_streams_ > 0) {
      --clients_.back()->active_streams_;
      pool_.onStreamClosed(*clients_.back(), false);
    }
  }

  void closeStreamAndDrainClient() {
    // Close the active stream and expect the client to be ready.
    closeStream();
    EXPECT_EQ(ActiveClient::State::Ready, clients_.back()->state());

    // The client is still ready. So, to clean up, we have to drain the pool manually.
    pool_.drainConnectionsImpl(Envoy::ConnectionPool::DrainBehavior::DrainAndDelete);
  }

  Event::SimulatedTimeSystemHelper time_system_;
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  NiceMock<Server::MockOverloadManager> overload_manager_;
  uint32_t max_connection_duration_ = 5000;
  std::optional<std::chrono::milliseconds> max_connection_duration_opt_{max_connection_duration_};
  uint32_t stream_limit_ = 100;
  uint32_t concurrent_streams_ = 1;
  Upstream::ClusterConnectivityState state_;
  std::shared_ptr<NiceMock<Upstream::MockHostDescription>> descr_{
      new NiceMock<Upstream::MockHostDescription>()};
  std::shared_ptr<Upstream::MockClusterInfo> cluster_{new NiceMock<Upstream::MockClusterInfo>()};
  Upstream::HostSharedPtr host_{Upstream::makeTestHost(cluster_, "tcp://127.0.0.1:80")};
  TestConnPoolImplBase pool_;
  AttachContext context_;
  std::vector<TestActiveClient*> clients_;
  bool clients_support_early_data_{false};
};

TEST_F(ConnPoolImplBaseTest, DumpState) {
  std::stringstream out;
  pool_.dumpState(out, 0);
  std::string state = out.str();
  EXPECT_THAT(state, HasSubstr("ready_clients_.size(): 0, busy_clients_.size(): 0, "
                               "connecting_clients_.size(): 0, connecting_stream_capacity_: 0, "
                               "connecting_and_connected_stream_capacity_: 0, "
                               "num_active_streams_: 0"));
}

TEST_F(ConnPoolImplBaseTest, BasicPreconnect) {
  // Create more than one connection per new stream.
  ON_CALL(*cluster_, perUpstreamPreconnectRatio).WillByDefault(Return(1.5));

  // On new stream, create 2 connections.
  CHECK_STATE(0 /*active*/, 0 /*pending*/, 0 /*connecting capacity*/);
  EXPECT_CALL(pool_, instantiateActiveClient).Times(2);
  auto cancelable = pool_.newStreamImpl(context_, /*can_send_early_data=*/false);
  CHECK_STATE(0 /*active*/, 1 /*pending*/, 2 /*connecting capacity*/);

  cancelable->cancel(ConnectionPool::CancelPolicy::CloseExcess);
  CHECK_STATE(0 /*active*/, 0 /*pending*/, 1 /*connecting capacity*/);
  pool_.destructAllConnections();
}

TEST_F(ConnPoolImplBaseTest, PreconnectOnDisconnect) {
  testing::InSequence s;

  // Create more than one connection per new stream.
  ON_CALL(*cluster_, perUpstreamPreconnectRatio).WillByDefault(Return(1.5));

  // On new stream, create 2 connections.
  EXPECT_CALL(pool_, instantiateActiveClient).Times(2);
  pool_.newStreamImpl(context_, /*can_send_early_data=*/false);
  CHECK_STATE(0 /*active*/, 1 /*pending*/, 2 /*connecting capacity*/);

  // If a connection fails, existing connections are purged. If a retry causes
  // a new stream, make sure we create the correct number of connections.
  EXPECT_CALL(pool_, onPoolFailure).WillOnce([&]() -> void {
    pool_.newStreamImpl(context_, /*can_send_early_data=*/false);
  });
  EXPECT_CALL(pool_, instantiateActiveClient);
  clients_[0]->close(Network::ConnectionCloseType::NoFlush, "test");
  CHECK_STATE(0 /*active*/, 1 /*pending*/, 2 /*connecting capacity*/);

  EXPECT_CALL(pool_, onPoolFailure);
  pool_.destructAllConnections();
}

TEST_F(ConnPoolImplBaseTest, NoPreconnectIfUnhealthy) {
  // Create more than one connection per new stream.
  ON_CALL(*cluster_, perUpstreamPreconnectRatio).WillByDefault(Return(1.5));

  host_->healthFlagSet(Upstream::Host::HealthFlag::FAILED_ACTIVE_HC);
  EXPECT_EQ(host_->coarseHealth(), Upstream::Host::Health::Unhealthy);

  // On new stream, create 1 connection.
  EXPECT_CALL(pool_, instantiateActiveClient);
  auto cancelable = pool_.newStreamImpl(context_, /*can_send_early_data=*/false);
  CHECK_STATE(0 /*active*/, 1 /*pending*/, 1 /*connecting capacity*/);

  cancelable->cancel(ConnectionPool::CancelPolicy::CloseExcess);
  pool_.destructAllConnections();
}

TEST_F(ConnPoolImplBaseTest, NoPreconnectIfDegraded) {
  // Create more than one connection per new stream.
  ON_CALL(*cluster_, perUpstreamPreconnectRatio).WillByDefault(Return(1.5));

  EXPECT_EQ(host_->coarseHealth(), Upstream::Host::Health::Healthy);
  host_->healthFlagSet(Upstream::Host::HealthFlag::DEGRADED_EDS_HEALTH);
  EXPECT_EQ(host_->coarseHealth(), Upstream::Host::Health::Degraded);

  // On new stream, create 1 connection.
  EXPECT_CALL(pool_, instantiateActiveClient);
  auto cancelable = pool_.newStreamImpl(context_, /*can_send_early_data=*/false);

  cancelable->cancel(ConnectionPool::CancelPolicy::CloseExcess);
  pool_.destructAllConnections();
}

TEST_F(ConnPoolImplBaseTest, ExplicitPreconnect) {
  // Create more than one connection per new stream.
  ON_CALL(*cluster_, perUpstreamPreconnectRatio).WillByDefault(Return(1.5));
  EXPECT_CALL(pool_, instantiateActiveClient).Times(AnyNumber());

  // With global preconnect off, we won't preconnect.
  EXPECT_FALSE(pool_.maybePreconnectImpl(0));
  CHECK_STATE(0 /*active*/, 0 /*pending*/, 0 /*connecting capacity*/);
  // With preconnect ratio of 1.1, we'll preconnect two connections.
  // Currently, no number of subsequent calls to preconnect will increase that.
  EXPECT_TRUE(pool_.maybePreconnectImpl(1.1));
  EXPECT_TRUE(pool_.maybePreconnectImpl(1.1));
  EXPECT_FALSE(pool_.maybePreconnectImpl(1.1));
  CHECK_STATE(0 /*active*/, 0 /*pending*/, 2 /*connecting capacity*/);

  // With a higher preconnect ratio, more connections may be preconnected.
  EXPECT_TRUE(pool_.maybePreconnectImpl(3));

  pool_.destructAllConnections();
}

TEST_F(ConnPoolImplBaseTest, ExplicitPreconnectNotHealthy) {
  // Create more than one connection per new stream.
  ON_CALL(*cluster_, perUpstreamPreconnectRatio).WillByDefault(Return(1.5));

  // Preconnect won't occur if the host is not healthy.
  host_->healthFlagSet(Upstream::Host::HealthFlag::DEGRADED_EDS_HEALTH);
  EXPECT_FALSE(pool_.maybePreconnectImpl(1));
}

TEST_F(ConnPoolImplBaseTest, PreconnectIfEligible) {
  ON_CALL(*cluster_, perUpstreamPreconnectRatio).WillByDefault(Return(1.5));
  ON_CALL(*cluster_, shouldPreconnect(_)).WillByDefault(Return(true));

  // One on-demand connection, one preconnect.
  EXPECT_CALL(pool_, instantiateActiveClient).Times(2);
  auto cancelable = pool_.newStreamImpl(context_, /*can_send_early_data=*/false);
  CHECK_STATE(0 /*active*/, 1 /*pending*/, 2 /*connecting capacity*/);
  EXPECT_EQ(2U, cluster_->trafficStats()->upstream_cx_total_.value());
  EXPECT_EQ(0U, cluster_->trafficStats()->upstream_cx_preconnect_skipped_.value());

  cancelable->cancel(ConnectionPool::CancelPolicy::CloseExcess);
  pool_.destructAllConnections();
}

TEST_F(ConnPoolImplBaseTest, NoPreconnectIfNotEligible) {
  ON_CALL(*cluster_, perUpstreamPreconnectRatio).WillByDefault(Return(1.5));
  ON_CALL(*cluster_, shouldPreconnect(_)).WillByDefault(Return(false));

  // One on-demand connection, no preconnects.
  EXPECT_CALL(pool_, instantiateActiveClient);
  auto cancelable = pool_.newStreamImpl(context_, /*can_send_early_data=*/false);
  CHECK_STATE(0 /*active*/, 1 /*pending*/, 1 /*connecting capacity*/);
  EXPECT_EQ(1U, cluster_->trafficStats()->upstream_cx_total_.value());
  EXPECT_EQ(1U, cluster_->trafficStats()->upstream_cx_preconnect_skipped_.value());

  cancelable->cancel(ConnectionPool::CancelPolicy::CloseExcess);
  pool_.destructAllConnections();
}

TEST_F(ConnPoolImplBaseTest, ExplicitPreconnectEligible) {
  ON_CALL(*cluster_, perUpstreamPreconnectRatio).WillByDefault(Return(1.5));
  ON_CALL(*cluster_, shouldPreconnect(_)).WillByDefault(Return(true));

  // Expect one preconnect.
  EXPECT_CALL(pool_, instantiateActiveClient);
  EXPECT_TRUE(pool_.maybePreconnectImpl(1));
  EXPECT_EQ(1U, cluster_->trafficStats()->upstream_cx_total_.value());
  EXPECT_EQ(0U, cluster_->trafficStats()->upstream_cx_preconnect_skipped_.value());

  pool_.destructAllConnections();
}

TEST_F(ConnPoolImplBaseTest, ExplicitPreconnectNotEligible) {
  ON_CALL(*cluster_, perUpstreamPreconnectRatio).WillByDefault(Return(1.5));
  ON_CALL(*cluster_, shouldPreconnect(_)).WillByDefault(Return(false));

  // Preconnects are skipped.
  EXPECT_FALSE(pool_.maybePreconnectImpl(1));
  EXPECT_EQ(0U, cluster_->trafficStats()->upstream_cx_total_.value());
  EXPECT_EQ(1U, cluster_->trafficStats()->upstream_cx_preconnect_skipped_.value());
}

// With no stream pending or active, each call creates exactly one connection before it returns,
// while preconnect creates none once a connection's capacity covers the anticipated stream.
TEST_F(ConnPoolImplBaseTest, OpenIdleConnectionCreatesOneConnectionPerCall) {
  EXPECT_CALL(pool_, instantiateActiveClient);
  EXPECT_EQ(OpenIdleConnectionResult::Opened, pool_.openIdleConnectionImpl());
  testing::Mock::VerifyAndClearExpectations(&pool_);
  ASSERT_EQ(1U, clients_.size());
  EXPECT_EQ(ActiveClient::State::Connecting, clients_[0]->state());
  CHECK_STATE(0 /*active*/, 0 /*pending*/, 1 /*connecting capacity*/);

  // A ratio of 1 preconnects on an empty pool for the anticipated stream, but the connecting
  // connection's capacity now covers it.
  EXPECT_CALL(pool_, instantiateActiveClient).Times(0);
  EXPECT_FALSE(pool_.maybePreconnectImpl(1));
  testing::Mock::VerifyAndClearExpectations(&pool_);

  // A second call still opens one.
  EXPECT_CALL(pool_, instantiateActiveClient);
  EXPECT_EQ(OpenIdleConnectionResult::Opened, pool_.openIdleConnectionImpl());
  EXPECT_EQ(2U, clients_.size());
  CHECK_STATE(0 /*active*/, 0 /*pending*/, 2 /*connecting capacity*/);
  EXPECT_EQ(2U, cluster_->trafficStats()->upstream_cx_total_.value());
  EXPECT_EQ(0U, cluster_->trafficStats()->upstream_cx_overflow_.value());

  pool_.destructAllConnections();
}

// An empty pool at the cluster connection limit opens nothing and counts no overflow, though a
// new stream on the same empty pool bypasses the limit.
TEST_F(ConnPoolImplBaseTest, OpenIdleConnectionRefusedAtClusterLimitWithEmptyPool) {
  cluster_->resetResourceManager(1, 1024, 1024, 1, 1);
  // Another pool of the cluster holds its only connection.
  cluster_->resourceManager(Upstream::ResourcePriority::Default).connections().inc();

  EXPECT_CALL(pool_, instantiateActiveClient).Times(0);
  EXPECT_EQ(OpenIdleConnectionResult::Overflow, pool_.openIdleConnectionImpl());
  testing::Mock::VerifyAndClearExpectations(&pool_);
  CHECK_STATE(0 /*active*/, 0 /*pending*/, 0 /*connecting capacity*/);
  EXPECT_EQ(0U, cluster_->trafficStats()->upstream_cx_overflow_.value());

  EXPECT_CALL(pool_, instantiateActiveClient);
  auto cancelable = pool_.newStreamImpl(context_, /*can_send_early_data=*/false);
  ASSERT_NE(nullptr, cancelable);
  EXPECT_EQ(1U, cluster_->trafficStats()->upstream_cx_overflow_.value());
  cancelable->cancel(ConnectionPool::CancelPolicy::CloseExcess);
  pool_.destructAllConnections();
  cluster_->resourceManager(Upstream::ResourcePriority::Default).connections().dec();
}

// Below the cluster limit a call opens a connection, and a pool that then holds the cluster's last
// connection is refused too.
TEST_F(ConnPoolImplBaseTest, OpenIdleConnectionOpensBelowClusterLimit) {
  cluster_->resetResourceManager(2, 1024, 1024, 1, 1);
  cluster_->resourceManager(Upstream::ResourcePriority::Default).connections().inc();

  EXPECT_CALL(pool_, instantiateActiveClient);
  EXPECT_EQ(OpenIdleConnectionResult::Opened, pool_.openIdleConnectionImpl());
  testing::Mock::VerifyAndClearExpectations(&pool_);

  EXPECT_CALL(pool_, instantiateActiveClient).Times(0);
  EXPECT_EQ(OpenIdleConnectionResult::Overflow, pool_.openIdleConnectionImpl());
  EXPECT_EQ(1U, clients_.size());
  EXPECT_EQ(0U, cluster_->trafficStats()->upstream_cx_overflow_.value());

  pool_.destructAllConnections();
  cluster_->resourceManager(Upstream::ResourcePriority::Default).connections().dec();
}

// An empty pool whose host is at its per-host connection limit opens nothing and counts no
// overflow.
TEST_F(ConnPoolImplBaseTest, OpenIdleConnectionRefusedAtPerHostLimitWithEmptyPool) {
  cluster_->resetResourceManager(1024, 1024, 1024, 1, 1, /*conn_per_host=*/1);
  // Another pool of the same host holds the host's only connection.
  host_->stats().cx_active_.inc();

  EXPECT_CALL(pool_, instantiateActiveClient).Times(0);
  EXPECT_EQ(OpenIdleConnectionResult::Overflow, pool_.openIdleConnectionImpl());
  testing::Mock::VerifyAndClearExpectations(&pool_);
  CHECK_STATE(0 /*active*/, 0 /*pending*/, 0 /*connecting capacity*/);
  EXPECT_EQ(0U, cluster_->trafficStats()->upstream_cx_overflow_.value());

  // Once the other connection closes, the host is below its limit again.
  host_->stats().cx_active_.dec();
  EXPECT_CALL(pool_, instantiateActiveClient);
  EXPECT_EQ(OpenIdleConnectionResult::Opened, pool_.openIdleConnectionImpl());
  pool_.destructAllConnections();
}

TEST_F(ConnPoolImplBaseTest, OpenIdleConnectionRefusedWhileDrainingForDeletion) {
  pool_.drainConnectionsImpl(Envoy::ConnectionPool::DrainBehavior::DrainAndDelete);

  EXPECT_CALL(pool_, instantiateActiveClient).Times(0);
  EXPECT_EQ(OpenIdleConnectionResult::Draining, pool_.openIdleConnectionImpl());
  CHECK_STATE(0 /*active*/, 0 /*pending*/, 0 /*connecting capacity*/);
}

TEST_F(ConnPoolImplBaseTest, OpenIdleConnectionRefusedWhenDeferredDeletionIsPending) {
  pool_.deleteIsPendingImpl();

  EXPECT_CALL(pool_, instantiateActiveClient).Times(0);
  EXPECT_EQ(OpenIdleConnectionResult::Draining, pool_.openIdleConnectionImpl());
  CHECK_STATE(0 /*active*/, 0 /*pending*/, 0 /*connecting capacity*/);
}

// A pool whose overload manager has the connection pool new connection load shed point.
class ConnPoolImplBaseLoadShedTest : public ConnPoolImplBaseTest {
public:
  ConnPoolImplBaseLoadShedTest() {
    new NiceMock<Event::MockSchedulableCallback>(&shed_dispatcher_);
    EXPECT_CALL(shed_overload_manager_,
                getLoadShedPoint(Server::LoadShedPointName::get().ConnectionPoolNewConnection))
        .WillOnce(Return(&load_shed_point_));
    shed_pool_ = std::make_unique<TestConnPoolImplBase>(host_, Upstream::ResourcePriority::Default,
                                                        shed_dispatcher_, nullptr, nullptr,
                                                        shed_state_, shed_overload_manager_);
    ON_CALL(*shed_pool_, instantiateActiveClient).WillByDefault([this]() -> ActiveClientPtr {
      auto ret = std::make_unique<NiceMock<TestActiveClient>>(
          *shed_pool_, stream_limit_, concurrent_streams_, /*supports_early_data=*/false);
      shed_clients_.push_back(ret.get());
      ret->real_host_description_ = descr_;
      return ret;
    });
  }
  ~ConnPoolImplBaseLoadShedTest() override { shed_pool_->destructAllConnections(); }

  NiceMock<Event::MockDispatcher> shed_dispatcher_;
  NiceMock<Server::MockOverloadManager> shed_overload_manager_;
  Server::MockLoadShedPoint load_shed_point_;
  Upstream::ClusterConnectivityState shed_state_;
  std::unique_ptr<TestConnPoolImplBase> shed_pool_;
  std::vector<TestActiveClient*> shed_clients_;
};

// The pool's new connection load shed point refuses the connection, and a point that does not
// shed lets it through.
TEST_F(ConnPoolImplBaseLoadShedTest, OpenIdleConnectionRefusedByLoadShedPoint) {
  EXPECT_CALL(load_shed_point_, shouldShedLoad()).WillOnce(Return(true));
  EXPECT_CALL(*shed_pool_, instantiateActiveClient).Times(0);
  EXPECT_EQ(OpenIdleConnectionResult::LoadShed, shed_pool_->openIdleConnectionImpl());
  testing::Mock::VerifyAndClearExpectations(shed_pool_.get());

  EXPECT_CALL(load_shed_point_, shouldShedLoad()).WillOnce(Return(false));
  EXPECT_CALL(*shed_pool_, instantiateActiveClient);
  EXPECT_EQ(OpenIdleConnectionResult::Opened, shed_pool_->openIdleConnectionImpl());
  EXPECT_EQ(1U, shed_clients_.size());
}

// A call the breakers refuse never consults the load shed point, since shouldShedLoad() counts a
// shed and reports an accepted load to the point's feedback triggers.
TEST_F(ConnPoolImplBaseLoadShedTest, OpenIdleConnectionChecksBreakersBeforeLoadShedPoint) {
  cluster_->resetResourceManager(1, 1024, 1024, 1, 1);
  cluster_->resourceManager(Upstream::ResourcePriority::Default).connections().inc();

  EXPECT_CALL(load_shed_point_, shouldShedLoad()).Times(0);
  EXPECT_CALL(*shed_pool_, instantiateActiveClient).Times(0);
  EXPECT_EQ(OpenIdleConnectionResult::Overflow, shed_pool_->openIdleConnectionImpl());
  EXPECT_TRUE(shed_clients_.empty());

  cluster_->resourceManager(Upstream::ResourcePriority::Default).connections().dec();
}

TEST_F(ConnPoolImplBaseTest, OpenIdleConnectionReportsClientCreationFailure) {
  EXPECT_CALL(pool_, instantiateActiveClient).WillOnce(Return(ByMove(nullptr)));
  EXPECT_EQ(OpenIdleConnectionResult::ConnectionFailure, pool_.openIdleConnectionImpl());
  CHECK_STATE(0 /*active*/, 0 /*pending*/, 0 /*connecting capacity*/);
  EXPECT_TRUE(pool_.isIdleImpl());
}

TEST_F(ConnPoolImplDispatcherBaseTest, MaxConnectionDurationTimerNull) {
  // Force a null max connection duration optional.
  // newActiveClientAndStream() will expect the connection duration timer to remain null.
  max_connection_duration_opt_ = std::nullopt;
  newActiveClientAndStream();
  closeStreamAndDrainClient();
}

TEST_F(ConnPoolImplDispatcherBaseTest, MaxConnectionDurationTimerEnabled) {
  // Use the default max connection duration opt.
  // newActiveClientAndStream() will expect the connection duration timer to be non-null.
  newActiveClientAndStream();
  closeStreamAndDrainClient();
}

TEST_F(ConnPoolImplDispatcherBaseTest, MaxConnectionDurationBusy) {
  newActiveClientAndStream();

  // Verify that advancing to just before the connection duration timeout doesn't drain the
  // connection.
  advanceTimeAndRun(max_connection_duration_ - 1);
  EXPECT_EQ(0, pool_.host()->cluster().trafficStats()->upstream_cx_max_duration_reached_.value());
  EXPECT_EQ(ActiveClient::State::Busy, clients_.back()->state());

  // Verify that advancing past the connection duration timeout drains the connection,
  // because there's a busy client.
  advanceTimeAndRun(2);
  EXPECT_EQ(1, pool_.host()->cluster().trafficStats()->upstream_cx_max_duration_reached_.value());
  EXPECT_EQ(ActiveClient::State::Draining, clients_.back()->state());
  closeStream();
}

TEST_F(ConnPoolImplDispatcherBaseTest, MaxConnectionDurationReady) {
  newActiveClientAndStream();

  // Close active stream and expect that the client goes back to ready
  closeStream();
  EXPECT_EQ(ActiveClient::State::Ready, clients_.back()->state());

  // Verify that advancing to just before the connection duration timeout doesn't close the
  // connection.
  advanceTimeAndRun(max_connection_duration_ - 1);
  EXPECT_EQ(0, pool_.host()->cluster().trafficStats()->upstream_cx_max_duration_reached_.value());
  EXPECT_EQ(ActiveClient::State::Ready, clients_.back()->state());

  // Verify that advancing past the connection duration timeout closes the connection,
  // because there's nothing to drain.
  advanceTimeAndRun(2);
  EXPECT_EQ(1, pool_.host()->cluster().trafficStats()->upstream_cx_max_duration_reached_.value());
}

TEST_F(ConnPoolImplDispatcherBaseTest, MaxConnectionDurationAlreadyDraining) {
  // Start with a client that is already draining.
  newDrainingClient();

  // Verify that advancing past the connection duration timeout does nothing to an active client
  // that is already draining.
  advanceTimeAndRun(max_connection_duration_ + 1);
  EXPECT_EQ(0, pool_.host()->cluster().trafficStats()->upstream_cx_max_duration_reached_.value());
  EXPECT_EQ(ActiveClient::State::Draining, clients_.back()->state());
  closeStream();
}

TEST_F(ConnPoolImplDispatcherBaseTest, MaxConnectionDurationAlreadyClosed) {
  // Start with a client that is already closed.
  newClosedClient();

  // Verify that advancing past the connection duration timeout does nothing to the active
  // client that is already closed.
  advanceTimeAndRun(max_connection_duration_ + 1);
  EXPECT_EQ(0, pool_.host()->cluster().trafficStats()->upstream_cx_max_duration_reached_.value());
}

TEST_F(ConnPoolImplDispatcherBaseTest, MaxConnectionDurationCallbackWhileClosedBug) {
  // Start with a connecting client
  newClosedClient();

  // Expect an ENVOY_BUG if the connection duration callback fires while in the Closed state.
  // We forcibly call the connection duration callback here because under normal circumstances there
  // is no timer set up.
  EXPECT_ENVOY_BUG(clients_.back()->onConnectionDurationTimeout(),
                   "max connection duration reached while closed");
}

TEST_F(ConnPoolImplDispatcherBaseTest, MaxConnectionDurationCallbackWhileConnectingBug) {
  // Start with a connecting client
  newConnectingClient();

  // Expect an ENVOY_BUG if the connection duration callback fires while still in the Connecting
  // state. We forcibly call the connection duration callback here because under normal
  // circumstances there is no timer set up.
  EXPECT_ENVOY_BUG(clients_.back()->onConnectionDurationTimeout(),
                   "max connection duration reached while connecting");

  // Finish the test as if the connection was never successful.
  EXPECT_CALL(pool_, onPoolFailure);
  pool_.destructAllConnections();
}

// Test the behavior of a client created with 0 zero streams available.
TEST_F(ConnPoolImplDispatcherBaseTest, NoAvailableStreams) {
  // Start with a concurrent stream limit of 0.
  stream_limit_ = 1;
  newConnectingClient();
  clients_.back()->capacity_override_ = 0;
  pool_.decrConnectingAndConnectedStreamCapacity(stream_limit_, *clients_.back());

  // Make sure that when the connected event is raised, there is no call to
  // onPoolReady, and the client is marked as busy.
  EXPECT_CALL(pool_, onPoolReady).Times(0);
  clients_.back()->onEvent(Network::ConnectionEvent::Connected);
  EXPECT_EQ(ActiveClient::State::Busy, clients_.back()->state());

  // Clean up.
  EXPECT_CALL(pool_, instantiateActiveClient);
  EXPECT_CALL(pool_, onPoolFailure);
  pool_.destructAllConnections();
}

// Verify that not fully connected active client calls
// idle callbacks upon destruction.
TEST_F(ConnPoolImplBaseTest, PoolIdleNotConnected) {
  auto active_client = std::make_unique<NiceMock<TestActiveClient>>(pool_, stream_limit_,
                                                                    concurrent_streams_, false);

  testing::MockFunction<void()> idle_pool_callback;
  EXPECT_CALL(idle_pool_callback, Call());
  pool_.addIdleCallbackImpl(idle_pool_callback.AsStdFunction());

  pool_.drainConnectionsImpl(Envoy::ConnectionPool::DrainBehavior::DrainAndDelete);
}

class ScopedLrsSkipIdleClustersRuntime {
protected:
  explicit ScopedLrsSkipIdleClustersRuntime(bool skip_idle_clusters) {
    scoped_runtime_.mergeValues(
        {{"envoy.restart_features.lrs_skip_idle_clusters", skip_idle_clusters ? "true" : "false"}});
  }

  TestScopedRuntime scoped_runtime_;
};

// The test below runs with envoy.restart_features.lrs_skip_idle_clusters enabled and disabled.
class ConnPoolImplBaseHostLoadUpdatesTest : public testing::WithParamInterface<bool>,
                                            private ScopedLrsSkipIdleClustersRuntime,
                                            public ConnPoolImplBaseTest {
protected:
  ConnPoolImplBaseHostLoadUpdatesTest() : ScopedLrsSkipIdleClustersRuntime(GetParam()) {}
};

INSTANTIATE_TEST_SUITE_P(SkipIdleClusters, ConnPoolImplBaseHostLoadUpdatesTest, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "SkipIdleClusters" : "VisitAllClusters";
                         });

// Attaching a stream to a client counts a request issued on the host. It also marks the host load
// updates of the cluster (see Upstream::HostLoadUpdates) if
// envoy.restart_features.lrs_skip_idle_clusters is enabled. Closing the stream never marks them.
TEST_P(ConnPoolImplBaseHostLoadUpdatesTest, AttachStreamMarksHostLoadUpdates) {
  EXPECT_CALL(dispatcher_, createTimer_(_)).Times(AnyNumber());
  Upstream::HostLoadUpdates& host_load_updates = cluster_->host_load_updates_;

  EXPECT_CALL(pool_, instantiateActiveClient);
  pool_.newStreamImpl(context_, /*can_send_early_data=*/false);
  ASSERT_EQ(1, clients_.size());
  EXPECT_EQ(0U, host_->stats().rqTotal().value());
  EXPECT_FALSE(host_load_updates.take());

  // The stream is attached to the client once the connection is established.
  EXPECT_CALL(pool_, onPoolReady);
  clients_.back()->onEvent(Network::ConnectionEvent::Connected);
  EXPECT_EQ(1U, host_->stats().rqTotal().value());
  EXPECT_EQ(1U, host_->stats().rq_active_.value());
  EXPECT_EQ(GetParam(), host_load_updates.take());

  clients_.back()->active_streams_ = 0;
  pool_.onStreamClosed(*clients_.back(), false);
  EXPECT_EQ(0U, host_->stats().rq_active_.value());
  EXPECT_FALSE(host_load_updates.take());

  dispatcher_.clearDeferredDeleteList();
  clients_.back()->onEvent(Network::ConnectionEvent::RemoteClose);
  pool_.drainConnectionsImpl(Envoy::ConnectionPool::DrainBehavior::DrainAndDelete);
}

// Remote close simulates the peer closing the connection.
TEST_F(ConnPoolImplBaseTest, PoolIdleCallbackTriggeredRemoteClose) {
  EXPECT_CALL(dispatcher_, createTimer_(_)).Times(AnyNumber());

  // Create a new stream using the pool
  EXPECT_CALL(pool_, instantiateActiveClient);
  pool_.newStreamImpl(context_, /*can_send_early_data=*/false);
  ASSERT_EQ(1, clients_.size());

  // Emulate the new upstream connection establishment
  EXPECT_CALL(pool_, onPoolReady);
  clients_.back()->onEvent(Network::ConnectionEvent::Connected);

  // The pool now has no requests/streams, but has an open connection, so it is not yet idle.
  clients_.back()->active_streams_ = 0;
  pool_.onStreamClosed(*clients_.back(), false);

  // Now that the last connection is closed, while there are no requests, the pool becomes idle.
  // idle_pool_callback should be called once.
  testing::MockFunction<void()> idle_pool_callback;
  EXPECT_CALL(idle_pool_callback, Call());
  pool_.addIdleCallbackImpl(idle_pool_callback.AsStdFunction());
  dispatcher_.clearDeferredDeleteList();
  clients_.back()->onEvent(Network::ConnectionEvent::RemoteClose);

  pool_.drainConnectionsImpl(Envoy::ConnectionPool::DrainBehavior::DrainAndDelete);
}

// Local close simulates what would happen for an idle timeout on a connection.
TEST_F(ConnPoolImplBaseTest, PoolIdleCallbackTriggeredLocalClose) {
  EXPECT_CALL(dispatcher_, createTimer_(_)).Times(AnyNumber());

  // Create a new stream using the pool
  EXPECT_CALL(pool_, instantiateActiveClient);
  pool_.newStreamImpl(context_, /*can_send_early_data=*/false);
  ASSERT_EQ(1, clients_.size());

  // Emulate the new upstream connection establishment
  EXPECT_CALL(pool_, onPoolReady);
  clients_.back()->onEvent(Network::ConnectionEvent::Connected);

  // The pool now has no requests/streams, but has an open connection, so it is not yet idle.
  clients_.back()->active_streams_ = 0;
  pool_.onStreamClosed(*clients_.back(), false);

  // Now that the last connection is closed, while there are no requests, the pool becomes idle.
  // idle_pool_callback should be called once.
  testing::MockFunction<void()> idle_pool_callback;
  EXPECT_CALL(idle_pool_callback, Call());
  pool_.addIdleCallbackImpl(idle_pool_callback.AsStdFunction());
  dispatcher_.clearDeferredDeleteList();
  clients_.back()->onEvent(Network::ConnectionEvent::LocalClose);

  pool_.drainConnectionsImpl(Envoy::ConnectionPool::DrainBehavior::DrainAndDelete);
}

TEST_F(ConnPoolImplDispatcherBaseTest, ClientNotSupportEarlyDataGetsEarlyDataReady) {
  clients_support_early_data_ = false;
  ON_CALL(*cluster_, perUpstreamPreconnectRatio).WillByDefault(Return(1));

  EXPECT_CALL(pool_, instantiateActiveClient);
  Cancellable* cancelable = pool_.newStreamImpl(context_, /*can_send_early_data=*/true);
  EXPECT_NE(nullptr, cancelable);
  CHECK_STATE(0 /*active*/, 1 /*pending*/, concurrent_streams_ /*connecting capacity*/);

  ActiveClient& client_ref = *clients_.back();
  // The first stream should be attached a client upon 0-RTT connected.
  EXPECT_CALL(pool_, onPoolReady).Times(0u);
  EXPECT_ENVOY_BUG(
      client_ref.onEvent(Network::ConnectionEvent::ConnectedZeroRtt),
      "Unable to set state to ReadyForEarlyData in a client which does not support early data");
  CHECK_STATE(0 /*active*/, 1 /*pending*/, concurrent_streams_ /*connecting capacity*/);

  // Clean up.
  cancelable->cancel(ConnectionPool::CancelPolicy::CloseExcess);
}

TEST_F(ConnPoolImplDispatcherBaseTest, ConnectedZeroRttSendsEarlyData) {
  clients_support_early_data_ = true;
  concurrent_streams_ = 2u;
  ON_CALL(*cluster_, perUpstreamPreconnectRatio).WillByDefault(Return(1));

  EXPECT_CALL(pool_, instantiateActiveClient);
  EXPECT_NE(nullptr, pool_.newStreamImpl(context_, /*can_send_early_data=*/true));

  ActiveClient& client_ref = *clients_.back();
  // The first stream should be attached a client upon 0-RTT connected.
  EXPECT_CALL(pool_, onPoolReady);
  client_ref.onEvent(Network::ConnectionEvent::ConnectedZeroRtt);
  EXPECT_TRUE(client_ref.readyForStream());
  pool_.onUpstreamReadyForEarlyData(client_ref);

  CHECK_STATE(1 /*active*/, 0 /*pending*/, concurrent_streams_ - 1 /*connecting capacity*/);
  EXPECT_EQ(1, pool_.host()->cluster().trafficStats()->upstream_rq_0rtt_.value());

  EXPECT_NE(nullptr, pool_.newStreamImpl(context_, /*can_send_early_data=*/false));
  CHECK_STATE(1 /*active*/, 1 /*pending*/, concurrent_streams_ - 1 /*connecting capacity*/);

  EXPECT_CALL(pool_, onPoolReady);
  clients_.back()->onEvent(Network::ConnectionEvent::Connected);

  CHECK_STATE(2 /*active*/, 0 /*pending*/, 0 /*connecting capacity*/);
  EXPECT_EQ(1, pool_.host()->cluster().trafficStats()->upstream_rq_0rtt_.value());

  // Clean up.
  closeStreamAndDrainClient();
}

TEST_F(ConnPoolImplDispatcherBaseTest, EarlyDataStreamsReachConcurrentStreamLimit) {
  clients_support_early_data_ = true;
  concurrent_streams_ = 2u;
  ON_CALL(*cluster_, perUpstreamPreconnectRatio).WillByDefault(Return(1));

  EXPECT_CALL(pool_, instantiateActiveClient);
  EXPECT_NE(nullptr, pool_.newStreamImpl(context_, /*can_send_early_data=*/true));

  ActiveClient& client_ref = *clients_.back();
  // The first stream should be attached a client upon 0-RTT connected.
  EXPECT_CALL(pool_, onPoolReady);
  client_ref.onEvent(Network::ConnectionEvent::ConnectedZeroRtt);
  EXPECT_TRUE(client_ref.readyForStream());
  pool_.onUpstreamReadyForEarlyData(client_ref);

  CHECK_STATE(1 /*active*/, 0 /*pending*/, concurrent_streams_ - 1 /*connecting capacity*/);
  EXPECT_EQ(1, pool_.host()->cluster().trafficStats()->upstream_rq_0rtt_.value());

  EXPECT_CALL(pool_, onPoolReady);
  EXPECT_EQ(nullptr, pool_.newStreamImpl(context_, /*can_send_early_data=*/true));
  CHECK_STATE(2 /*active*/, 0 /*pending*/, concurrent_streams_ - 2 /*connecting capacity*/);
  EXPECT_EQ(2, pool_.host()->cluster().trafficStats()->upstream_rq_0rtt_.value());
  EXPECT_EQ(ActiveClient::State::Busy, clients_.back()->state());

  // After 1 stream gets closed, the client should transit to ReadyForEarlyData.
  --clients_.back()->active_streams_;
  pool_.onStreamClosed(*clients_.back(), false);
  EXPECT_EQ(ActiveClient::State::ReadyForEarlyData, clients_.back()->state());
  CHECK_STATE(1 /*active*/, 0 /*pending*/, concurrent_streams_ - 1 /*connecting capacity*/);

  // Creating another early data stream should be immediate.
  EXPECT_CALL(pool_, onPoolReady);
  EXPECT_EQ(nullptr, pool_.newStreamImpl(context_, /*can_send_early_data=*/true));
  EXPECT_EQ(ActiveClient::State::Busy, clients_.back()->state());

  // Even after the client gets connected, it should still be BUSY.
  clients_.back()->onEvent(Network::ConnectionEvent::Connected);
  EXPECT_EQ(ActiveClient::State::Busy, clients_.back()->state());
  CHECK_STATE(2 /*active*/, 0 /*pending*/, 0 /*connecting capacity*/);

  // After 1 stream gets closed, the client should transit to READY.
  --clients_.back()->active_streams_;
  pool_.onStreamClosed(*clients_.back(), false);
  EXPECT_EQ(ActiveClient::State::Ready, clients_.back()->state());

  // Clean up.
  closeStreamAndDrainClient();
}

TEST_F(ConnPoolImplDispatcherBaseTest, PoolDrainsWithEarlyDataStreams) {
  clients_support_early_data_ = true;
  concurrent_streams_ = 2u;
  ON_CALL(*cluster_, perUpstreamPreconnectRatio).WillByDefault(Return(2.1));

  EXPECT_CALL(pool_, instantiateActiveClient).Times(2);
  EXPECT_NE(nullptr, pool_.newStreamImpl(context_, /*can_send_early_data=*/true));

  EXPECT_EQ(2u, clients_.size());
  ActiveClient& client_ref = *clients_.back();
  // The first stream should be attached a client upon 0-RTT connected.
  EXPECT_CALL(pool_, onPoolReady);
  client_ref.onEvent(Network::ConnectionEvent::ConnectedZeroRtt);
  EXPECT_TRUE(client_ref.readyForStream());
  pool_.onUpstreamReadyForEarlyData(client_ref);
  CHECK_STATE(1 /*active*/, 0 /*pending*/, 3 /*connecting capacity*/);

  // Draining existing clients will close the existing CONNECTING client and create a new one.
  EXPECT_CALL(pool_, instantiateActiveClient);
  pool_.drainConnectionsImpl(DrainBehavior::DrainExistingConnections);
  EXPECT_EQ(3u, clients_.size());
  EXPECT_EQ(ActiveClient::State::Draining, client_ref.state());
  // The CONNECTING client should get closed and another new connection should be created.
  EXPECT_EQ(ActiveClient::State::Closed, clients_.front()->state());
  EXPECT_EQ(ActiveClient::State::Connecting, clients_.back()->state());
  CHECK_STATE(1 /*active*/, 0 /*pending*/, 2 /*connecting capacity*/);

  // The 3rd client gets 0-RTT ready.
  clients_.back()->onEvent(Network::ConnectionEvent::ConnectedZeroRtt);
  pool_.onUpstreamReadyForEarlyData(*clients_.back());
  CHECK_STATE(1 /*active*/, 0 /*pending*/, 2 /*connecting capacity*/);

  // Drain again to close the 3rd client.
  pool_.drainConnectionsImpl(Envoy::ConnectionPool::DrainBehavior::DrainAndDelete);
  EXPECT_EQ(ActiveClient::State::Closed, clients_.back()->state());
  clients_.pop_back();

  // Clean up.
  closeStream();
}

// Test that when max_active_requests circuit breaker fires in attachStreamToClient(),
// upstream_rq_active_overflow is incremented and upstream_rq_pending_overflow is not
// (runtime flag enabled by default).
TEST_F(ConnPoolImplDispatcherBaseTest, MaxActiveRequestsOverflow) {
  // Allow 2 concurrent streams per connection so the client stays Ready after the first stream,
  // and cap active requests at 1 so the second newStreamImpl() overflows the circuit breaker.
  concurrent_streams_ = 2;
  cluster_->resetResourceManager(1024, 1024, 1, 1, 1);

  // Attach first stream — rq counter reaches its limit (1/1); client stays Ready.
  newActiveClientAndStream(ActiveClient::State::Ready);

  // Second stream: finds the Ready client, attachStreamToClient() overflows.
  EXPECT_CALL(pool_, onPoolFailure(_, _, ConnectionPool::PoolFailureReason::Overflow, _));
  pool_.newStreamImpl(context_, /*can_send_early_data=*/false);

  EXPECT_EQ(1U, cluster_->traffic_stats_->upstream_rq_active_overflow_.value());
  EXPECT_EQ(0U, cluster_->traffic_stats_->upstream_rq_pending_overflow_.value());

  closeStreamAndDrainClient();
}

// Test legacy behavior: when the runtime flag is disabled, both upstream_rq_active_overflow
// and upstream_rq_pending_overflow are incremented for the max_active_requests path.
TEST_F(ConnPoolImplDispatcherBaseTest, MaxActiveRequestsOverflowLegacy) {
  // Simulate the legacy behavior where skip_pending_overflow_count_on_active_rq is false.
  // We set the cached flag directly since the pool is constructed before the test body runs.
  pool_.setSkipPendingOverflowForTest(false);

  concurrent_streams_ = 2;
  cluster_->resetResourceManager(1024, 1024, 1, 1, 1);

  newActiveClientAndStream(ActiveClient::State::Ready);

  EXPECT_CALL(pool_, onPoolFailure(_, _, ConnectionPool::PoolFailureReason::Overflow, _));
  pool_.newStreamImpl(context_, /*can_send_early_data=*/false);

  EXPECT_EQ(1U, cluster_->traffic_stats_->upstream_rq_active_overflow_.value());
  EXPECT_EQ(1U, cluster_->traffic_stats_->upstream_rq_pending_overflow_.value());

  closeStreamAndDrainClient();
}

// A queue policy factory for the adaptive LIFO queue, so that a test drives its real ordering.
class AdaptiveLifoQueueTestFactory
    : public Extensions::QueuePolicy::QueuePolicyFactory<PendingStream> {
public:
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<envoy::extensions::queue_policy::fifo::v3::FifoQueuePolicyConfig>();
  }

  absl::StatusOr<Extensions::QueuePolicy::QueuePolicyUniquePtr<PendingStream>>
  createQueuePolicy(const Protobuf::Message&, const std::string&,
                    ProtobufMessage::ValidationVisitor&) override {
    // Dispatch newest first once two streams wait, and oldest first again at one.
    return std::make_unique<Extensions::QueuePolicy::AdaptiveLifoQueue<PendingStream>>(
        /*high_watermark=*/2, /*low_watermark=*/1);
  }

  std::string name() const override { return "envoy.queue_policy.adaptive_lifo"; }
};

// Tests of the cluster's pending request timeout. The pool reads the timeout when it is built, so
// each test builds its pool with initialize(). A real dispatcher on simulated time fires the
// pending stream timers. Most tests start with one busy connection, so that a queued stream waits
// for a connection it did not start.
class ConnPoolImplPendingTimeoutTest : public testing::Test {
public:
  ConnPoolImplPendingTimeoutTest()
      : api_(Api::createApiForTest(time_system_)),
        dispatcher_(api_->allocateDispatcher("test_thread")) {}

  ~ConnPoolImplPendingTimeoutTest() override {
    if (pool_ != nullptr) {
      testing::Mock::VerifyAndClearExpectations(pool_.get());
      pool_->destructAllConnections();
    }
  }

  // Builds the pool. With max_connections at one, a stream queued while the only connection is
  // busy waits for a connection it did not start.
  void initialize(std::optional<std::chrono::milliseconds> timeout,
                  std::chrono::milliseconds connect_timeout, uint64_t max_connections = 1,
                  bool newest_first_queue = false) {
    cluster_ = std::make_shared<NiceMock<Upstream::MockClusterInfo>>();
    cluster_->resetResourceManager(max_connections, 1024, 1024, 1, 1);
    if (newest_first_queue) {
      cluster_->pending_rq_queue_policy_ = makeTestQueuePolicyBundle(adaptive_lifo_factory_);
    }
    ON_CALL(*cluster_, pendingRqTimeout()).WillByDefault(Return(timeout));
    ON_CALL(*cluster_, connectTimeout()).WillByDefault(Return(connect_timeout));
    host_ = Upstream::makeTestHost(cluster_, "tcp://127.0.0.1:80");
    pool_ = std::make_unique<NiceMock<TestConnPoolImplBase>>(
        host_, Upstream::ResourcePriority::Default, *dispatcher_, nullptr, nullptr, state_,
        overload_manager_);
    ON_CALL(*pool_, instantiateActiveClient).WillByDefault([this]() -> ActiveClientPtr {
      auto ret = std::make_unique<NiceMock<TestActiveClient>>(*pool_, /*lifetime_stream_limit=*/100,
                                                              /*concurrent_stream_limit=*/1,
                                                              /*supports_early_data=*/false);
      clients_.push_back(ret.get());
      ret->real_host_description_ = descr_;
      return ret;
    });
    ON_CALL(*pool_, onPoolReady(_, _)).WillByDefault([](ActiveClient& client, AttachContext&) {
      TestActiveClient::incrementActiveStreams(client);
    });
  }

  // Starts a connection for busy_context_, connects it and attaches the stream, so that the only
  // connection allowed is busy.
  void startBusyConnection() {
    pool_->newStreamImpl(busy_context_, /*can_send_early_data=*/false);
    ASSERT_EQ(1, clients_.size());
    clients_.back()->onEvent(Network::ConnectionEvent::Connected);
    ASSERT_EQ(1, clients_.back()->active_streams_);
  }

  void closeStream(TestActiveClient& client) {
    --client.active_streams_;
    pool_->onStreamClosed(client, false);
  }

  // Ends every stream on the busy connection, including queued ones it then takes, since the
  // connectivity state requires no active stream at teardown.
  void closeBusyConnectionStreams() {
    while (clients_.front()->active_streams_ > 0) {
      closeStream(*clients_.front());
    }
  }

  void advanceTimeAndRun(uint32_t duration_ms) {
    time_system_.advanceTimeAndRun(std::chrono::milliseconds(duration_ms), *dispatcher_,
                                   Event::Dispatcher::RunType::Block);
  }

  uint64_t pendingTimeouts() const {
    return cluster_->traffic_stats_->upstream_rq_pending_timeout_.value();
  }
  uint64_t pendingActive() const {
    return cluster_->traffic_stats_->upstream_rq_pending_active_.value();
  }

  Event::SimulatedTimeSystemHelper time_system_;
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  NiceMock<Server::MockOverloadManager> overload_manager_;
  Upstream::ClusterConnectivityState state_;
  std::shared_ptr<NiceMock<Upstream::MockHostDescription>> descr_{
      new NiceMock<Upstream::MockHostDescription>()};
  AdaptiveLifoQueueTestFactory adaptive_lifo_factory_;
  std::shared_ptr<Upstream::MockClusterInfo> cluster_;
  Upstream::HostSharedPtr host_;
  std::unique_ptr<NiceMock<TestConnPoolImplBase>> pool_;
  AttachContext busy_context_;
  AttachContext context_;
  std::vector<TestActiveClient*> clients_;
};

// A stream queued behind the busy connection fails with PendingTimeout and the pool's host once
// the timeout passes, and the connection then serves the next queued stream.
TEST_F(ConnPoolImplPendingTimeoutTest, QueuedStreamFailsAndConnectionServesNextStream) {
  initialize(std::chrono::milliseconds(100), std::chrono::milliseconds(50));
  startBusyConnection();
  EXPECT_CALL(*pool_, instantiateActiveClient).Times(0);
  EXPECT_NE(nullptr, pool_->newStreamImpl(context_, /*can_send_early_data=*/false));
  EXPECT_EQ(1U, state_.pending_streams_);
  EXPECT_EQ(1U, pendingActive());

  EXPECT_CALL(*pool_, onPoolFailure(_, _, _, _)).Times(0);
  advanceTimeAndRun(99);
  testing::Mock::VerifyAndClearExpectations(pool_.get());
  EXPECT_EQ(0U, pendingTimeouts());

  const Upstream::HostDescriptionConstSharedPtr pool_host = host_;
  EXPECT_CALL(*pool_,
              onPoolFailure(testing::Eq(pool_host), absl::string_view("pending request timeout"),
                            ConnectionPool::PoolFailureReason::PendingTimeout,
                            testing::Ref(context_)));
  advanceTimeAndRun(1);
  testing::Mock::VerifyAndClearExpectations(pool_.get());
  EXPECT_EQ(1U, pendingTimeouts());
  EXPECT_EQ(0U, state_.pending_streams_);
  EXPECT_EQ(0U, pendingActive());
  EXPECT_EQ(0U, cluster_->traffic_stats_->upstream_rq_cancelled_.value());
  EXPECT_EQ(0U, cluster_->traffic_stats_->upstream_cx_destroy_.value());

  // A retried stream queues again, and takes the connection once the busy stream ends.
  AttachContext retry_context;
  EXPECT_NE(nullptr, pool_->newStreamImpl(retry_context, /*can_send_early_data=*/false));
  EXPECT_CALL(*pool_, onPoolReady(_, testing::Ref(retry_context)))
      .WillOnce([](ActiveClient& client, AttachContext&) {
        TestActiveClient::incrementActiveStreams(client);
      });
  closeStream(*clients_.back());
  EXPECT_EQ(0U, state_.pending_streams_);
  EXPECT_EQ(1U, pendingTimeouts());
  closeStream(*clients_.back());
}

// The timeout is a hard bound, so a stream that started a connection fails at its deadline while
// that connection is still being established. The connection stays, and when it then times out
// connecting no stream is queued to report it, which is the trade-off of a timeout below the
// connect timeout.
TEST_F(ConnPoolImplPendingTimeoutTest, StreamTimesOutWhileItsConnectionIsBeingEstablished) {
  initialize(std::chrono::milliseconds(50), std::chrono::milliseconds(100));
  pool_->newStreamImpl(context_, /*can_send_early_data=*/false);
  ASSERT_EQ(1, clients_.size());

  EXPECT_CALL(*pool_, onPoolFailure(_, _, ConnectionPool::PoolFailureReason::PendingTimeout,
                                    testing::Ref(context_)));
  advanceTimeAndRun(50);
  testing::Mock::VerifyAndClearExpectations(pool_.get());
  EXPECT_EQ(1U, pendingTimeouts());
  EXPECT_EQ(0U, state_.pending_streams_);
  EXPECT_EQ(ActiveClient::State::Connecting, clients_.back()->state());
  EXPECT_EQ(0U, cluster_->traffic_stats_->upstream_cx_destroy_.value());

  EXPECT_CALL(*pool_, onPoolFailure(_, _, _, _)).Times(0);
  advanceTimeAndRun(50);
  EXPECT_EQ(1U, cluster_->traffic_stats_->upstream_cx_connect_timeout_.value());
  EXPECT_EQ(0U, cluster_->traffic_stats_->upstream_rq_pending_failure_eject_.value());
  EXPECT_TRUE(pool_->isIdleImpl());
}

// The connection kept after a stream timed out still fails, with its connect timeout, the streams
// queued for it when that timeout fires, so a caller can charge the host for them.
TEST_F(ConnPoolImplPendingTimeoutTest, KeptConnectionFailsLaterStreamWithConnectTimeout) {
  initialize(std::chrono::milliseconds(50), std::chrono::milliseconds(100));
  pool_->newStreamImpl(context_, /*can_send_early_data=*/false);
  ASSERT_EQ(1, clients_.size());

  EXPECT_CALL(*pool_, onPoolFailure(_, _, ConnectionPool::PoolFailureReason::PendingTimeout,
                                    testing::Ref(context_)));
  advanceTimeAndRun(50);
  testing::Mock::VerifyAndClearExpectations(pool_.get());

  // A stream queued at 80 ms waits for the same connection, whose connect timeout fires at 100 ms.
  advanceTimeAndRun(30);
  AttachContext later_context;
  EXPECT_CALL(*pool_, instantiateActiveClient).Times(0);
  EXPECT_NE(nullptr, pool_->newStreamImpl(later_context, /*can_send_early_data=*/false));
  testing::Mock::VerifyAndClearExpectations(pool_.get());
  EXPECT_CALL(*pool_, onPoolFailure(_, _, ConnectionPool::PoolFailureReason::Timeout,
                                    testing::Ref(later_context)));
  advanceTimeAndRun(20);
  EXPECT_EQ(1U, pendingTimeouts());
  EXPECT_EQ(1U, cluster_->traffic_stats_->upstream_cx_connect_timeout_.value());
  EXPECT_EQ(1U, cluster_->traffic_stats_->upstream_rq_pending_failure_eject_.value());
  EXPECT_EQ(0U, state_.pending_streams_);
}

// With the timeout above the connect timeout, a host that never accepts reaches its connect timeout
// while the stream that started the connection is still queued, so the stream fails as a connect
// timeout that its caller can charge to the host.
TEST_F(ConnPoolImplPendingTimeoutTest, NeverAcceptingHostFailsAsConnectTimeout) {
  initialize(std::chrono::milliseconds(51), std::chrono::milliseconds(50));
  pool_->newStreamImpl(context_, /*can_send_early_data=*/false);
  ASSERT_EQ(1, clients_.size());

  EXPECT_CALL(*pool_, onPoolFailure(_, _, ConnectionPool::PoolFailureReason::Timeout,
                                    testing::Ref(context_)));
  advanceTimeAndRun(50);
  testing::Mock::VerifyAndClearExpectations(pool_.get());
  EXPECT_EQ(1U, cluster_->traffic_stats_->upstream_cx_connect_timeout_.value());
  EXPECT_EQ(1U, cluster_->traffic_stats_->upstream_rq_pending_failure_eject_.value());
  EXPECT_EQ(0U, state_.pending_streams_);

  EXPECT_CALL(*pool_, onPoolFailure(_, _, _, _)).Times(0);
  advanceTimeAndRun(10);
  EXPECT_EQ(0U, pendingTimeouts());
}

// In a pool draining for deletion, the pending timeout of the last queued stream closes the
// connection being established only for it, while the established one keeps its stream.
TEST_F(ConnPoolImplPendingTimeoutTest, DrainingPoolClosesConnectingConnectionOnTimeout) {
  initialize(std::chrono::milliseconds(100), std::chrono::milliseconds(200),
             /*max_connections=*/2);
  startBusyConnection();
  pool_->newStreamImpl(context_, /*can_send_early_data=*/false);
  ASSERT_EQ(2, clients_.size());
  EXPECT_EQ(ActiveClient::State::Connecting, clients_.back()->state());
  pool_->drainConnectionsImpl(Envoy::ConnectionPool::DrainBehavior::DrainAndDelete);
  EXPECT_FALSE(pool_->isIdleImpl());

  EXPECT_CALL(*pool_, onPoolFailure(_, _, ConnectionPool::PoolFailureReason::PendingTimeout,
                                    testing::Ref(context_)));
  advanceTimeAndRun(100);
  testing::Mock::VerifyAndClearExpectations(pool_.get());
  EXPECT_EQ(1U, pendingTimeouts());
  EXPECT_EQ(1U, cluster_->traffic_stats_->upstream_cx_destroy_.value());
  EXPECT_EQ(0U, cluster_->traffic_stats_->upstream_cx_connect_timeout_.value());
  closeBusyConnectionStreams();
}

// In a pool draining for deletion, a stream that times out while another one is still queued
// leaves the connection being established for the one still queued.
TEST_F(ConnPoolImplPendingTimeoutTest, DrainingPoolKeepsConnectingConnectionForQueuedStream) {
  initialize(std::chrono::milliseconds(100), std::chrono::milliseconds(200),
             /*max_connections=*/2);
  startBusyConnection();
  pool_->newStreamImpl(context_, /*can_send_early_data=*/false);
  ASSERT_EQ(2, clients_.size());
  advanceTimeAndRun(50);
  AttachContext second_context;
  pool_->newStreamImpl(second_context, /*can_send_early_data=*/false);
  pool_->drainConnectionsImpl(Envoy::ConnectionPool::DrainBehavior::DrainAndDelete);

  EXPECT_CALL(*pool_, onPoolFailure(_, _, ConnectionPool::PoolFailureReason::PendingTimeout,
                                    testing::Ref(context_)));
  advanceTimeAndRun(50);
  testing::Mock::VerifyAndClearExpectations(pool_.get());
  EXPECT_EQ(1U, state_.pending_streams_);
  // Checked first, since a closed connection's client is freed.
  ASSERT_EQ(0U, cluster_->traffic_stats_->upstream_cx_destroy_.value());
  EXPECT_EQ(ActiveClient::State::Connecting, clients_.back()->state());

  // The last queued stream's timeout then closes the connection being established for it.
  EXPECT_CALL(*pool_, onPoolFailure(_, _, ConnectionPool::PoolFailureReason::PendingTimeout,
                                    testing::Ref(second_context)));
  advanceTimeAndRun(50);
  EXPECT_EQ(2U, pendingTimeouts());
  EXPECT_EQ(1U, cluster_->traffic_stats_->upstream_cx_destroy_.value());
  closeBusyConnectionStreams();
}

// A failure callback may open a new stream and cancel another queued one. The new stream gets its
// own deadline, and the cancelled one leaves no timer.
TEST_F(ConnPoolImplPendingTimeoutTest, FailureCallbackOpensAndCancelsStreams) {
  initialize(std::chrono::milliseconds(100), std::chrono::milliseconds(50));
  startBusyConnection();
  pool_->newStreamImpl(context_, /*can_send_early_data=*/false);
  advanceTimeAndRun(10);
  AttachContext cancelled_context;
  Cancellable* cancelled = pool_->newStreamImpl(cancelled_context, /*can_send_early_data=*/false);
  ASSERT_NE(nullptr, cancelled);

  AttachContext reopened_context;
  EXPECT_CALL(*pool_, onPoolFailure(_, _, ConnectionPool::PoolFailureReason::PendingTimeout,
                                    testing::Ref(context_)))
      .WillOnce([&](const Upstream::HostDescriptionConstSharedPtr&, absl::string_view,
                    ConnectionPool::PoolFailureReason, AttachContext&) {
        EXPECT_NE(nullptr, pool_->newStreamImpl(reopened_context, /*can_send_early_data=*/false));
        cancelled->cancel(ConnectionPool::CancelPolicy::Default);
      });
  advanceTimeAndRun(90);
  testing::Mock::VerifyAndClearExpectations(pool_.get());
  EXPECT_EQ(1U, state_.pending_streams_);
  EXPECT_EQ(1U, cluster_->traffic_stats_->upstream_rq_cancelled_.value());

  // The cancelled stream would have expired at 110 ms. The reopened one expires at 200 ms.
  EXPECT_CALL(*pool_, onPoolFailure(_, _, _, _)).Times(0);
  advanceTimeAndRun(99);
  testing::Mock::VerifyAndClearExpectations(pool_.get());
  EXPECT_CALL(*pool_, onPoolFailure(_, _, ConnectionPool::PoolFailureReason::PendingTimeout,
                                    testing::Ref(reopened_context)));
  advanceTimeAndRun(1);
  EXPECT_EQ(2U, pendingTimeouts());
  EXPECT_EQ(0U, state_.pending_streams_);
  closeBusyConnectionStreams();
}

// A stream that gets a connection before the timeout passes is not failed by it.
TEST_F(ConnPoolImplPendingTimeoutTest, AttachedStreamDoesNotTimeOut) {
  initialize(std::chrono::milliseconds(100), std::chrono::milliseconds(50));
  startBusyConnection();
  pool_->newStreamImpl(context_, /*can_send_early_data=*/false);
  advanceTimeAndRun(50);

  EXPECT_CALL(*pool_, onPoolReady(_, testing::Ref(context_)))
      .WillOnce([](ActiveClient& client, AttachContext&) {
        TestActiveClient::incrementActiveStreams(client);
      });
  closeStream(*clients_.back());
  EXPECT_EQ(0U, state_.pending_streams_);

  EXPECT_CALL(*pool_, onPoolFailure(_, _, _, _)).Times(0);
  advanceTimeAndRun(200);
  EXPECT_EQ(0U, pendingTimeouts());
  closeStream(*clients_.back());
}

// A cancelled stream leaves no timer behind.
TEST_F(ConnPoolImplPendingTimeoutTest, CancelledStreamDoesNotTimeOut) {
  initialize(std::chrono::milliseconds(100), std::chrono::milliseconds(50));
  startBusyConnection();
  Cancellable* handle = pool_->newStreamImpl(context_, /*can_send_early_data=*/false);
  ASSERT_NE(nullptr, handle);
  advanceTimeAndRun(50);
  handle->cancel(ConnectionPool::CancelPolicy::Default);
  EXPECT_EQ(1U, cluster_->traffic_stats_->upstream_rq_cancelled_.value());

  EXPECT_CALL(*pool_, onPoolFailure(_, _, _, _)).Times(0);
  advanceTimeAndRun(200);
  EXPECT_EQ(0U, pendingTimeouts());
  closeBusyConnectionStreams();
}

// A stream failed by a connection failure is not failed again by the timeout.
TEST_F(ConnPoolImplPendingTimeoutTest, PurgedStreamDoesNotTimeOut) {
  initialize(std::chrono::milliseconds(100), std::chrono::milliseconds(50));
  pool_->newStreamImpl(context_, /*can_send_early_data=*/false);
  ASSERT_EQ(1, clients_.size());

  EXPECT_CALL(*pool_,
              onPoolFailure(_, _, ConnectionPool::PoolFailureReason::RemoteConnectionFailure,
                            testing::Ref(context_)));
  clients_.back()->onEvent(Network::ConnectionEvent::RemoteClose);
  testing::Mock::VerifyAndClearExpectations(pool_.get());

  EXPECT_CALL(*pool_, onPoolFailure(_, _, _, _)).Times(0);
  advanceTimeAndRun(200);
  EXPECT_EQ(0U, pendingTimeouts());
}

// Without a configured timeout, a queued stream waits for its connection.
TEST_F(ConnPoolImplPendingTimeoutTest, NoTimeoutConfigured) {
  initialize(std::nullopt, std::chrono::milliseconds(50));
  startBusyConnection();
  pool_->newStreamImpl(context_, /*can_send_early_data=*/false);

  EXPECT_CALL(*pool_, onPoolFailure(_, _, _, _)).Times(0);
  advanceTimeAndRun(5000);
  EXPECT_EQ(0U, pendingTimeouts());
  EXPECT_EQ(1U, state_.pending_streams_);
  closeBusyConnectionStreams();
}

// The pool arms the timer as a stream enters its queue, so a stream that a pool type queues
// through newPendingStream() times out without passing through newStreamImpl().
TEST_F(ConnPoolImplPendingTimeoutTest, StreamQueuedByNewPendingStreamTimesOut) {
  initialize(std::chrono::milliseconds(100), std::chrono::milliseconds(50));
  startBusyConnection();
  ASSERT_NE(nullptr, pool_->newPendingStream(context_, /*can_send_early_data=*/false));
  EXPECT_EQ(1U, state_.pending_streams_);

  EXPECT_CALL(*pool_, onPoolFailure(_, _, ConnectionPool::PoolFailureReason::PendingTimeout,
                                    testing::Ref(context_)));
  advanceTimeAndRun(100);
  EXPECT_EQ(1U, pendingTimeouts());
  EXPECT_EQ(0U, state_.pending_streams_);
  closeBusyConnectionStreams();
}

// The adaptive LIFO policy dispatches the newest stream first once two streams wait, but each
// stream still times out on its own deadline, oldest first.
TEST_F(ConnPoolImplPendingTimeoutTest, AdaptiveLifoQueueTimesEachStreamOnItsOwnDeadline) {
  initialize(std::chrono::milliseconds(100), std::chrono::milliseconds(50), /*max_connections=*/1,
             /*newest_first_queue=*/true);
  startBusyConnection();
  AttachContext first_context;
  AttachContext second_context;
  pool_->newStreamImpl(first_context, /*can_send_early_data=*/false);
  advanceTimeAndRun(40);
  pool_->newStreamImpl(second_context, /*can_send_early_data=*/false);
  EXPECT_EQ(2U, state_.pending_streams_);
  EXPECT_EQ(1U, cluster_->traffic_stats_->upstream_queue_overloaded_.value());

  EXPECT_CALL(*pool_, onPoolFailure(_, _, ConnectionPool::PoolFailureReason::PendingTimeout,
                                    testing::Ref(first_context)));
  advanceTimeAndRun(60);
  testing::Mock::VerifyAndClearExpectations(pool_.get());
  EXPECT_EQ(1U, pendingTimeouts());
  EXPECT_EQ(1U, state_.pending_streams_);
  EXPECT_EQ(0U, cluster_->traffic_stats_->upstream_queue_overloaded_.value());

  EXPECT_CALL(*pool_, onPoolFailure(_, _, ConnectionPool::PoolFailureReason::PendingTimeout,
                                    testing::Ref(second_context)));
  advanceTimeAndRun(40);
  EXPECT_EQ(2U, pendingTimeouts());
  EXPECT_EQ(0U, state_.pending_streams_);
  EXPECT_EQ(0U, pendingActive());
  closeBusyConnectionStreams();
}

// A new stream whose connection cannot be created, or is load shed, fails at once, and the timer
// armed as it entered the queue goes with it.
TEST(ConnPoolImplPendingTimeoutArmTest, FailedOrLoadShedNewStreamLeavesNoTimer) {
  auto cluster = std::make_shared<NiceMock<Upstream::MockClusterInfo>>();
  cluster->resetResourceManager(1024, 1024, 1024, 1, 1);
  ON_CALL(*cluster, pendingRqTimeout()).WillByDefault(Return(std::chrono::milliseconds(100)));
  Upstream::HostSharedPtr host = Upstream::makeTestHost(cluster, "tcp://127.0.0.1:80");
  Upstream::ClusterConnectivityState state;
  AttachContext context;

  {
    NiceMock<Event::MockDispatcher> dispatcher;
    new NiceMock<Event::MockSchedulableCallback>(&dispatcher);
    NiceMock<Server::MockOverloadManager> overload_manager;
    NiceMock<TestConnPoolImplBase> pool(host, Upstream::ResourcePriority::Default, dispatcher,
                                        nullptr, nullptr, state, overload_manager);
    ON_CALL(pool, instantiateActiveClient).WillByDefault([]() -> ActiveClientPtr {
      return nullptr;
    });
    bool timer_destroyed = false;
    auto* timer = new NiceMock<Event::MockTimer>(&dispatcher);
    timer->timer_destroyed_ = &timer_destroyed;
    EXPECT_CALL(pool, onPoolFailure(_, _, ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                                    testing::Ref(context)));
    EXPECT_EQ(nullptr, pool.newStreamImpl(context, /*can_send_early_data=*/false));
    EXPECT_TRUE(timer_destroyed);
  }
  {
    NiceMock<Event::MockDispatcher> dispatcher;
    new NiceMock<Event::MockSchedulableCallback>(&dispatcher);
    NiceMock<Server::MockOverloadManager> overload_manager;
    NiceMock<Server::MockLoadShedPoint> load_shed_point;
    ON_CALL(overload_manager, getLoadShedPoint(_)).WillByDefault(Return(&load_shed_point));
    ON_CALL(load_shed_point, shouldShedLoad()).WillByDefault(Return(true));
    NiceMock<TestConnPoolImplBase> pool(host, Upstream::ResourcePriority::Default, dispatcher,
                                        nullptr, nullptr, state, overload_manager);
    bool timer_destroyed = false;
    auto* timer = new NiceMock<Event::MockTimer>(&dispatcher);
    timer->timer_destroyed_ = &timer_destroyed;
    EXPECT_CALL(pool, onPoolFailure(_, _, ConnectionPool::PoolFailureReason::Overflow,
                                    testing::Ref(context)));
    EXPECT_EQ(nullptr, pool.newStreamImpl(context, /*can_send_early_data=*/false));
    EXPECT_TRUE(timer_destroyed);
  }
  EXPECT_EQ(0U, cluster->traffic_stats_->upstream_rq_pending_timeout_.value());
}

} // namespace ConnectionPool
} // namespace Envoy
