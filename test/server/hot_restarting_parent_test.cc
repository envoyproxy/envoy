#include <cstring>
#include <memory>

#include "envoy/config/metrics/v3/stats.pb.h"

#include "source/common/common/basic_resource_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/hot_restart_drain_tracker.h"
#include "source/common/stats/allocator_impl.h"
#include "source/common/stats/tag_producer_impl.h"
#include "source/common/stats/thread_local_store.h"
#include "source/server/hot_restarting_child.h"
#include "source/server/hot_restarting_parent.h"

#include "test/mocks/api/mocks.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/server/instance.h"
#include "test/mocks/server/listener_manager.h"
#include "test/server/hot_restart_udp_forwarding_test_helper.h"
#include "test/server/utility.h"
#include "test/test_common/logging.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/threadsafe_singleton_injector.h"

#include "gtest/gtest.h"

using testing::AnyNumber;
using testing::InSequence;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace Server {
namespace {

using HotRestartMessage = envoy::HotRestartMessage;

class MockHotRestartMessageSender : public HotRestartMessageSender {
public:
  MOCK_METHOD(void, sendHotRestartMessage, (envoy::HotRestartMessage && msg));
};

class HotRestartingParentTest : public testing::Test, public Event::TestUsingSimulatedTime {
public:
  Network::Address::InstanceConstSharedPtr ipv4_test_addr_1_ =
      Network::Utility::parseInternetAddressAndPortNoThrow("127.0.0.1:12345");
  Network::Address::InstanceConstSharedPtr ipv4_test_addr_2_ =
      Network::Utility::parseInternetAddressAndPortNoThrow("127.0.0.1:54321");
  NiceMock<MockInstance> server_;
  MockHotRestartMessageSender message_sender_;
  HotRestartingParent::Internal hot_restarting_parent_{&server_, message_sender_};
};

TEST_F(HotRestartingParentTest, ShutdownAdmin) {
  EXPECT_CALL(server_, shutdownAdmin());
  EXPECT_CALL(server_, startTimeFirstEpoch()).WillOnce(Return(12345));
  HotRestartMessage message = hot_restarting_parent_.shutdownAdmin();
  EXPECT_EQ(12345, message.reply().shutdown_admin().original_start_time_unix_seconds());
}

TEST_F(HotRestartingParentTest, GetListenSocketsForChildNotFound) {
  MockListenerManager listener_manager;
  std::vector<std::reference_wrapper<Network::ListenerConfig>> listeners;
  EXPECT_CALL(server_, listenerManager()).WillOnce(ReturnRef(listener_manager));
  EXPECT_CALL(listener_manager, listeners(ListenerManager::ListenerState::ACTIVE))
      .WillOnce(Return(listeners));

  HotRestartMessage::Request request;
  request.mutable_pass_listen_socket()->set_address("tcp://127.0.0.1:80");
  HotRestartMessage message = hot_restarting_parent_.getListenSocketsForChild(request);
  EXPECT_EQ(-1, message.reply().pass_listen_socket().fd());
}

TEST_F(HotRestartingParentTest, GetListenSocketsForChildNotBindPort) {
  MockListenerManager listener_manager;
  Network::MockListenerConfig listener_config;
  std::vector<std::reference_wrapper<Network::ListenerConfig>> listeners;
  InSequence s;
  listeners.push_back(std::ref(*static_cast<Network::ListenerConfig*>(&listener_config)));
  EXPECT_CALL(server_, listenerManager()).WillOnce(ReturnRef(listener_manager));
  EXPECT_CALL(listener_manager, listeners(ListenerManager::ListenerState::ACTIVE))
      .WillOnce(Return(listeners));
  EXPECT_CALL(listener_config, listenSocketFactories());
  Network::Address::InstanceConstSharedPtr address =
      std::make_shared<Network::Address::Ipv4Instance>("0.0.0.0", 80);
  EXPECT_CALL(
      *static_cast<Network::MockListenSocketFactory*>(listener_config.socket_factories_[0].get()),
      localAddress())
      .WillOnce(ReturnRef(address));
  EXPECT_CALL(listener_config, bindToPort()).WillOnce(Return(false));

  HotRestartMessage::Request request;
  request.mutable_pass_listen_socket()->set_address("tcp://0.0.0.0:80");
  HotRestartMessage message = hot_restarting_parent_.getListenSocketsForChild(request);
  EXPECT_EQ(-1, message.reply().pass_listen_socket().fd());
}

// Verifies that hot restart socket hand-off succeeds when the network namespace is included
// in the PassListenSocket request, matching the listener's namespaced address.
TEST_F(HotRestartingParentTest, GetListenSocketsForChildNetworkNamespaceMatch) {
  MockListenerManager listener_manager;
  Network::MockListenerConfig listener_config;
  MockOptions options;
  std::vector<std::reference_wrapper<Network::ListenerConfig>> listeners;
  InSequence s;
  listeners.push_back(std::ref(*static_cast<Network::ListenerConfig*>(&listener_config)));
  EXPECT_CALL(server_, listenerManager()).WillOnce(ReturnRef(listener_manager));
  EXPECT_CALL(listener_manager, listeners(ListenerManager::ListenerState::ACTIVE))
      .WillOnce(Return(listeners));
  EXPECT_CALL(listener_config, listenSocketFactories());
  // Create an address with a network namespace set.
  Network::Address::InstanceConstSharedPtr address =
      std::make_shared<Network::Address::Ipv4Instance>(
          "0.0.0.0", 80, nullptr, std::optional<std::string>("/var/run/netns/ns1"));
  EXPECT_CALL(
      *static_cast<Network::MockListenSocketFactory*>(listener_config.socket_factories_[0].get()),
      localAddress())
      .WillOnce(ReturnRef(address));
  EXPECT_CALL(listener_config, bindToPort()).WillOnce(Return(true));
  EXPECT_CALL(
      *static_cast<Network::MockListenSocketFactory*>(listener_config.socket_factories_[0].get()),
      socketType())
      .WillOnce(Return(Network::Socket::Type::Stream));
  EXPECT_CALL(server_, options()).WillOnce(ReturnRef(options));
  EXPECT_CALL(options, concurrency()).WillOnce(Return(1));
  EXPECT_CALL(
      *static_cast<Network::MockListenSocketFactory*>(listener_config.socket_factories_[0].get()),
      getListenSocket(_));

  // The request carries the network namespace, so the resolved address will match.
  HotRestartMessage::Request request;
  request.mutable_pass_listen_socket()->set_address("tcp://0.0.0.0:80");
  request.mutable_pass_listen_socket()->set_network_namespace("/var/run/netns/ns1");
  HotRestartMessage message = hot_restarting_parent_.getListenSocketsForChild(request);
  EXPECT_EQ(0, message.reply().pass_listen_socket().fd());
}

// Verifies that hot restart socket hand-off fails when a different network namespace is
// specified in the request compared to what the listener has configured.
TEST_F(HotRestartingParentTest, GetListenSocketsForChildNetworkNamespaceMismatch) {
  MockListenerManager listener_manager;
  Network::MockListenerConfig listener_config;
  std::vector<std::reference_wrapper<Network::ListenerConfig>> listeners;
  InSequence s;
  listeners.push_back(std::ref(*static_cast<Network::ListenerConfig*>(&listener_config)));
  EXPECT_CALL(server_, listenerManager()).WillOnce(ReturnRef(listener_manager));
  EXPECT_CALL(listener_manager, listeners(ListenerManager::ListenerState::ACTIVE))
      .WillOnce(Return(listeners));
  EXPECT_CALL(listener_config, listenSocketFactories());
  // Create an address with a network namespace set.
  Network::Address::InstanceConstSharedPtr address =
      std::make_shared<Network::Address::Ipv4Instance>(
          "0.0.0.0", 80, nullptr, std::optional<std::string>("/var/run/netns/ns1"));
  EXPECT_CALL(
      *static_cast<Network::MockListenSocketFactory*>(listener_config.socket_factories_[0].get()),
      localAddress())
      .WillOnce(ReturnRef(address));

  // The request carries a different namespace, so the address won't match.
  HotRestartMessage::Request request;
  request.mutable_pass_listen_socket()->set_address("tcp://0.0.0.0:80");
  request.mutable_pass_listen_socket()->set_network_namespace("/var/run/netns/ns2");
  HotRestartMessage message = hot_restarting_parent_.getListenSocketsForChild(request);
  EXPECT_EQ(-1, message.reply().pass_listen_socket().fd());
}

// Verifies that hot restart socket hand-off fails when the request carries a namespace
// but the listener has no namespace configured (nullopt != optional("ns1")).
TEST_F(HotRestartingParentTest, GetListenSocketsForChildNamespaceRequestNoNamespaceListener) {
  MockListenerManager listener_manager;
  Network::MockListenerConfig listener_config;
  std::vector<std::reference_wrapper<Network::ListenerConfig>> listeners;
  InSequence s;
  listeners.push_back(std::ref(*static_cast<Network::ListenerConfig*>(&listener_config)));
  EXPECT_CALL(server_, listenerManager()).WillOnce(ReturnRef(listener_manager));
  EXPECT_CALL(listener_manager, listeners(ListenerManager::ListenerState::ACTIVE))
      .WillOnce(Return(listeners));
  EXPECT_CALL(listener_config, listenSocketFactories());
  // Create an address without a network namespace.
  Network::Address::InstanceConstSharedPtr address =
      std::make_shared<Network::Address::Ipv4Instance>("0.0.0.0", 80);
  EXPECT_CALL(
      *static_cast<Network::MockListenSocketFactory*>(listener_config.socket_factories_[0].get()),
      localAddress())
      .WillOnce(ReturnRef(address));

  // The request carries a namespace but the listener doesn't have one, so they won't match.
  HotRestartMessage::Request request;
  request.mutable_pass_listen_socket()->set_address("tcp://0.0.0.0:80");
  request.mutable_pass_listen_socket()->set_network_namespace("/var/run/netns/ns1");
  HotRestartMessage message = hot_restarting_parent_.getListenSocketsForChild(request);
  EXPECT_EQ(-1, message.reply().pass_listen_socket().fd());
}

TEST_F(HotRestartingParentTest, GetListenSocketsForChildSocketType) {
  MockListenerManager listener_manager;
  Network::MockListenerConfig tcp_listener_config;
  Network::MockListenerConfig udp_listener_config;
  MockOptions options;
  std::vector<std::reference_wrapper<Network::ListenerConfig>> listeners;
  InSequence s;

  listeners.push_back(std::ref(*static_cast<Network::ListenerConfig*>(&tcp_listener_config)));
  listeners.push_back(std::ref(*static_cast<Network::ListenerConfig*>(&udp_listener_config)));

  EXPECT_CALL(server_, listenerManager()).WillOnce(ReturnRef(listener_manager));
  EXPECT_CALL(listener_manager, listeners(ListenerManager::ListenerState::ACTIVE))
      .WillOnce(Return(listeners));
  Network::Address::InstanceConstSharedPtr address =
      std::make_shared<Network::Address::Ipv4Instance>("0.0.0.0", 80);
  EXPECT_CALL(tcp_listener_config, listenSocketFactories());
  EXPECT_CALL(*static_cast<Network::MockListenSocketFactory*>(
                  tcp_listener_config.socket_factories_[0].get()),
              localAddress())
      .WillOnce(ReturnRef(address));
  EXPECT_CALL(tcp_listener_config, bindToPort()).WillOnce(Return(true));
  EXPECT_CALL(*static_cast<Network::MockListenSocketFactory*>(
                  tcp_listener_config.socket_factories_[0].get()),
              socketType())
      .WillOnce(Return(Network::Socket::Type::Stream));

  EXPECT_CALL(udp_listener_config, listenSocketFactories());
  EXPECT_CALL(*static_cast<Network::MockListenSocketFactory*>(
                  udp_listener_config.socket_factories_[0].get()),
              localAddress())
      .WillOnce(ReturnRef(address));
  EXPECT_CALL(udp_listener_config, bindToPort()).WillOnce(Return(true));
  EXPECT_CALL(*static_cast<Network::MockListenSocketFactory*>(
                  udp_listener_config.socket_factories_[0].get()),
              socketType())
      .WillOnce(Return(Network::Socket::Type::Datagram));

  EXPECT_CALL(server_, options()).WillOnce(ReturnRef(options));
  EXPECT_CALL(options, concurrency()).WillOnce(Return(1));
  EXPECT_CALL(*static_cast<Network::MockListenSocketFactory*>(
                  udp_listener_config.socket_factories_[0].get()),
              getListenSocket(_));

  HotRestartMessage::Request request;
  request.mutable_pass_listen_socket()->set_address("udp://0.0.0.0:80");
  HotRestartMessage message = hot_restarting_parent_.getListenSocketsForChild(request);
  EXPECT_EQ(0, message.reply().pass_listen_socket().fd());
}

TEST_F(HotRestartingParentTest, GetListenSocketsWithMultipleAddresses) {
  Network::SocketSharedPtr socket = std::make_shared<NiceMock<Network::MockListenSocket>>();
  MockListenerManager listener_manager;
  Network::MockListenerConfig udp_listener_config;
  MockOptions options;
  std::vector<std::reference_wrapper<Network::ListenerConfig>> listeners;
  InSequence s;

  // Add one more socket factory to mimic two addresses in the listener.
  udp_listener_config.socket_factories_.emplace_back(
      std::make_unique<Network::MockListenSocketFactory>());
  listeners.push_back(std::ref(*static_cast<Network::ListenerConfig*>(&udp_listener_config)));

  EXPECT_CALL(server_, listenerManager()).WillOnce(ReturnRef(listener_manager));
  EXPECT_CALL(listener_manager, listeners(ListenerManager::ListenerState::ACTIVE))
      .WillOnce(Return(listeners));
  Network::Address::InstanceConstSharedPtr address =
      std::make_shared<Network::Address::Ipv4Instance>("0.0.0.0", 80);
  Network::Address::InstanceConstSharedPtr alt_address(
      new Network::Address::Ipv4Instance("0.0.0.0", 8080));

  EXPECT_CALL(udp_listener_config, listenSocketFactories());
  EXPECT_CALL(*static_cast<Network::MockListenSocketFactory*>(
                  udp_listener_config.socket_factories_[0].get()),
              localAddress())
      .WillOnce(ReturnRef(alt_address));

  EXPECT_CALL(*static_cast<Network::MockListenSocketFactory*>(
                  udp_listener_config.socket_factories_[1].get()),
              localAddress())
      .WillOnce(ReturnRef(address));
  EXPECT_CALL(udp_listener_config, bindToPort()).WillOnce(Return(true));
  EXPECT_CALL(*static_cast<Network::MockListenSocketFactory*>(
                  udp_listener_config.socket_factories_[1].get()),
              socketType())
      .WillOnce(Return(Network::Socket::Type::Datagram));

  EXPECT_CALL(server_, options()).WillOnce(ReturnRef(options));
  EXPECT_CALL(options, concurrency()).WillOnce(Return(1));
  EXPECT_CALL(*static_cast<Network::MockListenSocketFactory*>(
                  udp_listener_config.socket_factories_[1].get()),
              getListenSocket(_))
      .WillOnce(Return(socket));

  HotRestartMessage::Request request;
  request.mutable_pass_listen_socket()->set_address("udp://0.0.0.0:80");
  HotRestartMessage message = hot_restarting_parent_.getListenSocketsForChild(request);
  EXPECT_EQ(0, message.reply().pass_listen_socket().fd());
}

TEST_F(HotRestartingParentTest, GetListenSocketsForChildUnixDomainSocket) {
  MockListenerManager listener_manager;
  Network::MockListenerConfig listener_config;
  std::vector<std::reference_wrapper<Network::ListenerConfig>> listeners;
  Network::Address::InstanceConstSharedPtr local_address =
      *Network::Address::PipeInstance::create("domain.socket");
  MockOptions options;
  InSequence s;

  listeners.push_back(std::ref(*static_cast<Network::ListenerConfig*>(&listener_config)));

  EXPECT_CALL(server_, listenerManager()).WillOnce(ReturnRef(listener_manager));
  EXPECT_CALL(listener_manager, listeners(ListenerManager::ListenerState::ACTIVE))
      .WillOnce(Return(listeners));
  EXPECT_CALL(listener_config, listenSocketFactories());
  EXPECT_CALL(
      *static_cast<Network::MockListenSocketFactory*>(listener_config.socket_factories_[0].get()),
      localAddress())
      .WillOnce(ReturnRef(local_address));
  EXPECT_CALL(listener_config, bindToPort()).WillOnce(Return(true));
  EXPECT_CALL(
      *static_cast<Network::MockListenSocketFactory*>(listener_config.socket_factories_[0].get()),
      socketType())
      .WillOnce(Return(Network::Socket::Type::Stream));

  EXPECT_CALL(server_, options()).WillOnce(ReturnRef(options));
  EXPECT_CALL(options, concurrency()).WillOnce(Return(1));
  EXPECT_CALL(
      *static_cast<Network::MockListenSocketFactory*>(listener_config.socket_factories_[0].get()),
      getListenSocket(_));

  HotRestartMessage::Request request;
  request.mutable_pass_listen_socket()->set_address("unix://domain.socket");
  HotRestartMessage message = hot_restarting_parent_.getListenSocketsForChild(request);
  EXPECT_EQ(0, message.reply().pass_listen_socket().fd());
}

TEST_F(HotRestartingParentTest, ExportStatsToChild) {
  Stats::TestUtil::TestStore store;
  MockListenerManager listener_manager;
  EXPECT_CALL(server_, listenerManager()).WillRepeatedly(ReturnRef(listener_manager));
  EXPECT_CALL(listener_manager, numConnections()).WillRepeatedly(Return(0));
  EXPECT_CALL(server_, stats()).WillRepeatedly(ReturnRef(store));

  {
    store.counter("c1").inc();
    store.counter("c2").add(2);
    store.gauge("g0", Stats::Gauge::ImportMode::Accumulate).set(0);
    store.gauge("g1", Stats::Gauge::ImportMode::Accumulate).set(123);
    store.gauge("g2", Stats::Gauge::ImportMode::Accumulate).set(456);
    HotRestartMessage::Reply::Stats stats;
    hot_restarting_parent_.exportStatsToChild(&stats);
    EXPECT_EQ(1, stats.counter_deltas().at("c1"));
    EXPECT_EQ(2, stats.counter_deltas().at("c2"));
    EXPECT_EQ(0, stats.gauges().at("g0"));
    EXPECT_EQ(123, stats.gauges().at("g1"));
    EXPECT_EQ(456, stats.gauges().at("g2"));
  }
  // When a counter has not changed since its last export, it should not be included in the message.
  {
    store.counter("c2").add(2);
    store.gauge("g1", Stats::Gauge::ImportMode::Accumulate).add(1);
    store.gauge("g2", Stats::Gauge::ImportMode::Accumulate).sub(1);
    HotRestartMessage::Reply::Stats stats;
    hot_restarting_parent_.exportStatsToChild(&stats);
    EXPECT_EQ(stats.counter_deltas().end(), stats.counter_deltas().find("c1"));
    EXPECT_EQ(2, stats.counter_deltas().at("c2")); // 4 is the value, but 2 is the delta
    EXPECT_EQ(0, stats.gauges().at("g0"));
    EXPECT_EQ(124, stats.gauges().at("g1"));
    EXPECT_EQ(455, stats.gauges().at("g2"));
  }

  // When a counter and gauge are not used, they should not be included in the message.
  {
    store.counter("unused_counter");
    store.counter("used_counter").inc();
    store.gauge("unused_gauge", Stats::Gauge::ImportMode::Accumulate);
    store.gauge("used_gauge", Stats::Gauge::ImportMode::Accumulate).add(1);
    HotRestartMessage::Reply::Stats stats;
    hot_restarting_parent_.exportStatsToChild(&stats);
    EXPECT_EQ(stats.counter_deltas().end(), stats.counter_deltas().find("unused_counter"));
    EXPECT_EQ(1, stats.counter_deltas().at("used_counter"));
    EXPECT_EQ(stats.gauges().end(), stats.counter_deltas().find("unused_gauge"));
    EXPECT_EQ(1, stats.gauges().at("used_gauge"));
  }
}

TEST_F(HotRestartingParentTest, RetainDynamicStats) {
  MockListenerManager listener_manager;
  Stats::SymbolTableImpl parent_symbol_table;
  Stats::TestUtil::TestStore parent_store(parent_symbol_table);

  EXPECT_CALL(server_, listenerManager()).WillRepeatedly(ReturnRef(listener_manager));
  EXPECT_CALL(listener_manager, numConnections()).WillRepeatedly(Return(0));
  EXPECT_CALL(server_, stats()).WillRepeatedly(ReturnRef(parent_store));

  HotRestartMessage::Reply::Stats stats_proto;
  {
    Stats::StatNameDynamicPool dynamic(parent_store.symbolTable());
    parent_store.counter("c1").inc();
    parent_store.rootScope()->counterFromStatName(dynamic.add("c2")).inc();
    parent_store.gauge("g1", Stats::Gauge::ImportMode::Accumulate).set(123);
    parent_store.rootScope()
        ->gaugeFromStatName(dynamic.add("g2"), Stats::Gauge::ImportMode::Accumulate)
        .set(42);
    hot_restarting_parent_.exportStatsToChild(&stats_proto);
  }

  {
    Stats::SymbolTableImpl child_symbol_table;
    Stats::TestUtil::TestStore child_store(child_symbol_table);
    Stats::StatNameDynamicPool dynamic(child_store.symbolTable());
    Stats::Counter& c1 = child_store.counter("c1");
    Stats::Counter& c2 = child_store.rootScope()->counterFromStatName(dynamic.add("c2"));
    Stats::Gauge& g1 = child_store.gauge("g1", Stats::Gauge::ImportMode::Accumulate);
    Stats::Gauge& g2 = child_store.rootScope()->gaugeFromStatName(
        dynamic.add("g2"), Stats::Gauge::ImportMode::Accumulate);

    HotRestartingChild hot_restarting_child(0, 0, testDomainSocketName(), 0, false, false);
    hot_restarting_child.mergeParentStats(child_store, stats_proto);
    EXPECT_EQ(1, c1.value());
    EXPECT_EQ(1, c2.value());
    EXPECT_EQ(123, g1.value());
    EXPECT_EQ(42, g2.value());
  }
}

// Tag metadata is exported only for stats whose tags did not come from tag extraction (tracked
// via Metric::noTagExtraction()): extracted tags are reproduced by the child's own tag
// extraction during the merge, so re-transmitting them would only bloat the transfer.
// Programmatic tags (whose values are embedded in the flat name) are the ones that need the
// metadata.
TEST_F(HotRestartingParentTest, ExportsTagMetadataOnlyForProgrammaticTags) {
  MockListenerManager listener_manager;
  EXPECT_CALL(server_, listenerManager()).WillRepeatedly(ReturnRef(listener_manager));
  EXPECT_CALL(listener_manager, numConnections()).WillRepeatedly(Return(0));

  Stats::SymbolTableImpl symbol_table;
  Stats::AllocatorImpl alloc(symbol_table);
  Stats::ThreadLocalStoreImpl store(alloc);
  // Install a tag producer with the default extraction regexes, as the production bootstrap does.
  envoy::config::metrics::v3::StatsConfig stats_config;
  auto producer_or = Stats::TagProducerImpl::createTagProducer(stats_config, {});
  ASSERT_TRUE(producer_or.ok());
  store.setTagProducer(std::move(*producer_or));
  EXPECT_CALL(server_, stats()).WillRepeatedly(ReturnRef(store));

  // Tags produced by regex extraction: the child re-derives them, so no metadata is expected.
  Stats::Counter& extracted_counter =
      store.rootScope()->counterFromString("cluster.foo.upstream_cx_total");
  extracted_counter.inc();
  ASSERT_FALSE(extracted_counter.tags().empty()); // Sanity check: extraction produced tags.
  EXPECT_FALSE(extracted_counter.noTagExtraction());

  // Programmatic tags: not re-derivable, so metadata is expected.
  Stats::StatNamePool pool(symbol_table);
  const Stats::StatNameTagVector tags{{pool.add("source"), pool.add("svc-a")}};
  Stats::Counter& programmatic_counter =
      store.rootScope()->counterFromStatNameWithTags(pool.add("custom.requests_total"), tags);
  programmatic_counter.inc();
  EXPECT_TRUE(programmatic_counter.noTagExtraction());
  Stats::Gauge& programmatic_gauge = store.rootScope()->gaugeFromStatNameWithTags(
      pool.add("custom.active_connections"), tags, Stats::Gauge::ImportMode::Accumulate);
  programmatic_gauge.set(5);
  EXPECT_TRUE(programmatic_gauge.noTagExtraction());

  HotRestartMessage::Reply::Stats stats;
  hot_restarting_parent_.exportStatsToChild(&stats);

  EXPECT_EQ(stats.counter_tags().end(), stats.counter_tags().find(extracted_counter.name()));

  auto counter_iter = stats.counter_tags().find(programmatic_counter.name());
  ASSERT_NE(stats.counter_tags().end(), counter_iter);
  EXPECT_EQ("custom.requests_total", counter_iter->second.base_name());
  ASSERT_EQ(1, counter_iter->second.tags_size());
  EXPECT_EQ("source", counter_iter->second.tags(0).name());
  EXPECT_EQ("svc-a", counter_iter->second.tags(0).value());

  auto gauge_iter = stats.gauge_tags().find(programmatic_gauge.name());
  ASSERT_NE(stats.gauge_tags().end(), gauge_iter);
  EXPECT_EQ("custom.active_connections", gauge_iter->second.base_name());
  ASSERT_EQ(1, gauge_iter->second.tags_size());
}

// End-to-end through the export/merge protocol: programmatic tags recorded by the parent are
// re-applied to the stats the child creates during the merge, and the child's own tagged
// creation resolves to the merged stat.
TEST_F(HotRestartingParentTest, TagMetadataAppliedToMergedStats) {
  MockListenerManager listener_manager;
  EXPECT_CALL(server_, listenerManager()).WillRepeatedly(ReturnRef(listener_manager));
  EXPECT_CALL(listener_manager, numConnections()).WillRepeatedly(Return(0));

  Stats::SymbolTableImpl parent_symbol_table;
  Stats::AllocatorImpl parent_alloc(parent_symbol_table);
  Stats::ThreadLocalStoreImpl parent_store(parent_alloc);
  EXPECT_CALL(server_, stats()).WillRepeatedly(ReturnRef(parent_store));

  Stats::StatNamePool parent_pool(parent_symbol_table);
  const Stats::StatNameTagVector parent_tags{{parent_pool.add("source"), parent_pool.add("svc-a")}};
  Stats::Counter& parent_counter = parent_store.rootScope()->counterFromStatNameWithTags(
      parent_pool.add("custom.requests_total"), parent_tags);
  parent_counter.add(7);
  const std::string full_name = parent_counter.name();

  HotRestartMessage::Reply::Stats stats_proto;
  hot_restarting_parent_.exportStatsToChild(&stats_proto);

  Stats::SymbolTableImpl child_symbol_table;
  Stats::TestUtil::TestStore child_store(child_symbol_table);
  HotRestartingChild hot_restarting_child(0, 0, testDomainSocketName(), 0, false, false);
  hot_restarting_child.mergeParentStats(child_store, stats_proto);

  Stats::StatNamePool child_pool(child_symbol_table);
  const Stats::StatNameTagVector child_tags{{child_pool.add("source"), child_pool.add("svc-a")}};
  Stats::Counter& child_counter = child_store.rootScope()->counterFromStatNameWithTags(
      child_pool.add("custom.requests_total"), child_tags);
  EXPECT_EQ(full_name, child_counter.name());
  EXPECT_EQ(7, child_counter.value());
  EXPECT_EQ("custom.requests_total", child_counter.tagExtractedName());
  ASSERT_EQ(1, child_counter.tags().size());
  EXPECT_EQ("source", child_counter.tags()[0].name_);
  EXPECT_EQ("svc-a", child_counter.tags()[0].value_);
  // The merged stat is marked as carrying programmatic tags, so when this child later becomes
  // the parent of another hot restart it exports the tag metadata again.
  EXPECT_TRUE(child_counter.noTagExtraction());
}

// With the runtime feature disabled the child ignores the transmitted tag metadata and falls
// back to the legacy name-derived behavior: the tags collapse into the metric name.
TEST_F(HotRestartingParentTest, TagMetadataIgnoredWhenRuntimeFlagDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.hot_restart_propagate_stat_tags", "false"}});

  MockListenerManager listener_manager;
  EXPECT_CALL(server_, listenerManager()).WillRepeatedly(ReturnRef(listener_manager));
  EXPECT_CALL(listener_manager, numConnections()).WillRepeatedly(Return(0));

  Stats::SymbolTableImpl parent_symbol_table;
  Stats::AllocatorImpl parent_alloc(parent_symbol_table);
  Stats::ThreadLocalStoreImpl parent_store(parent_alloc);
  EXPECT_CALL(server_, stats()).WillRepeatedly(ReturnRef(parent_store));

  Stats::StatNamePool parent_pool(parent_symbol_table);
  const Stats::StatNameTagVector parent_tags{{parent_pool.add("source"), parent_pool.add("svc-a")}};
  Stats::Counter& parent_counter = parent_store.rootScope()->counterFromStatNameWithTags(
      parent_pool.add("custom.requests_total"), parent_tags);
  parent_counter.add(7);
  const std::string full_name = parent_counter.name();

  HotRestartMessage::Reply::Stats stats_proto;
  hot_restarting_parent_.exportStatsToChild(&stats_proto);
  EXPECT_EQ(1, stats_proto.counter_tags().size());

  Stats::SymbolTableImpl child_symbol_table;
  Stats::TestUtil::TestStore child_store(child_symbol_table);
  HotRestartingChild hot_restarting_child(0, 0, testDomainSocketName(), 0, false, false);
  hot_restarting_child.mergeParentStats(child_store, stats_proto);

  // Legacy behavior: the merged counter is keyed by the full mangled name with no tags.
  Stats::Counter& merged = child_store.counter(full_name);
  EXPECT_EQ(7, merged.value());
  EXPECT_EQ(full_name, merged.tagExtractedName());
  EXPECT_TRUE(merged.tags().empty());
}

MATCHER_P(UdpPacketHandlerPtrIs, expected_handler, "") {
  bool matched = arg->non_dispatched_udp_packet_handler_.ptr() == expected_handler;
  if (!matched) {
    *result_listener << "\n&non_dispatched_udp_packet_handler_ == "
                     << arg->non_dispatched_udp_packet_handler_.ptr()
                     << "\nexpected_handler == " << expected_handler;
  }
  return matched;
}

TEST_F(HotRestartingParentTest, DrainListeners) {
  EXPECT_CALL(server_, drainListeners(UdpPacketHandlerPtrIs(&hot_restarting_parent_)));
  hot_restarting_parent_.drainListeners();
}

class HotRestartingParentReadinessTest : public HotRestartingParentTest {
public:
  HotRestartingParentReadinessTest() {
    ON_CALL(server_.listener_manager_, listeners(ListenerManager::ListenerState::ALL))
        .WillByDefault(Return(
            std::vector<std::reference_wrapper<Network::ListenerConfig>>{std::ref(listener_)}));
    ON_CALL(server_.options_, concurrency()).WillByDefault(Return(1));
    ON_CALL(listener_, openConnections()).WillByDefault(ReturnRef(connections_));
    EXPECT_CALL(
        *static_cast<Network::MockListenSocketFactory*>(listener_.socket_factories_[0].get()),
        getListenSocket(_))
        .WillRepeatedly(Return(listener_.socket_));
    static_cast<Network::MockListenSocket*>(listener_.socket_.get())->socket_is_open_ = false;
  }

  HotRestartMessage::Reply::DrainStatus drainStatus(bool stop_udp_listeners = false) {
    HotRestartMessage::Request::DrainStatus request;
    request.set_stop_udp_listeners(stop_udp_listeners);
    HotRestartMessage::Reply::DrainStatus status;
    hot_restarting_parent_.exportDrainStatusToChild(&status, request, udp_forwarding_flushed_);
    return status;
  }

  // Makes listener_ a UDP listener whose socket the child inherits, and returns the passed fd.
  int passUdpSocketToChild() {
    ON_CALL(listener_, udpListenerConfig())
        .WillByDefault(Return(Network::UdpListenerConfigOptRef{udp_config_}));
    ON_CALL(server_.listener_manager_, listeners(ListenerManager::ListenerState::ACTIVE))
        .WillByDefault(Return(
            std::vector<std::reference_wrapper<Network::ListenerConfig>>{std::ref(listener_)}));
    auto& factory =
        *static_cast<Network::MockListenSocketFactory*>(listener_.socket_factories_[0].get());
    EXPECT_CALL(factory, localAddress()).WillRepeatedly(ReturnRef(udp_address_));
    EXPECT_CALL(factory, socketType()).WillRepeatedly(Return(Network::Socket::Type::Datagram));
    ON_CALL(listener_, bindToPort()).WillByDefault(Return(true));
    return hot_restarting_parent_.getListenSocketsForChild(udp_socket_request_)
        .reply()
        .pass_listen_socket()
        .fd();
  }

  // Readiness must hold for two consecutive checks.
  bool readyToTerminate() {
    drainStatus();
    return drainStatus().ready_to_terminate();
  }

  NiceMock<Network::MockListenerConfig> listener_;
  BasicResourceLimitImpl connections_;
  NiceMock<Network::MockUdpListenerConfig> udp_config_;
  Network::Address::InstanceConstSharedPtr udp_address_ =
      std::make_shared<Network::Address::Ipv4Instance>("0.0.0.0", 80);
  HotRestartMessage::Request udp_socket_request_ = [] {
    HotRestartMessage::Request request;
    request.mutable_pass_listen_socket()->set_address("udp://0.0.0.0:80");
    return request;
  }();
  bool udp_forwarding_flushed_{true};
};

TEST_F(HotRestartingParentReadinessTest, WaitsForDrainAndConnections) {
  EXPECT_FALSE(readyToTerminate());
  hot_restarting_parent_.drainListeners();
  EXPECT_FALSE(drainStatus().ready_to_terminate());
  EXPECT_TRUE(drainStatus().ready_to_terminate());
  ON_CALL(server_.listener_manager_, numConnections()).WillByDefault(Return(1));
  EXPECT_FALSE(readyToTerminate());
  ON_CALL(server_.listener_manager_, numConnections()).WillByDefault(Return(0));
  EXPECT_TRUE(readyToTerminate());
  connections_.inc();
  EXPECT_FALSE(readyToTerminate());
  connections_.dec();
  EXPECT_TRUE(readyToTerminate());
}

TEST_F(HotRestartingParentReadinessTest, WaitsForPendingWorkAndUdpForwarding) {
  hot_restarting_parent_.drainListeners();
  {
    Network::HotRestartDrainTracker::Scope pending(
        Network::HotRestartDrainTracker::get(server_.serverFactoryContext().singletonManager()));
    EXPECT_FALSE(readyToTerminate());
  }
  udp_forwarding_flushed_ = false;
  EXPECT_FALSE(readyToTerminate());
  udp_forwarding_flushed_ = true;
  EXPECT_TRUE(readyToTerminate());
}

TEST_F(HotRestartingParentReadinessTest, OtherServerDrainWorkDoesNotDelayTermination) {
  NiceMock<MockInstance> other_server;
  Network::HotRestartDrainTracker::Scope pending(
      Network::HotRestartDrainTracker::get(other_server.serverFactoryContext().singletonManager()));
  hot_restarting_parent_.drainListeners();
  EXPECT_TRUE(readyToTerminate());
}

TEST_F(HotRestartingParentReadinessTest, DisabledUdpHandoffKeepsShutdownTimeout) {
  TestScopedRuntime runtime;
  runtime.mergeValues({{"envoy.reloadable_features.udp_hot_restart_session_handoff", "false"}});
  hot_restarting_parent_.drainListeners();
  passUdpSocketToChild();
  EXPECT_CALL(server_.listener_manager_, stopListeners(_, _, _)).Times(0);
  EXPECT_FALSE(readyToTerminate());
  EXPECT_FALSE(drainStatus().udp_listeners_drained());
}

TEST_F(HotRestartingParentReadinessTest, WaitsForWarmingListeners) {
  hot_restarting_parent_.drainListeners();
  ON_CALL(server_.listener_manager_, listeners(ListenerManager::ListenerState::WARMING))
      .WillByDefault(Return(
          std::vector<std::reference_wrapper<Network::ListenerConfig>>{std::ref(listener_)}));
  EXPECT_FALSE(readyToTerminate());
}

TEST_F(HotRestartingParentReadinessTest, WaitsForUdpHandoffAndWorkerStops) {
  hot_restarting_parent_.drainListeners();
  passUdpSocketToChild();
  auto worker = std::make_unique<Network::HotRestartDrainTracker::Scope>(
      Network::HotRestartDrainTracker::get(server_.serverFactoryContext().singletonManager()));
  EXPECT_CALL(server_.listener_manager_,
              stopListeners(ListenerManager::StopListenersType::All, _, _))
      .WillOnce([](auto, const Network::ExtraShutdownListenerOptions& options, auto) {
        EXPECT_TRUE(options.non_dispatched_udp_packet_handler_.has_value());
        EXPECT_TRUE(options.check_hot_restart_drain_);
      })
      .WillOnce([&](auto, auto&, auto) { worker.reset(); });
  EXPECT_FALSE(drainStatus().udp_listeners_drained());
  HotRestartMessage::Reply::DrainStatus status = drainStatus();
  EXPECT_TRUE(status.udp_listeners_drained());
  EXPECT_FALSE(status.ready_to_terminate());

  std::function<void()> workers_stopped;
  EXPECT_CALL(server_.listener_manager_,
              stopListeners(ListenerManager::StopListenersType::All, _, _))
      .WillOnce([&](auto, const Network::ExtraShutdownListenerOptions& options,
                    std::function<void()> completion) {
        EXPECT_TRUE(options.stop_udp_reading_);
        workers_stopped = std::move(completion);
      });
  EXPECT_FALSE(drainStatus(true).ready_to_terminate());
  workers_stopped();
  workers_stopped = nullptr;
  EXPECT_FALSE(drainStatus(true).ready_to_terminate());
  status = drainStatus(true);
  EXPECT_TRUE(status.ready_to_terminate());
  EXPECT_FALSE(status.udp_listeners_drained());
}

TEST_F(HotRestartingParentReadinessTest, StopsPassingUdpSocketsOnceChildTakesOver) {
  hot_restarting_parent_.drainListeners();
  EXPECT_NE(-1, passUdpSocketToChild());
  EXPECT_CALL(server_.listener_manager_, stopListeners(_, _, _));
  drainStatus(true);
  EXPECT_EQ(-1, hot_restarting_parent_.getListenSocketsForChild(udp_socket_request_)
                    .reply()
                    .pass_listen_socket()
                    .fd());
}

TEST_F(HotRestartingParentReadinessTest, WaitsForTimeoutWhenChildDoesNotInheritEveryUdpSocket) {
  hot_restarting_parent_.drainListeners();
  ON_CALL(server_.options_, concurrency()).WillByDefault(Return(2));
  EXPECT_CALL(*static_cast<Network::MockListenSocketFactory*>(listener_.socket_factories_[0].get()),
              getListenSocket(1))
      .WillRepeatedly(Return(std::make_shared<NiceMock<Network::MockListenSocket>>()));
  passUdpSocketToChild();
  EXPECT_CALL(server_.listener_manager_, stopListeners(_, _, _)).Times(0);
  EXPECT_FALSE(readyToTerminate());
  EXPECT_FALSE(drainStatus().udp_listeners_drained());
}

TEST_F(HotRestartingParentReadinessTest, WaitsForTimeoutWhenChildDoesNotInheritEveryUdpListener) {
  hot_restarting_parent_.drainListeners();
  passUdpSocketToChild();
  NiceMock<Network::MockListenerConfig> uninherited;
  ON_CALL(uninherited, udpListenerConfig())
      .WillByDefault(Return(Network::UdpListenerConfigOptRef{udp_config_}));
  EXPECT_CALL(
      *static_cast<Network::MockListenSocketFactory*>(uninherited.socket_factories_[0].get()),
      getListenSocket(_))
      .WillRepeatedly(Return(uninherited.socket_));
  ON_CALL(server_.listener_manager_, listeners(ListenerManager::ListenerState::ALL))
      .WillByDefault(Return(std::vector<std::reference_wrapper<Network::ListenerConfig>>{
          std::ref(listener_), std::ref(uninherited)}));
  EXPECT_CALL(server_.listener_manager_, stopListeners(_, _, _)).Times(0);
  EXPECT_FALSE(readyToTerminate());
  EXPECT_FALSE(drainStatus().udp_listeners_drained());
}

TEST_F(HotRestartingParentReadinessTest, NeverReadyWithRestoredDestinationHandoff) {
  hot_restarting_parent_.drainListeners();
  ON_CALL(listener_, handOffRestoredDestinationConnections()).WillByDefault(Return(true));
  EXPECT_FALSE(readyToTerminate());
}

TEST_F(HotRestartingParentReadinessTest, NeverReadyWithInternalListener) {
  class MockInternalListenerConfig : public Network::InternalListenerConfig {
  public:
    MOCK_METHOD(Network::InternalListenerRegistry&, internalListenerRegistry, ());
  };
  testing::StrictMock<MockInternalListenerConfig> internal_config;
  ON_CALL(listener_, internalListenerConfig())
      .WillByDefault(Return(Network::InternalListenerConfigOptRef{internal_config}));
  hot_restarting_parent_.drainListeners();
  EXPECT_FALSE(readyToTerminate());
}

TEST_F(HotRestartingParentReadinessTest, LogsBlockingReasonPeriodicallyAfterDrainingStarts) {
  ON_CALL(server_.listener_manager_, numConnections()).WillByDefault(Return(1));
  EXPECT_LOG_NOT_CONTAINS("info", "hot restart parent is still draining", drainStatus());
  hot_restarting_parent_.drainListeners();
  EXPECT_LOG_CONTAINS("info", "downstream connections remain", drainStatus());
  EXPECT_LOG_NOT_CONTAINS("info", "hot restart parent is still draining", drainStatus());
  simTime().advanceTimeWait(std::chrono::seconds(30));
  EXPECT_LOG_CONTAINS("info", "downstream connections remain", drainStatus());
}

TEST_F(HotRestartingParentReadinessTest, WaitsForEveryWorkerAcceptorToClose) {
  hot_restarting_parent_.drainListeners();
  ON_CALL(server_.options_, concurrency()).WillByDefault(Return(2));
  auto second_socket = std::make_shared<NiceMock<Network::MockListenSocket>>();
  EXPECT_CALL(*static_cast<Network::MockListenSocketFactory*>(listener_.socket_factories_[0].get()),
              getListenSocket(1))
      .WillRepeatedly(Return(second_socket));
  auto& first_socket = *static_cast<Network::MockListenSocket*>(listener_.socket_.get());
  first_socket.socket_is_open_ = true;
  EXPECT_FALSE(readyToTerminate());
  first_socket.socket_is_open_ = false;
  EXPECT_FALSE(readyToTerminate());
  second_socket->socket_is_open_ = false;
  EXPECT_TRUE(readyToTerminate());
}

TEST_F(HotRestartingParentTest, UdpPacketIsForwarded) {
  uint32_t worker_index = 12; // arbitrary index
  Network::UdpRecvData packet;
  std::string msg = "hello";
  packet.addresses_.local_ = ipv4_test_addr_1_;
  packet.addresses_.peer_ = ipv4_test_addr_2_;
  packet.buffer_ = std::make_unique<Buffer::OwnedImpl>(msg);
  packet.receive_time_ = MonotonicTime(std::chrono::microseconds(1234567890));
  envoy::HotRestartMessage expected_msg;
  auto* expected_packet = expected_msg.mutable_request()->mutable_forwarded_udp_packet();
  expected_packet->set_local_addr("udp://127.0.0.1:12345");
  expected_packet->set_peer_addr("udp://127.0.0.1:54321");
  expected_packet->set_payload(msg);
  expected_packet->set_receive_time_epoch_microseconds(1234567890);
  expected_packet->set_worker_index(worker_index);
  expected_packet->set_listener_addr("udp://127.0.0.1:12345");
  EXPECT_CALL(message_sender_, sendHotRestartMessage(ProtoEq(expected_msg)));
  hot_restarting_parent_.handle(worker_index, *ipv4_test_addr_1_, packet);
}

// The forwarded packet carries the listener's bind address and network namespace rather than
// only the packet's destination, so the child can resolve the right listener for transparent
// sockets and for listeners bound to the same address in different namespaces.
TEST_F(HotRestartingParentTest, UdpPacketIsForwardedWithListenerAddressAndNamespace) {
  uint32_t worker_index = 3;
  Network::UdpRecvData packet;
  std::string msg = "hello";
  // Transparent socket: the destination is not the bind address.
  packet.addresses_.local_ = *Network::Utility::resolveUrl("udp://10.0.0.5:12345");
  packet.addresses_.peer_ = ipv4_test_addr_2_;
  packet.buffer_ = std::make_unique<Buffer::OwnedImpl>(msg);
  packet.receive_time_ = MonotonicTime(std::chrono::microseconds(42));
  auto listener_address = Network::Utility::resolveUrl("udp://0.0.0.0:12345")
                              .value()
                              ->withNetworkNamespace("/run/netns/pod");
  envoy::HotRestartMessage expected_msg;
  auto* expected_packet = expected_msg.mutable_request()->mutable_forwarded_udp_packet();
  expected_packet->set_local_addr("udp://10.0.0.5:12345");
  expected_packet->set_peer_addr("udp://127.0.0.1:54321");
  expected_packet->set_payload(msg);
  expected_packet->set_receive_time_epoch_microseconds(42);
  expected_packet->set_worker_index(worker_index);
  expected_packet->set_listener_addr("udp://0.0.0.0:12345");
  expected_packet->set_network_namespace("/run/netns/pod");
  EXPECT_CALL(message_sender_, sendHotRestartMessage(ProtoEq(expected_msg)));
  hot_restarting_parent_.handle(worker_index, *listener_address, packet);
}

// The parent's side of the hot restart deadlock: forwarding a UDP packet to the child must never
// block the parent's main thread on the child's socket, since that thread also has to answer the
// child's requests, which the child's main thread waits for.
class HotRestartingParentUdpForwardingTest : public testing::Test {
public:
  void SetUp() override {
    EXPECT_CALL(os_sys_calls_, bind(_, _, _)).Times(2);
    EXPECT_CALL(os_sys_calls_, close(_)).Times(2);
    EXPECT_CALL(os_sys_calls_, setsockopt_(_, SOL_SOCKET, _, _, _)).Times(AnyNumber());
    parent_ = std::make_unique<HotRestartingParent>(0, 0, socket_path_, 0);
    helper_ = std::make_unique<HotRestartParentUdpForwardingTestHelper>(*parent_);
    EXPECT_CALL(dispatcher_, createFileEvent_(_, _, _, Event::FileReadyType::Read))
        .WillOnce(testing::DoAll(testing::SaveArg<1>(&main_file_ready_callback_), Return(nullptr)));
    retry_timer_ = new NiceMock<Event::MockTimer>(&dispatcher_);
    parent_->initialize(dispatcher_, server_);
  }
  void TearDown() override { parent_.reset(); }

  envoy::HotRestartMessage forwardedPacket(uint64_t payload_size) {
    envoy::HotRestartMessage msg;
    auto* packet = msg.mutable_request()->mutable_forwarded_udp_packet();
    packet->set_local_addr("udp://127.0.0.1:1234");
    packet->set_peer_addr("udp://127.0.0.1:4321");
    packet->set_payload(std::string(payload_size, 'x'));
    return msg;
  }
  bool socketIsNonBlocking() const {
    return (fcntl(helper_->udpForwardingSocketFd(), F_GETFL) & O_NONBLOCK) != 0;
  }
  uint64_t counter(absl::string_view name) {
    return server_.stats_store_.counterFromString(std::string(name)).value();
  }
  uint64_t forwarded() { return counter("server.hot_restart_udp_forwarding_datagrams"); }
  uint64_t retries() { return counter("server.hot_restart_udp_forwarding_retries"); }
  uint64_t dropped() { return counter("server.hot_restart_udp_forwarding_dropped"); }

  std::string socket_path_ = testDomainSocketName();
  Api::MockOsSysCalls os_sys_calls_;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls{&os_sys_calls_};
  NiceMock<Event::MockDispatcher> dispatcher_;
  NiceMock<MockInstance> server_;
  Event::FileReadyCb main_file_ready_callback_;
  NiceMock<Event::MockTimer>* retry_timer_{};
  std::unique_ptr<HotRestartingParent> parent_;
  std::unique_ptr<HotRestartParentUdpForwardingTestHelper> helper_;
};

TEST_F(HotRestartingParentUdpForwardingTest, ForwardsWithoutBlockingWhenChildSocketHasRoom) {
  EXPECT_CALL(os_sys_calls_, sendmsg(_, _, _)).WillOnce([](int, const msghdr* msg, int flags) {
    EXPECT_EQ(flags & MSG_DONTWAIT, MSG_DONTWAIT);
    return Api::SysCallSizeResult{static_cast<ssize_t>(msg->msg_iov[0].iov_len), 0};
  });
  parent_->sendHotRestartMessage(forwardedPacket(100));
  EXPECT_EQ(helper_->queuedDatagrams(), 0);
  EXPECT_TRUE(socketIsNonBlocking());
  EXPECT_EQ(forwarded(), 1);
  EXPECT_EQ(retries(), 0);
  EXPECT_EQ(dropped(), 0);
}

TEST_F(HotRestartingParentUdpForwardingTest, DrainStatusReplyToleratesExitedChild) {
  HotRestartMessage request;
  request.mutable_request()->mutable_drain_status();
  std::string serialized;
  ASSERT_TRUE(request.SerializeToString(&serialized));
  const uint64_t length = htobe64(serialized.size());
  std::string wire(reinterpret_cast<const char*>(&length), sizeof(length));
  wire += serialized;
  EXPECT_CALL(os_sys_calls_, recvmsg(_, _, _))
      .WillOnce([&](int, msghdr* message, int) {
        EXPECT_LE(wire.size(), message->msg_iov[0].iov_len);
        memcpy(message->msg_iov[0].iov_base, wire.data(), wire.size());
        message->msg_controllen = 0;
        message->msg_flags = 0;
        return Api::SysCallSizeResult{static_cast<ssize_t>(wire.size()), 0};
      })
      .WillOnce(Return(Api::SysCallSizeResult{-1, EAGAIN}));
  EXPECT_CALL(os_sys_calls_, sendmsg(_, _, _))
      .WillOnce(Return(Api::SysCallSizeResult{-1, ECONNREFUSED}));
  EXPECT_TRUE(main_file_ready_callback_(Event::FileReadyType::Read).ok());
}

TEST_F(HotRestartingParentUdpForwardingTest, QueuesWhenChildSocketIsFullAndRetriesOnTimer) {
  const auto tracker =
      Network::HotRestartDrainTracker::get(server_.serverFactoryContext().singletonManager());
  Event::PostCb posted;
  EXPECT_CALL(dispatcher_, post(_))
      .WillOnce([&](Event::PostCb callback) { posted = std::move(callback); })
      .WillRepeatedly([](Event::PostCb callback) { callback(); });
  {
    Network::HotRestartDrainTracker::Scope worker(tracker);
    parent_->sendHotRestartMessage(forwardedPacket(100));
  }
  EXPECT_EQ(helper_->queuedDatagrams(), 0);
  EXPECT_TRUE(tracker->hasPendingWork());

  // The child's socket is full: the datagram is kept and retried shortly, without waiting.
  EXPECT_CALL(os_sys_calls_, sendmsg(_, _, _)).WillOnce([](int, const msghdr*, int) {
    return Api::SysCallSizeResult{-1, EAGAIN};
  });
  EXPECT_CALL(*retry_timer_, enableTimer(HotRestartingParent::UDP_FORWARDING_RETRY_INTERVAL, _));
  posted();
  posted = nullptr;
  EXPECT_FALSE(tracker->hasPendingWork());
  EXPECT_EQ(helper_->queuedDatagrams(), 1);
  EXPECT_TRUE(socketIsNonBlocking());

  // A second packet queues behind the first; the flush attempt sends neither yet.
  EXPECT_CALL(os_sys_calls_, sendmsg(_, _, _)).WillOnce([](int, const msghdr*, int) {
    return Api::SysCallSizeResult{-1, EAGAIN};
  });
  EXPECT_CALL(*retry_timer_, enableTimer(HotRestartingParent::UDP_FORWARDING_RETRY_INTERVAL, _));
  parent_->sendHotRestartMessage(forwardedPacket(200));
  EXPECT_EQ(helper_->queuedDatagrams(), 2);

  // The child drained its socket: the retry sends both, in order.
  std::vector<size_t> sent_sizes;
  EXPECT_CALL(os_sys_calls_, sendmsg(_, _, _))
      .Times(2)
      .WillRepeatedly([&sent_sizes](int, const msghdr* msg, int) {
        sent_sizes.push_back(msg->msg_iov[0].iov_len);
        return Api::SysCallSizeResult{static_cast<ssize_t>(msg->msg_iov[0].iov_len), 0};
      });
  retry_timer_->invokeCallback();
  EXPECT_EQ(helper_->queuedDatagrams(), 0);
  ASSERT_EQ(sent_sizes.size(), 2);
  EXPECT_LT(sent_sizes[0], sent_sizes[1]);
  EXPECT_EQ(forwarded(), 2);
  EXPECT_EQ(retries(), 2);
  EXPECT_EQ(dropped(), 0);
}

// After shutdown() there is no retry timer: a packet that finds the child's socket full stays
// queued (and is dropped with the stream) without anything being scheduled.
TEST_F(HotRestartingParentUdpForwardingTest, QueuesWithoutRetryingAfterShutdown) {
  parent_->shutdown();
  EXPECT_CALL(os_sys_calls_, sendmsg(_, _, _)).WillOnce([](int, const msghdr*, int) {
    return Api::SysCallSizeResult{-1, EAGAIN};
  });
  parent_->sendHotRestartMessage(forwardedPacket(100));
  EXPECT_EQ(helper_->queuedDatagrams(), 1);
  EXPECT_EQ(forwarded(), 0);
  EXPECT_EQ(retries(), 1);
  EXPECT_EQ(dropped(), 0);
}

TEST_F(HotRestartingParentUdpForwardingTest, QueuesAMultiDatagramMessageWhole) {
  // A payload longer than one datagram is sent as a chain of datagrams that must not be split
  // by a would-block: the child cannot recover from a partial message.
  EXPECT_CALL(os_sys_calls_, sendmsg(_, _, _)).WillOnce([](int, const msghdr*, int) {
    return Api::SysCallSizeResult{-1, EAGAIN};
  });
  parent_->sendHotRestartMessage(forwardedPacket(5000));
  EXPECT_EQ(helper_->queuedDatagrams(), 2);

  // The first datagram goes, the second would block: it stays queued for the next retry.
  {
    InSequence s;
    EXPECT_CALL(os_sys_calls_, sendmsg(_, _, _)).WillOnce([](int, const msghdr* msg, int) {
      EXPECT_EQ(msg->msg_iov[0].iov_len, 4096);
      return Api::SysCallSizeResult{static_cast<ssize_t>(msg->msg_iov[0].iov_len), 0};
    });
    EXPECT_CALL(os_sys_calls_, sendmsg(_, _, _)).WillOnce([](int, const msghdr*, int) {
      return Api::SysCallSizeResult{-1, EAGAIN};
    });
  }
  retry_timer_->invokeCallback();
  EXPECT_EQ(helper_->queuedDatagrams(), 1);

  EXPECT_CALL(os_sys_calls_, sendmsg(_, _, _)).WillOnce([](int, const msghdr* msg, int) {
    EXPECT_LT(msg->msg_iov[0].iov_len, 4096);
    return Api::SysCallSizeResult{static_cast<ssize_t>(msg->msg_iov[0].iov_len), 0};
  });
  retry_timer_->invokeCallback();
  EXPECT_EQ(helper_->queuedDatagrams(), 0);
}

TEST_F(HotRestartingParentUdpForwardingTest, DropsTheQueueWhenChildIsGone) {
  // ECONNREFUSED means the child's socket no longer exists: nothing to retry, and above all
  // nothing to sleep or crash for on the parent's main thread.
  EXPECT_CALL(os_sys_calls_, sendmsg(_, _, _)).WillOnce([](int, const msghdr*, int) {
    return Api::SysCallSizeResult{-1, EAGAIN};
  });
  parent_->sendHotRestartMessage(forwardedPacket(100));
  EXPECT_CALL(os_sys_calls_, sendmsg(_, _, _)).WillOnce([](int, const msghdr*, int) {
    return Api::SysCallSizeResult{-1, ECONNREFUSED};
  });
  EXPECT_CALL(*retry_timer_, enableTimer(_, _)).Times(0);
  EXPECT_LOG_CONTAINS("error", "hot restart non-blocking sendmsg() failed",
                      parent_->sendHotRestartMessage(forwardedPacket(100)));
  EXPECT_EQ(helper_->queuedDatagrams(), 0);
  EXPECT_EQ(helper_->queuedBytes(), 0);
  EXPECT_EQ(forwarded(), 0);
  EXPECT_EQ(dropped(), 2);
}

TEST_F(HotRestartingParentUdpForwardingTest, DropsNewPacketsWhenTheQueueIsFull) {
  EXPECT_CALL(os_sys_calls_, sendmsg(_, _, _)).WillRepeatedly([](int, const msghdr*, int) {
    return Api::SysCallSizeResult{-1, EAGAIN};
  });
  const uint64_t payload_size = 60000;
  uint64_t accepted = 0;
  while (helper_->queuedBytes() + payload_size <= RpcStream::MAX_SEND_QUEUE_BYTES) {
    parent_->sendHotRestartMessage(forwardedPacket(payload_size));
    accepted++;
  }
  EXPECT_GT(accepted, 1);
  const uint64_t queued_before = helper_->queuedDatagrams();
  EXPECT_LOG_CONTAINS("warning", "hot restart udp forwarding queue is full",
                      parent_->sendHotRestartMessage(forwardedPacket(payload_size)));
  EXPECT_EQ(helper_->queuedDatagrams(), queued_before);
  EXPECT_LE(helper_->queuedBytes(), RpcStream::MAX_SEND_QUEUE_BYTES);
  EXPECT_EQ(dropped(), 1);
  EXPECT_EQ(forwarded(), 0);
}

} // namespace
} // namespace Server
} // namespace Envoy
