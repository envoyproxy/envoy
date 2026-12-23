#include <chrono>
#include <memory>
#include <string>

#include "envoy/config/route/v3/route.pb.h"
#include "envoy/config/route/v3/route.pb.validate.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/service/discovery/v3/discovery.pb.h"
#include "envoy/stats/scope.h"

#include "source/common/config/utility.h"
#include "source/common/init/manager_impl.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/router/rds_impl.h"
#include "source/common/router/route_config_update_receiver_impl.h"
#include "source/common/router/route_provider_manager.h"
#include "source/common/router/vhds.h"

#ifdef ENVOY_ADMIN_FUNCTIONALITY
#include "source/server/admin/admin.h"
#endif
#include "test/mocks/config/mocks.h"
#include "test/mocks/init/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/printers.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Router {
namespace {

using ::Envoy::StatusHelpers::HasStatusMessage;
using ::Envoy::StatusHelpers::IsOk;
using ::testing::Not;

class MockRouteConfigUpdateObserver : public Rds::RouteConfigUpdateObserver {
public:
  MOCK_METHOD(void, onConfigWarmed, ());
};

class MockVhdsConfigUpdateReceiver : public VhdsConfigUpdateReceiver {
public:
  MOCK_METHOD(bool, onVhdsUpdate,
              (const VirtualHostRefVector& added_vhosts, std::set<std::string>&& added_resource_ids,
               const Protobuf::RepeatedPtrField<std::string>& removed_resources,
               const std::string& version_info),
              (override));
};

class VhdsTest : public testing::Test {
public:
  void SetUp() override {
    default_vhds_config_ = R"EOF(
name: my_route
vhds:
  config_source:
    api_config_source:
      api_type: DELTA_GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: xds_cluster
)EOF";
  }

  envoy::config::route::v3::VirtualHost buildVirtualHost(const std::string& name,
                                                         const std::string& domain) {
    return TestUtility::parseYaml<envoy::config::route::v3::VirtualHost>(fmt::format(R"EOF(
      name: {}
      domains: [{}]
      routes:
      - match: {{ prefix: "/" }}
        route: {{ cluster: "my_service" }}
    )EOF",
                                                                                     name, domain));
  }

  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource>
  buildAddedResources(const std::vector<envoy::config::route::v3::VirtualHost>& added_or_updated) {
    Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> to_ret;

    for (const auto& vhost : added_or_updated) {
      auto* resource = to_ret.Add();
      resource->set_name(vhost.name());
      resource->set_version("1");
      std::ignore = resource->mutable_resource()->PackFrom(vhost);
    }

    return to_ret;
  }

  Protobuf::RepeatedPtrField<std::string>
  buildRemovedResources(const std::vector<std::string>& removed) {
    return Protobuf::RepeatedPtrField<std::string>{removed.begin(), removed.end()};
  }
  RouteConfigUpdatePtr makeReceiver() {
    return std::make_unique<RouteConfigUpdateReceiverImpl>(proto_traits_, factory_context_,
                                                           context_, /*from_rds=*/false);
  }

  // Applies an RDS update, which is what creates the VHDS subscription of the route configuration.
  RouteConfigUpdatePtr
  makeRouteConfigUpdate(const envoy::config::route::v3::RouteConfiguration& rc) {
    RouteConfigUpdatePtr config_update_info = makeReceiver();
    EXPECT_OK(config_update_info->onRdsUpdate(rc, "1"));
    return config_update_info;
  }

  // Creates and initializes a VHDS subscription, expecting it to start with `expected_resources`.
  void expectSubscriptionStartsWith(const envoy::config::route::v3::RouteConfiguration& rc,
                                    const absl::flat_hash_set<std::string>& expected_resources) {
    testing::NiceMock<MockVhdsConfigUpdateReceiver> receiver;
    auto subscription_or = VhdsSubscription::createVhdsSubscription(
        rc, factory_context_, "vhds_test.", /*from_rds=*/false, receiver, init_manager_);
    ASSERT_OK(subscription_or.status());
    VhdsSubscriptionPtr vhds_subscription = std::move(subscription_or.value());

    Envoy::Config::MockSubscription* mock_subscription =
        factory_context_.cluster_manager_.subscription_factory_.subscription_;
    ASSERT_NE(nullptr, mock_subscription);
    {
      testing::InSequence s;
      EXPECT_CALL(*mock_subscription,
                  accept(absl::flat_hash_set<std::string>{absl::StrCat("my_route/", "*")}));
      EXPECT_CALL(*mock_subscription, start(expected_resources));
    }
    init_watcher_.expectReady().Times(0);
    init_manager_.initialize(init_watcher_);
    ::testing::Mock::VerifyAndClearExpectations(mock_subscription);
    ::testing::Mock::VerifyAndClearExpectations(&init_watcher_);

    // Destroying the subscription marks its init target ready.
    init_watcher_.expectReady();
  }

  envoy::config::route::v3::RouteConfiguration
  routeConfiguration(const RouteConfigUpdateReceiver& receiver) {
    envoy::config::route::v3::RouteConfiguration route_config;
    if (receiver.configInfo().has_value()) {
      EXPECT_OK(MessageUtil::unpackTo(receiver.configInfo().value().config_, route_config));
    }
    return route_config;
  }

  std::vector<std::string> vhostNames(const RouteConfigUpdateReceiver& receiver) {
    std::vector<std::string> names;
    const auto route_config = routeConfiguration(receiver);
    for (const auto& vhost : route_config.virtual_hosts()) {
      names.push_back(vhost.name());
    }
    return names;
  }

  ProtoTraitsImpl proto_traits_;
  NiceMock<Server::Configuration::MockServerFactoryContext> factory_context_;
  Init::ManagerImpl init_manager_{"test route config"};
  Init::ExpectableWatcherImpl init_watcher_;
  Init::TargetHandlePtr init_target_handle_;
  const std::string context_ = "vhds_test";
  Protobuf::util::MessageDifferencer messageDifferencer_;
  std::string default_vhds_config_;
  NiceMock<Envoy::Config::MockSubscriptionFactory> subscription_factory_;
};

// verify that api_type: DELTA_GRPC passes validation
TEST_F(VhdsTest, VhdsInstantiationShouldSucceedWithDELTA_GRPC) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(default_vhds_config_);
  // Creating the receiver's VHDS subscription is part of applying the RDS update.
  makeRouteConfigUpdate(route_config);
}

// A receiver that is destroyed while an update is still waiting for its initial VHDS fetch must not
// notify its observer. The observer owns the receiver, so it is itself being destroyed by then, and
// dropping the VHDS subscription signals the init target that the update warms up with.
TEST_F(VhdsTest, DestroyingTheReceiverWhileWarmingDoesNotNotifyTheObserver) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(default_vhds_config_);

  NiceMock<MockRouteConfigUpdateObserver> observer;
  RouteConfigUpdatePtr config_update_info = makeReceiver();
  config_update_info->setObserver(observer);

  // The route configuration configures VHDS, so it isn't published until the initial VHDS fetch has
  // landed, i.e. it is still warming up here.
  EXPECT_OK(config_update_info->onRdsUpdate(route_config, "1"));
  EXPECT_TRUE(config_update_info->configWarming());

  // Ensure that when the receiver and VHDS subscription are destroyed, the observer is not
  // notified.
  EXPECT_CALL(observer, onConfigWarmed()).Times(0);
  config_update_info.reset();
}

// verify that api_type: GRPC fails validation
TEST_F(VhdsTest, VhdsInstantiationShouldFailWithoutDELTA_GRPC) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: my_route
vhds:
  config_source:
    api_config_source:
      api_type: GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: xds_cluster
  )EOF");
  RouteConfigUpdatePtr config_update_info = makeReceiver();

  EXPECT_THAT(config_update_info->onRdsUpdate(route_config, "1"), Not(IsOk()));
}

// Verify that VHDS over GRPC fails when ADS is using DELTA_GRPC.
TEST_F(VhdsTest, VhdsInstantiationShouldFailWithGrpcAndAdsDeltaGrpc) {
  factory_context_.bootstrap().mutable_dynamic_resources()->mutable_ads_config()->set_api_type(
      envoy::config::core::v3::ApiConfigSource::DELTA_GRPC);
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: my_route
vhds:
  config_source:
    api_config_source:
      api_type: GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: xds_cluster
  )EOF");
  RouteConfigUpdatePtr config_update_info = makeReceiver();

  EXPECT_THAT(config_update_info->onRdsUpdate(route_config, "1"), Not(IsOk()));
}

// verify that ADS with DELTA_GRPC in bootstrap passes validation
TEST_F(VhdsTest, VhdsInstantiationShouldSucceedWithAdsAndDeltaGrpc) {
  // Configure bootstrap with ADS using DELTA_GRPC
  auto& bootstrap = factory_context_.bootstrap();
  auto* dynamic_resources = bootstrap.mutable_dynamic_resources();
  auto* ads_config = dynamic_resources->mutable_ads_config();
  ads_config->set_api_type(envoy::config::core::v3::ApiConfigSource::DELTA_GRPC);

  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: my_route
vhds:
  config_source:
    ads: {}
  )EOF");
  // Creating the receiver's VHDS subscription is part of applying the RDS update.
  makeRouteConfigUpdate(route_config);
}

// verify that ADS without ADS configured in bootstrap fails validation
TEST_F(VhdsTest, VhdsInstantiationShouldFailWithAdsButNoBootstrapConfig) {
  // Don't configure ADS in bootstrap (it's empty by default)

  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: my_route
vhds:
  config_source:
    ads: {}
  )EOF");
  RouteConfigUpdatePtr config_update_info = makeReceiver();

  auto result = config_update_info->onRdsUpdate(route_config, "1");
  EXPECT_THAT(result, HasStatusMessage(
                          "vhds: ADS config source specified but no ADS configured in bootstrap."));
}

// verify that ADS without DELTA_GRPC api_type in bootstrap fails validation
TEST_F(VhdsTest, VhdsInstantiationShouldFailWithAdsButWrongApiType) {
  // Configure bootstrap with ADS using GRPC (not DELTA_GRPC)
  auto& bootstrap = factory_context_.bootstrap();
  auto* dynamic_resources = bootstrap.mutable_dynamic_resources();
  auto* ads_config = dynamic_resources->mutable_ads_config();
  ads_config->set_api_type(envoy::config::core::v3::ApiConfigSource::GRPC);

  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: my_route
vhds:
  config_source:
    ads: {}
  )EOF");
  RouteConfigUpdatePtr config_update_info = makeReceiver();

  auto result = config_update_info->onRdsUpdate(route_config, "1");
  EXPECT_THAT(
      result,
      HasStatusMessage("vhds: ADS must use DELTA_GRPC api_type when used as VHDS config source."));
}

// verify addition/updating of virtual hosts
TEST_F(VhdsTest, VhdsAddsVirtualHosts) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(default_vhds_config_);
  RouteConfigUpdatePtr config_update_info = makeRouteConfigUpdate(route_config);

  EXPECT_EQ(0UL, routeConfiguration(*config_update_info).virtual_hosts_size());

  auto vhost = buildVirtualHost("vhost1", "vhost.first");
  const auto& added_resources = buildAddedResources({vhost});
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  const Protobuf::RepeatedPtrField<std::string> removed_resources;
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, removed_resources, "1"));

  EXPECT_EQ(1UL, routeConfiguration(*config_update_info).virtual_hosts_size());
  EXPECT_TRUE(
      messageDifferencer_.Equals(vhost, routeConfiguration(*config_update_info).virtual_hosts(0)));
}

// verify that an RDS update of virtual hosts leaves VHDS virtual hosts intact
TEST_F(VhdsTest, RdsUpdatesVirtualHosts) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: my_route
virtual_hosts:
- name: vhost_rds1
  domains: ["vhost.rds.first"]
  routes:
  - match: { prefix: "/rdsone" }
    route: { cluster: my_service }
vhds:
  config_source:
    api_config_source:
      api_type: DELTA_GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: xds_cluster
  )EOF");
  const auto updated_route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: my_route
virtual_hosts:
- name: vhost_rds1
  domains: ["vhost.rds.first"]
  routes:
  - match: { prefix: "/rdsone" }
    route: { cluster: my_service }
- name: vhost_rds2
  domains: ["vhost.rds.second"]
  routes:
  - match: { prefix: "/rdstwo" }
    route: { cluster: my_other_service }
vhds:
  config_source:
    api_config_source:
      api_type: DELTA_GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: xds_cluster
  )EOF");
  RouteConfigUpdatePtr config_update_info = makeRouteConfigUpdate(route_config);

  // The route configuration configures VHDS, so it isn't published until the initial VHDS fetch
  // has landed.
  EXPECT_EQ(0UL, routeConfiguration(*config_update_info).virtual_hosts_size());

  auto vhost = buildVirtualHost("vhost_vhds1", "vhost.first");
  const auto& added_resources = buildAddedResources({vhost});
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  const Protobuf::RepeatedPtrField<std::string> removed_resources;
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, removed_resources, "1"));
  EXPECT_EQ(2UL, routeConfiguration(*config_update_info).virtual_hosts_size());

  EXPECT_OK(config_update_info->onRdsUpdate(updated_route_config, "2"));

  EXPECT_EQ(3UL, routeConfiguration(*config_update_info).virtual_hosts_size());
  auto actual_vhost_0 = routeConfiguration(*config_update_info).virtual_hosts(0);
  auto actual_vhost_1 = routeConfiguration(*config_update_info).virtual_hosts(1);
  auto actual_vhost_2 = routeConfiguration(*config_update_info).virtual_hosts(2);
  EXPECT_TRUE("vhost_rds1" == actual_vhost_0.name() || "vhost_rds1" == actual_vhost_1.name() ||
              "vhost_rds1" == actual_vhost_2.name());
  EXPECT_TRUE("vhost_rds2" == actual_vhost_0.name() || "vhost_rds2" == actual_vhost_1.name() ||
              "vhost_rds2" == actual_vhost_2.name());
  EXPECT_TRUE("vhost_vhds1" == actual_vhost_0.name() || "vhost_vhds1" == actual_vhost_1.name() ||
              "vhost_vhds1" == actual_vhost_2.name());
}

// verify that a VHDS update that neither adds nor removes a virtual host leaves the currently
// published route configuration in place instead of rebuilding it
TEST_F(VhdsTest, VhdsUpdateWithoutChangesKeepsTheRouteConfig) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(default_vhds_config_);
  RouteConfigUpdatePtr config_update_info = makeRouteConfigUpdate(route_config);

  // Land the initial VHDS fetch, which is what publishes the route configuration.
  const auto first_added_resources =
      buildAddedResources({buildVirtualHost("vhost1", "vhost1.com")});
  const auto first_decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(first_added_resources);
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      first_decoded_resources.refvec_, {}, "2"));
  const auto config_before_update = config_update_info->parsedConfiguration();
  ASSERT_NE(nullptr, config_before_update);

  const Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> added_resources;
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, buildRemovedResources({"never_added_vhost"}), "2"));

  // No new route configuration was built.
  EXPECT_EQ(config_before_update, config_update_info->parsedConfiguration());
}

// verify that a VHDS update that neither adds nor removes a virtual host records that it carried
// no resource ids, so that the ids of the previous update aren't resolved a second time
TEST_F(VhdsTest, VhdsUpdateWithoutChangesClearsTheResourceIdsOfTheLastUpdate) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(default_vhds_config_);
  RouteConfigUpdatePtr config_update_info = makeRouteConfigUpdate(route_config);

  // An update that actually adds a virtual host records its resource id.
  const auto added_resources = buildAddedResources({buildVirtualHost("vhost1", "vhost1.com")});
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, {}, "2"));
  EXPECT_THAT(config_update_info->resourceIdsInLastVhdsUpdate(),
              ::testing::UnorderedElementsAre("vhost1"));

  // A following no-op update carried no resource ids, so none are left over from the one above.
  const Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> no_added_resources;
  const auto no_decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(no_added_resources);
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      no_decoded_resources.refvec_, buildRemovedResources({"never_added_vhost"}), "3"));
  EXPECT_TRUE(config_update_info->resourceIdsInLastVhdsUpdate().empty());
}

// verify that the resource ids of published VHDS updates accumulate, so that a repeated on-demand
// request for an already answered alias can be answered locally
TEST_F(VhdsTest, VhdsAnsweredResourceIdsAccumulateAcrossUpdates) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(default_vhds_config_);
  RouteConfigUpdatePtr config_update_info = makeRouteConfigUpdate(route_config);
  EXPECT_FALSE(config_update_info->vhdsResourceIdAnswered("vhost1"));

  // The first update answers a requested id with a virtual host delivered under its name.
  config_update_info->updateOnDemand("vhost1");
  const auto added_resources = buildAddedResources({buildVirtualHost("vhost1", "vhost1.com")});
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, {}, "2"));
  EXPECT_TRUE(config_update_info->vhdsResourceIdAnswered("vhost1"));
  EXPECT_FALSE(config_update_info->vhdsResourceIdAnswered("my_route/unknown.com"));

  // The second update is an empty resource, the way the server answers for an alias it couldn't
  // resolve. Its id accumulates next to the one of the first update instead of replacing it.
  config_update_info->updateOnDemand("my_route/unknown.com");
  Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> empty_resource;
  empty_resource.Add()->set_name("my_route/unknown.com");
  const auto decoded_empty_resource =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(empty_resource);
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_empty_resource.refvec_, {}, "3"));
  EXPECT_TRUE(config_update_info->vhdsResourceIdAnswered("my_route/unknown.com"));
  EXPECT_TRUE(config_update_info->vhdsResourceIdAnswered("vhost1"));

  // Removing the virtual host doesn't withdraw the answer: the published configuration now
  // answers that the virtual host doesn't exist, and the subscription to the id stays, so the
  // server pushes an update on its own if the virtual host comes back.
  const Protobuf::RepeatedPtrField<envoy::service::discovery::v3::Resource> nothing_added;
  const auto decoded_nothing_added =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(nothing_added);
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_nothing_added.refvec_, buildRemovedResources({"vhost1"}), "4"));
  EXPECT_TRUE(config_update_info->vhdsResourceIdAnswered("vhost1"));
}

// verify that accumulated answers don't survive the VHDS subscription they came from: a changed
// VHDS configuration creates a new subscription which isn't subscribed to the previously answered
// aliases, so nothing guarantees pushes for them any more
TEST_F(VhdsTest, VhdsAnsweredResourceIdsAreDroppedWithTheSubscription) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(default_vhds_config_);
  RouteConfigUpdatePtr config_update_info = makeRouteConfigUpdate(route_config);

  config_update_info->updateOnDemand("vhost1");
  const auto added_resources = buildAddedResources({buildVirtualHost("vhost1", "vhost1.com")});
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, {}, "2"));
  EXPECT_TRUE(config_update_info->vhdsResourceIdAnswered("vhost1"));

  // An RDS update with a different VHDS config source replaces the subscription.
  const auto updated_route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: my_route
vhds:
  config_source:
    api_config_source:
      api_type: DELTA_GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: another_xds_cluster
  )EOF");
  EXPECT_OK(config_update_info->onRdsUpdate(updated_route_config, "2"));
  EXPECT_FALSE(config_update_info->vhdsResourceIdAnswered("vhost1"));

  // The request made on the old subscription is forgotten too: the same update pushed again on
  // the new subscription doesn't mark the id answered, because the new subscription holds no
  // interest in it until it is requested again.
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, {}, "3"));
  EXPECT_FALSE(config_update_info->vhdsResourceIdAnswered("vhost1"));
}

// verify that names and aliases the server volunteered without a request never enter the
// answered cache: Envoy holds no subscription interest in them, so nothing guarantees pushes
// for them after a stream reconnect, and answering them locally would serve stale data forever
TEST_F(VhdsTest, VhdsUnrequestedResourceIdsAreNotAnswered) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(default_vhds_config_);
  RouteConfigUpdatePtr config_update_info = makeRouteConfigUpdate(route_config);

  // The server pushes a virtual host unsolicited, with an alias attached on its own.
  auto added_resources = buildAddedResources({buildVirtualHost("vhost1", "vhost1.com")});
  added_resources.Mutable(0)->add_aliases("my_route/vhost1.com");
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, {}, "2"));
  EXPECT_FALSE(config_update_info->vhdsResourceIdAnswered("vhost1"));
  EXPECT_FALSE(config_update_info->vhdsResourceIdAnswered("my_route/vhost1.com"));

  // Once the alias is requested and the server answers it, it is cached. The name the server
  // chose on its own still isn't.
  config_update_info->updateOnDemand("my_route/vhost1.com");
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, {}, "3"));
  EXPECT_TRUE(config_update_info->vhdsResourceIdAnswered("my_route/vhost1.com"));
  EXPECT_FALSE(config_update_info->vhdsResourceIdAnswered("vhost1"));
}

// verify that accumulated answers survive an RDS update that changes only the virtual hosts: the
// VHDS configuration is unchanged, so the subscription that holds the interest in the answered
// aliases is kept, and the published configuration keeps reflecting the server's answers
TEST_F(VhdsTest, VhdsAnsweredResourceIdsSurviveRdsUpdateThatKeepsTheSubscription) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(default_vhds_config_);
  RouteConfigUpdatePtr config_update_info = makeRouteConfigUpdate(route_config);

  config_update_info->updateOnDemand("vhost1");
  const auto added_resources = buildAddedResources({buildVirtualHost("vhost1", "vhost1.com")});
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, {}, "2"));
  EXPECT_TRUE(config_update_info->vhdsResourceIdAnswered("vhost1"));

  // An RDS update with the same VHDS config source but different virtual hosts keeps the
  // subscription.
  auto updated_route_config = route_config;
  auto* rds_vhost = updated_route_config.add_virtual_hosts();
  rds_vhost->set_name("vhost_rds1");
  rds_vhost->add_domains("vhost.rds.first");
  EXPECT_OK(config_update_info->onRdsUpdate(updated_route_config, "2"));
  EXPECT_TRUE(config_update_info->vhdsResourceIdAnswered("vhost1"));

  // The published configuration still carries the answered virtual host, merged with the new RDS
  // virtual host, so the locally served answer stays correct.
  std::vector<std::string> vhost_names;
  const auto current_config = routeConfiguration(*config_update_info);
  for (const auto& vhost : current_config.virtual_hosts()) {
    vhost_names.push_back(vhost.name());
  }
  EXPECT_THAT(vhost_names, ::testing::UnorderedElementsAre("vhost_rds1", "vhost1"));
}

TEST_F(VhdsTest, AliasToDomainName) {
  EXPECT_EQ("my_route/example.com", VhdsSubscription::domainNameToAlias("my_route", "example.com"));
  EXPECT_EQ("example.com", VhdsSubscription::aliasToDomainName("my_route/example.com"));
  EXPECT_EQ("example.com", VhdsSubscription::aliasToDomainName("prefix/my_route/example.com"));
  EXPECT_EQ("example.com", VhdsSubscription::aliasToDomainName("example.com"));
  EXPECT_EQ("", VhdsSubscription::aliasToDomainName("my_route/"));
  EXPECT_EQ("", VhdsSubscription::aliasToDomainName(""));
}

// verify that when RDS and VHDS define virtual hosts with the same name, VHDS takes precedence
TEST_F(VhdsTest, VhdsOverridesRdsVirtualHostWithSameName) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: my_route
virtual_hosts:
- name: overlapping_vhost
  domains: ["vhost.rds.domain"]
  routes:
  - match: { prefix: "/rds" }
    route: { cluster: rds_service }
- name: vhost_rds_only
  domains: ["vhost.rds.only"]
  routes:
  - match: { prefix: "/rdsonly" }
    route: { cluster: rds_only_service }
vhds:
  config_source:
    api_config_source:
      api_type: DELTA_GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: xds_cluster
  )EOF");
  RouteConfigUpdatePtr config_update_info = makeRouteConfigUpdate(route_config);
  // The route configuration configures VHDS, so it isn't published until the initial VHDS fetch
  // has landed.
  EXPECT_EQ(0UL, routeConfiguration(*config_update_info).virtual_hosts_size());

  // Add a VHDS virtual host with the same name as one of the RDS virtual hosts
  auto vhost = buildVirtualHost("overlapping_vhost", "vhost.vhds.domain");
  const auto& added_resources = buildAddedResources({vhost});
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  const Protobuf::RepeatedPtrField<std::string> removed_resources;
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, removed_resources, "1"));

  // Should have 2 virtual hosts: vhost_rds_only from RDS + overlapping_vhost from VHDS
  const auto current_config = routeConfiguration(*config_update_info);
  EXPECT_EQ(2UL, current_config.virtual_hosts_size());

  // Verify the VHDS version of the overlapping vhost is used (with vhds domain, not rds domain)
  bool found_vhds_version = false;
  bool found_rds_only = false;
  for (const auto& vh : current_config.virtual_hosts()) {
    if (vh.name() == "overlapping_vhost") {
      // The VHDS version should have "vhost.vhds.domain", not "vhost.rds.domain"
      EXPECT_EQ("vhost.vhds.domain", vh.domains(0));
      found_vhds_version = true;
    } else if (vh.name() == "vhost_rds_only") {
      found_rds_only = true;
    }
  }
  EXPECT_TRUE(found_vhds_version) << "VHDS version of overlapping_vhost not found";
  EXPECT_TRUE(found_rds_only) << "vhost_rds_only not found";
}

// verify VHDS precedence is maintained after an RDS update
TEST_F(VhdsTest, VhdsOverridesRdsVirtualHostAfterRdsUpdate) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: my_route
virtual_hosts:
- name: overlapping_vhost
  domains: ["vhost.rds.domain"]
  routes:
  - match: { prefix: "/rds" }
    route: { cluster: rds_service }
vhds:
  config_source:
    api_config_source:
      api_type: DELTA_GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: xds_cluster
  )EOF");
  RouteConfigUpdatePtr config_update_info = makeRouteConfigUpdate(route_config);

  // Add a VHDS virtual host with the same name
  auto vhost = buildVirtualHost("overlapping_vhost", "vhost.vhds.domain");
  const auto& added_resources = buildAddedResources({vhost});
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  const Protobuf::RepeatedPtrField<std::string> removed_resources;
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, removed_resources, "1"));

  // Now trigger an RDS update that still has the same-named vhost
  const auto updated_route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: my_route
virtual_hosts:
- name: overlapping_vhost
  domains: ["vhost.rds.updated"]
  routes:
  - match: { prefix: "/rds-updated" }
    route: { cluster: rds_updated_service }
- name: vhost_rds_new
  domains: ["vhost.rds.new"]
  routes:
  - match: { prefix: "/rdsnew" }
    route: { cluster: rds_new_service }
vhds:
  config_source:
    api_config_source:
      api_type: DELTA_GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: xds_cluster
  )EOF");
  EXPECT_OK(config_update_info->onRdsUpdate(updated_route_config, "2"));

  // Should have 2: vhost_rds_new from RDS + overlapping_vhost from VHDS
  const auto current_config = routeConfiguration(*config_update_info);
  EXPECT_EQ(2UL, current_config.virtual_hosts_size());

  // Verify VHDS version still takes precedence after RDS update
  bool found_vhds_version = false;
  for (const auto& vh : current_config.virtual_hosts()) {
    if (vh.name() == "overlapping_vhost") {
      EXPECT_EQ("vhost.vhds.domain", vh.domains(0));
      found_vhds_version = true;
    }
  }
  EXPECT_TRUE(found_vhds_version) << "VHDS version of overlapping_vhost not found after RDS update";
}

// verify that removing a VHDS virtual host that was overriding an RDS one causes the RDS vhost to
// reappear
TEST_F(VhdsTest, RemovingVhdsVirtualHostRestoresRdsVirtualHost) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: my_route
virtual_hosts:
- name: overlapping_vhost
  domains: ["vhost.rds.domain"]
  routes:
  - match: { prefix: "/rds" }
    route: { cluster: rds_service }
vhds:
  config_source:
    api_config_source:
      api_type: DELTA_GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: xds_cluster
  )EOF");
  RouteConfigUpdatePtr config_update_info = makeRouteConfigUpdate(route_config);
  // The route configuration configures VHDS, so it isn't published until the initial VHDS fetch
  // has landed.
  EXPECT_EQ(0UL, routeConfiguration(*config_update_info).virtual_hosts_size());

  // Add a VHDS virtual host with the same name as the RDS one
  auto vhost = buildVirtualHost("overlapping_vhost", "vhost.vhds.domain");
  const auto& added_resources = buildAddedResources({vhost});
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  Protobuf::RepeatedPtrField<std::string> removed_resources;
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, removed_resources, "1"));

  // VHDS version should override
  EXPECT_EQ(1UL, routeConfiguration(*config_update_info).virtual_hosts_size());
  EXPECT_EQ("vhost.vhds.domain",
            routeConfiguration(*config_update_info).virtual_hosts(0).domains(0));

  // Now remove the VHDS virtual host
  const auto no_added_resources = buildAddedResources({});
  const auto no_decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(no_added_resources);
  Protobuf::RepeatedPtrField<std::string> resources_to_remove;
  *resources_to_remove.Add() = "overlapping_vhost";
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      no_decoded_resources.refvec_, resources_to_remove, "2"));

  // The RDS virtual host should reappear
  EXPECT_EQ(1UL, routeConfiguration(*config_update_info).virtual_hosts_size());
  EXPECT_EQ("overlapping_vhost", routeConfiguration(*config_update_info).virtual_hosts(0).name());
  EXPECT_EQ("vhost.rds.domain",
            routeConfiguration(*config_update_info).virtual_hosts(0).domains(0));
}

// verify that with the runtime guard disabled, RDS and VHDS virtual hosts with the same name are
// both kept
TEST_F(VhdsTest, VhdsDoesNotOverrideRdsVirtualHostWithRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.vhds_overrides_rds_virtual_hosts_with_same_name", "false"}});
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: my_route
virtual_hosts:
- name: overlapping_vhost
  domains: ["vhost.rds.domain"]
  routes:
  - match: { prefix: "/rds" }
    route: { cluster: rds_service }
vhds:
  config_source:
    api_config_source:
      api_type: DELTA_GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: xds_cluster
  )EOF");
  RouteConfigUpdatePtr config_update_info = makeRouteConfigUpdate(route_config);

  auto vhost = buildVirtualHost("overlapping_vhost", "vhost.vhds.domain");
  const auto& added_resources = buildAddedResources({vhost});
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  const Protobuf::RepeatedPtrField<std::string> removed_resources;
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, removed_resources, "1"));

  // Both the RDS and the VHDS versions of overlapping_vhost are kept, RDS first.
  const auto current_config = routeConfiguration(*config_update_info);
  const auto& virtual_hosts = current_config.virtual_hosts();
  ASSERT_EQ(2, virtual_hosts.size());
  EXPECT_EQ("overlapping_vhost", virtual_hosts[0].name());
  EXPECT_EQ("vhost.rds.domain", virtual_hosts[0].domains(0));
  EXPECT_EQ("overlapping_vhost", virtual_hosts[1].name());
  EXPECT_EQ("vhost.vhds.domain", virtual_hosts[1].domains(0));
}

TEST_F(VhdsTest, WaitForWarmOnInitFalseMarksInitTargetReadyImmediately) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: my_route
vhds:
  config_source:
    api_config_source:
      api_type: DELTA_GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: xds_cluster
  wait_for_warm_on_init: false
)EOF");

  testing::NiceMock<MockVhdsConfigUpdateReceiver> receiver;
  auto subscription_or = VhdsSubscription::createVhdsSubscription(
      route_config, factory_context_, "vhds_test.", /*from_rds=*/false, receiver, init_manager_);
  ASSERT_OK(subscription_or.status());
  VhdsSubscriptionPtr vhds_subscription = std::move(subscription_or.value());

  Envoy::Config::MockSubscription* mock_subscription =
      factory_context_.cluster_manager_.subscription_factory_.subscription_;
  Envoy::Config::SubscriptionCallbacks* vhds_callbacks =
      factory_context_.cluster_manager_.subscription_factory_.callbacks_;
  ASSERT_NE(nullptr, mock_subscription);
  ASSERT_NE(nullptr, vhds_callbacks);

  {
    testing::InSequence s;
    EXPECT_CALL(*mock_subscription, accept(absl::flat_hash_set<std::string>{"my_route/*"}));
    EXPECT_CALL(*mock_subscription, start(absl::flat_hash_set<std::string>{}));
    init_watcher_.expectReady();
  }
  init_manager_.initialize(init_watcher_);
  ::testing::Mock::VerifyAndClearExpectations(&init_watcher_);

  // Later VHDS updates and failures must not re-fire the already-ready init watcher.
  init_watcher_.expectReady().Times(0);

  auto vhost = buildVirtualHost("vhost1", "vhost.first");
  const auto added_resources = buildAddedResources({vhost});
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  EXPECT_CALL(receiver, onVhdsUpdate(::testing::SizeIs(1), ::testing::_, ::testing::_, "1"))
      .WillOnce(::testing::Return(true));
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_resources.refvec_, {}, "1"));

  vhds_callbacks->onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason::FetchTimedout,
                                       nullptr);
}

TEST_F(VhdsTest, ExplicitWaitForWarmOnInitTrueBlocksUntilVhdsUpdateOrFailure) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: my_route
vhds:
  config_source:
    api_config_source:
      api_type: DELTA_GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: xds_cluster
  wait_for_warm_on_init: true
)EOF");

  // Unblocks on initial VHDS update.
  {
    testing::NiceMock<MockVhdsConfigUpdateReceiver> receiver;
    auto subscription_or = VhdsSubscription::createVhdsSubscription(
        route_config, factory_context_, "vhds_test.", /*from_rds=*/false, receiver, init_manager_);
    ASSERT_OK(subscription_or.status());
    VhdsSubscriptionPtr vhds_subscription = std::move(subscription_or.value());

    Envoy::Config::MockSubscription* mock_subscription =
        factory_context_.cluster_manager_.subscription_factory_.subscription_;
    Envoy::Config::SubscriptionCallbacks* vhds_callbacks =
        factory_context_.cluster_manager_.subscription_factory_.callbacks_;
    ASSERT_NE(nullptr, mock_subscription);
    ASSERT_NE(nullptr, vhds_callbacks);

    EXPECT_CALL(*mock_subscription, accept(absl::flat_hash_set<std::string>{"my_route/*"}));
    EXPECT_CALL(*mock_subscription, start(absl::flat_hash_set<std::string>{}));
    init_watcher_.expectReady().Times(0);
    init_manager_.initialize(init_watcher_);
    ::testing::Mock::VerifyAndClearExpectations(&init_watcher_);

    auto vhost = buildVirtualHost("vhost1", "vhost.first");
    const auto added_resources = buildAddedResources({vhost});
    const auto decoded_resources =
        TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
    EXPECT_CALL(receiver, onVhdsUpdate(::testing::SizeIs(1), ::testing::_, ::testing::_, "1"))
        .WillOnce(::testing::Return(true));
    init_watcher_.expectReady();
    EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_resources.refvec_, {}, "1"));
  }

  // Also unblocks on initial VHDS failure.
  {
    Init::ManagerImpl failure_init_manager("failure test route config");
    Init::ExpectableWatcherImpl failure_init_watcher;
    testing::NiceMock<MockVhdsConfigUpdateReceiver> receiver;
    auto subscription_or = VhdsSubscription::createVhdsSubscription(
        route_config, factory_context_, "vhds_test.", /*from_rds=*/false, receiver,
        failure_init_manager);
    ASSERT_OK(subscription_or.status());
    VhdsSubscriptionPtr vhds_subscription = std::move(subscription_or.value());

    Envoy::Config::SubscriptionCallbacks* vhds_callbacks =
        factory_context_.cluster_manager_.subscription_factory_.callbacks_;
    ASSERT_NE(nullptr, vhds_callbacks);

    failure_init_watcher.expectReady().Times(0);
    failure_init_manager.initialize(failure_init_watcher);
    ::testing::Mock::VerifyAndClearExpectations(&failure_init_watcher);

    failure_init_watcher.expectReady();
    vhds_callbacks->onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason::FetchTimedout,
                                         nullptr);
  }
}

TEST_F(VhdsTest, WithoutDefaultResourcesStartsWithNoDefaultResources) {
  expectSubscriptionStartsWith(
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(default_vhds_config_),
      {});
}

TEST_F(VhdsTest, EmptyDefaultResourcesIsRejected) {
  const auto route_config = TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
      default_vhds_config_ + "  default_resources: {}\n");
  ASSERT_TRUE(route_config.vhds().has_default_resources());
  testing::NiceMock<MockVhdsConfigUpdateReceiver> receiver;
  auto subscription_or = VhdsSubscription::createVhdsSubscription(
      route_config, factory_context_, "vhds_test.", /*from_rds=*/false, receiver, init_manager_);
  EXPECT_FALSE(subscription_or.ok());
  EXPECT_THAT(subscription_or.status().message(),
              ::testing::HasSubstr("at least one of individual_resources or collection_resources"));
}

TEST_F(VhdsTest, DefaultResourcesAreSubscribedOnStart) {
  const auto route_config = TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
      default_vhds_config_ +
      "  default_resources: {individual_resources: [my_route/vhost1, my_route/vhost2]}\n");
  expectSubscriptionStartsWith(route_config, {"my_route/vhost1", "my_route/vhost2"});
}

TEST_F(VhdsTest, DefaultResourcesWithoutRouteConfigPrefixAreSubscribedVerbatim) {
  const auto route_config = TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
      default_vhds_config_ +
      "  default_resources: {individual_resources: [custom/vhost1, vhost2]}\n");
  expectSubscriptionStartsWith(route_config, {"custom/vhost1", "vhost2"});
}

TEST_F(VhdsTest, DuplicateDefaultResourcesAreRejected) {
  const auto route_config = TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
      default_vhds_config_ + "  default_resources: {individual_resources: [vhost1, vhost1]}\n");
  testing::NiceMock<MockVhdsConfigUpdateReceiver> receiver;
  auto subscription_or = VhdsSubscription::createVhdsSubscription(
      route_config, factory_context_, "vhds_test.", /*from_rds=*/false, receiver, init_manager_);
  EXPECT_FALSE(subscription_or.ok());
  EXPECT_THAT(subscription_or.status().message(), ::testing::HasSubstr("duplicate entry 'vhost1'"));
}

TEST_F(VhdsTest, DefaultResourcesPrefixedCollectionIsSubscribedOnStart) {
  const auto route_config = TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
      default_vhds_config_ + "  default_resources: {individual_resources: [my_route/vhost1], "
                             "collection_resources: [\"my_route/foo/*\"]}\n");
  EXPECT_NO_THROW(TestUtility::validate(route_config));
  expectSubscriptionStartsWith(route_config, {"my_route/foo/*", "my_route/vhost1"});
}

TEST_F(VhdsTest, DefaultResourcesOverlappingPrefixedCollectionIsSubscribedOnStart) {
  const auto route_config = TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
      default_vhds_config_ + "  default_resources: {individual_resources: [my_route/foo/bar], "
                             "collection_resources: [\"my_route/foo/*\"]}\n");
  EXPECT_NO_THROW(TestUtility::validate(route_config));
  expectSubscriptionStartsWith(route_config, {"my_route/foo/*", "my_route/foo/bar"});
}

TEST_F(VhdsTest, DefaultResourcesRejectsEmptyResource) {
  const auto route_config = TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
      default_vhds_config_ + "  default_resources: {individual_resources: [vhost1, \"\"]}\n");
  EXPECT_THROW_WITH_REGEX(TestUtility::validate(route_config), EnvoyException,
                          "IndividualResources.*value length must be at least 1");
}

TEST_F(VhdsTest, DefaultResourcesSingleWildcardIsSubscribedVerbatim) {
  const auto route_config = TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
      default_vhds_config_ + "  default_resources: {collection_resources: [\"*\"]}\n");
  EXPECT_NO_THROW(TestUtility::validate(route_config));
  expectSubscriptionStartsWith(route_config, {"*"});
}

TEST_F(VhdsTest, DefaultResourcesRouteConfigCollectionIsSubscribedVerbatim) {
  const auto route_config = TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
      default_vhds_config_ + "  default_resources: {collection_resources: [\"my_route/*\"]}\n");
  EXPECT_NO_THROW(TestUtility::validate(route_config));
  expectSubscriptionStartsWith(route_config, {"my_route/*"});
}

TEST_F(VhdsTest, DefaultResourcesCollectionInIndividualResourcesIsRejected) {
  const auto route_config = TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
      default_vhds_config_ + "  default_resources: {individual_resources: [\"my_route/*\"]}\n");
  testing::NiceMock<MockVhdsConfigUpdateReceiver> receiver;
  auto subscription_or = VhdsSubscription::createVhdsSubscription(
      route_config, factory_context_, "vhds_test.", /*from_rds=*/false, receiver, init_manager_);
  EXPECT_FALSE(subscription_or.ok());
  EXPECT_THAT(subscription_or.status().message(),
              ::testing::HasSubstr("must not be '*' or end in '/*'"));
}

TEST_F(VhdsTest, DefaultResourcesListCollectionIsRejected) {
  const auto route_config = TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
      default_vhds_config_ + "  default_resources: {collection_resources: [my_route/list]}\n");
  testing::NiceMock<MockVhdsConfigUpdateReceiver> receiver;
  auto subscription_or = VhdsSubscription::createVhdsSubscription(
      route_config, factory_context_, "vhds_test.", /*from_rds=*/false, receiver, init_manager_);
  EXPECT_FALSE(subscription_or.ok());
  EXPECT_THAT(subscription_or.status().message(),
              ::testing::HasSubstr("list collection, which is not currently supported"));
}

TEST_F(VhdsTest, DefaultResourcesWildcardWithOtherResourcesIsRejected) {
  const auto route_config = TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
      default_vhds_config_ + "  default_resources: {individual_resources: [vhost1], "
                             "collection_resources: [\"*\"]}\n");
  testing::NiceMock<MockVhdsConfigUpdateReceiver> receiver;
  auto subscription_or = VhdsSubscription::createVhdsSubscription(
      route_config, factory_context_, "vhds_test.", /*from_rds=*/false, receiver, init_manager_);
  EXPECT_FALSE(subscription_or.ok());
  EXPECT_THAT(subscription_or.status().message(),
              ::testing::HasSubstr("'*' must be the only entry in"));
}

TEST_F(VhdsTest, RdsUpdateChangingDefaultResourcesRestartsSubscriptionWithNewResources) {
  auto route_config = TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
      default_vhds_config_ + "  default_resources: {individual_resources: [my_route/vhost1]}\n");
  RouteConfigUpdatePtr config_update_info = makeRouteConfigUpdate(route_config);

  // Land the initial VHDS fetch so that the receiver is initialized.
  const auto added_resources =
      buildAddedResources({buildVirtualHost("my_route/vhost1", "vhost1.com")});
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, {}, "1"));
  ASSERT_FALSE(config_update_info->configWarming());

  // A changed default_resources replaces the subscription, which starts with the new resources.
  auto mock_subscription = std::make_unique<NiceMock<Envoy::Config::MockSubscription>>();
  Envoy::Config::MockSubscription* mock_subscription_ptr = mock_subscription.get();
  EXPECT_CALL(factory_context_.cluster_manager_.subscription_factory_,
              subscriptionFromConfigSource(_, _, _, _, _, _))
      .WillOnce([&mock_subscription](const envoy::config::core::v3::ConfigSource&,
                                     absl::string_view, Stats::Scope&,
                                     Envoy::Config::SubscriptionCallbacks&,
                                     Envoy::Config::OpaqueResourceDecoderSharedPtr,
                                     const Envoy::Config::SubscriptionOptions&) {
        return absl::StatusOr<Envoy::Config::SubscriptionPtr>(std::move(mock_subscription));
      });
  EXPECT_CALL(*mock_subscription_ptr, accept(absl::flat_hash_set<std::string>{"my_route/*"}));
  EXPECT_CALL(*mock_subscription_ptr,
              start(absl::flat_hash_set<std::string>{"my_route/vhost2", "my_route/vhost3"}));

  auto updated_route_config = route_config;
  auto* default_resources = updated_route_config.mutable_vhds()->mutable_default_resources();
  default_resources->clear_individual_resources();
  default_resources->add_individual_resources("my_route/vhost2");
  default_resources->add_individual_resources("my_route/vhost3");
  EXPECT_OK(config_update_info->onRdsUpdate(updated_route_config, "2"));
  // The virtual host of the replaced subscription stays in the routing table.
  EXPECT_THAT(vhostNames(*config_update_info), ::testing::ElementsAre("my_route/vhost1"));
}

TEST_F(VhdsTest, RdsUpdateWithUnchangedDefaultResourcesKeepsSubscription) {
  const auto route_config = TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(
      default_vhds_config_ + "  default_resources: {individual_resources: [my_route/vhost1]}\n");
  RouteConfigUpdatePtr config_update_info = makeRouteConfigUpdate(route_config);

  const auto added_resources =
      buildAddedResources({buildVirtualHost("my_route/vhost1", "vhost1.com")});
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, {}, "1"));
  ASSERT_FALSE(config_update_info->configWarming());

  EXPECT_CALL(factory_context_.cluster_manager_.subscription_factory_,
              subscriptionFromConfigSource(_, _, _, _, _, _))
      .Times(0);
  auto updated_route_config = route_config;
  auto* rds_vhost = updated_route_config.add_virtual_hosts();
  rds_vhost->set_name("vhost_rds1");
  rds_vhost->add_domains("vhost.rds.first");
  EXPECT_OK(config_update_info->onRdsUpdate(updated_route_config, "2"));
}

TEST_F(VhdsTest, WaitForWarmOnInitFalsePublishesStaticVirtualHostsBeforeVhdsUpdate) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: my_route
virtual_hosts:
- name: vhost_static
  domains: ["static.vhost"]
  routes:
  - match: { prefix: "/" }
    route: { cluster: static_service }
vhds:
  config_source:
    api_config_source:
      api_type: DELTA_GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: xds_cluster
  wait_for_warm_on_init: false
)EOF");

  NiceMock<MockRouteConfigUpdateObserver> observer;
  RouteConfigUpdatePtr config_update_info = makeReceiver();
  config_update_info->setObserver(observer);

  auto mock_subscription = std::make_unique<NiceMock<Envoy::Config::MockSubscription>>();
  Envoy::Config::MockSubscription* mock_subscription_ptr = mock_subscription.get();
  Envoy::Config::SubscriptionCallbacks* vhds_callbacks = nullptr;
  EXPECT_CALL(factory_context_.cluster_manager_.subscription_factory_,
              subscriptionFromConfigSource(_, _, _, _, _, _))
      .WillOnce([&mock_subscription,
                 &vhds_callbacks](const envoy::config::core::v3::ConfigSource&, absl::string_view,
                                  Stats::Scope&, Envoy::Config::SubscriptionCallbacks& callbacks,
                                  Envoy::Config::OpaqueResourceDecoderSharedPtr,
                                  const Envoy::Config::SubscriptionOptions&) {
        vhds_callbacks = &callbacks;
        return absl::StatusOr<Envoy::Config::SubscriptionPtr>(std::move(mock_subscription));
      });
  EXPECT_CALL(*mock_subscription_ptr, accept(absl::flat_hash_set<std::string>{"my_route/*"}));
  EXPECT_CALL(*mock_subscription_ptr, start(absl::flat_hash_set<std::string>{}));
  EXPECT_CALL(observer, onConfigWarmed());

  EXPECT_OK(config_update_info->onRdsUpdate(route_config, "1"));
  ::testing::Mock::VerifyAndClearExpectations(&observer);
  ASSERT_NE(nullptr, vhds_callbacks);

  // Static virtual hosts are published and routable immediately while VHDS has not responded yet.
  EXPECT_FALSE(config_update_info->configWarming());
  auto initial_config =
      std::static_pointer_cast<const Config>(config_update_info->parsedConfiguration());
  ASSERT_NE(nullptr, initial_config);
  StreamInfo::StreamInfoImpl stream_info(Http::Protocol::Http11, factory_context_.timeSource(),
                                         nullptr, StreamInfo::FilterState::LifeSpan::FilterChain);
  RouteConstSharedPtr static_route = initial_config->route(
      Http::TestRequestHeaderMapImpl{
          {":authority", "static.vhost"}, {":path", "/"}, {"x-forwarded-proto", "http"}},
      stream_info, 0);
  ASSERT_NE(nullptr, static_route);
  ASSERT_NE(nullptr, static_route->routeEntry());
  EXPECT_EQ("static_service", static_route->routeEntry()->clusterName());
  EXPECT_EQ(nullptr, initial_config
                         ->route(Http::TestRequestHeaderMapImpl{{":authority", "vhost.first"},
                                                                {":path", "/"},
                                                                {"x-forwarded-proto", "http"}},
                                 stream_info, 0)
                         .route);

  // Subsequent VHDS update merges cleanly into the published route configuration.
  auto vhost = buildVirtualHost("vhost1", "vhost.first");
  const auto added_resources = buildAddedResources({vhost});
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  EXPECT_CALL(observer, onConfigWarmed());
  EXPECT_OK(vhds_callbacks->onConfigUpdate(decoded_resources.refvec_, {}, "2"));
  ::testing::Mock::VerifyAndClearExpectations(&observer);

  auto merged_config =
      std::static_pointer_cast<const Config>(config_update_info->parsedConfiguration());
  ASSERT_NE(nullptr, merged_config);
  EXPECT_EQ("static_service",
            merged_config
                ->route(Http::TestRequestHeaderMapImpl{{":authority", "static.vhost"},
                                                       {":path", "/"},
                                                       {"x-forwarded-proto", "http"}},
                        stream_info, 0)
                ->routeEntry()
                ->clusterName());
  EXPECT_EQ("my_service", merged_config
                              ->route(Http::TestRequestHeaderMapImpl{{":authority", "vhost.first"},
                                                                     {":path", "/"},
                                                                     {"x-forwarded-proto", "http"}},
                                      stream_info, 0)
                              ->routeEntry()
                              ->clusterName());

  // onConfigUpdateFailed is also a safe no-op after wait_for_warm_on_init: false already marked
  // ready.
  EXPECT_CALL(observer, onConfigWarmed()).Times(0);
  vhds_callbacks->onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason::FetchTimedout,
                                       nullptr);
}

TEST_F(VhdsTest, VhdsSubscriptionSurvivesRdsUpdateTogglingWaitForWarmOnInit) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(default_vhds_config_);
  RouteConfigUpdatePtr config_update_info = makeRouteConfigUpdate(route_config);

  config_update_info->updateOnDemand("vhost1");
  const auto added_resources = buildAddedResources({buildVirtualHost("vhost1", "vhost1.com")});
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, {}, "1"));
  ASSERT_FALSE(config_update_info->configWarming());
  EXPECT_TRUE(config_update_info->vhdsResourceIdAnswered("vhost1"));
  EXPECT_FALSE(routeConfiguration(*config_update_info).vhds().has_wait_for_warm_on_init());

  // Toggling wait_for_warm_on_init on an already-initialized route configuration with unchanged
  // config_source must keep the active VHDS subscription, answered resource IDs, and VHDS vhosts.
  EXPECT_CALL(factory_context_.cluster_manager_.subscription_factory_,
              subscriptionFromConfigSource(_, _, _, _, _, _))
      .Times(0);

  auto route_config_no_wait = route_config;
  route_config_no_wait.mutable_vhds()->mutable_wait_for_warm_on_init()->set_value(false);
  EXPECT_OK(config_update_info->onRdsUpdate(route_config_no_wait, "2"));
  EXPECT_TRUE(routeConfiguration(*config_update_info).vhds().has_wait_for_warm_on_init());
  EXPECT_FALSE(routeConfiguration(*config_update_info).vhds().wait_for_warm_on_init().value());
  EXPECT_TRUE(config_update_info->vhdsResourceIdAnswered("vhost1"));
  ASSERT_EQ(1, routeConfiguration(*config_update_info).virtual_hosts_size());
  EXPECT_EQ("vhost1", routeConfiguration(*config_update_info).virtual_hosts(0).name());

  // Rolling wait_for_warm_on_init back to true or unset via RDS must also preserve the
  // subscription.
  auto route_config_wait_true = route_config;
  route_config_wait_true.mutable_vhds()->mutable_wait_for_warm_on_init()->set_value(true);
  EXPECT_OK(config_update_info->onRdsUpdate(route_config_wait_true, "3"));
  EXPECT_TRUE(routeConfiguration(*config_update_info).vhds().has_wait_for_warm_on_init());
  EXPECT_TRUE(routeConfiguration(*config_update_info).vhds().wait_for_warm_on_init().value());
  EXPECT_TRUE(config_update_info->vhdsResourceIdAnswered("vhost1"));
  ASSERT_EQ(1, routeConfiguration(*config_update_info).virtual_hosts_size());
  EXPECT_EQ("vhost1", routeConfiguration(*config_update_info).virtual_hosts(0).name());

  EXPECT_OK(config_update_info->onRdsUpdate(route_config, "4"));
  EXPECT_FALSE(routeConfiguration(*config_update_info).vhds().has_wait_for_warm_on_init());
  EXPECT_TRUE(config_update_info->vhdsResourceIdAnswered("vhost1"));
  ASSERT_EQ(1, routeConfiguration(*config_update_info).virtual_hosts_size());
  EXPECT_EQ("vhost1", routeConfiguration(*config_update_info).virtual_hosts(0).name());
}

TEST_F(VhdsTest, SecondRdsUpdateWhileWarmingAppliesWaitForWarmOnInitFalseImmediately) {
  const auto route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(default_vhds_config_);
  NiceMock<MockRouteConfigUpdateObserver> observer;
  RouteConfigUpdatePtr config_update_info = makeReceiver();
  config_update_info->setObserver(observer);

  // First RDS update with default wait_for_warm_on_init (true) leaves the route configuration
  // warming.
  EXPECT_CALL(observer, onConfigWarmed()).Times(0);
  EXPECT_OK(config_update_info->onRdsUpdate(route_config, "1"));
  EXPECT_TRUE(config_update_info->configWarming());
  ::testing::Mock::VerifyAndClearExpectations(&observer);

  // A second RDS update arriving while still uninitialized creates a new VHDS subscription on the
  // new update's init manager and marks initialization ready immediately when wait_for_warm_on_init
  // is set to false.
  auto mock_subscription = std::make_unique<NiceMock<Envoy::Config::MockSubscription>>();
  Envoy::Config::MockSubscription* mock_subscription_ptr = mock_subscription.get();
  EXPECT_CALL(factory_context_.cluster_manager_.subscription_factory_,
              subscriptionFromConfigSource(_, _, _, _, _, _))
      .WillOnce([&mock_subscription](const envoy::config::core::v3::ConfigSource&,
                                     absl::string_view, Stats::Scope&,
                                     Envoy::Config::SubscriptionCallbacks&,
                                     Envoy::Config::OpaqueResourceDecoderSharedPtr,
                                     const Envoy::Config::SubscriptionOptions&) {
        return absl::StatusOr<Envoy::Config::SubscriptionPtr>(std::move(mock_subscription));
      });
  EXPECT_CALL(*mock_subscription_ptr, accept(absl::flat_hash_set<std::string>{"my_route/*"}));
  EXPECT_CALL(*mock_subscription_ptr, start(absl::flat_hash_set<std::string>{}));
  EXPECT_CALL(observer, onConfigWarmed());

  auto route_config_no_wait = route_config;
  route_config_no_wait.mutable_vhds()->mutable_wait_for_warm_on_init()->set_value(false);
  EXPECT_OK(config_update_info->onRdsUpdate(route_config_no_wait, "2"));
  EXPECT_FALSE(config_update_info->configWarming());
  EXPECT_TRUE(routeConfiguration(*config_update_info).vhds().has_wait_for_warm_on_init());
  EXPECT_FALSE(routeConfiguration(*config_update_info).vhds().wait_for_warm_on_init().value());
}

TEST_F(VhdsTest, OnRdsUpdateWithReuseSerializedGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.rds_reuse_serialized_route_config", "false"}});

  // Non-VHDS route configuration update.
  const auto non_vhds_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: non_vhds_route
virtual_hosts:
- name: rds_vhost
  domains: ["example.com"]
  routes:
  - match: { prefix: "/" }
    route: { cluster: service_a }
)EOF");
  RouteConfigUpdatePtr non_vhds_receiver = makeReceiver();
  EXPECT_OK(non_vhds_receiver->onRdsUpdate(non_vhds_config, "1"));
  EXPECT_TRUE(TestUtility::protoEqual(non_vhds_config, routeConfiguration(*non_vhds_receiver)));

  // VHDS route configuration update followed by a VHDS update and a second RDS update merging both.
  const auto vhds_route_config =
      TestUtility::parseYaml<envoy::config::route::v3::RouteConfiguration>(R"EOF(
name: my_route
virtual_hosts:
- name: rds_vhost_1
  domains: ["rds1.example.com"]
  routes:
  - match: { prefix: "/" }
    route: { cluster: rds_service }
vhds:
  config_source:
    api_config_source:
      api_type: DELTA_GRPC
      grpc_services:
        envoy_grpc:
          cluster_name: xds_cluster
)EOF");
  RouteConfigUpdatePtr config_update_info = makeRouteConfigUpdate(vhds_route_config);

  auto vhds_vhost = buildVirtualHost("vhds_vhost", "vhds.example.com");
  const auto added_resources = buildAddedResources({vhds_vhost});
  const auto decoded_resources =
      TestUtility::decodeResources<envoy::config::route::v3::VirtualHost>(added_resources);
  const Protobuf::RepeatedPtrField<std::string> removed_resources;
  EXPECT_OK(factory_context_.cluster_manager_.subscription_factory_.callbacks_->onConfigUpdate(
      decoded_resources.refvec_, removed_resources, "1"));

  auto updated_rds_config = vhds_route_config;
  updated_rds_config.mutable_virtual_hosts(0)->set_name("rds_vhost_2");
  EXPECT_OK(config_update_info->onRdsUpdate(updated_rds_config, "2"));

  const auto current_config = routeConfiguration(*config_update_info);
  ASSERT_EQ(2, current_config.virtual_hosts_size());
  EXPECT_EQ("rds_vhost_2", current_config.virtual_hosts(0).name());
  EXPECT_EQ("vhds_vhost", current_config.virtual_hosts(1).name());
}

} // namespace
} // namespace Router
} // namespace Envoy
