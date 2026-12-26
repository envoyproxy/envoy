#include "envoy/config/endpoint/v3/endpoint.pb.h"
#include "envoy/config/endpoint/v3/endpoint.pb.validate.h"

#include "source/common/config/resource_name.h"
#include "source/common/config/utility.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/extensions/config_subscription/grpc/xds_mux/sotw_subscription_state.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/mocks/config/mocks.h"
#include "test/mocks/event/mocks.h"
#include "test/test_common/enum_test_utils.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/test_runtime.h"

#include "absl/container/flat_hash_set.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::AllOf;
using testing::An;
using testing::Contains;
using testing::IsSubstring;
using testing::NiceMock;
using testing::Return;
using testing::SizeIs;
using testing::Throw;
using testing::UnorderedElementsAre;

namespace Envoy {
namespace Config {
namespace {

constexpr char RESOURCE_VERSION[] = "555";
constexpr char BAD_CLA_RESOURCE_NAME[] = "bad_cla";

// A test implementation of the XdsResourcesDelegate for the purposes of this test.
class TestXdsResourcesDelegate : public XdsResourcesDelegate {
public:
  void onConfigUpdated(const XdsSourceId& /*source_id*/,
                       const std::vector<DecodedResourceRef>& /*resources*/) override {}

  void onResourceLoadFailed(const Config::XdsSourceId& /*source_id*/,
                            const std::string& resource_name,
                            const std::optional<EnvoyException>& /*exception*/) override {
    failed_resource_names_.push_back(resource_name);
  }

  std::vector<envoy::service::discovery::v3::Resource>
  getResources(const Config::XdsSourceId& /*source_id*/,
               const absl::flat_hash_set<std::string>& resource_names) const override {
    requested_names_ = resource_names;
    if (throws_ex_) {
      throw EnvoyException("intended exception thrown");
    }

    // If we get a wildcard request, generate CLA resources for the default {"name1", "name2",
    // "name3"}.
    absl::flat_hash_set<std::string> resources_to_generate{resource_names.begin(),
                                                           resource_names.end()};
    if (resources_to_generate.empty() ||
        (resources_to_generate.size() == 1 &&
         resources_to_generate.contains(Envoy::Config::Wildcard))) {
      resources_to_generate = {"name1", "name2", "name3"};
    }

    std::vector<envoy::service::discovery::v3::Resource> resources;
    resources.reserve(resource_names.size());
    for (const std::string& resource_name : resources_to_generate) {
      envoy::config::endpoint::v3::ClusterLoadAssignment cla;
      cla.set_cluster_name(resource_name);
      if (resource_name == std::string(BAD_CLA_RESOURCE_NAME)) {
        // If the bad resource is requested, set an invalid enum value (1000) for the Policy's
        // drop percentage denominator.
        cla.mutable_policy()->add_drop_overloads()->mutable_drop_percentage()->set_denominator(
            uncheckedEnumCastForTest<envoy::type::v3::FractionalPercent_DenominatorType>(1000));
      }

      envoy::service::discovery::v3::Resource resource;
      std::ignore = resource.mutable_resource()->PackFrom(cla);
      resource.set_name(cla.cluster_name());
      resource.set_version(RESOURCE_VERSION);
      resources.emplace_back(std::move(resource));
    }
    return resources;
  }

  std::vector<std::string>& failedResourceNames() { return failed_resource_names_; }

  void setThrowsException() { throws_ex_ = true; }

  const absl::flat_hash_set<std::string>& requestedNames() const { return requested_names_; }

private:
  mutable absl::flat_hash_set<std::string> requested_names_;
  std::vector<std::string> failed_resource_names_;
  bool throws_ex_{false};
};

class SotwSubscriptionStateTest : public testing::Test {
protected:
  SotwSubscriptionStateTest(bool explicit_wildcard_interest = false)
      : resource_decoder_(
            std::make_shared<TestUtility::TestOpaqueResourceDecoderImpl<
                envoy::config::endpoint::v3::ClusterLoadAssignment>>("cluster_name")) {
    xds_resources_delegate_ = std::make_unique<TestXdsResourcesDelegate>();
    explicit_wildcard_interest_ = explicit_wildcard_interest;
    makeState(/*reuse_unchanged_resources=*/false);
  }

  // Replaces state_ with one subscribed to name1..name3 that reuses unchanged decodes or not.
  void makeState(bool reuse_unchanged_resources) {
    state_.reset();
    ttl_timer_ = new Event::MockTimer(&dispatcher_);
    state_ = std::make_unique<XdsMux::SotwSubscriptionState>(
        Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>(), callbacks_,
        dispatcher_, resource_decoder_, /*xds_config_tracker=*/XdsConfigTrackerOptRef(),
        *xds_resources_delegate_, /*target_xds_authority=*/"some_random_xds_server",
        explicit_wildcard_interest_, reuse_unchanged_resources ? &cache_stats_ : nullptr);
    state_->updateSubscriptionInterest({"name1", "name2", "name3"}, {});
    auto cur_request = getNextDiscoveryRequestAckless();
    EXPECT_THAT(cur_request->resource_names(), UnorderedElementsAre("name1", "name2", "name3"));
  }

  std::unique_ptr<envoy::service::discovery::v3::DiscoveryRequest>
  getNextDiscoveryRequestAckless() {
    return state_->getNextRequestAckless();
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
                  const envoy::config::endpoint::v3::ClusterLoadAssignment& cla) {
    envoy::service::discovery::v3::Resource resource;
    std::ignore = resource.mutable_resource()->PackFrom(cla);
    resource.mutable_ttl()->CopyFrom(Protobuf::util::TimeUtil::MillisecondsToDuration(ttl.count()));
    resource.set_name(cla.cluster_name());
    return resource;
  }

  const envoy::config::endpoint::v3::ClusterLoadAssignment
  resource(const std::string& cluster_name) {
    envoy::config::endpoint::v3::ClusterLoadAssignment resource;
    resource.set_cluster_name(cluster_name);
    return resource;
  }

  UpdateAck deliverDiscoveryResponse(const std::vector<std::string>& resource_names,
                                     const std::string& version_info, const std::string& nonce) {
    envoy::service::discovery::v3::DiscoveryResponse response;
    response.set_version_info(version_info);
    response.set_nonce(nonce);
    response.set_type_url(Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>());
    for (const auto& resource_name : resource_names) {
      std::ignore = response.add_resources()->PackFrom(resource(resource_name));
    }
    EXPECT_CALL(callbacks_,
                onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), version_info))
        .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
          for (size_t i = 0; i < resources.size(); ++i) {
            EXPECT_NE(resources[i]->resource().GetArena(), nullptr);
            if (i > 0) {
              EXPECT_EQ(resources[i]->resource().GetArena(), resources[0]->resource().GetArena());
            }
          }
        });
    return state_->handleResponse(response);
  }

  UpdateAck
  deliverDiscoveryResponseWithTtlResource(const envoy::service::discovery::v3::Resource& resource,
                                          const std::string& version_info,
                                          const std::string& nonce) {
    envoy::service::discovery::v3::DiscoveryResponse response;
    response.set_version_info(version_info);
    response.set_nonce(nonce);
    response.set_type_url(Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>());
    std::ignore = response.add_resources()->PackFrom(resource);
    EXPECT_CALL(callbacks_,
                onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), version_info));
    return state_->handleResponse(response);
  }

  UpdateAck deliverBadDiscoveryResponse(const std::string& version_info, const std::string& nonce) {
    envoy::service::discovery::v3::DiscoveryResponse message;
    message.set_version_info(version_info);
    message.set_nonce(nonce);
    EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), _))
        .WillOnce(Throw(EnvoyException("oh no")));
    return state_->handleResponse(message);
  }

  void throwExceptionInDelegate() { xds_resources_delegate_->setThrowsException(); }

  uint64_t reuseHits() { return store_.counter("control_plane.resource_reuse_hit").value(); }
  uint64_t reuseMisses() { return store_.counter("control_plane.resource_reuse_miss").value(); }

  Stats::TestUtil::TestStore store_;
  const DecodedResourceCacheStats cache_stats_{
      DecodedResourceCache::generateStats(*store_.rootScope())};
  NiceMock<MockUntypedConfigUpdateCallbacks> callbacks_;
  OpaqueResourceDecoderSharedPtr resource_decoder_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  Event::MockTimer* ttl_timer_;
  std::unique_ptr<TestXdsResourcesDelegate> xds_resources_delegate_;
  bool explicit_wildcard_interest_{false};
  // We start out interested in three resources: name1, name2, and name3.
  std::unique_ptr<XdsMux::SotwSubscriptionState> state_;
};

// The owner passes a subscription to every resource as "*", as the unified mux does.
class ExplicitWildcardSotwSubscriptionStateTest : public SotwSubscriptionStateTest {
protected:
  ExplicitWildcardSotwSubscriptionStateTest()
      : SotwSubscriptionStateTest(/*explicit_wildcard_interest=*/true) {}
};

// Basic gaining/losing interest in resources should lead to changes in subscriptions.
TEST_F(SotwSubscriptionStateTest, SubscribeAndUnsubscribe) {
  {
    state_->updateSubscriptionInterest({"name4"}, {"name1"});
    auto cur_request = getNextDiscoveryRequestAckless();
    EXPECT_THAT(cur_request->resource_names(), UnorderedElementsAre("name2", "name3", "name4"));
  }
  {
    state_->updateSubscriptionInterest({"name1"}, {"name3", "name4"});
    auto cur_request = getNextDiscoveryRequestAckless();
    EXPECT_THAT(cur_request->resource_names(), UnorderedElementsAre("name1", "name2"));
  }
}

// Unlike delta, if SotW gets multiple interest updates before being able to send a request, they
// all collapse to a single update. However, even if the updates all cancel each other out, there
// still will be a request generated. All of the following tests explore different such cases.
TEST_F(SotwSubscriptionStateTest, RemoveThenAdd) {
  state_->updateSubscriptionInterest({}, {"name3"});
  state_->updateSubscriptionInterest({"name3"}, {});
  auto cur_request = getNextDiscoveryRequestAckless();
  EXPECT_THAT(cur_request->resource_names(), UnorderedElementsAre("name1", "name2", "name3"));
}

TEST_F(SotwSubscriptionStateTest, AddThenRemove) {
  state_->updateSubscriptionInterest({"name4"}, {});
  state_->updateSubscriptionInterest({}, {"name4"});
  auto cur_request = getNextDiscoveryRequestAckless();
  EXPECT_THAT(cur_request->resource_names(), UnorderedElementsAre("name1", "name2", "name3"));
}

TEST_F(SotwSubscriptionStateTest, AddRemoveAdd) {
  state_->updateSubscriptionInterest({"name4"}, {});
  state_->updateSubscriptionInterest({}, {"name4"});
  state_->updateSubscriptionInterest({"name4"}, {});
  auto cur_request = getNextDiscoveryRequestAckless();
  EXPECT_THAT(cur_request->resource_names(),
              UnorderedElementsAre("name1", "name2", "name3", "name4"));
}

TEST_F(SotwSubscriptionStateTest, RemoveAddRemove) {
  state_->updateSubscriptionInterest({}, {"name3"});
  state_->updateSubscriptionInterest({"name3"}, {});
  state_->updateSubscriptionInterest({}, {"name3"});
  auto cur_request = getNextDiscoveryRequestAckless();
  EXPECT_THAT(cur_request->resource_names(), UnorderedElementsAre("name1", "name2"));
}

TEST_F(SotwSubscriptionStateTest, BothAddAndRemove) {
  state_->updateSubscriptionInterest({"name4"}, {"name1", "name2", "name3"});
  state_->updateSubscriptionInterest({"name1", "name2", "name3"}, {"name4"});
  state_->updateSubscriptionInterest({"name4"}, {"name1", "name2", "name3"});
  auto cur_request = getNextDiscoveryRequestAckless();
  EXPECT_THAT(cur_request->resource_names(), UnorderedElementsAre("name4"));
}

TEST_F(SotwSubscriptionStateTest, CumulativeUpdates) {
  state_->updateSubscriptionInterest({"name4"}, {});
  state_->updateSubscriptionInterest({"name5"}, {});
  auto cur_request = getNextDiscoveryRequestAckless();
  EXPECT_THAT(cur_request->resource_names(),
              UnorderedElementsAre("name1", "name2", "name3", "name4", "name5"));
}

TEST_F(SotwSubscriptionStateTest, LastUpdateNonceAndVersionUsed) {
  EXPECT_CALL(*ttl_timer_, disableTimer());
  deliverDiscoveryResponse({"name1", "name2"}, "version1", "nonce1");
  state_->updateSubscriptionInterest({"name3"}, {});
  auto cur_request = getNextDiscoveryRequestAckless();
  EXPECT_EQ("nonce1", cur_request->response_nonce());
  EXPECT_EQ("version1", cur_request->version_info());
}

// Validates that the last update version info is kept, and that nonce is reset
// after reconnecting to the server.
TEST_F(SotwSubscriptionStateTest, LastUpdateNonceAndVersionAfterStreamRefresh) {
  EXPECT_CALL(*ttl_timer_, disableTimer());
  deliverDiscoveryResponse({"name1", "name2"}, "version1", "nonce1");
  state_->updateSubscriptionInterest({"name3"}, {});
  auto cur_request = getNextDiscoveryRequestAckless();
  EXPECT_EQ("nonce1", cur_request->response_nonce());
  EXPECT_EQ("version1", cur_request->version_info());
  // Reconnect the stream.
  state_->markStreamFresh(true);
  cur_request = getNextDiscoveryRequestAckless();
  EXPECT_EQ("", cur_request->response_nonce());
  EXPECT_EQ("version1", cur_request->version_info());
}

// Verifies that a sequence of good and bad responses from the server all get the appropriate
// ACKs/NACKs from Envoy.
TEST_F(SotwSubscriptionStateTest, AckGenerated) {
  // The xDS server's first response includes items for name1 and 2, but not 3.
  {
    EXPECT_CALL(*ttl_timer_, disableTimer());
    UpdateAck ack = deliverDiscoveryResponse({"name1", "name2"}, "version1", "nonce1");
    EXPECT_EQ("nonce1", ack.nonce_);
    EXPECT_EQ(Grpc::Status::WellKnownGrpcStatus::Ok, ack.error_detail_.code());
  }
  // The next response updates 1 and 2, and adds 3.
  {
    EXPECT_CALL(*ttl_timer_, disableTimer());
    UpdateAck ack = deliverDiscoveryResponse({"name1", "name2", "name3"}, "version2", "nonce2");
    EXPECT_EQ("nonce2", ack.nonce_);
    EXPECT_EQ(Grpc::Status::WellKnownGrpcStatus::Ok, ack.error_detail_.code());
  }
  // The next response tries but fails to update all 3, and so should produce a NACK.
  {
    EXPECT_CALL(*ttl_timer_, disableTimer());
    UpdateAck ack = deliverBadDiscoveryResponse("version3", "nonce3");
    EXPECT_EQ("nonce3", ack.nonce_);
    EXPECT_NE(Grpc::Status::WellKnownGrpcStatus::Ok, ack.error_detail_.code());
  }
  // The last response successfully updates all 3.
  {
    EXPECT_CALL(*ttl_timer_, disableTimer());
    UpdateAck ack = deliverDiscoveryResponse({"name1", "name2", "name3"}, "version4", "nonce4");
    EXPECT_EQ("nonce4", ack.nonce_);
    EXPECT_EQ(Grpc::Status::WellKnownGrpcStatus::Ok, ack.error_detail_.code());
  }
}

TEST_F(SotwSubscriptionStateTest, CheckUpdatePending) {
  // Note that the test fixture ctor causes the first request to be "sent", so we start in the
  // middle of a stream, with our initially interested resources having been requested already.
  EXPECT_FALSE(state_->subscriptionUpdatePending());
  state_->updateSubscriptionInterest({}, {}); // no change
  EXPECT_FALSE(state_->subscriptionUpdatePending());
  state_->markStreamFresh(true);
  EXPECT_TRUE(state_->subscriptionUpdatePending());  // no change, BUT fresh stream
  state_->updateSubscriptionInterest({}, {"name3"}); // one removed
  EXPECT_TRUE(state_->subscriptionUpdatePending());
  state_->updateSubscriptionInterest({"name3"}, {}); // one added
  EXPECT_TRUE(state_->subscriptionUpdatePending());
}

TEST_F(SotwSubscriptionStateTest, HandleEstablishmentFailure) {
  // Although establishment failure is not supposed to cause an onConfigUpdateFailed() on the
  // ultimate actual subscription callbacks, the callbacks reference held is actually to
  // the WatchMap, which then calls GrpcSubscriptionImpl(s). It is the GrpcSubscriptionImpl
  // that will decline to pass on an onConfigUpdateFailed(ConnectionFailure).
  EXPECT_CALL(callbacks_, onConfigUpdateFailed(_, _));
  // The XdsResourcesDelegate supplies the 3 requested resources, so we expect an onConfigUpdate
  // callback.
  EXPECT_CALL(callbacks_,
              onConfigUpdate(testing::Matcher<const std::vector<DecodedResourcePtr>&>(SizeIs(3)),
                             std::string(RESOURCE_VERSION)));
  EXPECT_CALL(*ttl_timer_, disableTimer());
  state_->handleEstablishmentFailure();
  auto next_request = getNextDiscoveryRequestAckless();
  EXPECT_EQ(next_request->version_info(), RESOURCE_VERSION);
  // No nonce, since the version didn't come from an xDS server.
  EXPECT_TRUE(next_request->response_nonce().empty());
}

TEST_F(SotwSubscriptionStateTest, HandleEstablishmentFailureWithInvalidResource) {
  // Add "bad_cla" to the subscribed resources, as it will return a ClusterLoadAssignment with an
  // invalid enum from the xDS delegate.
  const std::string bad_resource_name{BAD_CLA_RESOURCE_NAME};
  state_->updateSubscriptionInterest({bad_resource_name}, {});
  EXPECT_CALL(callbacks_, onConfigUpdateFailed(_, _));
  // The XdsResourcesDelegate supplies 3 of the requested resources, but not the 4th "bad_cla"
  // resource.
  EXPECT_CALL(callbacks_,
              onConfigUpdate(testing::Matcher<const std::vector<DecodedResourcePtr>&>(SizeIs(3)),
                             std::string(RESOURCE_VERSION)));
  EXPECT_CALL(*ttl_timer_, disableTimer());
  state_->handleEstablishmentFailure();
  EXPECT_THAT(xds_resources_delegate_->failedResourceNames(),
              AllOf(SizeIs(1), Contains(bad_resource_name)));
  auto next_request = getNextDiscoveryRequestAckless();
  // There was an invalid resource, so the last known good version won't be set.
  EXPECT_TRUE(next_request->version_info().empty());
  EXPECT_TRUE(next_request->response_nonce().empty());
}

TEST_F(SotwSubscriptionStateTest, HandleEstablishmentFailureWithDelegateThrowingException) {
  // Tell the test to throw an exception in the xDS delegate getResources() call.
  throwExceptionInDelegate();
  EXPECT_CALL(callbacks_, onConfigUpdateFailed(_, _));
  // The XdsResourcesDelegate throws an exception, so onConfigUpdate is not called on the callbacks.
  EXPECT_CALL(callbacks_,
              onConfigUpdate(testing::Matcher<const std::vector<DecodedResourcePtr>&>(), _))
      .Times(0);
  state_->handleEstablishmentFailure();
  auto next_request = getNextDiscoveryRequestAckless();
  // The xDS delegate threw an exception, so the last known good version won't be set.
  EXPECT_TRUE(next_request->version_info().empty());
  EXPECT_TRUE(next_request->response_nonce().empty());
}

TEST_F(SotwSubscriptionStateTest, HandleEstablishmentFailureWithEmptyRequestedResourceNames) {
  // Make the request resource names list the empty set, to treat it like a wild card.
  state_->updateSubscriptionInterest({}, {"name1", "name2", "name3"});
  EXPECT_CALL(callbacks_, onConfigUpdateFailed(_, _));
  // The XdsResourcesDelegate supplies the 3 resources it contains, since it's a wildcard request.
  EXPECT_CALL(callbacks_,
              onConfigUpdate(testing::Matcher<const std::vector<DecodedResourcePtr>&>(SizeIs(3)),
                             std::string(RESOURCE_VERSION)));
  EXPECT_CALL(*ttl_timer_, disableTimer());
  state_->handleEstablishmentFailure();
  auto next_request = getNextDiscoveryRequestAckless();
  EXPECT_EQ(next_request->version_info(), RESOURCE_VERSION);
  // No nonce, since the version didn't come from an xDS server.
  EXPECT_TRUE(next_request->response_nonce().empty());
}

TEST_F(SotwSubscriptionStateTest, HandleEstablishmentFailureWithWildcardResourceName) {
  // Make the request resource names list the wildcard entry only.
  state_->updateSubscriptionInterest({"*"}, {"name1", "name2", "name3"});
  EXPECT_CALL(callbacks_, onConfigUpdateFailed(_, _));
  // The XdsResourcesDelegate supplies the 3 resources it contains, since it's a wildcard request.
  EXPECT_CALL(callbacks_,
              onConfigUpdate(testing::Matcher<const std::vector<DecodedResourcePtr>&>(SizeIs(3)),
                             std::string(RESOURCE_VERSION)));
  EXPECT_CALL(*ttl_timer_, disableTimer());
  state_->handleEstablishmentFailure();
  auto next_request = getNextDiscoveryRequestAckless();
  EXPECT_EQ(next_request->version_info(), RESOURCE_VERSION);
  // No nonce, since the version didn't come from an xDS server.
  EXPECT_TRUE(next_request->response_nonce().empty());
}

TEST_F(ExplicitWildcardSotwSubscriptionStateTest, WildcardIsTrackedButNeverSent) {
  // Adding or dropping only the wildcard doesn't change the request.
  state_->updateSubscriptionInterest({"*"}, {});
  EXPECT_FALSE(state_->subscriptionUpdatePending());
  state_->updateSubscriptionInterest({"name4"}, {});
  EXPECT_THAT(getNextDiscoveryRequestAckless()->resource_names(),
              UnorderedElementsAre("name1", "name2", "name3", "name4"));
  state_->updateSubscriptionInterest({}, {"name1", "name2", "name3", "name4"});
  EXPECT_TRUE(getNextDiscoveryRequestAckless()->resource_names().empty());
  state_->updateSubscriptionInterest({}, {"*"});
  EXPECT_FALSE(state_->subscriptionUpdatePending());

  state_->markStreamFresh(true);
  EXPECT_TRUE(getNextDiscoveryRequestAckless()->resource_names().empty());
}

TEST_F(ExplicitWildcardSotwSubscriptionStateTest,
       HandleEstablishmentFailureAsksDelegateForSentNames) {
  state_->updateSubscriptionInterest({"*"}, {});
  EXPECT_CALL(callbacks_, onConfigUpdateFailed(_, _));
  EXPECT_CALL(callbacks_,
              onConfigUpdate(testing::Matcher<const std::vector<DecodedResourcePtr>&>(SizeIs(3)),
                             std::string(RESOURCE_VERSION)));
  EXPECT_CALL(*ttl_timer_, disableTimer());
  state_->handleEstablishmentFailure();
  EXPECT_THAT(xds_resources_delegate_->requestedNames(),
              UnorderedElementsAre("name1", "name2", "name3"));
  // All the sent names were found, so the next request carries their version.
  EXPECT_EQ(getNextDiscoveryRequestAckless()->version_info(), RESOURCE_VERSION);
}

TEST_F(ExplicitWildcardSotwSubscriptionStateTest,
       HandleEstablishmentFailureWithOnlyWildcardAsksDelegateForEverything) {
  state_->updateSubscriptionInterest({"*"}, {"name1", "name2", "name3"});
  EXPECT_CALL(callbacks_, onConfigUpdateFailed(_, _));
  EXPECT_CALL(callbacks_,
              onConfigUpdate(testing::Matcher<const std::vector<DecodedResourcePtr>&>(SizeIs(3)),
                             std::string(RESOURCE_VERSION)));
  EXPECT_CALL(*ttl_timer_, disableTimer());
  state_->handleEstablishmentFailure();
  EXPECT_TRUE(xds_resources_delegate_->requestedNames().empty());
  EXPECT_EQ(getNextDiscoveryRequestAckless()->version_info(), RESOURCE_VERSION);
}

TEST_F(SotwSubscriptionStateTest, ResourceTTL) {
  Event::SimulatedTimeSystem time_system;
  time_system.setSystemTime(std::chrono::milliseconds(0));
  {
    EXPECT_CALL(*ttl_timer_, enabled());
    EXPECT_CALL(*ttl_timer_, enableTimer(std::chrono::milliseconds(1000), _));
    deliverDiscoveryResponseWithTtlResource(
        resourceWithTtl(std::chrono::seconds(1), resource("name1")), "debug1", "nonce1");
  }

  {
    // Increase the TTL.
    EXPECT_CALL(*ttl_timer_, enabled());
    EXPECT_CALL(*ttl_timer_, enableTimer(std::chrono::milliseconds(2000), _));
    deliverDiscoveryResponseWithTtlResource(
        resourceWithTtl(std::chrono::seconds(2), resource("name1")), "debug1", "nonce1");
  }

  {
    // Refresh the TTL with a heartbeat. The resource should not be passed to the update callbacks.
    EXPECT_CALL(*ttl_timer_, enabled());
    deliverDiscoveryResponseWithTtlResource(heartbeatResource(std::chrono::seconds(2), "name1"),
                                            "debug1", "nonce1");
  }

  // Remove the TTL.
  EXPECT_CALL(*ttl_timer_, disableTimer());
  deliverDiscoveryResponse({"name1"}, "version1", "nonce1");

  // Add back the TTL.
  EXPECT_CALL(*ttl_timer_, enabled());
  EXPECT_CALL(*ttl_timer_, enableTimer(_, _));
  deliverDiscoveryResponseWithTtlResource(
      resourceWithTtl(std::chrono::seconds(2), resource("name1")), "debug1", "nonce1");

  EXPECT_CALL(callbacks_, onConfigUpdate(_, _, _));
  EXPECT_CALL(*ttl_timer_, disableTimer());
  time_system.setSystemTime(std::chrono::seconds(2));

  // Invoke the TTL.
  ttl_timer_->invokeCallback();
}

TEST_F(SotwSubscriptionStateTest, TypeUrlMismatch) {
  envoy::service::discovery::v3::DiscoveryResponse response;
  response.set_version_info("version1");
  response.set_nonce("nonce1");
  response.set_type_url("badtypeurl");
  std::ignore = response.add_resources()->PackFrom(resource("resource"));
  EXPECT_CALL(callbacks_,
              onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason::UpdateRejected, _))
      .WillOnce([](Envoy::Config::ConfigUpdateFailureReason, const EnvoyException* e) {
        EXPECT_TRUE(IsSubstring(
            "", "",
            "type URL type.googleapis.com/envoy.config.endpoint.v3.ClusterLoadAssignment embedded "
            "in an individual Any does not match the message-wide type URL badtypeurl",
            e->what()));
      });
  EXPECT_CALL(*ttl_timer_, disableTimer());
  state_->handleResponse(response);
}

// With reuse_unchanged_resources set, identical bytes in the next response reuse the previous
// decode; changed bytes are decoded again and resources dropped from a response are forgotten.
TEST_F(SotwSubscriptionStateTest, SkipsDecodeOfUnchangedResources) {
  makeState(/*reuse_unchanged_resources=*/true);
  EXPECT_CALL(*ttl_timer_, disableTimer()).Times(testing::AnyNumber());
  auto deliver = [&](const std::vector<std::string>& names, const std::string& version) {
    envoy::service::discovery::v3::DiscoveryResponse response;
    response.set_version_info(version);
    response.set_nonce(version);
    response.set_type_url(Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>());
    for (const auto& name : names) {
      std::ignore = response.add_resources()->PackFrom(resource(name));
    }
    EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), version))
        .WillOnce([&names, &version](const std::vector<DecodedResourcePtr>& resources,
                                     const std::string&) {
          ASSERT_EQ(names.size(), resources.size());
          for (size_t i = 0; i < names.size(); ++i) {
            EXPECT_EQ(version, resources[i]->version());
            EXPECT_EQ(names[i], resources[i]->name());
          }
        });
    state_->handleResponse(response);
  };

  deliver({"name1", "name2"}, "v1");
  EXPECT_EQ(0, reuseHits());
  EXPECT_EQ(2, reuseMisses());
  // Same bytes: both decodes are reused, with the new version.
  deliver({"name1", "name2"}, "v2");
  EXPECT_EQ(2, reuseHits());
  EXPECT_EQ(2, reuseMisses());
  // name2 leaves the response, so it is forgotten and decoded afresh when it comes back.
  deliver({"name1"}, "v3");
  deliver({"name1", "name2"}, "v4");
  EXPECT_EQ(4, reuseHits());
  EXPECT_EQ(3, reuseMisses());
}

// A rejected response, whether it fails to decode or the watch rejects it, does not become the
// reference, so a resource first seen in it is decoded again.
TEST_F(SotwSubscriptionStateTest, RejectedResponseKeepsThePreviousReference) {
  makeState(/*reuse_unchanged_resources=*/true);
  EXPECT_CALL(*ttl_timer_, disableTimer()).Times(testing::AnyNumber());
  auto response = [this](const std::vector<std::string>& names, const std::string& version,
                         bool bad_resource) {
    envoy::service::discovery::v3::DiscoveryResponse response;
    response.set_version_info(version);
    response.set_nonce(version);
    response.set_type_url(Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>());
    for (const auto& name : names) {
      std::ignore = response.add_resources()->PackFrom(resource(name));
    }
    if (bad_resource) {
      response.add_resources()->set_type_url("type.googleapis.com/bad.Type");
    }
    return response;
  };

  auto accepted = response({"name1"}, "v1", false);
  state_->handleResponse(accepted);
  EXPECT_CALL(callbacks_, onConfigUpdateFailed(_, _)).Times(2);
  // name2 decodes before the bad resource rejects the response.
  auto bad_decode = response({"name1", "name2"}, "v2", true);
  state_->handleResponse(bad_decode);
  EXPECT_EQ(2, reuseMisses());
  // The watch rejects this one.
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), _))
      .Times(testing::AnyNumber());
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v3"))
      .WillOnce(Throw(EnvoyException("rejected")));
  auto rejected = response({"name1", "name2"}, "v3", false);
  state_->handleResponse(rejected);
  EXPECT_EQ(3, reuseMisses());

  // Only name1 from the accepted response is reused.
  auto next = response({"name1", "name2"}, "v4", false);
  state_->handleResponse(next);
  EXPECT_EQ(3, reuseHits());
  EXPECT_EQ(4, reuseMisses());
}

TEST_F(SotwSubscriptionStateTest, WatchUpdateErrorNacksWithoutNotifyingAllWatches) {
  envoy::service::discovery::v3::DiscoveryResponse response;
  response.set_version_info("version1");
  response.set_nonce("nonce1");
  response.set_type_url(Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>());
  EXPECT_TRUE(response.add_resources()->PackFrom(resource("name1")));
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), _))
      .WillOnce(Throw(WatchUpdateException("name1: bad, name2: worse")));
  // The WatchMap has already notified the failing watches.
  EXPECT_CALL(callbacks_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_CALL(*ttl_timer_, disableTimer());
  UpdateAck ack = state_->handleResponse(response);
  EXPECT_EQ("nonce1", ack.nonce_);
  EXPECT_EQ(Grpc::Status::WellKnownGrpcStatus::Internal, ack.error_detail_.code());
  EXPECT_EQ("name1: bad, name2: worse", ack.error_detail_.message());
  // The NACKed version must not become the last good version.
  EXPECT_EQ("", getNextDiscoveryRequestAckless()->version_info());
}

TEST_F(SotwSubscriptionStateTest, ResponseErrorNacksAndNotifiesAllWatches) {
  envoy::service::discovery::v3::DiscoveryResponse response;
  response.set_version_info("version1");
  response.set_nonce("nonce1");
  response.set_type_url(Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>());
  EXPECT_TRUE(response.add_resources()->PackFrom(resource("name1")));
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), _))
      .WillOnce(Throw(EnvoyException("validator failed")));
  EXPECT_CALL(callbacks_,
              onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason::UpdateRejected, _));
  EXPECT_CALL(*ttl_timer_, disableTimer());
  UpdateAck ack = state_->handleResponse(response);
  EXPECT_EQ(Grpc::Status::WellKnownGrpcStatus::Internal, ack.error_detail_.code());
  EXPECT_EQ("validator failed", ack.error_detail_.message());
}

TEST_F(SotwSubscriptionStateTest, SkipUnchangedWrappedResourcesPreservesVolatileMetadata) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.sotw_skip_unchanged_resources", "true"}});

  auto* local_ttl_timer = new Event::MockTimer(&dispatcher_);
  XdsMux::SotwSubscriptionState wildcard_state(
      Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>(), callbacks_,
      dispatcher_, resource_decoder_, /*xds_config_tracker=*/XdsConfigTrackerOptRef(),
      /*xds_resources_delegate=*/XdsResourcesDelegateOptRef(),
      /*target_xds_authority=*/"some_random_xds_server", /*use_namespace_matching=*/false);
  wildcard_state.updateSubscriptionInterest({}, {});

  auto make_wrapped_response = [&](const std::string& version, const std::string& nonce,
                                   const std::string& trace_id) {
    envoy::service::discovery::v3::DiscoveryResponse response;
    response.set_version_info(version);
    response.set_nonce(nonce);
    response.set_type_url(Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>());
    envoy::service::discovery::v3::Resource wrapped;
    wrapped.set_name("name1");
    wrapped.set_version(version);
    EXPECT_TRUE(wrapped.mutable_resource()->PackFrom(resource("name1")));
    Protobuf::Struct meta_struct;
    (*meta_struct.mutable_fields())["trace"].set_string_value(trace_id);
    (*wrapped.mutable_metadata()->mutable_filter_metadata())["envoy.xds_trace"] = meta_struct;
    EXPECT_TRUE(response.add_resources()->PackFrom(wrapped));
    return response;
  };

  // First push decodes normally and populates the fingerprint cache.
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v1"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
        EXPECT_EQ("name1", resources[0]->name());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp1 = make_wrapped_response("v1", "n1", "trace-1");
  wildcard_state.handleResponse(resp1);

  // Second push has identical inner CLA bytes but different outer metadata/version:
  // when callbacks allow skipping, resource is marked unchanged while carrying fresh metadata.
  ON_CALL(callbacks_, canSkipUnchangedResource("name1")).WillByDefault(Return(true));
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v2"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_TRUE(resources[0]->isUnchanged());
        EXPECT_EQ("name1", resources[0]->name());
        ASSERT_TRUE(resources[0]->metadata().has_value());
        EXPECT_EQ("trace-2", resources[0]
                                 ->metadata()
                                 ->filter_metadata()
                                 .at("envoy.xds_trace")
                                 .fields()
                                 .at("trace")
                                 .string_value());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp2 = make_wrapped_response("v2", "n2", "trace-2");
  wildcard_state.handleResponse(resp2);

  // Third push removes "name1" on a wildcard subscription, evicting its cached fingerprint.
  envoy::service::discovery::v3::DiscoveryResponse empty_resp;
  empty_resp.set_version_info("v3");
  empty_resp.set_nonce("n3");
  empty_resp.set_type_url(Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>());
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v3"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        EXPECT_TRUE(resources.empty());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  wildcard_state.handleResponse(empty_resp);

  // Fourth push re-adds "name1" with identical bytes: must NOT be skipped because it was removed.
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v4"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp4 = make_wrapped_response("v4", "n4", "trace-4");
  wildcard_state.handleResponse(resp4);
}

TEST_F(SotwSubscriptionStateTest, SkipUnchangedUnwrappedAndCacheEviction) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.sotw_skip_unchanged_resources", "true"}});

  auto* local_ttl_timer = new Event::MockTimer(&dispatcher_);
  XdsMux::SotwSubscriptionState state(
      Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>(), callbacks_,
      dispatcher_, resource_decoder_, /*xds_config_tracker=*/XdsConfigTrackerOptRef(),
      /*xds_resources_delegate=*/XdsResourcesDelegateOptRef(),
      /*target_xds_authority=*/"some_random_xds_server", /*use_namespace_matching=*/false);
  state.updateSubscriptionInterest({"name1"}, {});

  auto make_unwrapped_response = [&](const std::string& version, const std::string& nonce,
                                     bool set_stale_after = false) {
    envoy::service::discovery::v3::DiscoveryResponse response;
    response.set_version_info(version);
    response.set_nonce(nonce);
    response.set_type_url(Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>());
    auto cla = resource("name1");
    if (set_stale_after) {
      cla.mutable_policy()->mutable_endpoint_stale_after()->set_seconds(10);
    }
    EXPECT_TRUE(response.add_resources()->PackFrom(cla));
    return response;
  };

  // First unwrapped push populates the cache.
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v1"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp1 = make_unwrapped_response("v1", "n1");
  state.handleResponse(resp1);

  // Second identical unwrapped push is skipped when callback permits.
  ON_CALL(callbacks_, canSkipUnchangedResource("name1")).WillByDefault(Return(true));
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v2"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_TRUE(resources[0]->isUnchanged());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp2 = make_unwrapped_response("v2", "n2");
  state.handleResponse(resp2);

  // Removing subscription interest evicts the cached fingerprint.
  state.updateSubscriptionInterest({}, {"name1"});
  state.updateSubscriptionInterest({"name1"}, {});
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v3"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp3 = make_unwrapped_response("v3", "n3");
  state.handleResponse(resp3);

  // TTL expiry evicts the cached fingerprint.
  EXPECT_CALL(callbacks_, onConfigUpdate(_, _, ""));
  state.ttlExpiryCallback({"name1"});
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v4"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp4 = make_unwrapped_response("v4", "n4");
  state.handleResponse(resp4);

  // onAllWatchesRemoved() clears the cache.
  state.onAllWatchesRemoved();
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v5"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp5 = make_unwrapped_response("v5", "n5");
  state.handleResponse(resp5);

  // Resources with endpoint_stale_after are never skipped.
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v6"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
        EXPECT_TRUE(resources[0]->rawPayloadHash().has_value());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp6 = make_unwrapped_response("v6", "n6", /*set_stale_after=*/true);
  state.handleResponse(resp6);

  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v7"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
        EXPECT_TRUE(resources[0]->rawPayloadHash().has_value());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp7 = make_unwrapped_response("v7", "n7", /*set_stale_after=*/true);
  state.handleResponse(resp7);
}

TEST_F(SotwSubscriptionStateTest, SkipUnchangedClearedOnRejectAndGuardToggle) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.sotw_skip_unchanged_resources", "true"}});

  auto* local_ttl_timer = new Event::MockTimer(&dispatcher_);
  XdsMux::SotwSubscriptionState state(
      Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>(), callbacks_,
      dispatcher_, resource_decoder_, /*xds_config_tracker=*/XdsConfigTrackerOptRef(),
      /*xds_resources_delegate=*/XdsResourcesDelegateOptRef(),
      /*target_xds_authority=*/"some_random_xds_server", /*use_namespace_matching=*/false);
  state.updateSubscriptionInterest({"name1", "name2"}, {});
  ON_CALL(callbacks_, canSkipUnchangedResource(_)).WillByDefault(Return(true));

  auto make_response = [](const std::string& version, const std::string& nonce,
                          const std::vector<std::pair<std::string, uint32_t>>& items) {
    envoy::service::discovery::v3::DiscoveryResponse response;
    response.set_version_info(version);
    response.set_nonce(nonce);
    response.set_type_url(Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>());
    for (const auto& [name, overprovisioning] : items) {
      envoy::config::endpoint::v3::ClusterLoadAssignment cla;
      cla.set_cluster_name(name);
      cla.mutable_policy()->mutable_overprovisioning_factor()->set_value(overprovisioning);
      EXPECT_TRUE(response.add_resources()->PackFrom(cla));
    }
    return response;
  };

  // Accept v1: both resources cached.
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v1"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(2, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
        EXPECT_FALSE(resources[1]->isUnchanged());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp1 = make_response("v1", "n1", {{"name1", 140}, {"name2", 140}});
  state.handleResponse(resp1);

  // Partially-applied then rejected v2 clears the fingerprint cache so a rollback to v1 is NOT
  // skipped.
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v2"))
      .WillOnce(Throw(EnvoyException("partial apply then reject")));
  EXPECT_CALL(callbacks_,
              onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason::UpdateRejected, _));
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp2 = make_response("v2", "n2", {{"name1", 200}, {"name2", 300}});
  state.handleResponse(resp2);

  // Rollback to v1 bytes must decode fresh rather than hitting stale fingerprints.
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v3"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(2, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
        EXPECT_FALSE(resources[1]->isUnchanged());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp3 = make_response("v3", "n3", {{"name1", 140}, {"name2", 140}});
  state.handleResponse(resp3);

  // Toggling the reloadable guard OFF clears the fingerprint cache and computes no hashes.
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.sotw_skip_unchanged_resources", "false"}});
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v4"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(2, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
        EXPECT_FALSE(resources[0]->rawPayloadHash().has_value());
        EXPECT_FALSE(resources[1]->rawPayloadHash().has_value());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp4 = make_response("v4", "n4", {{"name1", 200}, {"name2", 200}});
  state.handleResponse(resp4);

  // Toggling the guard back ON and sending v1 bytes must NOT falsely match pre-toggle cache.
  scoped_runtime.mergeValues({{"envoy.reloadable_features.sotw_skip_unchanged_resources", "true"}});
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v5"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(2, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
        EXPECT_FALSE(resources[1]->isUnchanged());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp5 = make_response("v5", "n5", {{"name1", 140}, {"name2", 140}});
  state.handleResponse(resp5);
}

TEST_F(SotwSubscriptionStateTest, SkipUnchangedGuardrails) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.sotw_skip_unchanged_resources", "true"}});

  NiceMock<MockXdsConfigTracker> config_tracker;
  config_tracker.enabled_ = true;
  auto* local_ttl_timer = new Event::MockTimer(&dispatcher_);
  XdsMux::SotwSubscriptionState state(
      Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>(), callbacks_,
      dispatcher_, resource_decoder_, makeOptRef<XdsConfigTracker>(config_tracker),
      /*xds_resources_delegate=*/XdsResourcesDelegateOptRef(),
      /*target_xds_authority=*/"some_random_xds_server", /*use_namespace_matching=*/false);
  state.updateSubscriptionInterest({"name1"}, {});
  ON_CALL(callbacks_, canSkipUnchangedResource("name1")).WillByDefault(Return(true));

  auto make_cla_response =
      [](const std::string& version, const std::string& nonce,
         const std::vector<envoy::config::endpoint::v3::ClusterLoadAssignment>& clas) {
        envoy::service::discovery::v3::DiscoveryResponse response;
        response.set_version_info(version);
        response.set_nonce(nonce);
        response.set_type_url(
            Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>());
        for (const auto& cla : clas) {
          EXPECT_TRUE(response.add_resources()->PackFrom(cla));
        }
        return response;
      };

  auto base_cla = resource("name1");

  // Active XdsConfigTracker disables skipping so tracker never dereferences a null resource.
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v1"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
      });
  EXPECT_CALL(config_tracker, onConfigAccepted(_, _))
      .WillOnce([](absl::string_view, const std::vector<DecodedResourcePtr>& resources) {
        ASSERT_EQ(1, resources.size());
        EXPECT_TRUE(resources[0]->hasResource());
        EXPECT_EQ("name1",
                  Protobuf::DynamicCastMessage<envoy::config::endpoint::v3::ClusterLoadAssignment>(
                      resources[0]->resource())
                      .cluster_name());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp1 = make_cla_response("v1", "n1", {base_cla});
  state.handleResponse(resp1);

  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v2"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
      });
  EXPECT_CALL(config_tracker, onConfigAccepted(_, _));
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp2 = make_cla_response("v2", "n2", {base_cla});
  state.handleResponse(resp2);

  // Disable tracker: first push populates cache, second skips.
  config_tracker.enabled_ = false;
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v3"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp3 = make_cla_response("v3", "n3", {base_cla});
  state.handleResponse(resp3);

  // Duplicate unchanged resource names in one response take the slow path for both copies.
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v4"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(2, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
        EXPECT_FALSE(resources[1]->isUnchanged());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp4 = make_cla_response("v4", "n4", {base_cla, base_cla});
  state.handleResponse(resp4);

  // Duplicate [unchanged, mutated] in one response also decodes both copies.
  auto mutated_cla = base_cla;
  mutated_cla.mutable_policy()->mutable_overprovisioning_factor()->set_value(200);
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v5"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(2, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
        EXPECT_FALSE(resources[1]->isUnchanged());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp5 = make_cla_response("v5", "n5", {base_cla, mutated_cla});
  state.handleResponse(resp5);

  // EDS assignment with drop_overloads is never cached/skipped so runtime drop limits apply.
  auto drop_cla = base_cla;
  auto* drop = drop_cla.mutable_policy()->add_drop_overloads();
  drop->set_category("throttle");
  drop->mutable_drop_percentage()->set_numerator(50);
  drop->mutable_drop_percentage()->set_denominator(envoy::type::v3::FractionalPercent::HUNDRED);
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v6"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp6 = make_cla_response("v6", "n6", {drop_cla});
  state.handleResponse(resp6);

  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v7"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp7 = make_cla_response("v7", "n7", {drop_cla});
  state.handleResponse(resp7);

  // Non-deterministic decoder disables skipping.
  auto non_deterministic_decoder = std::make_shared<NiceMock<MockOpaqueResourceDecoder>>();
  ON_CALL(*non_deterministic_decoder, isDeterministic()).WillByDefault(Return(false));
  ON_CALL(*non_deterministic_decoder, decodeResource(_, _))
      .WillByDefault([&](const Protobuf::Any& any, Protobuf::Arena& arena) {
        return resource_decoder_->decodeResource(any, arena);
      });
  ON_CALL(*non_deterministic_decoder, resourceName(_))
      .WillByDefault(
          [&](const Protobuf::Message& msg) { return resource_decoder_->resourceName(msg); });
  auto* nd_ttl_timer = new Event::MockTimer(&dispatcher_);
  XdsMux::SotwSubscriptionState nd_state(
      Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>(), callbacks_,
      dispatcher_, non_deterministic_decoder, /*xds_config_tracker=*/XdsConfigTrackerOptRef(),
      /*xds_resources_delegate=*/XdsResourcesDelegateOptRef(),
      /*target_xds_authority=*/"some_random_xds_server", /*use_namespace_matching=*/false);
  nd_state.updateSubscriptionInterest({"name1"}, {});

  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v8"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
      });
  EXPECT_CALL(*nd_ttl_timer, disableTimer());
  auto resp8 = make_cla_response("v8", "n8", {base_cla});
  nd_state.handleResponse(resp8);

  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v9"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
      });
  EXPECT_CALL(*nd_ttl_timer, disableTimer());
  auto resp9 = make_cla_response("v9", "n9", {base_cla});
  nd_state.handleResponse(resp9);
}

TEST_F(SotwSubscriptionStateTest, SkipUnchangedXdsConfigTrackerOptInAndDynamicDisable) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.sotw_skip_unchanged_resources", "true"}});

  class MockResponseAwareTracker : public MockXdsConfigTracker {
  public:
    using XdsConfigTracker::onConfigAcceptedWithResponse;

    MOCK_METHOD(void, onConfigAcceptedWithResponse,
                (const envoy::service::discovery::v3::DiscoveryResponse& message,
                 const std::vector<DecodedResourcePtr>& resources),
                (override));
  };

  NiceMock<MockResponseAwareTracker> config_tracker;
  config_tracker.enabled_ = true;
  EXPECT_FALSE(config_tracker.supportsUnchangedResources());

  auto* local_ttl_timer = new Event::MockTimer(&dispatcher_);
  XdsMux::SotwSubscriptionState state(
      Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>(), callbacks_,
      dispatcher_, resource_decoder_, makeOptRef<XdsConfigTracker>(config_tracker),
      /*xds_resources_delegate=*/XdsResourcesDelegateOptRef(),
      /*target_xds_authority=*/"some_random_xds_server", /*use_namespace_matching=*/false);
  state.updateSubscriptionInterest({"name1"}, {});
  ON_CALL(callbacks_, canSkipUnchangedResource("name1")).WillByDefault(Return(true));

  auto make_wrapped_response = [&](const std::string& version, const std::string& nonce,
                                   const std::string& trace_id) {
    envoy::service::discovery::v3::DiscoveryResponse response;
    response.set_version_info(version);
    response.set_nonce(nonce);
    response.set_type_url(Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>());
    envoy::service::discovery::v3::Resource wrapped;
    wrapped.set_name("name1");
    wrapped.set_version(version);
    EXPECT_TRUE(wrapped.mutable_resource()->PackFrom(resource("name1")));
    Protobuf::Struct meta_struct;
    (*meta_struct.mutable_fields())["trace"].set_string_value(trace_id);
    (*wrapped.mutable_metadata()->mutable_filter_metadata())["envoy.xds_trace"] = meta_struct;
    EXPECT_TRUE(response.add_resources()->PackFrom(wrapped));
    return response;
  };

  auto trace_value = [](const DecodedResource& res) -> std::string {
    EXPECT_TRUE(res.metadata().has_value());
    return res.metadata()
        ->filter_metadata()
        .at("envoy.xds_trace")
        .fields()
        .at("trace")
        .string_value();
  };

  // Enabled tracker with default supportsUnchangedResources() == false forces full decode.
  for (const auto& [version, nonce, trace] :
       std::vector<std::tuple<std::string, std::string, std::string>>{{"v1", "n1", "trace-1"},
                                                                      {"v2", "n2", "trace-2"}}) {
    EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), version))
        .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
          ASSERT_EQ(1, resources.size());
          EXPECT_FALSE(resources[0]->isUnchanged());
        });
    EXPECT_CALL(config_tracker, onConfigAcceptedWithResponse(_, _))
        .WillOnce([&](const envoy::service::discovery::v3::DiscoveryResponse& msg,
                      const std::vector<DecodedResourcePtr>& resources) {
          EXPECT_EQ(version, msg.version_info());
          ASSERT_EQ(1, resources.size());
          EXPECT_FALSE(resources[0]->isUnchanged());
          EXPECT_TRUE(resources[0]->hasResource());
          EXPECT_EQ(trace, trace_value(*resources[0]));
        });
    EXPECT_CALL(*local_ttl_timer, disableTimer());
    auto resp = make_wrapped_response(version, nonce, trace);
    state.handleResponse(resp);
  }

  // Opt-in tracker (supportsUnchangedResources() == true): v3 populates cache, v4 skips decode
  // while still invoking onConfigAcceptedWithResponse with isUnchanged() == true and fresh
  // wrapper metadata.
  config_tracker.supports_unchanged_resources_ = true;
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v3"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
      });
  EXPECT_CALL(config_tracker, onConfigAcceptedWithResponse(_, _))
      .WillOnce([&](const envoy::service::discovery::v3::DiscoveryResponse& msg,
                    const std::vector<DecodedResourcePtr>& resources) {
        EXPECT_EQ("v3", msg.version_info());
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
        EXPECT_EQ("trace-3", trace_value(*resources[0]));
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp3 = make_wrapped_response("v3", "n3", "trace-3");
  state.handleResponse(resp3);

  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v4"))
      .WillOnce([&](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_TRUE(resources[0]->isUnchanged());
        EXPECT_EQ("trace-4", trace_value(*resources[0]));
      });
  EXPECT_CALL(config_tracker, onConfigAcceptedWithResponse(_, _))
      .WillOnce([&](const envoy::service::discovery::v3::DiscoveryResponse& msg,
                    const std::vector<DecodedResourcePtr>& resources) {
        EXPECT_EQ("v4", msg.version_info());
        ASSERT_EQ(1, resources.size());
        EXPECT_TRUE(resources[0]->isUnchanged());
        EXPECT_EQ("name1", resources[0]->name());
        EXPECT_EQ("trace-4", trace_value(*resources[0]));
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp4 = make_wrapped_response("v4", "n4", "trace-4");
  state.handleResponse(resp4);

  // If supportsUnchangedResources() flips to false during onConfigUpdate(), unchanged entries
  // must be re-decoded before onConfigAcceptedWithResponse() runs.
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v5"))
      .WillOnce([&](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_TRUE(resources[0]->isUnchanged());
        config_tracker.supports_unchanged_resources_ = false;
      });
  EXPECT_CALL(config_tracker, onConfigAcceptedWithResponse(_, _))
      .WillOnce([&](const envoy::service::discovery::v3::DiscoveryResponse& msg,
                    const std::vector<DecodedResourcePtr>& resources) {
        EXPECT_EQ("v5", msg.version_info());
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
        EXPECT_TRUE(resources[0]->hasResource());
        EXPECT_EQ("name1",
                  Protobuf::DynamicCastMessage<envoy::config::endpoint::v3::ClusterLoadAssignment>(
                      resources[0]->resource())
                      .cluster_name());
        EXPECT_EQ("trace-5", trace_value(*resources[0]));
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp5 = make_wrapped_response("v5", "n5", "trace-5");
  state.handleResponse(resp5);

  // The next push while supportsUnchangedResources() is false clears the cache and decodes fresh.
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v6"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
      });
  EXPECT_CALL(config_tracker, onConfigAcceptedWithResponse(_, _))
      .WillOnce([&](const envoy::service::discovery::v3::DiscoveryResponse& msg,
                    const std::vector<DecodedResourcePtr>& resources) {
        EXPECT_EQ("v6", msg.version_info());
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
        EXPECT_TRUE(resources[0]->hasResource());
        EXPECT_EQ("trace-6", trace_value(*resources[0]));
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp6 = make_wrapped_response("v6", "n6", "trace-6");
  state.handleResponse(resp6);

  // Also cover a tracker that starts disabled (allowing skip) and becomes enabled during
  // onConfigUpdate() without unchanged-resource support.
  config_tracker.enabled_ = false;
  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v7"))
      .WillOnce([](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
      });
  EXPECT_CALL(config_tracker, onConfigAcceptedWithResponse(_, _)).Times(0);
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp7 = make_wrapped_response("v7", "n7", "trace-7");
  state.handleResponse(resp7);

  EXPECT_CALL(callbacks_, onConfigUpdate(An<const std::vector<DecodedResourcePtr>&>(), "v8"))
      .WillOnce([&](const std::vector<DecodedResourcePtr>& resources, const std::string&) {
        ASSERT_EQ(1, resources.size());
        EXPECT_TRUE(resources[0]->isUnchanged());
        config_tracker.enabled_ = true;
      });
  EXPECT_CALL(config_tracker, onConfigAcceptedWithResponse(_, _))
      .WillOnce([&](const envoy::service::discovery::v3::DiscoveryResponse& msg,
                    const std::vector<DecodedResourcePtr>& resources) {
        EXPECT_EQ("v8", msg.version_info());
        ASSERT_EQ(1, resources.size());
        EXPECT_FALSE(resources[0]->isUnchanged());
        EXPECT_TRUE(resources[0]->hasResource());
        EXPECT_EQ("name1",
                  Protobuf::DynamicCastMessage<envoy::config::endpoint::v3::ClusterLoadAssignment>(
                      resources[0]->resource())
                      .cluster_name());
        EXPECT_EQ("trace-8", trace_value(*resources[0]));
      });
  EXPECT_CALL(*local_ttl_timer, disableTimer());
  auto resp8 = make_wrapped_response("v8", "n8", "trace-8");
  state.handleResponse(resp8);
}

} // namespace
} // namespace Config
} // namespace Envoy
