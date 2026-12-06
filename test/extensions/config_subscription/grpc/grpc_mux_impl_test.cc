#include <memory>

#include "envoy/config/endpoint/v3/endpoint.pb.h"
#include "envoy/config/endpoint/v3/endpoint.pb.validate.h"
#include "envoy/config/xds_config_tracker.h"
#include "envoy/config/xds_resources_delegate.h"
#include "envoy/service/discovery/v3/discovery.pb.h"

#include "source/common/common/empty_string.h"
#include "source/common/config/api_version.h"
#include "source/common/config/null_grpc_mux_impl.h"
#include "source/common/config/protobuf_link_hacks.h"
#include "source/common/config/utility.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/extensions/config_subscription/grpc/grpc_mux_impl.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/mocks/common.h"
#include "test/mocks/config/custom_config_validators.h"
#include "test/mocks/config/eds_resources_cache.h"
#include "test/mocks/config/mocks.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/grpc/mocks.h"
#include "test/mocks/local_info/mocks.h"
#include "test/mocks/upstream/load_stats_reporter.h"
#include "test/test_common/logging.h"
#include "test/test_common/resources.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/test_time.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using ::Envoy::StatusHelpers::IsOk;
using testing::_;
using testing::AtLeast;
using testing::InSequence;
using testing::IsSubstring;
using testing::NiceMock;
using ::testing::Not;
using testing::Return;
using testing::ReturnRef;
using testing::SaveArg;

using testing::Contains;
using testing::UnorderedElementsAre;

namespace Envoy {
namespace Config {
namespace {

// We test some mux specific stuff below, other unit test coverage for singleton use of GrpcMuxImpl
// is provided in [grpc_]subscription_impl_test.cc.
class GrpcMuxImplTestBase : public testing::TestWithParam<bool> {
public:
  GrpcMuxImplTestBase()
      : async_client_(new Grpc::MockAsyncClient()),
        config_validators_(std::make_unique<NiceMock<MockCustomConfigValidators>>()),
        resource_decoder_(std::make_shared<NiceMock<MockOpaqueResourceDecoder>>()),
        control_plane_connected_state_(
            stats_.gauge("control_plane.connected_state", Stats::Gauge::ImportMode::NeverImport)),
        control_plane_pending_requests_(
            stats_.gauge("control_plane.pending_requests", Stats::Gauge::ImportMode::NeverImport)) {
    // Once "envoy.restart_features.xds_failover_support" is deprecated, the
    // test should no longer be parameterized.
    scoped_runtime_.mergeValues(
        {{"envoy.restart_features.xds_failover_support", GetParam() ? "true" : "false"}});
  }

  void setup() { setup(rate_limit_settings_); }

  void setup(const RateLimitSettings& custom_rate_limit_settings) {
    GrpcMuxContext grpc_mux_context{
        /*async_client_=*/std::unique_ptr<Grpc::MockAsyncClient>(async_client_),
        /*failover_async_client_=*/nullptr,
        /*dispatcher_=*/dispatcher_,
        /*service_method_=*/
        *Protobuf::DescriptorPool::generated_pool()->FindMethodByName(
            "envoy.service.discovery.v3.AggregatedDiscoveryService.StreamAggregatedResources"),
        /*local_info_=*/local_info_,
        /*rate_limit_settings_=*/custom_rate_limit_settings,
        /*scope_=*/*stats_.rootScope(),
        /*config_validators_=*/std::move(config_validators_),
        /*xds_resources_delegate_=*/
        use_resources_delegate_ ? makeOptRefFromPtr<XdsResourcesDelegate>(&resources_delegate_)
                                : XdsResourcesDelegateOptRef(),
        /*xds_config_tracker_=*/
        use_config_tracker_ ? makeOptRefFromPtr<XdsConfigTracker>(&config_tracker_)
                            : XdsConfigTrackerOptRef(),
        /*backoff_strategy_=*/
        std::make_unique<JitteredExponentialBackOffStrategy>(
            SubscriptionFactory::RetryInitialDelayMs, SubscriptionFactory::RetryMaxDelayMs,
            random_),
        /*target_xds_authority_=*/"",
        /*eds_resources_cache_=*/std::unique_ptr<MockEdsResourcesCache>(eds_resources_cache_),
        /*skip_subsequent_node_=*/true,
        /*load_stats_reporter_factory_=*/nullptr,
        /*reuse_unchanged_resources_=*/reuse_unchanged_resources_};
    grpc_mux_ = std::make_unique<GrpcMuxImpl>(grpc_mux_context);
  }

  void expectSendMessage(const std::string& type_url,
                         const std::vector<std::string>& resource_names, const std::string& version,
                         bool first = false, const std::string& nonce = "",
                         const Protobuf::int32 error_code = Grpc::Status::WellKnownGrpcStatus::Ok,
                         const std::string& error_message = "",
                         Grpc::MockAsyncStream* async_stream = nullptr) {
    envoy::service::discovery::v3::DiscoveryRequest expected_request;
    if (first) {
      expected_request.mutable_node()->CopyFrom(local_info_.node());
    }
    for (const auto& resource : resource_names) {
      expected_request.add_resource_names(resource);
    }
    if (!version.empty()) {
      expected_request.set_version_info(version);
    }
    expected_request.set_response_nonce(nonce);
    expected_request.set_type_url(type_url);
    if (error_code != Grpc::Status::WellKnownGrpcStatus::Ok) {
      ::google::rpc::Status* error_detail = expected_request.mutable_error_detail();
      error_detail->set_code(error_code);
      error_detail->set_message(error_message);
    }
    EXPECT_CALL(async_stream ? *async_stream : async_stream_,
                sendMessageRaw_(Grpc::ProtoBufferEq(expected_request), false));
  }

  TestScopedRuntime scoped_runtime_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  NiceMock<Random::MockRandomGenerator> random_;
  NiceMock<LocalInfo::MockLocalInfo> local_info_;
  Grpc::MockAsyncClient* async_client_;
  Grpc::MockAsyncStream async_stream_;
  // Used for tests invoking updateMuxSource().
  Grpc::MockAsyncClient* replaced_async_client_;
  Grpc::MockAsyncStream replaced_async_stream_;
  CustomConfigValidatorsPtr config_validators_;
  GrpcMuxImplPtr grpc_mux_;
  NiceMock<MockSubscriptionCallbacks> callbacks_;
  OpaqueResourceDecoderSharedPtr resource_decoder_;
  Stats::TestUtil::TestStore stats_;
  Envoy::Config::RateLimitSettings rate_limit_settings_;
  Stats::Gauge& control_plane_connected_state_;
  Stats::Gauge& control_plane_pending_requests_;
  MockEdsResourcesCache* eds_resources_cache_{nullptr};
  NiceMock<MockXdsConfigTracker> config_tracker_;
  NiceMock<MockXdsResourcesDelegate> resources_delegate_;
  bool use_config_tracker_{false};
  bool use_resources_delegate_{false};
  bool reuse_unchanged_resources_{false};
};

class GrpcMuxImplTest : public GrpcMuxImplTestBase {
public:
  Event::SimulatedTimeSystem time_system_;
};

INSTANTIATE_TEST_SUITE_P(GrpcMuxImpl, GrpcMuxImplTest, ::testing::Bool());

// Validate behavior when multiple type URL watches are maintained, watches are created/destroyed
// (via RAII).
TEST_P(GrpcMuxImplTest, MultipleTypeUrlStreams) {
  setup();
  InSequence s;
  auto foo_sub = grpc_mux_->addWatch("foo", {"x", "y"}, callbacks_, resource_decoder_, {});
  auto bar_sub = grpc_mux_->addWatch("bar", {}, callbacks_, resource_decoder_, {});
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage("foo", {"x", "y"}, "", true);
  expectSendMessage("bar", {}, "");
  grpc_mux_->start();
  EXPECT_EQ(1, control_plane_connected_state_.value());
  expectSendMessage("bar", {"z"}, "");
  auto bar_z_sub = grpc_mux_->addWatch("bar", {"z"}, callbacks_, resource_decoder_, {});
  expectSendMessage("bar", {"zz", "z"}, "");
  auto bar_zz_sub = grpc_mux_->addWatch("bar", {"zz"}, callbacks_, resource_decoder_, {});
  expectSendMessage("bar", {"z"}, "");
  expectSendMessage("bar", {}, "");
  expectSendMessage("foo", {}, "");
}

// Validate behavior when dynamic context parameters are updated.
TEST_P(GrpcMuxImplTest, DynamicContextParameters) {
  setup();
  InSequence s;
  auto foo_sub = grpc_mux_->addWatch("foo", {"x", "y"}, callbacks_, resource_decoder_, {});
  auto bar_sub = grpc_mux_->addWatch("bar", {}, callbacks_, resource_decoder_, {});
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage("foo", {"x", "y"}, "", true);
  expectSendMessage("bar", {}, "");
  grpc_mux_->start();
  // Unknown type, shouldn't do anything.
  EXPECT_OK(local_info_.context_provider_.update_cb_handler_.runCallbacks("baz"));
  // Update to foo type should resend Node.
  expectSendMessage("foo", {"x", "y"}, "", true);
  EXPECT_OK(local_info_.context_provider_.update_cb_handler_.runCallbacks("foo"));
  // Update to bar type should resend Node.
  expectSendMessage("bar", {}, "", true);
  EXPECT_OK(local_info_.context_provider_.update_cb_handler_.runCallbacks("bar"));
  // Adding a new foo resource to the watch shouldn't send Node.
  expectSendMessage("foo", {"z", "x", "y"}, "");
  auto foo_z_sub = grpc_mux_->addWatch("foo", {"z"}, callbacks_, resource_decoder_, {});
  expectSendMessage("foo", {"x", "y"}, "");
  expectSendMessage("foo", {}, "");
}

// Validate behavior when xdstp naming is used.
TEST_P(GrpcMuxImplTest, Xdstp) {
  setup();
  InSequence s;

  const std::string cluster_type_url = "envoy.config.cluster.v3.Cluster";
  const std::string cluster_1 = "xdstp://test/" + cluster_type_url + "/x";
  const std::string cluster_2 = "xdstp://test/" + cluster_type_url + "/y";
  const std::string listener_type_url = "envoy.config.listener.v3.Listener";
  const std::string listener_wildcard = "xdstp://test/" + listener_type_url + "/*";
  SubscriptionOptions subscription_options;
  auto cluster_sub = grpc_mux_->addWatch(cluster_type_url, {cluster_1, cluster_2}, callbacks_,
                                         resource_decoder_, subscription_options);
  auto listener_sub = grpc_mux_->addWatch(listener_type_url, {listener_wildcard}, callbacks_,
                                          resource_decoder_, subscription_options);

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage(cluster_type_url, {cluster_1, cluster_2}, /*version=*/"", /*first=*/true);
  expectSendMessage(listener_type_url, {listener_wildcard}, /*version=*/"");
  grpc_mux_->start();
  expectSendMessage(listener_type_url, {}, /*version=*/"");
  expectSendMessage(cluster_type_url, {}, /*version=*/"");
}

// Validate behavior when xdstp naming is used with context parameters in the URI.
TEST_P(GrpcMuxImplTest, XdstpWithContextParams) {
  setup();
  InSequence s;

  xds::core::v3::ContextParams context_params;
  (*context_params.mutable_params())["xds.node.id"] = "node_name";
  EXPECT_CALL(local_info_.context_provider_, nodeContext())
      .WillRepeatedly(ReturnRef(context_params));

  const std::string cluster_type_url = "envoy.config.cluster.v3.Cluster";
  const std::string cluster_1 = "xdstp://test/" + cluster_type_url + "/x?xds.node.id=node_name";
  const std::string cluster_2 = "xdstp://test/" + cluster_type_url + "/y?xds.node.id=node_name";
  const std::string listener_type_url = "envoy.config.listener.v3.Listener";
  const std::string listener_wildcard =
      "xdstp://test/" + listener_type_url + "/*?xds.node.id=node_name";
  SubscriptionOptions subscription_options;
  subscription_options.add_xdstp_node_context_params_ = true;
  auto cluster_sub = grpc_mux_->addWatch(cluster_type_url, {cluster_1, cluster_2}, callbacks_,
                                         resource_decoder_, subscription_options);
  auto listener_sub = grpc_mux_->addWatch(listener_type_url, {listener_wildcard}, callbacks_,
                                          resource_decoder_, subscription_options);

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage(cluster_type_url, {cluster_1, cluster_2}, /*version=*/"", /*first=*/true);
  expectSendMessage(listener_type_url, {listener_wildcard}, /*version=*/"");
  grpc_mux_->start();
  expectSendMessage(listener_type_url, {}, /*version=*/"");
  expectSendMessage(cluster_type_url, {}, /*version=*/"");
}

// Validate behavior when multiple type URL watches are maintained and the stream is reset.
TEST_P(GrpcMuxImplTest, ResetStream) {
  InSequence s;

  auto* timer = new Event::MockTimer(&dispatcher_);
  // TTL timers.
  new Event::MockTimer(&dispatcher_);
  new Event::MockTimer(&dispatcher_);
  new Event::MockTimer(&dispatcher_);

  setup();
  auto foo_sub = grpc_mux_->addWatch("foo", {"x", "y"}, callbacks_, resource_decoder_, {});
  auto bar_sub = grpc_mux_->addWatch("bar", {}, callbacks_, resource_decoder_, {});
  auto baz_sub = grpc_mux_->addWatch("baz", {"z"}, callbacks_, resource_decoder_, {});
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage("foo", {"x", "y"}, "", true);
  expectSendMessage("bar", {}, "");
  expectSendMessage("baz", {"z"}, "");
  grpc_mux_->start();

  // Send another message for foo so that the node is cleared in the cached request.
  // This is to test that the node is set again in the first message below.
  expectSendMessage("foo", {"z", "x", "y"}, "");
  auto foo_z_sub = grpc_mux_->addWatch("foo", {"z"}, callbacks_, resource_decoder_, {});

  EXPECT_CALL(callbacks_,
              onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason::ConnectionFailure, _))
      .Times(4);
  EXPECT_CALL(random_, random());
  EXPECT_CALL(*timer, enableTimer(_, _));
  grpc_mux_->grpcStreamForTest().onRemoteClose(Grpc::Status::WellKnownGrpcStatus::Canceled, "");
  EXPECT_EQ(0, control_plane_connected_state_.value());
  EXPECT_EQ(0, control_plane_pending_requests_.value());
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage("foo", {"z", "x", "y"}, "", true);
  expectSendMessage("bar", {}, "");
  expectSendMessage("baz", {"z"}, "");
  expectSendMessage("foo", {"x", "y"}, "");
  timer->invokeCallback();

  expectSendMessage("baz", {}, "");
  expectSendMessage("foo", {}, "");
}

// Validate cached nonces are cleared on reconnection.
TEST_P(GrpcMuxImplTest, ReconnectionResetsNonceAndAcks) {
  OpaqueResourceDecoderSharedPtr resource_decoder(
      std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
          envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name"));
  // Create the retry timer that will invoke the callback that will trigger
  // reconnection when the gRPC connection is closed.
  Event::MockTimer* grpc_stream_retry_timer{new Event::MockTimer()};
  Event::MockTimer* ttl_mgr_timer{new NiceMock<Event::MockTimer>()};
  Event::TimerCb grpc_stream_retry_timer_cb;
  EXPECT_CALL(dispatcher_, createTimer_(_))
      .WillOnce(
          testing::DoAll(SaveArg<0>(&grpc_stream_retry_timer_cb), Return(grpc_stream_retry_timer)))
      // Happens when adding a type url watch.
      .WillRepeatedly(Return(ttl_mgr_timer));
  setup();
  InSequence s;
  const std::string& type_url = Config::TestTypeUrl::get().ClusterLoadAssignment;
  auto foo_sub = grpc_mux_->addWatch(type_url, {"x", "y"}, callbacks_, resource_decoder, {});
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  // Send on connection.
  expectSendMessage(type_url, {"x", "y"}, {}, true);
  grpc_mux_->start();

  // Create a reply with some nonce.
  auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
  response->set_type_url(type_url);
  response->set_version_info("3000");
  response->set_nonce("111");
  auto add_response_resource = [](const std::string& name,
                                  envoy::service::discovery::v3::DiscoveryResponse& response) {
    envoy::config::endpoint::v3::ClusterLoadAssignment cla;
    cla.set_cluster_name(name);
    auto res = response.add_resources();
    std::ignore = res->PackFrom(cla);
  };
  add_response_resource("x", *response);
  add_response_resource("y", *response);
  {
    // Pause EDS to allow the ACK to be cached.
    auto resume_eds = grpc_mux_->pause(type_url);
    // Send the reply.
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
    // Now disconnect, gRPC stream retry timer will kick in and reconnection will happen.
    EXPECT_CALL(*grpc_stream_retry_timer, enableTimer(_, _)).WillOnce(grpc_stream_retry_timer_cb);
    EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
    grpc_mux_->grpcStreamForTest().onRemoteClose(Grpc::Status::WellKnownGrpcStatus::Canceled, "");

    // Unpausing will initiate a new request, with the same resources, version,
    // but empty nonce.
    expectSendMessage(type_url, {"x", "y"}, "3000", true, "");
  }
  expectSendMessage(type_url, {}, "3000", false);
}

// Validate pause-resume behavior.
TEST_P(GrpcMuxImplTest, PauseResume) {
  setup();
  InSequence s;
  GrpcMuxWatchPtr foo_sub;
  GrpcMuxWatchPtr foo_z_sub;
  GrpcMuxWatchPtr foo_zz_sub;
  foo_sub = grpc_mux_->addWatch("foo", {"x", "y"}, callbacks_, resource_decoder_, {});
  {
    ScopedResume a = grpc_mux_->pause("foo");
    EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
    grpc_mux_->start();
    expectSendMessage("foo", {"x", "y"}, "", true);
  }
  {
    ScopedResume a = grpc_mux_->pause("bar");
    expectSendMessage("foo", {"z", "x", "y"}, "");
    foo_z_sub = grpc_mux_->addWatch("foo", {"z"}, callbacks_, resource_decoder_, {});
  }
  {
    ScopedResume a = grpc_mux_->pause("foo");
    foo_zz_sub = grpc_mux_->addWatch("foo", {"zz"}, callbacks_, resource_decoder_, {});
    expectSendMessage("foo", {"zz", "z", "x", "y"}, "");
  }
  // When nesting, we only have a single resumption.
  {
    ScopedResume a = grpc_mux_->pause("foo");
    ScopedResume b = grpc_mux_->pause("foo");
    foo_zz_sub = grpc_mux_->addWatch("foo", {"zz"}, callbacks_, resource_decoder_, {});
    expectSendMessage("foo", {"zz", "z", "x", "y"}, "");
  }
  grpc_mux_->pause("foo")->cancel();
}

// Validate behavior when type URL mismatches occur.
TEST_P(GrpcMuxImplTest, TypeUrlMismatch) {
  setup();

  auto invalid_response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
  InSequence s;
  auto foo_sub = grpc_mux_->addWatch("foo", {"x", "y"}, callbacks_, resource_decoder_, {});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage("foo", {"x", "y"}, "", true);
  grpc_mux_->start();

  {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url("bar");
    response->set_version_info("bar-version");
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
  }

  {
    invalid_response->set_type_url("foo");
    invalid_response->set_version_info("foo-version");
    invalid_response->mutable_resources()->Add()->set_type_url("bar");
    EXPECT_CALL(callbacks_, onConfigUpdateFailed(_, _))
        .WillOnce([](Envoy::Config::ConfigUpdateFailureReason, const EnvoyException* e) {
          EXPECT_TRUE(IsSubstring(
              "", "", "bar does not match the message-wide type URL foo in DiscoveryResponse",
              e->what()));
        });

    expectSendMessage(
        "foo", {"x", "y"}, "", false, "", Grpc::Status::WellKnownGrpcStatus::Internal,
        fmt::format("bar does not match the message-wide type URL foo in DiscoveryResponse {}",
                    invalid_response->DebugString()));
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(invalid_response));
  }
  expectSendMessage("foo", {}, "");
}

// Sends ClusterLoadAssignments named `names` (plus an Any of another type when `bad_resource` is
// set, which rejects the response) to the legacy mux.
void sendLoadAssignments(GrpcMuxImpl& mux, const std::vector<std::string>& names,
                         const std::string& version, bool bad_resource = false) {
  auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
  response->set_type_url(Config::TestTypeUrl::get().ClusterLoadAssignment);
  response->set_version_info(version);
  for (const auto& name : names) {
    envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
    load_assignment.set_cluster_name(name);
    std::ignore = response->add_resources()->PackFrom(load_assignment);
  }
  if (bad_resource) {
    response->add_resources()->set_type_url("bar");
  }
  mux.grpcStreamForTest().onReceiveMessage(std::move(response));
}

class GrpcMuxImplReuseTest : public GrpcMuxImplTest {
public:
  void startWithReuse() {
    reuse_unchanged_resources_ = true;
    setup();
    EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
    EXPECT_CALL(async_stream_, sendMessageRaw_(_, false)).Times(testing::AnyNumber());
  }
  uint64_t hits() { return stats_.counter("control_plane.resource_reuse_hit").value(); }
  uint64_t misses() { return stats_.counter("control_plane.resource_reuse_miss").value(); }

  OpaqueResourceDecoderSharedPtr load_assignment_decoder_{
      std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
          envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name")};
};

INSTANTIATE_TEST_SUITE_P(GrpcMuxImpl, GrpcMuxImplReuseTest, ::testing::Bool());

// A resend of unchanged bytes reuses the previous decode; changed bytes are decoded again.
TEST_P(GrpcMuxImplReuseTest, ResendOfUnchangedResourcesIsNotDecodedAgain) {
  startWithReuse();
  auto sub = grpc_mux_->addWatch(Config::TestTypeUrl::get().ClusterLoadAssignment, {}, callbacks_,
                                 load_assignment_decoder_, {});
  grpc_mux_->start();

  sendLoadAssignments(*grpc_mux_, {"x", "y"}, "1");
  EXPECT_EQ(0, hits());
  EXPECT_EQ(2, misses());
  sendLoadAssignments(*grpc_mux_, {"x", "y"}, "2");
  EXPECT_EQ(2, hits());
  EXPECT_EQ(2, misses());
  sendLoadAssignments(*grpc_mux_, {"x", "z"}, "3");
  EXPECT_EQ(3, hits());
  EXPECT_EQ(3, misses());
}

// A rejected response, whether it fails to decode or its watch rejects it, does not become the
// reference, so a resource first seen in it is decoded again.
TEST_P(GrpcMuxImplReuseTest, RejectedResponseKeepsThePreviousReference) {
  startWithReuse();
  auto sub = grpc_mux_->addWatch(Config::TestTypeUrl::get().ClusterLoadAssignment, {}, callbacks_,
                                 load_assignment_decoder_, {});
  grpc_mux_->start();

  sendLoadAssignments(*grpc_mux_, {"x"}, "1");
  EXPECT_CALL(callbacks_, onConfigUpdateFailed(_, _)).Times(2);
  // "y" decodes before the bad resource rejects the response.
  sendLoadAssignments(*grpc_mux_, {"x", "y"}, "2", /*bad_resource=*/true);
  EXPECT_EQ(2, misses());
  // The watch rejects this one.
  EXPECT_CALL(callbacks_, onConfigUpdate(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(callbacks_, onConfigUpdate(_, "3"))
      .WillOnce(Return(absl::InvalidArgumentError("rejected")));
  sendLoadAssignments(*grpc_mux_, {"x", "y"}, "3");
  EXPECT_EQ(3, misses());

  // Only "x" from the accepted response is reused.
  sendLoadAssignments(*grpc_mux_, {"x", "y"}, "4");
  EXPECT_EQ(3, hits());
  EXPECT_EQ(4, misses());
}

// A type that loses its last watch keeps no decodes.
TEST_P(GrpcMuxImplReuseTest, LastWatchRemovalForgetsDecodes) {
  startWithReuse();
  auto sub = grpc_mux_->addWatch(Config::TestTypeUrl::get().ClusterLoadAssignment, {}, callbacks_,
                                 load_assignment_decoder_, {});
  grpc_mux_->start();
  sendLoadAssignments(*grpc_mux_, {"x"}, "1");
  sub.reset();

  sub = grpc_mux_->addWatch(Config::TestTypeUrl::get().ClusterLoadAssignment, {}, callbacks_,
                            load_assignment_decoder_, {});
  sendLoadAssignments(*grpc_mux_, {"x"}, "2");
  EXPECT_EQ(0, hits());
  EXPECT_EQ(2, misses());
}

// A decode by another decoder is not reused, since decoders may validate differently.
TEST_P(GrpcMuxImplReuseTest, AnotherDecoderDecodesAgain) {
  startWithReuse();
  auto sub = grpc_mux_->addWatch(Config::TestTypeUrl::get().ClusterLoadAssignment, {}, callbacks_,
                                 load_assignment_decoder_, {});
  grpc_mux_->start();
  sendLoadAssignments(*grpc_mux_, {"x"}, "1");

  // The new front watch decodes with its own decoder.
  OpaqueResourceDecoderSharedPtr other_decoder =
      std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
          envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name");
  NiceMock<MockSubscriptionCallbacks> other_callbacks;
  auto other_sub = grpc_mux_->addWatch(Config::TestTypeUrl::get().ClusterLoadAssignment, {},
                                       other_callbacks, other_decoder, {});
  sub.reset();
  sendLoadAssignments(*grpc_mux_, {"x"}, "2");
  EXPECT_EQ(0, hits());
  EXPECT_EQ(2, misses());
}

TEST_P(GrpcMuxImplTest, RpcErrorMessageTruncated) {
  setup();
  auto invalid_response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
  InSequence s;
  auto foo_sub = grpc_mux_->addWatch("foo", {"x", "y"}, callbacks_, resource_decoder_, {});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage("foo", {"x", "y"}, "", true);
  grpc_mux_->start();

  { // Large error message sent back to management server is truncated.
    const std::string very_large_type_url(1 << 20, 'A');
    invalid_response->set_type_url("foo");
    invalid_response->set_version_info("invalid");
    invalid_response->mutable_resources()->Add()->set_type_url(very_large_type_url);
    EXPECT_CALL(callbacks_, onConfigUpdateFailed(_, _))
        .WillOnce([&very_large_type_url](Envoy::Config::ConfigUpdateFailureReason,
                                         const EnvoyException* e) {
          EXPECT_TRUE(IsSubstring(
              "", "",
              fmt::format("{} does not match the message-wide type URL foo in DiscoveryResponse",
                          very_large_type_url), // Local error message is not truncated.
              e->what()));
        });
    expectSendMessage("foo", {"x", "y"}, "", false, "", Grpc::Status::WellKnownGrpcStatus::Internal,
                      fmt::format("{}...(truncated)", std::string(4096, 'A')));
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(invalid_response));
  }
  expectSendMessage("foo", {}, "");
}

envoy::service::discovery::v3::Resource heartbeatResource(std::chrono::milliseconds ttl,
                                                          const std::string& name) {
  envoy::service::discovery::v3::Resource resource;

  resource.mutable_ttl()->CopyFrom(Protobuf::util::TimeUtil::MillisecondsToDuration(ttl.count()));
  resource.set_name(name);

  return resource;
}

envoy::service::discovery::v3::Resource
resourceWithTtl(std::chrono::milliseconds ttl,
                envoy::config::endpoint::v3::ClusterLoadAssignment& cla) {
  envoy::service::discovery::v3::Resource resource;
  std::ignore = resource.mutable_resource()->PackFrom(cla);
  resource.mutable_ttl()->CopyFrom(Protobuf::util::TimeUtil::MillisecondsToDuration(ttl.count()));

  resource.set_name(cla.cluster_name());

  return resource;
}
// Validates the behavior when the TTL timer expires.
TEST_P(GrpcMuxImplTest, ResourceTTL) {
  setup();

  time_system_.setSystemTime(std::chrono::seconds(0));

  OpaqueResourceDecoderSharedPtr resource_decoder(
      std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
          envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name"));
  const std::string& type_url = Config::TestTypeUrl::get().ClusterLoadAssignment;
  InSequence s;
  auto* ttl_timer = new Event::MockTimer(&dispatcher_);
  auto eds_sub = grpc_mux_->addWatch(type_url, {"x"}, callbacks_, resource_decoder, {});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage(type_url, {"x"}, "", true);
  grpc_mux_->start();

  {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(type_url);
    response->set_version_info("1");
    envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
    load_assignment.set_cluster_name("x");

    auto wrapped_resource = resourceWithTtl(std::chrono::milliseconds(1000), load_assignment);
    std::ignore = response->add_resources()->PackFrom(wrapped_resource);

    EXPECT_CALL(callbacks_, onConfigUpdate(_, "1"))
        .WillOnce([](const std::vector<DecodedResourceRef>& resources, const std::string&) {
          EXPECT_EQ(1, resources.size());
          return absl::OkStatus();
        });
    EXPECT_CALL(*ttl_timer, enabled());
    EXPECT_CALL(*ttl_timer, enableTimer(std::chrono::milliseconds(1000), _));
    expectSendMessage(type_url, {"x"}, "1");
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
  }

  // Increase the TTL.
  {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(type_url);
    response->set_version_info("1");
    envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
    load_assignment.set_cluster_name("x");
    auto wrapped_resource = resourceWithTtl(std::chrono::milliseconds(10000), load_assignment);
    std::ignore = response->add_resources()->PackFrom(wrapped_resource);

    EXPECT_CALL(callbacks_, onConfigUpdate(_, "1"))
        .WillOnce([](const std::vector<DecodedResourceRef>& resources, const std::string&) {
          EXPECT_EQ(1, resources.size());
          return absl::OkStatus();
        });
    EXPECT_CALL(*ttl_timer, enabled());
    EXPECT_CALL(*ttl_timer, enableTimer(std::chrono::milliseconds(10000), _));
    // No update, just a change in TTL.
    expectSendMessage(type_url, {"x"}, "1");
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
  }

  // Refresh the TTL with a heartbeat response.
  {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(type_url);
    response->set_version_info("1");
    auto wrapped_resource = heartbeatResource(std::chrono::milliseconds(10000), "x");
    std::ignore = response->add_resources()->PackFrom(wrapped_resource);

    EXPECT_CALL(*ttl_timer, enabled());

    // No update, just a change in TTL.
    expectSendMessage(type_url, {"x"}, "1");
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
  }

  // Remove the TTL.
  {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(type_url);
    response->set_version_info("1");
    envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
    load_assignment.set_cluster_name("x");
    std::ignore = response->add_resources()->PackFrom(load_assignment);

    EXPECT_CALL(callbacks_, onConfigUpdate(_, "1"))
        .WillOnce([](const std::vector<DecodedResourceRef>& resources, const std::string&) {
          EXPECT_EQ(1, resources.size());
          return absl::OkStatus();
        });
    EXPECT_CALL(*ttl_timer, disableTimer());
    expectSendMessage(type_url, {"x"}, "1");
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
  }

  // Put the TTL back.
  {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(type_url);
    response->set_version_info("1");
    envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
    load_assignment.set_cluster_name("x");
    auto wrapped_resource = resourceWithTtl(std::chrono::milliseconds(10000), load_assignment);
    std::ignore = response->add_resources()->PackFrom(wrapped_resource);

    EXPECT_CALL(callbacks_, onConfigUpdate(_, "1"))
        .WillOnce([](const std::vector<DecodedResourceRef>& resources, const std::string&) {
          EXPECT_EQ(1, resources.size());
          return absl::OkStatus();
        });
    EXPECT_CALL(*ttl_timer, enabled());
    EXPECT_CALL(*ttl_timer, enableTimer(std::chrono::milliseconds(10000), _));
    // No update, just a change in TTL.
    expectSendMessage(type_url, {"x"}, "1");
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
  }

  time_system_.setSystemTime(std::chrono::seconds(11));
  EXPECT_CALL(callbacks_, onConfigUpdate(_, _, "")).WillOnce([](auto, const auto& removed, auto) {
    EXPECT_EQ(1, removed.size());
    EXPECT_EQ("x", removed.Get(0));
    return absl::OkStatus();
  });
  // Fire the TTL timer.
  EXPECT_CALL(*ttl_timer, disableTimer());
  ttl_timer->invokeCallback();

  expectSendMessage(type_url, {}, "1");
}

// Checks that the control plane identifier is logged
TEST_P(GrpcMuxImplTest, LogsControlPlaneIndentifier) {
  setup();
  std::string type_url = "foo";
  auto foo_sub = grpc_mux_->addWatch(type_url, {}, callbacks_, resource_decoder_, {});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage(type_url, {}, "", true);
  grpc_mux_->start();

  {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(type_url);
    response->set_version_info("1");
    response->mutable_control_plane()->set_identifier("control_plane_ID");

    EXPECT_CALL(callbacks_, onConfigUpdate(_, _));
    expectSendMessage(type_url, {}, "1");
    EXPECT_LOG_CONTAINS("debug", "for foo from control_plane_ID",
                        grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response)));
  }
  {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(type_url);
    response->set_version_info("2");
    response->mutable_control_plane()->set_identifier("different_ID");

    EXPECT_CALL(callbacks_, onConfigUpdate(_, _));
    expectSendMessage(type_url, {}, "2");
    EXPECT_LOG_CONTAINS("debug", "for foo from different_ID",
                        grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response)));
  }
}

// Validate behavior when watches has an unknown resource name.
TEST_P(GrpcMuxImplTest, WildcardWatch) {
  setup();

  InSequence s;
  const std::string& type_url = Config::TestTypeUrl::get().ClusterLoadAssignment;
  OpaqueResourceDecoderSharedPtr resource_decoder(
      std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
          envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name"));
  auto foo_sub = grpc_mux_->addWatch(type_url, {}, callbacks_, resource_decoder, {});
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage(type_url, {}, "", true);
  grpc_mux_->start();

  {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(type_url);
    response->set_version_info("1");
    envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
    load_assignment.set_cluster_name("x");
    std::ignore = response->add_resources()->PackFrom(load_assignment);
    EXPECT_CALL(callbacks_, onConfigUpdate(_, "1"))
        .WillOnce([&load_assignment](const std::vector<DecodedResourceRef>& resources,
                                     const std::string&) {
          EXPECT_EQ(1, resources.size());
          const auto& expected_assignment = Envoy::Protobuf::DynamicCastMessage<
              envoy::config::endpoint::v3::ClusterLoadAssignment>(resources[0].get().resource());
          EXPECT_TRUE(TestUtility::protoEqual(expected_assignment, load_assignment));
          return absl::OkStatus();
        });
    expectSendMessage(type_url, {}, "1");
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
  }
}

// Validate behavior when watches specify resources (potentially overlapping).
TEST_P(GrpcMuxImplTest, WatchDemux) {
  setup();
  InSequence s;
  OpaqueResourceDecoderSharedPtr resource_decoder(
      std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
          envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name"));
  const std::string& type_url = Config::TestTypeUrl::get().ClusterLoadAssignment;
  NiceMock<MockSubscriptionCallbacks> foo_callbacks;
  auto foo_sub = grpc_mux_->addWatch(type_url, {"x", "y"}, foo_callbacks, resource_decoder, {});
  NiceMock<MockSubscriptionCallbacks> bar_callbacks;
  auto bar_sub = grpc_mux_->addWatch(type_url, {"y", "z"}, bar_callbacks, resource_decoder, {});
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  // Should dedupe the "x" resource.
  expectSendMessage(type_url, {"y", "z", "x"}, "", true);
  grpc_mux_->start();

  {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(type_url);
    response->set_version_info("1");
    envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
    load_assignment.set_cluster_name("x");
    std::ignore = response->add_resources()->PackFrom(load_assignment);
    EXPECT_CALL(bar_callbacks, onConfigUpdate(_, "1")).Times(0);
    EXPECT_CALL(foo_callbacks, onConfigUpdate(_, "1"))
        .WillOnce([&load_assignment](const std::vector<DecodedResourceRef>& resources,
                                     const std::string&) {
          EXPECT_EQ(1, resources.size());
          const auto& expected_assignment = Envoy::Protobuf::DynamicCastMessage<
              envoy::config::endpoint::v3::ClusterLoadAssignment>(resources[0].get().resource());
          EXPECT_TRUE(TestUtility::protoEqual(expected_assignment, load_assignment));
          return absl::OkStatus();
        });
    expectSendMessage(type_url, {"y", "z", "x"}, "1");
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
  }

  {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(type_url);
    response->set_version_info("2");
    envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment_x;
    load_assignment_x.set_cluster_name("x");
    std::ignore = response->add_resources()->PackFrom(load_assignment_x);
    envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment_y;
    load_assignment_y.set_cluster_name("y");
    std::ignore = response->add_resources()->PackFrom(load_assignment_y);
    envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment_z;
    load_assignment_z.set_cluster_name("z");
    std::ignore = response->add_resources()->PackFrom(load_assignment_z);
    EXPECT_CALL(bar_callbacks, onConfigUpdate(_, "2"))
        .WillOnce([&load_assignment_y, &load_assignment_z](
                      const std::vector<DecodedResourceRef>& resources, const std::string&) {
          EXPECT_EQ(2, resources.size());
          const auto& expected_assignment = Envoy::Protobuf::DynamicCastMessage<
              envoy::config::endpoint::v3::ClusterLoadAssignment>(resources[0].get().resource());
          EXPECT_TRUE(TestUtility::protoEqual(expected_assignment, load_assignment_y));
          const auto& expected_assignment_1 = Envoy::Protobuf::DynamicCastMessage<
              envoy::config::endpoint::v3::ClusterLoadAssignment>(resources[1].get().resource());
          EXPECT_TRUE(TestUtility::protoEqual(expected_assignment_1, load_assignment_z));
          return absl::OkStatus();
        });
    EXPECT_CALL(foo_callbacks, onConfigUpdate(_, "2"))
        .WillOnce([&load_assignment_x, &load_assignment_y](
                      const std::vector<DecodedResourceRef>& resources, const std::string&) {
          EXPECT_EQ(2, resources.size());
          const auto& expected_assignment = Envoy::Protobuf::DynamicCastMessage<
              envoy::config::endpoint::v3::ClusterLoadAssignment>(resources[0].get().resource());
          EXPECT_TRUE(TestUtility::protoEqual(expected_assignment, load_assignment_x));
          const auto& expected_assignment_1 = Envoy::Protobuf::DynamicCastMessage<
              envoy::config::endpoint::v3::ClusterLoadAssignment>(resources[1].get().resource());
          EXPECT_TRUE(TestUtility::protoEqual(expected_assignment_1, load_assignment_y));
          return absl::OkStatus();
        });
    expectSendMessage(type_url, {"y", "z", "x"}, "2");
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
  }

  expectSendMessage(type_url, {"x", "y"}, "2");
  expectSendMessage(type_url, {}, "2");
}

// Validate behavior when we have multiple watchers that send empty updates.
TEST_P(GrpcMuxImplTest, MultipleWatcherWithEmptyUpdates) {
  setup();
  InSequence s;
  const std::string& type_url = Config::TestTypeUrl::get().ClusterLoadAssignment;
  NiceMock<MockSubscriptionCallbacks> foo_callbacks;
  auto foo_sub = grpc_mux_->addWatch(type_url, {"x", "y"}, foo_callbacks, resource_decoder_, {});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage(type_url, {"x", "y"}, "", true);
  grpc_mux_->start();

  auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
  response->set_type_url(type_url);
  response->set_version_info("1");

  EXPECT_CALL(foo_callbacks, onConfigUpdate(_, "1")).Times(0);
  expectSendMessage(type_url, {"x", "y"}, "1");
  grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));

  expectSendMessage(type_url, {}, "1");
}

// Validate behavior when we have Single Watcher that sends Empty updates.
TEST_P(GrpcMuxImplTest, SingleWatcherWithEmptyUpdates) {
  setup();
  const std::string& type_url = Config::TestTypeUrl::get().Cluster;
  NiceMock<MockSubscriptionCallbacks> foo_callbacks;
  auto foo_sub = grpc_mux_->addWatch(type_url, {}, foo_callbacks, resource_decoder_, {});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage(type_url, {}, "", true);
  grpc_mux_->start();

  auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
  response->set_type_url(type_url);
  response->set_version_info("1");
  // Validate that onConfigUpdate is called with empty resources.
  EXPECT_CALL(foo_callbacks, onConfigUpdate(_, "1"))
      .WillOnce([](const std::vector<DecodedResourceRef>& resources, const std::string&) {
        EXPECT_TRUE(resources.empty());
        return absl::OkStatus();
      });
  expectSendMessage(type_url, {}, "1");
  grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
}

// Exactly one test requires a mock time system to provoke behavior that cannot
// easily be achieved with a SimulatedTimeSystem.
class GrpcMuxImplTestWithMockTimeSystem : public GrpcMuxImplTestBase {
public:
  Event::DelegatingTestTimeSystem<MockTimeSystem> mock_time_system_;
};

INSTANTIATE_TEST_SUITE_P(GrpcMuxImplTestWithMockTimeSystem, GrpcMuxImplTestWithMockTimeSystem,
                         ::testing::Bool());

//  Verifies that rate limiting is not enforced with defaults.
TEST_P(GrpcMuxImplTestWithMockTimeSystem, TooManyRequestsWithDefaultSettings) {

  auto ttl_timer = new Event::MockTimer(&dispatcher_);
  // Retry timer,
  new Event::MockTimer(&dispatcher_);

  // Validate that rate limiter is not created.
  EXPECT_CALL(*mock_time_system_, monotonicTime()).Times(0);

  setup();

  EXPECT_CALL(async_stream_, sendMessageRaw_(_, false)).Times(AtLeast(99));
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));

  const auto onReceiveMessage = [&](uint64_t burst) {
    for (uint64_t i = 0; i < burst; i++) {
      auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
      response->set_version_info("baz");
      response->set_nonce("bar");
      response->set_type_url("foo");
      EXPECT_CALL(*ttl_timer, disableTimer());
      grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
    }
  };

  auto foo_sub = grpc_mux_->addWatch("foo", {"x"}, callbacks_, resource_decoder_, {});
  expectSendMessage("foo", {"x"}, "", true);
  grpc_mux_->start();

  // Exhausts the limit.
  onReceiveMessage(99);

  // API calls go over the limit but we do not see the stat incremented.
  onReceiveMessage(1);
  EXPECT_EQ(0, stats_.counter("control_plane.rate_limit_enforced").value());
}

//  Verifies that default rate limiting is enforced with empty RateLimitSettings.
TEST_P(GrpcMuxImplTest, TooManyRequestsWithEmptyRateLimitSettings) {
  // Validate that request drain timer is created.

  auto ttl_timer = new Event::MockTimer(&dispatcher_);
  Event::MockTimer* drain_request_timer = new Event::MockTimer(&dispatcher_);
  Event::MockTimer* retry_timer = new Event::MockTimer(&dispatcher_);

  RateLimitSettings custom_rate_limit_settings;
  custom_rate_limit_settings.enabled_ = true;
  setup(custom_rate_limit_settings);

  // Attempt to send 99 messages. One of them is rate limited (and we never drain).
  EXPECT_CALL(async_stream_, sendMessageRaw_(_, false)).Times(99);
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));

  const auto onReceiveMessage = [&](uint64_t burst) {
    for (uint64_t i = 0; i < burst; i++) {
      auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
      response->set_version_info("baz");
      response->set_nonce("bar");
      response->set_type_url("foo");
      EXPECT_CALL(*ttl_timer, disableTimer());
      grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
    }
  };

  auto foo_sub = grpc_mux_->addWatch("foo", {"x"}, callbacks_, resource_decoder_, {});
  expectSendMessage("foo", {"x"}, "", true);
  grpc_mux_->start();

  // Validate that drain_request_timer is enabled when there are no tokens.
  EXPECT_CALL(*drain_request_timer, enableTimer(std::chrono::milliseconds(100), _));
  // The drain timer enable is checked twice, once when we limit, again when the watch is destroyed.
  EXPECT_CALL(*drain_request_timer, enabled()).Times(11);
  onReceiveMessage(110);
  EXPECT_EQ(11, stats_.counter("control_plane.rate_limit_enforced").value());
  EXPECT_EQ(11, control_plane_pending_requests_.value());

  // Validate that when we reset a stream with pending requests, it reverts back to the initial
  // query (i.e. the queue is discarded).
  EXPECT_CALL(callbacks_,
              onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason::ConnectionFailure, _));
  EXPECT_CALL(random_, random());
  EXPECT_CALL(*retry_timer, enableTimer(_, _));
  grpc_mux_->grpcStreamForTest().onRemoteClose(Grpc::Status::WellKnownGrpcStatus::Canceled, "");
  EXPECT_EQ(11, control_plane_pending_requests_.value());
  EXPECT_EQ(0, control_plane_connected_state_.value());
  EXPECT_CALL(async_stream_, sendMessageRaw_(_, false));
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  time_system_.setMonotonicTime(std::chrono::seconds(30));
  retry_timer->invokeCallback();
  EXPECT_EQ(0, control_plane_pending_requests_.value());
  // One more message on the way out when the watch is destroyed.
  EXPECT_CALL(async_stream_, sendMessageRaw_(_, false));
}

//  Verifies that rate limiting is enforced with custom RateLimitSettings.
TEST_P(GrpcMuxImplTest, TooManyRequestsWithCustomRateLimitSettings) {
  // Validate that request drain timer is created.

  // TTL timer.
  auto ttl_timer = new Event::MockTimer(&dispatcher_);
  Event::MockTimer* drain_request_timer = new Event::MockTimer(&dispatcher_);
  // Retry timer.
  new Event::MockTimer(&dispatcher_);

  RateLimitSettings custom_rate_limit_settings;
  custom_rate_limit_settings.enabled_ = true;
  custom_rate_limit_settings.max_tokens_ = 250;
  custom_rate_limit_settings.fill_rate_ = 2;
  setup(custom_rate_limit_settings);

  EXPECT_CALL(async_stream_, sendMessageRaw_(_, false)).Times(AtLeast(260));
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));

  const auto onReceiveMessage = [&](uint64_t burst) {
    for (uint64_t i = 0; i < burst; i++) {
      auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
      response->set_version_info("baz");
      response->set_nonce("bar");
      response->set_type_url("foo");
      EXPECT_CALL(*ttl_timer, disableTimer());
      grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
    }
  };

  auto foo_sub = grpc_mux_->addWatch("foo", {"x"}, callbacks_, resource_decoder_, {});
  expectSendMessage("foo", {"x"}, "", true);
  grpc_mux_->start();

  // Validate that rate limit is not enforced for 100 requests.
  onReceiveMessage(100);
  EXPECT_EQ(0, stats_.counter("control_plane.rate_limit_enforced").value());

  // Validate that drain_request_timer is enabled when there are no tokens.
  EXPECT_CALL(*drain_request_timer, enableTimer(std::chrono::milliseconds(500), _));
  EXPECT_CALL(*drain_request_timer, enabled()).Times(11);
  onReceiveMessage(160);
  EXPECT_EQ(11, stats_.counter("control_plane.rate_limit_enforced").value());
  EXPECT_EQ(11, control_plane_pending_requests_.value());

  // Validate that drain requests call when there are multiple requests in queue.
  time_system_.setMonotonicTime(std::chrono::seconds(10));
  drain_request_timer->invokeCallback();

  // Check that the pending_requests stat is updated with the queue drain.
  EXPECT_EQ(0, control_plane_pending_requests_.value());
}

//  Verifies that a message with no resources is accepted.
TEST_P(GrpcMuxImplTest, UnwatchedTypeAcceptsEmptyResources) {
  setup();

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));

  const std::string& type_url = Config::TestTypeUrl::get().ClusterLoadAssignment;

  grpc_mux_->start();
  {
    // subscribe and unsubscribe to simulate a cluster added and removed
    expectSendMessage(type_url, {"y"}, "", true);
    auto temp_sub = grpc_mux_->addWatch(type_url, {"y"}, callbacks_, resource_decoder_, {});
    expectSendMessage(type_url, {}, "");
  }

  // simulate the server sending empty CLA message to notify envoy that the CLA was removed.
  auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
  response->set_nonce("bar");
  response->set_version_info("1");
  response->set_type_url(type_url);

  // TODO(fredlas) the expectation of no discovery request here is against the xDS spec.
  // The upcoming xDS overhaul (part of/followup to PR7293) will fix this.
  //
  // This contains zero resources. No discovery request should be sent.
  grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));

  // when we add the new subscription version should be 1 and nonce should be bar
  expectSendMessage(type_url, {"x"}, "1", false, "bar");

  // simulate a new cluster x is added. add CLA subscription for it.
  auto sub = grpc_mux_->addWatch(type_url, {"x"}, callbacks_, resource_decoder_, {});
  expectSendMessage(type_url, {}, "1", false, "bar");
}

//  Verifies that a message with some resources is rejected when there are no watches.
TEST_P(GrpcMuxImplTest, UnwatchedTypeRejectsResources) {
  setup();

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));

  const std::string& type_url = Config::TestTypeUrl::get().ClusterLoadAssignment;

  grpc_mux_->start();
  // subscribe and unsubscribe (by not keeping the return watch) so that the type is known to envoy
  expectSendMessage(type_url, {"y"}, "", true);
  expectSendMessage(type_url, {}, "");
  grpc_mux_->addWatch(type_url, {"y"}, callbacks_, resource_decoder_, {});

  // simulate the server sending CLA message to notify envoy that the CLA was added,
  // even though envoy doesn't expect it. Envoy should reject this update.
  auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
  response->set_nonce("bar");
  response->set_version_info("1");
  response->set_type_url(type_url);

  envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
  load_assignment.set_cluster_name("x");
  std::ignore = response->add_resources()->PackFrom(load_assignment);

  // The message should be rejected.
  expectSendMessage(type_url, {}, "", false, "bar");
  EXPECT_LOG_CONTAINS("warning", "Ignoring unwatched type URL " + type_url,
                      grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response)));
}

TEST_P(GrpcMuxImplTest, BadLocalInfoEmptyClusterName) {
  EXPECT_CALL(local_info_, clusterName()).WillOnce(ReturnRef(EMPTY_STRING));
  GrpcMuxContext grpc_mux_context{
      /*async_client_=*/std::unique_ptr<Grpc::MockAsyncClient>(async_client_),
      /*failover_async_client_=*/nullptr,
      /*dispatcher_=*/dispatcher_,
      /*service_method_=*/
      *Protobuf::DescriptorPool::generated_pool()->FindMethodByName(
          "envoy.service.discovery.v3.AggregatedDiscoveryService.StreamAggregatedResources"),
      /*local_info_=*/local_info_,
      /*rate_limit_settings_=*/rate_limit_settings_,
      /*scope_=*/*stats_.rootScope(),
      /*config_validators_=*/std::make_unique<NiceMock<MockCustomConfigValidators>>(),
      /*xds_resources_delegate_=*/XdsResourcesDelegateOptRef(),
      /*xds_config_tracker_=*/XdsConfigTrackerOptRef(),
      /*backoff_strategy_=*/
      std::make_unique<JitteredExponentialBackOffStrategy>(
          SubscriptionFactory::RetryInitialDelayMs, SubscriptionFactory::RetryMaxDelayMs, random_),
      /*target_xds_authority_=*/"",
      /*eds_resources_cache_=*/nullptr,
      /*skip_subsequent_node_=*/true};
  EXPECT_THROW_WITH_MESSAGE(
      (GrpcMuxImpl(grpc_mux_context)), EnvoyException,
      "ads: node 'id' and 'cluster' are required. Set it either in 'node' config or via "
      "--service-node and --service-cluster options.");
}

TEST_P(GrpcMuxImplTest, BadLocalInfoEmptyNodeName) {
  EXPECT_CALL(local_info_, nodeName()).WillOnce(ReturnRef(EMPTY_STRING));
  GrpcMuxContext grpc_mux_context{
      /*async_client_=*/std::unique_ptr<Grpc::MockAsyncClient>(async_client_),
      /*failover_async_client_=*/nullptr,
      /*dispatcher_=*/dispatcher_,
      /*service_method_=*/
      *Protobuf::DescriptorPool::generated_pool()->FindMethodByName(
          "envoy.service.discovery.v3.AggregatedDiscoveryService.StreamAggregatedResources"),
      /*local_info_=*/local_info_,
      /*rate_limit_settings_=*/rate_limit_settings_,
      /*scope_=*/*stats_.rootScope(),
      /*config_validators_=*/std::make_unique<NiceMock<MockCustomConfigValidators>>(),
      /*xds_resources_delegate_=*/XdsResourcesDelegateOptRef(),
      /*xds_config_tracker_=*/XdsConfigTrackerOptRef(),
      /*backoff_strategy_=*/
      std::make_unique<JitteredExponentialBackOffStrategy>(
          SubscriptionFactory::RetryInitialDelayMs, SubscriptionFactory::RetryMaxDelayMs, random_),
      /*target_xds_authority_=*/"",
      /*eds_resources_cache_=*/nullptr,
      /*skip_subsequent_node_=*/true};
  EXPECT_THROW_WITH_MESSAGE(
      (GrpcMuxImpl(grpc_mux_context)), EnvoyException,
      "ads: node 'id' and 'cluster' are required. Set it either in 'node' config or via "
      "--service-node and --service-cluster options.");
}

// Validates that the EDS cache getter returns the cache.
TEST_P(GrpcMuxImplTest, EdsResourcesCacheForEds) {
  eds_resources_cache_ = new NiceMock<MockEdsResourcesCache>();
  setup();
  EXPECT_TRUE(grpc_mux_->edsResourcesCache().has_value());
}

// Validates that the EDS cache getter returns empty if there is no cache.
TEST_P(GrpcMuxImplTest, EdsResourcesCacheForEdsNoCache) {
  setup();
  EXPECT_FALSE(grpc_mux_->edsResourcesCache().has_value());
}

// Validate that an EDS resource is cached if there's a cache.
TEST_P(GrpcMuxImplTest, CacheEdsResource) {
  // Create the cache that will also be passed to the GrpcMux object via setup().
  eds_resources_cache_ = new NiceMock<MockEdsResourcesCache>();
  setup();

  OpaqueResourceDecoderSharedPtr resource_decoder(
      std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
          envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name"));
  const std::string& type_url = Config::TestTypeUrl::get().ClusterLoadAssignment;
  InSequence s;
  auto eds_sub = grpc_mux_->addWatch(type_url, {"x"}, callbacks_, resource_decoder, {});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage(type_url, {"x"}, "", true);
  grpc_mux_->start();

  // Reply with the resource, it will be added to the cache.
  {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(type_url);
    response->set_version_info("1");
    envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
    load_assignment.set_cluster_name("x");
    std::ignore = response->add_resources()->PackFrom(load_assignment);

    EXPECT_CALL(callbacks_, onConfigUpdate(_, "1"))
        .WillOnce([](const std::vector<DecodedResourceRef>& resources, const std::string&) {
          EXPECT_EQ(1, resources.size());
          return absl::OkStatus();
        });
    EXPECT_CALL(*eds_resources_cache_, setResource("x", ProtoEq(load_assignment)));
    expectSendMessage(type_url, {"x"}, "1");
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
  }

  // Envoy will unsubscribe from all resources.
  expectSendMessage(type_url, {}, "1");
  EXPECT_CALL(*eds_resources_cache_, removeResource("x"));
}

// Validate that an update to an EDS resource watcher is reflected in the cache,
// if there's a cache.
TEST_P(GrpcMuxImplTest, UpdateCacheEdsResource) {
  // Create the cache that will also be passed to the GrpcMux object via setup().
  eds_resources_cache_ = new NiceMock<MockEdsResourcesCache>();
  setup();

  OpaqueResourceDecoderSharedPtr resource_decoder(
      std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
          envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name"));
  const std::string& type_url = Config::TestTypeUrl::get().ClusterLoadAssignment;
  InSequence s;
  auto eds_sub = grpc_mux_->addWatch(type_url, {"x"}, callbacks_, resource_decoder, {});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage(type_url, {"x"}, "", true);
  grpc_mux_->start();

  // Reply with the resource, it will be added to the cache.
  {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(type_url);
    response->set_version_info("1");
    envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
    load_assignment.set_cluster_name("x");
    std::ignore = response->add_resources()->PackFrom(load_assignment);

    EXPECT_CALL(callbacks_, onConfigUpdate(_, "1"))
        .WillOnce([](const std::vector<DecodedResourceRef>& resources, const std::string&) {
          EXPECT_EQ(1, resources.size());
          return absl::OkStatus();
        });
    EXPECT_CALL(*eds_resources_cache_, setResource("x", ProtoEq(load_assignment)));
    expectSendMessage(type_url, {"x"}, "1");
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
  }

  // Update the cache to another resource.
  expectSendMessage(type_url, {}, "1");
  EXPECT_CALL(*eds_resources_cache_, removeResource("x"));
  expectSendMessage(type_url, {"y"}, "1");
  eds_sub->update({"y"});

  // Envoy will unsubscribe from all resources.
  expectSendMessage(type_url, {}, "1");
  EXPECT_CALL(*eds_resources_cache_, removeResource("y"));
}

// Validate that adding and removing watchers reflects on the cache changes,
// if there's a cache.
TEST_P(GrpcMuxImplTest, AddRemoveSubscriptions) {
  // Create the cache that will also be passed to the GrpcMux object via setup().
  eds_resources_cache_ = new NiceMock<MockEdsResourcesCache>();
  setup();

  OpaqueResourceDecoderSharedPtr resource_decoder(
      std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
          envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name"));
  const std::string& type_url = Config::TestTypeUrl::get().ClusterLoadAssignment;
  InSequence s;

  {
    auto eds_sub = grpc_mux_->addWatch(type_url, {"x"}, callbacks_, resource_decoder, {});

    EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
    expectSendMessage(type_url, {"x"}, "", true);
    grpc_mux_->start();

    // Reply with the resource, it will be added to the cache.
    {
      auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
      response->set_type_url(type_url);
      response->set_version_info("1");
      envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
      load_assignment.set_cluster_name("x");
      std::ignore = response->add_resources()->PackFrom(load_assignment);

      EXPECT_CALL(callbacks_, onConfigUpdate(_, "1"))
          .WillOnce([](const std::vector<DecodedResourceRef>& resources, const std::string&) {
            EXPECT_EQ(1, resources.size());
            return absl::OkStatus();
          });
      EXPECT_CALL(*eds_resources_cache_, setResource("x", ProtoEq(load_assignment)));
      expectSendMessage(type_url, {"x"}, "1"); // Ack.
      grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
    }

    // Watcher (eds_sub) going out of scope, the resource should be removed, as well as
    // the interest.
    expectSendMessage(type_url, {}, "1");
    EXPECT_CALL(*eds_resources_cache_, removeResource("x"));
  }

  // Update to a new resource interest.
  {
    expectSendMessage(type_url, {"y"}, "1");
    auto eds_sub2 = grpc_mux_->addWatch(type_url, {"y"}, callbacks_, resource_decoder, {});

    // Reply with the resource, it will be added to the cache.
    {
      auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
      response->set_type_url(type_url);
      response->set_version_info("2");
      envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
      load_assignment.set_cluster_name("y");
      std::ignore = response->add_resources()->PackFrom(load_assignment);

      EXPECT_CALL(callbacks_, onConfigUpdate(_, "2"))
          .WillOnce([](const std::vector<DecodedResourceRef>& resources, const std::string&) {
            EXPECT_EQ(1, resources.size());
            return absl::OkStatus();
          });
      EXPECT_CALL(*eds_resources_cache_, setResource("y", ProtoEq(load_assignment)));
      expectSendMessage(type_url, {"y"}, "2"); // Ack.
      grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
    }

    // Watcher (eds_sub2) going out of scope, the resource should be removed, as well as
    // the interest.
    expectSendMessage(type_url, {}, "2");
    EXPECT_CALL(*eds_resources_cache_, removeResource("y"));
  }
}

// Validate that a cached resource is removed only after the last subscription
// (watch) that needs it is removed.
TEST_P(GrpcMuxImplTest, RemoveCachedResourceOnLastSubscription) {
  // Create the cache that will also be passed to the GrpcMux object via setup().
  eds_resources_cache_ = new NiceMock<MockEdsResourcesCache>();
  setup();

  OpaqueResourceDecoderSharedPtr resource_decoder(
      std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
          envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name"));
  const std::string& type_url = Config::TestTypeUrl::get().ClusterLoadAssignment;
  InSequence s;

  NiceMock<MockSubscriptionCallbacks> eds_sub1_callbacks;
  auto eds_sub1 = grpc_mux_->addWatch(type_url, {"x"}, eds_sub1_callbacks, resource_decoder, {});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage(type_url, {"x"}, "", true);
  grpc_mux_->start();

  // Reply with the resource, it will be added to the cache.
  {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(type_url);
    response->set_version_info("1");
    envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
    load_assignment.set_cluster_name("x");
    std::ignore = response->add_resources()->PackFrom(load_assignment);

    EXPECT_CALL(eds_sub1_callbacks, onConfigUpdate(_, "1"))
        .WillOnce([](const std::vector<DecodedResourceRef>& resources, const std::string&) {
          EXPECT_EQ(1, resources.size());
          return absl::OkStatus();
        });
    EXPECT_CALL(*eds_resources_cache_, setResource("x", ProtoEq(load_assignment)));
    expectSendMessage(type_url, {"x"}, "1"); // Ack.
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
  }

  // Add another subscription to the same resource. The non-unified SotW
  // implementation will send another request for that resource.
  expectSendMessage(type_url, {"x"}, "1");
  NiceMock<MockSubscriptionCallbacks> eds_sub2_callbacks;
  auto eds_sub2 = grpc_mux_->addWatch(type_url, {"x"}, eds_sub2_callbacks, resource_decoder, {});

  // The reply with the resource will update the cached resource.
  {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(type_url);
    response->set_version_info("2");
    envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
    load_assignment.set_cluster_name("x");
    std::ignore = response->add_resources()->PackFrom(load_assignment);

    // Both subscriptions should receive the update for the resource, and each
    // will store the resource in the cache.
    EXPECT_CALL(eds_sub2_callbacks, onConfigUpdate(_, "2"))
        .WillOnce([](const std::vector<DecodedResourceRef>& resources, const std::string&) {
          EXPECT_EQ(1, resources.size());
          return absl::OkStatus();
        });
    EXPECT_CALL(*eds_resources_cache_, setResource("x", ProtoEq(load_assignment)));
    EXPECT_CALL(eds_sub1_callbacks, onConfigUpdate(_, "2"))
        .WillOnce([](const std::vector<DecodedResourceRef>& resources, const std::string&) {
          EXPECT_EQ(1, resources.size());
          return absl::OkStatus();
        });
    EXPECT_CALL(*eds_resources_cache_, setResource("x", ProtoEq(load_assignment)));
    expectSendMessage(type_url, {"x"}, "2"); // Ack.
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
  }

  // Removing the first subscription will still keep the resource in the cache.
  {
    // The non-unified SotW implementation will send another request with the
    // same resource.
    expectSendMessage(type_url, {"x"}, "2");
    EXPECT_CALL(*eds_resources_cache_, removeResource("x")).Times(0);
    eds_sub1.reset();
  }

  // Watcher (eds_sub2) going out of scope, the resource should be removed, as well as
  // the interest in the resource.
  expectSendMessage(type_url, {}, "2");
  EXPECT_CALL(*eds_resources_cache_, removeResource("x"));
}

// Updating the mux object while being connected sends the correct requests.
TEST_P(GrpcMuxImplTest, MuxDynamicReplacementWhenConnected) {
  TestScopedRuntime scoped_runtime;
  // This is needed to validate that the LRS-factory is updated.
  scoped_runtime.mergeValues({{"envoy.reloadable_features.enable_lrs_server_self_ads", "true"}});

  replaced_async_client_ = new Grpc::MockAsyncClient();
  setup();
  InSequence s;

  auto foo_sub = grpc_mux_->addWatch("type_url_foo", {"x", "y"}, callbacks_, resource_decoder_, {});
  auto bar_sub = grpc_mux_->addWatch("type_url_bar", {}, callbacks_, resource_decoder_, {});
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage("type_url_foo", {"x", "y"}, "", true);
  expectSendMessage("type_url_bar", {}, "");
  grpc_mux_->start();
  EXPECT_EQ(1, control_plane_connected_state_.value());

  // Switch the mux.
  envoy::config::core::v3::ApiConfigSource empty_ads_config;
  // Expect a disconnect from the original async_client and stream.
  EXPECT_CALL(async_stream_, resetStream());
  // Expect establishing connection to the new client and stream.
  EXPECT_CALL(*replaced_async_client_, startRaw(_, _, _, _))
      .WillOnce(Return(&replaced_async_stream_));
  // Expect the initial messages to be sent to the new stream.
  expectSendMessage("type_url_foo", {"x", "y"}, "", true, "", Grpc::Status::WellKnownGrpcStatus::Ok,
                    "", &replaced_async_stream_);
  expectSendMessage("type_url_bar", {}, "", false, "", Grpc::Status::WellKnownGrpcStatus::Ok, "",
                    &replaced_async_stream_);
  bool factory_called = false;
  auto lrs_factory = [&]() -> std::unique_ptr<Upstream::LoadStatsReporter> {
    factory_called = true;
    return std::make_unique<Upstream::MockLoadStatsReporter>();
  };

  EXPECT_OK(grpc_mux_->updateMuxSource(
      /*primary_async_client=*/std::unique_ptr<Grpc::MockAsyncClient>(replaced_async_client_),
      /*failover_async_client=*/nullptr,
      /*scope=*/*stats_.rootScope(),
      /*backoff_strategy=*/
      std::make_unique<JitteredExponentialBackOffStrategy>(
          SubscriptionFactory::RetryInitialDelayMs, SubscriptionFactory::RetryMaxDelayMs, random_),
      empty_ads_config, lrs_factory));

  // Verify that the factory is stored and used.
  EXPECT_FALSE(factory_called);
  grpc_mux_->maybeCreateLoadStatsReporter();
  EXPECT_TRUE(factory_called);
  // Ending test, removing subscriptions for type_url_foo.
  expectSendMessage("type_url_foo", {}, "", false, "", Grpc::Status::WellKnownGrpcStatus::Ok, "",
                    &replaced_async_stream_);
}

// Updating the mux object after receiving a response, sends the correct requests.
TEST_P(GrpcMuxImplTest, MuxDynamicReplacementFetchingResources) {
  replaced_async_client_ = new Grpc::MockAsyncClient();
  setup();
  InSequence s;

  const std::string& type_url = Config::TestTypeUrl::get().ClusterLoadAssignment;
  OpaqueResourceDecoderSharedPtr resource_decoder(
      std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
          envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name"));
  auto foo_sub = grpc_mux_->addWatch(type_url, {"x", "y"}, callbacks_, resource_decoder, {});
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage(type_url, {"x", "y"}, "", true);
  grpc_mux_->start();

  // Send back a response for one of the resources.
  {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(type_url);
    response->set_version_info("1");
    envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
    load_assignment.set_cluster_name("x");
    std::ignore = response->add_resources()->PackFrom(load_assignment);
    EXPECT_CALL(callbacks_, onConfigUpdate(_, "1"))
        .WillOnce([&load_assignment](const std::vector<DecodedResourceRef>& resources,
                                     const std::string&) {
          EXPECT_EQ(1, resources.size());
          const auto& expected_assignment = Envoy::Protobuf::DynamicCastMessage<
              envoy::config::endpoint::v3::ClusterLoadAssignment>(resources[0].get().resource());
          EXPECT_TRUE(TestUtility::protoEqual(expected_assignment, load_assignment));
          return absl::OkStatus();
        });
    expectSendMessage(type_url, {"x", "y"}, "1");
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
  }

  // Switch the mux.
  envoy::config::core::v3::ApiConfigSource empty_ads_config;
  // Expect a disconnect from the original async_client and stream.
  EXPECT_CALL(async_stream_, resetStream());
  // Expect establishing connection to the new client and stream.
  EXPECT_CALL(*replaced_async_client_, startRaw(_, _, _, _))
      .WillOnce(Return(&replaced_async_stream_));
  // Expect the initial message to be sent to the new stream.
  expectSendMessage(type_url, {"x", "y"}, "1", true, "", Grpc::Status::WellKnownGrpcStatus::Ok, "",
                    &replaced_async_stream_);
  EXPECT_OK(grpc_mux_->updateMuxSource(
      /*primary_async_client=*/std::unique_ptr<Grpc::MockAsyncClient>(replaced_async_client_),
      /*failover_async_client=*/nullptr,
      /*scope=*/*stats_.rootScope(),
      /*backoff_strategy=*/
      std::make_unique<JitteredExponentialBackOffStrategy>(
          SubscriptionFactory::RetryInitialDelayMs, SubscriptionFactory::RetryMaxDelayMs, random_),
      empty_ads_config));

  // Send a response to resource "y" on the replaced mux.
  {
    auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
    response->set_type_url(type_url);
    response->set_version_info("2");
    envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
    load_assignment.set_cluster_name("y");
    std::ignore = response->add_resources()->PackFrom(load_assignment);
    EXPECT_CALL(callbacks_, onConfigUpdate(_, "2"))
        .WillOnce([&load_assignment](const std::vector<DecodedResourceRef>& resources,
                                     const std::string&) {
          EXPECT_EQ(1, resources.size());
          const auto& expected_assignment = Envoy::Protobuf::DynamicCastMessage<
              envoy::config::endpoint::v3::ClusterLoadAssignment>(resources[0].get().resource());
          EXPECT_TRUE(TestUtility::protoEqual(expected_assignment, load_assignment));
          return absl::OkStatus();
        });
    expectSendMessage(type_url, {"x", "y"}, "2", false, "", Grpc::Status::WellKnownGrpcStatus::Ok,
                      "", &replaced_async_stream_);
    grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));
  }

  // Ending test, removing subscriptions for the subscription.
  expectSendMessage(type_url, {}, "2", false, "", Grpc::Status::WellKnownGrpcStatus::Ok, "",
                    &replaced_async_stream_);
}

// Updating the mux object with wrong rate limit settings is rejected.
TEST_P(GrpcMuxImplTest, RejectMuxDynamicReplacementRateLimitSettingsError) {
  replaced_async_client_ = new Grpc::MockAsyncClient();
  setup();
  InSequence s;

  auto foo_sub = grpc_mux_->addWatch("type_url_foo", {"x", "y"}, callbacks_, resource_decoder_, {});
  auto bar_sub = grpc_mux_->addWatch("type_url_bar", {}, callbacks_, resource_decoder_, {});
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage("type_url_foo", {"x", "y"}, "", true);
  expectSendMessage("type_url_bar", {}, "");
  grpc_mux_->start();
  EXPECT_EQ(1, control_plane_connected_state_.value());

  // Switch the mux.
  envoy::config::core::v3::ApiConfigSource ads_config_wrong_settings;
  envoy::config::core::v3::RateLimitSettings* rate_limits =
      ads_config_wrong_settings.mutable_rate_limit_settings();
  rate_limits->mutable_max_tokens()->set_value(500);
  rate_limits->mutable_fill_rate()->set_value(std::numeric_limits<double>::quiet_NaN());
  // No disconnect and replacement of the original async_client.
  EXPECT_CALL(async_stream_, resetStream()).Times(0);
  EXPECT_CALL(*replaced_async_client_, startRaw(_, _, _, _)).Times(0);
  EXPECT_THAT(
      grpc_mux_->updateMuxSource(
          /*primary_async_client=*/std::unique_ptr<Grpc::MockAsyncClient>(replaced_async_client_),
          /*failover_async_client=*/nullptr,
          /*scope=*/*stats_.rootScope(),
          /*backoff_strategy=*/
          std::make_unique<JitteredExponentialBackOffStrategy>(
              SubscriptionFactory::RetryInitialDelayMs, SubscriptionFactory::RetryMaxDelayMs,
              random_),
          ads_config_wrong_settings),
      Not(IsOk()));
  // Ending test, removing subscriptions for type_url_foo.
  expectSendMessage("type_url_foo", {}, "", false, "", Grpc::Status::WellKnownGrpcStatus::Ok, "",
                    &async_stream_);
}

// Ensures that the load-stats-reporter is created if enabled.
TEST_P(GrpcMuxImplTest, MaybeCreateLoadStatsReporter) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.enable_lrs_server_self_ads", "true"}});

  bool factory_called = false;
  auto lrs_factory = [&]() -> std::unique_ptr<Upstream::LoadStatsReporter> {
    factory_called = true;
    return std::make_unique<Upstream::MockLoadStatsReporter>();
  };

  // Re-setup with the factory
  GrpcMuxContext grpc_mux_context{
      /*async_client_=*/std::unique_ptr<Grpc::MockAsyncClient>(async_client_),
      /*failover_async_client_=*/nullptr,
      /*dispatcher_=*/dispatcher_,
      /*service_method_=*/
      *Protobuf::DescriptorPool::generated_pool()->FindMethodByName(
          "envoy.service.discovery.v3.AggregatedDiscoveryService.StreamAggregatedResources"),
      /*local_info_=*/local_info_,
      /*rate_limit_settings_=*/rate_limit_settings_,
      /*scope_=*/*stats_.rootScope(),
      /*config_validators_=*/std::move(config_validators_),
      /*xds_resources_delegate_=*/XdsResourcesDelegateOptRef(),
      /*xds_config_tracker_=*/XdsConfigTrackerOptRef(),
      /*backoff_strategy_=*/
      std::make_unique<JitteredExponentialBackOffStrategy>(
          SubscriptionFactory::RetryInitialDelayMs, SubscriptionFactory::RetryMaxDelayMs, random_),
      /*target_xds_authority_=*/"",
      /*eds_resources_cache_=*/std::unique_ptr<MockEdsResourcesCache>(eds_resources_cache_),
      /*skip_subsequent_node_=*/true,
      /*load_stats_reporter_factory_=*/lrs_factory};
  grpc_mux_ = std::make_unique<GrpcMuxImpl>(grpc_mux_context);

  // Initial state: not created
  EXPECT_EQ(nullptr, grpc_mux_->loadStatsReporter());
  EXPECT_FALSE(factory_called);

  // First call to maybeCreate: creates it
  Upstream::LoadStatsReporter* reporter = grpc_mux_->maybeCreateLoadStatsReporter();
  EXPECT_NE(nullptr, reporter);
  EXPECT_TRUE(factory_called);
  EXPECT_EQ(reporter, grpc_mux_->loadStatsReporter());

  // Second call: returns existing one, doesn't call factory again
  factory_called = false;
  EXPECT_EQ(reporter, grpc_mux_->maybeCreateLoadStatsReporter());
  EXPECT_FALSE(factory_called);

  // Updating the mux source when the reporter already exists recreates it using the new factory.
  replaced_async_client_ = new Grpc::MockAsyncClient();
  EXPECT_CALL(*replaced_async_client_, startRaw(_, _, _, _))
      .WillOnce(Return(&replaced_async_stream_));
  bool new_factory_called = false;
  auto new_lrs_factory = [&]() -> std::unique_ptr<Upstream::LoadStatsReporter> {
    new_factory_called = true;
    return std::make_unique<Upstream::MockLoadStatsReporter>();
  };
  envoy::config::core::v3::ApiConfigSource empty_ads_config;
  EXPECT_OK(grpc_mux_->updateMuxSource(
      /*primary_async_client=*/std::unique_ptr<Grpc::MockAsyncClient>(replaced_async_client_),
      /*failover_async_client=*/nullptr,
      /*scope=*/*stats_.rootScope(),
      /*backoff_strategy=*/
      std::make_unique<JitteredExponentialBackOffStrategy>(
          SubscriptionFactory::RetryInitialDelayMs, SubscriptionFactory::RetryMaxDelayMs, random_),
      empty_ads_config, new_lrs_factory));
  EXPECT_TRUE(new_factory_called);
  EXPECT_NE(nullptr, grpc_mux_->loadStatsReporter());
}

// Ensures that the load-stats-reporter is not created if disabled.
// One envoy.reloadable_features.enable_lrs_server_self_ads is deprecated, this test
// can be removed.
TEST_P(GrpcMuxImplTest, MaybeCreateLoadStatsReporterRuntimeDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.enable_lrs_server_self_ads", "false"}});

  auto lrs_factory = [&]() -> std::unique_ptr<Upstream::LoadStatsReporter> {
    return nullptr; // Should not be called
  };

  GrpcMuxContext grpc_mux_context{
      /*async_client_=*/std::unique_ptr<Grpc::MockAsyncClient>(async_client_),
      /*failover_async_client_=*/nullptr,
      /*dispatcher_=*/dispatcher_,
      /*service_method_=*/
      *Protobuf::DescriptorPool::generated_pool()->FindMethodByName(
          "envoy.service.discovery.v3.AggregatedDiscoveryService.StreamAggregatedResources"),
      /*local_info_=*/local_info_,
      /*rate_limit_settings_=*/rate_limit_settings_,
      /*scope_=*/*stats_.rootScope(),
      /*config_validators_=*/std::move(config_validators_),
      /*xds_resources_delegate_=*/XdsResourcesDelegateOptRef(),
      /*xds_config_tracker_=*/XdsConfigTrackerOptRef(),
      /*backoff_strategy_=*/
      std::make_unique<JitteredExponentialBackOffStrategy>(
          SubscriptionFactory::RetryInitialDelayMs, SubscriptionFactory::RetryMaxDelayMs, random_),
      /*target_xds_authority_=*/"",
      /*eds_resources_cache_=*/std::unique_ptr<MockEdsResourcesCache>(eds_resources_cache_),
      /*skip_subsequent_node_=*/true,
      /*load_stats_reporter_factory_=*/lrs_factory};
  grpc_mux_ = std::make_unique<GrpcMuxImpl>(grpc_mux_context);

  EXPECT_EQ(nullptr, grpc_mux_->maybeCreateLoadStatsReporter());
}

/**
 * Tests the NullGrpcMuxImpl object to increase code-coverage.
 */
class NullGrpcMuxImplTest : public testing::Test {
public:
  NullGrpcMuxImplTest() = default;
  NullGrpcMuxImpl null_mux_;
  NiceMock<MockSubscriptionCallbacks> callbacks_;
};

TEST_F(NullGrpcMuxImplTest, StartImplemented) { EXPECT_NO_THROW(null_mux_.start()); }

TEST_F(NullGrpcMuxImplTest, PauseImplemented) {
  ScopedResume scoped;
  EXPECT_NO_THROW(scoped = null_mux_.pause("ignored"));
}

TEST_F(NullGrpcMuxImplTest, PauseMultipleArgsImplemented) {
  ScopedResume scoped;
  const std::vector<std::string> params = {"ignored", "another_ignored"};
  EXPECT_NO_THROW(scoped = null_mux_.pause(params));
}

TEST_F(NullGrpcMuxImplTest, AddWatchRaisesException) {
  NiceMock<MockSubscriptionCallbacks> callbacks;
  OpaqueResourceDecoderSharedPtr resource_decoder(
      std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
          envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name"));

  EXPECT_THROW_WITH_REGEX(null_mux_.addWatch("type_url", {}, callbacks, resource_decoder, {}),
                          EnvoyException, "ADS must be configured to support an ADS config source");
}

TEST_F(NullGrpcMuxImplTest, NoEdsResourcesCache) { EXPECT_EQ({}, null_mux_.edsResourcesCache()); }
TEST_F(NullGrpcMuxImplTest, OnWriteableImplemented) { EXPECT_NO_THROW(null_mux_.onWriteable()); }
TEST_F(NullGrpcMuxImplTest, OnStreamEstablishedImplemented) {
  EXPECT_NO_THROW(null_mux_.onStreamEstablished());
}
TEST_F(NullGrpcMuxImplTest, OnEstablishmentFailureImplemented) {
  EXPECT_NO_THROW(null_mux_.onEstablishmentFailure(false));
}
TEST_F(NullGrpcMuxImplTest, OnDiscoveryResponseImplemented) {
  std::unique_ptr<envoy::service::discovery::v3::DiscoveryResponse> response;
  Stats::TestUtil::TestStore stats;
  ControlPlaneStats cp_stats{Utility::generateControlPlaneStats(*stats.rootScope())};
  EXPECT_NO_THROW(null_mux_.onDiscoveryResponse(std::move(response), cp_stats));
}

TEST_F(NullGrpcMuxImplTest, UpdateMuxSourceError) {
  Stats::TestUtil::TestStore stats;
  const envoy::config::core::v3::ApiConfigSource empty_config;
  const absl::Status status =
      null_mux_.updateMuxSource(nullptr, nullptr, *stats.rootScope(), nullptr, empty_config);
  EXPECT_EQ(status.code(), absl::StatusCode::kUnimplemented);
}

TEST(GrpcMuxFactoryTest, InvalidRateLimit) {
  auto* factory =
      Config::Utility::getFactoryByName<Config::MuxFactory>("envoy.config_mux.grpc_mux_factory");
  NiceMock<Event::MockDispatcher> dispatcher;
  NiceMock<Random::MockRandomGenerator> random;
  NiceMock<Stats::MockStore> store;
  Stats::MockScope& scope{store.mockScope()};
  NiceMock<LocalInfo::MockLocalInfo> local_info;
  envoy::config::core::v3::ApiConfigSource ads_config;
  ads_config.mutable_rate_limit_settings()->mutable_max_tokens()->set_value(100);
  ads_config.mutable_rate_limit_settings()->mutable_fill_rate()->set_value(
      std::numeric_limits<double>::quiet_NaN());
  EXPECT_THROW(factory->create(std::make_unique<Grpc::MockAsyncClient>(), nullptr, dispatcher,
                               random, scope, ads_config, local_info, nullptr, nullptr,
                               std::nullopt, std::nullopt, nullptr),
               EnvoyException);
}

TEST_P(GrpcMuxImplTest, XdsConfigTrackerSkipsUnsubscriptionsWhileDisabled) {
  use_config_tracker_ = true;
  config_tracker_.enabled_ = false;
  setup();

  auto watch = grpc_mux_->addWatch("type", {"x", "y", "z"}, callbacks_, resource_decoder_, {});
  EXPECT_CALL(config_tracker_, onResourceUnsubscribed(_, _)).Times(0);
  watch->update({"y", "z"});
  testing::Mock::VerifyAndClearExpectations(&config_tracker_);

  config_tracker_.enabled_ = true;
  EXPECT_CALL(config_tracker_, onResourceUnsubscribed("type", "y"));
  watch->update({"z"});
  testing::Mock::VerifyAndClearExpectations(&config_tracker_);

  config_tracker_.enabled_ = false;
  EXPECT_CALL(config_tracker_, onResourceUnsubscribed(_, _)).Times(0);
  watch.reset();
}

TEST_P(GrpcMuxImplTest, XdsConfigTrackerOnConfigAccepted) {
  use_config_tracker_ = true;
  resource_decoder_ = std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
      envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name");
  setup();

  const std::string& type_url = Config::TestTypeUrl::get().ClusterLoadAssignment;
  auto foo_sub = grpc_mux_->addWatch(type_url, {"x"}, callbacks_, resource_decoder_, {});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage(type_url, {"x"}, "", true);
  grpc_mux_->start();

  // Sets up a normal, valid response for cluster "x".
  auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
  response->set_type_url(type_url);
  response->set_version_info("1");
  envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
  load_assignment.set_cluster_name("x");
  std::ignore = response->add_resources()->PackFrom(load_assignment);

  EXPECT_CALL(callbacks_, onConfigUpdate(_, "1")).WillOnce(Return(absl::OkStatus()));
  expectSendMessage(type_url, {"x"}, "1");

  // Verify onConfigAccepted is called with correct type_url and resources.
  EXPECT_CALL(config_tracker_, onConfigAccepted(type_url, _))
      .WillOnce([](const absl::string_view, const std::vector<DecodedResourcePtr>& resources) {
        EXPECT_EQ(1, resources.size());
        EXPECT_EQ("x", resources[0]->name());
      });

  grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));

  grpc_mux_->shutdown();
}

TEST_P(GrpcMuxImplTest, XdsConfigTrackerOnConfigRejected) {
  use_config_tracker_ = true;
  resource_decoder_ = std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
      envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name");
  setup();

  const std::string& type_url = "foo";
  auto foo_sub = grpc_mux_->addWatch(type_url, {"x"}, callbacks_, resource_decoder_, {});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage(type_url, {"x"}, "", true);
  grpc_mux_->start();

  // Sets up an invalid response for cluster "x".
  auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
  response->set_type_url(type_url);
  response->set_version_info("1");
  // Invalid resource type to trigger exception in fromResource
  response->mutable_resources()->Add()->set_type_url("bar");

  std::string response_debug_string = response->DebugString();

  EXPECT_CALL(callbacks_, onConfigUpdateFailed(_, _));
  expectSendMessage(
      type_url, {"x"}, "", false, "", Grpc::Status::WellKnownGrpcStatus::Internal,
      fmt::format("bar does not match the message-wide type URL foo in DiscoveryResponse {}",
                  response_debug_string));

  // Verify onConfigRejected is called
  EXPECT_CALL(
      config_tracker_,
      onConfigRejected(testing::An<const envoy::service::discovery::v3::DiscoveryResponse&>(), _))
      .WillOnce([type_url](const envoy::service::discovery::v3::DiscoveryResponse& msg,
                           const absl::string_view error) {
        EXPECT_EQ(type_url, msg.type_url());
        EXPECT_TRUE(absl::StrContains(error, "bar does not match the message-wide type URL foo"));
      });

  grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));

  grpc_mux_->shutdown();
}

TEST_P(GrpcMuxImplTest, XdsResourcesDelegateGetResources) {
  use_resources_delegate_ = true;
  resource_decoder_ = std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
      envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name");
  setup();

  const std::string& type_url = Config::TestTypeUrl::get().ClusterLoadAssignment;
  auto foo_sub = grpc_mux_->addWatch(type_url, {"x"}, callbacks_, resource_decoder_, {});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage(type_url, {"x"}, "", true);
  grpc_mux_->start();

  // Trigger connection failure to force fallback loading
  EXPECT_CALL(callbacks_, onConfigUpdateFailed(_, _));

  // Expect delegate to be called to get resources.
  // authority is empty, so key is "+type_url"
  const std::string expected_key = "+" + type_url;
  EXPECT_CALL(resources_delegate_, getResources(_, _))
      .WillOnce([expected_key](const XdsSourceId& source_id,
                               const absl::flat_hash_set<std::string>& names) {
        EXPECT_EQ(expected_key, source_id.toKey());
        EXPECT_THAT(names, UnorderedElementsAre("x"));
        return std::vector<envoy::service::discovery::v3::Resource>{};
      });

  grpc_mux_->grpcStreamForTest().onRemoteClose(Grpc::Status::WellKnownGrpcStatus::Canceled, "");

  grpc_mux_->shutdown();
}

TEST_P(GrpcMuxImplTest, XdsResourcesDelegateOnConfigUpdated) {
  use_resources_delegate_ = true;
  resource_decoder_ = std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
      envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name");
  setup();

  const std::string& type_url = Config::TestTypeUrl::get().ClusterLoadAssignment;
  auto foo_sub = grpc_mux_->addWatch(type_url, {"x"}, callbacks_, resource_decoder_, {});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage(type_url, {"x"}, "", true);
  grpc_mux_->start();

  // Sets up a normal, valid response for cluster "x".
  auto response = std::make_unique<envoy::service::discovery::v3::DiscoveryResponse>();
  response->set_type_url(type_url);
  response->set_version_info("1");
  envoy::config::endpoint::v3::ClusterLoadAssignment load_assignment;
  load_assignment.set_cluster_name("x");
  std::ignore = response->add_resources()->PackFrom(load_assignment);

  EXPECT_CALL(callbacks_, onConfigUpdate(_, "1")).WillOnce(Return(absl::OkStatus()));
  expectSendMessage(type_url, {"x"}, "1");

  // Verify onConfigUpdated is called
  const std::string expected_key = "+" + type_url;
  EXPECT_CALL(resources_delegate_, onConfigUpdated(_, _))
      .WillOnce([expected_key](const XdsSourceId& source_id,
                               const std::vector<DecodedResourceRef>& resources) {
        EXPECT_EQ(expected_key, source_id.toKey());
        EXPECT_EQ(1, resources.size());
        EXPECT_EQ("x", resources[0].get().name());
      });

  grpc_mux_->grpcStreamForTest().onReceiveMessage(std::move(response));

  grpc_mux_->shutdown();
}

TEST_P(GrpcMuxImplTest, XdsResourcesDelegateOnResourceLoadFailed) {
  use_resources_delegate_ = true;
  resource_decoder_ = std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
      envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name");
  setup();

  const std::string& type_url = Config::TestTypeUrl::get().ClusterLoadAssignment;
  auto foo_sub = grpc_mux_->addWatch(type_url, {"x"}, callbacks_, resource_decoder_, {});

  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage(type_url, {"x"}, "", true);
  grpc_mux_->start();

  // Trigger connection failure to force fallback loading
  EXPECT_CALL(callbacks_, onConfigUpdateFailed(_, _));

  // Prepare an invalid resource to return from delegate
  envoy::service::discovery::v3::Resource invalid_resource;
  invalid_resource.set_name("x");
  invalid_resource.set_version("1");
  invalid_resource.mutable_resource()->set_type_url(type_url);
  invalid_resource.mutable_resource()->set_value("invalid_protobuf_data");

  EXPECT_CALL(resources_delegate_, getResources(_, _))
      .WillOnce(Return(std::vector<envoy::service::discovery::v3::Resource>{invalid_resource}));

  // Expect onResourceLoadFailed to be called
  const std::string expected_key = "+" + type_url;
  EXPECT_CALL(resources_delegate_, onResourceLoadFailed(_, "x", _))
      .WillOnce([expected_key](const XdsSourceId& source_id, const std::string& name,
                               const std::optional<EnvoyException>& exception) {
        EXPECT_EQ(expected_key, source_id.toKey());
        EXPECT_EQ("x", name);
        EXPECT_TRUE(exception.has_value());
        EXPECT_TRUE(absl::StrContains(exception->what(), "invalid_protobuf_data"));
      });

  grpc_mux_->grpcStreamForTest().onRemoteClose(Grpc::Status::WellKnownGrpcStatus::Canceled, "");

  grpc_mux_->shutdown();
}

TEST_P(GrpcMuxImplTest, ShutdownPreventsSending) {
  setup();
  InSequence s;
  auto foo_sub = grpc_mux_->addWatch("foo", {"x", "y"}, callbacks_, resource_decoder_, {});
  EXPECT_CALL(*async_client_, startRaw(_, _, _, _)).WillOnce(Return(&async_stream_));
  expectSendMessage("foo", {"x", "y"}, "", true);
  grpc_mux_->start();

  grpc_mux_->shutdown();

  // We do not expect any messages to be sent here as the mux has been shutdown.
  EXPECT_CALL(async_stream_, sendMessageRaw_(_, _)).Times(0);
  auto bar_sub = grpc_mux_->addWatch("bar", {"z"}, callbacks_, resource_decoder_, {});
}

TEST_P(GrpcMuxImplTest, IncrementalWatchUpdateDoesNothing) {
  setup();
  auto foo_sub = grpc_mux_->addWatch("foo", {"x"}, callbacks_, resource_decoder_, {});
  // Should not throw or crash on the legacy SOTW mux.
  foo_sub->update({"z"}, {"y"});
}

} // namespace
} // namespace Config
} // namespace Envoy
