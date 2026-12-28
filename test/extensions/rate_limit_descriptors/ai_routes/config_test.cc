#include <memory>
#include <string>
#include <vector>

#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/config/route/v3/route_components.pb.validate.h"
#include "envoy/extensions/rate_limit_descriptors/ai_routes/v3/ai_routes.pb.h"
#include "envoy/extensions/rate_limit_descriptors/ai_routes/v3/ai_routes.pb.validate.h"

#include "source/common/protobuf/utility.h"
#include "source/common/router/router_ratelimit.h"
#include "source/extensions/filters/common/ratelimit_config/ratelimit_config.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter_state.h"
#include "source/extensions/rate_limit_descriptors/ai_routes/config.h"

#include "test/mocks/http/mocks.h"
#include "test/mocks/ratelimit/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::NiceMock;

namespace Envoy {
namespace Extensions {
namespace RateLimitDescriptors {
namespace AiRoutes {
namespace {

namespace FilterStateKeys = HttpFilters::AiProtocolManager::FilterStateKeys;
using HttpFilters::AiProtocolManager::LlmRoute;
using HttpFilters::AiProtocolManager::LlmRoutesFilterStateObject;

class AiRoutesDescriptorTest : public testing::Test {
public:
  void setupPolicyEntry(const std::string& yaml) {
    envoy::config::route::v3::RateLimit rate_limit;
    TestUtility::loadFromYaml(yaml, rate_limit);
    TestUtility::validate(rate_limit);
    absl::Status creation_status = absl::OkStatus();
    rate_limit_entry_ =
        std::make_unique<Router::RateLimitPolicyEntryImpl>(rate_limit, context_, creation_status);
    ASSERT_TRUE(creation_status.ok()) << creation_status.message();
  }

  void setRoutes(std::vector<std::string> target_names) {
    std::vector<LlmRoute> routes;
    routes.reserve(target_names.size());
    for (std::string& name : target_names) {
      LlmRoute route;
      route.target_name = std::move(name);
      routes.push_back(std::move(route));
    }
    stream_info_.filterState()->setData(
        FilterStateKeys::ResolvedRoutes,
        std::make_shared<LlmRoutesFilterStateObject>(std::move(routes)),
        StreamInfo::FilterState::LifeSpan::Request);
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  std::unique_ptr<Router::RateLimitPolicyEntryImpl> rate_limit_entry_;
  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
};

TEST_F(AiRoutesDescriptorTest, FactoryRegistrationAndDirectPopulateDescriptor) {
  auto* factory = Registry::FactoryRegistry<RateLimit::DescriptorProducerFactory>::getFactory(
      "envoy.rate_limit_descriptors.ai_routes");
  ASSERT_NE(factory, nullptr);
  EXPECT_EQ(factory->category(), "envoy.rate_limit_descriptors");

  auto proto = factory->createEmptyConfigProto();
  ASSERT_NE(proto, nullptr);
  auto producer_or = factory->createDescriptorProducerFromProto(*proto, context_);
  ASSERT_TRUE(producer_or.ok());

  setRoutes({"m1"});
  RateLimit::DescriptorEntry single_entry;
  Http::TestRequestHeaderMapImpl headers;
  EXPECT_FALSE(
      producer_or.value()->populateDescriptor(single_entry, "cluster", headers, stream_info_));
}

TEST_F(AiRoutesDescriptorTest, DefaultKeyFansOutGlobalLocalAndFilterConfigs) {
  const std::string yaml = R"EOF(
actions:
- extension:
    name: envoy.rate_limit_descriptors.ai_routes
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.rate_limit_descriptors.ai_routes.v3.AiRoutesDescriptor
)EOF";
  setupPolicyEntry(yaml);
  setRoutes({"primary", "fallback-1", "fallback-2"});

  Http::TestRequestHeaderMapImpl headers;
  std::vector<RateLimit::Descriptor> global_descriptors;
  rate_limit_entry_->populateDescriptors(global_descriptors, "service_cluster", headers,
                                         stream_info_);
  EXPECT_THAT(global_descriptors, testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                                      {{{"ai_target", "primary"}}},
                                      {{{"ai_target", "fallback-1"}}},
                                      {{{"ai_target", "fallback-2"}}},
                                  }));

  std::vector<RateLimit::LocalDescriptor> local_descriptors;
  rate_limit_entry_->populateLocalDescriptors(local_descriptors, "service_cluster", headers,
                                              stream_info_);
  ASSERT_EQ(local_descriptors.size(), 3);
  EXPECT_EQ(local_descriptors[0].entries_,
            (RateLimit::DescriptorEntries{{"ai_target", "primary"}}));
  EXPECT_EQ(local_descriptors[1].entries_,
            (RateLimit::DescriptorEntries{{"ai_target", "fallback-1"}}));
  EXPECT_EQ(local_descriptors[2].entries_,
            (RateLimit::DescriptorEntries{{"ai_target", "fallback-2"}}));

  // Also verify embedded filter RateLimitConfig applies hits_addend to every expanded descriptor.
  Protobuf::RepeatedPtrField<envoy::config::route::v3::RateLimit> rate_limits;
  TestUtility::loadFromYaml(R"EOF(
hits_addend:
  number: 42
actions:
- extension:
    name: envoy.rate_limit_descriptors.ai_routes
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.rate_limit_descriptors.ai_routes.v3.AiRoutesDescriptor
)EOF",
                            *rate_limits.Add());
  absl::Status status = absl::OkStatus();
  Filters::Common::RateLimit::RateLimitConfig rl_config(rate_limits, context_, status);
  ASSERT_TRUE(status.ok()) << status.message();

  Filters::Common::RateLimit::RateLimitDescriptors config_descriptors;
  rl_config.populateDescriptors(headers, nullptr, stream_info_, "service_cluster",
                                config_descriptors, false);
  ASSERT_EQ(config_descriptors.size(), 3);
  EXPECT_EQ(config_descriptors[0].entries_,
            (RateLimit::DescriptorEntries{{"ai_target", "primary"}}));
  EXPECT_EQ(config_descriptors[0].hits_addend_, 42);
  EXPECT_EQ(config_descriptors[1].entries_,
            (RateLimit::DescriptorEntries{{"ai_target", "fallback-1"}}));
  EXPECT_EQ(config_descriptors[1].hits_addend_, 42);
  EXPECT_EQ(config_descriptors[2].entries_,
            (RateLimit::DescriptorEntries{{"ai_target", "fallback-2"}}));
  EXPECT_EQ(config_descriptors[2].hits_addend_, 42);
}

TEST_F(AiRoutesDescriptorTest, CustomTargetKeyCombinesWithOtherActions) {
  const std::string yaml = R"EOF(
actions:
- request_headers:
    header_name: x-tenant
    descriptor_key: tenant
- extension:
    name: envoy.rate_limit_descriptors.ai_routes
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.rate_limit_descriptors.ai_routes.v3.AiRoutesDescriptor
      target_key: model_target
)EOF";
  setupPolicyEntry(yaml);
  setRoutes({"gpt4o", "gpt4o-mini"});

  Http::TestRequestHeaderMapImpl headers{{"x-tenant", "acme"}};
  std::vector<RateLimit::Descriptor> descriptors;
  rate_limit_entry_->populateDescriptors(descriptors, "service_cluster", headers, stream_info_);
  EXPECT_THAT(descriptors, testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                               {{{"tenant", "acme"}, {"model_target", "gpt4o"}}},
                               {{{"tenant", "acme"}, {"model_target", "gpt4o-mini"}}},
                           }));
}

TEST_F(AiRoutesDescriptorTest, SkipsEmptyAndDuplicateTargetNamesAndAbortsWhenMissing) {
  const std::string yaml = R"EOF(
actions:
- extension:
    name: envoy.rate_limit_descriptors.ai_routes
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.rate_limit_descriptors.ai_routes.v3.AiRoutesDescriptor
)EOF";
  setupPolicyEntry(yaml);
  Http::TestRequestHeaderMapImpl headers;

  // Missing filter state -> aborts policy.
  std::vector<RateLimit::Descriptor> descriptors;
  rate_limit_entry_->populateDescriptors(descriptors, "service_cluster", headers, stream_info_);
  EXPECT_TRUE(descriptors.empty());

  // Empty routes vector -> aborts policy.
  setRoutes({});
  rate_limit_entry_->populateDescriptors(descriptors, "service_cluster", headers, stream_info_);
  EXPECT_TRUE(descriptors.empty());

  // Routes with only empty target names -> aborts policy.
  setRoutes({"", ""});
  rate_limit_entry_->populateDescriptors(descriptors, "service_cluster", headers, stream_info_);
  EXPECT_TRUE(descriptors.empty());

  // Mixed empty and duplicate target names -> skips empties and preserves first occurrence order.
  setRoutes({"", "m1", "m2", "m1", ""});
  rate_limit_entry_->populateDescriptors(descriptors, "service_cluster", headers, stream_info_);
  EXPECT_THAT(descriptors, testing::ContainerEq(std::vector<RateLimit::Descriptor>{
                               {{{"ai_target", "m1"}}},
                               {{{"ai_target", "m2"}}},
                           }));
}

TEST_F(AiRoutesDescriptorTest, RespectsMaxDescriptorsPerPolicyCap) {
  const std::string yaml = R"EOF(
actions:
- extension:
    name: envoy.rate_limit_descriptors.ai_routes
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.rate_limit_descriptors.ai_routes.v3.AiRoutesDescriptor
)EOF";
  setupPolicyEntry(yaml);
  Http::TestRequestHeaderMapImpl headers;

  // Exactly 64 distinct targets succeeds and emits 64 descriptors.
  std::vector<std::string> targets;
  targets.reserve(65);
  for (int i = 0; i < 64; ++i) {
    targets.push_back("target-" + std::to_string(i));
  }
  setRoutes(targets);

  std::vector<RateLimit::Descriptor> descriptors;
  rate_limit_entry_->populateDescriptors(descriptors, "service_cluster", headers, stream_info_);
  EXPECT_EQ(descriptors.size(), 64);

  std::vector<RateLimit::LocalDescriptor> local_descriptors;
  rate_limit_entry_->populateLocalDescriptors(local_descriptors, "service_cluster", headers,
                                              stream_info_);
  EXPECT_EQ(local_descriptors.size(), 64);

  // 65 distinct targets exceeds the 64-descriptor policy cap and aborts the policy.
  targets.push_back("target-64");
  setRoutes(targets);

  descriptors.clear();
  rate_limit_entry_->populateDescriptors(descriptors, "service_cluster", headers, stream_info_);
  EXPECT_TRUE(descriptors.empty());

  local_descriptors.clear();
  rate_limit_entry_->populateLocalDescriptors(local_descriptors, "service_cluster", headers,
                                              stream_info_);
  EXPECT_TRUE(local_descriptors.empty());
}

} // namespace
} // namespace AiRoutes
} // namespace RateLimitDescriptors
} // namespace Extensions
} // namespace Envoy
