#include <memory>
#include <string>
#include <tuple>

#include "envoy/config/endpoint/v3/load_report.pb.h"
#include "envoy/service/load_stats/v3/lrs.pb.h"

#include "source/common/network/address_impl.h"
#include "source/common/upstream/host_utility.h"
#include "source/common/upstream/load_stats_reporter_impl.h"

#include "test/common/upstream/utility.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/grpc/mocks.h"
#include "test/mocks/local_info/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/mocks/upstream/cluster_priority_set.h"
#include "test/mocks/upstream/host_set.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::AtLeast;
using testing::InSequence;
using testing::NiceMock;
using testing::Return;

// The tests in this file provide just coverage over some corner cases in error handling. The test
// for the happy path for LoadStatsReporterImpl is provided in
// //test/integration:load_stats_reporter.
namespace Envoy {
namespace Upstream {
namespace {

// The data plane updates a host's load stats first and then marks the host load updates of the
// cluster (see HostLoadUpdates). The mock hosts used in these tests are not wired to their
// cluster, so the tests have to do the same by hand.
void recordHostLoadUpdate(const Cluster& cluster) { cluster.info()->hostLoadUpdates().mark(); }

// Charges an issued request without leaving rq_active_ incremented (for tests that simulate
// completed requests or isolate rq_total_).
void chargeRequestTotalOnly(const HostDescription& host) {
  HostUtility::chargeRequestIssued(host);
  host.stats().rq_active_.dec();
}

// Base of the fixtures below, which run every test with the skipping of idle clusters
// (envoy.restart_features.lrs_skip_idle_clusters) both enabled and disabled. The reports must
// be identical in both cases.
class LoadStatsReporterImplTestBase : public testing::Test {
public:
  explicit LoadStatsReporterImplTestBase(bool skip_idle_clusters)
      : skip_idle_clusters_(skip_idle_clusters), retry_timer_(new Event::MockTimer()),
        response_timer_(new Event::MockTimer()), async_client_(new Grpc::MockAsyncClient()) {
    scoped_runtime_.mergeValues(
        {{"envoy.restart_features.lrs_skip_idle_clusters", skip_idle_clusters ? "true" : "false"}});
  }

  bool skipIdleClusters() const { return skip_idle_clusters_; }

  void TearDown() override {
    if (load_stats_reporter_ != nullptr) {
      // Validate that LoadStatsReporterImpl correctly shuts down by disabling
      // timers and resetting the stream.
      EXPECT_CALL(*retry_timer_, disableTimer());
      EXPECT_CALL(*response_timer_, disableTimer());
      EXPECT_CALL(async_stream_, resetStream());
      load_stats_reporter_.reset();
    }
  }

  void createLoadStatsReporter() {
    InSequence s;
    EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce([this](Event::TimerCb timer_cb) {
      retry_timer_cb_ = timer_cb;
      return retry_timer_;
    });
    EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce([this](Event::TimerCb timer_cb) {
      response_timer_cb_ = timer_cb;
      return response_timer_;
    });
    load_stats_reporter_ = std::make_unique<LoadStatsReporterImpl>(
        local_info_, cm_, *stats_store_.rootScope(), Grpc::RawAsyncClientPtr(async_client_),
        dispatcher_);
  }

  void expectSendMessage(
      const std::vector<envoy::config::endpoint::v3::ClusterStats>& expected_cluster_stats) {
    envoy::service::load_stats::v3::LoadStatsRequest expected_request;
    expected_request.mutable_node()->MergeFrom(local_info_.node());
    expected_request.mutable_node()->add_client_features("envoy.lrs.supports_send_all_clusters");
    std::copy(expected_cluster_stats.begin(), expected_cluster_stats.end(),
              Protobuf::RepeatedPtrFieldBackInserter(expected_request.mutable_cluster_stats()));
    EXPECT_CALL(
        async_stream_,
        sendMessageRaw_(Grpc::ProtoBufferEqIgnoreRepeatedFieldOrdering(expected_request), false));
  }

  void deliverLoadStatsResponse(const std::vector<std::string>& cluster_names,
                                bool report_endpoint_granularity = false,
                                bool send_all_clusters = false) {
    std::unique_ptr<envoy::service::load_stats::v3::LoadStatsResponse> response(
        new envoy::service::load_stats::v3::LoadStatsResponse());
    response->mutable_load_reporting_interval()->set_seconds(42);
    response->set_report_endpoint_granularity(report_endpoint_granularity);
    response->set_send_all_clusters(send_all_clusters);
    std::copy(cluster_names.begin(), cluster_names.end(),
              Protobuf::RepeatedPtrFieldBackInserter(response->mutable_clusters()));

    EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
    load_stats_reporter_->onReceiveMessage(std::move(response));
  }

  void
  addEndpointStatExpectation(envoy::config::endpoint::v3::UpstreamEndpointStats* endpoint_stats,
                             const std::string& metric_name, uint64_t rq_count,
                             double total_value) {
    auto* metric = endpoint_stats->add_load_metric_stats();
    metric->set_metric_name(metric_name);
    metric->set_num_requests_finished_with_metric(rq_count);
    metric->set_total_metric_value(total_value);
  }

  void setDropOverload(envoy::config::endpoint::v3::ClusterStats& cluster_stats, uint64_t count) {
    auto* dropped_request = cluster_stats.add_dropped_requests();
    dropped_request->set_category("drop_overload");
    dropped_request->set_dropped_count(count);
  }

  // Returns the ClusterStats that are expected to be reported for a cluster without hosts that
  // dropped the given number of requests during the given measurement interval.
  envoy::config::endpoint::v3::ClusterStats
  makeClusterStats(const std::string& cluster_name, uint64_t total_dropped_requests,
                   std::chrono::microseconds load_report_interval) {
    envoy::config::endpoint::v3::ClusterStats cluster_stats;
    cluster_stats.set_cluster_name(cluster_name);
    cluster_stats.set_total_dropped_requests(total_dropped_requests);
    cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(load_report_interval.count()));
    return cluster_stats;
  }

  // Adds cluster to the active clusters of cm_ under the given name. Unlike stubbing
  // getActiveCluster() on its own, this keeps clusters(), forEachActiveCluster(),
  // getActiveCluster() and the name of the cluster consistent with each other, as they are for a
  // real cluster manager.
  void addActiveCluster(const std::string& name, MockClusterMockPrioritySet& cluster) {
    cluster.info_->name_ = name;
    cluster_info_maps_.active_clusters_.emplace(name, cluster);
    ON_CALL(cm_, clusters()).WillByDefault([this]() { return cluster_info_maps_; });
    ON_CALL(cm_, getActiveCluster(_))
        .WillByDefault([this](absl::string_view cluster_name) -> OptRef<const Upstream::Cluster> {
          const auto it = cluster_info_maps_.active_clusters_.find(cluster_name);
          if (it == cluster_info_maps_.active_clusters_.end()) {
            return std::nullopt;
          }
          return it->second.get();
        });
  }

  // Removes a cluster that was added with addActiveCluster() from the active clusters of cm_.
  void removeActiveCluster(const std::string& name) {
    cluster_info_maps_.active_clusters_.erase(name);
  }

  // Expects that the hosts of host_set are (not) visited by the next load report, depending on
  // whether idle clusters are skipped. The expectation is verified and cleared by
  // verifyHostVisitExpectations().
  void expectHostsVisited(MockHostSet& host_set, bool visited_when_skipping_idle_clusters) {
    if (visited_when_skipping_idle_clusters || !skipIdleClusters()) {
      EXPECT_CALL(host_set, hostsPerLocality()).Times(AtLeast(1));
    } else {
      EXPECT_CALL(host_set, hostsPerLocality()).Times(0);
    }
    host_sets_with_expectations_.push_back(&host_set);
  }

  void verifyHostVisitExpectations() {
    for (MockHostSet* host_set : host_sets_with_expectations_) {
      testing::Mock::VerifyAndClearExpectations(host_set);
    }
    host_sets_with_expectations_.clear();
  }

  // Records a successful request with custom load metrics on host, which belongs to cluster.
  static void addStats(const Cluster& cluster, const HostSharedPtr& host, double a, double b = 0,
                       double c = 0, double d = 0) {
    chargeRequestTotalOnly(*host);
    HostUtility::chargeRequestSuccess(*host);
    host->loadMetricStats().add("metric_a", a);
    if (b != 0) {
      host->loadMetricStats().add("metric_b", b);
    }
    if (c != 0) {
      host->loadMetricStats().add("metric_c", c);
    }
    if (d != 0) {
      host->loadMetricStats().add("metric_d", d);
    }
    recordHostLoadUpdate(cluster);
  }

  const bool skip_idle_clusters_;
  TestScopedRuntime scoped_runtime_;
  Event::SimulatedTimeSystem time_system_;
  NiceMock<Upstream::MockClusterManager> cm_;
  // The active clusters of cm_, see addActiveCluster().
  ClusterManager::ClusterInfoMaps cluster_info_maps_;
  Event::MockDispatcher dispatcher_;
  Stats::IsolatedStoreImpl stats_store_;
  Event::MockTimer* retry_timer_;
  Event::TimerCb retry_timer_cb_;
  Event::MockTimer* response_timer_;
  Event::TimerCb response_timer_cb_;
  Grpc::MockAsyncStream async_stream_;
  Grpc::MockAsyncClient* async_client_;
  NiceMock<LocalInfo::MockLocalInfo> local_info_;
  std::unique_ptr<LoadStatsReporterImpl> load_stats_reporter_;
  std::vector<MockHostSet*> host_sets_with_expectations_;
};

// The tests of this fixture are run with the skipping of idle clusters enabled and disabled.
class LoadStatsReporterImplTest : public LoadStatsReporterImplTestBase,
                                  public testing::WithParamInterface<bool> {
public:
  LoadStatsReporterImplTest() : LoadStatsReporterImplTestBase(GetParam()) {}
};

INSTANTIATE_TEST_SUITE_P(SkipIdleClusters, LoadStatsReporterImplTest, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "SkipIdleClusters" : "VisitAllClusters";
                         });

// Validate that stream creation results in a timer based retry.
TEST_P(LoadStatsReporterImplTest, StreamCreationFailure) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(nullptr));
  EXPECT_CALL(*retry_timer_, enableTimer(_, _));
  createLoadStatsReporter();
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  retry_timer_cb_();
}

TEST_P(LoadStatsReporterImplTest, TestPubSub) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  EXPECT_CALL(async_stream_, sendMessageRaw_(_, _));
  createLoadStatsReporter();
  deliverLoadStatsResponse({"foo"});

  EXPECT_CALL(async_stream_, sendMessageRaw_(_, _));
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  deliverLoadStatsResponse({"bar"});

  EXPECT_CALL(async_stream_, sendMessageRaw_(_, _));
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate treatment of existing clusters across updates.
TEST_P(LoadStatsReporterImplTest, ExistingClusters) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  // Initially, we have no clusters to report on.
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(3));
  // Start reporting on foo.
  NiceMock<MockClusterMockPrioritySet> foo_cluster;
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(2);
  foo_cluster.info_->eds_service_name_ = "bar";
  NiceMock<MockClusterMockPrioritySet> bar_cluster;
  addActiveCluster("foo", foo_cluster);
  addActiveCluster("bar", bar_cluster);
  deliverLoadStatsResponse({"foo"});
  // Initial stats report for foo on timer tick.
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(5);
  foo_cluster.info_->load_report_stats_.upstream_rq_drop_overload_.add(7);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    envoy::config::endpoint::v3::ClusterStats foo_cluster_stats;
    foo_cluster_stats.set_cluster_name("foo");
    foo_cluster_stats.set_cluster_service_name("bar");
    // The requests dropped before foo was tracked are not reported.
    foo_cluster_stats.set_total_dropped_requests(5);
    setDropOverload(foo_cluster_stats, 7);
    foo_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(1));
    expectSendMessage({foo_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // Some traffic on foo/bar in between previous request and next response.
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  bar_cluster.info_->load_report_stats_.upstream_rq_drop_overload_.add(5);

  // Start reporting on bar.
  time_system_.advanceTimeWait(std::chrono::microseconds(2));
  deliverLoadStatsResponse({"foo", "bar"});
  // Stats report foo/bar on timer tick.
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  bar_cluster.info_->load_report_stats_.upstream_rq_drop_overload_.add(3);
  time_system_.advanceTimeWait(std::chrono::microseconds(22));
  {
    envoy::config::endpoint::v3::ClusterStats foo_cluster_stats;
    foo_cluster_stats.set_cluster_name("foo");
    foo_cluster_stats.set_cluster_service_name("bar");
    foo_cluster_stats.set_total_dropped_requests(2);
    foo_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(24));
    envoy::config::endpoint::v3::ClusterStats bar_cluster_stats;
    bar_cluster_stats.set_cluster_name("bar");
    // The requests dropped before bar was tracked are not reported.
    bar_cluster_stats.set_total_dropped_requests(1);
    setDropOverload(bar_cluster_stats, 3);
    bar_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(22));
    expectSendMessage({bar_cluster_stats, foo_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // Some traffic on foo/bar in between previous request and next response.
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  bar_cluster.info_->load_report_stats_.upstream_rq_drop_overload_.add(1);

  // Stop reporting on foo.
  deliverLoadStatsResponse({"bar"});
  // Stats report for bar on timer tick.
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(5);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(5);
  bar_cluster.info_->load_report_stats_.upstream_rq_drop_overload_.add(7);
  time_system_.advanceTimeWait(std::chrono::microseconds(5));
  {
    envoy::config::endpoint::v3::ClusterStats bar_cluster_stats;
    bar_cluster_stats.set_cluster_name("bar");
    bar_cluster_stats.set_total_dropped_requests(6);
    setDropOverload(bar_cluster_stats, 8);
    bar_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(5));
    expectSendMessage({bar_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // Some traffic on foo/bar in between previous request and next response.
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  foo_cluster.info_->load_report_stats_.upstream_rq_drop_overload_.add(8);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  bar_cluster.info_->load_report_stats_.upstream_rq_drop_overload_.add(3);

  // Start tracking foo again, we should forget earlier history for foo.
  time_system_.advanceTimeWait(std::chrono::microseconds(10));
  deliverLoadStatsResponse({"foo", "bar"});
  // Stats report foo/bar on timer tick.
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  foo_cluster.info_->load_report_stats_.upstream_rq_drop_overload_.add(9);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  bar_cluster.info_->load_report_stats_.upstream_rq_drop_overload_.add(4);
  time_system_.advanceTimeWait(std::chrono::microseconds(4));
  {
    envoy::config::endpoint::v3::ClusterStats foo_cluster_stats;
    foo_cluster_stats.set_cluster_name("foo");
    foo_cluster_stats.set_cluster_service_name("bar");
    // The requests dropped before foo was tracked again are not reported.
    foo_cluster_stats.set_total_dropped_requests(1);
    setDropOverload(foo_cluster_stats, 9);
    foo_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(4));
    envoy::config::endpoint::v3::ClusterStats bar_cluster_stats;
    bar_cluster_stats.set_cluster_name("bar");
    bar_cluster_stats.set_total_dropped_requests(2);
    setDropOverload(bar_cluster_stats, 7);
    bar_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(14));
    expectSendMessage({bar_cluster_stats, foo_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

HostSharedPtr makeTestHost(const std::string& hostname,
                           const ::envoy::config::core::v3::Locality& locality) {
  const auto host = std::make_shared<NiceMock<::Envoy::Upstream::MockHost>>();
  ON_CALL(*host, hostname()).WillByDefault(::testing::ReturnRef(hostname));
  ON_CALL(*host, locality()).WillByDefault(::testing::ReturnRef(locality));

  // Use a concrete Ipv4Instance instead of a mock address
  auto address = std::make_shared<Envoy::Network::Address::Ipv4Instance>("127.0.0.1", 80);
  ON_CALL(*host, address()).WillByDefault(::testing::Return(address));
  return host;
}

void addStatExpectation(envoy::config::endpoint::v3::UpstreamLocalityStats* stats,
                        const std::string& metric_name, int num_requests_with_metric,
                        double total_metric_value) {
  auto metric = stats->add_load_metric_stats();
  metric->set_metric_name(metric_name);
  metric->set_num_requests_finished_with_metric(num_requests_with_metric);
  metric->set_total_metric_value(total_metric_value);
}

// This test validates that the LoadStatsReporterImpl correctly handles and reports
// endpoint-level granularity load metrics when the feature is enabled. It sets
// up a cluster with a host, simulates load metrics, and ensures that the
// generated load report includes the expected endpoint-level statistics.
TEST_P(LoadStatsReporterImplTest, EndpointLevelLoadStatsReporting) {
  // Enable endpoint granularity
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(100));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("test_region");

  // Create two hosts.
  HostSharedPtr host1 = makeTestHost("host1", locality);
  HostSharedPtr host2 = makeTestHost("host2", locality);
  // The hosts are also listed in hosts(), which is what is walked to discard the stats of a newly
  // tracked cluster.
  host_set.hosts_ = {host1, host2};
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host1, host2}});

  cluster.info_->eds_service_name_ = "eds_service_for_foo";

  ON_CALL(cm_, getActiveCluster("foo"))
      .WillByDefault(Return(OptRef<const Upstream::Cluster>(cluster)));
  deliverLoadStatsResponse({"foo"}, true);
  // Give the hosts different metric values. The load is recorded after foo is tracked, as request
  // stats from before that are discarded.
  addStats(cluster, host1, 10.0); // metric_a = 10.0
  addStats(cluster, host2, 20.0); // metric_a = 20.0
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;

    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.set_cluster_service_name("eds_service_for_foo");
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(1));

    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->MergeFrom(locality);
    expected_locality_stats->set_priority(0);
    expected_locality_stats->set_total_successful_requests(2);
    expected_locality_stats->set_total_issued_requests(2);
    // Locality metric is the sum
    addStatExpectation(expected_locality_stats, "metric_a", 2, 30.0);

    // Endpoint 1
    auto* endpoint_stats1 = expected_locality_stats->add_upstream_endpoint_stats();
    endpoint_stats1->mutable_address()->mutable_socket_address()->set_address("127.0.0.1");
    endpoint_stats1->mutable_address()->mutable_socket_address()->set_port_value(80);
    endpoint_stats1->set_total_successful_requests(1);
    endpoint_stats1->set_total_issued_requests(1);
    addEndpointStatExpectation(endpoint_stats1, "metric_a", 1, 10.0);

    // Endpoint 2
    auto* endpoint_stats2 = expected_locality_stats->add_upstream_endpoint_stats();
    endpoint_stats2->mutable_address()->mutable_socket_address()->set_address("127.0.0.1");
    endpoint_stats2->mutable_address()->mutable_socket_address()->set_port_value(80);
    endpoint_stats2->set_total_successful_requests(1);
    endpoint_stats2->set_total_issued_requests(1);
    addEndpointStatExpectation(endpoint_stats2, "metric_a", 1, 20.0);

    std::vector<envoy::config::endpoint::v3::ClusterStats> expected_cluster_stats_vector = {
        expected_cluster_stats};

    expectSendMessage(expected_cluster_stats_vector);
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// This test validates that endpoint stats are not reported if the endpoint has no load stat
// updates.
TEST_P(LoadStatsReporterImplTest, EndpointLevelLoadStatsReportingNoUpdate) {
  // Enable endpoint granularity
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(100));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("test_region");

  // Create two hosts, but only one will have stats.
  HostSharedPtr host1 = makeTestHost("host1", locality);
  HostSharedPtr host2 = makeTestHost("host2", locality);
  // The hosts are also listed in hosts(), which is what is walked to discard the stats of a newly
  // tracked cluster.
  host_set.hosts_ = {host1, host2};
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host1, host2}});

  cluster.info_->eds_service_name_ = "eds_service_for_foo";

  ON_CALL(cm_, getActiveCluster("foo"))
      .WillByDefault(Return(OptRef<const Upstream::Cluster>(cluster)));
  deliverLoadStatsResponse({"foo"}, true);
  // The load is recorded after foo is tracked, as request stats from before that are discarded.
  addStats(cluster, host1, 10.0);
  // Host2 has no updates. Its stats are all 0 and will be latched as such.
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;

    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.set_cluster_service_name("eds_service_for_foo");
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(1));

    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->MergeFrom(locality);
    expected_locality_stats->set_priority(0);
    // Locality stats should only reflect host1.
    expected_locality_stats->set_total_successful_requests(1);
    expected_locality_stats->set_total_issued_requests(1);
    addStatExpectation(expected_locality_stats, "metric_a", 1, 10.0);

    // Only Endpoint 1 should be in the report.
    auto* endpoint_stats1 = expected_locality_stats->add_upstream_endpoint_stats();
    endpoint_stats1->mutable_address()->mutable_socket_address()->set_address("127.0.0.1");
    endpoint_stats1->mutable_address()->mutable_socket_address()->set_port_value(80);
    endpoint_stats1->set_total_successful_requests(1);
    endpoint_stats1->set_total_issued_requests(1);
    addEndpointStatExpectation(endpoint_stats1, "metric_a", 1, 10.0);

    std::vector<envoy::config::endpoint::v3::ClusterStats> expected_cluster_stats_vector = {
        expected_cluster_stats};

    expectSendMessage(expected_cluster_stats_vector);
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that per-locality metrics are aggregated across hosts and included in the load report.
TEST_P(LoadStatsReporterImplTest, UpstreamLocalityStats) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(3));

  // Set up a cluster with hosts in two localities.
  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set_ = *cluster.prioritySet().getMockHostSet(0);

  ::envoy::config::core::v3::Locality locality0, locality1;
  locality0.set_region("mars");
  locality1.set_region("jupiter");
  HostSharedPtr host0 = makeTestHost("host0", locality0), host1 = makeTestHost("host1", locality0),
                host2 = makeTestHost("host2", locality1);
  // The hosts are also listed in hosts(), which is what is walked to discard the stats of a newly
  // tracked cluster.
  host_set_.hosts_ = {host0, host1, host2};
  host_set_.hosts_per_locality_ = makeHostsPerLocality({{host0, host1}, {host2}});

  cluster.info_->eds_service_name_ = "bar";
  ON_CALL(cm_, getActiveCluster("foo"))
      .WillByDefault(Return(OptRef<const Upstream::Cluster>(cluster)));
  deliverLoadStatsResponse({"foo"});

  // Set up some load metrics. The load is recorded after foo is tracked, as request stats from
  // before that are discarded.
  addStats(cluster, host0, 0.11111, 1.0);
  addStats(cluster, host0, 0.33333, 0, 3.14159);
  addStats(cluster, host1, 0.44444, 0.12345);
  addStats(cluster, host2, 10.01, 0, 20.02, 30.03);

  // First stats report on timer tick.
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;
    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.set_cluster_service_name("bar");
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(1));

    auto expected_locality0_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality0_stats->mutable_locality()->set_region("mars");
    expected_locality0_stats->set_total_successful_requests(3);
    expected_locality0_stats->set_total_issued_requests(3);
    addStatExpectation(expected_locality0_stats, "metric_a", 3, 0.88888);
    addStatExpectation(expected_locality0_stats, "metric_b", 2, 1.12345);
    addStatExpectation(expected_locality0_stats, "metric_c", 1, 3.14159);

    auto expected_locality1_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality1_stats->mutable_locality()->set_region("jupiter");
    expected_locality1_stats->set_total_successful_requests(1);
    expected_locality1_stats->set_total_issued_requests(1);
    addStatExpectation(expected_locality1_stats, "metric_a", 1, 10.01);
    addStatExpectation(expected_locality1_stats, "metric_c", 1, 20.02);
    addStatExpectation(expected_locality1_stats, "metric_d", 1, 30.03);

    expectSendMessage({expected_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // Traffic between previous request and next response. Previous latched metrics are cleared.
  HostUtility::chargeRequestSuccess(*host1);

  chargeRequestTotalOnly(*host1);
  host1->loadMetricStats().add("metric_a", 1.41421);
  host1->loadMetricStats().add("metric_e", 2.71828);
  recordHostLoadUpdate(cluster);

  time_system_.advanceTimeWait(std::chrono::microseconds(2));
  deliverLoadStatsResponse({"foo"});
  // Second stats report on timer tick.
  time_system_.advanceTimeWait(std::chrono::microseconds(22));
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;
    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.set_cluster_service_name("bar");
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(24));

    auto expected_locality0_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality0_stats->mutable_locality()->set_region("mars");
    expected_locality0_stats->set_total_successful_requests(1);
    expected_locality0_stats->set_total_issued_requests(1);
    addStatExpectation(expected_locality0_stats, "metric_a", 1, 1.41421);
    addStatExpectation(expected_locality0_stats, "metric_e", 1, 2.71828);

    // No stats for locality 1 since there was no traffic to it.
    expectSendMessage({expected_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that the client can recover from a remote stream closure via retry.
TEST_P(LoadStatsReporterImplTest, RemoteStreamClose) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  EXPECT_CALL(*response_timer_, disableTimer());
  EXPECT_CALL(*retry_timer_, enableTimer(_, _));
  load_stats_reporter_->onRemoteClose(Grpc::Status::WellKnownGrpcStatus::Canceled, "");
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  retry_timer_cb_();
  EXPECT_EQ(load_stats_reporter_->getStats().errors_.value(), 1);
  EXPECT_EQ(load_stats_reporter_->getStats().retries_.value(), 1);
}

// Validate that errors stat is not incremented for a graceful stream termination.
TEST_P(LoadStatsReporterImplTest, RemoteStreamGracefulClose) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  EXPECT_CALL(*response_timer_, disableTimer());
  EXPECT_CALL(*retry_timer_, enableTimer(_, _));
  load_stats_reporter_->onRemoteClose(Grpc::Status::WellKnownGrpcStatus::Ok, "");
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  retry_timer_cb_();
  EXPECT_EQ(load_stats_reporter_->getStats().errors_.value(), 0);
  EXPECT_EQ(load_stats_reporter_->getStats().retries_.value(), 1);
}

// Validate that when rq_active is non-zero, a load report is sent even if rq_issued is 0.
TEST_P(LoadStatsReporterImplTest, ReportLoadWhenRqActiveIsNonZero) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.report_load_for_non_zero_stats", "false"}});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(100));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("test_region");

  HostSharedPtr host1 = makeTestHost("host1", locality);
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host1}});

  // Set rq_active to non-zero, rq_issued to zero. In production rq_active implies a request was
  // issued, which marked hostLoadUpdates().
  host1->stats().rq_active_.set(5);
  recordHostLoadUpdate(cluster);
  // Do not call addStats to ensure rq_issued and rq_success remain 0.

  cluster.info_->eds_service_name_ = "eds_service_for_foo";

  ON_CALL(cm_, getActiveCluster("foo"))
      .WillByDefault(Return(OptRef<const Upstream::Cluster>(cluster)));
  deliverLoadStatsResponse({"foo"});
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;

    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.set_cluster_service_name("eds_service_for_foo");
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(1));

    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->MergeFrom(locality);
    expected_locality_stats->set_priority(0);
    expected_locality_stats->set_total_successful_requests(0);
    // Load report send when there is 0 QPS in this poll cycle.
    expected_locality_stats->set_total_issued_requests(0);
    expected_locality_stats->set_total_requests_in_progress(5);

    std::vector<envoy::config::endpoint::v3::ClusterStats> expected_cluster_stats_vector = {
        expected_cluster_stats};

    expectSendMessage(expected_cluster_stats_vector);
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that when envoy.reloadable_features.report_load_for_non_zero_stats is true, a load
// report is sent if only rq_success is non-zero.
TEST_P(LoadStatsReporterImplTest, ReportLoadForNonZeroStatsRqSuccess) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.report_load_for_non_zero_stats", "true"}});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(100));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("test_region");

  HostSharedPtr host1 = makeTestHost("host1", locality);
  // The host is also listed in hosts(), which is what is walked to discard the stats of a newly
  // tracked cluster.
  host_set.hosts_ = {host1};
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host1}});

  cluster.info_->eds_service_name_ = "eds_service_for_foo";

  ON_CALL(cm_, getActiveCluster("foo"))
      .WillByDefault(Return(OptRef<const Upstream::Cluster>(cluster)));
  deliverLoadStatsResponse({"foo"});

  // Set rq_success to non-zero, all others to zero. This is done after foo is tracked, as request
  // stats from before that are discarded.
  HostUtility::chargeRequestSuccess(*host1);
  recordHostLoadUpdate(cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;

    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.set_cluster_service_name("eds_service_for_foo");
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(1));

    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->MergeFrom(locality);
    expected_locality_stats->set_priority(0);
    expected_locality_stats->set_total_successful_requests(1);
    expected_locality_stats->set_total_error_requests(0);
    expected_locality_stats->set_total_requests_in_progress(0);
    expected_locality_stats->set_total_issued_requests(0);

    std::vector<envoy::config::endpoint::v3::ClusterStats> expected_cluster_stats_vector = {
        expected_cluster_stats};

    expectSendMessage(expected_cluster_stats_vector);
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that when envoy.reloadable_features.report_load_for_non_zero_stats is true, a load
// report is sent if only rq_error is non-zero.
TEST_P(LoadStatsReporterImplTest, ReportLoadForNonZeroStatsRqError) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.report_load_for_non_zero_stats", "true"}});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(100));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("test_region");

  HostSharedPtr host1 = makeTestHost("host1", locality);
  // The host is also listed in hosts(), which is what is walked to discard the stats of a newly
  // tracked cluster.
  host_set.hosts_ = {host1};
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host1}});

  cluster.info_->eds_service_name_ = "eds_service_for_foo";

  ON_CALL(cm_, getActiveCluster("foo"))
      .WillByDefault(Return(OptRef<const Upstream::Cluster>(cluster)));
  deliverLoadStatsResponse({"foo"});

  // Set rq_error to non-zero, all others to zero. This is done after foo is tracked, as request
  // stats from before that are discarded.
  HostUtility::chargeRequestError(*host1);
  recordHostLoadUpdate(cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;

    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.set_cluster_service_name("eds_service_for_foo");
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(1));

    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->MergeFrom(locality);
    expected_locality_stats->set_priority(0);
    expected_locality_stats->set_total_successful_requests(0);
    expected_locality_stats->set_total_error_requests(1);
    expected_locality_stats->set_total_requests_in_progress(0);
    expected_locality_stats->set_total_issued_requests(0);

    std::vector<envoy::config::endpoint::v3::ClusterStats> expected_cluster_stats_vector = {
        expected_cluster_stats};

    expectSendMessage(expected_cluster_stats_vector);
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that when envoy.reloadable_features.report_load_for_non_zero_stats is true, a load
// report is sent if only custom metrics are present.
TEST_P(LoadStatsReporterImplTest, ReportLoadForNonZeroStatsCustomMetric) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.report_load_for_non_zero_stats", "true"}});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(100));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("test_region");

  HostSharedPtr host1 = makeTestHost("host1", locality);
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host1}});

  // Add a custom metric, all other counters zero.
  host1->loadMetricStats().add("metric_a", 1.0);
  recordHostLoadUpdate(cluster);

  cluster.info_->eds_service_name_ = "eds_service_for_foo";

  ON_CALL(cm_, getActiveCluster("foo"))
      .WillByDefault(Return(OptRef<const Upstream::Cluster>(cluster)));
  deliverLoadStatsResponse({"foo"});
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;

    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.set_cluster_service_name("eds_service_for_foo");
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(1));

    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->MergeFrom(locality);
    expected_locality_stats->set_priority(0);
    expected_locality_stats->set_total_successful_requests(0);
    expected_locality_stats->set_total_error_requests(0);
    expected_locality_stats->set_total_requests_in_progress(0);
    expected_locality_stats->set_total_issued_requests(0);
    addStatExpectation(expected_locality_stats, "metric_a", 1, 1.0);

    std::vector<envoy::config::endpoint::v3::ClusterStats> expected_cluster_stats_vector = {
        expected_cluster_stats};

    expectSendMessage(expected_cluster_stats_vector);
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that when envoy.reloadable_features.report_load_for_non_zero_stats is false, a load
// report is NOT sent if only rq_success is non-zero.
TEST_P(LoadStatsReporterImplTest, ReportLoadForNonZeroStatsDisabled) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.report_load_for_non_zero_stats", "false"}});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(100));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("test_region");

  HostSharedPtr host1 = makeTestHost("host1", locality);
  // The host is also listed in hosts(), which is what is walked to discard the stats of a newly
  // tracked cluster.
  host_set.hosts_ = {host1};
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host1}});

  cluster.info_->eds_service_name_ = "eds_service_for_foo";

  ON_CALL(cm_, getActiveCluster("foo"))
      .WillByDefault(Return(OptRef<const Upstream::Cluster>(cluster)));
  deliverLoadStatsResponse({"foo"});

  // Set rq_success to non-zero, all others to zero. This is done after foo is tracked, as request
  // stats from before that are discarded.
  HostUtility::chargeRequestSuccess(*host1);
  recordHostLoadUpdate(cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    // Expect no UpstreamLocalityStats
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;
    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.set_cluster_service_name("eds_service_for_foo");
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(1));

    std::vector<envoy::config::endpoint::v3::ClusterStats> expected_cluster_stats_vector = {
        expected_cluster_stats};

    expectSendMessage(expected_cluster_stats_vector);
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Regression test: the load stats reporter must skip empty locality groups instead of
// crashing with a null dereference on hosts[0].
TEST_P(LoadStatsReporterImplTest, EmptyLocalityGroupDoesNotCrash) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);

  ::envoy::config::core::v3::Locality locality0, locality1;
  locality0.set_region("mars");
  locality1.set_region("jupiter");
  HostSharedPtr host0 = makeTestHost("host0", locality0);
  HostSharedPtr host1 = makeTestHost("host1", locality1);

  // The hosts are also listed in hosts(), which is what is walked to discard the stats of a newly
  // tracked cluster.
  host_set.hosts_ = {host0, host1};
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host0}, {host1}});

  ON_CALL(cm_, getActiveCluster("foo"))
      .WillByDefault(Return(OptRef<const Upstream::Cluster>(cluster)));
  deliverLoadStatsResponse({"foo"});
  // The load is recorded after foo is tracked, as request stats from before that are discarded.
  addStats(cluster, host0, 1.0);
  addStats(cluster, host1, 2.0);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;
    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(1));

    auto* expected_locality0_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality0_stats->mutable_locality()->set_region("mars");
    expected_locality0_stats->set_total_successful_requests(1);
    expected_locality0_stats->set_total_issued_requests(1);
    addStatExpectation(expected_locality0_stats, "metric_a", 1, 1.0);

    auto* expected_locality1_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality1_stats->mutable_locality()->set_region("jupiter");
    expected_locality1_stats->set_total_successful_requests(1);
    expected_locality1_stats->set_total_issued_requests(1);
    addStatExpectation(expected_locality1_stats, "metric_a", 1, 2.0);

    expectSendMessage({expected_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // Simulate state produced when the last host is removed from a locality group.
  host_set.hosts_ = {host0};
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host0}, {}});

  addStats(cluster, host0, 3.0);

  deliverLoadStatsResponse({"foo"});
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;
    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(1));

    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->set_region("mars");
    expected_locality_stats->set_total_successful_requests(1);
    expected_locality_stats->set_total_issued_requests(1);
    addStatExpectation(expected_locality_stats, "metric_a", 1, 3.0);

    expectSendMessage({expected_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that the request and drop stats that a cluster accumulated before it was tracked are
// discarded when tracking starts. The custom load metrics of its hosts are not discarded: with
// envoy.reloadable_features.report_load_for_non_zero_stats they are sent on their own with the
// first report.
TEST_P(LoadStatsReporterImplTest, NewlyTrackedClusterStatsAreLatched) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.report_load_for_non_zero_stats", "true"}});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(3));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("test_region");
  HostSharedPtr host = makeTestHost("host", locality);
  // The host is also listed in hosts(), which is what is walked to discard the stats of a newly
  // tracked cluster.
  host_set.hosts_ = {host};
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host}});
  addActiveCluster("foo", cluster);

  // Load from before foo is tracked: a successful and a failed request, and some drops.
  addStats(cluster, host, 10.0);
  chargeRequestTotalOnly(*host);
  HostUtility::chargeRequestError(*host);
  recordHostLoadUpdate(cluster);
  cluster.info_->load_report_stats_.upstream_rq_dropped_.add(2);
  cluster.info_->load_report_stats_.upstream_rq_drop_overload_.add(3);

  deliverLoadStatsResponse({"foo"});
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    // Of the load from before foo was tracked, only the custom metric is reported.
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;
    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(1));

    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->MergeFrom(locality);
    addStatExpectation(expected_locality_stats, "metric_a", 1, 10.0);

    expectSendMessage({expected_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // Load from after foo is tracked is reported in full.
  addStats(cluster, host, 20.0);
  chargeRequestTotalOnly(*host);
  HostUtility::chargeRequestError(*host);
  recordHostLoadUpdate(cluster);
  cluster.info_->load_report_stats_.upstream_rq_dropped_.add(5);
  cluster.info_->load_report_stats_.upstream_rq_drop_overload_.add(7);
  time_system_.advanceTimeWait(std::chrono::microseconds(2));
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;
    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.set_total_dropped_requests(5);
    setDropOverload(expected_cluster_stats, 7);
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(2));

    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->MergeFrom(locality);
    expected_locality_stats->set_total_successful_requests(1);
    expected_locality_stats->set_total_error_requests(1);
    expected_locality_stats->set_total_issued_requests(2);
    addStatExpectation(expected_locality_stats, "metric_a", 1, 20.0);

    expectSendMessage({expected_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that without envoy.reloadable_features.report_load_for_non_zero_stats, the custom load
// metrics that the hosts of a newly tracked cluster accumulated before it was tracked are held
// back until the hosts have requests to report, and are then sent together with them. The request
// and drop stats from before the cluster was tracked are discarded just the same.
TEST_P(LoadStatsReporterImplTest,
       NewlyTrackedClusterStatsAreLatchedReportLoadForNonZeroStatsDisabled) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.report_load_for_non_zero_stats", "false"}});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(3));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("test_region");
  HostSharedPtr host = makeTestHost("host", locality);
  // The host is also listed in hosts(), which is what is walked to discard the stats of a newly
  // tracked cluster.
  host_set.hosts_ = {host};
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host}});
  addActiveCluster("foo", cluster);

  // Load from before foo is tracked: a successful and a failed request, and some drops.
  addStats(cluster, host, 10.0);
  chargeRequestTotalOnly(*host);
  HostUtility::chargeRequestError(*host);
  recordHostLoadUpdate(cluster);
  cluster.info_->load_report_stats_.upstream_rq_dropped_.add(2);
  cluster.info_->load_report_stats_.upstream_rq_drop_overload_.add(3);

  deliverLoadStatsResponse({"foo"});
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    // Nothing of the load from before foo was tracked is reported.
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;
    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(1));

    expectSendMessage({expected_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // Load from after foo is tracked.
  addStats(cluster, host, 20.0);
  chargeRequestTotalOnly(*host);
  HostUtility::chargeRequestError(*host);
  recordHostLoadUpdate(cluster);
  cluster.info_->load_report_stats_.upstream_rq_dropped_.add(5);
  cluster.info_->load_report_stats_.upstream_rq_drop_overload_.add(7);
  time_system_.advanceTimeWait(std::chrono::microseconds(2));
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;
    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.set_total_dropped_requests(5);
    setDropOverload(expected_cluster_stats, 7);
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(2));

    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->MergeFrom(locality);
    expected_locality_stats->set_total_successful_requests(1);
    expected_locality_stats->set_total_error_requests(1);
    expected_locality_stats->set_total_issued_requests(2);
    // The custom metric also covers the request from before foo was tracked.
    addStatExpectation(expected_locality_stats, "metric_a", 2, 30.0);

    expectSendMessage({expected_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that with send_all_clusters, the request and drop stats that a cluster accumulated
// before it was tracked are discarded when tracking starts, both for a cluster that is active
// when the response arrives and for a cluster that becomes active later.
TEST_P(LoadStatsReporterImplTest, NewlyTrackedClusterStatsAreLatchedSendAllClusters) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(3));

  ::envoy::config::core::v3::Locality locality;
  locality.set_region("test_region");

  // The hosts are also listed in hosts(), which is what is walked to discard the stats of a newly
  // tracked cluster.
  NiceMock<MockClusterMockPrioritySet> foo_cluster;
  MockHostSet& foo_host_set = *foo_cluster.prioritySet().getMockHostSet(0);
  HostSharedPtr foo_host = makeTestHost("foo_host", locality);
  foo_host_set.hosts_ = {foo_host};
  foo_host_set.hosts_per_locality_ = makeHostsPerLocality({{foo_host}});

  NiceMock<MockClusterMockPrioritySet> bar_cluster;
  MockHostSet& bar_host_set = *bar_cluster.prioritySet().getMockHostSet(0);
  HostSharedPtr bar_host = makeTestHost("bar_host", locality);
  bar_host_set.hosts_ = {bar_host};
  bar_host_set.hosts_per_locality_ = makeHostsPerLocality({{bar_host}});

  // Only foo is active when the response arrives. Its load so far is discarded.
  addActiveCluster("foo", foo_cluster);
  chargeRequestTotalOnly(*foo_host);
  HostUtility::chargeRequestSuccess(*foo_host);
  recordHostLoadUpdate(foo_cluster);
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(2);
  deliverLoadStatsResponse({}, /*report_endpoint_granularity=*/false, /*send_all_clusters=*/true);

  // bar becomes active. It is not tracked until the next load report period starts, which is
  // right after the next report. That report therefore only has the load of foo.
  addActiveCluster("bar", bar_cluster);
  chargeRequestTotalOnly(*bar_host);
  HostUtility::chargeRequestSuccess(*bar_host);
  recordHostLoadUpdate(bar_cluster);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(3);
  chargeRequestTotalOnly(*foo_host);
  HostUtility::chargeRequestSuccess(*foo_host);
  recordHostLoadUpdate(foo_cluster);
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(5);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    envoy::config::endpoint::v3::ClusterStats foo_cluster_stats;
    foo_cluster_stats.set_cluster_name("foo");
    foo_cluster_stats.set_total_dropped_requests(5);
    foo_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(1));

    auto* foo_locality_stats = foo_cluster_stats.add_upstream_locality_stats();
    foo_locality_stats->mutable_locality()->MergeFrom(locality);
    foo_locality_stats->set_total_successful_requests(1);
    foo_locality_stats->set_total_issued_requests(1);

    expectSendMessage({foo_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // bar is tracked now, and its load so far has been discarded as well.
  chargeRequestTotalOnly(*bar_host);
  HostUtility::chargeRequestSuccess(*bar_host);
  recordHostLoadUpdate(bar_cluster);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(7);
  time_system_.advanceTimeWait(std::chrono::microseconds(2));
  {
    // There was no load on foo since the previous report.
    envoy::config::endpoint::v3::ClusterStats foo_cluster_stats;
    foo_cluster_stats.set_cluster_name("foo");
    foo_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(2));

    envoy::config::endpoint::v3::ClusterStats bar_cluster_stats;
    bar_cluster_stats.set_cluster_name("bar");
    bar_cluster_stats.set_total_dropped_requests(7);
    bar_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(2));

    auto* bar_locality_stats = bar_cluster_stats.add_upstream_locality_stats();
    bar_locality_stats->mutable_locality()->MergeFrom(locality);
    bar_locality_stats->set_total_successful_requests(1);
    bar_locality_stats->set_total_issued_requests(1);

    expectSendMessage({foo_cluster_stats, bar_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that with send_all_clusters, a cluster that is removed from the cluster manager is no
// longer reported or tracked, and that it is tracked as a new cluster when it is added again: it
// is missing from the first report after that, and the load from before it was tracked again is
// discarded. A cluster that is replaced under the same name between two reports, as happens when
// a cluster is updated, stays tracked instead.
TEST_P(LoadStatsReporterImplTest, ClusterRemovedAndReAddedSendAllClusters) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();

  // foo and bar are active when the response arrives. The load of foo so far is discarded.
  auto foo_cluster = std::make_unique<NiceMock<MockClusterMockPrioritySet>>();
  NiceMock<MockClusterMockPrioritySet> bar_cluster;
  foo_cluster->info_->load_report_stats_.upstream_rq_dropped_.add(2);
  addActiveCluster("foo", *foo_cluster);
  addActiveCluster("bar", bar_cluster);
  deliverLoadStatsResponse({}, /*report_endpoint_granularity=*/false, /*send_all_clusters=*/true);

  // Both clusters are reported.
  foo_cluster->info_->load_report_stats_.upstream_rq_dropped_.add(3);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectSendMessage({makeClusterStats("foo", 3, std::chrono::microseconds(1)),
                     makeClusterStats("bar", 1, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // foo is removed and destroyed. Its load since the previous report is lost with it, and the
  // next report does not have it. The load report period that starts after that report stops
  // tracking it.
  foo_cluster->info_->load_report_stats_.upstream_rq_dropped_.add(4);
  removeActiveCluster("foo");
  foo_cluster.reset();
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  time_system_.advanceTimeWait(std::chrono::microseconds(2));
  expectSendMessage({makeClusterStats("bar", 1, std::chrono::microseconds(2))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // foo is added again, as a new cluster. It is not tracked until the next load report period
  // starts, which is right after the next report, so that report does not have it either. Its
  // load so far is discarded when it is tracked.
  NiceMock<MockClusterMockPrioritySet> readded_foo_cluster;
  readded_foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(5);
  addActiveCluster("foo", readded_foo_cluster);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  time_system_.advanceTimeWait(std::chrono::microseconds(3));
  expectSendMessage({makeClusterStats("bar", 1, std::chrono::microseconds(3))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // foo is reported again, for a measurement interval that started when it was tracked again.
  readded_foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(6);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  time_system_.advanceTimeWait(std::chrono::microseconds(4));
  expectSendMessage({makeClusterStats("foo", 6, std::chrono::microseconds(4)),
                     makeClusterStats("bar", 1, std::chrono::microseconds(4))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // foo is replaced by another cluster with the same name between two reports, which is what
  // happens when a cluster is updated. foo was never found to be missing, so it stays tracked:
  // the load of its replacement is reported in full, and its measurement interval continues.
  NiceMock<MockClusterMockPrioritySet> replaced_foo_cluster;
  replaced_foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(7);
  removeActiveCluster("foo");
  addActiveCluster("foo", replaced_foo_cluster);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  time_system_.advanceTimeWait(std::chrono::microseconds(5));
  expectSendMessage({makeClusterStats("foo", 7, std::chrono::microseconds(5)),
                     makeClusterStats("bar", 1, std::chrono::microseconds(5))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that with an explicit list of clusters, a cluster stays tracked while it does not
// exist: nothing is reported for it then, and once it is added, or removed and added again, its
// load is reported in full for a measurement interval that includes the time during which it did
// not exist.
TEST_P(LoadStatsReporterImplTest, ClusterRemovedAndReAddedExplicitList) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();

  // foo is selected before it exists. Nothing is reported for it.
  deliverLoadStatsResponse({"foo"});
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectSendMessage({});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // foo is added. All of its load is reported, for a measurement interval that started when foo
  // was selected.
  auto foo_cluster = std::make_unique<NiceMock<MockClusterMockPrioritySet>>();
  foo_cluster->info_->load_report_stats_.upstream_rq_dropped_.add(2);
  addActiveCluster("foo", *foo_cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(2));
  expectSendMessage({makeClusterStats("foo", 2, std::chrono::microseconds(3))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // foo is removed and destroyed. Its load since the previous report is lost with it, and nothing
  // is reported for it, but it stays tracked.
  foo_cluster->info_->load_report_stats_.upstream_rq_dropped_.add(3);
  removeActiveCluster("foo");
  foo_cluster.reset();
  time_system_.advanceTimeWait(std::chrono::microseconds(4));
  expectSendMessage({});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // foo is added again, as a new cluster. All of its load is reported, for a measurement interval
  // that started with the last report that had foo.
  NiceMock<MockClusterMockPrioritySet> readded_foo_cluster;
  readded_foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(5);
  addActiveCluster("foo", readded_foo_cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(8));
  expectSendMessage({makeClusterStats("foo", 5, std::chrono::microseconds(12))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that with send_all_clusters, the clusters that were tracked when the stream was closed
// are reported with the first request on the re-established stream, for a measurement interval
// that includes the time without a stream. Reporting then resumes with the settings of the last
// response: the response timer is armed again, clusters that were added in the meantime are
// tracked as new clusters, and clusters that were removed are no longer tracked.
TEST_P(LoadStatsReporterImplTest, StreamReestablishedSendAllClusters) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();

  NiceMock<MockClusterMockPrioritySet> foo_cluster;
  NiceMock<MockClusterMockPrioritySet> bar_cluster;
  NiceMock<MockClusterMockPrioritySet> baz_cluster;
  addActiveCluster("foo", foo_cluster);
  addActiveCluster("bar", bar_cluster);
  deliverLoadStatsResponse({}, /*report_endpoint_granularity=*/false, /*send_all_clusters=*/true);

  // The stream is closed. While there is no stream, foo keeps accumulating load, bar is removed
  // and baz is added.
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  EXPECT_CALL(*response_timer_, disableTimer());
  EXPECT_CALL(*retry_timer_, enableTimer(_, _));
  load_stats_reporter_->onRemoteClose(Grpc::Status::WellKnownGrpcStatus::Canceled, "");
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(2);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(4);
  removeActiveCluster("bar");
  baz_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(8);
  addActiveCluster("baz", baz_cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(2));

  // The first request on the new stream has the load of foo since it was tracked. bar no longer
  // exists, and baz is not tracked yet.
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({makeClusterStats("foo", 3, std::chrono::microseconds(3))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  retry_timer_cb_();

  // baz is tracked since the stream was re-established, and its load from before was discarded.
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(16);
  baz_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(32);
  time_system_.advanceTimeWait(std::chrono::microseconds(4));
  expectSendMessage({makeClusterStats("foo", 16, std::chrono::microseconds(4)),
                     makeClusterStats("baz", 32, std::chrono::microseconds(4))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that with an explicit list of clusters, the clusters that were tracked when the stream
// was closed are reported with the first request on the re-established stream as well, including
// a cluster that was selected before it existed and was added while there was no stream.
TEST_P(LoadStatsReporterImplTest, StreamReestablishedExplicitList) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();

  NiceMock<MockClusterMockPrioritySet> foo_cluster;
  NiceMock<MockClusterMockPrioritySet> bar_cluster;
  addActiveCluster("foo", foo_cluster);
  deliverLoadStatsResponse({"foo", "bar"});

  // The stream is closed. While there is no stream, foo keeps accumulating load and bar is added.
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  EXPECT_CALL(*response_timer_, disableTimer());
  EXPECT_CALL(*retry_timer_, enableTimer(_, _));
  load_stats_reporter_->onRemoteClose(Grpc::Status::WellKnownGrpcStatus::Canceled, "");
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(2);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(4);
  addActiveCluster("bar", bar_cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(2));

  // The first request on the new stream has all the load of both clusters, for a measurement
  // interval that started when they were selected.
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({makeClusterStats("foo", 3, std::chrono::microseconds(3)),
                     makeClusterStats("bar", 4, std::chrono::microseconds(3))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  retry_timer_cb_();

  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(8);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(16);
  time_system_.advanceTimeWait(std::chrono::microseconds(4));
  expectSendMessage({makeClusterStats("foo", 8, std::chrono::microseconds(4)),
                     makeClusterStats("bar", 16, std::chrono::microseconds(4))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that a cluster that stays selected when the LRS server switches between
// send_all_clusters and an explicit list of clusters stays tracked: its load is not discarded and
// its measurement interval continues. Clusters that are no longer selected are forgotten, also if
// they were selected by name and never existed.
TEST_P(LoadStatsReporterImplTest, SwitchBetweenSendAllClustersAndExplicitList) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();

  NiceMock<MockClusterMockPrioritySet> foo_cluster;
  NiceMock<MockClusterMockPrioritySet> bar_cluster;
  NiceMock<MockClusterMockPrioritySet> baz_cluster;
  addActiveCluster("foo", foo_cluster);
  addActiveCluster("bar", bar_cluster);
  deliverLoadStatsResponse({}, /*report_endpoint_granularity=*/false, /*send_all_clusters=*/true);

  // Switch to an explicit list with foo and baz, which does not exist. foo stays tracked, and bar
  // is forgotten.
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(2);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  deliverLoadStatsResponse({"foo", "baz"});
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(4);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(8);
  time_system_.advanceTimeWait(std::chrono::microseconds(2));
  expectSendMessage({makeClusterStats("foo", 5, std::chrono::microseconds(3))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // Switch back to send_all_clusters. foo stays tracked, bar is tracked as a new cluster, so its
  // load so far is discarded, and baz is forgotten.
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(16);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(32);
  time_system_.advanceTimeWait(std::chrono::microseconds(4));
  deliverLoadStatsResponse({}, /*report_endpoint_granularity=*/false, /*send_all_clusters=*/true);
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(64);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(128);
  time_system_.advanceTimeWait(std::chrono::microseconds(8));
  expectSendMessage({makeClusterStats("foo", 80, std::chrono::microseconds(12)),
                     makeClusterStats("bar", 128, std::chrono::microseconds(8))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // baz is added. That it was selected by name earlier does not matter anymore: it is tracked as
  // a new cluster when the next load report period starts, and its load so far is discarded.
  baz_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(256);
  addActiveCluster("baz", baz_cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(16));
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(16)),
                     makeClusterStats("bar", 0, std::chrono::microseconds(16))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  baz_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(512);
  time_system_.advanceTimeWait(std::chrono::microseconds(32));
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(32)),
                     makeClusterStats("bar", 0, std::chrono::microseconds(32)),
                     makeClusterStats("baz", 512, std::chrono::microseconds(32))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that a cluster that is listed more than once in the response is tracked and reported
// once.
TEST_P(LoadStatsReporterImplTest, DuplicateClusterNamesInExplicitList) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();

  NiceMock<MockClusterMockPrioritySet> foo_cluster;
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  addActiveCluster("foo", foo_cluster);
  deliverLoadStatsResponse({"foo", "foo"});

  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(2);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectSendMessage({makeClusterStats("foo", 2, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(4);
  time_system_.advanceTimeWait(std::chrono::microseconds(2));
  expectSendMessage({makeClusterStats("foo", 4, std::chrono::microseconds(2))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that with send_all_clusters, a warming cluster is not tracked or reported, and that it
// is tracked as a new cluster once it is active.
TEST_P(LoadStatsReporterImplTest, WarmingClusterSendAllClusters) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();

  NiceMock<MockClusterMockPrioritySet> foo_cluster;
  NiceMock<MockClusterMockPrioritySet> bar_cluster;
  addActiveCluster("foo", foo_cluster);
  bar_cluster.info_->name_ = "bar";
  cluster_info_maps_.warming_clusters_.emplace("bar", bar_cluster);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(1);
  deliverLoadStatsResponse({}, /*report_endpoint_granularity=*/false, /*send_all_clusters=*/true);

  // Only foo is reported while bar is warming.
  foo_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(4);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(2);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectSendMessage({makeClusterStats("foo", 4, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // bar becomes active. It is tracked when the next load report period starts, which is right
  // after the next report, and its load so far is discarded.
  cluster_info_maps_.warming_clusters_.erase("bar");
  addActiveCluster("bar", bar_cluster);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(8);
  time_system_.advanceTimeWait(std::chrono::microseconds(2));
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(2))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(16);
  time_system_.advanceTimeWait(std::chrono::microseconds(4));
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(4)),
                     makeClusterStats("bar", 16, std::chrono::microseconds(4))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that the reporter can be destroyed while it has no stream and is waiting to retry.
TEST_P(LoadStatsReporterImplTest, DestroyedWithoutStream) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(nullptr));
  EXPECT_CALL(*retry_timer_, enableTimer(_, _));
  createLoadStatsReporter();
  EXPECT_CALL(*retry_timer_, disableTimer());
  EXPECT_CALL(*response_timer_, disableTimer());
  load_stats_reporter_.reset();
}

// Validate that when envoy.reloadable_features.report_load_for_non_zero_stats is true, a load
// report is sent if only rq_active is non-zero.
TEST_P(LoadStatsReporterImplTest, ReportLoadForNonZeroStatsRqActive) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.report_load_for_non_zero_stats", "true"}});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(100));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("test_region");
  HostSharedPtr host = makeTestHost("host", locality);
  host_set.hosts_ = {host};
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host}});
  addActiveCluster("foo", cluster);
  deliverLoadStatsResponse({"foo"});

  // Set rq_active to non-zero, all others to zero. In production rq_active implies a request was
  // issued, which marked hostLoadUpdates().
  host->stats().rq_active_.set(5);
  recordHostLoadUpdate(cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;
    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(1));

    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->MergeFrom(locality);
    expected_locality_stats->set_total_requests_in_progress(5);

    expectSendMessage({expected_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that when envoy.reloadable_features.report_load_for_non_zero_stats is true, a load
// report is sent if only rq_total is non-zero.
TEST_P(LoadStatsReporterImplTest, ReportLoadForNonZeroStatsRqIssued) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.report_load_for_non_zero_stats", "true"}});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(100));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("test_region");
  HostSharedPtr host = makeTestHost("host", locality);
  host_set.hosts_ = {host};
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host}});
  addActiveCluster("foo", cluster);
  deliverLoadStatsResponse({"foo"});

  // Set rq_total to non-zero, all others to zero.
  chargeRequestTotalOnly(*host);
  recordHostLoadUpdate(cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;
    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(1));

    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->MergeFrom(locality);
    expected_locality_stats->set_total_issued_requests(1);

    expectSendMessage({expected_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

// Validate that the hosts of a cluster are only visited when the cluster had host load updates
// since the last report (if idle clusters are skipped), and that the reports are the same either
// way.
TEST_P(LoadStatsReporterImplTest, IdleClusterHostsAreNotVisited) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(3));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("mars");
  HostSharedPtr host = makeTestHost("host", locality);
  host_set.hosts_ = {host};
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host}});
  addActiveCluster("foo", cluster);
  deliverLoadStatsResponse({"foo"});

  // A newly tracked cluster is always visited once, even without any updates.
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set, true);
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  // Without any host load updates the hosts are not visited again. Dropped requests are still
  // reported, they are tracked at the cluster level.
  cluster.info_->load_report_stats_.upstream_rq_dropped_.add(3);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set, false);
  expectSendMessage({makeClusterStats("foo", 3, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  // A host load update makes the hosts be visited again.
  addStats(cluster, host, 1.0);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set, true);
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats =
        makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->set_region("mars");
    expected_locality_stats->set_total_successful_requests(1);
    expected_locality_stats->set_total_issued_requests(1);
    addStatExpectation(expected_locality_stats, "metric_a", 1, 1.0);
    expectSendMessage({expected_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  // And the cluster is idle again afterwards.
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set, false);
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();
}

// Validate that a request that completes in a later period than it was issued in is reported
// in the period it completed, regardless of whether idle clusters are skipped.
TEST_P(LoadStatsReporterImplTest, RequestCompletionIsReportedWhenIdleClustersAreSkipped) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.report_load_for_non_zero_stats", "true"}});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(3));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("mars");
  HostSharedPtr host = makeTestHost("host", locality);
  host_set.hosts_ = {host};
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host}});
  addActiveCluster("foo", cluster);
  deliverLoadStatsResponse({"foo"});

  // Period 1: a request is issued and stays in progress.
  HostUtility::chargeRequestIssued(*host);
  recordHostLoadUpdate(cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set, true);
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats =
        makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->set_region("mars");
    expected_locality_stats->set_total_issued_requests(1);
    expected_locality_stats->set_total_requests_in_progress(1);
    expectSendMessage({expected_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  // Period 2: the request completes successfully, nothing new is issued.
  host->stats().rq_active_.dec();
  HostUtility::chargeRequestSuccess(*host);
  recordHostLoadUpdate(cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set, true);
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats =
        makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->set_region("mars");
    expected_locality_stats->set_total_successful_requests(1);
    expectSendMessage({expected_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  // Period 3: a custom load metric is recorded after the fact (e.g. by an access logger).
  host->loadMetricStats().add("metric_a", 7.0);
  recordHostLoadUpdate(cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set, true);
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats =
        makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->set_region("mars");
    addStatExpectation(expected_locality_stats, "metric_a", 1, 7.0);
    expectSendMessage({expected_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  // Period 4: idle.
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set, false);
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();
}

// Validate that a cluster with requests in progress keeps being visited and reported until the
// requests are gone, even if they end without being counted as success or error.
TEST_P(LoadStatsReporterImplTest, RequestsInProgressKeepClusterVisited) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(3));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("mars");
  HostSharedPtr host = makeTestHost("host", locality);
  host_set.hosts_ = {host};
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host}});
  addActiveCluster("foo", cluster);
  deliverLoadStatsResponse({"foo"});

  // Period 1: a long-lived request is issued.
  HostUtility::chargeRequestIssued(*host);
  recordHostLoadUpdate(cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set, true);
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats =
        makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->set_region("mars");
    expected_locality_stats->set_total_issued_requests(1);
    expected_locality_stats->set_total_requests_in_progress(1);
    expectSendMessage({expected_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  // Period 2: no updates, but the request is still in progress and must be reported as such.
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set, true);
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats =
        makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->set_region("mars");
    expected_locality_stats->set_total_requests_in_progress(1);
    expectSendMessage({expected_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  // Period 3: the request ends without being counted as a success or error (e.g. a reset), so
  // there is no host load update. The cluster is visited once more and has nothing to report.
  host->stats().rq_active_.dec();
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set, true);
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  // Period 4: idle.
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set, false);
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();
}

// Validate that with send_all_clusters, the hosts of a cluster without host load updates since
// the last report are not visited either (if idle clusters are skipped), and that the reports are
// the same either way.
TEST_P(LoadStatsReporterImplTest, IdleClusterHostsAreNotVisitedSendAllClusters) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(3));

  NiceMock<MockClusterMockPrioritySet> foo_cluster;
  MockHostSet& foo_host_set = *foo_cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("mars");
  HostSharedPtr foo_host = makeTestHost("foo_host", locality);
  foo_host_set.hosts_ = {foo_host};
  foo_host_set.hosts_per_locality_ = makeHostsPerLocality({{foo_host}});
  NiceMock<MockClusterMockPrioritySet> bar_cluster;
  addActiveCluster("foo", foo_cluster);
  addActiveCluster("bar", bar_cluster);
  deliverLoadStatsResponse({}, /*report_endpoint_granularity=*/false, /*send_all_clusters=*/true);

  // Both clusters are tracked and reported.
  addStats(foo_cluster, foo_host, 1.0);
  bar_cluster.info_->load_report_stats_.upstream_rq_dropped_.add(2);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    envoy::config::endpoint::v3::ClusterStats foo_cluster_stats =
        makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* expected_locality_stats = foo_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->set_region("mars");
    expected_locality_stats->set_total_successful_requests(1);
    expected_locality_stats->set_total_issued_requests(1);
    addStatExpectation(expected_locality_stats, "metric_a", 1, 1.0);
    expectSendMessage(
        {foo_cluster_stats, makeClusterStats("bar", 2, std::chrono::microseconds(1))});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // foo had no host load updates since the previous report, so its hosts are not visited again.
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(foo_host_set, false);
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(1)),
                     makeClusterStats("bar", 0, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();
}

// Validate that once a cluster is idle (state.requests_in_progress == false), each individual
// host load update type (rq_success, rq_error, custom metric, rq_total) independently wakes it so
// its hosts are visited and reported.
TEST_P(LoadStatsReporterImplTest, IdleClusterWokenByEachHostLoadUpdate) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.report_load_for_non_zero_stats", "true"}});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(3));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("mars");
  HostSharedPtr host = makeTestHost("host", locality);
  host_set.hosts_ = {host};
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host}});
  addActiveCluster("foo", cluster);
  deliverLoadStatsResponse({"foo"});

  auto expectIdlePeriod = [&](bool expected_visited) {
    time_system_.advanceTimeWait(std::chrono::microseconds(1));
    expectHostsVisited(host_set, expected_visited);
    expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(1))});
    EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
    response_timer_cb_();
    verifyHostVisitExpectations();
  };

  // First visit clears requests_in_progress; second report confirms the cluster is now idle.
  expectIdlePeriod(/*expected_visited=*/true);
  expectIdlePeriod(/*expected_visited=*/false);

  // Wake from idle with rq_success alone.
  HostUtility::chargeRequestSuccess(*host);
  recordHostLoadUpdate(cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set, true);
  {
    envoy::config::endpoint::v3::ClusterStats expected =
        makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* loc = expected.add_upstream_locality_stats();
    loc->mutable_locality()->set_region("mars");
    loc->set_total_successful_requests(1);
    expectSendMessage({expected});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();
  expectIdlePeriod(/*expected_visited=*/false);

  // Wake from idle with rq_error alone.
  HostUtility::chargeRequestError(*host);
  recordHostLoadUpdate(cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set, true);
  {
    envoy::config::endpoint::v3::ClusterStats expected =
        makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* loc = expected.add_upstream_locality_stats();
    loc->mutable_locality()->set_region("mars");
    loc->set_total_error_requests(1);
    expectSendMessage({expected});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();
  expectIdlePeriod(/*expected_visited=*/false);

  // Wake from idle with a custom load metric alone.
  host->loadMetricStats().add("metric_a", 7.0);
  recordHostLoadUpdate(cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set, true);
  {
    envoy::config::endpoint::v3::ClusterStats expected =
        makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* loc = expected.add_upstream_locality_stats();
    loc->mutable_locality()->set_region("mars");
    addStatExpectation(loc, "metric_a", 1, 7.0);
    expectSendMessage({expected});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();
  expectIdlePeriod(/*expected_visited=*/false);

  // Wake from idle with rq_total alone.
  chargeRequestTotalOnly(*host);
  recordHostLoadUpdate(cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set, true);
  {
    envoy::config::endpoint::v3::ClusterStats expected =
        makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* loc = expected.add_upstream_locality_stats();
    loc->mutable_locality()->set_region("mars");
    loc->set_total_issued_requests(1);
    expectSendMessage({expected});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();
  expectIdlePeriod(/*expected_visited=*/false);
}

// Validate that HostLoadUpdates caches envoy.restart_features.lrs_skip_idle_clusters per cluster
// at cluster creation, so both marking and skipping stay consistent even if the runtime flag is
// toggled later (e.g. with freeze_restart_features=false).
TEST_P(LoadStatsReporterImplTest, HostLoadUpdatesCachedPerClusterConsistentAcrossFlagFlip) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(3));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  EXPECT_EQ(skipIdleClusters(), cluster.info_->hostLoadUpdates().enabled());
  addActiveCluster("foo", cluster);
  deliverLoadStatsResponse({"foo"});

  // Flip the runtime flag after the cluster was created; this cluster must keep using its cached
  // enabled() bit for both marking and skipping.
  scoped_runtime_.mergeValues(
      {{"envoy.restart_features.lrs_skip_idle_clusters", skipIdleClusters() ? "false" : "true"}});

  // Initial report always visits the newly tracked cluster.
  expectHostsVisited(host_set, /*visited_when_skipping_idle_clusters=*/true);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  // Next idle report skips hosts iff the cluster had skipping enabled at creation.
  expectHostsVisited(host_set, /*visited_when_skipping_idle_clusters=*/false);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  // Marking still follows the cluster's cached enabled() bit.
  cluster.info_->hostLoadUpdates().mark();
  EXPECT_EQ(skipIdleClusters(), cluster.info_->hostLoadUpdates().take());
}

// Validate that when two LoadStatsReporterImpl instances overlap on the same cluster, one
// reporter taking its bit does not clear the other reporter's bit: a long-lived request marked
// once is still observed by the second reporter, which then keeps reporting
// total_requests_in_progress on subsequent periods.
TEST_P(LoadStatsReporterImplTest, MultipleReportersTrackOverlappingClusterIndependently) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();

  // Create a second reporter sharing the same ClusterManager.
  Event::MockTimer* retry_timer2 = new Event::MockTimer();
  Event::MockTimer* response_timer2 = new Event::MockTimer();
  Event::TimerCb response_timer_cb2;
  Grpc::MockAsyncClient* async_client2 = new Grpc::MockAsyncClient();
  Grpc::MockAsyncStream async_stream2;
  std::unique_ptr<LoadStatsReporterImpl> reporter2;
  {
    InSequence s;
    EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce(Return(retry_timer2));
    EXPECT_CALL(dispatcher_, createTimer_(_)).WillOnce([&](Event::TimerCb timer_cb) {
      response_timer_cb2 = timer_cb;
      return response_timer2;
    });
    EXPECT_CALL(*async_client2, startRaw(_, _, _, _)).WillOnce(Return(&async_stream2));
    envoy::service::load_stats::v3::LoadStatsRequest expected_initial;
    expected_initial.mutable_node()->MergeFrom(local_info_.node());
    expected_initial.mutable_node()->add_client_features("envoy.lrs.supports_send_all_clusters");
    EXPECT_CALL(
        async_stream2,
        sendMessageRaw_(Grpc::ProtoBufferEqIgnoreRepeatedFieldOrdering(expected_initial), false));
    reporter2 = std::make_unique<LoadStatsReporterImpl>(local_info_, cm_, *stats_store_.rootScope(),
                                                        Grpc::RawAsyncClientPtr(async_client2),
                                                        dispatcher_);
  }

  auto expectSendMessage2 =
      [&](const std::vector<envoy::config::endpoint::v3::ClusterStats>& expected_cluster_stats) {
        envoy::service::load_stats::v3::LoadStatsRequest expected_request;
        expected_request.mutable_node()->MergeFrom(local_info_.node());
        expected_request.mutable_node()->add_client_features(
            "envoy.lrs.supports_send_all_clusters");
        std::copy(expected_cluster_stats.begin(), expected_cluster_stats.end(),
                  Protobuf::RepeatedPtrFieldBackInserter(expected_request.mutable_cluster_stats()));
        EXPECT_CALL(async_stream2,
                    sendMessageRaw_(
                        Grpc::ProtoBufferEqIgnoreRepeatedFieldOrdering(expected_request), false));
      };

  time_system_.advanceTimeWait(std::chrono::microseconds(3));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("mars");
  HostSharedPtr host = makeTestHost("host1", locality);
  host_set.hosts_ = {host};
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host}});
  addActiveCluster("foo", cluster);

  // Both reporters track "foo".
  deliverLoadStatsResponse({"foo"});
  {
    auto response2 = std::make_unique<envoy::service::load_stats::v3::LoadStatsResponse>();
    response2->mutable_load_reporting_interval()->set_seconds(42);
    response2->add_clusters("foo");
    EXPECT_CALL(*response_timer2, enableTimer(std::chrono::milliseconds(42000), _));
    reporter2->onReceiveMessage(std::move(response2));
  }

  // Initial idle report on both reporters sets requests_in_progress = false on both.
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  expectSendMessage2({makeClusterStats("foo", 0, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer2, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb2();

  // Issue a single long-lived request (sets rq_total_ = 1, rq_active_ = 1, and marks once).
  HostUtility::chargeRequestIssued(*host);
  recordHostLoadUpdate(cluster);

  // Reporter 1 reports first: visits hosts, latches rq_total_ = 1, sees rq_active_ = 1, and
  // clears only Reporter 1's bit.
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    auto expected = makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* loc = expected.add_upstream_locality_stats();
    loc->mutable_locality()->MergeFrom(locality);
    loc->set_total_issued_requests(1);
    loc->set_total_requests_in_progress(1);
    expectSendMessage({expected});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();

  // Reporter 2 reports next: its bit is still set, so it visits hosts and observes rq_active_ = 1
  // (even though Reporter 1 already took its own bit and latched rq_total_).
  {
    auto expected = makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* loc = expected.add_upstream_locality_stats();
    loc->mutable_locality()->MergeFrom(locality);
    loc->set_total_requests_in_progress(1);
    expectSendMessage2({expected});
  }
  EXPECT_CALL(*response_timer2, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb2();

  // Next period with no new requests: both reporters remembered requests_in_progress = true and
  // continue reporting total_requests_in_progress = 1.
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    auto expected = makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* loc = expected.add_upstream_locality_stats();
    loc->mutable_locality()->MergeFrom(locality);
    loc->set_total_requests_in_progress(1);
    expectSendMessage({expected});
    expectSendMessage2({expected});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  EXPECT_CALL(*response_timer2, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb2();

  // Complete the long-lived request; after both reporters observe rq_active_ = 0, both skip the
  // cluster on the next idle period.
  host->stats().rq_active_.dec();
  HostUtility::chargeRequestSuccess(*host);
  recordHostLoadUpdate(cluster);

  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    auto expected1 = makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* loc = expected1.add_upstream_locality_stats();
    loc->mutable_locality()->MergeFrom(locality);
    loc->set_total_successful_requests(1);
    expectSendMessage({expected1});
    auto expected2 = makeClusterStats("foo", 0, std::chrono::microseconds(1));
    expectSendMessage2({expected2});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  EXPECT_CALL(*response_timer2, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb2();

  // Idle period: neither reporter visits the cluster's hosts when skipping is enabled.
  expectHostsVisited(host_set, /*visited_when_skipping_idle_clusters=*/false);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  expectHostsVisited(host_set, /*visited_when_skipping_idle_clusters=*/false);
  expectSendMessage2({makeClusterStats("foo", 0, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer2, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb2();
  verifyHostVisitExpectations();

  EXPECT_CALL(*retry_timer2, disableTimer());
  EXPECT_CALL(*response_timer2, disableTimer());
  EXPECT_CALL(async_stream2, resetStream());
  reporter2.reset();
}

// Validate that requests in progress in a non-zero priority/locality keep the cluster visited
// across reports even when priority 0 / locality 0 is idle.
TEST_P(LoadStatsReporterImplTest, RequestsInProgressAcrossPrioritiesAndLocalities) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(3));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set0 = *cluster.prioritySet().getMockHostSet(0);
  MockHostSet& host_set1 = *cluster.prioritySet().getMockHostSet(1);
  ::envoy::config::core::v3::Locality locality0;
  locality0.set_region("mars");
  ::envoy::config::core::v3::Locality locality1;
  locality1.set_region("venus");
  HostSharedPtr host0 = makeTestHost("host0", locality0);
  HostSharedPtr host1 = makeTestHost("host1", locality1);
  host_set0.hosts_ = {host0};
  host_set0.hosts_per_locality_ = makeHostsPerLocality({{host0}});
  host_set1.hosts_ = {host1};
  host_set1.hosts_per_locality_ = makeHostsPerLocality({{host1}});
  addActiveCluster("foo", cluster);
  deliverLoadStatsResponse({"foo"});

  // Period 1: request issued on priority 1 / locality1 while priority 0 / locality0 stays idle.
  HostUtility::chargeRequestIssued(*host1);
  recordHostLoadUpdate(cluster);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set0, true);
  expectHostsVisited(host_set1, true);
  {
    envoy::config::endpoint::v3::ClusterStats expected =
        makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* loc = expected.add_upstream_locality_stats();
    loc->mutable_locality()->set_region("venus");
    loc->set_priority(1);
    loc->set_total_issued_requests(1);
    loc->set_total_requests_in_progress(1);
    expectSendMessage({expected});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  // Period 2: no updates, but priority 1 still has a request in progress so the cluster is visited.
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set0, true);
  expectHostsVisited(host_set1, true);
  {
    envoy::config::endpoint::v3::ClusterStats expected =
        makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* loc = expected.add_upstream_locality_stats();
    loc->mutable_locality()->set_region("venus");
    loc->set_priority(1);
    loc->set_total_requests_in_progress(1);
    expectSendMessage({expected});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  // Period 3: request ends without success/error; visited once more to observe rq_active == 0.
  host1->stats().rq_active_.dec();
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set0, true);
  expectHostsVisited(host_set1, true);
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  // Period 4: both priorities are now idle and skipped.
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set0, false);
  expectHostsVisited(host_set1, false);
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();
}

// Validate that when an idle cluster is replaced under the same name (e.g. a CDS update), new
// host load updates on the replacement cluster still wake it and are reported.
TEST_P(LoadStatsReporterImplTest, ReplacedIdleClusterWithHostsReportsNewLoad) {
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(3));

  ::envoy::config::core::v3::Locality locality;
  locality.set_region("mars");

  NiceMock<MockClusterMockPrioritySet> cluster1;
  MockHostSet& host_set1 = *cluster1.prioritySet().getMockHostSet(0);
  HostSharedPtr host1 = makeTestHost("host1", locality);
  host_set1.hosts_ = {host1};
  host_set1.hosts_per_locality_ = makeHostsPerLocality({{host1}});
  addActiveCluster("foo", cluster1);
  deliverLoadStatsResponse({"foo"});

  // Period 1 (initial visit) and Period 2 (idle).
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set1, true);
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set1, false);
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  // Replace "foo" with a new cluster instance while it is idle.
  NiceMock<MockClusterMockPrioritySet> cluster2;
  MockHostSet& host_set2 = *cluster2.prioritySet().getMockHostSet(0);
  HostSharedPtr host2 = makeTestHost("host2", locality);
  host_set2.hosts_ = {host2};
  host_set2.hosts_per_locality_ = makeHostsPerLocality({{host2}});
  removeActiveCluster("foo");
  addActiveCluster("foo", cluster2);

  // Period 3: still idle under the replacement cluster.
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set2, false);
  expectSendMessage({makeClusterStats("foo", 0, std::chrono::microseconds(1))});
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();

  // Period 4: load on the replacement cluster marks its HostLoadUpdates and is reported.
  addStats(cluster2, host2, 5.0);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  expectHostsVisited(host_set2, true);
  {
    envoy::config::endpoint::v3::ClusterStats expected =
        makeClusterStats("foo", 0, std::chrono::microseconds(1));
    auto* loc = expected.add_upstream_locality_stats();
    loc->mutable_locality()->set_region("mars");
    loc->set_total_successful_requests(1);
    loc->set_total_issued_requests(1);
    addStatExpectation(loc, "metric_a", 1, 5.0);
    expectSendMessage({expected});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
  verifyHostVisitExpectations();
}

// The tests below are run with envoy.reloadable_features.report_load_for_non_zero_stats enabled
// and disabled, each with the skipping of idle clusters enabled and disabled.
class LoadStatsReporterImplNonZeroStatsTest
    : public LoadStatsReporterImplTestBase,
      public testing::WithParamInterface<std::tuple<bool, bool>> {
public:
  LoadStatsReporterImplNonZeroStatsTest()
      : LoadStatsReporterImplTestBase(std::get<0>(GetParam())) {}

  bool reportLoadForNonZeroStats() const { return std::get<1>(GetParam()); }
};

INSTANTIATE_TEST_SUITE_P(ReportLoadForNonZeroStats, LoadStatsReporterImplNonZeroStatsTest,
                         testing::Combine(testing::Bool(), testing::Bool()),
                         [](const testing::TestParamInfo<std::tuple<bool, bool>>& info) {
                           return std::string(std::get<0>(info.param) ? "SkipIdleClusters"
                                                                      : "VisitAllClusters") +
                                  (std::get<1>(info.param) ? "_NonZeroStatsEnabled"
                                                           : "_NonZeroStatsDisabled");
                         });

// Validate that with send_all_clusters, the request stats, custom load metrics and drops of a
// cluster are reported in the same way as with an explicit list of clusters, including the stats
// per endpoint when reporting with endpoint granularity.
TEST_P(LoadStatsReporterImplNonZeroStatsTest, SendAllClustersEndpointGranularityAndCustomMetrics) {
  scoped_runtime_.mergeValues({{"envoy.reloadable_features.report_load_for_non_zero_stats",
                                reportLoadForNonZeroStats() ? "true" : "false"}});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage({});
  createLoadStatsReporter();
  time_system_.advanceTimeWait(std::chrono::microseconds(3));

  NiceMock<MockClusterMockPrioritySet> cluster;
  MockHostSet& host_set = *cluster.prioritySet().getMockHostSet(0);
  ::envoy::config::core::v3::Locality locality;
  locality.set_region("test_region");
  HostSharedPtr host1 = makeTestHost("host1", locality);
  HostSharedPtr host2 = makeTestHost("host2", locality);
  host_set.hosts_ = {host1, host2};
  host_set.hosts_per_locality_ = makeHostsPerLocality({{host1, host2}});
  cluster.info_->eds_service_name_ = "eds_service_for_foo";
  addActiveCluster("foo", cluster);
  deliverLoadStatsResponse({}, /*report_endpoint_granularity=*/true, /*send_all_clusters=*/true);

  addStats(cluster, host1, 10.0);
  addStats(cluster, host2, 20.0, 2.0);
  cluster.info_->load_report_stats_.upstream_rq_dropped_.add(3);
  cluster.info_->load_report_stats_.upstream_rq_drop_overload_.add(4);
  time_system_.advanceTimeWait(std::chrono::microseconds(1));
  {
    envoy::config::endpoint::v3::ClusterStats expected_cluster_stats;
    expected_cluster_stats.set_cluster_name("foo");
    expected_cluster_stats.set_cluster_service_name("eds_service_for_foo");
    expected_cluster_stats.set_total_dropped_requests(3);
    setDropOverload(expected_cluster_stats, 4);
    expected_cluster_stats.mutable_load_report_interval()->MergeFrom(
        Protobuf::util::TimeUtil::MicrosecondsToDuration(1));

    auto* expected_locality_stats = expected_cluster_stats.add_upstream_locality_stats();
    expected_locality_stats->mutable_locality()->MergeFrom(locality);
    expected_locality_stats->set_total_successful_requests(2);
    expected_locality_stats->set_total_issued_requests(2);
    addStatExpectation(expected_locality_stats, "metric_a", 2, 30.0);
    addStatExpectation(expected_locality_stats, "metric_b", 1, 2.0);

    auto* endpoint_stats1 = expected_locality_stats->add_upstream_endpoint_stats();
    endpoint_stats1->mutable_address()->mutable_socket_address()->set_address("127.0.0.1");
    endpoint_stats1->mutable_address()->mutable_socket_address()->set_port_value(80);
    endpoint_stats1->set_total_successful_requests(1);
    endpoint_stats1->set_total_issued_requests(1);
    addEndpointStatExpectation(endpoint_stats1, "metric_a", 1, 10.0);

    auto* endpoint_stats2 = expected_locality_stats->add_upstream_endpoint_stats();
    endpoint_stats2->mutable_address()->mutable_socket_address()->set_address("127.0.0.1");
    endpoint_stats2->mutable_address()->mutable_socket_address()->set_port_value(80);
    endpoint_stats2->set_total_successful_requests(1);
    endpoint_stats2->set_total_issued_requests(1);
    addEndpointStatExpectation(endpoint_stats2, "metric_a", 1, 20.0);
    addEndpointStatExpectation(endpoint_stats2, "metric_b", 1, 2.0);

    expectSendMessage({expected_cluster_stats});
  }
  EXPECT_CALL(*response_timer_, enableTimer(std::chrono::milliseconds(42000), _));
  response_timer_cb_();
}

} // namespace
} // namespace Upstream
} // namespace Envoy
