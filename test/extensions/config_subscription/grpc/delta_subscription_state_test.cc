#include <chrono>

#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/xds_config_tracker.h"
#include "envoy/service/discovery/v3/discovery.pb.h"

#include "source/common/config/utility.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/extensions/config_subscription/grpc/xds_mux/delta_subscription_state.h"

#include "test/mocks/config/mocks.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/local_info/mocks.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/test_runtime.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::IsSubstring;
using testing::NiceMock;
using testing::Pair;
using testing::Throw;
using testing::UnorderedElementsAre;
using testing::UnorderedElementsAreArray;

using testing::Contains;
using testing::Key;

namespace Envoy {
namespace Config {
namespace {

const char TypeUrl[] = "type.googleapis.com/envoy.config.cluster.v3.Cluster";
const auto WildcardStr = std::string(Wildcard);

Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource>
populateRepeatedResource(std::vector<std::pair<std::string, std::string>> items) {
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> add_to;
  for (const auto& item : items) {
    auto* resource = add_to.Add();
    resource->set_name(item.first);
    resource->set_version(item.second);
  }
  return add_to;
}

Protobuf::RepeatedPtrField<std::string> populateRepeatedString(std::vector<std::string> items) {
  Protobuf::RepeatedPtrField<std::string> add_to;
  for (const auto& item : items) {
    auto* str = add_to.Add();
    *str = item;
  }
  return add_to;
}

class DeltaSubscriptionStateTestBase : public testing::Test {
protected:
  DeltaSubscriptionStateTestBase(const std::string& type_url,
                                 bool explicit_wildcard_interest = true) {
    ttl_timer_ = new Event::MockTimer(&dispatcher_);
    state_ = std::make_unique<Envoy::Config::XdsMux::DeltaSubscriptionState>(
        type_url, callbacks_, dispatcher_, XdsConfigTrackerOptRef(), explicit_wildcard_interest);
  }

  void updateSubscriptionInterest(const absl::flat_hash_set<std::string>& cur_added,
                                  const absl::flat_hash_set<std::string>& cur_removed) {
    state_->updateSubscriptionInterest(cur_added, cur_removed);
  }

  std::unique_ptr<envoy::service::discovery::v3::DeltaDiscoveryRequest> getNextRequestAckless() {
    return state_->getNextRequestAckless();
  }

  UpdateAck handleResponse(envoy::service::discovery::v3::DeltaDiscoveryResponse& response_proto) {
    return state_->handleResponse(response_proto);
  }

  UpdateAck deliverDiscoveryResponse(
      const Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource>& added_resources,
      const Protobuf::RepeatedPtrField<std::string>& removed_resources,
      const std::string& version_info, std::optional<std::string> nonce = std::nullopt,
      bool expect_config_update_call = true, std::optional<uint64_t> updated_resources = {}) {
    envoy::service::discovery::v3::DeltaDiscoveryResponse message;
    *message.mutable_resources() = added_resources;
    *message.mutable_removed_resources() = removed_resources;
    message.set_system_version_info(version_info);
    if (nonce.has_value()) {
      message.set_nonce(nonce.value());
    }
    EXPECT_CALL(callbacks_, onConfigUpdate(_, _, _))
        .Times(expect_config_update_call ? 1 : 0)
        .WillRepeatedly([updated_resources](const auto& added, const auto&, const auto&) {
          if (updated_resources) {
            EXPECT_EQ(added.size(), *updated_resources);
          }
        });
    return handleResponse(message);
  }

  UpdateAck deliverDiscoveryResponse(
      const Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource>& added_resources,
      const Protobuf::RepeatedPtrField<std::string>& removed_resources,
      absl::string_view version_info, absl::string_view nonce,
      const std::vector<envoy::service::discovery::v3::Resource>& updated_resources) {
    envoy::service::discovery::v3::DeltaDiscoveryResponse message;
    *message.mutable_resources() = added_resources;
    *message.mutable_removed_resources() = removed_resources;
    message.set_system_version_info(version_info);
    message.set_nonce(nonce);
    EXPECT_CALL(callbacks_, onConfigUpdate(_, _, _))
        .WillOnce([&updated_resources](const auto& added, const auto&, const auto&) {
          EXPECT_TRUE(std::equal(updated_resources.begin(), updated_resources.end(), added.begin(),
                                 added.end(),
                                 [](const envoy::service::discovery::v3::Resource& a,
                                    const envoy::service::discovery::v3::Resource* const b) {
                                   return TestUtility::protoEqual(a, *b, /*ignore_ordering=*/false);
                                 }));
        });
    return handleResponse(message);
  }

  UpdateAck deliverDiscoveryResponseExpectingRemoved(
      std::vector<std::pair<std::string, std::string>> added_resources,
      std::vector<std::string> removed_resources, const std::string& version_info,
      std::vector<std::string> expected_removed) {
    envoy::service::discovery::v3::DeltaDiscoveryResponse message;
    *message.mutable_resources() = populateRepeatedResource(added_resources);
    *message.mutable_removed_resources() = populateRepeatedString(removed_resources);
    message.set_system_version_info(version_info);
    EXPECT_CALL(callbacks_, onConfigUpdate(_, _, _))
        .WillOnce([&expected_removed](const auto&, const auto& removed, const auto&) {
          EXPECT_THAT(removed, testing::ElementsAreArray(expected_removed));
        });
    return handleResponse(message);
  }

  UpdateAck deliverBadDiscoveryResponse(
      const Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource>& added_resources,
      const Protobuf::RepeatedPtrField<std::string>& removed_resources,
      const std::string& version_info, std::string nonce, std::string error_message) {
    envoy::service::discovery::v3::DeltaDiscoveryResponse message;
    *message.mutable_resources() = added_resources;
    *message.mutable_removed_resources() = removed_resources;
    message.set_system_version_info(version_info);
    message.set_nonce(nonce);
    EXPECT_CALL(callbacks_, onConfigUpdate(_, _, _)).WillOnce(Throw(EnvoyException(error_message)));
    return handleResponse(message);
  }

  UpdateAck
  deliverSimpleDiscoveryResponse(std::vector<std::pair<std::string, std::string>> added_resources,
                                 std::vector<std::string> removed_resources,
                                 const std::string& version_info) {
    EXPECT_CALL(*ttl_timer_, disableTimer());
    auto add = populateRepeatedResource(added_resources);
    auto remove = populateRepeatedString(removed_resources);
    return deliverDiscoveryResponse(add, remove, version_info);
  }

  void markStreamFresh(bool should_send_initial_resource_versions) {
    state_->markStreamFresh(should_send_initial_resource_versions);
  }

  bool subscriptionUpdatePending() { return state_->subscriptionUpdatePending(); }

  NiceMock<MockUntypedConfigUpdateCallbacks> callbacks_;
  NiceMock<LocalInfo::MockLocalInfo> local_info_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  Event::MockTimer* ttl_timer_;
  // We start out interested in three resources: name1, name2, and name3.
  std::unique_ptr<Envoy::Config::XdsMux::DeltaSubscriptionState> state_;
};

class DeltaSubscriptionStateTestBlank : public DeltaSubscriptionStateTestBase {
public:
  DeltaSubscriptionStateTestBlank() : DeltaSubscriptionStateTestBase(TypeUrl) {}
};

// The owner passes a wildcard watch as no names, as the legacy delta mux does.
class LegacyWildcardDeltaSubscriptionStateTestBlank : public DeltaSubscriptionStateTestBase {
public:
  LegacyWildcardDeltaSubscriptionStateTestBlank()
      : DeltaSubscriptionStateTestBase(TypeUrl, /*explicit_wildcard_interest=*/false) {}
};

// Checks if subscriptionUpdatePending returns correct value depending on scenario.
TEST_F(DeltaSubscriptionStateTestBlank, SubscriptionPendingTest) {
  // Nothing to send while we are not interested in anything.
  EXPECT_FALSE(subscriptionUpdatePending());
  // We should send a request, because nothing has been sent out yet.
  updateSubscriptionInterest({WildcardStr}, {});
  EXPECT_TRUE(subscriptionUpdatePending());
  getNextRequestAckless();

  // We should not be sending any requests if nothing yet changed since last time we sent a
  // request. Or if out subscription interest was not modified.
  EXPECT_FALSE(subscriptionUpdatePending());
  updateSubscriptionInterest({}, {});
  EXPECT_FALSE(subscriptionUpdatePending());

  // We should send a request, because our interest changed (we are interested in foo now).
  updateSubscriptionInterest({"foo"}, {});
  EXPECT_TRUE(subscriptionUpdatePending());
  getNextRequestAckless();

  // We should send a request after a new stream is established if we are interested in some
  // resource.
  EXPECT_FALSE(subscriptionUpdatePending());
  markStreamFresh(true);
  EXPECT_TRUE(subscriptionUpdatePending());
  getNextRequestAckless();

  // We should send a request, because our interest changed (we are not interested in foo and in
  // wildcard resource any more).
  EXPECT_FALSE(subscriptionUpdatePending());
  EXPECT_CALL(*ttl_timer_, disableTimer());
  updateSubscriptionInterest({}, {WildcardStr, "foo"});
  EXPECT_TRUE(subscriptionUpdatePending());
  getNextRequestAckless();

  // We should not be sending anything after stream reestablishing, because we are not interested in
  // anything.
  markStreamFresh(true);
  EXPECT_FALSE(subscriptionUpdatePending());
}

TEST_F(LegacyWildcardDeltaSubscriptionStateTestBlank, SubscriptionPendingTest) {
  // The wildcard watch: with the flag off the mux passes no names to the state.
  updateSubscriptionInterest({}, {});
  EXPECT_TRUE(subscriptionUpdatePending());
  getNextRequestAckless();

  EXPECT_FALSE(subscriptionUpdatePending());
  updateSubscriptionInterest({}, {});
  EXPECT_FALSE(subscriptionUpdatePending());

  updateSubscriptionInterest({"foo"}, {});
  EXPECT_TRUE(subscriptionUpdatePending());
  getNextRequestAckless();

  EXPECT_FALSE(subscriptionUpdatePending());
  markStreamFresh(true);
  EXPECT_TRUE(subscriptionUpdatePending());
  getNextRequestAckless();

  EXPECT_FALSE(subscriptionUpdatePending());
  EXPECT_CALL(*ttl_timer_, disableTimer());
  updateSubscriptionInterest({}, {WildcardStr, "foo"});
  EXPECT_TRUE(subscriptionUpdatePending());
  getNextRequestAckless();

  markStreamFresh(true);
  EXPECT_FALSE(subscriptionUpdatePending());
}

TEST_F(DeltaSubscriptionStateTestBlank, DynamicContextChange) {
  // Initial request
  updateSubscriptionInterest({WildcardStr}, {});
  EXPECT_TRUE(subscriptionUpdatePending());
  getNextRequestAckless();
  EXPECT_FALSE(subscriptionUpdatePending());

  EXPECT_FALSE(state_->dynamicContextChanged());
  state_->setDynamicContextChanged();
  EXPECT_TRUE(state_->dynamicContextChanged());
  EXPECT_TRUE(subscriptionUpdatePending());
  state_->clearDynamicContextChanged();
  EXPECT_FALSE(state_->dynamicContextChanged());
}

TEST_F(LegacyWildcardDeltaSubscriptionStateTestBlank, DynamicContextChange) {
  // The wildcard watch: with the flag off the mux passes no names to the state.
  updateSubscriptionInterest({}, {});
  EXPECT_TRUE(subscriptionUpdatePending());
  getNextRequestAckless();
  EXPECT_FALSE(subscriptionUpdatePending());

  state_->setDynamicContextChanged();
  EXPECT_TRUE(subscriptionUpdatePending());
  state_->clearDynamicContextChanged();
}

// Check if requested resources are dropped from the cache immediately after losing interest in them
// in case we don't have a wildcard subscription. In such case there's no ambiguity whether a
// dropped resource could come from the wildcard subscription.
//
// Dropping from the cache can be seen through the initial_resource_versions field in the initial
// request.
TEST_F(DeltaSubscriptionStateTestBlank, ResourceTransitionNonWildcardFromRequestedToDropped) {
  updateSubscriptionInterest({"foo", "bar"}, {});
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("foo", "bar"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_TRUE(req->initial_resource_versions().empty());

  deliverSimpleDiscoveryResponse({{"foo", "1"}, {"bar", "1"}}, {}, "d1");
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("foo", "bar"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_THAT(req->initial_resource_versions(),
              UnorderedElementsAre(Pair("foo", "1"), Pair("bar", "1")));

  updateSubscriptionInterest({}, {"foo"});
  req = getNextRequestAckless();
  EXPECT_TRUE(req->resource_names_subscribe().empty());
  EXPECT_THAT(req->resource_names_unsubscribe(), UnorderedElementsAre("foo"));
  deliverSimpleDiscoveryResponse({}, {"foo"}, "d2");

  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("bar"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_THAT(req->initial_resource_versions(), UnorderedElementsAre(Pair("bar", "1")));
}

// Check if we keep foo resource in cache even if we lost interest in it. It could be a part of the
// wildcard subscription.
TEST_F(DeltaSubscriptionStateTestBlank, ResourceTransitionWithWildcardFromRequestedToAmbiguous) {
  // subscribe to foo and make sure we have it.
  updateSubscriptionInterest({WildcardStr, "foo", "bar"}, {});
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre(WildcardStr, "foo", "bar"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_TRUE(req->initial_resource_versions().empty());
  deliverSimpleDiscoveryResponse({{"foo", "1"}, {"bar", "1"}, {"wild1", "1"}}, {}, "d1");

  // ensure that foo is a part of resource versions
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre(WildcardStr, "foo", "bar"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_THAT(req->initial_resource_versions(),
              UnorderedElementsAre(Pair("foo", "1"), Pair("bar", "1"), Pair("wild1", "1")));

  // unsubscribe from foo just before the stream breaks, make sure we still send the foo initial
  // version
  updateSubscriptionInterest({}, {"foo"});
  req = getNextRequestAckless();
  EXPECT_TRUE(req->resource_names_subscribe().empty());
  EXPECT_THAT(req->resource_names_unsubscribe(), UnorderedElementsAre("foo"));
  // didn't receive a reply
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre(WildcardStr, "bar"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_THAT(req->initial_resource_versions(),
              UnorderedElementsAre(Pair("foo", "1"), Pair("bar", "1"), Pair("wild1", "1")));
}

// Check that foo and bar do not appear in initial versions after we lost interest. Foo won't
// appear, because we got a reply from server confirming dropping the resource. Bar won't appear
// because we never got a reply from server with a version of it.
TEST_F(DeltaSubscriptionStateTestBlank, ResourceTransitionWithWildcardFromRequestedToDropped) {
  // subscribe to foo and bar and make sure we have it.
  updateSubscriptionInterest({WildcardStr, "foo", "bar", "baz"}, {});
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(),
              UnorderedElementsAre(WildcardStr, "foo", "bar", "baz"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_TRUE(req->initial_resource_versions().empty());
  deliverSimpleDiscoveryResponse({{"foo", "1"}, {"baz", "1"}, {"wild1", "1"}}, {}, "d1");

  // ensure that foo is a part of resource versions, bar won't be, because we don't have its version
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(),
              UnorderedElementsAre(WildcardStr, "foo", "bar", "baz"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_THAT(req->initial_resource_versions(),
              UnorderedElementsAre(Pair("foo", "1"), Pair("baz", "1"), Pair("wild1", "1")));

  // unsubscribe from foo and bar, and receive an confirmation about dropping foo. Now neither will
  // appear in initial versions in the initial request after breaking the stream.
  updateSubscriptionInterest({}, {"foo", "bar"});
  req = getNextRequestAckless();
  EXPECT_TRUE(req->resource_names_subscribe().empty());
  EXPECT_THAT(req->resource_names_unsubscribe(), UnorderedElementsAre("foo", "bar"));
  deliverSimpleDiscoveryResponse({}, {"foo"}, "d2");
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre(WildcardStr, "baz"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_THAT(req->initial_resource_versions(),
              UnorderedElementsAre(Pair("baz", "1"), Pair("wild1", "1")));
}

// Check that we move the resource from wildcard subscription to requested without losing version
// information about it.
TEST_F(DeltaSubscriptionStateTestBlank, ResourceTransitionWithWildcardFromWildcardToRequested) {
  updateSubscriptionInterest({WildcardStr}, {});
  auto req = getNextRequestAckless();
  EXPECT_TRUE(req->resource_names_subscribe().empty());
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_TRUE(req->initial_resource_versions().empty());
  deliverSimpleDiscoveryResponse({{"foo", "1"}, {"wild1", "1"}}, {}, "d1");

  updateSubscriptionInterest({"foo"}, {});
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre(WildcardStr, "foo"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_THAT(req->initial_resource_versions(),
              UnorderedElementsAre(Pair("foo", "1"), Pair("wild1", "1")));
}

TEST_F(LegacyWildcardDeltaSubscriptionStateTestBlank,
       ResourceTransitionWithWildcardFromWildcardToRequested) {
  // The wildcard watch: with the flag off the mux passes no names to the state.
  updateSubscriptionInterest({}, {});
  auto req = getNextRequestAckless();
  EXPECT_TRUE(req->resource_names_subscribe().empty());
  deliverSimpleDiscoveryResponse({{"foo", "1"}, {"wild1", "1"}}, {}, "d1");

  updateSubscriptionInterest({"foo"}, {});
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre(WildcardStr, "foo"));
  EXPECT_THAT(req->initial_resource_versions(),
              UnorderedElementsAre(Pair("foo", "1"), Pair("wild1", "1")));
}

// Check that we move the ambiguous resource to requested without losing version information about
// it.
TEST_F(DeltaSubscriptionStateTestBlank, ResourceTransitionWithWildcardFromAmbiguousToRequested) {
  updateSubscriptionInterest({WildcardStr, "foo"}, {});
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre(WildcardStr, "foo"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_TRUE(req->initial_resource_versions().empty());
  deliverSimpleDiscoveryResponse({{"foo", "1"}, {"wild1", "1"}}, {}, "d1");

  // make foo ambiguous and request it again
  updateSubscriptionInterest({}, {"foo"});
  updateSubscriptionInterest({"foo"}, {});
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre(WildcardStr, "foo"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_THAT(req->initial_resource_versions(),
              UnorderedElementsAre(Pair("foo", "1"), Pair("wild1", "1")));
}

// Check if we correctly decide to send a legacy wildcard initial request.
TEST_F(DeltaSubscriptionStateTestBlank, LegacyWildcardInitialRequests) {
  updateSubscriptionInterest({WildcardStr}, {});
  auto req = getNextRequestAckless();
  EXPECT_TRUE(req->resource_names_subscribe().empty());
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  deliverSimpleDiscoveryResponse({{"wild1", "1"}}, {}, "d1");

  // unsubscribing from unknown resource should keep the legacy
  // wildcard mode
  updateSubscriptionInterest({}, {"unknown"});
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_TRUE(req->resource_names_subscribe().empty());
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());

  updateSubscriptionInterest({"foo"}, {});
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("foo"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  deliverSimpleDiscoveryResponse({{"foo", "1"}}, {}, "d1");
  updateSubscriptionInterest({}, {"foo"});
  req = getNextRequestAckless();
  EXPECT_TRUE(req->resource_names_subscribe().empty());
  EXPECT_THAT(req->resource_names_unsubscribe(), UnorderedElementsAre("foo"));
  deliverSimpleDiscoveryResponse({}, {"foo"}, "d1");

  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_TRUE(req->resource_names_subscribe().empty());
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
}

TEST_F(LegacyWildcardDeltaSubscriptionStateTestBlank, LegacyWildcardInitialRequests) {
  // The wildcard watch: with the flag off the mux passes no names to the state.
  updateSubscriptionInterest({}, {});
  auto req = getNextRequestAckless();
  EXPECT_TRUE(req->resource_names_subscribe().empty());
  deliverSimpleDiscoveryResponse({{"wild1", "1"}}, {}, "d1");

  updateSubscriptionInterest({}, {"unknown"});
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_TRUE(req->resource_names_subscribe().empty());
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());

  updateSubscriptionInterest({"foo"}, {});
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("foo"));
  deliverSimpleDiscoveryResponse({{"foo", "1"}}, {}, "d1");
  updateSubscriptionInterest({}, {"foo"});
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_unsubscribe(), UnorderedElementsAre("foo"));
  deliverSimpleDiscoveryResponse({}, {"foo"}, "d1");

  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_TRUE(req->resource_names_subscribe().empty());
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
}

TEST_F(DeltaSubscriptionStateTestBlank, WildcardAndNameBeforeFirstRequestNamesWildcard) {
  updateSubscriptionInterest({WildcardStr}, {});
  updateSubscriptionInterest({"foo"}, {});
  // The wildcard can't be sent in the legacy form next to a name, so it is named.
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre(WildcardStr, "foo"));
  deliverSimpleDiscoveryResponse({{"foo", "1"}, {"wild1", "1"}}, {}, "d1");

  updateSubscriptionInterest({}, {"foo"});
  req = getNextRequestAckless();
  EXPECT_TRUE(req->resource_names_subscribe().empty());
  EXPECT_THAT(req->resource_names_unsubscribe(), UnorderedElementsAre("foo"));

  // Back to only the wildcard, so the reconnect uses the legacy form again.
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_TRUE(req->resource_names_subscribe().empty());
  EXPECT_THAT(req->initial_resource_versions(),
              UnorderedElementsAre(Pair("foo", "1"), Pair("wild1", "1")));
}

TEST_F(LegacyWildcardDeltaSubscriptionStateTestBlank,
       WildcardAndNameBeforeFirstRequestLosesWildcard) {
  // The wildcard watch: with the flag off the mux passes no names to the state.
  updateSubscriptionInterest({}, {});
  updateSubscriptionInterest({"foo"}, {});
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("foo"));
}

TEST_F(DeltaSubscriptionStateTestBlank, UnsubscribingLastNameBeforeFirstRequestSendsNothing) {
  updateSubscriptionInterest({"foo"}, {});
  getNextRequestAckless();
  markStreamFresh(true);
  updateSubscriptionInterest({}, {"foo"});
  // An empty first request would be read as the legacy wildcard.
  EXPECT_FALSE(subscriptionUpdatePending());
}

TEST_F(LegacyWildcardDeltaSubscriptionStateTestBlank,
       UnsubscribingLastNameBeforeFirstRequestSendsLegacyWildcard) {
  updateSubscriptionInterest({"foo"}, {});
  getNextRequestAckless();
  markStreamFresh(true);
  updateSubscriptionInterest({}, {"foo"});
  EXPECT_TRUE(subscriptionUpdatePending());
}

// Validate that the resources versions are updated and sent upon reconnection.
// Regression test of: https://github.com/envoyproxy/envoy/issues/20699
TEST_F(DeltaSubscriptionStateTestBlank, ReconnectResourcesVersions) {
  // Subscribe to foo and bar.
  updateSubscriptionInterest({WildcardStr, "foo", "bar"}, {});
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre(WildcardStr, "foo", "bar"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_TRUE(req->initial_resource_versions().empty());
  // Deliver foo, bar, and a wild with version 1.
  deliverSimpleDiscoveryResponse({{"foo", "1"}, {"bar", "1"}, {"wild", "1"}}, {}, "d1");

  // Update the versions of foo and wild to 2.
  deliverSimpleDiscoveryResponse({{"foo", "2"}, {"wild", "2"}}, {}, "d2");

  // Reconnect, and end validate the initial resources versions.
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre(WildcardStr, "foo", "bar"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_THAT(req->initial_resource_versions(),
              UnorderedElementsAre(Pair("foo", "2"), Pair("bar", "1"), Pair("wild", "2")));
}

// Validates that if the reconnection notes that it should not send initial resource version,
// then that field isn't populated.
TEST_F(DeltaSubscriptionStateTestBlank, ReconnectAvoidResourcesVersions) {
  // Subscribe to foo and bar.
  updateSubscriptionInterest({WildcardStr, "foo", "bar"}, {});
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre(WildcardStr, "foo", "bar"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_TRUE(req->initial_resource_versions().empty());
  // Deliver foo, bar, and a wild with version 1.
  deliverSimpleDiscoveryResponse({{"foo", "1"}, {"bar", "1"}, {"wild", "1"}}, {}, "d1");

  // Update the versions of foo and wild to 2.
  deliverSimpleDiscoveryResponse({{"foo", "2"}, {"wild", "2"}}, {}, "d2");

  // Reconnect, and end validate the initial resources versions.
  markStreamFresh(false);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre(WildcardStr, "foo", "bar"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_TRUE(req->initial_resource_versions().empty());
}

// Check that ambiguous resources may also receive a heartbeat message.
TEST_F(DeltaSubscriptionStateTestBlank, AmbiguousResourceTTL) {
  Event::SimulatedTimeSystem time_system;
  time_system.setSystemTime(std::chrono::milliseconds(0));

  auto create_resource_with_ttl = [](absl::string_view name, absl::string_view version,
                                     std::optional<std::chrono::seconds> ttl_s,
                                     bool include_resource) {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources;
    auto* resource = added_resources.Add();
    resource->set_name(std::string(name));
    resource->set_version(std::string(version));

    if (include_resource) {
      resource->mutable_resource();
    }

    if (ttl_s) {
      Protobuf::Duration ttl;
      ttl.set_seconds(ttl_s->count());
      resource->mutable_ttl()->CopyFrom(ttl);
    }

    return added_resources;
  };

  updateSubscriptionInterest({WildcardStr, "foo"}, {});
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre(WildcardStr, "foo"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  {
    EXPECT_CALL(*ttl_timer_, enabled());
    EXPECT_CALL(*ttl_timer_, enableTimer(std::chrono::milliseconds(1000), _));
    deliverDiscoveryResponse(create_resource_with_ttl("foo", "1", std::chrono::seconds(1), true),
                             {}, "debug1", "nonce1");
  }

  // make foo ambiguous
  updateSubscriptionInterest({}, {"foo"});
  req = getNextRequestAckless();
  EXPECT_TRUE(req->resource_names_subscribe().empty());
  EXPECT_THAT(req->resource_names_unsubscribe(), UnorderedElementsAre("foo"));
  {
    // Refresh the TTL with a heartbeat. The resource should not be passed to the update callbacks.
    EXPECT_CALL(*ttl_timer_, enabled());
    deliverDiscoveryResponse(create_resource_with_ttl("foo", "1", std::chrono::seconds(1), false),
                             {}, "debug1", "nonce1", true, 0);
  }

  EXPECT_CALL(callbacks_, onConfigUpdate(_, _, _));
  EXPECT_CALL(*ttl_timer_, disableTimer());
  time_system.setSystemTime(std::chrono::seconds(2));

  // Invoke the TTL.
  ttl_timer_->invokeCallback();
}

TEST_F(DeltaSubscriptionStateTestBlank, UnsubscribingWildcardDropsTtlsOfWildcardResources) {
  Event::SimulatedTimeSystem time_system;
  time_system.setSystemTime(std::chrono::milliseconds(0));

  updateSubscriptionInterest({WildcardStr, "bar"}, {});
  getNextRequestAckless();
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> resources;
  const std::vector<std::pair<std::string, int64_t>> ttls = {{"wild1", 1}, {"bar", 2}};
  for (const auto& [name, ttl_s] : ttls) {
    auto* resource = resources.Add();
    resource->set_name(name);
    resource->set_version("1");
    resource->mutable_resource();
    resource->mutable_ttl()->set_seconds(ttl_s);
  }
  {
    EXPECT_CALL(*ttl_timer_, enabled());
    EXPECT_CALL(*ttl_timer_, enableTimer(std::chrono::milliseconds(1000), _));
    deliverDiscoveryResponse(resources, {}, "debug1", "nonce1");
  }

  // Only the TTL of bar is left.
  EXPECT_CALL(*ttl_timer_, enabled());
  EXPECT_CALL(*ttl_timer_, enableTimer(std::chrono::milliseconds(2000), _));
  updateSubscriptionInterest({}, {WildcardStr});
  getNextRequestAckless();
  updateSubscriptionInterest({WildcardStr}, {});
  getNextRequestAckless();

  // wild1 doesn't expire, so a new wildcard watch doesn't get an empty update.
  EXPECT_CALL(callbacks_, onConfigUpdate(_, _, _))
      .WillOnce([](const auto& added, const auto& removed, const auto&) {
        EXPECT_TRUE(added.empty());
        EXPECT_THAT(removed, testing::ElementsAre("bar"));
      });
  EXPECT_CALL(*ttl_timer_, disableTimer());
  time_system.setSystemTime(std::chrono::seconds(2));
  ttl_timer_->invokeCallback();
}

// Checks that we ignore resources that we haven't asked for.
TEST_F(DeltaSubscriptionStateTestBlank, IgnoreSuperfluousResources) {
  updateSubscriptionInterest({"foo", "bar"}, {});
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("foo", "bar"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_TRUE(req->initial_resource_versions().empty());
  deliverSimpleDiscoveryResponse({{"foo", "1"}, {"bar", "1"}, {"did-not-want", "1"}, {"spam", "1"}},
                                 {}, "d1");

  // Force a reconnection and resending of the "initial" message. If the initial_resource_versions
  // in the message contains resources like did-not-want or spam, we haven't ignored that as we
  // should.
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("foo", "bar"));
  EXPECT_TRUE(req->resource_names_unsubscribe().empty());
  EXPECT_THAT(req->initial_resource_versions(),
              UnorderedElementsAre(Pair("foo", "1"), Pair("bar", "1")));
}

class AliasDeltaSubscriptionStateTest : public DeltaSubscriptionStateTestBlank {
protected:
  struct Added {
    std::string name_;
    std::string version_;
    std::vector<std::string> aliases_;
    bool has_resource_{true};
    std::optional<int64_t> ttl_s_{};
  };

  static Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource>
  resources(const std::vector<Added>& added) {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> ret;
    for (const auto& a : added) {
      auto* resource = ret.Add();
      resource->set_name(a.name_);
      resource->set_version(a.version_);
      for (const auto& alias : a.aliases_) {
        resource->add_aliases(alias);
      }
      if (a.has_resource_) {
        resource->mutable_resource();
      }
      if (a.ttl_s_.has_value()) {
        resource->mutable_ttl()->set_seconds(*a.ttl_s_);
      }
    }
    return ret;
  }

  // Delivers resources without TTLs.
  void deliver(const std::vector<Added>& added, const std::vector<std::string>& removed = {}) {
    EXPECT_CALL(*ttl_timer_, disableTimer());
    deliverDiscoveryResponse(resources(added), populateRepeatedString(removed), "d");
  }

  // Delivers resources without TTLs, and expects the removed names passed on.
  void deliverExpectingRemoved(const std::vector<Added>& added,
                               const std::vector<std::string>& removed,
                               const std::vector<std::string>& expected_removed) {
    EXPECT_CALL(*ttl_timer_, disableTimer());
    envoy::service::discovery::v3::DeltaDiscoveryResponse message;
    *message.mutable_resources() = resources(added);
    *message.mutable_removed_resources() = populateRepeatedString(removed);
    message.set_system_version_info("d");
    EXPECT_CALL(callbacks_, onConfigUpdate(_, _, _))
        .WillOnce([expected_removed](const auto&, const auto& got_removed, const auto&) {
          EXPECT_THAT(got_removed, testing::ElementsAreArray(expected_removed));
        });
    EXPECT_EQ(Grpc::Status::WellKnownGrpcStatus::Ok, handleResponse(message).error_detail_.code());
  }

  // The initial_resource_versions sent on a new stream.
  Protobuf::Map<std::string, std::string> initialVersionsAfterReconnect() {
    markStreamFresh(true);
    return getNextRequestAckless()->initial_resource_versions();
  }
};

TEST_F(AliasDeltaSubscriptionStateTest, ResourceAnsweringRequestedAliasKeepsVersion) {
  updateSubscriptionInterest({"alias"}, {});
  getNextRequestAckless();
  deliver({{"canonical", "1", {"alias"}}, {"unrelated", "1", {"other_alias"}}});

  markStreamFresh(true);
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("alias"));
  EXPECT_THAT(req->initial_resource_versions(), UnorderedElementsAre(Pair("canonical", "1")));
}

TEST_F(AliasDeltaSubscriptionStateTest, UpdateWithoutAliasesKeepsVersion) {
  updateSubscriptionInterest({"alias"}, {});
  getNextRequestAckless();
  deliver({{"canonical", "1", {"alias"}}});
  deliver({{"canonical", "2", {}}});
  EXPECT_THAT(initialVersionsAfterReconnect(), UnorderedElementsAre(Pair("canonical", "2")));
}

TEST_F(AliasDeltaSubscriptionStateTest, RemovedAliasAnsweredResourceIsDropped) {
  updateSubscriptionInterest({"alias"}, {});
  getNextRequestAckless();
  deliver({{"canonical", "1", {"alias"}}});
  deliver({}, {"canonical"});
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());

  // It is not tracked anymore, so an update without aliases is ignored.
  deliver({{"canonical", "2", {}}});
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());
}

TEST_F(AliasDeltaSubscriptionStateTest, UnresolvedAliasIsNotTracked) {
  updateSubscriptionInterest({"alias"}, {});
  getNextRequestAckless();
  deliver({{"not_found", "1", {"alias"}, /*has_resource=*/false}});
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());
}

TEST_F(AliasDeltaSubscriptionStateTest, UnsubscribingAliasDropsResourceAndTtl) {
  Event::SimulatedTimeSystem time_system;
  time_system.setSystemTime(std::chrono::milliseconds(0));
  updateSubscriptionInterest({"alias", "other"}, {});
  getNextRequestAckless();
  {
    EXPECT_CALL(*ttl_timer_, enabled());
    EXPECT_CALL(*ttl_timer_, enableTimer(std::chrono::milliseconds(1000), _));
    deliverDiscoveryResponse(resources({{"canonical", "1", {"alias"}, true, 1}}), {}, "d1",
                             "nonce1");
  }

  EXPECT_CALL(*ttl_timer_, disableTimer());
  updateSubscriptionInterest({}, {"alias"});
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());
}

TEST_F(AliasDeltaSubscriptionStateTest, ResourceKeptUntilLastAliasIsUnsubscribed) {
  updateSubscriptionInterest({"alias1", "alias2", "other"}, {});
  getNextRequestAckless();
  deliver({{"canonical", "1", {"alias1"}}});
  // The second alias arrives on a later update.
  deliver({{"canonical", "2", {"alias2"}}});

  updateSubscriptionInterest({}, {"alias1"});
  EXPECT_THAT(initialVersionsAfterReconnect(), UnorderedElementsAre(Pair("canonical", "2")));

  EXPECT_CALL(*ttl_timer_, disableTimer());
  updateSubscriptionInterest({}, {"alias2"});
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());
}

TEST_F(AliasDeltaSubscriptionStateTest, UnsubscribingWildcardKeepsAliasAnsweredResourceAndTtl) {
  Event::SimulatedTimeSystem time_system;
  time_system.setSystemTime(std::chrono::milliseconds(0));
  updateSubscriptionInterest({WildcardStr, "alias"}, {});
  getNextRequestAckless();
  {
    EXPECT_CALL(*ttl_timer_, enabled());
    EXPECT_CALL(*ttl_timer_, enableTimer(std::chrono::milliseconds(1000), _));
    deliverDiscoveryResponse(
        resources({{"canonical", "1", {"alias"}, true, 1}, {"wild1", "1", {}}}), {}, "d1",
        "nonce1");
  }

  EXPECT_CALL(*ttl_timer_, enabled());
  updateSubscriptionInterest({}, {WildcardStr});
  EXPECT_THAT(initialVersionsAfterReconnect(), UnorderedElementsAre(Pair("canonical", "1")));

  // The TTL is still running.
  EXPECT_CALL(callbacks_, onConfigUpdate(_, _, _))
      .WillOnce([](const auto& added, const auto& removed, const auto&) {
        EXPECT_TRUE(added.empty());
        EXPECT_THAT(removed, testing::ElementsAre("canonical"));
      });
  EXPECT_CALL(*ttl_timer_, disableTimer());
  time_system.setSystemTime(std::chrono::seconds(2));
  ttl_timer_->invokeCallback();
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());
}

TEST_F(AliasDeltaSubscriptionStateTest, UnsubscribingAliasWithWildcardMakesResourceAmbiguous) {
  updateSubscriptionInterest({WildcardStr, "alias"}, {});
  getNextRequestAckless();
  deliver({{"canonical", "1", {"alias"}}});

  // It could also come from the wildcard subscription.
  updateSubscriptionInterest({}, {"alias"});
  EXPECT_THAT(initialVersionsAfterReconnect(), UnorderedElementsAre(Pair("canonical", "1")));

  EXPECT_CALL(*ttl_timer_, disableTimer());
  updateSubscriptionInterest({}, {WildcardStr});
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());
}

TEST_F(AliasDeltaSubscriptionStateTest, UnsubscribingWildcardAndAliasTogetherDropsResource) {
  Event::SimulatedTimeSystem time_system;
  time_system.setSystemTime(std::chrono::milliseconds(0));
  updateSubscriptionInterest({WildcardStr, "alias"}, {});
  getNextRequestAckless();
  {
    EXPECT_CALL(*ttl_timer_, enabled());
    EXPECT_CALL(*ttl_timer_, enableTimer(std::chrono::milliseconds(1000), _));
    deliverDiscoveryResponse(resources({{"canonical", "1", {"alias"}, true, 1}}), {}, "d1",
                             "nonce1");
  }

  // The wildcard pass keeps the TTL of the alias-answered resource, then the alias pass drops it.
  EXPECT_CALL(*ttl_timer_, enabled());
  EXPECT_CALL(*ttl_timer_, disableTimer());
  updateSubscriptionInterest({}, {WildcardStr, "alias"});
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());

  // Nothing is left behind as ambiguous either.
  updateSubscriptionInterest({WildcardStr}, {});
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());
}

TEST_F(AliasDeltaSubscriptionStateTest, RequestingCanonicalNameKeepsVersion) {
  updateSubscriptionInterest({"alias"}, {});
  getNextRequestAckless();
  deliver({{"canonical", "1", {"alias"}}});

  updateSubscriptionInterest({"canonical"}, {});
  markStreamFresh(true);
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("alias", "canonical"));
  EXPECT_THAT(req->initial_resource_versions(), UnorderedElementsAre(Pair("canonical", "1")));

  deliver({{"canonical", "2", {"alias"}}});
  EXPECT_THAT(initialVersionsAfterReconnect(), UnorderedElementsAre(Pair("canonical", "2")));

  // Requested by its own name, it no longer depends on the alias.
  updateSubscriptionInterest({}, {"alias"});
  EXPECT_THAT(initialVersionsAfterReconnect(), UnorderedElementsAre(Pair("canonical", "2")));
}

TEST_F(AliasDeltaSubscriptionStateTest, HeartbeatAndTtlOfAliasAnsweredResource) {
  Event::SimulatedTimeSystem time_system;
  time_system.setSystemTime(std::chrono::milliseconds(0));
  updateSubscriptionInterest({"alias"}, {});
  getNextRequestAckless();
  {
    EXPECT_CALL(*ttl_timer_, enabled());
    EXPECT_CALL(*ttl_timer_, enableTimer(std::chrono::milliseconds(1000), _));
    deliverDiscoveryResponse(resources({{"canonical", "1", {"alias"}, true, 1}}), {}, "d1",
                             "nonce1");
  }
  {
    // A heartbeat for the canonical name refreshes the TTL and is not passed on.
    EXPECT_CALL(*ttl_timer_, enabled());
    deliverDiscoveryResponse(resources({{"canonical", "1", {}, false, 1}}), {}, "d2", "nonce2",
                             true, 0);
  }

  EXPECT_CALL(callbacks_, onConfigUpdate(_, _, _))
      .WillOnce([](const auto& added, const auto& removed, const auto&) {
        EXPECT_TRUE(added.empty());
        EXPECT_THAT(removed, testing::ElementsAre("canonical"));
      });
  EXPECT_CALL(*ttl_timer_, disableTimer());
  time_system.setSystemTime(std::chrono::seconds(2));
  ttl_timer_->invokeCallback();
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());
}

TEST_F(AliasDeltaSubscriptionStateTest, UnsubscribingPromotedCanonicalKeepsItForAlias) {
  updateSubscriptionInterest({"alias"}, {});
  getNextRequestAckless();
  deliver({{"canonical", "1", {"alias"}}});
  updateSubscriptionInterest({"canonical"}, {});
  getNextRequestAckless();

  // "alias" is still requested, and the server won't send the resource again for it.
  updateSubscriptionInterest({}, {"canonical"});
  EXPECT_THAT(initialVersionsAfterReconnect(), UnorderedElementsAre(Pair("canonical", "1")));

  EXPECT_CALL(*ttl_timer_, disableTimer());
  updateSubscriptionInterest({}, {"alias"});
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());
}

TEST_F(AliasDeltaSubscriptionStateTest, MultiGlobAliasedResourceIsSentOnceOnReconnect) {
  updateSubscriptionInterest({"ns1/*", "ns2/*"}, {});
  getNextRequestAckless();
  deliver({{"flat", "1", {"ns1/a", "ns2/b"}}, {"unrelated", "1", {"ns3/c"}}});
  // Two recorded keys, but a single alias_resource_state_ entry; ns3/* is not subscribed.
  EXPECT_THAT(initialVersionsAfterReconnect(), UnorderedElementsAre(Pair("flat", "1")));
}

TEST_F(AliasDeltaSubscriptionStateTest, UpdateAndHeartbeatWithoutAliasesKeepGlobAliasedVersion) {
  updateSubscriptionInterest({"ns1/*"}, {});
  getNextRequestAckless();
  deliver({{"flat", "1", {"ns1/a"}}});
  deliver({{"flat", "2", {}}});
  EXPECT_THAT(initialVersionsAfterReconnect(), UnorderedElementsAre(Pair("flat", "2")));

  // A heartbeat is matched against alias_resource_state_ and keeps the version.
  EXPECT_CALL(*ttl_timer_, disableTimer());
  deliverDiscoveryResponse(resources({{"flat", "2", {}, /*has_resource=*/false}}), {}, "d",
                           std::nullopt, true, 0);
  EXPECT_THAT(initialVersionsAfterReconnect(), UnorderedElementsAre(Pair("flat", "2")));
}

TEST_F(AliasDeltaSubscriptionStateTest, TtlExpiryRemovesGlobAliasedResource) {
  Event::SimulatedTimeSystem time_system;
  time_system.setSystemTime(std::chrono::milliseconds(0));
  updateSubscriptionInterest({"ns1/*"}, {});
  getNextRequestAckless();
  {
    EXPECT_CALL(*ttl_timer_, enabled());
    EXPECT_CALL(*ttl_timer_, enableTimer(std::chrono::milliseconds(1000), _));
    deliverDiscoveryResponse(resources({{"flat", "1", {"ns1/a"}, true, 1}}), {}, "d1", "nonce1");
  }

  EXPECT_CALL(callbacks_, onConfigUpdate(_, _, _))
      .WillOnce([](const auto& added, const auto& removed, const auto&) {
        EXPECT_TRUE(added.empty());
        EXPECT_THAT(removed, testing::ElementsAre("flat"));
      });
  EXPECT_CALL(*ttl_timer_, disableTimer());
  time_system.setSystemTime(std::chrono::seconds(2));
  ttl_timer_->invokeCallback();
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());
}

TEST_F(AliasDeltaSubscriptionStateTest, CanonicalRemovalDropsGlobAliasedResource) {
  updateSubscriptionInterest({"ns1/*", "ns2/*"}, {});
  getNextRequestAckless();
  deliver({{"flat", "1", {"ns1/a", "ns2/b"}}});
  deliver({}, {"flat"});
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());

  // The aliases are gone with the resource, so an update without aliases is ignored.
  deliver({{"flat", "2", {}}});
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());
}

TEST_F(AliasDeltaSubscriptionStateTest, EmptiedGlobDoesNotDropFlatAliasedResource) {
  updateSubscriptionInterest({"ns1/*"}, {});
  getNextRequestAckless();
  deliver({{"flat", "1", {"ns1/a"}}});

  // "<prefix>/*" in removed_resources does not implicitly remove flat-named resources held through
  // a glob-covered alias; the server removes them by their canonical name.
  deliverExpectingRemoved({}, {"ns1/*"}, {"ns1/*"});
  EXPECT_THAT(initialVersionsAfterReconnect(), UnorderedElementsAre(Pair("flat", "1")));

  // Removing by canonical name drops it and its aliases.
  deliver({}, {"flat"});
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());
}

TEST_F(AliasDeltaSubscriptionStateTest, UnsubscribingExactAliasKeepsGlobCoveredResourceAndTtl) {
  Event::SimulatedTimeSystem time_system;
  time_system.setSystemTime(std::chrono::milliseconds(0));
  updateSubscriptionInterest({"ns1/*", "ns1/a"}, {});
  getNextRequestAckless();
  {
    EXPECT_CALL(*ttl_timer_, enabled());
    EXPECT_CALL(*ttl_timer_, enableTimer(std::chrono::milliseconds(1000), _));
    deliverDiscoveryResponse(resources({{"flat", "1", {"ns1/a"}, true, 1}}), {}, "d1", "nonce1");
  }

  // ns1/* still covers ns1/a, so neither the version nor the TTL is touched.
  updateSubscriptionInterest({}, {"ns1/a"});
  EXPECT_THAT(initialVersionsAfterReconnect(), UnorderedElementsAre(Pair("flat", "1")));

  EXPECT_CALL(callbacks_, onConfigUpdate(_, _, _))
      .WillOnce([](const auto& added, const auto& removed, const auto&) {
        EXPECT_TRUE(added.empty());
        EXPECT_THAT(removed, testing::ElementsAre("flat"));
      });
  EXPECT_CALL(*ttl_timer_, disableTimer());
  time_system.setSystemTime(std::chrono::seconds(2));
  ttl_timer_->invokeCallback();
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());
}

TEST_F(AliasDeltaSubscriptionStateTest, UnsubscribingExactAliasThenGlobDropsResource) {
  updateSubscriptionInterest({"ns1/*", "ns1/a"}, {});
  getNextRequestAckless();
  deliver({{"flat", "1", {"ns1/a"}}});

  updateSubscriptionInterest({}, {"ns1/a"});
  EXPECT_THAT(initialVersionsAfterReconnect(), UnorderedElementsAre(Pair("flat", "1")));

  EXPECT_CALL(*ttl_timer_, disableTimer());
  updateSubscriptionInterest({}, {"ns1/*"});
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());
}

TEST_F(AliasDeltaSubscriptionStateTest, UnsubscribingGlobThenExactAliasDropsResource) {
  updateSubscriptionInterest({"ns1/*", "ns1/a"}, {});
  getNextRequestAckless();
  deliver({{"flat", "1", {"ns1/a"}}});

  // ns1/a is still requested by its name.
  EXPECT_CALL(*ttl_timer_, disableTimer());
  updateSubscriptionInterest({}, {"ns1/*"});
  EXPECT_THAT(initialVersionsAfterReconnect(), UnorderedElementsAre(Pair("flat", "1")));

  EXPECT_CALL(*ttl_timer_, disableTimer());
  updateSubscriptionInterest({}, {"ns1/a"});
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());
}

TEST_F(AliasDeltaSubscriptionStateTest, GlobAliasIsRejected) {
  updateSubscriptionInterest({"ns1/*"}, {});
  getNextRequestAckless();
  for (const std::string alias : {"ns1/*", "/*"}) {
    UpdateAck ack = deliverDiscoveryResponse(resources({{"flat", "1", {alias}}}), {}, "d1",
                                             std::nullopt, false);
    EXPECT_EQ(fmt::format("alias {} of resource flat ending in '/*' is a glob collection, not a "
                          "resource",
                          alias),
              ack.error_detail_.message());
  }
  EXPECT_TRUE(initialVersionsAfterReconnect().empty());
}

class DeltaSubscriptionStateTestWithResources : public DeltaSubscriptionStateTestBase {
protected:
  DeltaSubscriptionStateTestWithResources(
      const std::string& type_url,
      const absl::flat_hash_set<std::string> initial_resources = {"name1", "name2", "name3"},
      bool explicit_wildcard_interest = true)
      : DeltaSubscriptionStateTestBase(type_url, explicit_wildcard_interest) {
    updateSubscriptionInterest(initial_resources, {});
    auto cur_request = getNextRequestAckless();
    if (initial_resources.empty() ||
        initial_resources == absl::flat_hash_set<std::string>{WildcardStr}) {
      // A lone wildcard is sent in the legacy form.
      EXPECT_TRUE(cur_request->resource_names_subscribe().empty());
    } else {
      EXPECT_THAT(cur_request->resource_names_subscribe(),
                  UnorderedElementsAreArray(initial_resources.cbegin(), initial_resources.cend()));
    }
  }
};

// The parameter is whether the owner passes a wildcard watch as "*" (the unified mux) or as no
// names (the legacy delta mux).
class DeltaSubscriptionStateTest : public DeltaSubscriptionStateTestWithResources,
                                   public testing::WithParamInterface<bool> {
public:
  DeltaSubscriptionStateTest()
      : DeltaSubscriptionStateTestWithResources(TypeUrl, {"name1", "name2", "name3"},
                                                /*explicit_wildcard_interest=*/GetParam()) {}
};

INSTANTIATE_TEST_SUITE_P(ExplicitOrLegacyWildcard, DeltaSubscriptionStateTest, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "ExplicitWildcard" : "LegacyWildcard";
                         });

// Delta subscription state of a wildcard subscription request. The parameter is whether the owner
// passes the wildcard watch as "*" (the unified mux) or as no names (the legacy delta mux); the
// requests are the same either way.
class WildcardDeltaSubscriptionStateTest : public DeltaSubscriptionStateTestWithResources,
                                           public testing::WithParamInterface<bool> {
public:
  WildcardDeltaSubscriptionStateTest()
      : DeltaSubscriptionStateTestWithResources(TypeUrl,
                                                GetParam()
                                                    ? absl::flat_hash_set<std::string>{WildcardStr}
                                                    : absl::flat_hash_set<std::string>{},
                                                /*explicit_wildcard_interest=*/GetParam()) {}
};

INSTANTIATE_TEST_SUITE_P(ExplicitOrLegacyWildcard, WildcardDeltaSubscriptionStateTest,
                         testing::Bool(), [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "ExplicitWildcard" : "LegacyWildcard";
                         });

// Basic gaining/losing interest in resources should lead to subscription updates.
TEST_P(DeltaSubscriptionStateTest, SubscribeAndUnsubscribe) {
  {
    updateSubscriptionInterest({"name4"}, {"name1"});
    auto cur_request = getNextRequestAckless();
    EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre("name4"));
    EXPECT_THAT(cur_request->resource_names_unsubscribe(), UnorderedElementsAre("name1"));
  }
  {
    updateSubscriptionInterest({"name1"}, {"name3", "name4"});
    auto cur_request = getNextRequestAckless();
    EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre("name1"));
    EXPECT_THAT(cur_request->resource_names_unsubscribe(), UnorderedElementsAre("name3", "name4"));
  }
}

// Resources has no subscriptions should not be tracked.
TEST_P(DeltaSubscriptionStateTest, NewPushDoesntAddUntrackedResources) {
  { // Add "name4", "name5", "name6" and remove "name1", "name2", "name3".
    updateSubscriptionInterest({"name4", "name5", "name6"}, {"name1", "name2", "name3"});
    auto cur_request = getNextRequestAckless();
    EXPECT_THAT(cur_request->resource_names_subscribe(),
                UnorderedElementsAre("name4", "name5", "name6"));
    EXPECT_THAT(cur_request->resource_names_unsubscribe(),
                UnorderedElementsAre("name1", "name2", "name3"));
  }
  {
    // On Reconnection, only "name4", "name5", "name6" are sent.
    markStreamFresh(true);
    auto cur_request = getNextRequestAckless();
    EXPECT_THAT(cur_request->resource_names_subscribe(),
                UnorderedElementsAre("name4", "name5", "name6"));
    EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
    EXPECT_TRUE(cur_request->initial_resource_versions().empty());
  }
  // The xDS server's first response includes removed items name1 and 2, and a
  // completely unrelated resource "bluhbluh".
  {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources =
        populateRepeatedResource({{"name1", "version1A"},
                                  {"bluhbluh", "bluh"},
                                  {"name6", "version6A"},
                                  {"name2", "version2A"}});
    EXPECT_CALL(*ttl_timer_, disableTimer());
    UpdateAck ack = deliverDiscoveryResponse(added_resources, {}, "debug1", "nonce1");
    EXPECT_EQ("nonce1", ack.nonce_);
    EXPECT_EQ(Grpc::Status::WellKnownGrpcStatus::Ok, ack.error_detail_.code());
  }
  { // Simulate a stream reconnection, just to see the current resource_state_.
    markStreamFresh(true);
    auto cur_request = getNextRequestAckless();
    EXPECT_THAT(cur_request->resource_names_subscribe(),
                UnorderedElementsAre("name4", "name5", "name6"));
    EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
    EXPECT_THAT(cur_request->initial_resource_versions(),
                UnorderedElementsAre(Pair("name6", "version6A")));
  }
}

// Delta xDS reliably queues up and sends all discovery requests, even in situations where it isn't
// strictly necessary. E.g.: if you subscribe but then unsubscribe to a given resource, all before a
// request was able to be sent, two requests will be sent. The following tests demonstrate this.
//
// If Envoy decided it wasn't interested in a resource and then (before a request was sent) decided
// it was again, for all we know, it dropped that resource in between and needs to retrieve it
// again. So, we *should* send a request "re-"subscribing. This means that the server needs to
// interpret the resource_names_subscribe field as "send these resources even if you think Envoy
// already has them".
TEST_P(DeltaSubscriptionStateTest, RemoveThenAdd) {
  updateSubscriptionInterest({}, {"name3"});
  updateSubscriptionInterest({"name3"}, {});
  auto cur_request = getNextRequestAckless();
  EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre("name3"));
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
}

// Due to how our implementation provides the required behavior tested in RemoveThenAdd, the
// add-then-remove case *also* causes the resource to be referred to in the request (as an
// unsubscribe).
// Unlike the remove-then-add case, this one really is unnecessary, and ideally we would have
// the request simply not include any mention of the resource. Oh well.
// This test is just here to illustrate that this behavior exists, not to enforce that it
// should be like this. What *is* important: the server must happily and cleanly ignore
// "unsubscribe from [resource name I have never before referred to]" requests.
TEST_P(DeltaSubscriptionStateTest, AddThenRemove) {
  updateSubscriptionInterest({"name4"}, {});
  updateSubscriptionInterest({}, {"name4"});
  auto cur_request = getNextRequestAckless();
  EXPECT_TRUE(cur_request->resource_names_subscribe().empty());
  EXPECT_THAT(cur_request->resource_names_unsubscribe(), UnorderedElementsAre("name4"));
}

// add/remove/add == add.
TEST_P(DeltaSubscriptionStateTest, AddRemoveAdd) {
  updateSubscriptionInterest({"name4"}, {});
  updateSubscriptionInterest({}, {"name4"});
  updateSubscriptionInterest({"name4"}, {});
  auto cur_request = getNextRequestAckless();
  EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre("name4"));
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
}

// remove/add/remove == remove.
TEST_P(DeltaSubscriptionStateTest, RemoveAddRemove) {
  updateSubscriptionInterest({}, {"name3"});
  updateSubscriptionInterest({"name3"}, {});
  updateSubscriptionInterest({}, {"name3"});
  auto cur_request = getNextRequestAckless();
  EXPECT_TRUE(cur_request->resource_names_subscribe().empty());
  EXPECT_THAT(cur_request->resource_names_unsubscribe(), UnorderedElementsAre("name3"));
}

// Starts with 1,2,3. 4 is added/removed/added. In those same updates, 1,2,3 are
// removed/added/removed. End result should be 4 added and 1,2,3 removed.
TEST_P(DeltaSubscriptionStateTest, BothAddAndRemove) {
  updateSubscriptionInterest({"name4"}, {"name1", "name2", "name3"});
  updateSubscriptionInterest({"name1", "name2", "name3"}, {"name4"});
  updateSubscriptionInterest({"name4"}, {"name1", "name2", "name3"});
  auto cur_request = getNextRequestAckless();
  EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre("name4"));
  EXPECT_THAT(cur_request->resource_names_unsubscribe(),
              UnorderedElementsAre("name1", "name2", "name3"));
}

TEST_P(DeltaSubscriptionStateTest, CumulativeUpdates) {
  updateSubscriptionInterest({"name4"}, {});
  updateSubscriptionInterest({"name5"}, {});
  auto cur_request = getNextRequestAckless();
  EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre("name4", "name5"));
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
}

// Verifies that a sequence of good and bad responses from the server all get the appropriate
// ACKs/NACKs from Envoy.
TEST_P(DeltaSubscriptionStateTest, AckGenerated) {
  // The xDS server's first response includes items for name1 and 2, but not 3.
  {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources =
        populateRepeatedResource({{"name1", "version1A"}, {"name2", "version2A"}});
    EXPECT_CALL(*ttl_timer_, disableTimer());
    UpdateAck ack = deliverDiscoveryResponse(added_resources, {}, "debug1", "nonce1");
    EXPECT_EQ("nonce1", ack.nonce_);
    EXPECT_EQ(Grpc::Status::WellKnownGrpcStatus::Ok, ack.error_detail_.code());
  }
  // The next response updates 1 and 2, and adds 3.
  {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources =
        populateRepeatedResource(
            {{"name1", "version1B"}, {"name2", "version2B"}, {"name3", "version3A"}});
    EXPECT_CALL(*ttl_timer_, disableTimer());
    UpdateAck ack = deliverDiscoveryResponse(added_resources, {}, "debug2", "nonce2");
    EXPECT_EQ("nonce2", ack.nonce_);
    EXPECT_EQ(Grpc::Status::WellKnownGrpcStatus::Ok, ack.error_detail_.code());
  }
  // The next response tries but fails to update all 3, and so should produce a NACK.
  {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources =
        populateRepeatedResource(
            {{"name1", "version1C"}, {"name2", "version2C"}, {"name3", "version3B"}});
    EXPECT_CALL(*ttl_timer_, disableTimer()).Times(0);
    UpdateAck ack = deliverBadDiscoveryResponse(added_resources, {}, "debug3", "nonce3", "oh no");
    EXPECT_EQ("nonce3", ack.nonce_);
    EXPECT_NE(Grpc::Status::WellKnownGrpcStatus::Ok, ack.error_detail_.code());
  }
  // The last response successfully updates all 3.
  {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources =
        populateRepeatedResource(
            {{"name1", "version1D"}, {"name2", "version2D"}, {"name3", "version3C"}});
    EXPECT_CALL(*ttl_timer_, disableTimer());
    UpdateAck ack = deliverDiscoveryResponse(added_resources, {}, "debug4", "nonce4");
    EXPECT_EQ("nonce4", ack.nonce_);
    EXPECT_EQ(Grpc::Status::WellKnownGrpcStatus::Ok, ack.error_detail_.code());
  }
  // Bad response error detail is truncated if it's too large.
  {
    const std::string very_large_error_message(1 << 20, 'A');
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources =
        populateRepeatedResource(
            {{"name1", "version1D"}, {"name2", "version2D"}, {"name3", "version3D"}});
    EXPECT_CALL(*ttl_timer_, disableTimer()).Times(0);
    UpdateAck ack = deliverBadDiscoveryResponse(added_resources, {}, "debug5", "nonce5",
                                                very_large_error_message);
    EXPECT_EQ("nonce5", ack.nonce_);
    EXPECT_NE(Grpc::Status::WellKnownGrpcStatus::Ok, ack.error_detail_.code());
    EXPECT_TRUE(absl::EndsWith(ack.error_detail_.message(), "AAAAAAA...(truncated)"));
    EXPECT_LT(ack.error_detail_.message().length(), very_large_error_message.length());
  }
}

// Tests population of the initial_resource_versions map in the first request of a new stream.
// Tests that
// 1) resources we have a version of are present in the map,
// 2) resources we are interested in but don't have are not present, and
// 3) resources we have lost interest in are not present.
TEST_P(DeltaSubscriptionStateTest, ResourceGoneLeadsToBlankInitialVersion) {
  {
    // The xDS server's first update includes items for name1 and 2, but not 3.
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> add1_2 =
        populateRepeatedResource({{"name1", "version1A"}, {"name2", "version2A"}});
    EXPECT_CALL(*ttl_timer_, disableTimer());
    deliverDiscoveryResponse(add1_2, {}, "debugversion1");
    markStreamFresh(true); // simulate a stream reconnection
    auto cur_request = getNextRequestAckless();
    EXPECT_EQ("version1A", cur_request->initial_resource_versions().at("name1"));
    EXPECT_EQ("version2A", cur_request->initial_resource_versions().at("name2"));
    EXPECT_EQ(cur_request->initial_resource_versions().end(),
              cur_request->initial_resource_versions().find("name3"));
  }

  {
    // The next update updates 1, removes 2, and adds 3. The map should then have 1 and 3.
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> add1_3 =
        populateRepeatedResource({{"name1", "version1B"}, {"name3", "version3A"}});
    Protobuf::RepeatedPtrField<std::string> remove2;
    *remove2.Add() = "name2";
    EXPECT_CALL(*ttl_timer_, disableTimer()).Times(2);
    deliverDiscoveryResponse(add1_3, remove2, "debugversion2");
    markStreamFresh(true); // simulate a stream reconnection
    auto cur_request = getNextRequestAckless();
    EXPECT_EQ("version1B", cur_request->initial_resource_versions().at("name1"));
    EXPECT_EQ(cur_request->initial_resource_versions().end(),
              cur_request->initial_resource_versions().find("name2"));
    EXPECT_EQ("version3A", cur_request->initial_resource_versions().at("name3"));
  }

  {
    // The next update removes 1 and 3. The map we send the server should be empty...
    Protobuf::RepeatedPtrField<std::string> remove1_3;
    *remove1_3.Add() = "name1";
    *remove1_3.Add() = "name3";
    deliverDiscoveryResponse({}, remove1_3, "debugversion3");
    markStreamFresh(true); // simulate a stream reconnection
    auto cur_request = getNextRequestAckless();
    EXPECT_TRUE(cur_request->initial_resource_versions().empty());
  }

  {
    // ...but our own map should remember our interest. In particular, losing interest in a
    // resource should cause its name to appear in the next request's resource_names_unsubscribe.
    updateSubscriptionInterest({"name4"}, {"name1", "name2"});
    auto cur_request = getNextRequestAckless();
    EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre("name4"));
    EXPECT_THAT(cur_request->resource_names_unsubscribe(), UnorderedElementsAre("name1", "name2"));
  }
}

// For non-wildcard subscription, upon a reconnection, the server is supposed to assume a
// blank slate for the Envoy's state (hence the need for initial_resource_versions).
// The resource_names_subscribe of the first message must therefore be every resource the
// Envoy is interested in.
//
// resource_names_unsubscribe, on the other hand, is always blank in the first request - even if,
// in between the last request of the last stream and the first request of the new stream, Envoy
// lost interest in a resource. The unsubscription implicitly takes effect by simply saying
// nothing about the resource in the newly reconnected stream.
TEST_P(DeltaSubscriptionStateTest, SubscribeAndUnsubscribeAfterReconnect) {
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> add1_2 =
      populateRepeatedResource({{"name1", "version1A"}, {"name2", "version2A"}});
  EXPECT_CALL(*ttl_timer_, disableTimer());
  deliverDiscoveryResponse(add1_2, {}, "debugversion1");

  updateSubscriptionInterest({"name4"}, {"name1"});
  markStreamFresh(true); // simulate a stream reconnection
  auto cur_request = getNextRequestAckless();
  // Regarding the resource_names_subscribe field:
  // name1: do not include: we lost interest.
  // name2: yes do include: we are interested, its non-wildcard, and we have a version of it.
  // name3: yes do include: even though we don't have a version of it, we are interested.
  // name4: yes do include: we are newly interested. (If this wasn't a stream reconnect, only
  //        name4 would belong in this subscribe field).
  EXPECT_THAT(cur_request->resource_names_subscribe(),
              UnorderedElementsAre("name2", "name3", "name4"));
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
}

// Check that switching into wildcard subscription after initial
// request switches us into the explicit wildcard mode.
TEST_P(DeltaSubscriptionStateTest, SwitchIntoWildcardMode) {
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> add1_2 =
      populateRepeatedResource({{"name1", "version1A"}, {"name2", "version2A"}});
  // We call deliverDiscoveryResponse twice in this test.
  EXPECT_CALL(*ttl_timer_, disableTimer()).Times(2);
  deliverDiscoveryResponse(add1_2, {}, "debugversion1");

  // switch into wildcard mode
  updateSubscriptionInterest({"name4", WildcardStr}, {"name1"});
  markStreamFresh(true); // simulate a stream reconnection
  auto cur_request = getNextRequestAckless();
  // Regarding the resource_names_subscribe field:
  // name1: do not include: we lost interest.
  // name2: yes do include: we are explicitly interested (from test's base constructor)
  // name3: yes do include: we are explicitly interested (from test's base constructor)
  // name4: yes do include: we are explicitly interested
  // *: explicit wildcard subscription
  EXPECT_THAT(cur_request->resource_names_subscribe(),
              UnorderedElementsAre("name2", "name3", "name4", Wildcard));
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());

  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> add4_5 =
      populateRepeatedResource({{"name4", "version4A"}, {"name5", "version5A"}});
  deliverDiscoveryResponse(add4_5, {}, "debugversion1");

  markStreamFresh(true); // simulate a stream reconnection
  cur_request = getNextRequestAckless();
  // Regarding the resource_names_subscribe field:
  // name1: do not include: we lost interest.
  // name2: yes do include: we are explicitly interested (from test's base constructor)
  // name3: yes do include: we are explicitly interested (from test's base constructor)
  // name4: yes do include: we are explicitly interested
  // name5: do not include: we are implicitly interested, so this resource should not appear on the
  // initial request
  // *: explicit wildcard subscription
  EXPECT_THAT(cur_request->resource_names_subscribe(),
              UnorderedElementsAre("name2", "name3", "name4", Wildcard));
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
}

// For wildcard subscription, upon a reconnection, the server is supposed to assume a blank slate
// for the Envoy's state (hence the need for initial_resource_versions), and the
// resource_names_subscribe and resource_names_unsubscribe must be empty if we haven't gained any
// new explicit interest in a resource. In such case, the client should send an empty request.
TEST_P(WildcardDeltaSubscriptionStateTest, SubscribeAndUnsubscribeAfterReconnectImplicit) {
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> add1_2 =
      populateRepeatedResource({{"name1", "version1A"}, {"name2", "version2A"}});
  EXPECT_CALL(*ttl_timer_, disableTimer());
  deliverDiscoveryResponse(add1_2, {}, "debugversion1");

  markStreamFresh(true); // simulate a stream reconnection
  auto cur_request = getNextRequestAckless();
  // Regarding the resource_names_subscribe field:
  // name1: do not include: we lost interest.
  // name2: do not include: we are implicitly interested, but for wildcard it shouldn't be provided.
  EXPECT_TRUE(cur_request->resource_names_subscribe().empty());
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
}

// For wildcard subscription, upon a reconnection, the server is supposed to assume a blank slate
// for the Envoy's state (hence the need for initial_resource_versions). The
// resource_names_unsubscribe must be empty (as is expected of every wildcard first message). The
// resource_names_subscribe should contain all the resources we are explicitly interested in and a
// special resource denoting a wildcard subscription.
TEST_P(WildcardDeltaSubscriptionStateTest, SubscribeAndUnsubscribeAfterReconnectExplicit) {
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> add1_2 =
      populateRepeatedResource({{"name1", "version1A"}, {"name2", "version2A"}});
  EXPECT_CALL(*ttl_timer_, disableTimer());
  deliverDiscoveryResponse(add1_2, {}, "debugversion1");

  updateSubscriptionInterest({"name3"}, {});
  markStreamFresh(true); // simulate a stream reconnection
  auto cur_request = getNextRequestAckless();
  // Regarding the resource_names_subscribe field:
  // name1: do not include: see below
  // name2: do not include: we are implicitly interested, but for wildcard it shouldn't be provided.
  // name3: yes do include: we are explicitly interested.
  EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre(Wildcard, "name3"));
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
}

// Check the contents of the requests after cancelling the wildcard
// subscription and then reconnection. The second request should look
// like a non-wildcard request, so mention all the known resources in
// the initial request.
TEST_P(WildcardDeltaSubscriptionStateTest, CancellingImplicitWildcardSubscription) {
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> add1_2 =
      populateRepeatedResource({{"name1", "version1A"}, {"name2", "version2A"}});
  // Once for the response and once for unsubscribing from the wildcard.
  EXPECT_CALL(*ttl_timer_, disableTimer()).Times(2);
  deliverDiscoveryResponse(add1_2, {}, "debugversion1");

  updateSubscriptionInterest({"name3"}, {WildcardStr});
  auto cur_request = getNextRequestAckless();
  EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre("name3"));
  EXPECT_THAT(cur_request->resource_names_unsubscribe(), UnorderedElementsAre(Wildcard));
  markStreamFresh(true); // simulate a stream reconnection
  // Regarding the resource_names_subscribe field:
  // name1: do not include, see below
  // name2: do not include: it came from wildcard subscription we lost interest in, so we are not
  //        interested in name2 too
  // name3: yes do include: we are interested
  cur_request = getNextRequestAckless();
  EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre("name3"));
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
}

// Check the contents of the requests after cancelling the wildcard
// subscription and then reconnection. The second request should look
// like a non-wildcard request, so mention all the known resources in
// the initial request.
TEST_P(WildcardDeltaSubscriptionStateTest, CancellingExplicitWildcardSubscription) {
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> add1_2 =
      populateRepeatedResource({{"name1", "version1A"}, {"name2", "version2A"}});
  // Once for the response and once for unsubscribing from the wildcard.
  EXPECT_CALL(*ttl_timer_, disableTimer()).Times(2);
  deliverDiscoveryResponse(add1_2, {}, "debugversion1");
  // switch to explicit wildcard subscription
  updateSubscriptionInterest({"name3"}, {});
  auto cur_request = getNextRequestAckless();
  EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre("name3"));

  // cancel wildcard subscription
  updateSubscriptionInterest({"name4"}, {WildcardStr});
  cur_request = getNextRequestAckless();
  EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre("name4"));
  EXPECT_THAT(cur_request->resource_names_unsubscribe(), UnorderedElementsAre(Wildcard));
  markStreamFresh(true); // simulate a stream reconnection
  // Regarding the resource_names_subscribe field:
  // name1: do not include: see name2
  // name2: do not include: it came as a part of wildcard subscription we cancelled, so we are not
  // interested in this resource name3: yes do include: we are interested, and it's not wildcard.
  // name4: yes do include: we are interested, and it's not wildcard.
  cur_request = getNextRequestAckless();
  EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre("name3", "name4"));
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
}

// Check that resource changes from being interested in implicitly to explicitly when we update the
// subscription interest. Such resources will show up in the initial wildcard requests
// too. Receiving the update on such resource will not change their interest mode.
TEST_P(WildcardDeltaSubscriptionStateTest, ExplicitInterestOverridesImplicit) {
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> add1_2_a =
      populateRepeatedResource({{"name1", "version1A"}, {"name2", "version2A"}});
  EXPECT_CALL(*ttl_timer_, disableTimer()).Times(2);
  deliverDiscoveryResponse(add1_2_a, {}, "debugversion1");

  // verify that neither name1 nor name2 appears in the initial request (they are of implicit
  // interest and initial wildcard request should not contain those).
  markStreamFresh(true); // simulate a stream reconnection
  auto cur_request = getNextRequestAckless();
  EXPECT_TRUE(cur_request->resource_names_subscribe().empty());
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());

  // express the interest in name1 explicitly and verify that the follow-up request will contain it
  // (this also switches the wildcard mode to explicit, but we won't see * in resource names,
  // because we already are in wildcard mode).
  updateSubscriptionInterest({"name1"}, {});
  cur_request = getNextRequestAckless();
  EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre("name1"));
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());

  // verify that name1 and * appear in the initial request (name1 is of explicit interest and we are
  // in explicit wildcard mode).
  markStreamFresh(true); // simulate a stream reconnection
  cur_request = getNextRequestAckless();
  EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre("name1", Wildcard));
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());

  // verify that getting an update on name1 will keep name1 in the explicit interest mode
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> add1_2_b =
      populateRepeatedResource({{"name1", "version1B"}, {"name2", "version2B"}});
  deliverDiscoveryResponse(add1_2_b, {}, "debugversion1");
  markStreamFresh(true); // simulate a stream reconnection
  cur_request = getNextRequestAckless();
  EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre("name1", Wildcard));
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
}

// Check that resource changes from being interested in implicitly to explicitly when we update the
// subscription interest. Such resources will show up in the initial wildcard requests
// too. Receiving the update on such resource will not change their interest mode.
TEST_P(WildcardDeltaSubscriptionStateTest, ResetToLegacyWildcardBehaviorOnStreamReset) {
  // verify that we will send the legacy wildcard subscription request
  // after stream reset
  updateSubscriptionInterest({"resource"}, {});
  auto cur_request = getNextRequestAckless();
  EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre("resource"));
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
  updateSubscriptionInterest({}, {"resource"});
  cur_request = getNextRequestAckless();
  EXPECT_TRUE(cur_request->resource_names_subscribe().empty());
  EXPECT_THAT(cur_request->resource_names_unsubscribe(), UnorderedElementsAre("resource"));
  markStreamFresh(true); // simulate a stream reconnection
  cur_request = getNextRequestAckless();
  EXPECT_TRUE(cur_request->resource_names_subscribe().empty());
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());

  // verify that we will send the legacy wildcard subscription request
  // after stream reset and confirming our subscription interest
  updateSubscriptionInterest({"resource"}, {});
  cur_request = getNextRequestAckless();
  EXPECT_THAT(cur_request->resource_names_subscribe(), UnorderedElementsAre("resource"));
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
  updateSubscriptionInterest({}, {"resource"});
  cur_request = getNextRequestAckless();
  EXPECT_TRUE(cur_request->resource_names_subscribe().empty());
  EXPECT_THAT(cur_request->resource_names_unsubscribe(), UnorderedElementsAre("resource"));
  markStreamFresh(true); // simulate a stream reconnection
  updateSubscriptionInterest({}, {});
  cur_request = getNextRequestAckless();
  EXPECT_TRUE(cur_request->resource_names_subscribe().empty());
  EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
}

// All resources from the server should be tracked.
TEST_P(WildcardDeltaSubscriptionStateTest, AllResourcesFromServerAreTrackedInWildcardXDS) {
  { // Add "name4", "name5", "name6"
    updateSubscriptionInterest({"name4", "name5", "name6"}, {});
    auto cur_request = getNextRequestAckless();
    EXPECT_THAT(cur_request->resource_names_subscribe(),
                UnorderedElementsAre("name4", "name5", "name6"));
    EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
  }
  {
    // On Reconnection, only "name4", "name5", "name6" and wildcard resource are sent.
    markStreamFresh(true);
    auto cur_request = getNextRequestAckless();
    EXPECT_THAT(cur_request->resource_names_subscribe(),
                UnorderedElementsAre(WildcardStr, "name4", "name5", "name6"));
    EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
    EXPECT_TRUE(cur_request->initial_resource_versions().empty());
  }
  // The xDS server's first response includes removed items name1 and 2, and a
  // completely unrelated resource "bluhbluh".
  {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources =
        populateRepeatedResource({{"name1", "version1A"},
                                  {"bluhbluh", "bluh"},
                                  {"name6", "version6A"},
                                  {"name2", "version2A"}});
    EXPECT_CALL(*ttl_timer_, disableTimer());
    UpdateAck ack = deliverDiscoveryResponse(added_resources, {}, "debug1", "nonce1");
    EXPECT_EQ("nonce1", ack.nonce_);
    EXPECT_EQ(Grpc::Status::WellKnownGrpcStatus::Ok, ack.error_detail_.code());
  }
  { // Simulate a stream reconnection, just to see the current resource_state_.
    markStreamFresh(true);
    auto cur_request = getNextRequestAckless();
    EXPECT_THAT(cur_request->resource_names_subscribe(),
                UnorderedElementsAre(WildcardStr, "name4", "name5", "name6"));
    EXPECT_TRUE(cur_request->resource_names_unsubscribe().empty());
    ASSERT_EQ(cur_request->initial_resource_versions().size(), 4);
    EXPECT_EQ(cur_request->initial_resource_versions().at("name1"), "version1A");
    EXPECT_EQ(cur_request->initial_resource_versions().at("bluhbluh"), "bluh");
    EXPECT_EQ(cur_request->initial_resource_versions().at("name6"), "version6A");
    EXPECT_EQ(cur_request->initial_resource_versions().at("name2"), "version2A");
  }
}

// initial_resource_versions should not be present on messages after the first in a stream.
TEST_P(DeltaSubscriptionStateTest, InitialVersionMapFirstMessageOnly) {
  // First, verify that the first message of a new stream sends initial versions.
  {
    // The xDS server's first update gives us all three resources.
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> add_all =
        populateRepeatedResource(
            {{"name1", "version1A"}, {"name2", "version2A"}, {"name3", "version3A"}});
    EXPECT_CALL(*ttl_timer_, disableTimer());
    deliverDiscoveryResponse(add_all, {}, "debugversion1");
    markStreamFresh(true); // simulate a stream reconnection
    auto cur_request = getNextRequestAckless();
    EXPECT_EQ("version1A", cur_request->initial_resource_versions().at("name1"));
    EXPECT_EQ("version2A", cur_request->initial_resource_versions().at("name2"));
    EXPECT_EQ("version3A", cur_request->initial_resource_versions().at("name3"));
  }
  // Then, after updating the resources but not reconnecting the stream, verify that initial
  // versions are not sent.
  {
    updateSubscriptionInterest({"name4"}, {});
    // The xDS server updates our resources, and gives us our newly requested one too.
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> add_all =
        populateRepeatedResource({{"name1", "version1B"},
                                  {"name2", "version2B"},
                                  {"name3", "version3B"},
                                  {"name4", "version4A"}});
    EXPECT_CALL(*ttl_timer_, disableTimer());
    deliverDiscoveryResponse(add_all, {}, "debugversion2");
    auto cur_request = getNextRequestAckless();
    EXPECT_TRUE(cur_request->initial_resource_versions().empty());
  }
}

TEST_P(DeltaSubscriptionStateTest, CheckUpdatePending) {
  // Note that the test fixture ctor causes the first request to be "sent", so we start in the
  // middle of a stream, with our initially interested resources having been requested already.
  EXPECT_FALSE(subscriptionUpdatePending());
  updateSubscriptionInterest({}, {}); // no change
  EXPECT_FALSE(subscriptionUpdatePending());
  markStreamFresh(true);
  EXPECT_TRUE(subscriptionUpdatePending());  // no change, BUT fresh stream
  updateSubscriptionInterest({}, {"name3"}); // one removed
  EXPECT_TRUE(subscriptionUpdatePending());
  updateSubscriptionInterest({"name3"}, {}); // one added
  EXPECT_TRUE(subscriptionUpdatePending());
}

// The next three tests test that duplicate resource names (whether additions or removals) cause
// DeltaSubscriptionState to reject the update without even trying to hand it to the consuming
// API's onConfigUpdate().
TEST_P(DeltaSubscriptionStateTest, DuplicatedAdd) {
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> additions =
      populateRepeatedResource({{"name1", "version1A"}, {"name1", "sdfsdfsdfds"}});
  UpdateAck ack = deliverDiscoveryResponse(additions, {}, "debugversion1", std::nullopt, false);
  EXPECT_EQ("duplicate name name1 found among added/updated resources",
            ack.error_detail_.message());
}

TEST_P(DeltaSubscriptionStateTest, DuplicatedRemove) {
  Protobuf::RepeatedPtrField<std::string> removals;
  *removals.Add() = "name1";
  *removals.Add() = "name1";
  UpdateAck ack = deliverDiscoveryResponse({}, removals, "debugversion1", std::nullopt, false);
  EXPECT_EQ("duplicate name name1 found in the union of added+removed resources",
            ack.error_detail_.message());
}

TEST_P(DeltaSubscriptionStateTest, AddedAndRemoved) {
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> additions =
      populateRepeatedResource({{"name1", "version1A"}});
  Protobuf::RepeatedPtrField<std::string> removals;
  *removals.Add() = "name1";
  UpdateAck ack =
      deliverDiscoveryResponse(additions, removals, "debugversion1", std::nullopt, false);
  EXPECT_EQ("duplicate name name1 found in the union of added+removed resources",
            ack.error_detail_.message());
}

TEST_P(DeltaSubscriptionStateTest, ResourceTTL) {
  Event::SimulatedTimeSystem time_system;
  time_system.setSystemTime(std::chrono::milliseconds(0));

  auto create_resource_with_ttl = [](std::optional<std::chrono::seconds> ttl_s,
                                     bool include_resource) {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources;
    auto* resource = added_resources.Add();
    resource->set_name("name1");
    resource->set_version("version1A");

    if (include_resource) {
      resource->mutable_resource();
    }

    if (ttl_s) {
      Protobuf::Duration ttl;
      ttl.set_seconds(ttl_s->count());
      resource->mutable_ttl()->CopyFrom(ttl);
    }

    return added_resources;
  };

  {
    EXPECT_CALL(*ttl_timer_, enabled());
    EXPECT_CALL(*ttl_timer_, enableTimer(std::chrono::milliseconds(1000), _));
    deliverDiscoveryResponse(create_resource_with_ttl(std::chrono::seconds(1), true), {}, "debug1",
                             "nonce1");
  }

  {
    // Increase the TTL.
    EXPECT_CALL(*ttl_timer_, enabled());
    EXPECT_CALL(*ttl_timer_, enableTimer(std::chrono::milliseconds(2000), _));
    deliverDiscoveryResponse(create_resource_with_ttl(std::chrono::seconds(2), true), {}, "debug1",
                             "nonce1", true, 1);
  }

  {
    // Refresh the TTL with a heartbeat. The resource should not be passed to the update callbacks.
    EXPECT_CALL(*ttl_timer_, enabled());
    deliverDiscoveryResponse(create_resource_with_ttl(std::chrono::seconds(2), false), {}, "debug1",
                             "nonce1", true, 0);
  }

  // Remove the TTL.
  EXPECT_CALL(*ttl_timer_, disableTimer());
  deliverDiscoveryResponse(create_resource_with_ttl(std::nullopt, true), {}, "debug1", "nonce1",
                           true, 1);

  // Add back the TTL.
  EXPECT_CALL(*ttl_timer_, enabled());
  EXPECT_CALL(*ttl_timer_, enableTimer(_, _));
  deliverDiscoveryResponse(create_resource_with_ttl(std::chrono::seconds(2), true), {}, "debug1",
                           "nonce1");

  EXPECT_CALL(callbacks_, onConfigUpdate(_, _, _));
  EXPECT_CALL(*ttl_timer_, disableTimer());
  time_system.setSystemTime(std::chrono::seconds(2));

  // Invoke the TTL.
  ttl_timer_->invokeCallback();
}

// Validates that when both heartbeat and non-heartbeat resources are sent, only
// the non-heartbeat resources are processed.
TEST_P(DeltaSubscriptionStateTest, HeartbeatResourcesNotProcessed) {
  Event::SimulatedTimeSystem time_system;
  time_system.setSystemTime(std::chrono::milliseconds(0));

  auto create_resource_with_ttl = [](absl::string_view name, absl::string_view version,
                                     std::optional<std::chrono::seconds> ttl_s,
                                     bool include_resource) {
    envoy::service::discovery::v3::Resource resource;
    resource.set_name(name);
    resource.set_version(version);

    if (include_resource) {
      resource.mutable_resource();
    }

    if (ttl_s) {
      Protobuf::Duration ttl;
      ttl.set_seconds(ttl_s->count());
      resource.mutable_ttl()->CopyFrom(ttl);
    }

    return resource;
  };

  // Add 3 resources.
  {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources;
    const auto r1 = create_resource_with_ttl("name1", "version1", std::chrono::seconds(1), true);
    const auto r2 = create_resource_with_ttl("name2", "version1", std::chrono::seconds(1), true);
    const auto r3 = create_resource_with_ttl("name3", "version1", std::chrono::seconds(1), true);
    added_resources.Add()->CopyFrom(r1);
    added_resources.Add()->CopyFrom(r2);
    added_resources.Add()->CopyFrom(r3);
    EXPECT_CALL(*ttl_timer_, enabled());
    EXPECT_CALL(*ttl_timer_, enableTimer(std::chrono::milliseconds(1000), _));
    deliverDiscoveryResponse(added_resources, {}, "sys_version1", "nonce1", {r1, r2, r3});
  }

  // Update 3 resources, the second is a heartbeat. Validate that only the other
  // two are passed to onConfigUpdate.
  {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources;
    const auto r1 = create_resource_with_ttl("name1", "version2", std::chrono::seconds(1), true);
    const auto r2 = create_resource_with_ttl("name2", "version1", std::chrono::seconds(1), false);
    const auto r3 = create_resource_with_ttl("name3", "version2", std::chrono::seconds(1), true);
    added_resources.Add()->CopyFrom(r1);
    added_resources.Add()->CopyFrom(r2);
    added_resources.Add()->CopyFrom(r3);
    EXPECT_CALL(*ttl_timer_, enabled());
    deliverDiscoveryResponse(added_resources, {}, "sys_version2", "nonce2", {r1, r3});
  }

  // Update 3 resources, the first is a heartbeat. Validate that only the other
  // two are passed to onConfigUpdate.
  {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources;
    const auto r1 = create_resource_with_ttl("name1", "version2", std::chrono::seconds(1), false);
    const auto r2 = create_resource_with_ttl("name2", "version3", std::chrono::seconds(1), true);
    const auto r3 = create_resource_with_ttl("name3", "version3", std::chrono::seconds(1), true);
    added_resources.Add()->CopyFrom(r1);
    added_resources.Add()->CopyFrom(r2);
    added_resources.Add()->CopyFrom(r3);
    EXPECT_CALL(*ttl_timer_, enabled());
    deliverDiscoveryResponse(added_resources, {}, "sys_version3", "nonce3", {r2, r3});
  }

  // Update 3 resources, the last is a heartbeat. Validate that only the other
  // two are passed to onConfigUpdate.
  {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources;
    const auto r1 = create_resource_with_ttl("name1", "version4", std::chrono::seconds(1), true);
    const auto r2 = create_resource_with_ttl("name2", "version4", std::chrono::seconds(1), true);
    const auto r3 = create_resource_with_ttl("name3", "version3", std::chrono::seconds(1), false);
    added_resources.Add()->CopyFrom(r1);
    added_resources.Add()->CopyFrom(r2);
    added_resources.Add()->CopyFrom(r3);
    EXPECT_CALL(*ttl_timer_, enabled());
    deliverDiscoveryResponse(added_resources, {}, "sys_version4", "nonce4", {r1, r2});
  }
}

TEST_P(DeltaSubscriptionStateTest, TypeUrlMismatch) {
  envoy::service::discovery::v3::DeltaDiscoveryResponse message;

  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> additions;
  auto* resource = additions.Add();
  resource->set_name("name1");
  resource->set_version("version1");
  resource->mutable_resource()->set_type_url("foo");

  *message.mutable_resources() = additions;
  *message.mutable_removed_resources() = {};
  message.set_system_version_info("version1");
  message.set_nonce("nonce1");
  message.set_type_url("bar");

  EXPECT_CALL(callbacks_,
              onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason::UpdateRejected, _))
      .WillOnce([](Envoy::Config::ConfigUpdateFailureReason, const EnvoyException* e) {
        EXPECT_TRUE(IsSubstring("", "",
                                "type URL foo embedded in an individual Any does not match the "
                                "message-wide type URL bar",
                                e->what()));
      });
  handleResponse(message);
}

TEST_P(DeltaSubscriptionStateTest, WatchUpdateErrorNacksWithoutNotifyingAllWatches) {
  envoy::service::discovery::v3::DeltaDiscoveryResponse message;
  *message.mutable_resources() = populateRepeatedResource({{"name1", "version1A"}});
  message.set_system_version_info("debug1");
  message.set_nonce("nonce1");
  EXPECT_CALL(callbacks_, onConfigUpdate(_, _, _))
      .WillOnce(Throw(WatchUpdateException("name1: bad, name2: worse")));
  // The WatchMap has already notified the failing watches.
  EXPECT_CALL(callbacks_, onConfigUpdateFailed(_, _)).Times(0);
  UpdateAck ack = handleResponse(message);
  EXPECT_EQ("nonce1", ack.nonce_);
  EXPECT_EQ(Grpc::Status::WellKnownGrpcStatus::Internal, ack.error_detail_.code());
  EXPECT_EQ("name1: bad, name2: worse", ack.error_detail_.message());
}

TEST_P(DeltaSubscriptionStateTest, ResponseErrorNacksAndNotifiesAllWatches) {
  envoy::service::discovery::v3::DeltaDiscoveryResponse message;
  *message.mutable_resources() = populateRepeatedResource({{"name1", "version1A"}});
  message.set_system_version_info("debug1");
  message.set_nonce("nonce1");
  EXPECT_CALL(callbacks_, onConfigUpdate(_, _, _))
      .WillOnce(Throw(EnvoyException("validator failed")));
  EXPECT_CALL(callbacks_,
              onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason::UpdateRejected, _));
  UpdateAck ack = handleResponse(message);
  EXPECT_EQ(Grpc::Status::WellKnownGrpcStatus::Internal, ack.error_detail_.code());
  EXPECT_EQ("validator failed", ack.error_detail_.message());
}

// Verifies that an update that is NACKed doesn't update the tracked
// versions of the registered resources.
TEST_P(DeltaSubscriptionStateTest, NoVersionUpdateOnNack) {
  // The xDS server's first response includes items for name1 and 2, but not 3.
  {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources =
        populateRepeatedResource({{"name1", "version1A"}, {"name2", "version2A"}});
    EXPECT_CALL(*ttl_timer_, disableTimer());
    UpdateAck ack = deliverDiscoveryResponse(added_resources, {}, "debug1", "nonce1");
    EXPECT_EQ("nonce1", ack.nonce_);
    EXPECT_EQ(Grpc::Status::WellKnownGrpcStatus::Ok, ack.error_detail_.code());
  }
  // The next response tries but fails to update the 2 and add name3, and so should produce a NACK.
  {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources =
        populateRepeatedResource(
            {{"name1", "version1B"}, {"name2", "version2B"}, {"name3", "version3A"}});
    UpdateAck ack = deliverBadDiscoveryResponse(added_resources, {}, "debug2", "nonce2", "oh no");
    EXPECT_EQ("nonce2", ack.nonce_);
    EXPECT_NE(Grpc::Status::WellKnownGrpcStatus::Ok, ack.error_detail_.code());
  }
  // Verify that a reconnect keeps the old versions.
  markStreamFresh(true);
  {
    auto req = getNextRequestAckless();
    EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("name1", "name2", "name3"));
    EXPECT_TRUE(req->resource_names_unsubscribe().empty());
    EXPECT_THAT(req->initial_resource_versions(),
                UnorderedElementsAre(Pair("name1", "version1A"), Pair("name2", "version2A")));
  }
}

class VhdsDeltaSubscriptionStateTest : public DeltaSubscriptionStateTestWithResources {
public:
  VhdsDeltaSubscriptionStateTest()
      : DeltaSubscriptionStateTestWithResources("envoy.config.route.v3.VirtualHost") {}
};

TEST_F(VhdsDeltaSubscriptionStateTest, ResourceTTL) {
  Event::SimulatedTimeSystem time_system;
  time_system.setSystemTime(std::chrono::milliseconds(0));

  TestScopedRuntime scoped_runtime;

  auto create_resource_with_ttl = [](bool include_resource) {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources;
    auto* resource = added_resources.Add();
    resource->set_name("name1");
    resource->set_version("version1A");

    if (include_resource) {
      resource->mutable_resource();
    }

    Protobuf::Duration ttl;
    ttl.set_seconds(1);
    resource->mutable_ttl()->CopyFrom(ttl);

    return added_resources;
  };

  EXPECT_CALL(*ttl_timer_, enabled());
  EXPECT_CALL(*ttl_timer_, enableTimer(std::chrono::milliseconds(1000), _));
  deliverDiscoveryResponse(create_resource_with_ttl(true), {}, "debug1", "nonce1", true, 1);

  // Heartbeat update should not be propagated to the subscription callback.
  EXPECT_CALL(*ttl_timer_, enabled());
  deliverDiscoveryResponse(create_resource_with_ttl(false), {}, "debug1", "nonce1", true, 1);
}

TEST_F(DeltaSubscriptionStateTestBlank, PrefixGlobTracksSingleLevelResourceVersions) {
  updateSubscriptionInterest({"ns1/*"}, {});
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns1/*"));

  // Only the single-level matches under ns1 are tracked.
  deliverSimpleDiscoveryResponse(
      {{"ns1/a", "1"}, {"ns1/b", "2"}, {"ns1/sub/c", "3"}, {"ns2/d", "4"}, {"e", "5"}}, {}, "d1");
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns1/*"));
  EXPECT_THAT(req->initial_resource_versions(),
              UnorderedElementsAre(Pair("ns1/a", "1"), Pair("ns1/b", "2")));

  deliverSimpleDiscoveryResponse({}, {"ns1/a"}, "d2");
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns1/*"));
  EXPECT_THAT(req->initial_resource_versions(), UnorderedElementsAre(Pair("ns1/b", "2")));
}

TEST_F(DeltaSubscriptionStateTestBlank, PrefixGlobResourceHeartbeatAndTtl) {
  Event::SimulatedTimeSystem time_system;
  time_system.setSystemTime(std::chrono::milliseconds(0));

  updateSubscriptionInterest({"ns1/*"}, {});
  getNextRequestAckless();
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> resources;
  auto* resource = resources.Add();
  resource->set_name("ns1/a");
  resource->set_version("1");
  resource->mutable_resource();
  resource->mutable_ttl()->set_seconds(1);
  {
    EXPECT_CALL(*ttl_timer_, enabled());
    EXPECT_CALL(*ttl_timer_, enableTimer(_, _));
    deliverDiscoveryResponse(resources, {}, "d1", "n1", true, 1);
  }

  // A body-less resource at the tracked version is a heartbeat, not an update.
  resource->clear_resource();
  {
    EXPECT_CALL(*ttl_timer_, enabled());
    deliverDiscoveryResponse(resources, {}, "d2", "n2", true, 0);
  }

  EXPECT_CALL(callbacks_, onConfigUpdate(_, _, _))
      .WillOnce([](const auto& added, const auto& removed, const auto&) {
        EXPECT_TRUE(added.empty());
        EXPECT_THAT(removed, testing::ElementsAre("ns1/a"));
      });
  EXPECT_CALL(*ttl_timer_, disableTimer());
  time_system.setSystemTime(std::chrono::seconds(2));
  ttl_timer_->invokeCallback();

  markStreamFresh(true);
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns1/*"));
  EXPECT_TRUE(req->initial_resource_versions().empty());
}

TEST_F(DeltaSubscriptionStateTestBlank, UnsubscribingPrefixGlobDropsItsResourcesAndTtls) {
  Event::SimulatedTimeSystem time_system;
  time_system.setSystemTime(std::chrono::milliseconds(0));

  updateSubscriptionInterest({"ns1/*", "ns2/*"}, {});
  getNextRequestAckless();
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> resources;
  for (const std::string name : {"ns1/a", "ns2/b"}) {
    auto* resource = resources.Add();
    resource->set_name(name);
    resource->set_version("1");
    resource->mutable_resource();
  }
  resources[0].mutable_ttl()->set_seconds(1);
  {
    EXPECT_CALL(*ttl_timer_, enabled());
    EXPECT_CALL(*ttl_timer_, enableTimer(std::chrono::milliseconds(1000), _));
    deliverDiscoveryResponse(resources, {}, "d1", "n1", true, 2);
  }

  // The TTL of ns1/a is dropped with ns1/*, so no TTL is left.
  EXPECT_CALL(*ttl_timer_, disableTimer());
  updateSubscriptionInterest({}, {"ns1/*"});
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_unsubscribe(), UnorderedElementsAre("ns1/*"));

  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns2/*"));
  EXPECT_THAT(req->initial_resource_versions(), UnorderedElementsAre(Pair("ns2/b", "1")));
}

TEST_F(DeltaSubscriptionStateTestBlank, PrefixGlobKeepsUnsubscribedExplicitNameItCovers) {
  Event::SimulatedTimeSystem time_system;
  time_system.setSystemTime(std::chrono::milliseconds(0));

  updateSubscriptionInterest({"ns1/*"}, {});
  getNextRequestAckless();
  deliverSimpleDiscoveryResponse({{"ns1/a", "1"}}, {}, "d1");

  // The version received via ns1/* carries over to the explicit subscription.
  updateSubscriptionInterest({"ns1/a"}, {});
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns1/a"));
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns1/*", "ns1/a"));
  EXPECT_THAT(req->initial_resource_versions(), UnorderedElementsAre(Pair("ns1/a", "1")));

  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> resources;
  auto* resource = resources.Add();
  resource->set_name("ns1/a");
  resource->set_version("2");
  resource->mutable_resource();
  resource->mutable_ttl()->set_seconds(1);
  {
    EXPECT_CALL(*ttl_timer_, enabled());
    EXPECT_CALL(*ttl_timer_, enableTimer(std::chrono::milliseconds(1000), _));
    deliverDiscoveryResponse(resources, {}, "d2", "n2", true, 1);
  }

  // ns1/* covers ns1/a by its name, so ns1/a is kept with its version and TTL without the server
  // sending it again.
  updateSubscriptionInterest({}, {"ns1/a"});
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_unsubscribe(), UnorderedElementsAre("ns1/a"));
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns1/*"));
  EXPECT_THAT(req->initial_resource_versions(), UnorderedElementsAre(Pair("ns1/a", "2")));

  // A body-less ns1/a at the kept version is a heartbeat.
  resource->clear_resource();
  {
    EXPECT_CALL(*ttl_timer_, enabled());
    deliverDiscoveryResponse(resources, {}, "d3", "n3", true, 0);
  }

  // The kept TTL still expires ns1/a.
  EXPECT_CALL(callbacks_, onConfigUpdate(_, _, _))
      .WillOnce([](const auto& added, const auto& removed, const auto&) {
        EXPECT_TRUE(added.empty());
        EXPECT_THAT(removed, testing::ElementsAre("ns1/a"));
      });
  EXPECT_CALL(*ttl_timer_, disableTimer());
  time_system.setSystemTime(std::chrono::seconds(2));
  ttl_timer_->invokeCallback();
}

TEST_F(DeltaSubscriptionStateTestBlank, WildcardKeepsUnsubscribedExplicitNameAmbiguous) {
  updateSubscriptionInterest({WildcardStr, "foo"}, {});
  getNextRequestAckless();
  deliverSimpleDiscoveryResponse({{"foo", "1"}}, {}, "d1");

  // Only a glob covers a resource by its name; under "*" the resource is still ambiguous, and so
  // is dropped with the wildcard.
  updateSubscriptionInterest({}, {"foo"});
  getNextRequestAckless();
  EXPECT_CALL(*ttl_timer_, disableTimer());
  updateSubscriptionInterest({"ns1/*"}, {WildcardStr});
  getNextRequestAckless();
  markStreamFresh(true);
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns1/*"));
  EXPECT_TRUE(req->initial_resource_versions().empty());
}

TEST_F(DeltaSubscriptionStateTestBlank, UnsubscribingPrefixGlobDropsAmbiguousResourcesUnderIt) {
  updateSubscriptionInterest({"ns1/*", "ns1/a", "other"}, {});
  getNextRequestAckless();
  deliverSimpleDiscoveryResponse({{"ns1/a", "1"}, {"other", "2"}}, {}, "d1");
  updateSubscriptionInterest({}, {"ns1/a"});
  getNextRequestAckless();

  EXPECT_CALL(*ttl_timer_, disableTimer());
  updateSubscriptionInterest({}, {"ns1/*"});
  getNextRequestAckless();
  markStreamFresh(true);
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("other"));
  EXPECT_THAT(req->initial_resource_versions(), UnorderedElementsAre(Pair("other", "2")));
}

TEST_F(DeltaSubscriptionStateTestBlank, UnsubscribingWildcardMovesCoveredResourcesToPrefixGlob) {
  updateSubscriptionInterest({WildcardStr, "ns1/c"}, {});
  getNextRequestAckless();
  deliverSimpleDiscoveryResponse({{"ns1/a", "1"}, {"ns2/b", "2"}, {"ns1/c", "3"}}, {}, "d1");

  // ns1/a stays a wildcard resource when ns1/* is added, and ns1/c becomes ambiguous.
  updateSubscriptionInterest({"ns1/*"}, {"ns1/c"});
  getNextRequestAckless();

  // Only what ns1/* still covers is kept.
  EXPECT_CALL(*ttl_timer_, disableTimer());
  updateSubscriptionInterest({}, {WildcardStr});
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_unsubscribe(), UnorderedElementsAre(WildcardStr));
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns1/*"));
  EXPECT_THAT(req->initial_resource_versions(),
              UnorderedElementsAre(Pair("ns1/a", "1"), Pair("ns1/c", "3")));

  // ns1/a is now tracked under ns1/*, so a body-less resource at its version is a heartbeat.
  EXPECT_CALL(*ttl_timer_, disableTimer());
  deliverDiscoveryResponse(populateRepeatedResource({{"ns1/a", "1"}}), {}, "d2", "n2", true, 0);
  deliverSimpleDiscoveryResponse({}, {"ns1/a", "ns1/c"}, "d3");
  markStreamFresh(true);
  EXPECT_TRUE(getNextRequestAckless()->initial_resource_versions().empty());
}

TEST_F(DeltaSubscriptionStateTestBlank, UnsubscribingPrefixGlobKeepsResourcesCoveredByWildcard) {
  updateSubscriptionInterest({WildcardStr, "ns1/*"}, {});
  getNextRequestAckless();
  deliverSimpleDiscoveryResponse({{"ns1/a", "1"}, {"ns2/b", "2"}}, {}, "d1");

  // No timer update: no TTL is dropped.
  updateSubscriptionInterest({}, {"ns1/*"});
  getNextRequestAckless();
  markStreamFresh(true);
  auto req = getNextRequestAckless();
  // A lone wildcard is sent in the legacy form.
  EXPECT_TRUE(req->resource_names_subscribe().empty());
  EXPECT_THAT(req->initial_resource_versions(),
              UnorderedElementsAre(Pair("ns1/a", "1"), Pair("ns2/b", "2")));

  // ns1/a is a wildcard resource again, so it is dropped with the wildcard.
  EXPECT_CALL(*ttl_timer_, disableTimer());
  updateSubscriptionInterest({"other"}, {WildcardStr});
  getNextRequestAckless();
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("other"));
  EXPECT_TRUE(req->initial_resource_versions().empty());
}

TEST_F(DeltaSubscriptionStateTestBlank, PrefixGlobInRemovedResourcesKeepsSubscription) {
  updateSubscriptionInterest({"ns1/*"}, {});
  getNextRequestAckless();
  // A server lists the glob in removed_resources when nothing matches it.
  EXPECT_CALL(*ttl_timer_, disableTimer());
  EXPECT_EQ(Grpc::Status::WellKnownGrpcStatus::Ok,
            deliverDiscoveryResponseExpectingRemoved({}, {"ns1/*"}, "d1", {"ns1/*"})
                .error_detail_.code());
  EXPECT_FALSE(subscriptionUpdatePending());
  markStreamFresh(true);
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns1/*"));
  EXPECT_TRUE(req->initial_resource_versions().empty());
}

TEST_F(DeltaSubscriptionStateTestBlank, PrefixGlobInRemovedResourcesClearsCollection) {
  updateSubscriptionInterest({"ns1/*", "ns1/b", "ns2/*"}, {});
  getNextRequestAckless();
  deliverSimpleDiscoveryResponse(
      {{"ns1/a", "1"}, {"ns1/b", "2"}, {"ns1/c", "3"}, {"ns1/sub/d", "4"}, {"ns2/e", "5"}}, {},
      "d1");

  // The members of ns1/* are removed with it, except ns1/b which is also subscribed by name.
  EXPECT_CALL(*ttl_timer_, disableTimer());
  EXPECT_EQ(
      Grpc::Status::WellKnownGrpcStatus::Ok,
      deliverDiscoveryResponseExpectingRemoved({}, {"ns1/*"}, "d2", {"ns1/*", "ns1/a", "ns1/c"})
          .error_detail_.code());
  EXPECT_FALSE(subscriptionUpdatePending());
  markStreamFresh(true);
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns1/*", "ns1/b", "ns2/*"));
  EXPECT_THAT(req->initial_resource_versions(),
              UnorderedElementsAre(Pair("ns1/b", "2"), Pair("ns2/e", "5")));

  // The glob is still subscribed, so a later member is tracked again.
  deliverSimpleDiscoveryResponse({{"ns1/f", "6"}}, {}, "d3");
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->initial_resource_versions(),
              UnorderedElementsAre(Pair("ns1/b", "2"), Pair("ns1/f", "6"), Pair("ns2/e", "5")));
}

TEST_F(DeltaSubscriptionStateTestBlank, PrefixGlobInRemovedResourcesClearsWildcardAndAmbiguous) {
  updateSubscriptionInterest({WildcardStr, "ns1/c"}, {});
  getNextRequestAckless();
  deliverSimpleDiscoveryResponse({{"ns1/a", "1"}, {"ns1/c", "2"}, {"ns2/b", "3"}}, {}, "d1");
  // ns1/c becomes ambiguous and ns1/a stays a wildcard resource once ns1/* is added.
  updateSubscriptionInterest({}, {"ns1/c"});
  getNextRequestAckless();
  updateSubscriptionInterest({"ns1/*"}, {});
  getNextRequestAckless();

  // ns1/a is updated in the same response, so it is left to that update.
  EXPECT_CALL(*ttl_timer_, disableTimer());
  EXPECT_EQ(Grpc::Status::WellKnownGrpcStatus::Ok,
            deliverDiscoveryResponseExpectingRemoved({{"ns1/a", "4"}}, {"ns1/*"}, "d2",
                                                     {"ns1/*", "ns1/c"})
                .error_detail_.code());
  markStreamFresh(true);
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->initial_resource_versions(),
              UnorderedElementsAre(Pair("ns1/a", "4"), Pair("ns2/b", "3")));
}

TEST_F(DeltaSubscriptionStateTestBlank, PrefixGlobInRemovedResourcesClearsMemberTtls) {
  updateSubscriptionInterest({"ns1/*"}, {});
  getNextRequestAckless();
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> resources;
  auto* resource = resources.Add();
  resource->set_name("ns1/a");
  resource->set_version("1");
  resource->mutable_resource();
  resource->mutable_ttl()->set_seconds(1);
  {
    EXPECT_CALL(*ttl_timer_, enabled());
    EXPECT_CALL(*ttl_timer_, enableTimer(_, _));
    deliverDiscoveryResponse(resources, {}, "d1", "n1", true, 1);
  }

  // No TTL is left once ns1/a is removed with ns1/*.
  EXPECT_CALL(*ttl_timer_, disableTimer());
  deliverDiscoveryResponse({}, populateRepeatedString({"ns1/*"}), "d2");
}

TEST_F(DeltaSubscriptionStateTestBlank, PrefixGlobNamedResourceIsRejected) {
  updateSubscriptionInterest({"ns1/*"}, {});
  getNextRequestAckless();
  for (const std::string name : {"ns1/*", "/*"}) {
    UpdateAck ack = deliverDiscoveryResponse(
        populateRepeatedResource({{name, "1"}, {"ns1/a", "1"}}), {}, "d1", std::nullopt, false);
    EXPECT_EQ(
        fmt::format("resource name {} ending in '/*' is a glob collection, not a resource", name),
        ack.error_detail_.message());
  }
  markStreamFresh(true);
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns1/*"));
  EXPECT_TRUE(req->initial_resource_versions().empty());
}

TEST_F(DeltaSubscriptionStateTestBlank, EmptyPrefixGlobIsNotSubscribed) {
  EXPECT_ENVOY_BUG(updateSubscriptionInterest({"/*"}, {}),
                   "the \"/*\" glob is invalid and is not subscribed to");
  updateSubscriptionInterest({"ns1/*"}, {});
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns1/*"));

  // Unsubscribing it is a no-op.
  updateSubscriptionInterest({}, {"/*"});
  EXPECT_FALSE(subscriptionUpdatePending());
}

TEST_F(DeltaSubscriptionStateTestBlank, PrefixGlobDoesNotMatchEmptyId) {
  updateSubscriptionInterest({"ns1/*"}, {});
  getNextRequestAckless();
  deliverSimpleDiscoveryResponse({{"ns1/", "1"}, {"ns1/a", "2"}}, {}, "d1");
  markStreamFresh(true);
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->initial_resource_versions(), UnorderedElementsAre(Pair("ns1/a", "2")));
}

TEST_F(LegacyWildcardDeltaSubscriptionStateTestBlank,
       UnsubscribingLegacyWildcardMovesCoveredResourcesToPrefixGlob) {
  // The first request is the legacy wildcard.
  EXPECT_TRUE(getNextRequestAckless()->resource_names_subscribe().empty());
  deliverSimpleDiscoveryResponse({{"ns1/a", "1"}, {"ns2/b", "2"}}, {}, "d1");

  updateSubscriptionInterest({"ns1/*"}, {});
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns1/*"));

  EXPECT_CALL(*ttl_timer_, disableTimer());
  updateSubscriptionInterest({}, {WildcardStr});
  getNextRequestAckless();
  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns1/*"));
  EXPECT_THAT(req->initial_resource_versions(), UnorderedElementsAre(Pair("ns1/a", "1")));
}

class PrefixGlobDisabledDeltaSubscriptionStateTest : public DeltaSubscriptionStateTestBase {
public:
  PrefixGlobDisabledDeltaSubscriptionStateTest() : DeltaSubscriptionStateTestBase(TypeUrl) {
    // The flag is read when the state is created, so recreate it.
    scoped_runtime_.mergeValues({{"envoy.restart_features.xds_prefix_glob_subscription", "false"}});
    ttl_timer_ = new Event::MockTimer(&dispatcher_);
    state_ = std::make_unique<Envoy::Config::XdsMux::DeltaSubscriptionState>(
        TypeUrl, callbacks_, dispatcher_, XdsConfigTrackerOptRef(), true);
  }

  TestScopedRuntime scoped_runtime_;
};

TEST_F(PrefixGlobDisabledDeltaSubscriptionStateTest, PrefixGlobIsPlainResourceName) {
  updateSubscriptionInterest({"ns1/*"}, {});
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns1/*"));
  deliverSimpleDiscoveryResponse({{"ns1/*", "1"}, {"ns1/a", "2"}}, {}, "d1");

  markStreamFresh(true);
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_subscribe(), UnorderedElementsAre("ns1/*"));
  EXPECT_THAT(req->initial_resource_versions(), UnorderedElementsAre(Pair("ns1/*", "1")));

  // Unsubscribing it drops no other resource.
  updateSubscriptionInterest({}, {"ns1/*"});
  req = getNextRequestAckless();
  EXPECT_THAT(req->resource_names_unsubscribe(), UnorderedElementsAre("ns1/*"));
}

TEST_F(PrefixGlobDisabledDeltaSubscriptionStateTest, PrefixGlobAliasIsPlainAlias) {
  updateSubscriptionInterest({"ns1/*"}, {});
  getNextRequestAckless();
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> resources;
  auto* resource = resources.Add();
  resource->set_name("canonical");
  resource->set_version("1");
  resource->add_aliases("ns1/*");
  resource->mutable_resource();
  EXPECT_CALL(*ttl_timer_, disableTimer());
  // Not NACKed: with prefix globs disabled, "ns1/*" is a plain requested alias.
  deliverDiscoveryResponse(resources, {}, "d1");

  markStreamFresh(true);
  auto req = getNextRequestAckless();
  EXPECT_THAT(req->initial_resource_versions(), UnorderedElementsAre(Pair("canonical", "1")));
}

} // namespace
} // namespace Config
} // namespace Envoy
