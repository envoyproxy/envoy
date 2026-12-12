#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "envoy/data/ai/v3/request_info.pb.h"
#include "envoy/extensions/http/ai_filters/request_info/v3/request_info.pb.h"
#include "envoy/router/string_accessor.h"

#include "source/common/protobuf/protobuf.h"
#include "source/common/protobuf/utility.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter_state.h"
#include "source/extensions/filters/http/ai_protocol_manager/api_bindings.h"
#include "source/extensions/filters/http/ai_protocol_manager/buffer_manager.h"
#include "source/extensions/filters/http/ai_protocol_manager/external_buffer_impl.h"
#include "source/extensions/filters/http/ai_protocol_manager/filter_manager.h"
#include "source/extensions/filters/http/ai_protocol_manager/json_with_ext_buf.h"
#include "source/extensions/http/ai_filters/request_info/filter.h"

#include "test/extensions/filters/http/ai_protocol_manager/fake_bridge.h"
#include "test/mocks/stats/mocks.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"
#include "nlohmann/json.hpp"

using testing::NiceMock;

namespace Envoy {
namespace Extensions {
namespace AiFilters {
namespace RequestInfo {
namespace {

using HttpFilters::AiProtocolManager::AiFilterContext;
using HttpFilters::AiProtocolManager::AiFilterSharedPtr;
using HttpFilters::AiProtocolManager::BufferManager;
using HttpFilters::AiProtocolManager::clientPathMatcher;
using HttpFilters::AiProtocolManager::FakeBridge;
using HttpFilters::AiProtocolManager::FilterManager;
using HttpFilters::AiProtocolManager::InMemoryExternalBufferFactory;
using HttpFilters::AiProtocolManager::JsonWithExtBuf;
using HttpFilters::AiProtocolManager::LLMProtocol;
namespace FilterStateKeys = HttpFilters::AiProtocolManager::FilterStateKeys;

constexpr absl::string_view DefaultNamespace = "envoy.ai.request_info";

class RequestInfoFilterTest : public testing::Test {
public:
  RequestInfoFilterTest()
      : api_(Api::createApiForTest()), dispatcher_(api_->allocateDispatcher("test")),
        bridge_(*dispatcher_), buffer_manager_(BufferManager::Config{}, factory_, bridge_),
        stream_info_(api_->timeSource(), nullptr, StreamInfo::FilterState::LifeSpan::FilterChain) {}

  ~RequestInfoFilterTest() override { buffer_manager_.onDestroy(); }

  RequestInfoFilterConfigSharedPtr
  makeConfig(const std::string& metadata_namespace = "",
             std::optional<double> tokens_per_byte = std::nullopt) {
    envoy::extensions::http::ai_filters::request_info::v3::RequestInfo proto;
    proto.set_metadata_namespace(metadata_namespace);
    if (tokens_per_byte.has_value()) {
      proto.mutable_token_estimation()->set_tokens_per_byte(*tokens_per_byte);
    }
    return std::make_shared<const RequestInfoFilterConfig>(proto, *stats_store_.rootScope());
  }

  // Returns the replayed body.
  std::string run(const std::string& payload, LLMProtocol protocol,
                  absl::string_view path = "/v1/chat/completions",
                  RequestInfoFilterConfigSharedPtr config = nullptr) {
    request_headers_ =
        Http::TestRequestHeaderMapImpl{{":method", "POST"}, {":path", std::string(path)}};
    JsonWithExtBuf doc;
    doc.setJson(nlohmann::json::parse(payload));
    std::vector<AiFilterSharedPtr> filters;
    filters.push_back(std::make_unique<RequestInfoFilter>(
        config != nullptr ? std::move(config) : makeConfig(),
        AiFilterContext{stream_info_, request_headers_, protocol, payload.size(),
                        LLMProtocol::Unspecified, request_binding_}));
    FilterManager manager(std::move(filters));

    absl::Status status;
    bool completed = false;
    // Core hands the request the path and the binding for the filter to read.
    manager.startRequest(
        std::move(doc), &buffer_manager_, *dispatcher_, stream_info_,
        [&status, &completed](absl::Status s) {
          status = std::move(s);
          completed = true;
        },
        /*request_headers=*/nullptr, /*local_reply_fn=*/nullptr, /*always_serialize=*/true,
        protocol, clientPathMatcher(path, request_binding_));
    for (int i = 0; i < 20; ++i) {
      dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
    }
    EXPECT_TRUE(completed);
    EXPECT_TRUE(status.ok()) << status;
    return bridge_.injected_.toString();
  }

  std::optional<envoy::data::ai::v3::RequestInfo>
  published(absl::string_view metadata_namespace = DefaultNamespace) {
    const auto& typed = stream_info_.dynamicMetadata().typed_filter_metadata();
    const auto it = typed.find(std::string(metadata_namespace));
    if (it == typed.end()) {
      return std::nullopt;
    }
    envoy::data::ai::v3::RequestInfo record;
    EXPECT_TRUE(it->second.UnpackTo(&record));
    return record;
  }

  std::optional<std::string> storedModel() {
    const auto* model = stream_info_.filterState()->getDataReadOnly<Router::StringAccessor>(
        FilterStateKeys::ModelRequest);
    return model != nullptr ? std::make_optional(std::string(model->asString())) : std::nullopt;
  }

  uint64_t counterValue(const std::string& name) {
    const auto counter =
        TestUtility::findCounter(stats_store_, "ai_protocol_manager.request_info." + name);
    return counter != nullptr ? counter->value() : 0;
  }

  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  InMemoryExternalBufferFactory factory_;
  FakeBridge bridge_;
  BufferManager buffer_manager_;
  StreamInfo::StreamInfoImpl stream_info_;
  NiceMock<Stats::MockIsolatedStatsStore> stats_store_;
  Http::TestRequestHeaderMapImpl request_headers_;
  HttpFilters::AiProtocolManager::LlmBindingConstSharedPtr request_binding_;
};

// The filter reads the client's path under the route's request binding, so a chain of it alone
// does not leave the binding unused.
TEST_F(RequestInfoFilterTest, AppliesTheRequestBinding) {
  const RequestInfoFilter filter(
      makeConfig(),
      AiFilterContext{stream_info_, request_headers_, LLMProtocol::OpenAiChatCompletions,
                      /*request_payload_bytes=*/0, LLMProtocol::Unspecified, request_binding_});
  EXPECT_TRUE(filter.bindingUse().request);
  EXPECT_FALSE(filter.bindingUse().response);
}

TEST_F(RequestInfoFilterTest, PublishesTypedRecordAndForwardsPayloadUnchanged) {
  const std::string payload =
      R"({"model":"gpt-4o","stream":true,"max_completion_tokens":64,
          "messages":[{"role":"user","content":"hi"}],
          "tools":[{"type":"function","function":{"name":"f"}}]})";
  const std::string replayed = run(payload, LLMProtocol::OpenAiChatCompletions);
  EXPECT_EQ(nlohmann::json::parse(replayed), nlohmann::json::parse(payload));

  const auto record = published();
  ASSERT_TRUE(record.has_value());
  EXPECT_EQ(record->input_llm_protocol(), envoy::type::ai::v3::OPENAI_CHAT_COMPLETIONS);
  EXPECT_EQ(record->model(), "gpt-4o");
  EXPECT_TRUE(record->stream().value());
  EXPECT_EQ(record->max_output_tokens().value(), 64);
  EXPECT_EQ(record->message_count().value(), 1);
  EXPECT_EQ(record->tool_count().value(), 1);
  // Only typed metadata is published: no untyped mirror.
  EXPECT_TRUE(stream_info_.dynamicMetadata().filter_metadata().empty());
  EXPECT_EQ(counterValue("published"), 1);
  EXPECT_EQ(counterValue("partial"), 0);
  EXPECT_EQ(counterValue("duplicate"), 0);
}

TEST_F(RequestInfoFilterTest, StoresModelInFilterState) {
  run(R"({"model":"gpt-4o","messages":[]})", LLMProtocol::OpenAiChatCompletions);
  EXPECT_EQ(storedModel(), "gpt-4o");
  const auto* object =
      stream_info_.filterState()->getDataReadOnlyGeneric(FilterStateKeys::ModelRequest);
  ASSERT_NE(object, nullptr);
  EXPECT_EQ(object->serializeAsString(), "gpt-4o");
}

// The object was set with a wider life span than the filter's, so writing over it would be an
// access violation.
TEST_F(RequestInfoFilterTest, KeepsModelSetAhead) {
  stream_info_.filterState()->setData(FilterStateKeys::ModelRequest,
                                      std::make_shared<Router::StringAccessorImpl>("alias"),
                                      StreamInfo::FilterState::LifeSpan::Request);
  run(R"({"model":"gpt-4o"})", LLMProtocol::OpenAiChatCompletions);
  EXPECT_EQ(storedModel(), "alias");
  EXPECT_EQ(published()->model(), "gpt-4o");
}

TEST_F(RequestInfoFilterTest, NoEstimateUnlessTokenEstimationIsConfigured) {
  run(R"({"model":"gpt-4o"})", LLMProtocol::OpenAiChatCompletions);
  const auto record = published();
  ASSERT_TRUE(record.has_value());
  EXPECT_FALSE(record->has_estimated_input_tokens());
}

TEST_F(RequestInfoFilterTest, EstimatesInputTokensFromPayloadBytes) {
  const std::string payload = R"({"model":"gpt-4o","messages":[{"role":"user","content":"hi"}]})";
  run(payload, LLMProtocol::OpenAiChatCompletions, "/v1/chat/completions",
      makeConfig("", /*tokens_per_byte=*/0.5));
  const auto record = published();
  ASSERT_TRUE(record.has_value());
  EXPECT_EQ(record->estimated_input_tokens().value(), (payload.size() + 1) / 2);
}

TEST_F(RequestInfoFilterTest, PartialTokenRoundsUp) {
  run(R"({"model":"gpt-4o"})", LLMProtocol::OpenAiChatCompletions, "/v1/chat/completions",
      makeConfig("", /*tokens_per_byte=*/0.001));
  const auto record = published();
  ASSERT_TRUE(record.has_value());
  EXPECT_EQ(record->estimated_input_tokens().value(), 1);
}

// The estimate reads no JSON, so it is published where the extractor reads almost nothing.
TEST_F(RequestInfoFilterTest, EstimatePublishedWithoutDeclaredProtocol) {
  const std::string payload = R"({"model":"gpt-4o"})";
  run(payload, LLMProtocol::Unspecified, "/v1/chat/completions",
      makeConfig("", /*tokens_per_byte=*/0.25));
  const auto record = published();
  ASSERT_TRUE(record.has_value());
  EXPECT_EQ(record->input_llm_protocol(), envoy::type::ai::v3::LLM_PROTOCOL_UNSPECIFIED);
  EXPECT_EQ(record->estimated_input_tokens().value(),
            static_cast<uint64_t>((payload.size() + 3) / 4));
}

TEST_F(RequestInfoFilterTest, AbsentAttributesAreLeftUnset) {
  run(R"({"messages":[]})", LLMProtocol::AnthropicMessages, "/v1/messages");
  const auto record = published();
  ASSERT_TRUE(record.has_value());
  EXPECT_EQ(record->input_llm_protocol(), envoy::type::ai::v3::ANTHROPIC_MESSAGES);
  EXPECT_TRUE(record->model().empty());
  EXPECT_FALSE(record->has_stream());
  EXPECT_FALSE(record->has_max_output_tokens());
  EXPECT_EQ(record->message_count().value(), 0);
  EXPECT_FALSE(record->has_tool_count());
  EXPECT_FALSE(storedModel().has_value());
}

TEST_F(RequestInfoFilterTest, FlagsPartialWhenAnAttributeIsUnusable) {
  run(R"({"model":42,"stream":true,"messages":[]})", LLMProtocol::OpenAiChatCompletions);
  const auto record = published();
  ASSERT_TRUE(record.has_value());
  EXPECT_TRUE(record->model().empty());
  EXPECT_TRUE(record->stream().value());
  EXPECT_FALSE(storedModel().has_value());
  EXPECT_EQ(counterValue("published"), 1);
  EXPECT_EQ(counterValue("partial"), 1);
}

TEST_F(RequestInfoFilterTest, ReadsGeminiTargetFromRequestPath) {
  run(R"({"contents":[{"parts":[{"text":"hi"}]}],"generationConfig":{"maxOutputTokens":32}})",
      LLMProtocol::GeminiGenerateContent,
      "/v1beta/models/gemini-2.5-pro:streamGenerateContent?alt=sse");
  const auto record = published();
  ASSERT_TRUE(record.has_value());
  EXPECT_EQ(record->input_llm_protocol(), envoy::type::ai::v3::GEMINI_GENERATE_CONTENT);
  EXPECT_EQ(record->model(), "gemini-2.5-pro");
  EXPECT_TRUE(record->stream().value());
  EXPECT_EQ(record->max_output_tokens().value(), 32);
  EXPECT_EQ(record->message_count().value(), 1);
  EXPECT_EQ(storedModel(), "gemini-2.5-pro");
}

TEST_F(RequestInfoFilterTest, UnspecifiedProtocolPublishesSharedAttributesOnly) {
  run(R"({"model":"m","stream":false,"max_tokens":5,"messages":[{"role":"user","content":"hi"}]})",
      LLMProtocol::Unspecified);
  const auto record = published();
  ASSERT_TRUE(record.has_value());
  EXPECT_EQ(record->input_llm_protocol(), envoy::type::ai::v3::LLM_PROTOCOL_UNSPECIFIED);
  EXPECT_EQ(record->model(), "m");
  EXPECT_FALSE(record->stream().value());
  EXPECT_FALSE(record->has_max_output_tokens());
  EXPECT_FALSE(record->has_message_count());
}

TEST_F(RequestInfoFilterTest, PublishesUnderConfiguredNamespace) {
  run(R"({"model":"m"})", LLMProtocol::OpenAiChatCompletions, "/v1/chat/completions",
      makeConfig("custom.ns"));
  EXPECT_FALSE(published().has_value());
  ASSERT_TRUE(published("custom.ns").has_value());
  EXPECT_EQ(published("custom.ns")->model(), "m");
}

TEST_F(RequestInfoFilterTest, FirstWriterOwnsTheNamespace) {
  envoy::data::ai::v3::RequestInfo existing;
  existing.set_model("first");
  Protobuf::Any existing_any;
  ASSERT_TRUE(existing_any.PackFrom(existing));
  stream_info_.setDynamicTypedMetadata(std::string(DefaultNamespace), existing_any);

  run(R"({"model":"second"})", LLMProtocol::OpenAiChatCompletions);
  EXPECT_EQ(published()->model(), "first");
  EXPECT_EQ(counterValue("published"), 0);
  EXPECT_EQ(counterValue("duplicate"), 1);
}

TEST_F(RequestInfoFilterTest, ReadsModelAndStreamUnderTheRequestBinding) {
  request_binding_ =
      *HttpFilters::AiProtocolManager::LlmBinding::parse("/gw/{model}/{chat|chat-stream}");
  run(R"({"messages":[{"role":"user","content":"hi"}]})", LLMProtocol::OpenAiChatCompletions,
      "/gw/gpt-4o/chat-stream");
  const auto record = published();
  ASSERT_TRUE(record.has_value());
  EXPECT_EQ(record->model(), "gpt-4o");
  EXPECT_TRUE(record->stream().value());
  EXPECT_EQ(storedModel(), "gpt-4o");
}

// Configured extraction.

class RequestInfoExtractionTest : public RequestInfoFilterTest {
public:
  using RuleSpec = std::pair<std::vector<std::string>, std::string>;

  RequestInfoFilterConfigSharedPtr makeExtractionConfig(
      const std::vector<RuleSpec>& rules, const std::string& extraction_ns = "",
      std::function<void(
          envoy::extensions::http::ai_filters::request_info::v3::RequestInfo::ExtractionLimits&)>
          limits = nullptr) {
    envoy::extensions::http::ai_filters::request_info::v3::RequestInfo proto;
    auto& extraction = *proto.mutable_extraction();
    extraction.set_metadata_namespace(extraction_ns);
    for (const auto& [path, key] : rules) {
      auto& rule = *extraction.add_rules();
      for (const std::string& segment : path) {
        rule.add_path(segment);
      }
      rule.set_key(key);
    }
    if (limits != nullptr) {
      limits(*extraction.mutable_limits());
    }
    return std::make_shared<const RequestInfoFilterConfig>(proto, *stats_store_.rootScope());
  }

  std::optional<nlohmann::json> extracted(absl::string_view metadata_namespace = DefaultNamespace) {
    const auto& untyped = stream_info_.dynamicMetadata().filter_metadata();
    const auto it = untyped.find(std::string(metadata_namespace));
    if (it == untyped.end()) {
      return std::nullopt;
    }
    return nlohmann::json::parse(MessageUtil::getJsonStringFromMessageOrError(it->second));
  }
};

const std::string GmrPayload =
    R"({"model":"auto","contents":[{"parts":[{"text":"hi"}]}],
        "settings":[{"cost":"low","quality":"high"}],
        "model_list":["model_a","model_b"]})";

TEST_F(RequestInfoExtractionTest, PublishesConfiguredValuesNextToTypedRecord) {
  const std::string replayed =
      run(GmrPayload, LLMProtocol::Unspecified, "/v1/chat/completions",
          makeExtractionConfig({{{"settings"}, ""}, {{"model_list"}, ""}}));
  EXPECT_EQ(nlohmann::json::parse(replayed), nlohmann::json::parse(GmrPayload));

  ASSERT_TRUE(published().has_value());
  EXPECT_EQ(published()->model(), "auto");
  ASSERT_TRUE(extracted().has_value());
  EXPECT_EQ(*extracted(), nlohmann::json::parse(R"({"settings":[{"cost":"low","quality":"high"}],
                                                     "model_list":["model_a","model_b"]})"));
  EXPECT_EQ(counterValue("published"), 1);
  EXPECT_EQ(counterValue("partial"), 0);
  EXPECT_EQ(counterValue("extraction_dropped"), 0);
  EXPECT_EQ(counterValue("extraction_unusable"), 0);
}

TEST_F(RequestInfoExtractionTest, NothingExtractedWithoutConfiguration) {
  run(GmrPayload, LLMProtocol::Unspecified);
  EXPECT_TRUE(stream_info_.dynamicMetadata().filter_metadata().empty());
}

TEST_F(RequestInfoExtractionTest, NothingWrittenWhenNoRuleMatches) {
  run(R"({"model":"auto"})", LLMProtocol::Unspecified, "/v1/chat/completions",
      makeExtractionConfig({{{"settings"}, ""}}));
  EXPECT_TRUE(stream_info_.dynamicMetadata().filter_metadata().empty());
  EXPECT_EQ(counterValue("partial"), 0);
}

TEST_F(RequestInfoExtractionTest, PublishesUnderConfiguredExtractionNamespace) {
  run(GmrPayload, LLMProtocol::Unspecified, "/v1/chat/completions",
      makeExtractionConfig({{{"model_list"}, "models"}}, "custom.policy"));
  EXPECT_FALSE(extracted().has_value());
  ASSERT_TRUE(extracted("custom.policy").has_value());
  EXPECT_EQ(*extracted("custom.policy"),
            nlohmann::json::parse(R"({"models":["model_a","model_b"]})"));
  // The typed record keeps its own namespace.
  EXPECT_TRUE(published().has_value());
}

TEST_F(RequestInfoExtractionTest, LeavesKeysAnEarlierWriterSet) {
  Protobuf::Struct earlier;
  (*earlier.mutable_fields())["settings"].set_string_value("mine");
  stream_info_.setDynamicMetadata(std::string(DefaultNamespace), earlier);

  run(GmrPayload, LLMProtocol::Unspecified, "/v1/chat/completions",
      makeExtractionConfig({{{"settings"}, ""}, {{"model_list"}, ""}}));
  EXPECT_EQ(*extracted(),
            nlohmann::json::parse(R"({"settings":"mine","model_list":["model_a","model_b"]})"));
}

TEST_F(RequestInfoExtractionTest, DropsOversizedValuesAndCounts) {
  run(GmrPayload, LLMProtocol::Unspecified, "/v1/chat/completions",
      makeExtractionConfig({{{"settings"}, ""}, {{"model_list"}, ""}}, "",
                           [](auto& limits) { limits.mutable_max_value_bytes()->set_value(64); }));
  // settings costs 50 bytes, model_list 38: both fit in 64, only model_list fits in 40.
  EXPECT_EQ(counterValue("extraction_dropped"), 0);

  stream_info_.dynamicMetadata().Clear();
  run(GmrPayload, LLMProtocol::Unspecified, "/v1/chat/completions",
      makeExtractionConfig({{{"settings"}, ""}, {{"model_list"}, ""}}, "",
                           [](auto& limits) { limits.mutable_max_value_bytes()->set_value(40); }));
  EXPECT_EQ(*extracted(), nlohmann::json::parse(R"({"model_list":["model_a","model_b"]})"));
  EXPECT_EQ(counterValue("extraction_dropped"), 1);
  EXPECT_EQ(counterValue("partial"), 1);
}

TEST_F(RequestInfoExtractionTest, UnusableValuesCountSeparately) {
  run(R"({"model":"auto","budget":18446744073709551615,"model_list":["m"]})",
      LLMProtocol::Unspecified, "/v1/chat/completions",
      makeExtractionConfig({{{"budget"}, ""}, {{"model_list"}, ""}}));
  EXPECT_EQ(*extracted(), nlohmann::json::parse(R"({"model_list":["m"]})"));
  EXPECT_EQ(counterValue("extraction_unusable"), 1);
  EXPECT_EQ(counterValue("extraction_dropped"), 0);
  EXPECT_EQ(counterValue("partial"), 1);
}

TEST_F(RequestInfoExtractionTest, SkippedWithTypedRecordWhenNamespaceAlreadyPublished) {
  envoy::data::ai::v3::RequestInfo existing;
  existing.set_model("first");
  Protobuf::Any existing_any;
  ASSERT_TRUE(existing_any.PackFrom(existing));
  stream_info_.setDynamicTypedMetadata(std::string(DefaultNamespace), existing_any);

  run(GmrPayload, LLMProtocol::Unspecified, "/v1/chat/completions",
      makeExtractionConfig({{{"settings"}, ""}}));
  EXPECT_FALSE(extracted().has_value());
  EXPECT_EQ(counterValue("duplicate"), 1);
}

} // namespace
} // namespace RequestInfo
} // namespace AiFilters
} // namespace Extensions
} // namespace Envoy
