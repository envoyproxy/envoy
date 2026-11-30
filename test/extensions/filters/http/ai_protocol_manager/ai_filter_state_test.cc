#include <limits>

#include "envoy/registry/registry.h"
#include "envoy/router/string_accessor.h"
#include "envoy/stream_info/filter_state.h"

#include "source/common/router/string_accessor_impl.h"
#include "source/common/stream_info/filter_state_impl.h"
#include "source/extensions/filters/common/set_filter_state/filter_config.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter_state.h"

#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "absl/types/variant.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {
namespace {

using ::Envoy::StatusHelpers::HasStatus;
using ::Envoy::StatusHelpers::HasStatusCode;
using ::testing::HasSubstr;

class RequestLlmProtocolFactoryTest : public testing::Test {
protected:
  void SetUp() override {
    factory_ = Registry::FactoryRegistry<StreamInfo::FilterState::ObjectFactory>::getFactory(
        FilterStateKeys::LlmProtocolRequest);
    ASSERT_NE(factory_, nullptr);
  }

  LLMProtocol build(absl::string_view name) {
    const auto object = factory_->createFromBytes(name);
    EXPECT_NE(object, nullptr) << name;
    const auto* typed = dynamic_cast<const RequestLlmProtocol*>(object.get());
    EXPECT_NE(typed, nullptr);
    return typed != nullptr ? typed->protocol() : LLMProtocol::Unspecified;
  }

  const StreamInfo::FilterState::ObjectFactory* factory_{nullptr};
};

TEST(RequestLlmProtocolTest, SerializesAsEnumValueName) {
  EXPECT_EQ(RequestLlmProtocol(LLMProtocol::GeminiGenerateContent).serializeAsString(),
            "GEMINI_GENERATE_CONTENT");
  EXPECT_EQ(RequestLlmProtocol(LLMProtocol::Unspecified).serializeAsString(),
            "LLM_PROTOCOL_UNSPECIFIED");
}

TEST(RequestLlmProtocolTest, ExposesLlmProtocolField) {
  const RequestLlmProtocol object(LLMProtocol::OpenAiChatCompletions);
  EXPECT_TRUE(object.hasFieldSupport());
  EXPECT_EQ(absl::get<absl::string_view>(object.getField("llm_protocol")),
            "OPENAI_CHAT_COMPLETIONS");
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(object.getField("model")));
}

TEST_F(RequestLlmProtocolFactoryTest, BuildsFromEnumValueName) {
  EXPECT_EQ(build("OPENAI_RESPONSES"), LLMProtocol::OpenAiResponses);
  EXPECT_EQ(build("ANTHROPIC_MESSAGES"), LLMProtocol::AnthropicMessages);
  EXPECT_EQ(build("LLM_PROTOCOL_UNSPECIFIED"), LLMProtocol::Unspecified);
}

TEST_F(RequestLlmProtocolFactoryTest, RejectsUnknownName) {
  EXPECT_EQ(factory_->createFromBytes("openai_chat_completions"), nullptr);
  EXPECT_EQ(factory_->createFromBytes("NOT_AN_API"), nullptr);
  EXPECT_EQ(factory_->createFromBytes(""), nullptr);
}

TEST(RequestLlmProtocolTest, ReadsBackFromFilterState) {
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(RequestLlmProtocol::fromFilterState(filter_state), LLMProtocol::Unspecified);

  filter_state.setData(FilterStateKeys::LlmProtocolRequest,
                       std::make_shared<RequestLlmProtocol>(LLMProtocol::AnthropicMessages),
                       StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(RequestLlmProtocol::fromFilterState(filter_state), LLMProtocol::AnthropicMessages);
}

TEST(RequestModelFactoryTest, BuildsStringAccessorFromModelName) {
  const auto* factory =
      Registry::FactoryRegistry<StreamInfo::FilterState::ObjectFactory>::getFactory(
          FilterStateKeys::ModelRequest);
  ASSERT_NE(factory, nullptr);
  const auto object = factory->createFromBytes("gpt-4o-mini");
  const auto* model = dynamic_cast<const Router::StringAccessor*>(object.get());
  ASSERT_NE(model, nullptr);
  EXPECT_EQ(model->asString(), "gpt-4o-mini");
  EXPECT_EQ(object->serializeAsString(), "gpt-4o-mini");
}

TEST(RequestModelFactoryTest, RejectsEmptyModel) {
  const auto* factory =
      Registry::FactoryRegistry<StreamInfo::FilterState::ObjectFactory>::getFactory(
          FilterStateKeys::ModelRequest);
  ASSERT_NE(factory, nullptr);
  EXPECT_EQ(factory->createFromBytes(""), nullptr);
}

TEST(ResponseLlmProtocolTest, FactoryBuildsFromEnumValueNameAndRejectsUnknown) {
  const auto* factory =
      Registry::FactoryRegistry<StreamInfo::FilterState::ObjectFactory>::getFactory(
          FilterStateKeys::LlmProtocolResponse);
  ASSERT_NE(factory, nullptr);
  const auto object = factory->createFromBytes("GEMINI_GENERATE_CONTENT");
  ASSERT_NE(object, nullptr);
  const auto* typed = dynamic_cast<const ResponseLlmProtocol*>(object.get());
  ASSERT_NE(typed, nullptr);
  EXPECT_EQ(typed->protocol(), LLMProtocol::GeminiGenerateContent);
  EXPECT_EQ(object->serializeAsString(), "GEMINI_GENERATE_CONTENT");
  EXPECT_EQ(factory->createFromBytes("NOT_AN_API"), nullptr);
}

// The request and response keys are read independently: setting one leaves the other unset.
TEST(ResponseLlmProtocolTest, ReadsItsOwnKeyOnly) {
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(ResponseLlmProtocol::fromFilterState(filter_state), LLMProtocol::Unspecified);

  filter_state.setData(FilterStateKeys::LlmProtocolResponse,
                       std::make_shared<ResponseLlmProtocol>(LLMProtocol::AnthropicMessages),
                       StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(ResponseLlmProtocol::fromFilterState(filter_state), LLMProtocol::AnthropicMessages);
  EXPECT_EQ(RequestLlmProtocol::fromFilterState(filter_state), LLMProtocol::Unspecified);
}

// The backend API in effect: filter state when set, else whatever the route declared.
TEST(ResponseLlmProtocolTest, ResolvesFilterStateOverTheRoute) {
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(ResponseLlmProtocol::resolve(filter_state, LLMProtocol::GeminiGenerateContent),
            LLMProtocol::GeminiGenerateContent);
  EXPECT_EQ(ResponseLlmProtocol::resolve(filter_state, LLMProtocol::Unspecified),
            LLMProtocol::Unspecified);

  filter_state.setData(FilterStateKeys::LlmProtocolResponse,
                       std::make_shared<ResponseLlmProtocol>(LLMProtocol::AnthropicMessages),
                       StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(ResponseLlmProtocol::resolve(filter_state, LLMProtocol::GeminiGenerateContent),
            LLMProtocol::AnthropicMessages);
}

class StringKeyFactoryTest : public testing::TestWithParam<absl::string_view> {};

INSTANTIATE_TEST_SUITE_P(StringKeys, StringKeyFactoryTest,
                         testing::Values(FilterStateKeys::ModelResolved));

TEST_P(StringKeyFactoryTest, BuildsStringAccessorAndRejectsEmpty) {
  const auto* factory =
      Registry::FactoryRegistry<StreamInfo::FilterState::ObjectFactory>::getFactory(GetParam());
  ASSERT_NE(factory, nullptr) << GetParam();
  const auto object = factory->createFromBytes("/v1beta/models/{model}:{method}");
  const auto* value = dynamic_cast<const Router::StringAccessor*>(object.get());
  ASSERT_NE(value, nullptr);
  EXPECT_EQ(value->asString(), "/v1beta/models/{model}:{method}");
  EXPECT_EQ(factory->createFromBytes(""), nullptr);
}

class BindingFactoryTest : public testing::TestWithParam<absl::string_view> {
protected:
  std::unique_ptr<StreamInfo::FilterState::Object> build(absl::string_view value) {
    const auto* factory =
        Registry::FactoryRegistry<StreamInfo::FilterState::ObjectFactory>::getFactory(GetParam());
    EXPECT_NE(factory, nullptr) << GetParam();
    return factory != nullptr ? factory->createFromBytes(value) : nullptr;
  }
};

INSTANTIATE_TEST_SUITE_P(BindingKeys, BindingFactoryTest,
                         testing::Values(FilterStateKeys::BindingRequest,
                                         FilterStateKeys::BindingResponse));

TEST_P(BindingFactoryTest, BuildsFromAPatternOrJson) {
  constexpr absl::string_view pattern = "/gateway/{model}/{chat|chat-stream}";
  std::unique_ptr<StreamInfo::FilterState::Object> object = build(pattern);
  const auto* binding = dynamic_cast<const LlmBindingObject*>(object.get());
  ASSERT_NE(binding, nullptr);
  ASSERT_TRUE(binding->binding().ok()) << binding->binding().status();
  ASSERT_NE(*binding->binding(), nullptr);
  EXPECT_EQ((*binding->binding())->pattern()->source(), pattern);
  EXPECT_TRUE((*binding->binding())->mutations().empty());
  EXPECT_EQ(binding->asString(), pattern);
  EXPECT_EQ(object->serializeAsString(), pattern);

  // The value is kept as written, mutations and all.
  constexpr absl::string_view json =
      R"({"uri_pattern": "/v1/models/{model}:rawPredict", "body_mutations": [{"remove": "model"},)"
      R"( {"append": {"record": {"key": "anthropic_version", "value": "v"}, "action": "ADD_IF_ABSENT"}}]})";
  object = build(json);
  binding = dynamic_cast<const LlmBindingObject*>(object.get());
  ASSERT_NE(binding, nullptr);
  ASSERT_TRUE(binding->binding().ok()) << binding->binding().status();
  ASSERT_EQ((*binding->binding())->mutations().size(), 2);
  EXPECT_TRUE((*binding->binding())->removesModel());
  EXPECT_EQ(binding->asString(), json);
  EXPECT_EQ(object->serializeAsString(), json);

  // A header mutation is a binding too.
  constexpr absl::string_view header_json =
      R"({"header_mutations": [{"append": {"header": {"key": "anthropic-version",)"
      R"( "value": "2023-06-01"}, "append_action": "ADD_IF_ABSENT"}}]})";
  object = build(header_json);
  binding = dynamic_cast<const LlmBindingObject*>(object.get());
  ASSERT_NE(binding, nullptr);
  ASSERT_TRUE(binding->binding().ok()) << binding->binding().status();
  ASSERT_EQ((*binding->binding())->mutations().size(), 1);
  EXPECT_TRUE((*binding->binding())->mutations()[0].isHeader());
  EXPECT_EQ((*binding->binding())->mutations()[0].header, "anthropic-version");
  EXPECT_EQ(binding->asString(), header_json);
}

// Only an empty value leaves the key unset. Any other value sets it, so one that does not parse
// fails the request where it is read instead of being dropped silently.
TEST_P(BindingFactoryTest, KeepsTheErrorOfAValueThatDoesNotParse) {
  EXPECT_EQ(build(""), nullptr);
  for (
      absl::string_view value :
      {"gateway/{model}", "/v1/{model", R"({"uri_pattern": 1})", R"({"unknown": true})",
       R"({"header_mutations": [{}]})",
       R"({"header_mutations": [{"append": {"header": {"key": "X-A", "value": "b"}, "append_action": "OVERWRITE_IF_EXISTS_OR_ADD"}}]})",
       R"({"header_mutations": [{"append": {"header": {"key": "host", "value": "b"}, "append_action": "OVERWRITE_IF_EXISTS_OR_ADD"}}]})",
       R"({"header_mutations": [{"append": {"header": {"key": "x-a", "value": 1}}}]})"}) {
    std::unique_ptr<StreamInfo::FilterState::Object> object = build(value);
    const auto* binding = dynamic_cast<const LlmBindingObject*>(object.get());
    ASSERT_NE(binding, nullptr) << value;
    EXPECT_EQ(binding->binding().status().code(), absl::StatusCode::kInvalidArgument) << value;
    EXPECT_EQ(binding->asString(), value);
  }
}

// `set_filter_state` builds each binding key's object through its factory, so the key holds a
// typed binding, even one whose value is composed per request.
class SetFilterStateBindingTest : public testing::Test {
public:
  void set(absl::string_view key, absl::string_view value) {
    Protobuf::RepeatedPtrField<Filters::Common::SetFilterState::FilterStateValueProto> values;
    Filters::Common::SetFilterState::FilterStateValueProto& proto = *values.Add();
    proto.set_object_key(std::string(key));
    proto.mutable_format_string()->mutable_text_format_source()->set_inline_string(
        std::string(value));
    Filters::Common::SetFilterState::Config(values, StreamInfo::FilterState::LifeSpan::FilterChain,
                                            context_)
        .updateFilterState({&headers_}, info_);
  }

  absl::StatusOr<LlmBindingConstSharedPtr> read(absl::string_view key) {
    EXPECT_NE(info_.filterState()->getDataReadOnly<LlmBindingObject>(key), nullptr) << key;
    return LlmBindingObject::fromFilterState(*info_.filterState(), key);
  }

  testing::NiceMock<Server::Configuration::MockGenericFactoryContext> context_;
  Http::TestRequestHeaderMapImpl headers_{{"x-project", "acme"}};
  testing::NiceMock<StreamInfo::MockStreamInfo> info_;
};

TEST_F(SetFilterStateBindingTest, BuildsATypedBindingFromEitherForm) {
  set(FilterStateKeys::BindingResponse,
      "/v1/projects/%REQ(x-project)%/locations/us-east5/publishers/google/models/"
      "{model}:{generateContent|streamGenerateContent?alt=sse}");
  absl::StatusOr<LlmBindingConstSharedPtr> binding = read(FilterStateKeys::BindingResponse);
  ASSERT_TRUE(binding.ok()) << binding.status();
  EXPECT_EQ((*binding)->pattern()->source(),
            "/v1/projects/acme/locations/us-east5/publishers/google/models/"
            "{model}:{generateContent|streamGenerateContent?alt=sse}");

  set(FilterStateKeys::BindingRequest,
      R"({"body_mutations": [{"append": {"record": {"key": "anthropic_version", "value": "vertex-2023-10-16"}, "action": "OVERWRITE_IF_EXISTS_OR_ADD"}}]})");
  binding = read(FilterStateKeys::BindingRequest);
  ASSERT_TRUE(binding.ok()) << binding.status();
  EXPECT_FALSE((*binding)->pattern().has_value());
  ASSERT_EQ((*binding)->mutations().size(), 1);
  EXPECT_EQ((*binding)->mutations()[0].body_field, "anthropic_version");
}

// A value that does not parse still sets the key, so the request fails where it is read.
TEST_F(SetFilterStateBindingTest, KeepsTheErrorOfAValueThatDoesNotParse) {
  set(FilterStateKeys::BindingResponse, "/v1/{model");
  EXPECT_THAT(read(FilterStateKeys::BindingResponse),
              HasStatusCode(absl::StatusCode::kInvalidArgument));
}

TEST(LlmBindingObjectTest, ReadsOnlyWhatTheKeysFactoryBuilds) {
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::FilterChain);
  absl::StatusOr<LlmBindingConstSharedPtr> binding =
      LlmBindingObject::fromFilterState(filter_state, FilterStateKeys::BindingResponse);
  ASSERT_TRUE(binding.ok());
  EXPECT_EQ(*binding, nullptr);

  // A plain string, as a writer that skips the key's factory leaves one, is not a binding.
  filter_state.setData(FilterStateKeys::BindingResponse,
                       std::make_shared<Router::StringAccessorImpl>("/v1beta/models/{model}"),
                       StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_THAT(LlmBindingObject::fromFilterState(filter_state, FilterStateKeys::BindingResponse),
              HasStatus(absl::StatusCode::kInvalidArgument, HasSubstr("object factory")));

  // The binding of the object as set, or its error.
  auto set = std::make_shared<LlmBindingObject>("/v1/messages");
  filter_state.setData(FilterStateKeys::BindingRequest, set,
                       StreamInfo::FilterState::LifeSpan::FilterChain);
  binding = LlmBindingObject::fromFilterState(filter_state, FilterStateKeys::BindingRequest);
  ASSERT_TRUE(binding.ok());
  EXPECT_EQ(*binding, *set->binding());

  // A pre-parsed binding passed directly via LlmBindingConstSharedPtr.
  auto preparsed = std::make_shared<LlmBindingObject>(*set->binding());
  EXPECT_TRUE(preparsed->binding().ok());
  EXPECT_EQ(*preparsed->binding(), *set->binding());
  EXPECT_TRUE(preparsed->asString().empty());
  EXPECT_FALSE(preparsed->serializeAsString().has_value());
  filter_state.setData(FilterStateKeys::BindingResponse, preparsed,
                       StreamInfo::FilterState::LifeSpan::FilterChain);
  binding = LlmBindingObject::fromFilterState(filter_state, FilterStateKeys::BindingResponse);
  ASSERT_TRUE(binding.ok());
  EXPECT_EQ(*binding, *set->binding());

  filter_state.setData(FilterStateKeys::BindingRequest,
                       std::make_shared<LlmBindingObject>("/v1/{model"),
                       StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_FALSE(
      LlmBindingObject::fromFilterState(filter_state, FilterStateKeys::BindingRequest).ok());

  // Any other object is not a binding.
  filter_state.setData(FilterStateKeys::LlmProtocolRequest,
                       std::make_shared<RequestLlmProtocol>(LLMProtocol::AnthropicMessages),
                       StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_FALSE(
      LlmBindingObject::fromFilterState(filter_state, FilterStateKeys::LlmProtocolRequest).ok());
}

// Field access reads what a request leg read from the client's path.
TEST(LlmBindingReadObjectTest, ExposesTheReadByVariableName) {
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(LlmBindingReadObject::fromFilterState(filter_state), nullptr);

  auto object = std::make_shared<LlmBindingReadObject>(
      LlmBindingRead{nullptr, "claude-sonnet-4-5", {{"version", "v1"}, {"project", "acme"}}, {}});
  EXPECT_TRUE(object->hasFieldSupport());
  EXPECT_EQ(absl::get<absl::string_view>(object->getField("model")), "claude-sonnet-4-5");
  EXPECT_EQ(absl::get<absl::string_view>(object->getField("project")), "acme");
  EXPECT_EQ(absl::get<absl::string_view>(object->getField("version")), "v1");
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(object->getField("location")));

  filter_state.setData(FilterStateKeys::BindingRead, object,
                       StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(LlmBindingReadObject::fromFilterState(filter_state), &object->read());

  const LlmBindingReadObject no_model(LlmBindingRead{});
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(no_model.getField("model")));
}

TEST(StringFromFilterStateTest, ReadsStringAccessorAtKey) {
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_FALSE(stringFromFilterState(filter_state, FilterStateKeys::ModelResolved).has_value());

  const auto* factory =
      Registry::FactoryRegistry<StreamInfo::FilterState::ObjectFactory>::getFactory(
          FilterStateKeys::ModelResolved);
  ASSERT_NE(factory, nullptr);
  filter_state.setData(FilterStateKeys::ModelResolved,
                       std::shared_ptr<StreamInfo::FilterState::Object>(
                           factory->createFromBytes("claude-sonnet-4-5")),
                       StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(stringFromFilterState(filter_state, FilterStateKeys::ModelResolved),
            "claude-sonnet-4-5");
  // A non-string object at the key does not read as a string.
  filter_state.setData(FilterStateKeys::LlmProtocolResponse,
                       std::make_shared<ResponseLlmProtocol>(LLMProtocol::AnthropicMessages),
                       StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_FALSE(
      stringFromFilterState(filter_state, FilterStateKeys::LlmProtocolResponse).has_value());
}

TEST(TokenUsageFilterStateObjectTest, ExposesAllFieldsAndHandlesAbsentOrOverflow) {
  TokenUsage usage;
  usage.input_tokens = 100;
  usage.output_tokens = 50;
  usage.total_tokens = 150;
  usage.cached_input_tokens = 20;
  usage.cache_creation_input_tokens = 10;
  usage.tool_use_input_tokens = 5;
  usage.reasoning_tokens = 12;
  usage.provider_total_tokens = 155;
  usage.model = "claude-sonnet-4-5";
  usage.llm_protocol = LLMProtocol::AnthropicMessages;

  const TokenUsageFilterStateObject obj(usage);
  EXPECT_TRUE(obj.hasFieldSupport());
  EXPECT_EQ(absl::get<int64_t>(obj.getField("input_tokens")), 100);
  EXPECT_EQ(absl::get<int64_t>(obj.getField("output_tokens")), 50);
  EXPECT_EQ(absl::get<int64_t>(obj.getField("total_tokens")), 150);
  EXPECT_EQ(absl::get<int64_t>(obj.getField("cached_input_tokens")), 20);
  EXPECT_EQ(absl::get<int64_t>(obj.getField("cache_creation_input_tokens")), 10);
  EXPECT_EQ(absl::get<int64_t>(obj.getField("tool_use_input_tokens")), 5);
  EXPECT_EQ(absl::get<int64_t>(obj.getField("reasoning_tokens")), 12);
  EXPECT_EQ(absl::get<int64_t>(obj.getField("provider_total_tokens")), 155);
  EXPECT_EQ(absl::get<absl::string_view>(obj.getField("model")), "claude-sonnet-4-5");
  EXPECT_EQ(absl::get<absl::string_view>(obj.getField("llm_protocol")), "ANTHROPIC_MESSAGES");
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(obj.getField("unknown")));

  TokenUsage empty_or_overflow;
  empty_or_overflow.input_tokens = std::numeric_limits<uint64_t>::max();
  const TokenUsageFilterStateObject empty_obj(empty_or_overflow);
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(empty_obj.getField("input_tokens")));
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(empty_obj.getField("total_tokens")));
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(empty_obj.getField("model")));
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(empty_obj.getField("llm_protocol")));
}

TEST(RequestInfoFilterStateObjectTest, ExposesFieldsAndHandlesAbsent) {
  AiRequestInfo info;
  info.input_llm_protocol = LLMProtocol::OpenAiChatCompletions;
  info.model = "gpt-4o";
  info.max_output_tokens = 1024;
  info.estimated_input_tokens = 256;

  const RequestInfoFilterStateObject obj(info);
  EXPECT_TRUE(obj.hasFieldSupport());
  EXPECT_EQ(absl::get<int64_t>(obj.getField("estimated_input_tokens")), 256);
  EXPECT_EQ(absl::get<int64_t>(obj.getField("max_output_tokens")), 1024);
  EXPECT_EQ(absl::get<absl::string_view>(obj.getField("model")), "gpt-4o");
  EXPECT_EQ(absl::get<absl::string_view>(obj.getField("input_llm_protocol")),
            "OPENAI_CHAT_COMPLETIONS");
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(obj.getField("unknown")));

  const RequestInfoFilterStateObject empty_obj(AiRequestInfo{});
  EXPECT_TRUE(
      absl::holds_alternative<absl::monostate>(empty_obj.getField("estimated_input_tokens")));
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(empty_obj.getField("max_output_tokens")));
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(empty_obj.getField("model")));
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(empty_obj.getField("input_llm_protocol")));
}

TEST(ResolvedTargetFactoryTest, CreateFromBytes) {
  const auto* factory =
      Registry::FactoryRegistry<StreamInfo::FilterState::ObjectFactory>::getFactory(
          FilterStateKeys::TargetResolved);
  ASSERT_NE(factory, nullptr);
  EXPECT_EQ(factory->createFromBytes(""), nullptr);
  auto obj = factory->createFromBytes("val");
  ASSERT_NE(obj, nullptr);
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::FilterChain);
  filter_state.setData(FilterStateKeys::TargetResolved,
                       std::shared_ptr<StreamInfo::FilterState::Object>(std::move(obj)),
                       StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(stringFromFilterState(filter_state, FilterStateKeys::TargetResolved), "val");
}

} // namespace
} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
