#include <chrono>

#include "envoy/api/api.h"
#include "envoy/event/dispatcher.h"
#include "envoy/upstream/cluster_manager.h"

#include "source/common/common/thread.h"
#include "source/common/config/xds_resource.h"

#include "test/common/upstream/cluster_manager_impl_test_common.h"
#include "test/mocks/upstream/cluster_priority_set.h"
#include "test/mocks/upstream/od_cds_api.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::Invoke;
using testing::Return;

namespace Envoy {
namespace Upstream {
namespace {

class ODCDTest : public ClusterManagerImplTest {
public:
  void SetUp() override {
    create(defaultConfig());
    odcds_ = MockOdCdsApi::create();
    // The cluster manager consults isKnownMissing() on every discovery request. Allow any number
    // of such calls in all tests, answered with false.
    ON_CALL(*odcds_, isKnownMissing(_)).WillByDefault(Return(false));
    odcds_handle_ = cluster_manager_->createOdCdsApiHandle(odcds_);
  }

  void TearDown() override {
    odcds_.reset();
    odcds_handle_.reset();
    factory_.tls_.shutdownThread();
  }

  ClusterDiscoveryCallbackPtr createCallback() {
    return std::make_unique<ClusterDiscoveryCallback>(
        [this](ClusterDiscoveryStatus cluster_status) {
          UNREFERENCED_PARAMETER(cluster_status);
          ++callback_call_count_;
        });
  }

  ClusterDiscoveryCallbackPtr createCallback(ClusterDiscoveryStatus expected_cluster_status) {
    return std::make_unique<ClusterDiscoveryCallback>(
        [this, expected_cluster_status](ClusterDiscoveryStatus cluster_status) {
          EXPECT_EQ(expected_cluster_status, cluster_status);
          ++callback_call_count_;
        });
  }

  MockOdCdsApiSharedPtr odcds_;
  OdCdsApiHandlePtr odcds_handle_;
  std::chrono::milliseconds timeout_ = std::chrono::milliseconds(5000);
  unsigned callback_call_count_ = 0u;
};

// Check that we create a valid handle for valid config source and null resource locator.
TEST_F(ODCDTest, TestAllocate) {
  envoy::config::core::v3::ConfigSource config;
  OptRef<xds::core::v3::ResourceLocator> locator;
  ProtobufMessage::MockValidationVisitor mock_visitor;

  config.mutable_api_config_source()->set_api_type(
      envoy::config::core::v3::ApiConfigSource::DELTA_GRPC);
  config.mutable_api_config_source()->set_transport_api_version(envoy::config::core::v3::V3);
  config.mutable_api_config_source()->mutable_refresh_delay()->set_seconds(1);
  config.mutable_api_config_source()->add_grpc_services()->mutable_envoy_grpc()->set_cluster_name(
      "static_cluster");

  auto handle =
      *cluster_manager_->allocateOdCdsApi(&OdCdsApiImpl::create, config, locator, mock_visitor);
  EXPECT_NE(handle, nullptr);
}

// Check that we create a valid handle for valid config source and resource locator.
TEST_F(ODCDTest, TestAllocateWithLocator) {
  envoy::config::core::v3::ConfigSource config;
  ProtobufMessage::MockValidationVisitor mock_visitor;

  config.mutable_api_config_source()->set_api_type(
      envoy::config::core::v3::ApiConfigSource::DELTA_GRPC);
  config.mutable_api_config_source()->set_transport_api_version(envoy::config::core::v3::V3);
  config.mutable_api_config_source()->mutable_refresh_delay()->set_seconds(1);
  config.mutable_api_config_source()->add_grpc_services()->mutable_envoy_grpc()->set_cluster_name(
      "static_cluster");

  auto locator =
      Config::XdsResourceIdentifier::decodeUrl("xdstp://foo/envoy.config.cluster.v3.Cluster/bar")
          .value();
  auto handle =
      *cluster_manager_->allocateOdCdsApi(&OdCdsApiImpl::create, config, locator, mock_visitor);
  EXPECT_NE(handle, nullptr);
}

// Check if requesting for an unknown cluster calls into ODCDS instead of invoking the callback.
TEST_F(ODCDTest, TestRequest) {
  auto cb = createCallback();
  EXPECT_CALL(*odcds_, updateOnDemand("cluster_foo"));
  auto handle =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb), timeout_);
  EXPECT_EQ(callback_call_count_, 0);
}

// Check if repeatedly requesting for an unknown cluster calls only once into ODCDS instead of
// invoking the callbacks.
TEST_F(ODCDTest, TestRequestRepeated) {
  auto cb1 = createCallback();
  auto cb2 = createCallback();
  EXPECT_CALL(*odcds_, updateOnDemand("cluster_foo"));
  auto handle1 =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb1), timeout_);
  auto handle2 =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb2), timeout_);
  EXPECT_EQ(callback_call_count_, 0);
  EXPECT_EQ(1, factory_.stats_.counter("cluster_manager.odcds.discovery_attempt").value());
  EXPECT_EQ(0, factory_.stats_.counter("cluster_manager.odcds.discovery_success").value());
}

// Check if requesting an unknown cluster calls into ODCDS, even after the successful discovery of
// the cluster and its following expiration (removal). Also make sure that the callback is called on
// the successful discovery.
TEST_F(ODCDTest, TestClusterRediscovered) {
  auto cb = createCallback(ClusterDiscoveryStatus::Available);
  EXPECT_CALL(*odcds_, updateOnDemand("cluster_foo")).Times(2);
  auto handle =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb), timeout_);
  ASSERT_OK(cluster_manager_->addOrUpdateCluster(defaultStaticCluster("cluster_foo"), "version1"));
  EXPECT_EQ(callback_call_count_, 1);
  EXPECT_EQ(1, factory_.stats_.counter("cluster_manager.odcds.discovery_attempt").value());
  EXPECT_EQ(1, factory_.stats_.counter("cluster_manager.odcds.discovery_success").value());
  handle.reset();
  cluster_manager_->removeCluster("cluster_foo");
  cb = createCallback();
  handle = odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb), timeout_);
  EXPECT_EQ(callback_call_count_, 1);
  EXPECT_EQ(2, factory_.stats_.counter("cluster_manager.odcds.discovery_attempt").value());
  EXPECT_EQ(1, factory_.stats_.counter("cluster_manager.odcds.discovery_success").value());
}

// Check if requesting an unknown cluster calls into ODCDS, even after the expired discovery of the
// cluster. Also make sure that the callback is called on the expired discovery.
TEST_F(ODCDTest, TestClusterRediscoveredAfterExpiration) {
  auto cb = createCallback(ClusterDiscoveryStatus::Timeout);
  EXPECT_CALL(*odcds_, updateOnDemand("cluster_foo")).Times(2);
  auto handle =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb), timeout_);
  cluster_manager_->notifyExpiredDiscovery("cluster_foo");
  EXPECT_EQ(callback_call_count_, 1);
  EXPECT_EQ(1, factory_.stats_.counter("cluster_manager.odcds.discovery_attempt").value());
  EXPECT_EQ(0, factory_.stats_.counter("cluster_manager.odcds.discovery_success").value());
  EXPECT_EQ(1, factory_.stats_.counter("cluster_manager.odcds.discovery_timeout").value());
  handle.reset();
  cb = createCallback();
  handle = odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb), timeout_);
  EXPECT_EQ(callback_call_count_, 1);
  EXPECT_EQ(2, factory_.stats_.counter("cluster_manager.odcds.discovery_attempt").value());
}

// Check if requesting an unknown cluster calls into ODCDS, even after
// the discovery found out that the cluster is missing in the
// management server. Also make sure that the callback is called on
// the failed discovery.
TEST_F(ODCDTest, TestClusterRediscoveredAfterMissing) {
  auto cb = createCallback(ClusterDiscoveryStatus::Missing);
  EXPECT_CALL(*odcds_, updateOnDemand("cluster_foo")).Times(2);
  auto handle =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb), timeout_);
  cluster_manager_->notifyMissingCluster("cluster_foo");
  EXPECT_EQ(callback_call_count_, 1);
  EXPECT_EQ(1, factory_.stats_.counter("cluster_manager.odcds.discovery_attempt").value());
  EXPECT_EQ(0, factory_.stats_.counter("cluster_manager.odcds.discovery_success").value());
  EXPECT_EQ(1, factory_.stats_.counter("cluster_manager.odcds.discovery_missing").value());
  handle.reset();
  cb = createCallback();
  handle = odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb), timeout_);
  EXPECT_EQ(callback_call_count_, 1);
  EXPECT_EQ(2, factory_.stats_.counter("cluster_manager.odcds.discovery_attempt").value());
}

// Check that we do nothing if we get a notification about irrelevant
// missing cluster.
TEST_F(ODCDTest, TestIrrelevantNotifyMissingCluster) {
  auto cb = createCallback(ClusterDiscoveryStatus::Timeout);
  EXPECT_CALL(*odcds_, updateOnDemand("cluster_foo"));
  auto handle =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb), timeout_);
  cluster_manager_->notifyMissingCluster("cluster_bar");
  EXPECT_EQ(callback_call_count_, 0);
  EXPECT_EQ(0, factory_.stats_.counter("cluster_manager.odcds.discovery_missing").value());
}

// Check that the callback is not called when some other cluster is added.
TEST_F(ODCDTest, TestDiscoveryManagerIgnoresIrrelevantClusters) {
  auto cb = std::make_unique<ClusterDiscoveryCallback>([](ClusterDiscoveryStatus) {
    ADD_FAILURE() << "The callback should not be called for irrelevant clusters";
  });
  EXPECT_CALL(*odcds_, updateOnDemand("cluster_foo"));
  auto handle =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb), timeout_);
  ASSERT_OK(
      cluster_manager_->addOrUpdateCluster(defaultStaticCluster("cluster_irrelevant"), "version1"));
  EXPECT_EQ(0, factory_.stats_.counter("cluster_manager.odcds.discovery_success").value());
}

// Start a couple of discoveries and drop the discovery handles in different order, make sure no
// callbacks are invoked when discoveries are done.
TEST_F(ODCDTest, TestDroppingHandles) {
  auto cb1 = std::make_unique<ClusterDiscoveryCallback>(
      [](ClusterDiscoveryStatus) { ADD_FAILURE() << "The callback 1 should not be called"; });
  auto cb2 = std::make_unique<ClusterDiscoveryCallback>(
      [](ClusterDiscoveryStatus) { ADD_FAILURE() << "The callback 2 should not be called"; });
  auto cb3 = std::make_unique<ClusterDiscoveryCallback>(
      [](ClusterDiscoveryStatus) { ADD_FAILURE() << "The callback 3 should not be called"; });
  auto cb4 = std::make_unique<ClusterDiscoveryCallback>(
      [](ClusterDiscoveryStatus) { ADD_FAILURE() << "The callback 4 should not be called"; });
  EXPECT_CALL(*odcds_, updateOnDemand("cluster_foo1"));
  EXPECT_CALL(*odcds_, updateOnDemand("cluster_foo2"));
  EXPECT_CALL(*odcds_, updateOnDemand("cluster_foo3"));
  EXPECT_CALL(*odcds_, updateOnDemand("cluster_foo4"));
  auto handle1 =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo1", std::move(cb1), timeout_);
  auto handle2 =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo2", std::move(cb2), timeout_);
  auto handle3 =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo3", std::move(cb3), timeout_);
  auto handle4 =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo4", std::move(cb4), timeout_);

  handle2.reset();
  handle3.reset();
  handle1.reset();
  handle4.reset();

  ASSERT_OK(cluster_manager_->addOrUpdateCluster(defaultStaticCluster("cluster_foo1"), "version1"));
  ASSERT_OK(cluster_manager_->addOrUpdateCluster(defaultStaticCluster("cluster_foo2"), "version1"));
  ASSERT_OK(cluster_manager_->addOrUpdateCluster(defaultStaticCluster("cluster_foo3"), "version1"));
  ASSERT_OK(cluster_manager_->addOrUpdateCluster(defaultStaticCluster("cluster_foo4"), "version1"));
}

// Checks that dropping discovery handles will result in callbacks not being invoked.
TEST_F(ODCDTest, TestHandles) {
  auto cb1 = createCallback(ClusterDiscoveryStatus::Available);
  auto cb2 = std::make_unique<ClusterDiscoveryCallback>(
      [](ClusterDiscoveryStatus) { ADD_FAILURE() << "The callback 2 should not be called"; });
  auto cb3 = std::make_unique<ClusterDiscoveryCallback>(
      [](ClusterDiscoveryStatus) { ADD_FAILURE() << "The callback 3 should not be called"; });
  auto cb4 = createCallback(ClusterDiscoveryStatus::Available);
  EXPECT_CALL(*odcds_, updateOnDemand("cluster_foo"));
  auto handle1 =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb1), timeout_);
  auto handle2 =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb2), timeout_);
  auto handle3 =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb3), timeout_);
  auto handle4 =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb4), timeout_);

  // handle1 and handle4 are left intact, so their respective callbacks will be invoked.
  handle2.reset();
  handle3.reset();

  ASSERT_OK(cluster_manager_->addOrUpdateCluster(defaultStaticCluster("cluster_foo"), "version1"));
  EXPECT_EQ(callback_call_count_, 2);
  EXPECT_EQ(1, factory_.stats_.counter("cluster_manager.odcds.discovery_attempt").value());
  EXPECT_EQ(1, factory_.stats_.counter("cluster_manager.odcds.discovery_success").value());
}

// Check if callback is invoked when trying to discover a cluster we already know about. It should
// not call into ODCDS in such case.
TEST_F(ODCDTest, TestCallbackWithExistingCluster) {
  auto cb = createCallback(ClusterDiscoveryStatus::Available);
  ASSERT_OK(cluster_manager_->addOrUpdateCluster(defaultStaticCluster("cluster_foo"), "version1"));
  EXPECT_CALL(*odcds_, updateOnDemand("cluster_foo")).Times(0);
  auto handle =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb), timeout_);
  EXPECT_EQ(callback_call_count_, 1);
  EXPECT_EQ(0, factory_.stats_.counter("cluster_manager.odcds.discovery_attempt").value());
  EXPECT_EQ(0, factory_.stats_.counter("cluster_manager.odcds.discovery_success").value());
}

// Checks that the cluster manager detects that a thread has requested a cluster that some other
// thread already did earlier, so it does not start another discovery process.
TEST_F(ODCDTest, TestMainThreadDiscoveryInProgressDetection) {
  EXPECT_CALL(*odcds_, updateOnDemand("cluster_foo"));
  auto cb1 = createCallback();
  auto cb2 = createCallback();
  auto handle1 =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb1), timeout_);
  auto cdm = cluster_manager_->createAndSwapClusterDiscoveryManager("another_fake_thread");
  auto handle2 =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb2), timeout_);
  EXPECT_EQ(1, factory_.stats_.counter("cluster_manager.odcds.discovery_attempt").value());
}

// Test that destroying an OdCdsApiHandle from a worker thread does not cause SIGABRT.
// The handle no longer accesses the subscription directly, so destruction is safe
// from any thread. The subscription itself persists in ClusterManagerImpl.
TEST_F(ODCDTest, TestDestroyHandleFromWorkerThread) {
  auto handle_to_destroy = cluster_manager_->createOdCdsApiHandle(odcds_);

  bool destruction_completed = false;
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr worker_dispatcher(api->allocateDispatcher("test_worker_thread"));

  Thread::ThreadPtr worker_thread = Thread::threadFactoryForTest().createThread(
      [&handle_to_destroy, &destruction_completed, &worker_dispatcher]() {
        Thread::SkipAsserts skip;

        EXPECT_FALSE(Thread::MainThread::isMainThread());

        handle_to_destroy.reset();
        destruction_completed = true;

        worker_dispatcher->run(Event::Dispatcher::RunType::NonBlock);
      });

  worker_thread->join();
  EXPECT_TRUE(destruction_completed);
}

// Check that a request for a cluster the ODCDS source already knows to be missing is answered
// immediately from that remembered answer, without starting another discovery and without
// leaving anything pending.
TEST_F(ODCDTest, TestKnownMissingClusterAnsweredImmediately) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.odcds_missing_cluster_cache", "true"}});

  auto cb = createCallback(ClusterDiscoveryStatus::Missing);
  EXPECT_CALL(*odcds_, isKnownMissing("cluster_foo")).Times(2).WillRepeatedly(Return(true));
  EXPECT_CALL(*odcds_, recordKnownMissingAnswer()).Times(2);
  EXPECT_CALL(*odcds_, updateOnDemand(_)).Times(0);
  auto handle =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb), timeout_);
  EXPECT_EQ(callback_call_count_, 1);

  // The request left nothing pending behind: later notifications about the cluster invoke
  // nothing.
  cluster_manager_->notifyMissingCluster("cluster_foo");
  cluster_manager_->notifyExpiredDiscovery("cluster_foo");
  EXPECT_EQ(callback_call_count_, 1);

  // A repeated request is also answered immediately from the remembered answer.
  auto cb2 = createCallback(ClusterDiscoveryStatus::Missing);
  auto handle2 =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb2), timeout_);
  EXPECT_EQ(callback_call_count_, 2);
}

// Check that a source that doesn't know the cluster to be missing is asked as before, and the
// discovery answer still reaches the callback.
TEST_F(ODCDTest, TestNotKnownMissingClusterStartsDiscovery) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.odcds_missing_cluster_cache", "true"}});

  auto cb = createCallback(ClusterDiscoveryStatus::Missing);
  EXPECT_CALL(*odcds_, isKnownMissing("cluster_foo")).WillOnce(Return(false));
  EXPECT_CALL(*odcds_, updateOnDemand("cluster_foo"));
  auto handle =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb), timeout_);
  EXPECT_EQ(callback_call_count_, 0);
  cluster_manager_->notifyMissingCluster("cluster_foo");
  EXPECT_EQ(callback_call_count_, 1);
}

// Check that the remembered answer is not consulted while the requested cluster is warming,
// e.g. because another config source delivered it meanwhile: the discovery proceeds and the
// cluster lifecycle callbacks answer Available once the warm-up completes.
TEST_F(ODCDTest, TestKnownMissingClusterIgnoredWhileWarming) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.odcds_missing_cluster_cache", "true"}});

  // Create a cluster that stays in the warming state: its initialization callback is captured
  // and never invoked.
  const std::string warming_cluster_yaml = R"EOF(
    name: cluster_foo
    connect_timeout: 0.250s
    type: EDS
    eds_cluster_config:
      eds_config:
        api_config_source:
          api_type: GRPC
          grpc_services:
            envoy_grpc:
              cluster_name: static_cluster
  )EOF";
  const auto warming_cluster_config = parseClusterFromV3Yaml(warming_cluster_yaml);
  std::shared_ptr<MockClusterMockPrioritySet> warming_cluster =
      std::make_shared<testing::NiceMock<MockClusterMockPrioritySet>>();
  warming_cluster->info_->name_ = "cluster_foo";
  std::function<void()> cluster_init_callback;
  EXPECT_CALL(*warming_cluster, initialize(_))
      .WillOnce(testing::SaveArg<0>(&cluster_init_callback));
  EXPECT_CALL(factory_, clusterFromProto_(_, _, _))
      .WillOnce(Return(std::make_pair(warming_cluster, nullptr)));
  ASSERT_OK(cluster_manager_->addOrUpdateCluster(warming_cluster_config, "version1"));

  // Even if the source reports the cluster as missing, the request for a warming cluster is not
  // answered from the remembered answer; it starts a discovery as before.
  auto cb = createCallback();
  EXPECT_CALL(*odcds_, isKnownMissing(_)).WillRepeatedly(Return(true));
  EXPECT_CALL(*odcds_, updateOnDemand("cluster_foo"));
  auto handle =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb), timeout_);
  EXPECT_EQ(callback_call_count_, 0);
}

// Check that with the runtime guard disabled, a request for a cluster the source reports as
// missing is not answered from the remembered answer and calls into ODCDS again like it used to.
TEST_F(ODCDTest, TestMissingClusterCacheDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.odcds_missing_cluster_cache", "false"}});

  auto cb = createCallback();
  EXPECT_CALL(*odcds_, isKnownMissing(_)).WillRepeatedly(Return(true));
  EXPECT_CALL(*odcds_, updateOnDemand("cluster_foo"));
  auto handle =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb), timeout_);
  EXPECT_EQ(callback_call_count_, 0);
}

TEST_F(ODCDTest, TestKnownMissingAnswerFlushesQueuedCallbacks) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.odcds_missing_cluster_cache", "true"}});

  EXPECT_CALL(*odcds_, isKnownMissing("cluster_foo")).Times(2).WillRepeatedly(Return(true));
  EXPECT_CALL(*odcds_, recordKnownMissingAnswer()).Times(2);
  EXPECT_CALL(*odcds_, updateOnDemand(_)).Times(0);

  // Capture the answer posted back to the worker instead of running it inline; later posts fall
  // through to the inline-run default.
  Event::PostCb captured_answer;
  EXPECT_CALL(factory_.tls_.dispatcher_, post(_)).WillRepeatedly([](Event::PostCb cb) { cb(); });
  EXPECT_CALL(factory_.tls_.dispatcher_, post(_))
      .WillOnce([&captured_answer](Event::PostCb cb) { captured_answer = std::move(cb); })
      .RetiresOnSaturation();

  auto cb1 = createCallback(ClusterDiscoveryStatus::Missing);
  auto handle1 =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb1), timeout_);
  // Queues behind the in-flight request on this worker, does not post to the main thread.
  auto cb2 = createCallback(ClusterDiscoveryStatus::Missing);
  auto handle2 =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb2), timeout_);
  EXPECT_EQ(callback_call_count_, 0);

  ASSERT_TRUE(captured_answer != nullptr);
  captured_answer();
  EXPECT_EQ(callback_call_count_, 2);

  // The worker's callback list was emptied, so a new request posts to the main thread and gets
  // answered anew.
  auto cb3 = createCallback(ClusterDiscoveryStatus::Missing);
  auto handle3 =
      odcds_handle_->requestOnDemandClusterDiscovery("cluster_foo", std::move(cb3), timeout_);
  EXPECT_EQ(callback_call_count_, 3);
}

// Check that a requested name that is the wildcard or a glob, plain or xdstp://, is answered as
// missing without calling into ODCDS, and that nothing is left pending for it.
TEST_F(ODCDTest, TestGlobClusterNameAnsweredMissingWithoutDiscovery) {
  EXPECT_CALL(*odcds_, updateOnDemand(_)).Times(0);
  const std::vector<std::string> names = {
      "*",
      "ns/*",
      "xdstp://auth/envoy.config.cluster.v3.Cluster/*",
      "xdstp://auth/envoy.config.cluster.v3.Cluster/ns/*",
      // The xDS muxes decode the id of an xdstp:// name before sending it.
      "xdstp://auth/envoy.config.cluster.v3.Cluster/ns/%2a",
      "xdstp://auth/envoy.config.cluster.v3.Cluster/ns%2f%2A",
  };
  for (const std::string& name : names) {
    auto cb = createCallback(ClusterDiscoveryStatus::Missing);
    auto handle = odcds_handle_->requestOnDemandClusterDiscovery(name, std::move(cb), timeout_);
    cluster_manager_->notifyExpiredDiscovery(name);
  }
  EXPECT_EQ(callback_call_count_, names.size());
  // No discovery was started, so nothing was left pending to time out.
  EXPECT_EQ(0, factory_.stats_.counter("cluster_manager.odcds.discovery_attempt").value());
  EXPECT_EQ(0, factory_.stats_.counter("cluster_manager.odcds.discovery_timeout").value());
}

// Check that the answer for a glob name also answers a request for it that queued on the same
// worker while the first one was being answered.
TEST_F(ODCDTest, TestGlobClusterNameAnswerFlushesQueuedCallbacks) {
  EXPECT_CALL(*odcds_, updateOnDemand(_)).Times(0);

  // Capture the answer posted back to the worker instead of running it inline; later posts fall
  // through to the inline-run default.
  Event::PostCb captured_answer;
  EXPECT_CALL(factory_.tls_.dispatcher_, post(_)).WillRepeatedly([](Event::PostCb cb) { cb(); });
  EXPECT_CALL(factory_.tls_.dispatcher_, post(_))
      .WillOnce([&captured_answer](Event::PostCb cb) { captured_answer = std::move(cb); })
      .RetiresOnSaturation();

  const std::string name = "xdstp://auth/envoy.config.cluster.v3.Cluster/ns/%2a";
  auto handle1 = odcds_handle_->requestOnDemandClusterDiscovery(
      name, createCallback(ClusterDiscoveryStatus::Missing), timeout_);
  // Queues behind the in-flight request on this worker, does not post to the main thread.
  auto handle2 = odcds_handle_->requestOnDemandClusterDiscovery(
      name, createCallback(ClusterDiscoveryStatus::Missing), timeout_);
  EXPECT_EQ(callback_call_count_, 0);

  ASSERT_TRUE(captured_answer != nullptr);
  captured_answer();
  EXPECT_EQ(callback_call_count_, 2);
}

// Check that the name of one cluster is still discovered, plain or xdstp://, including one with a
// "*" that is not a glob.
TEST_F(ODCDTest, TestSingleClusterNameStillDiscovered) {
  for (const std::string name :
       {"cluster_foo", "ns/foo*", "xdstp://auth/envoy.config.cluster.v3.Cluster/ns/foo",
        "xdstp://auth/envoy.config.cluster.v3.Cluster/ns/%2afoo"}) {
    EXPECT_CALL(*odcds_, updateOnDemand(name));
    auto handle = odcds_handle_->requestOnDemandClusterDiscovery(name, createCallback(), timeout_);
  }
  EXPECT_EQ(callback_call_count_, 0);
}

TEST_F(ODCDTest, TestGlobClusterNameDiscoveredWithRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.on_demand_reject_globs", "false"}});

  const std::string name = "xdstp://auth/envoy.config.cluster.v3.Cluster/ns/%2a";
  EXPECT_CALL(*odcds_, updateOnDemand(name));
  auto handle = odcds_handle_->requestOnDemandClusterDiscovery(name, createCallback(), timeout_);
  EXPECT_EQ(callback_call_count_, 0);
}

// Check that a requested name with the xdstp: scheme that does not decode is answered as missing
// without calling into ODCDS.
TEST_F(ODCDTest, TestUndecodableXdstpClusterNameAnsweredMissingWithoutDiscovery) {
  EXPECT_CALL(*odcds_, updateOnDemand(_)).Times(0);
  for (const std::string name :
       {"xdstp:", "xdstp://auth", "xdstp://auth/", "xdstp://auth//ns/foo"}) {
    auto handle = odcds_handle_->requestOnDemandClusterDiscovery(
        name, createCallback(ClusterDiscoveryStatus::Missing), timeout_);
  }
  EXPECT_EQ(callback_call_count_, 4);
  EXPECT_EQ(0, factory_.stats_.counter("cluster_manager.odcds.discovery_attempt").value());
}

} // namespace
} // namespace Upstream
} // namespace Envoy
