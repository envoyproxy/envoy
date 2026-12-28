#include "envoy/extensions/http/ai_filters/route_selector/v3/route_selector.pb.h"
#include "envoy/registry/registry.h"

#include "source/extensions/filters/http/ai_protocol_manager/ai_filter.h"
#include "source/extensions/http/ai_filters/route_selector/config.h"
#include "source/extensions/http/ai_filters/route_selector/filter.h"

#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stats/mocks.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::NiceMock;

namespace Envoy {
namespace Extensions {
namespace AiFilters {
namespace RouteSelector {
namespace {

using HttpFilters::AiProtocolManager::AiFilterConfigFactory;
using HttpFilters::AiProtocolManager::AiFilterContext;
using HttpFilters::AiProtocolManager::LLMProtocol;

TEST(RouteSelectorConfigTest, IsRegistered) {
  auto* factory = Registry::FactoryRegistry<AiFilterConfigFactory>::getFactory(
      "envoy.http.ai_filters.route_selector");
  ASSERT_NE(factory, nullptr);
  EXPECT_EQ(factory->category(), "envoy.http.ai_filters");
  EXPECT_THAT(factory,
              testing::WhenDynamicCastTo<RouteSelectorFilterConfigFactory*>(testing::NotNull()));
}

TEST(RouteSelectorConfigTest, CreatesFilterFromEmptyConfig) {
  RouteSelectorFilterConfigFactory factory;
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  NiceMock<Stats::MockIsolatedStatsStore> stats_store;
  const auto empty_proto = factory.createEmptyConfigProto();
  ASSERT_NE(empty_proto, nullptr);

  const auto factory_cb =
      factory.createAiFilterFactory(*empty_proto, context, *stats_store.rootScope());
  ASSERT_TRUE(factory_cb.ok());

  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {":path", "/"}};
  const AiFilterContext stream_context{stream_info, headers, LLMProtocol::OpenAiChatCompletions};
  EXPECT_NE((*factory_cb)(stream_context), nullptr);
}

TEST(RouteSelectorConfigTest, RejectsEqualQuotaAndSelectedRouteNamespaces) {
  RouteSelectorFilterConfigFactory factory;
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  NiceMock<Stats::MockIsolatedStatsStore> stats_store;

  // Explicit identical namespaces.
  envoy::extensions::http::ai_filters::route_selector::v3::RouteSelector explicit_same;
  explicit_same.set_quota_metadata_namespace("shared.ns");
  explicit_same.set_selected_route_metadata_namespace("shared.ns");
  const auto status1 =
      factory.createAiFilterFactory(explicit_same, context, *stats_store.rootScope());
  EXPECT_FALSE(status1.ok());
  EXPECT_EQ(status1.status().code(), absl::StatusCode::kInvalidArgument);

  // Explicit namespace colliding with the other field's default.
  envoy::extensions::http::ai_filters::route_selector::v3::RouteSelector collides_with_default;
  collides_with_default.set_quota_metadata_namespace("envoy.ai.selected_route");
  const auto status2 =
      factory.createAiFilterFactory(collides_with_default, context, *stats_store.rootScope());
  EXPECT_FALSE(status2.ok());
  EXPECT_EQ(status2.status().code(), absl::StatusCode::kInvalidArgument);

  // Direct RouteSelectorFilterConfig::create() enforces the same check and registers no stats on
  // failure.
  const auto direct1 = RouteSelectorFilterConfig::create(explicit_same, *stats_store.rootScope());
  EXPECT_FALSE(direct1.ok());
  EXPECT_EQ(direct1.status().code(), absl::StatusCode::kInvalidArgument);

  const auto direct2 =
      RouteSelectorFilterConfig::create(collides_with_default, *stats_store.rootScope());
  EXPECT_FALSE(direct2.ok());
  EXPECT_EQ(direct2.status().code(), absl::StatusCode::kInvalidArgument);

  envoy::extensions::http::ai_filters::route_selector::v3::RouteSelector
      selected_collides_with_default;
  selected_collides_with_default.set_selected_route_metadata_namespace("envoy.ai.route_quota");
  const auto direct3 =
      RouteSelectorFilterConfig::create(selected_collides_with_default, *stats_store.rootScope());
  EXPECT_FALSE(direct3.ok());
  EXPECT_EQ(direct3.status().code(), absl::StatusCode::kInvalidArgument);

  EXPECT_TRUE(stats_store.counters().empty());
}

} // namespace
} // namespace RouteSelector
} // namespace AiFilters
} // namespace Extensions
} // namespace Envoy
