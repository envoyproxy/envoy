#include <cstdint>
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

#include "source/common/http/headers.h"
#include "source/common/protobuf/utility.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/extensions/filters/common/ratelimit_config/ratelimit_config.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter_state.h"
#include "source/extensions/filters/http/ai_protocol_manager/json_with_ext_buf.h"
#include "source/extensions/filters/http/ai_protocol_manager/llm_binding.h"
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
using HttpFilters::AiProtocolManager::LlmBinding;
using HttpFilters::AiProtocolManager::LlmBindingConstSharedPtr;
using HttpFilters::AiProtocolManager::LlmBindingObject;
using HttpFilters::AiProtocolManager::LLMProtocol;
using HttpFilters::AiProtocolManager::LlmProtocolFilterState;
using HttpFilters::AiProtocolManager::LlmRoute;
using HttpFilters::AiProtocolManager::LlmRoutesFilterStateObject;
using HttpFilters::AiProtocolManager::stringFromFilterState;
namespace FilterStateKeys = HttpFilters::AiProtocolManager::FilterStateKeys;
using RouteSelectorProto = envoy::extensions::http::ai_filters::route_selector::v3::RouteSelector;

class RouteSelectorFilterTest : public testing::Test {
public:
  RouteSelectorFilterTest()
      : api_(Api::createApiForTest()),
        stream_info_(api_->timeSource(), nullptr, StreamInfo::FilterState::LifeSpan::FilterChain),
        config_(std::make_shared<const RouteSelectorFilterConfig>(RouteSelectorProto{},
                                                                  *stats_store_.rootScope())) {}

  LlmBindingConstSharedPtr parseBinding(absl::string_view pattern) {
    auto parsed = LlmBinding::parse(pattern);
    EXPECT_TRUE(parsed.ok()) << parsed.status();
    return parsed.ok() ? *std::move(parsed) : nullptr;
  }

  void populateRoutesInFilterState() {
    std::vector<LlmRoute> routes = {
        LlmRoute{
            LLMProtocol::OpenAiChatCompletions,
            "gpt-4o",
            "api.openai.com",
            parseBinding("/v1/chat/completions"),
            "Bearer sk-openai-1",
            "openai-gpt4o",
        },
        LlmRoute{
            LLMProtocol::OpenAiResponses,
            "gpt-4.1",
            "api.openai.com",
            nullptr,
            "",
            "openai-gpt41",
        },
        LlmRoute{
            LLMProtocol::AnthropicMessages,
            "claude-haiku-4-5",
            "api.anthropic.com",
            parseBinding("/v1/messages"),
            "Bearer sk-anthropic",
            "anthropic-haiku",
        },
        LlmRoute{
            LLMProtocol::GeminiGenerateContent,
            "gemini-2.5-pro",
            "generativelanguage.googleapis.com:443",
            parseBinding("/v1beta/models/{model}:{generateContent|streamGenerateContent}"),
            "gemini-key-123",
            "google-gemini",
        },
        LlmRoute{
            LLMProtocol::Unspecified,
            "custom-model",
            "custom.llm.local",
            nullptr,
            "",
            "custom-target",
        },
    };
    stream_info_.filterState()->setData(
        FilterStateKeys::ResolvedRoutes,
        std::make_shared<LlmRoutesFilterStateObject>(std::move(routes)),
        StreamInfo::FilterState::LifeSpan::Request);
  }

  void setOverQuotaTargets(const std::vector<std::string>& targets,
                           const std::string& ns = "envoy.ai.route_quota") {
    envoy::data::ai::v3::RouteQuotaStatus quota;
    for (const std::string& t : targets) {
      quota.add_over_quota_targets(t);
    }
    Protobuf::Any any;
    MessageUtil::packFrom(any, quota);
    (*stream_info_.dynamicMetadata().mutable_typed_filter_metadata())[ns] = std::move(any);
  }

  std::optional<envoy::data::ai::v3::SelectedRoute>
  selectedRouteMetadata(const std::string& ns = "envoy.ai.selected_route") {
    const auto& typed = stream_info_.dynamicMetadata().typed_filter_metadata();
    const auto it = typed.find(ns);
    if (it == typed.end()) {
      return std::nullopt;
    }
    envoy::data::ai::v3::SelectedRoute selected;
    EXPECT_TRUE(MessageUtil::unpackTo(it->second, selected).ok());
    return selected;
  }

  void run(std::optional<uint32_t> attempt_count = 1,
           const std::vector<std::pair<std::string, std::string>>& extra_headers = {}) {
    reply_code_.reset();
    reply_details_.clear();
    if (attempt_count.has_value()) {
      stream_info_.setAttemptCount(*attempt_count);
    }

    request_headers_ = Http::TestRequestHeaderMapImpl{
        {":method", "POST"}, {":path", "/v1/chat/completions"}, {":authority", "original.host"}};
    for (const auto& [key, val] : extra_headers) {
      request_headers_.addCopy(Http::LowerCaseString(key), val);
    }

    const AiFilterContext context{stream_info_, request_headers_,
                                  LLMProtocol::OpenAiChatCompletions};
    RouteSelectorFilter filter(config_, context);
    AiRequest request{JsonWithExtBuf{}};
    const absl::Status status =
        filter.decodeSync(request, [this](Http::Code code, std::string details) {
          reply_code_ = code;
          reply_details_ = std::move(details);
        });
    EXPECT_TRUE(status.ok()) << status;
  }

  void expectLocalReply(Http::Code expected_code, absl::string_view expected_details) {
    EXPECT_EQ(reply_code_, expected_code);
    EXPECT_EQ(reply_details_, expected_details);
  }

  const LlmProtocolFilterState* responseProtocolObject() {
    return stream_info_.filterState()->getDataReadOnly<LlmProtocolFilterState>(
        FilterStateKeys::LlmProtocolResponse);
  }

  std::optional<std::string> resolvedModel() {
    const auto val =
        stringFromFilterState(*stream_info_.filterState(), FilterStateKeys::ModelResolved);
    return val.has_value() ? std::make_optional(std::string(*val)) : std::nullopt;
  }

  const LlmBindingObject* responseBindingObject() {
    return stream_info_.filterState()->getDataReadOnly<LlmBindingObject>(
        FilterStateKeys::BindingResponse);
  }

  void expectNoOutputFilterState() {
    EXPECT_EQ(responseProtocolObject(), nullptr);
    EXPECT_FALSE(resolvedModel().has_value());
    EXPECT_EQ(responseBindingObject(), nullptr);
  }

  uint64_t counterValue(const std::string& name) {
    const auto counter =
        TestUtility::findCounter(stats_store_, "ai_protocol_manager.route_selector." + name);
    return counter != nullptr ? counter->value() : 0;
  }

  Api::ApiPtr api_;
  StreamInfo::StreamInfoImpl stream_info_;
  NiceMock<Stats::MockIsolatedStatsStore> stats_store_;
  RouteSelectorFilterConfigSharedPtr config_;
  Http::TestRequestHeaderMapImpl request_headers_;
  std::optional<Http::Code> reply_code_;
  std::string reply_details_;
};

TEST_F(RouteSelectorFilterTest, MissingResolvedRoutesInFilterState) {
  run(1);

  expectLocalReply(Http::Code::InternalServerError, "LLM routes not found");
  expectNoOutputFilterState();
  EXPECT_EQ(counterValue("invalid_route_data"), 1);
  EXPECT_EQ(counterValue("success"), 0);
}

TEST_F(RouteSelectorFilterTest, MissingOrInvalidAttemptCount) {
  populateRoutesInFilterState();

  // Missing attempt count in stream_info.
  run(std::nullopt);
  expectLocalReply(Http::Code::InternalServerError, "Invalid LLM request attempt");
  expectNoOutputFilterState();
  EXPECT_EQ(counterValue("invalid_route_data"), 1);

  // Zero attempt count (1-based index required).
  run(0);
  expectLocalReply(Http::Code::InternalServerError, "Invalid LLM request attempt");
  expectNoOutputFilterState();
  EXPECT_EQ(counterValue("invalid_route_data"), 2);

  // Attempt count out of bounds (5 routes configured, attempt 6 requested).
  run(6);
  expectLocalReply(Http::Code::InternalServerError, "Invalid LLM request attempt");
  expectNoOutputFilterState();
  EXPECT_EQ(counterValue("invalid_route_data"), 3);
}

TEST_F(RouteSelectorFilterTest, RejectsUnspecifiedProtocol) {
  populateRoutesInFilterState();
  run(5, {{"authorization", "Bearer client-token"}});

  expectLocalReply(Http::Code::InternalServerError, "Invalid LLM protocol");
  expectNoOutputFilterState();
  EXPECT_EQ(request_headers_.getHostValue(), "original.host");
  const auto auth = request_headers_.get(Http::CustomHeaders::get().Authorization);
  ASSERT_EQ(auth.size(), 1);
  EXPECT_EQ(auth[0]->value().getStringView(), "Bearer client-token");
  EXPECT_EQ(counterValue("invalid_route_data"), 1);
  EXPECT_EQ(counterValue("success"), 0);
}

TEST_F(RouteSelectorFilterTest, SelectsRoutesAndUpdatesHeadersAndFilterStateAcrossAttempts) {
  populateRoutesInFilterState();
  const std::vector<std::pair<std::string, std::string>> stale_headers = {
      {"authorization", "Bearer stale-client-token"},
      {"x-goog-api-key", "stale-google-key"},
      {"x-api-key", "stale-anthropic-key"},
  };

  // Attempt 1: OpenAI Chat Completions with binding and api_key.
  run(1, stale_headers);
  EXPECT_FALSE(reply_code_.has_value());
  ASSERT_NE(responseProtocolObject(), nullptr);
  EXPECT_EQ(responseProtocolObject()->protocol(), LLMProtocol::OpenAiChatCompletions);
  EXPECT_EQ(resolvedModel(), "gpt-4o");
  ASSERT_NE(responseBindingObject(), nullptr);
  EXPECT_EQ((*responseBindingObject()->binding())->pattern()->source(), "/v1/chat/completions");
  EXPECT_EQ(request_headers_.getHostValue(), "api.openai.com");
  ASSERT_EQ(request_headers_.get(Http::CustomHeaders::get().Authorization).size(), 1);
  EXPECT_EQ(
      request_headers_.get(Http::CustomHeaders::get().Authorization)[0]->value().getStringView(),
      "Bearer sk-openai-1");
  EXPECT_TRUE(request_headers_.get(Http::LowerCaseString("x-goog-api-key")).empty());
  EXPECT_TRUE(request_headers_.get(Http::LowerCaseString("x-api-key")).empty());

  // Attempt 2: OpenAI Responses without binding or api_key clears BindingResponse and removes
  // authentication headers so client credentials are not leaked.
  run(2, stale_headers);
  EXPECT_FALSE(reply_code_.has_value());
  EXPECT_EQ(responseProtocolObject()->protocol(), LLMProtocol::OpenAiResponses);
  EXPECT_EQ(resolvedModel(), "gpt-4.1");
  EXPECT_EQ(responseBindingObject(), nullptr);
  const auto cleared_binding = LlmBindingObject::fromFilterState(*stream_info_.filterState(),
                                                                 FilterStateKeys::BindingResponse);
  ASSERT_TRUE(cleared_binding.ok());
  EXPECT_EQ(*cleared_binding, nullptr);
  EXPECT_EQ(request_headers_.getHostValue(), "api.openai.com");
  EXPECT_TRUE(request_headers_.get(Http::CustomHeaders::get().Authorization).empty());
  EXPECT_TRUE(request_headers_.get(Http::LowerCaseString("x-goog-api-key")).empty());
  EXPECT_TRUE(request_headers_.get(Http::LowerCaseString("x-api-key")).empty());

  // Attempt 3: Anthropic Messages sets Authorization and binding, and strips x-goog-api-key and
  // x-api-key.
  run(3, stale_headers);
  EXPECT_FALSE(reply_code_.has_value());
  EXPECT_EQ(responseProtocolObject()->protocol(), LLMProtocol::AnthropicMessages);
  EXPECT_EQ(resolvedModel(), "claude-haiku-4-5");
  ASSERT_NE(responseBindingObject(), nullptr);
  EXPECT_EQ((*responseBindingObject()->binding())->pattern()->source(), "/v1/messages");
  EXPECT_EQ(request_headers_.getHostValue(), "api.anthropic.com");
  ASSERT_EQ(request_headers_.get(Http::CustomHeaders::get().Authorization).size(), 1);
  EXPECT_EQ(
      request_headers_.get(Http::CustomHeaders::get().Authorization)[0]->value().getStringView(),
      "Bearer sk-anthropic");
  EXPECT_TRUE(request_headers_.get(Http::LowerCaseString("x-goog-api-key")).empty());
  EXPECT_TRUE(request_headers_.get(Http::LowerCaseString("x-api-key")).empty());

  // Attempt 4: Gemini Generate Content sets x-goog-api-key and strips Authorization and x-api-key.
  run(4, stale_headers);
  EXPECT_FALSE(reply_code_.has_value());
  EXPECT_EQ(responseProtocolObject()->protocol(), LLMProtocol::GeminiGenerateContent);
  EXPECT_EQ(resolvedModel(), "gemini-2.5-pro");
  ASSERT_NE(responseBindingObject(), nullptr);
  EXPECT_EQ((*responseBindingObject()->binding())->pattern()->source(),
            "/v1beta/models/{model}:{generateContent|streamGenerateContent}");
  EXPECT_EQ(request_headers_.getHostValue(), "generativelanguage.googleapis.com:443");
  ASSERT_EQ(request_headers_.get(Http::LowerCaseString("x-goog-api-key")).size(), 1);
  EXPECT_EQ(
      request_headers_.get(Http::LowerCaseString("x-goog-api-key"))[0]->value().getStringView(),
      "gemini-key-123");
  EXPECT_TRUE(request_headers_.get(Http::CustomHeaders::get().Authorization).empty());
  EXPECT_TRUE(request_headers_.get(Http::LowerCaseString("x-api-key")).empty());

  EXPECT_EQ(counterValue("success"), 4);
  EXPECT_EQ(counterValue("invalid_route_data"), 0);
  const auto selected = selectedRouteMetadata();
  ASSERT_TRUE(selected.has_value());
  EXPECT_EQ(selected->target_name(), "google-gemini");
  EXPECT_EQ(selected->model(), "gemini-2.5-pro");
}

TEST_F(RouteSelectorFilterTest, SkipsOverQuotaTargetsDirectly) {
  populateRoutesInFilterState();
  // Mark target 1 (openai-gpt4o) and target 2 (openai-gpt41) over quota.
  setOverQuotaTargets({"openai-gpt4o", "openai-gpt41"});

  // Attempt 1 should jump directly to target 3 (anthropic-haiku).
  run(1);
  EXPECT_FALSE(reply_code_.has_value());
  EXPECT_EQ(resolvedModel(), "claude-haiku-4-5");
  const auto selected1 = selectedRouteMetadata();
  ASSERT_TRUE(selected1.has_value());
  EXPECT_EQ(selected1->target_name(), "anthropic-haiku");

  // Attempt 2 advances to target 4 (google-gemini) and replaces SelectedRoute metadata.
  run(2);
  EXPECT_FALSE(reply_code_.has_value());
  EXPECT_EQ(resolvedModel(), "gemini-2.5-pro");
  const auto selected2 = selectedRouteMetadata();
  ASSERT_TRUE(selected2.has_value());
  EXPECT_EQ(selected2->target_name(), "google-gemini");
  EXPECT_EQ(counterValue("success"), 2);
  EXPECT_EQ(counterValue("over_quota_rejected"), 0);
}

TEST_F(RouteSelectorFilterTest, RejectsWith429WhenAllTargetsOverQuota) {
  populateRoutesInFilterState();
  setOverQuotaTargets(
      {"openai-gpt4o", "openai-gpt41", "anthropic-haiku", "google-gemini", "custom-target"});

  run(1);
  expectLocalReply(Http::Code::TooManyRequests, "All candidate models are over quota");
  expectNoOutputFilterState();
  EXPECT_FALSE(selectedRouteMetadata().has_value());
  EXPECT_EQ(counterValue("over_quota_rejected"), 1);
  EXPECT_EQ(counterValue("invalid_route_data"), 0);
}

TEST_F(RouteSelectorFilterTest, Returns503EligibleExhaustedWhenRetriesExceedFilteredTargets) {
  populateRoutesInFilterState();
  setOverQuotaTargets({"openai-gpt4o", "openai-gpt41", "anthropic-haiku", "custom-target"});

  // Only 1 eligible target remains (google-gemini); attempt 2 returns 503 eligible_exhausted
  // rather than a misleading 429 over_quota_rejected.
  run(2);
  expectLocalReply(Http::Code::ServiceUnavailable, "All eligible models exhausted");
  expectNoOutputFilterState();
  EXPECT_FALSE(selectedRouteMetadata().has_value());
  EXPECT_EQ(counterValue("eligible_exhausted"), 1);
  EXPECT_EQ(counterValue("over_quota_rejected"), 0);
  EXPECT_EQ(counterValue("invalid_route_data"), 0);
}

TEST_F(RouteSelectorFilterTest, EmptyRoutesReturnsInvalidRouteData) {
  stream_info_.filterState()->setData(
      FilterStateKeys::ResolvedRoutes,
      std::make_shared<LlmRoutesFilterStateObject>(std::vector<LlmRoute>{}),
      StreamInfo::FilterState::LifeSpan::Request);
  run(1);
  expectLocalReply(Http::Code::InternalServerError, "Invalid LLM request attempt");
  EXPECT_EQ(counterValue("invalid_route_data"), 1);
  EXPECT_EQ(counterValue("over_quota_rejected"), 0);
  EXPECT_EQ(counterValue("eligible_exhausted"), 0);
}

TEST_F(RouteSelectorFilterTest, CustomMetadataNamespacesAndInvalidQuotaPayloadFailsOpen) {
  RouteSelectorProto proto;
  proto.set_quota_metadata_namespace("custom.quota");
  proto.set_selected_route_metadata_namespace("custom.selected");
  config_ = std::make_shared<const RouteSelectorFilterConfig>(proto, *stats_store_.rootScope());

  populateRoutesInFilterState();
  // Put wrong proto type in custom.quota -> fails open, increments invalid_quota_metadata once,
  // and selects target 1.
  Protobuf::Any wrong_any;
  MessageUtil::packFrom(wrong_any, proto);
  (*stream_info_.dynamicMetadata().mutable_typed_filter_metadata())["custom.quota"] = wrong_any;

  run(1);
  EXPECT_FALSE(reply_code_.has_value());
  EXPECT_EQ(counterValue("invalid_quota_metadata"), 1);
  EXPECT_FALSE(selectedRouteMetadata().has_value());
  const auto custom_selected1 = selectedRouteMetadata("custom.selected");
  ASSERT_TRUE(custom_selected1.has_value());
  EXPECT_EQ(custom_selected1->target_name(), "openai-gpt4o");

  // Retry reuses the first-attempt snapshot without re-incrementing invalid_quota_metadata.
  run(2);
  EXPECT_FALSE(reply_code_.has_value());
  const auto custom_selected2 = selectedRouteMetadata("custom.selected");
  ASSERT_TRUE(custom_selected2.has_value());
  EXPECT_EQ(custom_selected2->target_name(), "openai-gpt41");
  EXPECT_EQ(counterValue("invalid_quota_metadata"), 1);

  // On a fresh filter chain with valid RouteQuotaStatus in custom.quota, target 1 is skipped.
  stream_info_.filter_state_ = std::make_shared<StreamInfo::FilterStateImpl>(
      stream_info_.filter_state_->parent(), StreamInfo::FilterState::LifeSpan::FilterChain);
  setOverQuotaTargets({"openai-gpt4o"}, "custom.quota");
  run(1);
  EXPECT_FALSE(reply_code_.has_value());
  const auto custom_selected3 = selectedRouteMetadata("custom.selected");
  ASSERT_TRUE(custom_selected3.has_value());
  EXPECT_EQ(custom_selected3->target_name(), "openai-gpt41");
  EXPECT_EQ(counterValue("invalid_quota_metadata"), 1);
}

TEST_F(RouteSelectorFilterTest, ClearsPerAttemptStateWhenRetryIsRejectedOrHasEmptyMetadata) {
  populateRoutesInFilterState();
  setOverQuotaTargets({"openai-gpt41", "anthropic-haiku", "google-gemini", "custom-target"});

  // Attempt 1 succeeds on openai-gpt4o and populates all per-attempt outputs.
  run(1);
  EXPECT_FALSE(reply_code_.has_value());
  EXPECT_EQ(resolvedModel(), "gpt-4o");
  ASSERT_NE(responseProtocolObject(), nullptr);
  ASSERT_NE(responseBindingObject(), nullptr);
  const auto selected1 = selectedRouteMetadata();
  ASSERT_TRUE(selected1.has_value());
  EXPECT_EQ(selected1->target_name(), "openai-gpt4o");

  // Attempt 2 exceeds the 1 eligible target -> 503 local reply and clears all attempt-1 outputs.
  run(2);
  expectLocalReply(Http::Code::ServiceUnavailable, "All eligible models exhausted");
  expectNoOutputFilterState();
  EXPECT_FALSE(selectedRouteMetadata().has_value());

  // Separate stream where attempt 2 has empty target_name: attempt 1's value must not leak onto
  // attempt 2.
  stream_info_.filter_state_ =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::FilterChain);
  stream_info_.dynamicMetadata().mutable_typed_filter_metadata()->clear();
  std::vector<LlmRoute> routes = {
      LlmRoute{LLMProtocol::OpenAiChatCompletions, "gpt-4o", "api.openai.com", nullptr, "",
               "target-a"},
      LlmRoute{LLMProtocol::OpenAiResponses, "gpt-4.1", "api.openai.com", nullptr, "", ""},
  };
  stream_info_.filterState()->setData(
      FilterStateKeys::ResolvedRoutes,
      std::make_shared<LlmRoutesFilterStateObject>(std::move(routes)),
      StreamInfo::FilterState::LifeSpan::Request);

  run(1);
  EXPECT_FALSE(reply_code_.has_value());
  ASSERT_TRUE(selectedRouteMetadata().has_value());
  EXPECT_EQ(selectedRouteMetadata()->target_name(), "target-a");

  run(2);
  EXPECT_FALSE(reply_code_.has_value());
  EXPECT_EQ(resolvedModel(), "gpt-4.1");
  ASSERT_TRUE(selectedRouteMetadata().has_value());
  EXPECT_TRUE(selectedRouteMetadata()->target_name().empty());
}

TEST_F(RouteSelectorFilterTest, SnapshotsQuotaOnFirstAttemptAndRecomputesAfterInternalRedirect) {
  populateRoutesInFilterState();

  // Attempt 1 runs with no over-quota targets and selects openai-gpt4o.
  run(1);
  EXPECT_FALSE(reply_code_.has_value());
  ASSERT_TRUE(selectedRouteMetadata().has_value());
  EXPECT_EQ(selectedRouteMetadata()->target_name(), "openai-gpt4o");

  // Mutating RouteQuotaStatus between attempts (e.g. an upstream filter marking attempt 1 over
  // quota) must not shift positional indexing on retry: attempt 2 still selects openai-gpt41
  // rather than skipping straight to anthropic-haiku.
  setOverQuotaTargets({"openai-gpt4o"});
  run(2);
  EXPECT_FALSE(reply_code_.has_value());
  ASSERT_TRUE(selectedRouteMetadata().has_value());
  EXPECT_EQ(selectedRouteMetadata()->target_name(), "openai-gpt41");

  // Simulating an internal redirect (new FilterChain FilterState sharing Request-lifespan parent
  // that retains ResolvedRoutes) recomputes from the updated RouteQuotaStatus.
  stream_info_.filter_state_ = std::make_shared<StreamInfo::FilterStateImpl>(
      stream_info_.filter_state_->parent(), StreamInfo::FilterState::LifeSpan::FilterChain);
  run(1);
  EXPECT_FALSE(reply_code_.has_value());
  ASSERT_TRUE(selectedRouteMetadata().has_value());
  EXPECT_EQ(selectedRouteMetadata()->target_name(), "openai-gpt41");
}

TEST_F(RouteSelectorFilterTest, QuotaEdgeCasesEmptyTargetNameDuplicatesUnknownsAndMissingAttempt) {
  std::vector<LlmRoute> routes = {
      LlmRoute{LLMProtocol::OpenAiChatCompletions, "anon-model", "api.openai.com", nullptr, "", ""},
      LlmRoute{LLMProtocol::OpenAiResponses, "gpt-4.1", "api.openai.com", nullptr, "",
               "openai-gpt41"},
  };
  stream_info_.filterState()->setData(
      FilterStateKeys::ResolvedRoutes,
      std::make_shared<LlmRoutesFilterStateObject>(std::move(routes)),
      StreamInfo::FilterState::LifeSpan::Request);

  // Contains "", duplicates, and unknown target names; empty target_name candidate must not be
  // skipped, while openai-gpt41 is skipped.
  setOverQuotaTargets({"", "unknown-target", "openai-gpt41", "openai-gpt41"});

  // Missing attempt count combined with quota metadata still returns 500 invalid_route_data.
  run(std::nullopt);
  expectLocalReply(Http::Code::InternalServerError, "Invalid LLM request attempt");
  EXPECT_EQ(counterValue("invalid_route_data"), 1);
  EXPECT_EQ(counterValue("over_quota_rejected"), 0);

  // Attempt 1 selects the unnamed candidate (not skipped by "" in over_quota_targets).
  run(1);
  EXPECT_FALSE(reply_code_.has_value());
  EXPECT_EQ(resolvedModel(), "anon-model");

  // Out-of-bounds attempt with no skipped targets returns 500 and keeps quota counters at 0.
  stream_info_.filter_state_ = std::make_shared<StreamInfo::FilterStateImpl>(
      stream_info_.filter_state_->parent(), StreamInfo::FilterState::LifeSpan::FilterChain);
  stream_info_.dynamicMetadata().mutable_typed_filter_metadata()->clear();
  run(3);
  expectLocalReply(Http::Code::InternalServerError, "Invalid LLM request attempt");
  EXPECT_EQ(counterValue("invalid_route_data"), 2);
  EXPECT_EQ(counterValue("over_quota_rejected"), 0);
  EXPECT_EQ(counterValue("eligible_exhausted"), 0);
}

TEST_F(RouteSelectorFilterTest, TypedCelRateLimitPolicyReadsAiTypedMetadata) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value",
        "true"}});
  NiceMock<Server::Configuration::MockServerFactoryContext> factory_context;
  ScopedThreadLocalServerContextSetter server_context_setter(factory_context);

  populateRoutesInFilterState();
  setOverQuotaTargets({"openai-gpt4o", "openai-gpt41"});
  run(1);
  ASSERT_FALSE(reply_code_.has_value());

  // Populate RequestInfo and TokenUsage typed dynamic metadata alongside SelectedRoute.
  envoy::data::ai::v3::RequestInfo request_info;
  request_info.mutable_estimated_input_tokens()->set_value(420);
  Protobuf::Any req_any;
  MessageUtil::packFrom(req_any, request_info);
  (*stream_info_.dynamicMetadata().mutable_typed_filter_metadata())["envoy.ai.request_info"] =
      std::move(req_any);

  envoy::data::ai::v3::TokenUsage token_usage;
  token_usage.mutable_total_tokens()->set_value(1234);
  Protobuf::Any usage_any;
  MessageUtil::packFrom(usage_any, token_usage);
  (*stream_info_.dynamicMetadata().mutable_typed_filter_metadata())["envoy.ai.token_usage"] =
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
  stream_done_policy.populateDescriptors(request_headers_, /*response_headers=*/nullptr,
                                         stream_info_, "cluster", stream_done_descriptors);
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
  request_policy.populateDescriptors(request_headers_, /*response_headers=*/nullptr, stream_info_,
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
  (*stream_info_.dynamicMetadata().mutable_typed_filter_metadata())["envoy.ai.token_usage"] =
      std::move(empty_usage_any);
  stream_done_descriptors.clear();
  stream_done_policy.populateDescriptors(request_headers_, /*response_headers=*/nullptr,
                                         stream_info_, "cluster", stream_done_descriptors);
  ASSERT_EQ(stream_done_descriptors.size(), 1);
  EXPECT_EQ(stream_done_descriptors[0].hits_addend_, 0);

  // Absent TokenUsage metadata (e.g. non-2xx upstream response) emits no descriptor.
  stream_info_.dynamicMetadata().mutable_typed_filter_metadata()->erase("envoy.ai.token_usage");
  stream_done_descriptors.clear();
  stream_done_policy.populateDescriptors(request_headers_, /*response_headers=*/nullptr,
                                         stream_info_, "cluster", stream_done_descriptors);
  EXPECT_TRUE(stream_done_descriptors.empty());

  // When SelectedRoute is absent (e.g. rejected attempt), stream-done policy emits no descriptor.
  (*stream_info_.dynamicMetadata().mutable_typed_filter_metadata())["envoy.ai.token_usage"] =
      usage_any;
  stream_info_.dynamicMetadata().mutable_typed_filter_metadata()->erase("envoy.ai.selected_route");
  stream_done_descriptors.clear();
  stream_done_policy.populateDescriptors(request_headers_, /*response_headers=*/nullptr,
                                         stream_info_, "cluster", stream_done_descriptors);
  EXPECT_TRUE(stream_done_descriptors.empty());
}

} // namespace
} // namespace RouteSelector
} // namespace AiFilters
} // namespace Extensions
} // namespace Envoy
