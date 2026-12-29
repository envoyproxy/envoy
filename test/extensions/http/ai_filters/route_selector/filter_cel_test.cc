#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/data/ai/v3/request_info.pb.h"
#include "envoy/data/ai/v3/routing.pb.h"
#include "envoy/data/ai/v3/token_usage.pb.h"
#include "envoy/extensions/http/ai_filters/route_selector/v3/route_selector.pb.h"

#include "source/common/protobuf/utility.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/extensions/filters/common/ratelimit_config/ratelimit_config.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter_state.h"
#include "source/extensions/filters/http/ai_protocol_manager/json_with_ext_buf.h"
#include "source/extensions/http/ai_filters/route_selector/filter.h"

#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stats/mocks.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

using testing::NiceMock;

namespace Envoy {
namespace Extensions {
namespace AiFilters {
namespace RouteSelector {
namespace {

using HttpFilters::AiProtocolManager::AiFilterContext;
using HttpFilters::AiProtocolManager::AiRequest;
using HttpFilters::AiProtocolManager::JsonWithExtBuf;
using HttpFilters::AiProtocolManager::LLMProtocol;
using HttpFilters::AiProtocolManager::LlmRoute;
using HttpFilters::AiProtocolManager::LlmRoutesFilterStateObject;
namespace FilterStateKeys = HttpFilters::AiProtocolManager::FilterStateKeys;
using RouteSelectorProto = envoy::extensions::http::ai_filters::route_selector::v3::RouteSelector;

TEST(RouteSelectorFilterCelTest, TypedCelRateLimitPolicyReadsAiTypedMetadata) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  NiceMock<Server::Configuration::MockServerFactoryContext> factory_context;
  ScopedThreadLocalServerContextSetter server_context_setter(factory_context);

  Api::ApiPtr api = Api::createApiForTest();
  StreamInfo::StreamInfoImpl stream_info(api->timeSource(), nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain);
  NiceMock<Stats::MockIsolatedStatsStore> stats_store;
  auto config_or =
      RouteSelectorFilterConfig::create(RouteSelectorProto{}, *stats_store.rootScope());
  ASSERT_TRUE(config_or.ok()) << config_or.status();

  std::vector<LlmRoute> routes = {
      LlmRoute{LLMProtocol::OpenAiChatCompletions, "gpt-4o", "api.openai.com", nullptr,
               "Bearer sk-openai-1", "openai-gpt4o"},
      LlmRoute{LLMProtocol::OpenAiResponses, "gpt-4.1", "api.openai.com", nullptr, "",
               "openai-gpt41"},
      LlmRoute{LLMProtocol::AnthropicMessages, "claude-haiku-4-5", "api.anthropic.com", nullptr,
               "Bearer sk-anthropic", "anthropic-haiku"},
  };
  stream_info.filterState()->setData(
      FilterStateKeys::ResolvedRoutes,
      std::make_shared<LlmRoutesFilterStateObject>(std::move(routes)),
      StreamInfo::FilterState::LifeSpan::Request);

  envoy::data::ai::v3::RouteQuotaStatus quota;
  quota.add_over_quota_targets("openai-gpt4o");
  quota.add_over_quota_targets("openai-gpt41");
  Protobuf::Any quota_any;
  MessageUtil::packFrom(quota_any, quota);
  (*stream_info.dynamicMetadata().mutable_typed_filter_metadata())["envoy.ai.route_quota"] =
      std::move(quota_any);

  stream_info.setAttemptCount(1);
  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "POST"}, {":path", "/v1/chat/completions"}, {":authority", "original.host"}};
  const AiFilterContext context{stream_info, request_headers, LLMProtocol::OpenAiChatCompletions};
  RouteSelectorFilter filter(std::move(*config_or), context);
  AiRequest request{JsonWithExtBuf{}};
  std::optional<Http::Code> reply_code;
  const absl::Status status =
      filter.decodeSync(request, [&](Http::Code code, std::string) { reply_code = code; });
  ASSERT_TRUE(status.ok()) << status;
  ASSERT_FALSE(reply_code.has_value());

  // Populate RequestInfo and TokenUsage typed dynamic metadata alongside SelectedRoute.
  envoy::data::ai::v3::RequestInfo request_info;
  request_info.mutable_estimated_input_tokens()->set_value(420);
  Protobuf::Any req_any;
  MessageUtil::packFrom(req_any, request_info);
  (*stream_info.dynamicMetadata().mutable_typed_filter_metadata())["envoy.ai.request_info"] =
      std::move(req_any);

  envoy::data::ai::v3::TokenUsage token_usage;
  token_usage.mutable_total_tokens()->set_value(1234);
  Protobuf::Any usage_any;
  MessageUtil::packFrom(usage_any, token_usage);
  (*stream_info.dynamicMetadata().mutable_typed_filter_metadata())["envoy.ai.token_usage"] =
      usage_any;

  // Verify RateLimitPolicy reads SelectedRoute.target_name via %CEL(...)% and
  // TokenUsage.total_tokens / RequestInfo.estimated_input_tokens via %TYPED_CEL(...)%.
  envoy::config::route::v3::RateLimit stream_done_proto;
  TestUtility::loadFromYaml(R"EOF(
apply_on_stream_done: true
hits_addend:
  format: "%TYPED_CEL(metadata.typed_filter_metadata['envoy.ai.token_usage'].total_tokens)%"
actions:
- generic_key:
    descriptor_key: ai_target
    descriptor_value: "%CEL(metadata.typed_filter_metadata['envoy.ai.selected_route'].target_name)%"
)EOF",
                            stream_done_proto);
  absl::Status creation_status = absl::OkStatus();
  Filters::Common::RateLimit::RateLimitPolicy stream_done_policy(stream_done_proto, factory_context,
                                                                 creation_status);
  ASSERT_TRUE(creation_status.ok()) << creation_status;

  std::vector<Envoy::RateLimit::Descriptor> stream_done_descriptors;
  stream_done_policy.populateDescriptors(request_headers, /*response_headers=*/nullptr, stream_info,
                                         "cluster", stream_done_descriptors);
  ASSERT_EQ(stream_done_descriptors.size(), 1);
  EXPECT_EQ(stream_done_descriptors[0].entries_,
            (Envoy::RateLimit::DescriptorEntries{{"ai_target", "anthropic-haiku"}}));
  EXPECT_EQ(stream_done_descriptors[0].hits_addend_, 1234);

  envoy::config::route::v3::RateLimit request_proto;
  TestUtility::loadFromYaml(R"EOF(
hits_addend:
  format: "%TYPED_CEL(metadata.typed_filter_metadata['envoy.ai.request_info'].estimated_input_tokens)%"
actions:
- generic_key:
    descriptor_key: metric
    descriptor_value: estimated_tokens
)EOF",
                            request_proto);
  Filters::Common::RateLimit::RateLimitPolicy request_policy(request_proto, factory_context,
                                                             creation_status);
  ASSERT_TRUE(creation_status.ok()) << creation_status;

  std::vector<Envoy::RateLimit::Descriptor> request_descriptors;
  request_policy.populateDescriptors(request_headers, /*response_headers=*/nullptr, stream_info,
                                     "cluster", request_descriptors);
  ASSERT_EQ(request_descriptors.size(), 1);
  EXPECT_EQ(request_descriptors[0].entries_,
            (Envoy::RateLimit::DescriptorEntries{{"metric", "estimated_tokens"}}));
  EXPECT_EQ(request_descriptors[0].hits_addend_, 420);

  // Status-only TokenUsage (no total_tokens set) yields default 0 (or null when guarded with has())
  // while completely absent envoy.ai.token_usage metadata yields null and emits no descriptor.
  envoy::data::ai::v3::TokenUsage empty_usage;
  empty_usage.set_extraction_status(envoy::data::ai::v3::TokenUsage::FAILED);
  Protobuf::Any empty_usage_any;
  MessageUtil::packFrom(empty_usage_any, empty_usage);
  (*stream_info.dynamicMetadata().mutable_typed_filter_metadata())["envoy.ai.token_usage"] =
      std::move(empty_usage_any);
  stream_done_descriptors.clear();
  stream_done_policy.populateDescriptors(request_headers, /*response_headers=*/nullptr, stream_info,
                                         "cluster", stream_done_descriptors);
  ASSERT_EQ(stream_done_descriptors.size(), 1);
  EXPECT_EQ(stream_done_descriptors[0].hits_addend_, 0);

  // Absent TokenUsage metadata (e.g. non-2xx upstream response) emits no descriptor.
  stream_info.dynamicMetadata().mutable_typed_filter_metadata()->erase("envoy.ai.token_usage");
  stream_done_descriptors.clear();
  stream_done_policy.populateDescriptors(request_headers, /*response_headers=*/nullptr, stream_info,
                                         "cluster", stream_done_descriptors);
  EXPECT_TRUE(stream_done_descriptors.empty());

  // When SelectedRoute is absent (e.g. rejected attempt), stream-done policy emits no descriptor.
  (*stream_info.dynamicMetadata().mutable_typed_filter_metadata())["envoy.ai.token_usage"] =
      usage_any;
  stream_info.dynamicMetadata().mutable_typed_filter_metadata()->erase("envoy.ai.selected_route");
  stream_done_descriptors.clear();
  stream_done_policy.populateDescriptors(request_headers, /*response_headers=*/nullptr, stream_info,
                                         "cluster", stream_done_descriptors);
  EXPECT_TRUE(stream_done_descriptors.empty());
}

} // namespace
} // namespace RouteSelector
} // namespace AiFilters
} // namespace Extensions
} // namespace Envoy
