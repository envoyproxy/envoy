#include <memory>

#include "envoy/common/exception.h"
#include "envoy/config/endpoint/v3/endpoint.pb.h"
#include "envoy/config/endpoint/v3/endpoint.pb.validate.h"
#include "envoy/extensions/transport_sockets/tls/v3/secret.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/secret.pb.validate.h"
#include "envoy/service/discovery/v3/discovery.pb.h"
#include "envoy/stats/scope.h"

#include "source/extensions/config_subscription/grpc/eds_resources_cache_impl.h"
#include "source/extensions/config_subscription/grpc/watch_map.h"

#include "test/mocks/config/custom_config_validators.h"
#include "test/mocks/config/eds_resources_cache.h"
#include "test/mocks/config/mocks.h"
#include "test/mocks/event/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using ::testing::_;
using ::testing::An;
using ::testing::AtMost;
using ::testing::NiceMock;
using ::testing::Return;
using ::testing::Throw;

namespace Envoy {
namespace Config {
namespace {

void expectDeltaUpdate(
    MockSubscriptionCallbacks& callbacks,
    const std::vector<envoy::config::endpoint::v3::ClusterLoadAssignment>& expected_resources,
    const std::vector<std::string>& expected_removals, const std::string& version) {
  EXPECT_CALL(callbacks, onConfigUpdate(_, _, _))
      .WillOnce([expected_resources, expected_removals,
                 version](const std::vector<DecodedResourceRef>& gotten_resources,
                          const Protobuf::RepeatedPtrField<std::string>& removed_resources,
                          const std::string&) {
        EXPECT_EQ(expected_resources.size(), gotten_resources.size());
        for (size_t i = 0; i < expected_resources.size(); i++) {
          EXPECT_EQ(gotten_resources[i].get().version(), version);
          EXPECT_TRUE(
              TestUtility::protoEqual(gotten_resources[i].get().resource(), expected_resources[i]));
          EXPECT_NE(gotten_resources[i].get().resource().GetArena(), nullptr);
          if (i > 0) {
            EXPECT_EQ(gotten_resources[i].get().resource().GetArena(),
                      gotten_resources[0].get().resource().GetArena());
          }
        }
        EXPECT_EQ(expected_removals.size(), removed_resources.size());
        for (size_t i = 0; i < expected_removals.size(); i++) {
          EXPECT_EQ(expected_removals[i], removed_resources[i]);
        }
        return absl::OkStatus();
      });
}

// expectDeltaAndSotwUpdate() EXPECTs two birds with one function call: we want to cover both SotW
// and delta, which, while mechanically different, can behave identically for our testing purposes.
// Specifically, as a simplification for these tests, every still-present resource is updated in
// every update. Therefore, a resource can never show up in the SotW update but not the delta
// update. We can therefore use the same expected_resources for both.
void expectDeltaAndSotwUpdate(
    MockSubscriptionCallbacks& callbacks,
    const std::vector<envoy::config::endpoint::v3::ClusterLoadAssignment>& expected_resources,
    const std::vector<std::string>& expected_removals, const std::string& version) {
  EXPECT_CALL(callbacks, onConfigUpdate(_, version))
      .WillOnce([expected_resources](const std::vector<DecodedResourceRef>& gotten_resources,
                                     const std::string&) {
        EXPECT_EQ(expected_resources.size(), gotten_resources.size());
        for (size_t i = 0; i < expected_resources.size(); i++) {
          EXPECT_TRUE(
              TestUtility::protoEqual(gotten_resources[i].get().resource(), expected_resources[i]));
          EXPECT_NE(gotten_resources[i].get().resource().GetArena(), nullptr);
          if (i > 0) {
            EXPECT_EQ(gotten_resources[i].get().resource().GetArena(),
                      gotten_resources[0].get().resource().GetArena());
          }
        }
        return absl::OkStatus();
      });
  expectDeltaUpdate(callbacks, expected_resources, expected_removals, version);
}

void expectNoUpdate(MockSubscriptionCallbacks& callbacks, const std::string& version) {
  EXPECT_CALL(callbacks, onConfigUpdate(_, version)).Times(0);
  EXPECT_CALL(callbacks, onConfigUpdate(_, _, version)).Times(0);
}

void expectEmptySotwNoDeltaUpdate(MockSubscriptionCallbacks& callbacks,
                                  const std::string& version) {
  EXPECT_CALL(callbacks, onConfigUpdate(_, version))
      .WillOnce([](const std::vector<DecodedResourceRef>& gotten_resources, const std::string&) {
        EXPECT_EQ(gotten_resources.size(), 0);
        return absl::OkStatus();
      });
  EXPECT_CALL(callbacks, onConfigUpdate(_, _, version)).Times(0);
}

Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource>
wrapInResource(const Protobuf::RepeatedPtrField<Protobuf::Any>& anys, const std::string& version) {
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> ret;
  for (const auto& a : anys) {
    envoy::config::endpoint::v3::ClusterLoadAssignment cur_endpoint;
    std::ignore = a.UnpackTo(&cur_endpoint);
    auto* cur_resource = ret.Add();
    cur_resource->set_name(cur_endpoint.cluster_name());
    cur_resource->mutable_resource()->CopyFrom(a);
    cur_resource->set_version(version);
  }
  return ret;
}

void doDeltaUpdate(WatchMap& watch_map,
                   const Protobuf::RepeatedPtrField<Protobuf::Any>& sotw_resources,
                   const std::vector<std::string>& removed_names, const std::string& version) {

  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> delta_resources =
      wrapInResource(sotw_resources, version);
  Protobuf::RepeatedPtrField<std::string> removed_names_proto;
  for (const auto& n : removed_names) {
    *removed_names_proto.Add() = n;
  }
  watch_map.onConfigUpdate(delta_resources, removed_names_proto, version);
}

// Similar to expectDeltaAndSotwUpdate(), but making the onConfigUpdate() happen, rather than
// EXPECT-ing it.
void doDeltaAndSotwUpdate(WatchMap& watch_map,
                          const Protobuf::RepeatedPtrField<Protobuf::Any>& sotw_resources,
                          const std::vector<std::string>& removed_names,
                          const std::string& version) {
  watch_map.onConfigUpdate(sotw_resources, version);
  doDeltaUpdate(watch_map, sotw_resources, removed_names, version);
}

// Tests the simple case of a single watch. Checks that the watch will not be told of updates to
// resources it doesn't care about. Checks that the watch can later decide it does care about them,
// and then receive subsequent updates to them.
TEST(WatchMapTest, Basic) {
  MockSubscriptionCallbacks callbacks;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder("cluster_name");
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<Event::MockDispatcher> dispatcher;
  WatchMap watch_map("ClusterLoadAssignmentType", &config_validators, {}, dispatcher,
                     /*is_delta=*/false);
  Watch* watch = watch_map.addWatch(callbacks, resource_decoder);

  {
    // nothing is interested, so become wildcard watch
    // should callback with empty resource
    expectDeltaAndSotwUpdate(callbacks, {}, {}, "version1");
    doDeltaAndSotwUpdate(watch_map, {}, {}, "version1");
  }
  {
    // The watch is interested in Alice and Bob...
    absl::flat_hash_set<std::string> update_to({"alice", "bob"});
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch, update_to);
    EXPECT_EQ(update_to, added_removed.added_);
    EXPECT_TRUE(added_removed.removed_.empty());

    // ...the update is going to contain Bob and Carol...
    Protobuf::RepeatedPtrField<Protobuf::Any> updated_resources;
    envoy::config::endpoint::v3::ClusterLoadAssignment bob;
    bob.set_cluster_name("bob");
    std::ignore = updated_resources.Add()->PackFrom(bob);
    envoy::config::endpoint::v3::ClusterLoadAssignment carol;
    carol.set_cluster_name("carol");
    std::ignore = updated_resources.Add()->PackFrom(carol);

    // ...so the watch should receive only Bob.
    std::vector<envoy::config::endpoint::v3::ClusterLoadAssignment> expected_resources;
    expected_resources.push_back(bob);

    expectDeltaAndSotwUpdate(callbacks, expected_resources, {}, "version1");
    doDeltaAndSotwUpdate(watch_map, updated_resources, {}, "version1");
  }
  {
    // The watch is now interested in Bob, Carol, Dave, Eve...
    absl::flat_hash_set<std::string> update_to({"bob", "carol", "dave", "eve"});
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch, update_to);
    EXPECT_EQ(absl::flat_hash_set<std::string>({"carol", "dave", "eve"}), added_removed.added_);
    EXPECT_EQ(absl::flat_hash_set<std::string>({"alice"}), added_removed.removed_);

    // ...the update is going to contain Alice, Carol, Dave...
    Protobuf::RepeatedPtrField<Protobuf::Any> updated_resources;
    envoy::config::endpoint::v3::ClusterLoadAssignment alice;
    alice.set_cluster_name("alice");
    std::ignore = updated_resources.Add()->PackFrom(alice);
    envoy::config::endpoint::v3::ClusterLoadAssignment carol;
    carol.set_cluster_name("carol");
    std::ignore = updated_resources.Add()->PackFrom(carol);
    envoy::config::endpoint::v3::ClusterLoadAssignment dave;
    dave.set_cluster_name("dave");
    std::ignore = updated_resources.Add()->PackFrom(dave);

    // ...so the watch should receive only Carol and Dave.
    std::vector<envoy::config::endpoint::v3::ClusterLoadAssignment> expected_resources;
    expected_resources.push_back(carol);
    expected_resources.push_back(dave);

    expectDeltaAndSotwUpdate(callbacks, expected_resources, {"bob"}, "version2");
    doDeltaAndSotwUpdate(watch_map, updated_resources, {"bob"}, "version2");
  }
}

// Checks the following:
// First watch on a resource name ==> updateWatchInterest() returns "add it to subscription"
// Second watch on that name ==> updateWatchInterest() returns nothing about that name
// Original watch loses interest ==> nothing
// Second watch also loses interest ==> "remove it from subscription"
// NOTE: we need the resource name "dummy" to keep either watch from ever having no names watched,
// which is treated as interest in all names.
TEST(WatchMapTest, Overlap) {
  MockSubscriptionCallbacks callbacks1;
  MockSubscriptionCallbacks callbacks2;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder("cluster_name");
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<Event::MockDispatcher> dispatcher;
  WatchMap watch_map("ClusterLoadAssignmentType", &config_validators, {}, dispatcher,
                     /*is_delta=*/false);
  Watch* watch1 = watch_map.addWatch(callbacks1, resource_decoder);
  Watch* watch2 = watch_map.addWatch(callbacks2, resource_decoder);

  Protobuf::RepeatedPtrField<Protobuf::Any> updated_resources;
  envoy::config::endpoint::v3::ClusterLoadAssignment alice;
  alice.set_cluster_name("alice");
  std::ignore = updated_resources.Add()->PackFrom(alice);

  // First watch becomes interested.
  {
    absl::flat_hash_set<std::string> update_to({"alice", "dummy"});
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch1, update_to);
    EXPECT_EQ(update_to, added_removed.added_); // add to subscription
    EXPECT_TRUE(added_removed.removed_.empty());
    watch_map.updateWatchInterest(watch2, {"dummy"});

    // *Only* first watch receives update.
    expectDeltaAndSotwUpdate(callbacks1, {alice}, {}, "version1");
    expectNoUpdate(callbacks2, "version1");
    doDeltaAndSotwUpdate(watch_map, updated_resources, {}, "version1");
  }
  // Second watch becomes interested.
  {
    absl::flat_hash_set<std::string> update_to({"alice", "dummy"});
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch2, update_to);
    EXPECT_TRUE(added_removed.added_.empty()); // nothing happens
    EXPECT_TRUE(added_removed.removed_.empty());

    // Both watches receive update.
    expectDeltaAndSotwUpdate(callbacks1, {alice}, {}, "version2");
    expectDeltaAndSotwUpdate(callbacks2, {alice}, {}, "version2");
    doDeltaAndSotwUpdate(watch_map, updated_resources, {}, "version2");
  }
  // First watch loses interest.
  {
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch1, {"dummy"});
    EXPECT_TRUE(added_removed.added_.empty()); // nothing happens
    EXPECT_TRUE(added_removed.removed_.empty());

    // Both watches receive the update. For watch2, this is obviously desired.
    expectDeltaAndSotwUpdate(callbacks2, {alice}, {}, "version3");
    // For watch1, it's more subtle: the WatchMap sees that this update has no
    // resources watch1 cares about, but also knows that watch1 previously had
    // some resources. So, it must inform watch1 that it now has no resources.
    // (SotW only: delta's explicit removals avoid the need for this guessing.)
    expectEmptySotwNoDeltaUpdate(callbacks1, "version3");
    doDeltaAndSotwUpdate(watch_map, updated_resources, {}, "version3");
  }
  // Second watch loses interest.
  {
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch2, {"dummy"});
    EXPECT_TRUE(added_removed.added_.empty());
    EXPECT_EQ(absl::flat_hash_set<std::string>({"alice"}),
              added_removed.removed_); // remove from subscription
  }
}

// Checks that a resource is added to the cache the first time it is received,
// and removed when there's no more interest.
TEST(WatchMapTest, CacheResourceAddResource) {
  MockSubscriptionCallbacks callbacks1;
  MockSubscriptionCallbacks callbacks2;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder("cluster_name");
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<MockEdsResourcesCache> eds_resources_cache;
  const std::string eds_type_url =
      Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>();
  NiceMock<Event::MockDispatcher> dispatcher;
  WatchMap watch_map(eds_type_url, &config_validators,
                     makeOptRef<EdsResourcesCache>(eds_resources_cache), dispatcher,
                     /*is_delta=*/false);
  // The test uses 2 watchers to ensure that interest is kept regardless of
  // which watcher was the first to add a watch for the assignment.
  Watch* watch1 = watch_map.addWatch(callbacks1, resource_decoder);
  Watch* watch2 = watch_map.addWatch(callbacks2, resource_decoder);

  Protobuf::RepeatedPtrField<Protobuf::Any> updated_resources;
  envoy::config::endpoint::v3::ClusterLoadAssignment alice;
  alice.set_cluster_name("alice");
  std::ignore = updated_resources.Add()->PackFrom(alice);

  // First watch becomes interested.
  {
    absl::flat_hash_set<std::string> update_to({"alice", "dummy"});
    // "alice" isn't known - no need to remove from the cache.
    EXPECT_CALL(eds_resources_cache, removeResource("alice")).Times(0);
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch1, update_to);
    EXPECT_EQ(update_to, added_removed.added_); // add to subscription
    EXPECT_TRUE(added_removed.removed_.empty());
    watch_map.updateWatchInterest(watch2, {"dummy"});

    // *Only* first watch receives update.
    expectDeltaAndSotwUpdate(callbacks1, {alice}, {}, "version1");
    expectNoUpdate(callbacks2, "version1");
    // A call for SotW and a call for Delta to the cache's setResource method.
    EXPECT_CALL(eds_resources_cache, setResource("alice", ProtoEq(alice), _)).Times(2);
    doDeltaAndSotwUpdate(watch_map, updated_resources, {}, "version1");
  }
  // Second watch becomes interested.
  {
    absl::flat_hash_set<std::string> update_to({"alice", "dummy"});
    // "alice" is known, and there's still interest - no removal.
    EXPECT_CALL(eds_resources_cache, removeResource("alice")).Times(0);
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch2, update_to);
    EXPECT_TRUE(added_removed.added_.empty()); // nothing happens
    EXPECT_TRUE(added_removed.removed_.empty());

    // Both watches receive update.
    expectDeltaAndSotwUpdate(callbacks1, {alice}, {}, "version2");
    expectDeltaAndSotwUpdate(callbacks2, {alice}, {}, "version2");
    // A call for SotW and a call for Delta to the cache's setResource method.
    EXPECT_CALL(eds_resources_cache, setResource("alice", ProtoEq(alice), _)).Times(2);
    doDeltaAndSotwUpdate(watch_map, updated_resources, {}, "version2");
  }
  // First watch loses interest.
  {
    // "alice" is known, and there's still interest - no removal.
    EXPECT_CALL(eds_resources_cache, removeResource("alice")).Times(0);
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch1, {"dummy"});
    EXPECT_TRUE(added_removed.added_.empty()); // nothing happens
    EXPECT_TRUE(added_removed.removed_.empty());

    // Both watches receive the update. For watch2, this is obviously desired.
    expectDeltaAndSotwUpdate(callbacks2, {alice}, {}, "version3");
    // For watch1, it's more subtle: the WatchMap sees that this update has no
    // resources watch1 cares about, but also knows that watch1 previously had
    // some resources. So, it must inform watch1 that it now has no resources.
    // (SotW only: delta's explicit removals avoid the need for this guessing.)
    expectEmptySotwNoDeltaUpdate(callbacks1, "version3");
    // A call for SotW and a call for Delta to the cache's setResource method.
    EXPECT_CALL(eds_resources_cache, setResource("alice", ProtoEq(alice), _)).Times(2);
    doDeltaAndSotwUpdate(watch_map, updated_resources, {}, "version3");
  }
  // Second watch loses interest.
  {
    // A call for the cache's removeResource method as there's no more
    // interest in "alice".
    EXPECT_CALL(eds_resources_cache, removeResource("alice"));
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch2, {"dummy"});
    EXPECT_TRUE(added_removed.added_.empty());
    EXPECT_EQ(absl::flat_hash_set<std::string>({"alice"}),
              added_removed.removed_); // remove from subscription
  }
}

// Checks that removing watched resources incrementally via the two-argument updateWatchInterest()
// cleans up the EDS cache when the last watch loses interest.
TEST(WatchMapTest, EdsResourcesCacheIncrementalUpdate) {
  MockSubscriptionCallbacks callbacks1;
  MockSubscriptionCallbacks callbacks2;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder("cluster_name");
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<MockEdsResourcesCache> eds_resources_cache;
  const std::string eds_type_url =
      Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>();
  NiceMock<Event::MockDispatcher> dispatcher;
  WatchMap watch_map(eds_type_url, &config_validators,
                     makeOptRef<EdsResourcesCache>(eds_resources_cache), dispatcher,
                     /*is_delta=*/false);
  Watch* watch1 = watch_map.addWatch(callbacks1, resource_decoder);
  Watch* watch2 = watch_map.addWatch(callbacks2, resource_decoder);

  Protobuf::RepeatedPtrField<Protobuf::Any> updated_resources;
  envoy::config::endpoint::v3::ClusterLoadAssignment alice;
  alice.set_cluster_name("alice");
  std::ignore = updated_resources.Add()->PackFrom(alice);

  // Both watches add interest in alice incrementally.
  watch_map.updateWatchInterest(watch1, {"alice"}, {});
  watch_map.updateWatchInterest(watch2, {"alice"}, {});

  // Deliver alice: cached via setResource.
  expectDeltaAndSotwUpdate(callbacks1, {alice}, {}, "version1");
  expectDeltaAndSotwUpdate(callbacks2, {alice}, {}, "version1");
  EXPECT_CALL(eds_resources_cache, setResource("alice", ProtoEq(alice), _)).Times(2);
  doDeltaAndSotwUpdate(watch_map, updated_resources, {}, "version1");

  // First watch removes alice while adding bob. Because watch2 still watches alice, alice is NOT
  // removed from the cache.
  EXPECT_CALL(eds_resources_cache, removeResource("alice")).Times(0);
  AddedRemoved added_removed1 = watch_map.updateWatchInterest(watch1, {"bob"}, {"alice"});
  EXPECT_EQ(absl::flat_hash_set<std::string>({"bob"}), added_removed1.added_);
  EXPECT_TRUE(added_removed1.removed_.empty());

  // Second watch removes alice incrementally. Now alice has no remaining watchers, so it is
  // removed from the cache.
  EXPECT_CALL(eds_resources_cache, removeResource("alice"));
  AddedRemoved added_removed2 = watch_map.updateWatchInterest(watch2, {}, {"alice"});
  EXPECT_TRUE(added_removed2.added_.empty());
  EXPECT_EQ(absl::flat_hash_set<std::string>({"alice"}), added_removed2.removed_);
}

// These are regression tests for #11877, validate that when two watches point at the same
// watched resource, and an update to one of the watches removes one or both of them, that
// WatchMap defers deletes and doesn't crash.
class SameWatchRemoval : public testing::Test {
public:
  SameWatchRemoval()
      : watch_map_("ClusterLoadAssignmentType", &config_validators, {}, dispatcher_,
                   /*is_delta=*/false) {}

  void SetUp() override {
    envoy::config::endpoint::v3::ClusterLoadAssignment alice;
    alice.set_cluster_name("alice");
    std::ignore = updated_resources_.Add()->PackFrom(alice);
    watch1_ = watch_map_.addWatch(callbacks1_, resource_decoder_);
    watch2_ = watch_map_.addWatch(callbacks2_, resource_decoder_);
    watch_map_.updateWatchInterest(watch1_, {"alice"});
    watch_map_.updateWatchInterest(watch2_, {"alice"});
  }

  absl::Status removeAllInterest() {
    EXPECT_FALSE(watch_cb_invoked_);
    watch_cb_invoked_ = true;
    // removeWatch() requires the watch's resource names to have been drained first (see the
    // contract on WatchMap::removeWatch); the real muxes do this via updateWatch(..., {}, {}).
    // Draining here also avoids leaving dangling watch pointers in watch_interest_.
    watch_map_.updateWatchInterest(watch1_, {});
    watch_map_.updateWatchInterest(watch2_, {});
    watch_map_.removeWatch(watch1_);
    watch_map_.removeWatch(watch2_);
    return absl::OkStatus();
  }

  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder_{"cluster_name"};
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<Event::MockDispatcher> dispatcher_;
  WatchMap watch_map_;
  NiceMock<MockSubscriptionCallbacks> callbacks1_;
  MockSubscriptionCallbacks callbacks2_;
  Protobuf::RepeatedPtrField<Protobuf::Any> updated_resources_;
  Watch* watch1_;
  Watch* watch2_;
  bool watch_cb_invoked_{};
};

TEST_F(SameWatchRemoval, SameWatchRemovalSotw) {
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, _)).Times(AtMost(1)).WillRepeatedly([this] {
    return removeAllInterest();
  });
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, _)).Times(AtMost(1)).WillRepeatedly([this] {
    return removeAllInterest();
  });
  watch_map_.onConfigUpdate(updated_resources_, "version1");
}

TEST_F(SameWatchRemoval, SameWatchRemovalDeltaAdd) {
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> delta_resources =
      wrapInResource(updated_resources_, "version1");
  Protobuf::RepeatedPtrField<std::string> removed_names_proto;

  EXPECT_CALL(callbacks1_, onConfigUpdate(_, _, _)).Times(AtMost(1)).WillRepeatedly([this] {
    return removeAllInterest();
  });
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, _, _)).Times(AtMost(1)).WillRepeatedly([this] {
    return removeAllInterest();
  });
  watch_map_.onConfigUpdate(delta_resources, removed_names_proto, "version1");
}

TEST_F(SameWatchRemoval, SameWatchRemovalDeltaRemove) {
  Protobuf::RepeatedPtrField<std::string> removed_names_proto;
  *removed_names_proto.Add() = "alice";
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, _, _)).Times(AtMost(1)).WillRepeatedly([this] {
    return removeAllInterest();
  });
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, _, _)).Times(AtMost(1)).WillRepeatedly([this] {
    return removeAllInterest();
  });
  watch_map_.onConfigUpdate({}, removed_names_proto, "version1");
}

// Checks the following:
// First watch on a resource name ==> updateWatchInterest() returns "add it to subscription"
// Watch loses interest ==> "remove it from subscription"
// Second watch on that name ==> "add it to subscription"
// NOTE: we need the resource name "dummy" to keep either watch from ever having no names watched,
// which is treated as interest in all names.
TEST(WatchMapTest, AddRemoveAdd) {
  MockSubscriptionCallbacks callbacks1;
  MockSubscriptionCallbacks callbacks2;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder("cluster_name");
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<Event::MockDispatcher> dispatcher;
  WatchMap watch_map("ClusterLoadAssignmentType", &config_validators, {}, dispatcher,
                     /*is_delta=*/false);
  Watch* watch1 = watch_map.addWatch(callbacks1, resource_decoder);
  Watch* watch2 = watch_map.addWatch(callbacks2, resource_decoder);

  Protobuf::RepeatedPtrField<Protobuf::Any> updated_resources;
  envoy::config::endpoint::v3::ClusterLoadAssignment alice;
  alice.set_cluster_name("alice");
  std::ignore = updated_resources.Add()->PackFrom(alice);

  // First watch becomes interested.
  {
    absl::flat_hash_set<std::string> update_to({"alice", "dummy"});
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch1, update_to);
    EXPECT_EQ(update_to, added_removed.added_); // add to subscription
    EXPECT_TRUE(added_removed.removed_.empty());
    watch_map.updateWatchInterest(watch2, {"dummy"});

    // *Only* first watch receives update.
    expectDeltaAndSotwUpdate(callbacks1, {alice}, {}, "version1");
    expectNoUpdate(callbacks2, "version1");
    doDeltaAndSotwUpdate(watch_map, updated_resources, {}, "version1");
  }
  // First watch loses interest.
  {
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch1, {"dummy"});
    EXPECT_TRUE(added_removed.added_.empty());
    EXPECT_EQ(absl::flat_hash_set<std::string>({"alice"}),
              added_removed.removed_); // remove from subscription

    // (The xDS client should have responded to updateWatchInterest()'s return value by removing
    // Alice from the subscription, so onConfigUpdate() calls should be impossible right now.)
  }
  // Second watch becomes interested.
  {
    absl::flat_hash_set<std::string> update_to({"alice", "dummy"});
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch2, update_to);
    EXPECT_EQ(absl::flat_hash_set<std::string>({"alice"}),
              added_removed.added_); // add to subscription
    EXPECT_TRUE(added_removed.removed_.empty());

    // Both watches receive the update. For watch2, this is obviously desired.
    expectDeltaAndSotwUpdate(callbacks2, {alice}, {}, "version2");
    // For watch1, it's more subtle: the WatchMap sees that this update has no
    // resources watch1 cares about, but also knows that watch1 previously had
    // some resources. So, it must inform watch1 that it now has no resources.
    // (SotW only: delta's explicit removals avoid the need for this guessing.)
    expectEmptySotwNoDeltaUpdate(callbacks1, "version2");
    doDeltaAndSotwUpdate(watch_map, updated_resources, {}, "version2");
  }
}

// Tests that nothing breaks if an update arrives that we entirely do not care about.
TEST(WatchMapTest, UninterestingUpdate) {
  MockSubscriptionCallbacks callbacks;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder("cluster_name");
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<Event::MockDispatcher> dispatcher;
  WatchMap watch_map("ClusterLoadAssignmentType", &config_validators, {}, dispatcher,
                     /*is_delta=*/false);
  Watch* watch = watch_map.addWatch(callbacks, resource_decoder);
  watch_map.updateWatchInterest(watch, {"alice"});

  Protobuf::RepeatedPtrField<Protobuf::Any> alice_update;
  envoy::config::endpoint::v3::ClusterLoadAssignment alice;
  alice.set_cluster_name("alice");
  std::ignore = alice_update.Add()->PackFrom(alice);

  Protobuf::RepeatedPtrField<Protobuf::Any> bob_update;
  envoy::config::endpoint::v3::ClusterLoadAssignment bob;
  bob.set_cluster_name("bob");
  std::ignore = bob_update.Add()->PackFrom(bob);

  // We are watching for alice, and an update for just bob arrives. It should be ignored.
  expectNoUpdate(callbacks, "version1");
  doDeltaAndSotwUpdate(watch_map, bob_update, {}, "version1");
  ::testing::Mock::VerifyAndClearExpectations(&callbacks);

  // The server sends an update adding alice and removing bob. We pay attention only to alice.
  expectDeltaAndSotwUpdate(callbacks, {alice}, {}, "version2");
  doDeltaAndSotwUpdate(watch_map, alice_update, {}, "version2");
  ::testing::Mock::VerifyAndClearExpectations(&callbacks);

  // The server sends an update removing alice and adding bob. We pay attention only to alice.
  expectDeltaAndSotwUpdate(callbacks, {}, {"alice"}, "version3");
  doDeltaAndSotwUpdate(watch_map, bob_update, {"alice"}, "version3");
  ::testing::Mock::VerifyAndClearExpectations(&callbacks);

  // Clean removal of the watch: first update to "interested in nothing", then remove.
  watch_map.updateWatchInterest(watch, {});
  watch_map.removeWatch(watch);

  // Finally, test that calling onConfigUpdate on a map with no watches doesn't break.
  doDeltaAndSotwUpdate(watch_map, bob_update, {}, "version4");
}

// Tests that a watch that specifies no particular resource interest is treated as interested in
// everything.
TEST(WatchMapTest, WatchingEverything) {
  MockSubscriptionCallbacks callbacks1;
  MockSubscriptionCallbacks callbacks2;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder("cluster_name");
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<Event::MockDispatcher> dispatcher;
  WatchMap watch_map("ClusterLoadAssignmentType", &config_validators, {}, dispatcher,
                     /*is_delta=*/false);
  /*Watch* watch1 = */ watch_map.addWatch(callbacks1, resource_decoder);
  Watch* watch2 = watch_map.addWatch(callbacks2, resource_decoder);
  // watch1 never specifies any names, and so is treated as interested in everything.
  watch_map.updateWatchInterest(watch2, {"alice"});

  Protobuf::RepeatedPtrField<Protobuf::Any> updated_resources;
  envoy::config::endpoint::v3::ClusterLoadAssignment alice;
  alice.set_cluster_name("alice");
  std::ignore = updated_resources.Add()->PackFrom(alice);
  envoy::config::endpoint::v3::ClusterLoadAssignment bob;
  bob.set_cluster_name("bob");
  std::ignore = updated_resources.Add()->PackFrom(bob);

  std::vector<envoy::config::endpoint::v3::ClusterLoadAssignment> expected_resources1;
  expected_resources1.push_back(alice);
  expected_resources1.push_back(bob);
  std::vector<envoy::config::endpoint::v3::ClusterLoadAssignment> expected_resources2;
  expected_resources2.push_back(alice);

  expectDeltaAndSotwUpdate(callbacks1, expected_resources1, {}, "version1");
  expectDeltaAndSotwUpdate(callbacks2, expected_resources2, {}, "version1");
  doDeltaAndSotwUpdate(watch_map, updated_resources, {}, "version1");
}

// Delta onConfigUpdate has some slightly subtle details with how it handles the three cases where
// a watch receives {only updates, updates+removals, only removals} to its resources. This test
// exercise those cases. Also, the removal-only case tests that SotW does call a watch's
// onConfigUpdate even if none of the watch's interested resources are among the updated
// resources. (Which ensures we deliver empty config updates when a resource is dropped.)
TEST(WatchMapTest, DeltaOnConfigUpdate) {
  MockSubscriptionCallbacks callbacks1;
  MockSubscriptionCallbacks callbacks2;
  MockSubscriptionCallbacks callbacks3;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder("cluster_name");
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<Event::MockDispatcher> dispatcher;
  WatchMap watch_map("ClusterLoadAssignmentType", &config_validators, {}, dispatcher,
                     /*is_delta=*/false);
  Watch* watch1 = watch_map.addWatch(callbacks1, resource_decoder);
  Watch* watch2 = watch_map.addWatch(callbacks2, resource_decoder);
  Watch* watch3 = watch_map.addWatch(callbacks3, resource_decoder);
  watch_map.updateWatchInterest(watch1, {"updated"});
  watch_map.updateWatchInterest(watch2, {"updated", "removed"});
  watch_map.updateWatchInterest(watch3, {"removed"});

  // First, create the "removed" resource. We want to test SotW being handed an empty
  // onConfigUpdate. But, if SotW holds no resources, then an update with nothing it cares about
  // will just not trigger any onConfigUpdate at all.
  {
    Protobuf::RepeatedPtrField<Protobuf::Any> prepare_removed;
    envoy::config::endpoint::v3::ClusterLoadAssignment will_be_removed_later;
    will_be_removed_later.set_cluster_name("removed");
    std::ignore = prepare_removed.Add()->PackFrom(will_be_removed_later);
    expectDeltaAndSotwUpdate(callbacks2, {will_be_removed_later}, {}, "version0");
    expectDeltaAndSotwUpdate(callbacks3, {will_be_removed_later}, {}, "version0");
    doDeltaAndSotwUpdate(watch_map, prepare_removed, {}, "version0");
  }

  Protobuf::RepeatedPtrField<Protobuf::Any> update;
  envoy::config::endpoint::v3::ClusterLoadAssignment updated;
  updated.set_cluster_name("updated");
  std::ignore = update.Add()->PackFrom(updated);

  expectDeltaAndSotwUpdate(callbacks1, {updated}, {}, "version1");          // only update
  expectDeltaAndSotwUpdate(callbacks2, {updated}, {"removed"}, "version1"); // update+remove
  expectDeltaAndSotwUpdate(callbacks3, {}, {"removed"}, "version1");        // only remove
  doDeltaAndSotwUpdate(watch_map, update, {"removed"}, "version1");
}

TEST(WatchMapTest, OnConfigUpdateFailed) {
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<Event::MockDispatcher> dispatcher;
  WatchMap watch_map("ClusterLoadAssignmentType", &config_validators, {}, dispatcher,
                     /*is_delta=*/false);
  // calling on empty map doesn't break
  watch_map.onConfigUpdateFailed(ConfigUpdateFailureReason::UpdateRejected, nullptr);

  MockSubscriptionCallbacks callbacks1;
  MockSubscriptionCallbacks callbacks2;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder("cluster_name");
  watch_map.addWatch(callbacks1, resource_decoder);
  watch_map.addWatch(callbacks2, resource_decoder);

  EXPECT_CALL(callbacks1, onConfigUpdateFailed(ConfigUpdateFailureReason::UpdateRejected, nullptr));
  EXPECT_CALL(callbacks2, onConfigUpdateFailed(ConfigUpdateFailureReason::UpdateRejected, nullptr));
  watch_map.onConfigUpdateFailed(ConfigUpdateFailureReason::UpdateRejected, nullptr);
}

// Validate watch behavior when subscribed to xdstp:// glob collections.
TEST(WatchMapTest, OnConfigUpdateXdsTpGlobCollections) {
  MockSubscriptionCallbacks callbacks;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder("cluster_name");
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<Event::MockDispatcher> dispatcher;
  WatchMap watch_map("ClusterLoadAssignmentType", &config_validators, {}, dispatcher,
                     /*is_delta=*/false);
  Watch* watch = watch_map.addWatch(callbacks, resource_decoder);
  watch_map.updateWatchInterest(watch, {"xdstp://foo/bar/baz/*?some=thing&thing=some"});

  // verify update
  {
    // Verify that we pay attention to all matching resources, no matter the order of context
    // params.
    Protobuf::RepeatedPtrField<Protobuf::Any> update;
    envoy::config::endpoint::v3::ClusterLoadAssignment resource1;
    resource1.set_cluster_name("xdstp://foo/bar/baz/a?some=thing&thing=some");
    std::ignore = update.Add()->PackFrom(resource1);
    envoy::config::endpoint::v3::ClusterLoadAssignment resource2;
    resource2.set_cluster_name("xdstp://foo/bar/baz/b?thing=some&some=thing");
    std::ignore = update.Add()->PackFrom(resource2);
    // Ignore non-matching resources.
    envoy::config::endpoint::v3::ClusterLoadAssignment ignored_resource;
    ignored_resource.set_cluster_name("xdstp://foo/bar/baz/c?thing=some");
    std::ignore = update.Add()->PackFrom(ignored_resource);
    ignored_resource.set_cluster_name("xdstp://foo/bar/baz/d");
    std::ignore = update.Add()->PackFrom(ignored_resource);
    ignored_resource.set_cluster_name("xdstp://blah/bar/baz/e");
    std::ignore = update.Add()->PackFrom(ignored_resource);
    ignored_resource.set_cluster_name("whatevs");
    std::ignore = update.Add()->PackFrom(ignored_resource);
    expectDeltaUpdate(callbacks, {resource1, resource2}, {}, "version0");
    doDeltaUpdate(watch_map, update, {}, "version0");
  }
  // verify removal
  {
    Protobuf::RepeatedPtrField<Protobuf::Any> update;
    expectDeltaUpdate(callbacks, {}, {"xdstp://foo/bar/baz/a?thing=some&some=thing"}, "version1");
    doDeltaUpdate(
        watch_map, update,
        {"xdstp://foo/bar/baz/*", "xdstp://foo/bar/baz/a?thing=some&some=thing", "whatevs"},
        "version1");
  }
}

// Validate watch behavior when subscribed to xdstp:// singletons.
TEST(WatchMapTest, OnConfigUpdateXdsTpSingletons) {
  MockSubscriptionCallbacks callbacks;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder("cluster_name");
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<Event::MockDispatcher> dispatcher;
  WatchMap watch_map("ClusterLoadAssignmentType", &config_validators, {}, dispatcher,
                     /*is_delta=*/false);
  Watch* watch = watch_map.addWatch(callbacks, resource_decoder);
  watch_map.updateWatchInterest(watch, {"xdstp://foo/bar/baz?some=thing&thing=some"});

  // verify update
  {
    // Verify that we pay attention to all matching resources, no matter the order of context
    // params.
    Protobuf::RepeatedPtrField<Protobuf::Any> update;
    envoy::config::endpoint::v3::ClusterLoadAssignment resource1;
    resource1.set_cluster_name("xdstp://foo/bar/baz?thing=some&some=thing");
    std::ignore = update.Add()->PackFrom(resource1);
    // Ignore non-matching resources.
    envoy::config::endpoint::v3::ClusterLoadAssignment ignored_resource;
    ignored_resource.set_cluster_name("xdstp://foo/bar/baz/c?thing=some&some=thing");
    std::ignore = update.Add()->PackFrom(ignored_resource);
    ignored_resource.set_cluster_name("xdstp://foo/bar/bazd");
    std::ignore = update.Add()->PackFrom(ignored_resource);
    ignored_resource.set_cluster_name("xdstp://blah/bar/baz/e");
    std::ignore = update.Add()->PackFrom(ignored_resource);
    ignored_resource.set_cluster_name("whatevs");
    std::ignore = update.Add()->PackFrom(ignored_resource);
    expectDeltaUpdate(callbacks, {resource1}, {}, "version0");
    doDeltaUpdate(watch_map, update, {}, "version0");
  }
  // verify removal
  {
    Protobuf::RepeatedPtrField<Protobuf::Any> update;
    expectDeltaUpdate(callbacks, {}, {"xdstp://foo/bar/baz?thing=some&some=thing"}, "version1");
    doDeltaUpdate(watch_map, update, {"xdstp://foo/bar/baz?thing=some&some=thing", "whatevs"},
                  "version1");
  }
}

TEST(WatchMapTest, OnConfigUpdateUsingSuffixGlobs) {
  MockSubscriptionCallbacks callbacks1;
  MockSubscriptionCallbacks callbacks2;
  MockSubscriptionCallbacks callbacks3;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder("cluster_name");
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<Event::MockDispatcher> dispatcher;
  WatchMap watch_map("ClusterLoadAssignmentType", &config_validators, {}, dispatcher,
                     /*is_delta=*/false);
  Watch* watch1 = watch_map.addWatch(callbacks1, resource_decoder);
  Watch* watch2 = watch_map.addWatch(callbacks2, resource_decoder);
  Watch* watch3 = watch_map.addWatch(callbacks3, resource_decoder);
  // Watches register suffix-glob interest in resources named "<ns>/<id>" via accept.
  watch_map.accept(watch1, {"ns1/*"});
  watch_map.accept(watch2, {"ns1/*", "ns2/*"});
  watch_map.accept(watch3, {"ns3/*"});

  // verify update
  {
    Protobuf::RepeatedPtrField<Protobuf::Any> update;
    envoy::config::endpoint::v3::ClusterLoadAssignment resource;
    resource.set_cluster_name("ns1/resource1");
    std::ignore = update.Add()->PackFrom(resource);
    expectDeltaUpdate(callbacks1, {resource}, {}, "version0");
    expectDeltaUpdate(callbacks2, {resource}, {}, "version0");
    doDeltaUpdate(watch_map, update, {}, "version0");
  }
  // verify removal
  {
    Protobuf::RepeatedPtrField<Protobuf::Any> update;
    expectDeltaUpdate(callbacks2, {}, {"ns2/removed"}, "version1");
    doDeltaUpdate(watch_map, update, {"ns2/removed"}, "version1");
  }
  // verify a not-found response to an on-demand request: such a response will contain an empty
  // resource wrapper with the name and aliases fields containing the alias used in the request.
  {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> empty_resources;
    const auto version = "version3";
    const auto not_resolved = "ns3/not_resolved";

    auto* cur_resource = empty_resources.Add();
    cur_resource->set_version(version);
    cur_resource->set_name(not_resolved);
    cur_resource->add_aliases(not_resolved);

    EXPECT_CALL(callbacks3, onConfigUpdate(_, _, _))
        .WillOnce([not_resolved, version](const std::vector<DecodedResourceRef>& gotten_resources,
                                          const Protobuf::RepeatedPtrField<std::string>&,
                                          const std::string&) {
          EXPECT_EQ(1, gotten_resources.size());
          EXPECT_EQ(gotten_resources[0].get().version(), version);
          EXPECT_FALSE(gotten_resources[0].get().hasResource());
          EXPECT_EQ(gotten_resources[0].get().name(), not_resolved);
          EXPECT_EQ(gotten_resources[0].get().aliases(), std::vector<std::string>{not_resolved});
          return absl::OkStatus();
        });

    Protobuf::RepeatedPtrField<std::string> removed_names_proto;

    watch_map.onConfigUpdate(empty_resources, removed_names_proto, "version2");
  }
}

// updateWatchInterest(add, remove) adds to a watch's interest without disturbing the names it
// already watches, and only reports names that are new across the whole subscription in added_.
TEST(WatchMapTest, IncrementalUpdateWatchInterest) {
  MockSubscriptionCallbacks callbacks;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder("cluster_name");
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<Event::MockDispatcher> dispatcher;
  WatchMap watch_map("ClusterLoadAssignmentType", &config_validators, {}, dispatcher,
                     /*is_delta=*/false);
  Watch* watch = watch_map.addWatch(callbacks, resource_decoder);

  {
    // Start off interested in Alice.
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch, {"alice"});
    EXPECT_EQ(absl::flat_hash_set<std::string>({"alice"}), added_removed.added_);
    EXPECT_TRUE(added_removed.removed_.empty());
  }
  {
    // Adding Bob keeps Alice and reports only Bob as new to the subscription.
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch, {"bob"}, {});
    EXPECT_EQ(absl::flat_hash_set<std::string>({"bob"}), added_removed.added_);
    EXPECT_TRUE(added_removed.removed_.empty());
  }
  {
    // Adding an already-watched name (Alice) plus a new one (Carol) reports only Carol.
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch, {"alice", "carol"}, {});
    EXPECT_EQ(absl::flat_hash_set<std::string>({"carol"}), added_removed.added_);
    EXPECT_TRUE(added_removed.removed_.empty());
  }
  {
    // The watch now receives updates for Alice, Bob, and Carol (all still watched).
    Protobuf::RepeatedPtrField<Protobuf::Any> updated_resources;
    for (const auto& name : {"alice", "bob", "carol"}) {
      envoy::config::endpoint::v3::ClusterLoadAssignment cla;
      cla.set_cluster_name(name);
      std::ignore = updated_resources.Add()->PackFrom(cla);
    }
    std::vector<envoy::config::endpoint::v3::ClusterLoadAssignment> expected_resources;
    for (const auto& name : {"alice", "bob", "carol"}) {
      envoy::config::endpoint::v3::ClusterLoadAssignment cla;
      cla.set_cluster_name(name);
      expected_resources.push_back(cla);
    }
    expectDeltaUpdate(callbacks, expected_resources, {}, "version1");
    doDeltaUpdate(watch_map, updated_resources, {}, "version1");
  }
  {
    // Adding Dave while removing Bob and an untracked name (Eve) reports Dave in added_ and Bob
    // in removed_.
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch, {"dave"}, {"bob", "eve"});
    EXPECT_EQ(absl::flat_hash_set<std::string>({"dave"}), added_removed.added_);
    EXPECT_EQ(absl::flat_hash_set<std::string>({"bob"}), added_removed.removed_);
  }
  {
    // Removing Carol without adding anything reports Carol in removed_.
    AddedRemoved added_removed = watch_map.updateWatchInterest(watch, {}, {"carol"});
    EXPECT_TRUE(added_removed.added_.empty());
    EXPECT_EQ(absl::flat_hash_set<std::string>({"carol"}), added_removed.removed_);
  }
}

// accept() registers glob interest that affects routing only: the watch receives
// resources matching a "<prefix>/*" glob, is not turned into a catch-all wildcard watch, and the
// glob never enters watch_interest_ (so it never affects the subscription).
TEST(WatchMapTest, AcceptOtherResourcesPrefixGlob) {
  MockSubscriptionCallbacks callbacks;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder("cluster_name");
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<Event::MockDispatcher> dispatcher;
  WatchMap watch_map("ClusterLoadAssignmentType", &config_validators, {}, dispatcher,
                     /*is_delta=*/false);
  Watch* watch = watch_map.addWatch(callbacks, resource_decoder);

  // Accept everything under "prefix/". This must not make the watch a catch-all wildcard.
  watch_map.accept(watch, {"prefix/*"});

  Protobuf::RepeatedPtrField<Protobuf::Any> updated_resources;
  for (const auto& name : {"prefix/vhost", "other/vhost", "no_prefix"}) {
    envoy::config::endpoint::v3::ClusterLoadAssignment cla;
    cla.set_cluster_name(name);
    std::ignore = updated_resources.Add()->PackFrom(cla);
  }
  // Only the resource under "prefix/" is delivered; "other/vhost" and "no_prefix" are not (proving
  // the watch is glob-scoped, not wildcard).
  envoy::config::endpoint::v3::ClusterLoadAssignment matched;
  matched.set_cluster_name("prefix/vhost");
  std::vector<envoy::config::endpoint::v3::ClusterLoadAssignment> expected_resources{matched};

  expectDeltaUpdate(callbacks, expected_resources, {}, "version1");
  doDeltaUpdate(watch_map, updated_resources, {}, "version1");
}

// accept("*") makes the watch accept every resource, without an empty
// watch_interest_ entry (i.e. purely for routing).
TEST(WatchMapTest, AcceptOtherResourcesWildcard) {
  MockSubscriptionCallbacks callbacks;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder("cluster_name");
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<Event::MockDispatcher> dispatcher;
  WatchMap watch_map("ClusterLoadAssignmentType", &config_validators, {}, dispatcher,
                     /*is_delta=*/false);
  Watch* watch = watch_map.addWatch(callbacks, resource_decoder);

  watch_map.accept(watch, {"*"});

  Protobuf::RepeatedPtrField<Protobuf::Any> updated_resources;
  std::vector<envoy::config::endpoint::v3::ClusterLoadAssignment> expected_resources;
  for (const auto& name : {"anything", "a/b"}) {
    envoy::config::endpoint::v3::ClusterLoadAssignment cla;
    cla.set_cluster_name(name);
    std::ignore = updated_resources.Add()->PackFrom(cla);
    expected_resources.push_back(cla);
  }
  expectDeltaUpdate(callbacks, expected_resources, {}, "version1");
  doDeltaUpdate(watch_map, updated_resources, {}, "version1");
}

// TODO(adip): Add tests that use the eds cache.
// Needs to test the following function onConfigUpdate (sotw&delta) and
// updateWatchInterest

class WatchMapReplayTest : public testing::Test {
protected:
  explicit WatchMapReplayTest(bool is_delta = false)
      : is_delta_(is_delta),
        watch_map_(getTypeUrl<envoy::extensions::transport_sockets::tls::v3::Secret>(),
                   &config_validators_, {}, dispatcher_, is_delta) {
    alice_.set_name("alice");
    std::ignore = resources_.Add()->PackFrom(alice_);
  }

  // The first watch subscribes to "alice" and receives it, so the name is cached.
  Watch* subscribeAndDeliver(const std::string& version) {
    Watch* watch = watch_map_.addWatch(callbacks1_, resource_decoder_);
    EXPECT_TRUE(watch_map_.updateWatchInterest(watch, {"alice"}).added_.contains("alice"));
    if (is_delta_) {
      EXPECT_CALL(callbacks1_, onConfigUpdate(_, _, version));
      doSecretDeltaUpdate(resources_, {}, version);
    } else {
      EXPECT_CALL(callbacks1_, onConfigUpdate(_, version))
          .WillOnce([](const std::vector<DecodedResourceRef>& resources, const std::string&) {
            EXPECT_FALSE(resources[0].get().fromCache());
            return absl::OkStatus();
          });
      watch_map_.onConfigUpdate(resources_, version);
    }
    EXPECT_TRUE(watch_map_.hasCachedResourceForTest("alice"));
    return watch;
  }

  // A second watch joins "alice"; nothing new is added to the subscription.
  Watch* joinLate() {
    Watch* watch = watch_map_.addWatch(callbacks2_, resource_decoder_);
    EXPECT_TRUE(watch_map_.updateWatchInterest(watch, {"alice"}).added_.empty());
    return watch;
  }

  void drain(Watch* watch) {
    watch_map_.updateWatchInterest(watch, {});
    watch_map_.removeWatch(watch);
  }

  // doDeltaUpdate() names resources as ClusterLoadAssignments; this one names them as secrets.
  void doSecretDeltaUpdate(const Protobuf::RepeatedPtrField<Protobuf::Any>& secrets,
                           const std::vector<std::string>& removed_names,
                           const std::string& version) {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added;
    for (const auto& any : secrets) {
      envoy::extensions::transport_sockets::tls::v3::Secret secret;
      ASSERT_TRUE(any.UnpackTo(&secret));
      auto* resource = added.Add();
      resource->set_name(secret.name());
      resource->set_version(version);
      resource->mutable_resource()->CopyFrom(any);
    }
    Protobuf::RepeatedPtrField<std::string> removed;
    for (const auto& name : removed_names) {
      *removed.Add() = name;
    }
    watch_map_.onConfigUpdate(added, removed, version);
  }

  const bool is_delta_;
  NiceMock<MockCustomConfigValidators> config_validators_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  // The watch map creates its replay callback when it queues its first replay.
  void expectReplayQueued(int times = 1) {
    replay_cb_ = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
    EXPECT_CALL(*replay_cb_, scheduleCallbackNextIteration()).Times(times);
  }
  void expectNoReplay() {
    if (replay_cb_ != nullptr) {
      EXPECT_CALL(*replay_cb_, scheduleCallbackNextIteration()).Times(0);
    } else {
      EXPECT_CALL(dispatcher_, createSchedulableCallback_(_)).Times(0);
    }
  }

  NiceMock<Event::MockSchedulableCallback>* replay_cb_{};
  WatchMap watch_map_;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::extensions::transport_sockets::tls::v3::Secret>
      resource_decoder_{"name"};
  MockSubscriptionCallbacks callbacks1_;
  MockSubscriptionCallbacks callbacks2_;
  envoy::extensions::transport_sockets::tls::v3::Secret alice_;
  Protobuf::RepeatedPtrField<Protobuf::Any> resources_;
};

class WatchMapDeltaReplayTest : public WatchMapReplayTest {
protected:
  WatchMapDeltaReplayTest() : WatchMapReplayTest(/*is_delta=*/true) {}
};

TEST_F(WatchMapReplayTest, LateWatchReceivesCachedSotwResource) {
  Watch* watch1 = subscribeAndDeliver("v1");
  expectReplayQueued();
  Watch* watch2 = joinLate();

  // Delivered on the next dispatcher iteration, with the original version, as an owned copy.
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, "v1"))
      .WillOnce([this](const std::vector<DecodedResourceRef>& resources, const std::string&) {
        EXPECT_EQ(1, resources.size());
        EXPECT_EQ("alice", resources[0].get().name());
        EXPECT_EQ("v1", resources[0].get().version());
        EXPECT_TRUE(TestUtility::protoEqual(resources[0].get().resource(), alice_));
        EXPECT_EQ(nullptr, resources[0].get().resource().GetArena());
        EXPECT_TRUE(resources[0].get().fromCache());
        return absl::OkStatus();
      });
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, _)).Times(0);
  replay_cb_->invokeCallback();

  // A later empty state-of-the-world update must now reach the replayed watch too.
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, "v2"));
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, "v2"));
  watch_map_.onConfigUpdate(Protobuf::RepeatedPtrField<Protobuf::Any>(), "v2");

  drain(watch1);
  drain(watch2);
}

TEST_F(WatchMapDeltaReplayTest, LateWatchReceivesCachedDeltaResource) {
  Watch* watch1 = subscribeAndDeliver("v1");
  expectReplayQueued();
  Watch* watch2 = joinLate();

  EXPECT_CALL(callbacks2_, onConfigUpdate(_, _, "v1"))
      .WillOnce([this](const std::vector<DecodedResourceRef>& added,
                       const Protobuf::RepeatedPtrField<std::string>& removed, const std::string&) {
        EXPECT_EQ(1, added.size());
        EXPECT_TRUE(TestUtility::protoEqual(added[0].get().resource(), alice_));
        EXPECT_TRUE(added[0].get().fromCache());
        EXPECT_TRUE(removed.empty());
        return absl::OkStatus();
      });
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, _)).Times(0);
  replay_cb_->invokeCallback();

  drain(watch1);
  drain(watch2);
}

TEST_F(WatchMapReplayTest, NoReplayWhenGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.xds_replay_cached_resources", "false"}});
  Watch* watch1 = subscribeAndDeliver("v1");
  expectNoReplay();
  Watch* watch2 = joinLate();
  drain(watch1);
  drain(watch2);
}

TEST_F(WatchMapReplayTest, NoReplayForNameNotYetDelivered) {
  Watch* watch1 = watch_map_.addWatch(callbacks1_, resource_decoder_);
  watch_map_.updateWatchInterest(watch1, {"alice"});
  EXPECT_FALSE(watch_map_.hasCachedResourceForTest("alice"));
  expectNoReplay();
  Watch* watch2 = joinLate();
  drain(watch1);
  drain(watch2);
}

TEST_F(WatchMapReplayTest, NoReplayForAlreadyNotifiedWatch) {
  Watch* watch1 = subscribeAndDeliver("v1");
  // watch2 is notified for "bob" first, then widens its interest to the cached "alice".
  Watch* watch2 = watch_map_.addWatch(callbacks2_, resource_decoder_);
  watch_map_.updateWatchInterest(watch2, {"bob"});
  envoy::extensions::transport_sockets::tls::v3::Secret bob;
  bob.set_name("bob");
  Protobuf::RepeatedPtrField<Protobuf::Any> update;
  std::ignore = update.Add()->PackFrom(bob);
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, "v2"));
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, "v2"));
  watch_map_.onConfigUpdate(update, "v2");

  expectNoReplay();
  EXPECT_TRUE(watch_map_.updateWatchInterest(watch2, {"alice", "bob"}).added_.empty());
  drain(watch1);
  drain(watch2);
}

// Only the type URLs replayEnabledForType() admits are cached: "ClusterLoadAssignmentType" below
// is a made-up type URL, not the real ClusterLoadAssignment one.
TEST_F(WatchMapReplayTest, NoCacheForUnsupportedType) {
  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(dispatcher, createSchedulableCallback_(_)).Times(0);
  WatchMap watch_map("ClusterLoadAssignmentType", &config_validators_, {}, dispatcher,
                     /*is_delta=*/false);
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder("cluster_name");
  envoy::config::endpoint::v3::ClusterLoadAssignment alice;
  alice.set_cluster_name("alice");
  Protobuf::RepeatedPtrField<Protobuf::Any> update;
  std::ignore = update.Add()->PackFrom(alice);

  Watch* watch1 = watch_map.addWatch(callbacks1_, resource_decoder);
  watch_map.updateWatchInterest(watch1, {"alice"});
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, "v1"));
  watch_map.onConfigUpdate(update, "v1");
  EXPECT_FALSE(watch_map.hasCachedResourceForTest("alice"));

  Watch* watch2 = watch_map.addWatch(callbacks2_, resource_decoder);
  watch_map.updateWatchInterest(watch2, {"alice"});
  for (Watch* watch : {watch1, watch2}) {
    watch_map.updateWatchInterest(watch, {});
    watch_map.removeWatch(watch);
  }
}

TEST_F(WatchMapReplayTest, WildcardWatchDoesNotPopulateCache) {
  Watch* watch = watch_map_.addWatch(callbacks1_, resource_decoder_);
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, "v1"));
  watch_map_.onConfigUpdate(resources_, "v1");
  EXPECT_FALSE(watch_map_.hasCachedResourceForTest("alice"));
  watch_map_.removeWatch(watch);
}

TEST_F(WatchMapReplayTest, CacheDroppedWithLastWatch) {
  Watch* watch1 = subscribeAndDeliver("v1");
  drain(watch1);
  EXPECT_FALSE(watch_map_.hasCachedResourceForTest("alice"));

  // The name is new to the subscription again, so the server will send it; no replay.
  expectNoReplay();
  Watch* watch2 = watch_map_.addWatch(callbacks2_, resource_decoder_);
  EXPECT_TRUE(watch_map_.updateWatchInterest(watch2, {"alice"}).added_.contains("alice"));
  drain(watch2);
}

TEST_F(WatchMapDeltaReplayTest, CacheDroppedOnDeltaRemoval) {
  Watch* watch1 = subscribeAndDeliver("v1");
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, _, "v2"));
  doSecretDeltaUpdate(Protobuf::RepeatedPtrField<Protobuf::Any>(), {"alice"}, "v2");
  EXPECT_FALSE(watch_map_.hasCachedResourceForTest("alice"));
  drain(watch1);
}

TEST_F(WatchMapReplayTest, CacheKeptWhenSotwUpdateOmitsName) {
  Watch* watch1 = subscribeAndDeliver("v1");
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, "v2"));
  watch_map_.onConfigUpdate(Protobuf::RepeatedPtrField<Protobuf::Any>(), "v2");
  EXPECT_TRUE(watch_map_.hasCachedResourceForTest("alice"));
  drain(watch1);
}

TEST_F(WatchMapReplayTest, WatchRemovedBeforeReplayReceivesNothing) {
  Watch* watch1 = subscribeAndDeliver("v1");
  expectReplayQueued();
  Watch* watch2 = joinLate();
  drain(watch2);
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, _)).Times(0);
  replay_cb_->invokeCallback();
  drain(watch1);
}

TEST_F(WatchMapReplayTest, WatchDroppingNameBeforeReplayReceivesNothing) {
  Watch* watch1 = subscribeAndDeliver("v1");
  expectReplayQueued();
  Watch* watch2 = joinLate();
  watch_map_.updateWatchInterest(watch2, {"bob"});
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, _)).Times(0);
  replay_cb_->invokeCallback();
  watch_map_.updateWatchInterest(watch2, {});
  watch_map_.removeWatch(watch2);
  drain(watch1);
}

TEST_F(WatchMapReplayTest, FreshDeliveryBeforeReplaySkipsReplay) {
  Watch* watch1 = subscribeAndDeliver("v1");
  expectReplayQueued();
  Watch* watch2 = joinLate();

  alice_.mutable_generic_secret();
  resources_.Clear();
  std::ignore = resources_.Add()->PackFrom(alice_);
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, "v2"));
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, "v2"));
  watch_map_.onConfigUpdate(resources_, "v2");
  // watch2 has been notified by the server, so the pending replay is dropped.
  replay_cb_->invokeCallback();

  drain(watch1);
  drain(watch2);
}

TEST_F(WatchMapReplayTest, ReplayRejectionKeepsWatchWaiting) {
  Watch* watch1 = subscribeAndDeliver("v1");
  expectReplayQueued();
  Watch* watch2 = joinLate();
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, "v1"))
      .WillOnce(testing::Return(absl::InvalidArgumentError("nope")));
  EXPECT_CALL(callbacks2_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_LOG_CONTAINS("warn", "rejected: nope", replay_cb_->invokeCallback());
  drain(watch1);
  drain(watch2);
}

TEST_F(WatchMapReplayTest, ReplayExceptionKeepsWatchWaiting) {
  Watch* watch1 = subscribeAndDeliver("v1");
  expectReplayQueued();
  Watch* watch2 = joinLate();
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, "v1")).WillOnce([](const auto&, const auto&) {
    throw EnvoyException("boom");
    return absl::OkStatus();
  });
  EXPECT_CALL(callbacks2_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_LOG_CONTAINS("warn", "failed: boom", replay_cb_->invokeCallback());
  drain(watch1);
  drain(watch2);
}

TEST_F(WatchMapReplayTest, ReplayGroupsNamesAndSkipsDroppedOnes) {
  Watch* watch1 = watch_map_.addWatch(callbacks1_, resource_decoder_);
  watch_map_.updateWatchInterest(watch1, {"alice", "bob", "carol"});
  for (const auto& name : {"bob", "carol"}) {
    envoy::extensions::transport_sockets::tls::v3::Secret secret;
    secret.set_name(name);
    std::ignore = resources_.Add()->PackFrom(secret);
  }
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, "v1"));
  watch_map_.onConfigUpdate(resources_, "v1");

  expectReplayQueued(3);
  Watch* watch2 = watch_map_.addWatch(callbacks2_, resource_decoder_);
  watch_map_.updateWatchInterest(watch2, {"alice", "bob", "carol"});
  // Dropping one name keeps the others queued.
  watch_map_.updateWatchInterest(watch2, {"alice", "carol"});

  EXPECT_CALL(callbacks2_, onConfigUpdate(_, "v1"))
      .WillOnce([](const std::vector<DecodedResourceRef>& resources, const std::string&) {
        std::vector<std::string> names;
        for (const auto& resource : resources) {
          names.push_back(resource.get().name());
        }
        EXPECT_THAT(names, testing::UnorderedElementsAre("alice", "carol"));
        return absl::OkStatus();
      });
  replay_cb_->invokeCallback();

  watch_map_.updateWatchInterest(watch1, {});
  watch_map_.removeWatch(watch1);
  drain(watch2);
}

TEST_F(WatchMapDeltaReplayTest, WatchJoiningDuringRemovalGetsNoReplay) {
  Watch* watch1 = subscribeAndDeliver("v1");
  Watch* watch2 = nullptr;
  // watch2 joins from inside the removal callback, so it is queued but never told of the removal.
  expectReplayQueued();
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, _, "v2")).WillOnce(testing::InvokeWithoutArgs([&]() {
    watch2 = joinLate();
    return absl::OkStatus();
  }));
  doSecretDeltaUpdate(Protobuf::RepeatedPtrField<Protobuf::Any>(), {"alice"}, "v2");
  EXPECT_FALSE(watch_map_.hasCachedResourceForTest("alice"));

  EXPECT_CALL(callbacks2_, onConfigUpdate(_, _, _)).Times(0);
  replay_cb_->invokeCallback();
  drain(watch1);
  drain(watch2);
}

TEST_F(WatchMapDeltaReplayTest, ResourceWithoutPayloadIsNotCached) {
  Watch* watch = watch_map_.addWatch(callbacks1_, resource_decoder_);
  watch_map_.updateWatchInterest(watch, {"alice"});
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> resources;
  auto* resource = resources.Add();
  resource->set_name("alice");
  resource->set_version("v1");
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, _, "v1"));
  watch_map_.onConfigUpdate(resources, {}, "v1");
  EXPECT_FALSE(watch_map_.hasCachedResourceForTest("alice"));
  drain(watch);
}

TEST_F(WatchMapDeltaReplayTest, NoReplayForWatchNotifiedByDeltaUpdate) {
  Watch* watch1 = subscribeAndDeliver("v1");
  envoy::extensions::transport_sockets::tls::v3::Secret bob;
  bob.set_name("bob");
  Protobuf::RepeatedPtrField<Protobuf::Any> update;
  std::ignore = update.Add()->PackFrom(bob);
  Watch* watch2 = watch_map_.addWatch(callbacks2_, resource_decoder_);
  watch_map_.updateWatchInterest(watch2, {"bob"});
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, _, "v2"));
  doSecretDeltaUpdate(update, {}, "v2");

  expectNoReplay();
  watch_map_.updateWatchInterest(watch2, {"alice", "bob"});
  drain(watch1);
  drain(watch2);
}

TEST_F(WatchMapReplayTest, RejectedSotwResourceIsNotCached) {
  Watch* watch1 = watch_map_.addWatch(callbacks1_, resource_decoder_);
  Watch* watch2 = watch_map_.addWatch(callbacks2_, resource_decoder_);
  watch_map_.updateWatchInterest(watch1, {"alice"});
  watch_map_.updateWatchInterest(watch2, {"bob"});
  envoy::extensions::transport_sockets::tls::v3::Secret bob;
  bob.set_name("bob");
  std::ignore = resources_.Add()->PackFrom(bob);
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, "v1")).WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, "v1"))
      .WillOnce(Return(absl::InvalidArgumentError("bob is bad")));
  EXPECT_CALL(callbacks1_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_CALL(callbacks2_, onConfigUpdateFailed(ConfigUpdateFailureReason::UpdateRejected, _));
  EXPECT_THROW_WITH_MESSAGE(watch_map_.onConfigUpdate(resources_, "v1"), WatchUpdateException,
                            "bob is bad");
  EXPECT_TRUE(watch_map_.hasCachedResourceForTest("alice"));
  EXPECT_FALSE(watch_map_.hasCachedResourceForTest("bob"));
  drain(watch1);
  drain(watch2);
}

TEST_F(WatchMapDeltaReplayTest, RejectedDeltaResourceIsNotCached) {
  Watch* watch1 = watch_map_.addWatch(callbacks1_, resource_decoder_);
  Watch* watch2 = watch_map_.addWatch(callbacks2_, resource_decoder_);
  watch_map_.updateWatchInterest(watch1, {"alice"});
  watch_map_.updateWatchInterest(watch2, {"bob"});
  envoy::extensions::transport_sockets::tls::v3::Secret bob;
  bob.set_name("bob");
  std::ignore = resources_.Add()->PackFrom(bob);
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, _, "v1")).WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, _, "v1"))
      .WillOnce(Return(absl::InvalidArgumentError("bob is bad")));
  EXPECT_CALL(callbacks1_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_CALL(callbacks2_, onConfigUpdateFailed(ConfigUpdateFailureReason::UpdateRejected, _));
  EXPECT_THROW_WITH_MESSAGE(doSecretDeltaUpdate(resources_, {}, "v1"), WatchUpdateException,
                            "bob is bad");
  EXPECT_TRUE(watch_map_.hasCachedResourceForTest("alice"));
  EXPECT_FALSE(watch_map_.hasCachedResourceForTest("bob"));
  drain(watch1);
  drain(watch2);
}

// The same replay machinery for EDS. Unlike the SDS fixture above, this one also hands the
// WatchMap the pre-existing eds_resources_cache_, which the two caches must coexist with.
class WatchMapEdsReplayTest : public testing::Test {
protected:
  explicit WatchMapEdsReplayTest(bool is_delta = false)
      : is_delta_(is_delta),
        watch_map_(getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>(),
                   &config_validators_, makeOptRef<EdsResourcesCache>(eds_resources_cache_),
                   dispatcher_, is_delta) {
    alice_.set_cluster_name("alice");
    std::ignore = resources_.Add()->PackFrom(alice_);
  }

  // The first watch subscribes to "alice" and receives it, so the name is cached.
  Watch* subscribeAndDeliver(const std::string& version) {
    Watch* watch = watch_map_.addWatch(callbacks1_, resource_decoder_);
    EXPECT_TRUE(watch_map_.updateWatchInterest(watch, {"alice"}).added_.contains("alice"));
    if (is_delta_) {
      EXPECT_CALL(callbacks1_, onConfigUpdate(_, _, version));
      doDeltaUpdate(watch_map_, resources_, {}, version);
    } else {
      EXPECT_CALL(callbacks1_, onConfigUpdate(_, version))
          .WillOnce([](const std::vector<DecodedResourceRef>& resources, const std::string&) {
            EXPECT_FALSE(resources[0].get().fromCache());
            return absl::OkStatus();
          });
      watch_map_.onConfigUpdate(resources_, version);
    }
    EXPECT_TRUE(watch_map_.hasCachedResourceForTest("alice"));
    return watch;
  }

  // A second watch joins "alice"; nothing new is added to the subscription. This is the EDS
  // scenario of a cluster re-created by a CDS update while the previous one is still alive.
  Watch* joinLate() {
    Watch* watch = watch_map_.addWatch(callbacks2_, resource_decoder_);
    EXPECT_TRUE(watch_map_.updateWatchInterest(watch, {"alice"}).added_.empty());
    return watch;
  }

  void drain(Watch* watch) {
    watch_map_.updateWatchInterest(watch, {});
    watch_map_.removeWatch(watch);
  }

  const bool is_delta_;
  NiceMock<MockCustomConfigValidators> config_validators_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  EdsResourcesCacheImpl eds_resources_cache_{dispatcher_};
  // The watch map creates its replay callback when it queues its first replay.
  void expectReplayQueued(int times = 1) {
    replay_cb_ = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
    EXPECT_CALL(*replay_cb_, scheduleCallbackNextIteration()).Times(times);
  }
  void expectNoReplay() {
    if (replay_cb_ != nullptr) {
      EXPECT_CALL(*replay_cb_, scheduleCallbackNextIteration()).Times(0);
    } else {
      EXPECT_CALL(dispatcher_, createSchedulableCallback_(_)).Times(0);
    }
  }

  NiceMock<Event::MockSchedulableCallback>* replay_cb_{};
  WatchMap watch_map_;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder_{"cluster_name"};
  MockSubscriptionCallbacks callbacks1_;
  MockSubscriptionCallbacks callbacks2_;
  envoy::config::endpoint::v3::ClusterLoadAssignment alice_;
  Protobuf::RepeatedPtrField<Protobuf::Any> resources_;
};

class WatchMapEdsDeltaReplayTest : public WatchMapEdsReplayTest {
protected:
  WatchMapEdsDeltaReplayTest() : WatchMapEdsReplayTest(/*is_delta=*/true) {}
};

TEST_F(WatchMapEdsReplayTest, LateWatchReceivesCachedSotwAssignment) {
  Watch* watch1 = subscribeAndDeliver("v1");
  expectReplayQueued();
  Watch* watch2 = joinLate();

  // Delivered on the next dispatcher iteration, with the original version, as an owned copy.
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, "v1"))
      .WillOnce([this](const std::vector<DecodedResourceRef>& resources, const std::string&) {
        EXPECT_EQ(1, resources.size());
        EXPECT_EQ("alice", resources[0].get().name());
        EXPECT_EQ("v1", resources[0].get().version());
        EXPECT_TRUE(TestUtility::protoEqual(resources[0].get().resource(), alice_));
        EXPECT_EQ(nullptr, resources[0].get().resource().GetArena());
        EXPECT_TRUE(resources[0].get().fromCache());
        return absl::OkStatus();
      });
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, _)).Times(0);
  replay_cb_->invokeCallback();

  // A later empty state-of-the-world update must now reach the replayed watch too.
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, "v2"));
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, "v2"));
  watch_map_.onConfigUpdate(Protobuf::RepeatedPtrField<Protobuf::Any>(), "v2");

  drain(watch1);
  drain(watch2);
}

TEST_F(WatchMapEdsDeltaReplayTest, LateWatchReceivesCachedDeltaAssignment) {
  Watch* watch1 = subscribeAndDeliver("v1");
  expectReplayQueued();
  Watch* watch2 = joinLate();

  EXPECT_CALL(callbacks2_, onConfigUpdate(_, _, "v1"))
      .WillOnce([this](const std::vector<DecodedResourceRef>& added,
                       const Protobuf::RepeatedPtrField<std::string>& removed, const std::string&) {
        EXPECT_EQ(1, added.size());
        EXPECT_EQ("alice", added[0].get().name());
        EXPECT_TRUE(TestUtility::protoEqual(added[0].get().resource(), alice_));
        EXPECT_TRUE(added[0].get().fromCache());
        EXPECT_TRUE(removed.empty());
        return absl::OkStatus();
      });
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, _)).Times(0);
  replay_cb_->invokeCallback();

  drain(watch1);
  drain(watch2);
}

// The assignment lives only in the EDS resources cache, along with the response version.
TEST_F(WatchMapEdsReplayTest, ReplaysFromEdsResourcesCache) {
  Watch* watch1 = subscribeAndDeliver("v1");
  EXPECT_EQ(1, eds_resources_cache_.cacheSizeForTest());
  EXPECT_EQ("v1", eds_resources_cache_.resourceVersion("alice"));

  // Dropping the last watch clears it.
  drain(watch1);
  EXPECT_EQ(0, eds_resources_cache_.cacheSizeForTest());
  EXPECT_FALSE(watch_map_.hasCachedResourceForTest("alice"));
}

// An assignment removed from the EDS cache, e.g. when endpoint_stale_after expires, is not
// replayed to a late watch.
TEST_F(WatchMapEdsReplayTest, NoReplayAfterAssignmentRemovedFromCache) {
  Watch* watch1 = subscribeAndDeliver("v1");
  eds_resources_cache_.removeResource("alice");
  expectNoReplay();
  Watch* watch2 = joinLate();
  drain(watch1);
  drain(watch2);
}

TEST_F(WatchMapEdsReplayTest, ServerResponseBeforeReplayCancelsIt) {
  Watch* watch1 = subscribeAndDeliver("v1");
  expectReplayQueued();
  Watch* watch2 = joinLate();

  alice_.mutable_policy()->mutable_overprovisioning_factor()->set_value(200);
  resources_.Clear();
  std::ignore = resources_.Add()->PackFrom(alice_);
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, "v2"));
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, "v2"));
  watch_map_.onConfigUpdate(resources_, "v2");
  // watch2 has been notified by the server, so the pending replay is dropped rather than
  // overwriting the newer assignment with the stale one.
  replay_cb_->invokeCallback();

  drain(watch1);
  drain(watch2);
}

TEST_F(WatchMapEdsReplayTest, WatchRemovedBeforeReplayReceivesNothing) {
  Watch* watch1 = subscribeAndDeliver("v1");
  expectReplayQueued();
  Watch* watch2 = joinLate();
  drain(watch2);
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, _)).Times(0);
  replay_cb_->invokeCallback();
  drain(watch1);
}

TEST_F(WatchMapEdsReplayTest, WatchDroppingNameBeforeReplayReceivesNothing) {
  Watch* watch1 = subscribeAndDeliver("v1");
  expectReplayQueued();
  Watch* watch2 = joinLate();
  // The cluster's eds_service_name changed before the replay ran.
  watch_map_.updateWatchInterest(watch2, {"bob"});
  EXPECT_CALL(callbacks2_, onConfigUpdate(_, _)).Times(0);
  replay_cb_->invokeCallback();
  watch_map_.updateWatchInterest(watch2, {});
  watch_map_.removeWatch(watch2);
  drain(watch1);
}

// The last watch on a name drops the cached assignment, so the next watch on it is a new
// subscription and the server will send it.
TEST_F(WatchMapEdsReplayTest, CacheDroppedWithLastWatch) {
  Watch* watch1 = subscribeAndDeliver("v1");
  drain(watch1);
  EXPECT_FALSE(watch_map_.hasCachedResourceForTest("alice"));

  expectNoReplay();
  Watch* watch2 = watch_map_.addWatch(callbacks2_, resource_decoder_);
  EXPECT_TRUE(watch_map_.updateWatchInterest(watch2, {"alice"}).added_.contains("alice"));
  drain(watch2);
}

// A name delivered only to a wildcard watch has no explicit interest, so the first watch to name
// it is a new subscription and the server sends it; nothing is replayed.
TEST_F(WatchMapEdsReplayTest, NoReplayForNameDeliveredOnlyToWildcardWatch) {
  Watch* wildcard = watch_map_.addWatch(callbacks1_, resource_decoder_);
  EXPECT_CALL(callbacks1_, onConfigUpdate(_, "v1"));
  watch_map_.onConfigUpdate(resources_, "v1");

  expectNoReplay();
  Watch* watch = watch_map_.addWatch(callbacks2_, resource_decoder_);
  EXPECT_TRUE(watch_map_.updateWatchInterest(watch, {"alice"}).added_.contains("alice"));
  drain(watch);
  watch_map_.removeWatch(wildcard);
}

// The generic guard still gates EDS: the assignment is cached, but never replayed.
TEST_F(WatchMapEdsReplayTest, NoReplayWhenGenericGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.xds_replay_cached_resources", "false"}});
  Watch* watch1 = subscribeAndDeliver("v1");
  expectNoReplay();
  Watch* watch2 = joinLate();
  drain(watch1);
  drain(watch2);
}

// The EDS guard is read when a replay would be queued, so it can be flipped at runtime.
TEST_F(WatchMapEdsReplayTest, NoReplayWhenEdsGuardDisabled) {
  Watch* watch1 = subscribeAndDeliver("v1");
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.xds_replay_cached_eds_resources", "false"}});
  expectNoReplay();
  Watch* watch2 = joinLate();
  drain(watch1);
  drain(watch2);
}

// Without the EDS resources cache (no ADS) there is nothing to replay from.
TEST(WatchMapEdsReplayGuardTest, NoReplayWithoutEdsResourcesCache) {
  MockSubscriptionCallbacks callbacks1;
  MockSubscriptionCallbacks callbacks2;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder("cluster_name");
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(dispatcher, createSchedulableCallback_(_)).Times(0);
  WatchMap watch_map(getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>(),
                     &config_validators, {}, dispatcher, /*is_delta=*/false);

  envoy::config::endpoint::v3::ClusterLoadAssignment alice;
  alice.set_cluster_name("alice");
  Protobuf::RepeatedPtrField<Protobuf::Any> resources;
  std::ignore = resources.Add()->PackFrom(alice);

  Watch* watch1 = watch_map.addWatch(callbacks1, resource_decoder);
  watch_map.updateWatchInterest(watch1, {"alice"});
  EXPECT_CALL(callbacks1, onConfigUpdate(_, "v1"));
  watch_map.onConfigUpdate(resources, "v1");
  // No second copy is kept either.
  EXPECT_FALSE(watch_map.hasCachedResourceForTest("alice"));

  // The late watch gets nothing, and no replay is scheduled.
  Watch* watch2 = watch_map.addWatch(callbacks2, resource_decoder);
  EXPECT_CALL(callbacks2, onConfigUpdate(_, _)).Times(0);
  watch_map.updateWatchInterest(watch2, {"alice"});
  for (Watch* watch : {watch1, watch2}) {
    watch_map.updateWatchInterest(watch, {});
    watch_map.removeWatch(watch);
  }
}

// The EDS guard must not touch SDS.
TEST(WatchMapEdsReplayGuardTest, EdsGuardDisabledLeavesSdsReplayAlone) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.xds_replay_cached_eds_resources", "false"}});
  MockSubscriptionCallbacks callbacks1;
  MockSubscriptionCallbacks callbacks2;
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::extensions::transport_sockets::tls::v3::Secret>
      resource_decoder("name");
  NiceMock<MockCustomConfigValidators> config_validators;
  NiceMock<Event::MockDispatcher> dispatcher;
  auto* replay_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher);
  WatchMap watch_map(getTypeUrl<envoy::extensions::transport_sockets::tls::v3::Secret>(),
                     &config_validators, {}, dispatcher, /*is_delta=*/false);

  envoy::extensions::transport_sockets::tls::v3::Secret alice;
  alice.set_name("alice");
  Protobuf::RepeatedPtrField<Protobuf::Any> resources;
  std::ignore = resources.Add()->PackFrom(alice);

  Watch* watch1 = watch_map.addWatch(callbacks1, resource_decoder);
  watch_map.updateWatchInterest(watch1, {"alice"});
  EXPECT_CALL(callbacks1, onConfigUpdate(_, "v1"));
  watch_map.onConfigUpdate(resources, "v1");
  EXPECT_TRUE(watch_map.hasCachedResourceForTest("alice"));

  EXPECT_CALL(*replay_cb, scheduleCallbackNextIteration());
  Watch* watch2 = watch_map.addWatch(callbacks2, resource_decoder);
  watch_map.updateWatchInterest(watch2, {"alice"});
  EXPECT_CALL(callbacks2, onConfigUpdate(_, "v1"));
  replay_cb->invokeCallback();

  for (Watch* watch : {watch1, watch2}) {
    watch_map.updateWatchInterest(watch, {});
    watch_map.removeWatch(watch);
  }
}

class WatchUpdateErrorTest : public testing::Test {
public:
  WatchUpdateErrorTest()
      : watch_map_(eds_type_url_, &config_validators_,
                   makeOptRef<EdsResourcesCache>(eds_resources_cache_), dispatcher_,
                   /*is_delta=*/false) {
    watch_a_ = watch_map_.addWatch(callbacks_a_, resource_decoder_);
    watch_b_ = watch_map_.addWatch(callbacks_b_, resource_decoder_);
    watch_c_ = watch_map_.addWatch(callbacks_c_, resource_decoder_);
    watch_map_.updateWatchInterest(watch_a_, {"a"});
    watch_map_.updateWatchInterest(watch_b_, {"b"});
    watch_map_.updateWatchInterest(watch_c_, {"c"});
    for (const char* name : {"a", "b", "c"}) {
      envoy::config::endpoint::v3::ClusterLoadAssignment cla;
      cla.set_cluster_name(name);
      std::ignore = resources_.Add()->PackFrom(cla);
    }
  }

  void expectRejected(MockSubscriptionCallbacks& callbacks, const std::string& error) {
    EXPECT_CALL(callbacks, onConfigUpdateFailed(ConfigUpdateFailureReason::UpdateRejected, _))
        .WillOnce(Invoke([error](ConfigUpdateFailureReason, const EnvoyException* e) {
          ASSERT_NE(nullptr, e);
          EXPECT_EQ(error, e->what());
        }));
  }

  // Watches are delivered in hash order: the first watch updated fails, and the second one
  // removes it.
  absl::Status failFirstThenRemoveIt(Watch* watch) {
    if (failing_watch_ == nullptr) {
      failing_watch_ = watch;
      return absl::InvalidArgumentError("first is bad");
    }
    if (!failing_watch_removed_) {
      failing_watch_removed_ = true;
      watch_map_.updateWatchInterest(failing_watch_, {});
      watch_map_.removeWatch(failing_watch_);
    }
    return absl::OkStatus();
  }

  const std::string eds_type_url_{
      Config::getTypeUrl<envoy::config::endpoint::v3::ClusterLoadAssignment>()};
  TestUtility::TestOpaqueResourceDecoderImpl<envoy::config::endpoint::v3::ClusterLoadAssignment>
      resource_decoder_{"cluster_name"};
  NiceMock<MockCustomConfigValidators> config_validators_;
  NiceMock<MockEdsResourcesCache> eds_resources_cache_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  WatchMap watch_map_;
  MockSubscriptionCallbacks callbacks_a_;
  MockSubscriptionCallbacks callbacks_b_;
  MockSubscriptionCallbacks callbacks_c_;
  Watch* watch_a_;
  Watch* watch_b_;
  Watch* watch_c_;
  Protobuf::RepeatedPtrField<Protobuf::Any> resources_;
  Watch* failing_watch_{};
  bool failing_watch_removed_{};
};

TEST_F(WatchUpdateErrorTest, SotwStatusErrorDoesNotBlockOtherWatches) {
  EXPECT_CALL(callbacks_a_, onConfigUpdate(_, "v1")).WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(callbacks_b_, onConfigUpdate(_, "v1"))
      .WillOnce(Return(absl::InvalidArgumentError("b is bad")));
  EXPECT_CALL(callbacks_c_, onConfigUpdate(_, "v1")).WillOnce(Return(absl::OkStatus()));
  expectRejected(callbacks_b_, "b is bad");
  EXPECT_CALL(callbacks_a_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_CALL(callbacks_c_, onConfigUpdateFailed(_, _)).Times(0);
  // The rejected resource is not cached.
  EXPECT_CALL(eds_resources_cache_, setResource("a", _, _));
  EXPECT_CALL(eds_resources_cache_, setResource("b", _, _)).Times(0);
  EXPECT_CALL(eds_resources_cache_, setResource("c", _, _));
  EXPECT_THROW_WITH_MESSAGE(watch_map_.onConfigUpdate(resources_, "v1"), WatchUpdateException,
                            "b is bad");
}

TEST_F(WatchUpdateErrorTest, SotwExceptionDoesNotBlockOtherWatches) {
  EXPECT_CALL(callbacks_a_, onConfigUpdate(_, "v1")).WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(callbacks_b_, onConfigUpdate(_, "v1")).WillOnce(Throw(EnvoyException("b threw")));
  EXPECT_CALL(callbacks_c_, onConfigUpdate(_, "v1")).WillOnce(Return(absl::OkStatus()));
  expectRejected(callbacks_b_, "b threw");
  EXPECT_THROW_WITH_MESSAGE(watch_map_.onConfigUpdate(resources_, "v1"), WatchUpdateException,
                            "b threw");
}

TEST_F(WatchUpdateErrorTest, SotwMultipleErrorsAreSortedAndJoined) {
  EXPECT_CALL(callbacks_a_, onConfigUpdate(_, "v1"))
      .WillOnce(Return(absl::InvalidArgumentError("z: a is bad")));
  EXPECT_CALL(callbacks_b_, onConfigUpdate(_, "v1")).WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(callbacks_c_, onConfigUpdate(_, "v1")).WillOnce(Throw(EnvoyException("y: c threw")));
  expectRejected(callbacks_a_, "z: a is bad");
  expectRejected(callbacks_c_, "y: c threw");
  EXPECT_CALL(callbacks_b_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_THROW_WITH_MESSAGE(watch_map_.onConfigUpdate(resources_, "v1"), WatchUpdateException,
                            "y: c threw, z: a is bad");
}

TEST_F(WatchUpdateErrorTest, SotwValidatorErrorIsThrownBeforeAnyWatchUpdate) {
  EXPECT_CALL(config_validators_,
              executeValidators(_, An<const std::vector<DecodedResourcePtr>&>()))
      .WillOnce(Throw(EnvoyException("validator failed")));
  EXPECT_CALL(callbacks_a_, onConfigUpdate(_, _)).Times(0);
  EXPECT_CALL(callbacks_b_, onConfigUpdate(_, _)).Times(0);
  EXPECT_CALL(callbacks_c_, onConfigUpdate(_, _)).Times(0);
  EXPECT_THROW_WITH_MESSAGE(watch_map_.onConfigUpdate(resources_, "v1"), EnvoyException,
                            "validator failed");
}

TEST_F(WatchUpdateErrorTest, SotwFailFastWhenRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.xds_continue_on_watch_update_error", "false"}});
  int updates = 0;
  const auto fail = [&updates](const std::vector<DecodedResourceRef>&, const std::string&) {
    ++updates;
    return absl::InvalidArgumentError("bad");
  };
  EXPECT_CALL(callbacks_a_, onConfigUpdate(_, "v1")).Times(AtMost(1)).WillRepeatedly(fail);
  EXPECT_CALL(callbacks_b_, onConfigUpdate(_, "v1")).Times(AtMost(1)).WillRepeatedly(fail);
  EXPECT_CALL(callbacks_c_, onConfigUpdate(_, "v1")).Times(AtMost(1)).WillRepeatedly(fail);
  // The caller notifies all watches of the failure.
  EXPECT_CALL(callbacks_a_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_CALL(callbacks_b_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_CALL(callbacks_c_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_CALL(eds_resources_cache_, setResource(_, _, _)).Times(0);
  try {
    watch_map_.onConfigUpdate(resources_, "v1");
    FAIL() << "expected an exception";
  } catch (const WatchUpdateException&) {
    FAIL() << "expected a plain EnvoyException";
  } catch (const EnvoyException& e) {
    EXPECT_STREQ("bad", e.what());
  }
  EXPECT_EQ(1, updates);
}

TEST_F(WatchUpdateErrorTest, DeltaErrorsInAllPassesDoNotBlockOtherWatches) {
  // c becomes a wildcard watch, so it receives both the addition of "b" and the removal of "a".
  watch_map_.updateWatchInterest(watch_c_, {});
  Protobuf::RepeatedPtrField<Protobuf::Any> added;
  added.Add()->CopyFrom(resources_[1]);
  // a fails in the removals-only pass and b fails in the additions pass.
  EXPECT_CALL(callbacks_a_, onConfigUpdate(_, _, "v1"))
      .WillOnce(Return(absl::InvalidArgumentError("a: removal failed")));
  EXPECT_CALL(callbacks_b_, onConfigUpdate(_, _, "v1"))
      .WillOnce(Throw(EnvoyException("b: addition failed")));
  EXPECT_CALL(callbacks_c_, onConfigUpdate(_, _, "v1")).WillOnce(Return(absl::OkStatus()));
  expectRejected(callbacks_a_, "a: removal failed");
  expectRejected(callbacks_b_, "b: addition failed");
  EXPECT_CALL(callbacks_c_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_CALL(eds_resources_cache_, setResource(_, _, _)).Times(0);
  EXPECT_THROW_WITH_MESSAGE(doDeltaUpdate(watch_map_, added, {"a"}, "v1"), WatchUpdateException,
                            "a: removal failed, b: addition failed");
}

TEST_F(WatchUpdateErrorTest, DeltaWildcardEmptyUpdateErrorDoesNotBlockOtherWatches) {
  watch_map_.updateWatchInterest(watch_a_, {});
  watch_map_.updateWatchInterest(watch_b_, {});
  EXPECT_CALL(callbacks_a_, onConfigUpdate(_, _, "v1"))
      .WillOnce(Return(absl::InvalidArgumentError("a is bad")));
  EXPECT_CALL(callbacks_b_, onConfigUpdate(_, _, "v1")).WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(callbacks_c_, onConfigUpdate(_, _, _)).Times(0);
  expectRejected(callbacks_a_, "a is bad");
  EXPECT_CALL(callbacks_b_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_THROW_WITH_MESSAGE(doDeltaUpdate(watch_map_, {}, {}, "v1"), WatchUpdateException,
                            "a is bad");
}

TEST_F(WatchUpdateErrorTest, DeltaFailFastWhenRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.xds_continue_on_watch_update_error", "false"}});
  int updates = 0;
  const auto fail = [&updates](const std::vector<DecodedResourceRef>&,
                               const Protobuf::RepeatedPtrField<std::string>&, const std::string&) {
    ++updates;
    return absl::InvalidArgumentError("bad");
  };
  EXPECT_CALL(callbacks_a_, onConfigUpdate(_, _, "v1")).Times(AtMost(1)).WillRepeatedly(fail);
  EXPECT_CALL(callbacks_b_, onConfigUpdate(_, _, "v1")).Times(AtMost(1)).WillRepeatedly(fail);
  EXPECT_CALL(callbacks_c_, onConfigUpdate(_, _, "v1")).Times(AtMost(1)).WillRepeatedly(fail);
  EXPECT_CALL(callbacks_a_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_CALL(callbacks_b_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_CALL(callbacks_c_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_THROW_WITH_MESSAGE(doDeltaUpdate(watch_map_, resources_, {}, "v1"), EnvoyException, "bad");
  EXPECT_EQ(1, updates);
}

TEST_F(WatchUpdateErrorTest, FailureNotificationsRunAfterAllWatchUpdates) {
  int update_calls = 0;
  int failed_at_update_count = -1;
  EXPECT_CALL(callbacks_a_, onConfigUpdate(_, "v1")).WillOnce([&](const auto&, const auto&) {
    ++update_calls;
    return absl::InvalidArgumentError("a is bad");
  });
  EXPECT_CALL(callbacks_b_, onConfigUpdate(_, "v1")).WillOnce([&](const auto&, const auto&) {
    ++update_calls;
    return absl::OkStatus();
  });
  EXPECT_CALL(callbacks_c_, onConfigUpdate(_, "v1")).WillOnce([&](const auto&, const auto&) {
    ++update_calls;
    return absl::OkStatus();
  });
  EXPECT_CALL(callbacks_a_, onConfigUpdateFailed(ConfigUpdateFailureReason::UpdateRejected, _))
      .WillOnce([&](ConfigUpdateFailureReason, const EnvoyException* e) {
        ASSERT_NE(nullptr, e);
        EXPECT_STREQ("a is bad", e->what());
        failed_at_update_count = update_calls;
      });
  EXPECT_CALL(callbacks_b_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_CALL(callbacks_c_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_THROW_WITH_MESSAGE(watch_map_.onConfigUpdate(resources_, "v1"), WatchUpdateException,
                            "a is bad");
  EXPECT_EQ(3, failed_at_update_count);
}

TEST_F(WatchUpdateErrorTest, SotwFailedWatchRemovedByLaterWatchIsNotNotified) {
  EXPECT_CALL(callbacks_a_, onConfigUpdate(_, "v1")).WillOnce([this] {
    return failFirstThenRemoveIt(watch_a_);
  });
  EXPECT_CALL(callbacks_b_, onConfigUpdate(_, "v1")).WillOnce([this] {
    return failFirstThenRemoveIt(watch_b_);
  });
  EXPECT_CALL(callbacks_c_, onConfigUpdate(_, "v1")).WillOnce([this] {
    return failFirstThenRemoveIt(watch_c_);
  });
  EXPECT_CALL(callbacks_a_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_CALL(callbacks_b_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_CALL(callbacks_c_, onConfigUpdateFailed(_, _)).Times(0);
  // The removed watch's error still NACKs the response.
  EXPECT_THROW_WITH_MESSAGE(watch_map_.onConfigUpdate(resources_, "v1"), WatchUpdateException,
                            "first is bad");
  EXPECT_TRUE(failing_watch_removed_);
}

TEST_F(WatchUpdateErrorTest, DeltaFailedWatchRemovedByLaterWatchIsNotNotified) {
  EXPECT_CALL(callbacks_a_, onConfigUpdate(_, _, "v1")).WillOnce([this] {
    return failFirstThenRemoveIt(watch_a_);
  });
  EXPECT_CALL(callbacks_b_, onConfigUpdate(_, _, "v1")).WillOnce([this] {
    return failFirstThenRemoveIt(watch_b_);
  });
  EXPECT_CALL(callbacks_c_, onConfigUpdate(_, _, "v1")).WillOnce([this] {
    return failFirstThenRemoveIt(watch_c_);
  });
  EXPECT_CALL(callbacks_a_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_CALL(callbacks_b_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_CALL(callbacks_c_, onConfigUpdateFailed(_, _)).Times(0);
  EXPECT_THROW_WITH_MESSAGE(doDeltaUpdate(watch_map_, resources_, {}, "v1"), WatchUpdateException,
                            "first is bad");
  EXPECT_TRUE(failing_watch_removed_);
}

} // namespace
} // namespace Config
} // namespace Envoy
