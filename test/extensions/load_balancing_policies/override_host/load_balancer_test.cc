#include <cstdint>
#include <memory>
#include <string>

#include "envoy/config/core/v3/base.pb.h"
#include "envoy/extensions/load_balancing_policies/override_host/v3/override_host.pb.h"
#include "envoy/upstream/load_balancer.h"
#include "envoy/upstream/upstream.h"

#include "source/common/network/address_impl.h"
#include "source/common/upstream/load_balancer_factory_base.h"
#include "source/extensions/load_balancing_policies/override_host/config.h"
#include "source/extensions/load_balancing_policies/override_host/load_balancer.h"

#include "test/common/upstream/utility.h"
#include "test/extensions/load_balancing_policies/override_host/test_lb.pb.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/mocks/upstream/cluster_info.h"
#include "test/mocks/upstream/host_set.h"
#include "test/mocks/upstream/load_balancer_context.h"
#include "test/mocks/upstream/priority_set.h"
#include "test/test_common/logging.h"
#include "test/test_common/registry.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "absl/strings/string_view.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace LoadBalancingPolicies {
namespace OverrideHost {
namespace {

using ::envoy::config::core::v3::Locality;
using ::envoy::extensions::load_balancing_policies::override_host::v3::OverrideHost;
using ::Envoy::Upstream::HostConstSharedPtr;
using ::Envoy::Upstream::HostMap;
using ::Envoy::Upstream::HostSharedPtr;
using ::Envoy::Upstream::MockHostSet;
using ::test::load_balancing_policies::override_host::Config;
using ::testing::NiceMock;
using ::testing::Return;
using ::testing::ReturnRef;

class OverrideHostLoadBalancerTest : public ::testing::Test {
public:
  void SetUp() override {
    ON_CALL(load_balancer_context_, requestStreamInfo()).WillByDefault(Return(&stream_info_));
    ON_CALL(load_balancer_context_, downstreamHeaders())
        .WillByDefault(Return(&downstream_headers_));
    ON_CALL(stream_info_, setDynamicMetadata(testing::_, testing::_))
        .WillByDefault([this](const std::string& name, const Protobuf::Struct& value) {
          (*metadata_.mutable_filter_metadata())[std::string(name)].MergeFrom(value);
        });
  }

protected:
  void createLoadBalancer(const OverrideHost& config) {
    lb_config_ = factory_.loadConfig(server_factory_context_, config).value();
    thread_aware_lb_ =
        factory_.create(*lb_config_, *cluster_info_, main_thread_priority_set_,
                        server_factory_context_.runtime_loader_,
                        server_factory_context_.api_.random_, server_factory_context_.time_system_);
    ASSERT_OK(thread_aware_lb_->initialize());
    thread_local_lb_factory_ = thread_aware_lb_->factory();
    load_balancer_ = thread_local_lb_factory_->create(lb_params_);
  }

  // Default config only has metadata based host selection.
  OverrideHost makeDefaultConfig() {
    OverrideHost config;
    OverrideHost::OverrideHostSource* host_source = config.add_override_host_sources();
    host_source->mutable_metadata()->set_key("envoy.lb");
    host_source->mutable_metadata()->add_path()->set_key("x-gateway-destination-endpoint");
    Config locality_picker_config;
    auto* typed_extension_config =
        config.mutable_fallback_policy()->add_policies()->mutable_typed_extension_config();
    std::ignore = typed_extension_config->mutable_typed_config()->PackFrom(locality_picker_config);
    typed_extension_config->set_name("envoy.load_balancing_policies.override_host.test");
    return config;
  }

  void setMetadataHostSource(OverrideHost::OverrideHostSource* host_source,
                             absl::string_view header_name) {
    host_source->mutable_metadata()->set_key("envoy.lb");
    host_source->mutable_metadata()->add_path()->set_key(header_name);
  }

  OverrideHost makeDefaultConfigWithHeadersEnabled(absl::string_view primary_header_name,
                                                   absl::string_view fallback_header_name) {
    OverrideHost config;
    Config locality_picker_config;
    auto* typed_extension_config =
        config.mutable_fallback_policy()->add_policies()->mutable_typed_extension_config();
    std::ignore = typed_extension_config->mutable_typed_config()->PackFrom(locality_picker_config);
    typed_extension_config->set_name("envoy.load_balancing_policies.override_host.test");
    config.add_override_host_sources()->set_header(primary_header_name);
    setMetadataHostSource(config.add_override_host_sources(), primary_header_name);
    config.add_override_host_sources()->set_header(fallback_header_name);
    setMetadataHostSource(config.add_override_host_sources(), fallback_header_name);
    return config;
  }

  OverrideHost
  makeDefaultConfigWithHeadersMetadataPreferred(absl::string_view primary_header_name,
                                                absl::string_view fallback_header_name) {
    OverrideHost config;
    Config locality_picker_config;
    auto* typed_extension_config =
        config.mutable_fallback_policy()->add_policies()->mutable_typed_extension_config();
    std::ignore = typed_extension_config->mutable_typed_config()->PackFrom(locality_picker_config);
    typed_extension_config->set_name("envoy.load_balancing_policies.override_host.test");
    setMetadataHostSource(config.add_override_host_sources(), primary_header_name);
    config.add_override_host_sources()->set_header(primary_header_name);
    setMetadataHostSource(config.add_override_host_sources(), fallback_header_name);
    config.add_override_host_sources()->set_header(fallback_header_name);
    return config;
  }

  OverrideHost makeDefaultConfigWithHeadersOnlyEnabled(absl::string_view primary_header_name,
                                                       absl::string_view fallback_header_name) {
    OverrideHost config;
    config.add_override_host_sources()->set_header(primary_header_name);
    config.add_override_host_sources()->set_header(fallback_header_name);

    Config locality_picker_config;
    auto* typed_extension_config =
        config.mutable_fallback_policy()->add_policies()->mutable_typed_extension_config();
    std::ignore = typed_extension_config->mutable_typed_config()->PackFrom(locality_picker_config);
    typed_extension_config->set_name("envoy.load_balancing_policies.override_host.test");
    return config;
  }

  OverrideHost makeDefaultConfigWithSelectedHostKey(absl::string_view selected_endpoint_key_name) {
    OverrideHost config;

    OverrideHost::OverrideHostSource* host_source = config.add_override_host_sources();
    host_source->mutable_metadata()->set_key("envoy.lb");
    host_source->mutable_metadata()->add_path()->set_key("x-gateway-destination-endpoint");

    auto* metadata_key = config.mutable_selected_host_key();
    metadata_key->set_key("envoy.lb");
    metadata_key->add_path()->set_key(selected_endpoint_key_name);

    Config locality_picker_config;
    auto* typed_extension_config =
        config.mutable_fallback_policy()->add_policies()->mutable_typed_extension_config();
    std::ignore = typed_extension_config->mutable_typed_config()->PackFrom(locality_picker_config);
    typed_extension_config->set_name("envoy.load_balancing_policies.override_host.test");
    return config;
  }

  // Builds a config whose selected_host_key path has more than one segment, so the
  // selected endpoint is written into a nested struct. This exercises the
  // intermediate-segment walk in addSelectedHostKey (path_[i].key_).
  OverrideHost makeDefaultConfigWithNestedSelectedHostKey(absl::string_view outer_key,
                                                          absl::string_view inner_key) {
    OverrideHost config;

    OverrideHost::OverrideHostSource* host_source = config.add_override_host_sources();
    host_source->mutable_metadata()->set_key("envoy.lb");
    host_source->mutable_metadata()->add_path()->set_key("x-gateway-destination-endpoint");

    auto* metadata_key = config.mutable_selected_host_key();
    metadata_key->set_key("envoy.lb");
    metadata_key->add_path()->set_key(outer_key);
    metadata_key->add_path()->set_key(inner_key);

    Config locality_picker_config;
    auto* typed_extension_config =
        config.mutable_fallback_policy()->add_policies()->mutable_typed_extension_config();
    std::ignore = typed_extension_config->mutable_typed_config()->PackFrom(locality_picker_config);
    typed_extension_config->set_name("envoy.load_balancing_policies.override_host.test");
    return config;
  }

  void setSelectedEndpointsMetadata(absl::string_view key,
                                    absl::string_view selected_endpoints_text_proto) {
    Envoy::Protobuf::Struct selected_endpoints;
    EXPECT_TRUE(
        Protobuf::TextFormat::ParseFromString(selected_endpoints_text_proto, &selected_endpoints));
    (*metadata_.mutable_filter_metadata())[key] = selected_endpoints;
  }

  void makeCrossPriorityHostMap() {
    auto host_map = std::make_shared<HostMap>();
    for (const auto& host_set : thread_local_priority_set_.host_sets_) {
      for (const auto& host : host_set->hosts()) {
        host_map->insert({host->address()->asString(), host});
      }
    }
    thread_local_priority_set_.cross_priority_host_map_ =
        std::make_shared<Envoy::Upstream::FlatHostLookupMap>(host_map);
  }

  // Host reached through an internal listener, e.g. envoy://connect_originate/1.2.3.4:80.
  HostSharedPtr makeInternalHost(const std::string& listener_name, const std::string& endpoint_id) {
    return std::shared_ptr<Envoy::Upstream::HostImpl>(*Envoy::Upstream::HostImpl::create(
        cluster_info_, "",
        std::make_shared<Envoy::Network::Address::EnvoyInternalInstance>(listener_name,
                                                                         endpoint_id),
        nullptr, nullptr, 1, std::make_shared<Locality>(),
        envoy::config::endpoint::v3::Endpoint::HealthCheckConfig::default_instance(), 0,
        envoy::config::core::v3::HEALTHY));
  }

  Locality makeLocality(absl::string_view region, absl::string_view zone) {
    Locality locality;
    locality.set_region(region);
    locality.set_zone(zone);
    return locality;
  }

  void addHeader(absl::string_view header_name, absl::string_view header_value) {
    downstream_headers_.addCopy(std::string(header_name), std::string(header_value));
  }

  ::envoy::config::core::v3::Metadata metadata_;
  Envoy::Http::TestRequestHeaderMapImpl downstream_headers_;
  NiceMock<Envoy::Server::Configuration::MockServerFactoryContext> server_factory_context_;
  std::shared_ptr<Envoy::Upstream::ClusterInfo> cluster_info_ =
      std::make_shared<NiceMock<Envoy::Upstream::MockClusterInfo>>();
  NiceMock<Envoy::Upstream::MockPrioritySet> main_thread_priority_set_;
  NiceMock<Envoy::Upstream::MockPrioritySet> thread_local_priority_set_;
  NiceMock<Envoy::Upstream::MockLoadBalancerContext> load_balancer_context_;
  NiceMock<Envoy::StreamInfo::MockStreamInfo> stream_info_;
  OverrideHostLoadBalancerFactory factory_;
  Envoy::Upstream::LoadBalancerConfigPtr lb_config_;
  Envoy::Upstream::ThreadAwareLoadBalancerPtr thread_aware_lb_;
  Envoy::Upstream::LoadBalancerFactorySharedPtr thread_local_lb_factory_;
  Envoy::Upstream::LoadBalancerParams lb_params_{thread_local_priority_set_, nullptr};
  LoadBalancerPtr load_balancer_;
};

TEST_F(OverrideHostLoadBalancerTest, NoMetadataOrHeaders) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {Envoy::Upstream::makeTestHost(
      cluster_info_, "tcp://127.0.0.1:80", us_central1_a, 1, 0, Host::HealthStatus::HEALTHY)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfig());

  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  // Fallback LB is used.
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "127.0.0.1:80");

  EXPECT_FALSE(load_balancer_->lifetimeCallbacks().has_value());
  std::vector<uint8_t> out_value;
  EXPECT_FALSE(load_balancer_->selectExistingConnection(&load_balancer_context_, *host, out_value)
                   .has_value());
  EXPECT_EQ(load_balancer_->peekAnotherHost(&load_balancer_context_), nullptr);
}

TEST_F(OverrideHostLoadBalancerTest, FindHostTraceLogsCandidateAddresses) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {Envoy::Upstream::makeTestHost(
      cluster_info_, "tcp://127.0.0.1:80", us_central1_a, 1, 0, Host::HealthStatus::HEALTHY)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfig());

  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "127.0.0.1:80" }
    }
  )pb");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));

  // With trace logging enabled, findHost logs all the addresses of the cross priority host map.
  EXPECT_LOG_CONTAINS("trace", "Looking up 127.0.0.1:80 in 127.0.0.1:80", {
    HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
    EXPECT_EQ(host->address()->asString(), "127.0.0.1:80");
  });
}

TEST_F(OverrideHostLoadBalancerTest, NullptrHeaders) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {Envoy::Upstream::makeTestHost(
      cluster_info_, "tcp://127.0.0.1:80", us_central1_a, 1, 0, Host::HealthStatus::HEALTHY)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfig());

  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  // Ensure that `downstreamHeaders()` returning nullptr is handled correctly.
  EXPECT_CALL(load_balancer_context_, downstreamHeaders()).WillRepeatedly(Return(nullptr));

  // Fallback LB is used.
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "127.0.0.1:80");
}

TEST_F(OverrideHostLoadBalancerTest, NullptrCrossPriorityHostMap) {
  thread_local_priority_set_.cross_priority_host_map_ = nullptr;
  createLoadBalancer(makeDefaultConfig());

  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "[::1]:80" }
    }
  )pb");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  // No host should be selected as hosts sets are nullptr.
  EXPECT_EQ(load_balancer_->chooseHost(&load_balancer_context_).host, nullptr);
}

TEST_F(OverrideHostLoadBalancerTest, PrimaryAddressDoesNotExist) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");
  Locality us_central1_b = makeLocality("us-central1", "us-central1-b");
  Locality us_west3_c = makeLocality("us-west3", "us-west3-c");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[fda3:e722:ac3:cc00:172:b9fb:a00:2]:80",
                                    us_central1_a, 1, 0, Host::HealthStatus::HEALTHY),
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[2002:a17:93c:a62::1]:80", us_central1_b,
                                    1, 0, Host::HealthStatus::UNHEALTHY),
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[fda3:e722:ac3:cc00:172:b9fb:a00:4]:80",
                                    us_west3_c, 1, 0, Host::HealthStatus::DEGRADED)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality(
      {{host_set->hosts_[0]}, {host_set->hosts_[1]}, {host_set->hosts_[2]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfig());

  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  load_balancer_->chooseHost(&load_balancer_context_);

  // Use non existent fallback address 1.2.3.4.
  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "1.2.3.4:80" }
    }
  )pb");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  // Non existent primary address causes fallback LB to use use, which return the first host in the
  // set
  EXPECT_EQ(host->address()->asString(), "[fda3:e722:ac3:cc00:172:b9fb:a00:2]:80");
}

TEST_F(OverrideHostLoadBalancerTest, HeaderIsPreferredOverMetadata) {
  // In this configuration header based override source is configured before the metadata based
  // override source. Verify that header based value is chosen first.
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");
  Locality us_central1_b = makeLocality("us-central1", "us-central1-b");
  Locality us_west3_c = makeLocality("us-west3", "us-west3-c");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[2600:2d00:1:cc00:172:b9fb:a00:2]:80",
                                    us_central1_a, 1, 0, Host::HealthStatus::HEALTHY),
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[2600:2d00:1:cc00:172:b9fb:a00:3]:80",
                                    us_central1_b, 1, 0, Host::HealthStatus::UNHEALTHY),
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[2600:2d00:1:cc00:172:b9fb:a00:4]:80",
                                    us_west3_c, 1, 0, Host::HealthStatus::DEGRADED)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality(
      {{host_set->hosts_[0]}, {host_set->hosts_[1]}, {host_set->hosts_[2]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfigWithHeadersEnabled(
      "x-gateway-destination-endpoint", "x-gateway-destination-endpoint-fallbacks"));

  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));

  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "[2600:2d00:1:cc00:172:b9fb:a00:4]:80" }
    }
  )pb");
  addHeader("x-gateway-destination-endpoint", "[2600:2d00:1:cc00:172:b9fb:a00:3]:80");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  // Expect the the address from the header to be used.
  EXPECT_EQ(host->address()->asString(), "[2600:2d00:1:cc00:172:b9fb:a00:3]:80");
  // Next call to chooseHost will use the host from the metadata since it is
  // second in the override source order.
  host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "[2600:2d00:1:cc00:172:b9fb:a00:4]:80");
  // Since there are no more overridden hosts, the fallback LB is called while always returns
  // the first host in the set.
  host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "[2600:2d00:1:cc00:172:b9fb:a00:2]:80");
}

TEST_F(OverrideHostLoadBalancerTest, HeaderWithMultipleValueIsPreferredOverMetadata) {
  // In this configuration header based override source is configured before the metadata based
  // override source. Verify that header based value is chosen first.
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");
  Locality us_central1_b = makeLocality("us-central1", "us-central1-b");
  Locality us_west3_c = makeLocality("us-west3", "us-west3-c");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[2600:2d00:1:cc00:172:b9fb:a00:2]:80",
                                    us_central1_a, 1, 0, Host::HealthStatus::HEALTHY),
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[2600:2d00:1:cc00:172:b9fb:a00:3]:80",
                                    us_central1_b, 1, 0, Host::HealthStatus::UNHEALTHY),
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[2600:2d00:1:cc00:172:b9fb:a00:4]:80",
                                    us_west3_c, 1, 0, Host::HealthStatus::DEGRADED)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality(
      {{host_set->hosts_[0]}, {host_set->hosts_[1]}, {host_set->hosts_[2]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfigWithHeadersEnabled(
      "x-gateway-destination-endpoint", "x-gateway-destination-endpoint-fallbacks"));

  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));

  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "[2600:2d00:1:cc00:172:b9fb:a00:4]:80" }
    }
  )pb");
  addHeader("x-gateway-destination-endpoint",
            "[2600:2d00:1:cc00:172:b9fb:a00:3]:80,[2600:2d00:1:cc00:172:b9fb:a00:2]:80");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  // Expect the the address from the header to be used.
  EXPECT_EQ(host->address()->asString(), "[2600:2d00:1:cc00:172:b9fb:a00:3]:80");
  // Next call to chooseHost will use the second host in the header.
  host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "[2600:2d00:1:cc00:172:b9fb:a00:2]:80");
  // Next call to chooseHost will use the host from the metadata since it is
  // second in the override source order.
  host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "[2600:2d00:1:cc00:172:b9fb:a00:4]:80");
  // Since there are no more overridden hosts, the fallback LB is called while always returns
  // the first host in the set.
  host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "[2600:2d00:1:cc00:172:b9fb:a00:2]:80");
}

TEST_F(OverrideHostLoadBalancerTest, MetadataIsPreferredOverHeaders) {
  // In this configuration metadata based override source is configured before the header based
  // override source. Verify that metadata based value is chosen first.
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");
  Locality us_central1_b = makeLocality("us-central1", "us-central1-b");
  Locality us_west3_c = makeLocality("us-west3", "us-west3-c");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[2600:2d00:1:cc00:172:b9fb:a00:2]:80",
                                    us_central1_a, 1, 0, Host::HealthStatus::HEALTHY),
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[2600:2d00:1:cc00:172:b9fb:a00:3]:80",
                                    us_central1_b, 1, 0, Host::HealthStatus::UNHEALTHY),
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[2600:2d00:1:cc00:172:b9fb:a00:4]:80",
                                    us_west3_c, 1, 0, Host::HealthStatus::DEGRADED)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality(
      {{host_set->hosts_[0]}, {host_set->hosts_[1]}, {host_set->hosts_[2]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfigWithHeadersMetadataPreferred(
      "x-gateway-destination-endpoint", "x-gateway-destination-endpoint-fallbacks"));

  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));

  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "[2600:2d00:1:cc00:172:b9fb:a00:4]:80" }
    }
  )pb");
  addHeader("x-gateway-destination-endpoint", "[2600:2d00:1:cc00:172:b9fb:a00:3]:80");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  // Expect the the address from the metadata to be used.
  EXPECT_EQ(host->address()->asString(), "[2600:2d00:1:cc00:172:b9fb:a00:4]:80");
  // Next call to chooseHost will use the host from the header since it is
  // second in the override source order.
  host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "[2600:2d00:1:cc00:172:b9fb:a00:3]:80");
  // Since there are no more overridden hosts, the fallback LB is called while always returns
  // the first host in the set.
  host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "[2600:2d00:1:cc00:172:b9fb:a00:2]:80");
}

TEST_F(OverrideHostLoadBalancerTest, UnparseableHeaderValueUsesFallback) {
  // Validate that metadata is ignored if the header is present but its
  // value is not a valid IP address.
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");
  Locality us_central1_b = makeLocality("us-central1", "us-central1-b");
  Locality us_west3_c = makeLocality("us-west3", "us-west3-c");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[2600:2d00:1:cc00:172:b9fb:a00:2]:80",
                                    us_central1_a, 1, 0, Host::HealthStatus::HEALTHY),
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[2600:2d00:1:cc00:172:b9fb:a00:3]:80",
                                    us_central1_b, 1, 0, Host::HealthStatus::UNHEALTHY),
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[2600:2d00:1:cc00:172:b9fb:a00:4]:80",
                                    us_west3_c, 1, 0, Host::HealthStatus::DEGRADED)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality(
      {{host_set->hosts_[0]}, {host_set->hosts_[1]}, {host_set->hosts_[2]}});
  makeCrossPriorityHostMap();

  // Use the default header names.
  createLoadBalancer(makeDefaultConfigWithHeadersEnabled(
      "x-gateway-destination-endpoint", "x-gateway-destination-endpoint-fallbacks"));

  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));

  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "[2600:2d00:1:cc00:172:b9fb:a00:4]:80" }
    }
  )pb");

  addHeader("x-gateway-destination-endpoint", "fff-bar-.bats@just.Wrong");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  // The host from metadata is used, since the header value is invalid and metadata
  // based override is after the header based override.
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "[2600:2d00:1:cc00:172:b9fb:a00:4]:80");
  // Since there are no more host overrides the fallback LB is called, which always
  // returns the first element.
  host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "[2600:2d00:1:cc00:172:b9fb:a00:2]:80");
}

TEST_F(OverrideHostLoadBalancerTest, SelectIpv4EndpointWithHeader) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://1.2.3.4:80", us_central1_a, 1, 0,
                                    Host::HealthStatus::HEALTHY),
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://5.6.7.8:80", us_central1_a, 1, 0,
                                    Host::HealthStatus::HEALTHY)};
  host_set->hosts_per_locality_ =
      ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0], host_set->hosts_[1]}});
  makeCrossPriorityHostMap();

  // Use custom header names.
  createLoadBalancer(
      makeDefaultConfigWithHeadersEnabled("x-foo-primary-endpoint", "x-foo-failover-endpoints"));

  addHeader("x-foo-primary-endpoint", "5.6.7.8:80");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "5.6.7.8:80");
}

TEST_F(OverrideHostLoadBalancerTest, SelectIpv6EndpointWithHeader) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[::1]:80", us_central1_a,
                                                    1, 0, Host::HealthStatus::HEALTHY),
                      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[::2]:80", us_central1_a,
                                                    1, 0, Host::HealthStatus::HEALTHY)};
  host_set->hosts_per_locality_ =
      ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0], host_set->hosts_[1]}});
  makeCrossPriorityHostMap();

  // Use custom header names.
  createLoadBalancer(
      makeDefaultConfigWithHeadersEnabled("x-foo-primary-endpoint", "x-foo-failover-endpoints"));

  addHeader("x-foo-primary-endpoint", "[::2]:80");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "[::2]:80");
}

TEST_F(OverrideHostLoadBalancerTest, WrongHeaderName) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[::1]:80", us_central1_a,
                                                    1, 0, Host::HealthStatus::HEALTHY),
                      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[::2]:80", us_central1_a,
                                                    1, 0, Host::HealthStatus::HEALTHY)};
  host_set->hosts_per_locality_ =
      ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0], host_set->hosts_[1]}});
  makeCrossPriorityHostMap();

  // Use custom header names.
  createLoadBalancer(
      makeDefaultConfigWithHeadersEnabled("x-foo-primary-endpoint", "x-foo-failover-endpoints"));

  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-foo-primary-endpoint"
      value: { string_value: "[::2]:80" }
    }
  )pb");
  addHeader("x-foo-wrong-name", "[::1]:80");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  // If the header name is wrong, the metadata value should be used.
  EXPECT_EQ(host->address()->asString(), "[::2]:80");
}

TEST_F(OverrideHostLoadBalancerTest, NullptrFromFallbackLb) {

  thread_local_priority_set_.getMockHostSet(0);
  // Do not populate any hosts, so that the fallback LB returns nullptr.
  createLoadBalancer(makeDefaultConfig());

  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  // Without metadata or headers the fallback LB is used. Make sure there are
  // no crashes if it return nullptr host.
  EXPECT_EQ(load_balancer_->chooseHost(&load_balancer_context_).host, nullptr);
}

TEST_F(OverrideHostLoadBalancerTest, SelectIpv4EndpointUsingMetadata) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {Envoy::Upstream::makeTestHost(
      cluster_info_, "tcp://127.0.0.1:80", us_central1_a, 1, 0, Host::HealthStatus::HEALTHY)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfig());

  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "127.0.0.1:80" }
    }
  )pb");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "127.0.0.1:80");
}

TEST_F(OverrideHostLoadBalancerTest, SelectEndpointUsingMetadataMissingEndpoint) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {Envoy::Upstream::makeTestHost(
      cluster_info_, "tcp://127.0.0.1:80", us_central1_a, 1, 0, Host::HealthStatus::HEALTHY)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfig());

  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "1.2.3.4:80" }
    }
  )pb");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  // In case primary endpoint is not found, fallback LB policy is used.
  EXPECT_NE(load_balancer_->chooseHost(&load_balancer_context_).host, nullptr);
}

TEST_F(OverrideHostLoadBalancerTest, SelectIPv6UsingMetadata) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");
  Locality us_central1_b = makeLocality("us-central1", "us-central1-b");
  Locality us_west3_c = makeLocality("us-west3", "us-west3-c");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[fda3:e722:ac3:cc00:172:b9fb:a00:2]:80",
                                    us_central1_a, 1, 0, Host::HealthStatus::HEALTHY),
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[fda3:e722:ac3:cc00:172:b9fb:a00:3]:80",
                                    us_central1_b, 1, 0, Host::HealthStatus::UNHEALTHY),
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://[fda3:e722:ac3:cc00:172:b9fb:a00:4]:80",
                                    us_west3_c, 1, 0, Host::HealthStatus::DEGRADED)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality(
      {{host_set->hosts_[0]}, {host_set->hosts_[1]}, {host_set->hosts_[2]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfig());

  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));

  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "[fda3:e722:ac3:cc00:172:b9fb:a00:3]:80" }
    }
  )pb");
  // Health status is not currently checked
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "[fda3:e722:ac3:cc00:172:b9fb:a00:3]:80");
}

TEST_F(OverrideHostLoadBalancerTest, SelectEndpointBadMetadata) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {Envoy::Upstream::makeTestHost(
      cluster_info_, "tcp://127.0.0.1:80", us_central1_a, 1, 0, Host::HealthStatus::HEALTHY)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfig());

  // Use invalid host address.
  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "bad-host@address" }
    }
  )pb");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  // Even though metadata is invalid, the fallback LB will be used to select a host.
  EXPECT_NE(load_balancer_->chooseHost(&load_balancer_context_).host, nullptr);
}

TEST_F(OverrideHostLoadBalancerTest, SelectEndpointBadMetadataType) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {Envoy::Upstream::makeTestHost(
      cluster_info_, "tcp://127.0.0.1:80", us_central1_a, 1, 0, Host::HealthStatus::HEALTHY)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfig());

  // Use invalid type for address value.
  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { number_value: 123 }
    }
  )pb");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  // Even though metadata is invalid, the fallback LB will be used to select a host.
  EXPECT_NE(load_balancer_->chooseHost(&load_balancer_context_).host, nullptr);
}

TEST_F(OverrideHostLoadBalancerTest, HeaderOnlySourceWithNoHeader) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://1.2.3.4:80", us_central1_a, 1, 0,
                                    Host::HealthStatus::HEALTHY),
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://5.6.7.8:80", us_central1_a, 1, 0,
                                    Host::HealthStatus::HEALTHY)};
  host_set->hosts_per_locality_ =
      ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0], host_set->hosts_[1]}});
  makeCrossPriorityHostMap();

  // Use custom header names.
  createLoadBalancer(makeDefaultConfigWithHeadersOnlyEnabled("x-foo-primary-endpoint",
                                                             "x-foo-failover-endpoints"));

  // Specify metadata, instead of header
  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-foo-primary-endpoint"
      value: { string_value: "5.6.7.8:80" }
    }
  )pb");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  // Since LB is only configured to use hosts, the metadata is ignored and fallback LB is used.
  EXPECT_EQ(host->address()->asString(), "1.2.3.4:80");
}

TEST_F(OverrideHostLoadBalancerTest, NullDownstreamHeaders) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {Envoy::Upstream::makeTestHost(
      cluster_info_, "tcp://127.0.0.1:80", us_central1_a, 1, 0, Host::HealthStatus::HEALTHY)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfigWithHeadersOnlyEnabled("x-foo-primary-endpoint",
                                                             "x-foo-failover-endpoints"));

  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  EXPECT_CALL(load_balancer_context_, downstreamHeaders()).WillRepeatedly(Return(nullptr));
  // Even though metadata is invalid, the fallback LB will be used to select a host.
  EXPECT_NE(load_balancer_->chooseHost(&load_balancer_context_).host, nullptr);
}

TEST_F(OverrideHostLoadBalancerTest, SelectedHostStoredInMetadata) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {Envoy::Upstream::makeTestHost(
      cluster_info_, "tcp://1.2.3.4:80", us_central1_a, 1, 0, Host::HealthStatus::HEALTHY)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfigWithSelectedHostKey("x-gateway-destination-endpoint-served"));

  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));

  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "1.2.3.4:80" }
    }
  )pb");

  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  EXPECT_CALL(stream_info_, setDynamicMetadata(testing::_, testing::_)).Times(testing::AtLeast(1));
  // Expect the address from the metadata to be used.
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "1.2.3.4:80");

  // Expect that the selected host metadata key will contain the selected address.
  const auto& metadata = load_balancer_context_.requestStreamInfo()->dynamicMetadata();

  const Protobuf::Value& metadata_value = ::Envoy::Config::Metadata::metadataValue(
      &metadata, "envoy.lb", "x-gateway-destination-endpoint-served");

  EXPECT_EQ(metadata_value.string_value(), "1.2.3.4:80");
}

TEST_F(OverrideHostLoadBalancerTest, SelectedHostStoredInNestedMetadata) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {Envoy::Upstream::makeTestHost(
      cluster_info_, "tcp://1.2.3.4:80", us_central1_a, 1, 0, Host::HealthStatus::HEALTHY)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0]}});
  makeCrossPriorityHostMap();

  // A two-segment selected_host_key path forces addSelectedHostKey to walk an
  // intermediate struct segment before writing the leaf.
  createLoadBalancer(makeDefaultConfigWithNestedSelectedHostKey("selected", "endpoint"));

  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));

  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "1.2.3.4:80" }
    }
  )pb");

  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  EXPECT_CALL(stream_info_, setDynamicMetadata(testing::_, testing::_)).Times(testing::AtLeast(1));
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "1.2.3.4:80");

  // The selected address is written at envoy.lb -> selected -> endpoint.
  const auto& metadata = load_balancer_context_.requestStreamInfo()->dynamicMetadata();
  const Protobuf::Value& nested = ::Envoy::Config::Metadata::metadataValue(
      &metadata, "envoy.lb", std::vector<std::string>{"selected", "endpoint"});
  EXPECT_EQ(nested.string_value(), "1.2.3.4:80");
}

TEST_F(OverrideHostLoadBalancerTest, SelectedHostMetadataMultipleHostsChosen) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");
  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://5.6.7.8:80", us_central1_a, 1, 0,
                                    Host::HealthStatus::HEALTHY),
      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://3.5.8.13:80", us_central1_a, 1, 0,
                                    Host::HealthStatus::DEGRADED)};
  host_set->hosts_per_locality_ =
      ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0]}, {host_set->hosts_[1]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfigWithSelectedHostKey("x-gateway-destination-endpoint-served"));
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "3.5.8.13:80,5.6.7.8:80" }
    }
  )pb");

  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  EXPECT_CALL(stream_info_, setDynamicMetadata(testing::_, testing::_)).Times(testing::AtLeast(1));
  // Expect the address from the metadata to be used.
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "3.5.8.13:80");

  host = load_balancer_->chooseHost(&load_balancer_context_).host;
  EXPECT_EQ(host->address()->asString(), "5.6.7.8:80");

  // Expect that the selected host metadata key will contain the final selected address.
  const auto& metadata = load_balancer_context_.requestStreamInfo()->dynamicMetadata();
  const Protobuf::Value& metadata_value = ::Envoy::Config::Metadata::metadataValue(
      &metadata, "envoy.lb", "x-gateway-destination-endpoint-served");

  EXPECT_EQ(metadata_value.string_value(), "5.6.7.8:80");
}

TEST_F(OverrideHostLoadBalancerTest, SelectedEndpointMetadataDoesNotOverwriteEnvoyLb) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {Envoy::Upstream::makeTestHost(
      cluster_info_, "tcp://1.2.3.4:80", us_central1_a, 1, 0, Host::HealthStatus::HEALTHY)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfigWithSelectedHostKey("x-gateway-destination-endpoint-served"));

  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));

  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "1.2.3.4:80" }
    }
  )pb");

  // Set metadata under "envoy.lb" before choosing a host.
  Protobuf::Struct new_metadata;
  (*new_metadata.mutable_fields())["canary"].set_string_value("false");
  load_balancer_context_.requestStreamInfo()->setDynamicMetadata("envoy.lb", new_metadata);

  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  EXPECT_CALL(stream_info_, setDynamicMetadata(testing::_, testing::_)).Times(testing::AtLeast(1));
  // Expect the address from the metadata to be used.
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;

  // Expect that the pre-existing metadata under envoy.lb was not removed.
  const auto& metadata = load_balancer_context_.requestStreamInfo()->dynamicMetadata();
  const Protobuf::Value& metadata_value =
      ::Envoy::Config::Metadata::metadataValue(&metadata, "envoy.lb", "canary");
  EXPECT_EQ(metadata_value.string_value(), "false");
}

// Test-only fallback factory whose worker-local factory opts into the legacy
// recreate-on-host-change semantics and counts each invocation. Used to verify
// that OverrideHostLoadBalancer locally rebuilds the inner fallback LB on host
// changes when the inner factory still asks for that contract.
class RecreatingFallbackLb : public Envoy::Upstream::ThreadAwareLoadBalancer {
public:
  explicit RecreatingFallbackLb(int& worker_lb_create_count)
      : factory_(std::make_shared<WorkerFactory>(worker_lb_create_count)) {}

  Envoy::Upstream::LoadBalancerFactorySharedPtr factory() override { return factory_; }
  absl::Status initialize() override { return absl::OkStatus(); }

private:
  class WorkerLb : public Envoy::Upstream::LoadBalancer {
  public:
    Envoy::Upstream::HostSelectionResponse
    chooseHost(Envoy::Upstream::LoadBalancerContext*) override {
      return {nullptr};
    }
    Envoy::Upstream::HostConstSharedPtr
    peekAnotherHost(Envoy::Upstream::LoadBalancerContext*) override {
      return nullptr;
    }
    OptRef<Envoy::Http::ConnectionPool::ConnectionLifetimeCallbacks> lifetimeCallbacks() override {
      return {};
    }
    std::optional<Envoy::Upstream::SelectedPoolAndConnection>
    selectExistingConnection(Envoy::Upstream::LoadBalancerContext*, const Envoy::Upstream::Host&,
                             std::vector<uint8_t>&) override {
      return std::nullopt;
    }
  };

  class WorkerFactory : public Envoy::Upstream::LoadBalancerFactory {
  public:
    explicit WorkerFactory(int& count) : count_(count) {}
    Envoy::Upstream::LoadBalancerPtr create(Envoy::Upstream::LoadBalancerParams) override {
      ++count_;
      return std::make_unique<WorkerLb>();
    }
    bool recreateOnHostChangeDeprecated() const override { return true; }

  private:
    int& count_;
  };

  std::shared_ptr<WorkerFactory> factory_;
};

class RecreatingFallbackLbFactory : public Envoy::Upstream::TypedLoadBalancerFactoryBase<
                                        ::test::load_balancing_policies::override_host::Config> {
public:
  explicit RecreatingFallbackLbFactory(int& worker_lb_create_count)
      : TypedLoadBalancerFactoryBase("envoy.load_balancers.override_host.test"),
        worker_lb_create_count_(worker_lb_create_count) {}

  absl::StatusOr<Envoy::Upstream::LoadBalancerConfigPtr>
  loadConfig(Envoy::Server::Configuration::ServerFactoryContext&,
             const Envoy::Protobuf::Message&) override {
    return std::make_unique<Envoy::Upstream::LoadBalancerConfig>();
  }

private:
  Envoy::Upstream::ThreadAwareLoadBalancerPtr
  create(OptRef<const Envoy::Upstream::LoadBalancerConfig>, const Envoy::Upstream::ClusterInfo&,
         const Envoy::Upstream::PrioritySet&, Envoy::Runtime::Loader&,
         Envoy::Random::RandomGenerator&, TimeSource&) override {
    return std::make_unique<RecreatingFallbackLb>(worker_lb_create_count_);
  }

  int& worker_lb_create_count_;
};

// When the fallback LB's factory still asks for recreate-on-host-change
// (typical of not-yet-migrated out-of-tree LBs), the outer override_host LB
// must locally rebuild its inner fallback whenever the worker priority set
// fires its member-update callback.
TEST_F(OverrideHostLoadBalancerTest, FallbackRecreatedOnHostChange) {
  int worker_lb_create_count = 0;
  RecreatingFallbackLbFactory recreating_factory(worker_lb_create_count);
  Registry::InjectFactory<Envoy::Upstream::TypedLoadBalancerFactory> injected(recreating_factory);

  createLoadBalancer(makeDefaultConfig());

  // Initial worker LB construction invokes the inner factory once.
  EXPECT_EQ(worker_lb_create_count, 1);

  // Each host change on the worker priority set should trigger the LB's
  // member-update callback, which rebuilds the inner fallback LB.
  thread_local_priority_set_.runUpdateCallbacks(0, {}, {});
  EXPECT_EQ(worker_lb_create_count, 2);

  thread_local_priority_set_.runUpdateCallbacks(0, {}, {});
  EXPECT_EQ(worker_lb_create_count, 3);
}

TEST_F(OverrideHostLoadBalancerTest, SelectedHostKeyWithNullRequestStreamInfo) {
  Locality us_central1_a = makeLocality("us-central1", "us-central1-a");

  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {Envoy::Upstream::makeTestHost(
      cluster_info_, "tcp://127.0.0.1:80", us_central1_a, 1, 0, Host::HealthStatus::HEALTHY)};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfigWithSelectedHostKey("x-gateway-destination-endpoint-served"));

  // A context without request stream info delegates to the fallback LB, which still picks
  // a host; recording the selected host must be skipped instead of dereferencing null.
  EXPECT_CALL(load_balancer_context_, requestStreamInfo()).WillRepeatedly(Return(nullptr));
  EXPECT_CALL(stream_info_, setDynamicMetadata(testing::_, testing::_)).Times(0);
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  ASSERT_NE(host, nullptr);
  EXPECT_EQ(host->address()->asString(), "127.0.0.1:80");
}

TEST_F(OverrideHostLoadBalancerTest, EndpointIdMatchesInternalAddress) {
  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {makeInternalHost("connect_originate", "1.2.3.4:80"),
                      makeInternalHost("connect_originate", "5.6.7.8:80")};
  host_set->hosts_per_locality_ =
      ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0], host_set->hosts_[1]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfigWithSelectedHostKey("x-gateway-destination-endpoint-served"));

  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "5.6.7.8:80" }
    }
  )pb");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  ASSERT_NE(host, nullptr);
  EXPECT_EQ(host->address()->asString(), "envoy://connect_originate/5.6.7.8:80");

  // The selected host is reported by its endpoint id, the way the picker named it.
  const Protobuf::Value& metadata_value = ::Envoy::Config::Metadata::metadataValue(
      &metadata_, "envoy.lb", "x-gateway-destination-endpoint-served");
  EXPECT_EQ(metadata_value.string_value(), "5.6.7.8:80");
}

TEST_F(OverrideHostLoadBalancerTest, UnknownEndpointIdFallsBack) {
  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {makeInternalHost("connect_originate", "1.2.3.4:80"),
                      makeInternalHost("connect_originate", "5.6.7.8:80")};
  host_set->hosts_per_locality_ =
      ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0], host_set->hosts_[1]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfig());

  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "9.9.9.9:80" }
    }
  )pb");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  // Not matched, so the fallback LB returns the first host.
  ASSERT_NE(host, nullptr);
  EXPECT_EQ(host->address()->asString(), "envoy://connect_originate/1.2.3.4:80");
}

TEST_F(OverrideHostLoadBalancerTest, PlainAddressIsMatchedBeforeEndpointId) {
  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {makeInternalHost("connect_originate", "1.2.3.4:80"),
                      Envoy::Upstream::makeTestHost(cluster_info_, "tcp://1.2.3.4:80", 1, 0,
                                                    Host::HealthStatus::HEALTHY)};
  host_set->hosts_per_locality_ =
      ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0], host_set->hosts_[1]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfig());

  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "1.2.3.4:80" }
    }
  )pb");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  ASSERT_NE(host, nullptr);
  EXPECT_EQ(host->address()->asString(), "1.2.3.4:80");
}

TEST_F(OverrideHostLoadBalancerTest, EndpointIdIndexFollowsHostMapUpdates) {
  MockHostSet* host_set = thread_local_priority_set_.getMockHostSet(0);
  host_set->hosts_ = {makeInternalHost("connect_originate", "1.2.3.4:80")};
  host_set->hosts_per_locality_ = ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0]}});
  makeCrossPriorityHostMap();

  createLoadBalancer(makeDefaultConfig());

  setSelectedEndpointsMetadata("envoy.lb", R"pb(
    fields {
      key: "x-gateway-destination-endpoint"
      value: { string_value: "5.6.7.8:80" }
    }
  )pb");
  EXPECT_CALL(stream_info_, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  HostConstSharedPtr host = load_balancer_->chooseHost(&load_balancer_context_).host;
  ASSERT_NE(host, nullptr);
  EXPECT_EQ(host->address()->asString(), "envoy://connect_originate/1.2.3.4:80");

  // A new host appears. The cross priority host map is replaced, so the index must follow.
  host_set->hosts_.push_back(makeInternalHost("connect_originate", "5.6.7.8:80"));
  host_set->hosts_per_locality_ =
      ::Envoy::Upstream::makeHostsPerLocality({{host_set->hosts_[0], host_set->hosts_[1]}});
  makeCrossPriorityHostMap();

  // The override hosts of the first request are used up, so the next request gets its own state.
  NiceMock<Envoy::StreamInfo::MockStreamInfo> next_stream_info;
  NiceMock<Envoy::Upstream::MockLoadBalancerContext> next_context;
  ON_CALL(next_context, requestStreamInfo()).WillByDefault(Return(&next_stream_info));
  EXPECT_CALL(next_stream_info, dynamicMetadata()).WillRepeatedly(ReturnRef(metadata_));
  host = load_balancer_->chooseHost(&next_context).host;
  ASSERT_NE(host, nullptr);
  EXPECT_EQ(host->address()->asString(), "envoy://connect_originate/5.6.7.8:80");
}

} // namespace
} // namespace OverrideHost
} // namespace LoadBalancingPolicies
} // namespace Extensions
} // namespace Envoy
