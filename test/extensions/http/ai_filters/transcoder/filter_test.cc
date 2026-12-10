#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "envoy/extensions/http/ai_filters/transcoder/v3/transcoder.pb.h"
#include "envoy/registry/registry.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter_state.h"
#include "source/extensions/filters/http/ai_protocol_manager/api_bindings.h"
#include "source/extensions/filters/http/ai_protocol_manager/buffer_manager.h"
#include "source/extensions/filters/http/ai_protocol_manager/external_buffer_impl.h"
#include "source/extensions/filters/http/ai_protocol_manager/filter_manager.h"
#include "source/extensions/filters/http/ai_protocol_manager/flattening_json_codec.h"
#include "source/extensions/filters/http/ai_protocol_manager/json_with_ext_buf.h"
#include "source/extensions/filters/http/ai_protocol_manager/transcoding_engine.h"
#include "source/extensions/http/ai_filters/transcoder/filter.h"

#include "test/extensions/filters/http/ai_protocol_manager/fake_bridge.h"
#include "test/mocks/stats/mocks.h"
#include "test/test_common/environment.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/utility.h"

#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include "gtest/gtest.h"
#include "nlohmann/json.hpp"

using testing::NiceMock;

namespace Envoy {
namespace Extensions {
namespace AiFilters {
namespace Transcoder {
namespace {

using HttpFilters::AiProtocolManager::AiFilter;
using HttpFilters::AiProtocolManager::AiFilterContext;
using HttpFilters::AiProtocolManager::AiFilterSharedPtr;
using HttpFilters::AiProtocolManager::AiRequest;
using HttpFilters::AiProtocolManager::AiRequestPropagator;
using HttpFilters::AiProtocolManager::AiRequestPtr;
using HttpFilters::AiProtocolManager::AiRequestReceiver;
using HttpFilters::AiProtocolManager::AiResponseStreamPropagator;
using HttpFilters::AiProtocolManager::AiResponseStreamReceiver;
using HttpFilters::AiProtocolManager::BufferManager;
using HttpFilters::AiProtocolManager::clientPathMatcher;
using HttpFilters::AiProtocolManager::FakeBridge;
using HttpFilters::AiProtocolManager::FieldPathSegment;
using HttpFilters::AiProtocolManager::FilterManager;
using HttpFilters::AiProtocolManager::FlatteningJsonDecoder;
using HttpFilters::AiProtocolManager::FlattenJsonField;
using HttpFilters::AiProtocolManager::InMemoryExternalBufferFactory;
using HttpFilters::AiProtocolManager::JsonWithExtBuf;
using HttpFilters::AiProtocolManager::LlmBinding;
using HttpFilters::AiProtocolManager::LlmBindingConstSharedPtr;
using HttpFilters::AiProtocolManager::LlmBindingObject;
using HttpFilters::AiProtocolManager::LlmBindingRead;
using HttpFilters::AiProtocolManager::LlmBindingReadObject;
using HttpFilters::AiProtocolManager::LLMProtocol;
using HttpFilters::AiProtocolManager::LocalReplier;
using HttpFilters::AiProtocolManager::ResponseLlmProtocol;
using HttpFilters::AiProtocolManager::SseStreamPropagator;
using HttpFilters::AiProtocolManager::SseStreamReceiver;
using HttpFilters::AiProtocolManager::TranscodingEngine;
namespace FilterStateKeys = HttpFilters::AiProtocolManager::FilterStateKeys;
using TranscoderProto = envoy::extensions::http::ai_filters::transcoder::v3::Transcoder;

// Intermediate AI filter that sits between `TO_IR` and `FROM_IR` and verifies that the payload
// passing through the middle of the filter chain is in canonical IR (OpenAI Chat Completions).
class IrInspectingAiFilter : public AiFilter {
public:
  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                       AiRequestPropagator propagate_request,
                                       LocalReplier) override {
    ASSIGN_OR_CO_RETURN(AiRequestPtr request, co_await std::move(receive_request)());
    observed_decode_ir_ = request->json();
    // Mutate the canonical IR temperature so the downstream FROM_IR filter translates it into
    // the target dialect's schema.
    request->json()["temperature"] = 0.5;
    co_return co_await std::move(propagate_request)(std::move(request));
  }

  Coroutine::Task<absl::Status> encodeSSE(SseStreamReceiver receive_frame,
                                          SseStreamPropagator propagate_frame) override {
    while (true) {
      ASSIGN_OR_CO_RETURN(auto frame, co_await receive_frame());
      if (!frame.has_value()) {
        co_return absl::OkStatus();
      }
      if ((*frame)->is_json()) {
        observed_encode_ir_ = (*frame)->json().json();
      }
      CO_RETURN_IF_ERROR(co_await propagate_frame(std::move(*frame)));
    }
  }

  Coroutine::Task<absl::Status> encodeUnary(AiResponseStreamReceiver receive_batch,
                                            AiResponseStreamPropagator propagate_batch) override {
    while (true) {
      ASSIGN_OR_CO_RETURN(std::vector<FlattenJsonField> batch, co_await receive_batch());
      if (batch.empty()) {
        break;
      }
      seen_unary_batches_++;
      CO_RETURN_IF_ERROR(co_await propagate_batch(std::move(batch)));
    }
    co_return absl::OkStatus();
  }

  nlohmann::json observed_decode_ir_;
  nlohmann::json observed_encode_ir_;
  size_t seen_unary_batches_{0};
};

// AI filter that consumes the whole unary response and propagates none of it, so the filter
// after it in the response chain sees the response end before any field arrives.
class DrainingAiFilter : public AiFilter {
public:
  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                       AiRequestPropagator propagate_request,
                                       LocalReplier) override {
    ASSIGN_OR_CO_RETURN(AiRequestPtr request, co_await std::move(receive_request)());
    co_return co_await std::move(propagate_request)(std::move(request));
  }

  Coroutine::Task<absl::Status> encodeUnary(AiResponseStreamReceiver receive_batch,
                                            AiResponseStreamPropagator) override {
    while (true) {
      ASSIGN_OR_CO_RETURN(std::vector<FlattenJsonField> batch, co_await receive_batch());
      if (batch.empty()) {
        co_return absl::OkStatus();
      }
    }
  }
};

class TranscoderFilterTest : public testing::Test {
public:
  TranscoderFilterTest()
      : api_(Api::createApiForTest()), dispatcher_(api_->allocateDispatcher("test")),
        bridge_(*dispatcher_), buffer_manager_(BufferManager::Config{}, factory_, bridge_),
        connection_filter_state_(std::make_shared<StreamInfo::FilterStateImpl>(
            StreamInfo::FilterState::LifeSpan::Connection)),
        stream_info_(api_->timeSource(), nullptr, StreamInfo::FilterState::LifeSpan::FilterChain,
                     connection_filter_state_) {}

  ~TranscoderFilterTest() override { buffer_manager_.onDestroy(); }

  TranscoderFilterConfigSharedPtr makeConfig(
      TranscoderProto::Direction request_handling,
      TranscoderProto::Direction response_handling = TranscoderProto::DIRECTION_UNSPECIFIED) {
    TranscoderProto proto;
    proto.set_request_handling(request_handling);
    proto.set_response_handling(response_handling);
    absl::StatusOr<TranscodingEngine> engine = TranscodingEngine::createDefault();
    EXPECT_TRUE(engine.ok()) << engine.status();
    return std::make_shared<const TranscoderFilterConfig>(proto, std::move(*engine),
                                                          *stats_store_.rootScope());
  }

  // What the AI Protocol Manager hands each filter of the stream: the client's dialect, as the
  // route's request protocol, and the backend's, as its response protocol (`target_protocol_`).
  AiFilterContext makeContext(LLMProtocol source_protocol) {
    return AiFilterContext{.stream_info = stream_info_,
                           .request_headers = request_headers_,
                           .request_protocol = source_protocol,
                           .response_protocol = target_protocol_,
                           .request_binding = request_binding_,
                           .response_binding = route_response_binding_};
  }

  void runDecodeChain(std::vector<AiFilterSharedPtr> filters, const std::string& payload) {
    FilterManager manager(std::move(filters));
    runDecodeChain(manager, payload);
  }

  // Runs `payload` through `manager`'s request chain.
  void runDecodeChain(FilterManager& manager, const std::string& payload) {
    JsonWithExtBuf doc;
    doc.setJson(nlohmann::json::parse(payload));

    manager.startRequest(
        std::move(doc), &buffer_manager_, *dispatcher_, stream_info_,
        [this](absl::Status s) {
          status_ = std::move(s);
          completed_ = true;
        },
        /*request_headers=*/nullptr,
        [this](Http::Code code, std::string details) {
          local_reply_code_ = code;
          local_reply_details_ = std::move(details);
        },
        /*always_serialize=*/true, request_protocol_, binding_matcher_);
    for (int i = 0; i < 20; ++i) {
      dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
    }
    EXPECT_TRUE(completed_);
  }

  void runSingleDecode(TranscoderProto::Direction request_handling, LLMProtocol source_protocol,
                       const std::string& payload,
                       absl::string_view path = "/v1/chat/completions") {
    request_headers_ =
        Http::TestRequestHeaderMapImpl{{":method", "POST"}, {":path", std::string(path)}};
    std::vector<AiFilterSharedPtr> filters;
    filters.push_back(std::make_shared<TranscoderFilter>(makeConfig(request_handling),
                                                         makeContext(source_protocol)));
    runDecodeChain(std::move(filters), payload);
  }

  nlohmann::json forwarded() { return nlohmann::json::parse(bridge_.injected_.toString()); }

  // Runs `body`, a unary response or an SSE stream, through `filters`' response chain and returns
  // what reaches the client.
  std::string runResponse(std::vector<AiFilterSharedPtr> filters, const std::string& body,
                          bool sse) {
    FilterManager manager(std::move(filters));
    return runResponse(manager, body, sse);
  }

  std::string runResponse(FilterManager& manager, const std::string& body, bool sse) {
    FakeBridge bridge(*dispatcher_);
    BufferManager out(BufferManager::Config{}, factory_, bridge);
    absl::Status status;
    bool done = false;
    const auto on_done = [&](absl::Status s) {
      status = std::move(s);
      done = true;
    };
    if (sse) {
      manager.startSseResponse(factory_, bridge, out, on_done);
    } else {
      manager.startUnaryResponse(factory_, bridge, out, on_done);
    }
    Buffer::OwnedImpl data(body);
    manager.onResponseData(data, /*end_stream=*/true);
    for (int i = 0; i < 20; ++i) {
      dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
    }
    EXPECT_TRUE(done);
    EXPECT_TRUE(status.ok()) << status;
    const std::string wire = bridge.injected_.toString();
    out.onDestroy();
    return wire;
  }

  uint64_t counterValue(const std::string& name) {
    const auto counter =
        TestUtility::findCounter(stats_store_, "ai_protocol_manager.transcoder." + name);
    return counter != nullptr ? counter->value() : 0;
  }

  // Leaves a string instruction at `key` in the stream's filter state, as a filter ahead of the
  // transcoder (a model router, `set_filter_state`, an ext_proc callout) would.
  void setInstruction(absl::string_view key, absl::string_view value) {
    stream_info_.filterState()->setData(key, std::make_shared<Router::StringAccessorImpl>(value),
                                        StreamInfo::FilterState::LifeSpan::FilterChain);
  }
  // Leaves the object the key's factory builds from `value`, as `set_filter_state` does.
  void setBinding(absl::string_view key, absl::string_view value) {
    const auto* factory =
        Registry::FactoryRegistry<StreamInfo::FilterState::ObjectFactory>::getFactory(key);
    ASSERT_NE(factory, nullptr);
    stream_info_.filterState()->setData(key, factory->createFromBytes(value),
                                        StreamInfo::FilterState::LifeSpan::FilterChain);
  }
  void setResponseProtocolInstruction(LLMProtocol protocol) {
    stream_info_.filterState()->setData(FilterStateKeys::LlmProtocolResponse,
                                        std::make_shared<ResponseLlmProtocol>(protocol),
                                        StreamInfo::FilterState::LifeSpan::FilterChain);
  }

  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  InMemoryExternalBufferFactory factory_;
  FakeBridge bridge_;
  BufferManager buffer_manager_;
  // The downstream connection's filter state, which every stream on the connection shares.
  StreamInfo::FilterStateSharedPtr connection_filter_state_;
  StreamInfo::StreamInfoImpl stream_info_;
  NiceMock<Stats::MockIsolatedStatsStore> stats_store_;
  Http::TestRequestHeaderMapImpl request_headers_;
  // The backend's dialect, as the route declares it for the filters `makeContext()` builds.
  LLMProtocol target_protocol_{LLMProtocol::Unspecified};
  // The resolved client binding and the route's backend binding for `makeContext()`.
  LlmBindingConstSharedPtr request_binding_;
  LlmBindingConstSharedPtr route_response_binding_;
  // What the request itself carries: its protocol and its matcher for the client path. Unset by
  // default, so a filter reads the path itself unless a test sets both.
  LLMProtocol request_protocol_{LLMProtocol::Unspecified};
  AiRequest::BindingMatcher binding_matcher_;

  absl::Status status_;
  bool completed_{false};
  Http::Code local_reply_code_{Http::Code::OK};
  std::string local_reply_details_;
};

// A Gemini client through both legs keeps its model and streaming mode.
TEST_F(TranscoderFilterTest, GeminiStreamingRequestRoundTripsThroughBothLegs) {
  target_protocol_ = LLMProtocol::GeminiGenerateContent;
  request_headers_ = Http::TestRequestHeaderMapImpl{
      {":method", "POST"}, {":path", "/v1beta/models/gemini-2.5-flash:streamGenerateContent"}};

  const AiFilterContext context = makeContext(LLMProtocol::GeminiGenerateContent);
  runDecodeChain(
      {std::make_shared<TranscoderFilter>(makeConfig(TranscoderProto::TO_IR), context),
       std::make_shared<TranscoderFilter>(makeConfig(TranscoderProto::FROM_IR), context)},
      R"({"contents": [{"role": "user", "parts": [{"text": "Hi"}]}]})");

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(request_headers_.getPathValue(),
            "/v1beta/models/gemini-2.5-flash:streamGenerateContent?alt=sse");
  nlohmann::json out = forwarded();
  EXPECT_FALSE(out.contains("model"));
  EXPECT_FALSE(out.contains("stream"));
  EXPECT_EQ(out["contents"][0]["parts"][0]["text"], "Hi");
}

TEST_F(TranscoderFilterTest, FromIrRejectsModelThatIsNotAGeminiPathSegment) {
  target_protocol_ = LLMProtocol::GeminiGenerateContent;

  runSingleDecode(TranscoderProto::FROM_IR, LLMProtocol::OpenAiChatCompletions, R"({
    "model": "../gemini-2.5-flash:generateContent?key=x#",
    "messages": [{"role": "user", "content": "Hello!"}]
  })");

  EXPECT_EQ(local_reply_code_, Http::Code::BadRequest);
  EXPECT_THAT(local_reply_details_, testing::HasSubstr("model id"));
  EXPECT_EQ(request_headers_.getPathValue(), "/v1/chat/completions");
  EXPECT_EQ(counterValue("failed"), 1);
  EXPECT_EQ(counterValue("transcoded"), 0);
  EXPECT_EQ(counterValue("unresolved"), 0);
}

// Full two-instance decode pipeline:
// Client (Gemini) -> Transcoder(request_handling: TO_IR) -> IrInspectingAiFilter ->
// Transcoder(request_handling: FROM_IR) -> Backend (Anthropic).
TEST_F(TranscoderFilterTest, TwoInstanceDecodeChainTranscodesToIrAppliesAiFilterAndFromIr) {
  target_protocol_ = LLMProtocol::AnthropicMessages;
  request_headers_ = Http::TestRequestHeaderMapImpl{
      {":method", "POST"}, {":path", "/v1beta/models/claude-sonnet-4-5:generateContent"}};

  const AiFilterContext context = makeContext(LLMProtocol::GeminiGenerateContent);
  auto to_ir_filter =
      std::make_shared<TranscoderFilter>(makeConfig(TranscoderProto::TO_IR), context);
  auto mid_filter = std::make_shared<IrInspectingAiFilter>();
  auto from_ir_filter =
      std::make_shared<TranscoderFilter>(makeConfig(TranscoderProto::FROM_IR), context);

  runDecodeChain({to_ir_filter, mid_filter, from_ir_filter}, R"({
    "systemInstruction": {"parts": [{"text": "System prompt."}]},
    "generationConfig": {"maxOutputTokens": 512},
    "contents": [{"role": "user", "parts": [{"text": "Hi there!"}]}]
  })");

  ASSERT_TRUE(status_.ok()) << status_;

  // 1. Verify the intermediate AI filter received the canonical OpenAI Chat Completions IR.
  EXPECT_EQ(mid_filter->observed_decode_ir_["model"], "claude-sonnet-4-5");
  EXPECT_EQ(mid_filter->observed_decode_ir_["max_completion_tokens"], 512);
  ASSERT_EQ(mid_filter->observed_decode_ir_["messages"].size(), 2);
  EXPECT_EQ(mid_filter->observed_decode_ir_["messages"][0]["role"], "system");

  // 2. Verify the final upstream payload is in Anthropic's schema and includes the intermediate
  // filter's mutation (`temperature: 0.5`).
  const nlohmann::json out = forwarded();
  EXPECT_EQ(out["model"], "claude-sonnet-4-5");
  EXPECT_EQ(out["system"], "System prompt.");
  EXPECT_EQ(out["max_tokens"], 512);
  EXPECT_DOUBLE_EQ(out["temperature"].get<double>(), 0.5);
  ASSERT_EQ(out["messages"].size(), 1);
  EXPECT_EQ(out["messages"][0]["role"], "user");
  EXPECT_EQ(out["messages"][0]["content"], "Hi there!");
  EXPECT_EQ(counterValue("transcoded"), 2);
}

// A request bound for Anthropic leaves with the API's own path and version header, from its
// binding, with no route config saying so.
TEST_F(TranscoderFilterTest, FromIrToAnthropicSetsThePathAndTheVersionHeader) {
  target_protocol_ = LLMProtocol::AnthropicMessages;

  runSingleDecode(TranscoderProto::FROM_IR, LLMProtocol::OpenAiChatCompletions, R"({
    "model": "claude-sonnet-4-5", "max_completion_tokens": 16,
    "messages": [{"role": "user", "content": "Hello!"}]
  })");

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(request_headers_.getPathValue(), "/v1/messages");
  EXPECT_EQ(request_headers_.get_("anthropic-version"), "2023-06-01");
  EXPECT_EQ(forwarded()["model"], "claude-sonnet-4-5");
  EXPECT_EQ(counterValue("transcoded"), 1);
}

// A version the request already carries is kept: the client may ask for a newer API.
TEST_F(TranscoderFilterTest, FromIrToAnthropicKeepsAVersionHeaderTheRequestHas) {
  target_protocol_ = LLMProtocol::AnthropicMessages;
  request_headers_ = Http::TestRequestHeaderMapImpl{
      {":method", "POST"}, {":path", "/v1/chat/completions"}, {"anthropic-version", "2025-01-01"}};
  std::vector<AiFilterSharedPtr> filters;
  filters.push_back(std::make_shared<TranscoderFilter>(
      makeConfig(TranscoderProto::FROM_IR), makeContext(LLMProtocol::OpenAiChatCompletions)));
  runDecodeChain(std::move(filters), R"({
    "model": "claude-sonnet-4-5", "max_completion_tokens": 16,
    "messages": [{"role": "user", "content": "Hello!"}]
  })");

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(request_headers_.get_("anthropic-version"), "2025-01-01");
}

// The header an Anthropic client sends is the provider's: it goes back out to Anthropic as the
// client sent it, and not at all to a backend of another API. Two tests, as each needs a fresh
// stream: the transcoder records what it read once per stream.
class ClientBindingHeaderTest : public TranscoderFilterTest {
public:
  void runBothLegs(LLMProtocol target) {
    target_protocol_ = target;
    request_headers_ = Http::TestRequestHeaderMapImpl{
        {":method", "POST"}, {":path", "/v1/messages"}, {"anthropic-version", "2024-01-01"}};
    const AiFilterContext context = makeContext(LLMProtocol::AnthropicMessages);
    runDecodeChain(
        {std::make_shared<TranscoderFilter>(makeConfig(TranscoderProto::TO_IR), context),
         std::make_shared<TranscoderFilter>(makeConfig(TranscoderProto::FROM_IR), context)},
        R"({"model": "claude-sonnet-4-5", "max_tokens": 16,)"
        R"( "messages": [{"role": "user", "content": "Hi"}]})");
    ASSERT_TRUE(status_.ok()) << status_;
  }
};

TEST_F(ClientBindingHeaderTest, GoesBackOutToTheSameApiAsSent) {
  runBothLegs(LLMProtocol::AnthropicMessages);
  EXPECT_EQ(request_headers_.getPathValue(), "/v1/messages");
  EXPECT_EQ(request_headers_.get_("anthropic-version"), "2024-01-01");
  EXPECT_EQ(forwarded()["model"], "claude-sonnet-4-5");
}

TEST_F(ClientBindingHeaderTest, DoesNotReachAnotherApi) {
  runBothLegs(LLMProtocol::GeminiGenerateContent);
  EXPECT_EQ(request_headers_.getPathValue(), "/v1beta/models/claude-sonnet-4-5:generateContent");
  EXPECT_TRUE(request_headers_.get_("anthropic-version").empty());
}

// Bidirectional unary response transcoding. The response chain runs in reverse, so a Gemini
// backend's response is converted to the IR by `backend_boundary_filter` (`response_handling:
// TO_IR`), passes `mid_filter`, and is converted to Anthropic Messages for the client by
// `client_boundary_filter` (`response_handling: FROM_IR`).
TEST_F(TranscoderFilterTest, EncodeUnaryTranscodesGeminiResponseToIrAndFromIrToAnthropic) {
  target_protocol_ = LLMProtocol::GeminiGenerateContent;
  request_headers_ = Http::TestRequestHeaderMapImpl{{":method", "POST"}, {":path", "/v1/messages"}};

  const AiFilterContext context = makeContext(LLMProtocol::AnthropicMessages);
  auto mid_filter = std::make_shared<IrInspectingAiFilter>();
  const std::string wire = runResponse(
      {std::make_shared<TranscoderFilter>(
           makeConfig(TranscoderProto::TO_IR, TranscoderProto::FROM_IR), context),
       mid_filter,
       std::make_shared<TranscoderFilter>(
           makeConfig(TranscoderProto::FROM_IR, TranscoderProto::TO_IR), context)},
      R"({"candidates":[{"content":{"role":"model","parts":[{"text":"Hello back!"}]},)"
      R"("finishReason":"STOP"}],"modelVersion":"gemini-2.5-pro",)"
      R"("usageMetadata":{"promptTokenCount":12,"candidatesTokenCount":30,"totalTokenCount":42}})",
      /*sse=*/false);

  EXPECT_GT(mid_filter->seen_unary_batches_, 0);
  const nlohmann::json out = nlohmann::json::parse(wire);
  EXPECT_EQ(out["type"], "message");
  EXPECT_EQ(out["role"], "assistant");
  EXPECT_EQ(out["model"], "gemini-2.5-pro");
  EXPECT_EQ(out["stop_reason"], "end_turn");
  ASSERT_EQ(out["content"].size(), 1);
  EXPECT_EQ(out["content"][0]["type"], "text");
  EXPECT_EQ(out["content"][0]["text"], "Hello back!");
  EXPECT_EQ(out["usage"]["input_tokens"], 12);
  EXPECT_EQ(out["usage"]["output_tokens"], 30);
  EXPECT_EQ(counterValue("transcoded"), 2);
  EXPECT_EQ(counterValue("failed"), 0);
}

// Bidirectional SSE response transcoding: Anthropic frames from the backend become IR
// `chat.completion.chunk` frames for `mid_filter`, then Gemini frames for the client, which has no
// `[DONE]` terminator.
TEST_F(TranscoderFilterTest, EncodeSseTranscodesAnthropicSseToIrAndFromIrToGemini) {
  target_protocol_ = LLMProtocol::AnthropicMessages;
  request_headers_ = Http::TestRequestHeaderMapImpl{
      {":method", "POST"}, {":path", "/v1beta/models/gemini-2.5-pro:streamGenerateContent"}};

  const AiFilterContext context = makeContext(LLMProtocol::GeminiGenerateContent);
  auto mid_filter = std::make_shared<IrInspectingAiFilter>();
  const std::string wire = runResponse(
      {std::make_shared<TranscoderFilter>(
           makeConfig(TranscoderProto::TO_IR, TranscoderProto::FROM_IR), context),
       mid_filter,
       std::make_shared<TranscoderFilter>(
           makeConfig(TranscoderProto::FROM_IR, TranscoderProto::TO_IR), context)},
      "event: message_start\n"
      R"(data: {"type":"message_start","message":{"id":"msg_1","model":"claude-sonnet-4-5"}})"
      "\n\n"
      "event: content_block_delta\n"
      R"(data: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"chunk"}})"
      "\n\n"
      "event: message_stop\n"
      R"(data: {"type":"message_stop"})"
      "\n\n",
      /*sse=*/true);

  EXPECT_EQ(mid_filter->observed_encode_ir_["object"], "chat.completion.chunk");
  EXPECT_THAT(wire, testing::HasSubstr("\"candidates\""));
  EXPECT_THAT(wire, testing::HasSubstr("chunk"));
  EXPECT_THAT(wire, testing::Not(testing::HasSubstr("[DONE]")));
  EXPECT_EQ(counterValue("failed"), 0);
}

// A Gemini SSE chunk whose text is past the inline string threshold reaches the filter as an
// external reference rather than a string; it must still come out as the chunk's delta.
TEST_F(TranscoderFilterTest, EncodeSseKeepsGeminiTextHeldByReference) {
  target_protocol_ = LLMProtocol::GeminiGenerateContent;
  request_headers_ =
      Http::TestRequestHeaderMapImpl{{":method", "POST"}, {":path", "/v1/chat/completions"}};

  const AiFilterContext context = makeContext(LLMProtocol::OpenAiChatCompletions);
  const std::string text = std::string(3000, 'a') + "\\n" + std::string(10, 'b');
  const std::string wire = runResponse(
      {std::make_shared<TranscoderFilter>(
          makeConfig(TranscoderProto::FROM_IR, TranscoderProto::TO_IR), context)},
      absl::StrCat(R"(data: {"candidates":[{"content":{"role":"model","parts":[{"text":")", text,
                   R"("}]},"finishReason":"STOP"}],"modelVersion":"gemini-2.5-flash"})",
                   "\r\n\r\n"),
      /*sse=*/true);

  const std::string first_payload = wire.substr(6, wire.find('\n') - 6);
  nlohmann::json chunk = nlohmann::json::parse(first_payload);
  EXPECT_EQ(chunk["object"], "chat.completion.chunk");
  EXPECT_EQ(chunk["choices"][0]["delta"]["content"],
            std::string(3000, 'a') + "\n" + std::string(10, 'b'));
  EXPECT_EQ(chunk["choices"][0]["finish_reason"], "stop");
  EXPECT_THAT(wire, testing::HasSubstr("data: [DONE]"));
}

// When `response_handling` is unset (`DIRECTION_UNSPECIFIED`), the filter splices out of the
// response pipeline and passes responses through untouched.
TEST_F(TranscoderFilterTest, UnsetResponseHandlingPassesResponsesThroughUntouched) {
  target_protocol_ = LLMProtocol::GeminiGenerateContent;
  request_headers_ = Http::TestRequestHeaderMapImpl{{":method", "POST"}, {":path", "/v1/messages"}};

  const AiFilterContext context = makeContext(LLMProtocol::AnthropicMessages);
  const std::string wire = runResponse(
      {std::make_shared<TranscoderFilter>(makeConfig(TranscoderProto::TO_IR), context),
       std::make_shared<TranscoderFilter>(makeConfig(TranscoderProto::FROM_IR), context)},
      R"({"already_transcoded":"by_upstream_apm"})", /*sse=*/false);

  EXPECT_EQ(nlohmann::json::parse(wire)["already_transcoded"], "by_upstream_apm");
  EXPECT_EQ(counterValue("transcoded"), 0);
}

// Rejects `TO_IR` when the route declared no `request_protocol` (`Unspecified`).
TEST_F(TranscoderFilterTest, RejectsToIrWhenSourceProtocolIsUnspecified) {
  runSingleDecode(TranscoderProto::TO_IR, LLMProtocol::Unspecified,
                  R"({"messages":[{"role":"user","content":"hi"}]})");

  EXPECT_EQ(local_reply_code_, Http::Code::BadRequest);
  EXPECT_THAT(local_reply_details_, testing::HasSubstr("the route declared no wire API"));
  EXPECT_EQ(counterValue("unresolved"), 1);
  EXPECT_EQ(counterValue("transcoded"), 0);
}

// `FROM_IR` with no backend API named by the route or filter state takes the backend to speak the
// client's API: the request leaves as it came, counted as `backend_defaulted`, not `unresolved`.
// This is a route with no backend, such as a local reply, with the client's API named ahead.
TEST_F(TranscoderFilterTest, FromIrWithNoBackendApiAssumesTheClients) {
  const std::string payload =
      R"({"model":"claude-sonnet-4-5","messages":[{"role":"user","content":"hi"}]})";
  runSingleDecode(TranscoderProto::FROM_IR, LLMProtocol::OpenAiChatCompletions, payload);

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(local_reply_code_, Http::Code::OK);
  EXPECT_EQ(forwarded(), nlohmann::json::parse(payload));
  EXPECT_EQ(request_headers_.getPathValue(), "/v1/chat/completions");
  EXPECT_EQ(counterValue("backend_defaulted"), 1);
  EXPECT_EQ(counterValue("unresolved"), 0);
  EXPECT_EQ(counterValue("failed"), 0);
}

// A backend named by the route is not defaulted, so a request that translates does not count.
TEST_F(TranscoderFilterTest, FromIrWithABackendApiDoesNotDefault) {
  target_protocol_ = LLMProtocol::AnthropicMessages;
  runSingleDecode(TranscoderProto::FROM_IR, LLMProtocol::OpenAiChatCompletions,
                  R"({"model":"claude-sonnet-4-5","messages":[{"role":"user","content":"hi"}]})");

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(counterValue("backend_defaulted"), 0);
}

// A route that declares a response binding but no response API: the backend is defaulted to the
// client's, and the route's binding still applies, since the backend is still the route's.
TEST_F(TranscoderFilterTest, RouteResponseBindingAppliesToADefaultedBackend) {
  route_response_binding_ = *LlmBinding::parse("/gateway/{model}/{chat|chat-stream}");

  runSingleDecode(TranscoderProto::FROM_IR, LLMProtocol::OpenAiChatCompletions,
                  R"({"model":"gpt-4o","messages":[{"role":"user","content":"hi"}]})");

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(request_headers_.getPathValue(), "/gateway/gpt-4o/chat");
  EXPECT_EQ(counterValue("backend_defaulted"), 1);
  EXPECT_EQ(counterValue("unresolved"), 0);
}

// When `request_handling` is unset (`DIRECTION_UNSPECIFIED`), the filter forwards the request
// untouched even though it transcodes responses.
TEST_F(TranscoderFilterTest, UnsetRequestHandlingPassesRequestThroughUntouched) {
  target_protocol_ = LLMProtocol::GeminiGenerateContent;
  request_headers_ =
      Http::TestRequestHeaderMapImpl{{":method", "POST"}, {":path", "/v1/chat/completions"}};
  const std::string payload =
      R"({"model":"gemini-2.5-flash","messages":[{"role":"user","content":"hi"}]})";

  runDecodeChain({std::make_shared<TranscoderFilter>(
                     makeConfig(TranscoderProto::DIRECTION_UNSPECIFIED, TranscoderProto::TO_IR),
                     makeContext(LLMProtocol::OpenAiChatCompletions))},
                 payload);

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(local_reply_code_, Http::Code::OK);
  EXPECT_EQ(forwarded(), nlohmann::json::parse(payload));
  EXPECT_EQ(request_headers_.getPathValue(), "/v1/chat/completions");
  EXPECT_EQ(counterValue("transcoded"), 0);
  EXPECT_EQ(counterValue("failed"), 0);
  EXPECT_EQ(counterValue("unresolved"), 0);
}

// ---------------------------------------------------------------------------
// Transcoding instructions in filter state.

// An OpenAI client, a route that declares Gemini, and a model router that chose Claude behind a
// gateway instead: it leaves the backend's dialect, the path the gateway expects, and the resolved
// model in filter state, and the request goes out as Anthropic Messages to that path, naming that
// model in the body as the dialect does.
// The response then comes back through the same instance as Anthropic, not Gemini, and names the
// model the client asked for, not the one the router chose.
TEST_F(TranscoderFilterTest, InstructionsSendTheRequestToTheBackendTheRouterChose) {
  target_protocol_ = LLMProtocol::GeminiGenerateContent;
  request_headers_ =
      Http::TestRequestHeaderMapImpl{{":method", "POST"}, {":path", "/v1/chat/completions"}};
  setResponseProtocolInstruction(LLMProtocol::AnthropicMessages);
  setBinding(FilterStateKeys::BindingResponse,
             "/gateway/anthropic/{model}/{messages|messages-stream}");
  setInstruction(FilterStateKeys::ModelResolved, "claude-sonnet-4-5@20250929");

  FilterManager manager({std::make_shared<TranscoderFilter>(
      makeConfig(TranscoderProto::FROM_IR, TranscoderProto::TO_IR),
      makeContext(LLMProtocol::OpenAiChatCompletions))});
  runDecodeChain(manager, R"({
    "model": "claude-sonnet", "max_completion_tokens": 16,
    "messages": [{"role": "user", "content": "Hi"}]
  })");

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(local_reply_code_, Http::Code::OK);
  EXPECT_EQ(request_headers_.getPathValue(),
            "/gateway/anthropic/claude-sonnet-4-5@20250929/messages");
  const nlohmann::json out = forwarded();
  EXPECT_EQ(out["model"], "claude-sonnet-4-5@20250929");
  EXPECT_EQ(out["max_tokens"], 16);
  EXPECT_EQ(out["messages"][0]["content"], "Hi");
  EXPECT_EQ(counterValue("transcoded"), 1);

  // The backend names the model that ran; the client gets back the one it asked for.
  const std::string wire = runResponse(
      manager,
      R"({"id":"msg_1","type":"message","role":"assistant","model":"claude-sonnet-4-5@20250929",)"
      R"("content":[{"type":"text","text":"Hello back!"}],"stop_reason":"end_turn",)"
      R"("usage":{"input_tokens":12,"output_tokens":30}})",
      /*sse=*/false);
  const nlohmann::json response = nlohmann::json::parse(wire);
  EXPECT_EQ(response["object"], "chat.completion");
  EXPECT_EQ(response["model"], "claude-sonnet");
  EXPECT_EQ(response["choices"][0]["message"]["content"], "Hello back!");
  EXPECT_EQ(counterValue("transcoded"), 2);
  EXPECT_EQ(counterValue("failed"), 0);
  EXPECT_EQ(counterValue("unresolved"), 0);
}

// A request binding tells the `TO_IR` leg where the client's path names the model and streaming
// mode, for a dialect whose own bindings say nothing about the path.
TEST_F(TranscoderFilterTest, RequestBindingLiftsTheModelFromTheClientsPath) {
  request_binding_ = *LlmBinding::parse("/anthropic/{model}/{messages|stream}");

  runSingleDecode(TranscoderProto::TO_IR, LLMProtocol::AnthropicMessages,
                  R"({"max_tokens": 16, "messages": [{"role": "user", "content": "Hi"}]})",
                  "/anthropic/claude-sonnet-4-5/stream");

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(local_reply_code_, Http::Code::OK);
  const nlohmann::json out = forwarded();
  EXPECT_EQ(out["model"], "claude-sonnet-4-5");
  EXPECT_EQ(out["stream"], true);
  EXPECT_EQ(counterValue("transcoded"), 1);
  const LlmBindingRead* read = LlmBindingReadObject::fromFilterState(*stream_info_.filterState());
  ASSERT_NE(read, nullptr);
  EXPECT_EQ(read->model, "claude-sonnet-4-5");
}

// A `TO_IR` leg applies the cached path match the request holds instead of matching the path
// again. The matcher here answers for another path, and that answer is the one the body gets.
TEST_F(TranscoderFilterTest, ToIrAppliesTheMatchTheRequestHolds) {
  request_binding_ = *LlmBinding::parse("/anthropic/{model}/{messages|stream}");
  request_protocol_ = LLMProtocol::AnthropicMessages;
  binding_matcher_ = clientPathMatcher("/anthropic/from-the-request/stream", request_binding_);

  runSingleDecode(TranscoderProto::TO_IR, LLMProtocol::AnthropicMessages,
                  R"({"max_tokens": 16, "messages": [{"role": "user", "content": "Hi"}]})",
                  "/anthropic/claude-sonnet-4-5/messages");

  ASSERT_TRUE(status_.ok()) << status_;
  const nlohmann::json out = forwarded();
  EXPECT_EQ(out["model"], "from-the-request");
  EXPECT_EQ(out["stream"], true);
  const LlmBindingRead* read = LlmBindingReadObject::fromFilterState(*stream_info_.filterState());
  ASSERT_NE(read, nullptr);
  EXPECT_EQ(read->model, "from-the-request");
}

// The request's match is made for the request's protocol. When that is not this filter's dialect,
// the leg reads the path itself.
TEST_F(TranscoderFilterTest, ToIrReadsThePathItselfForAnotherProtocol) {
  request_binding_ = *LlmBinding::parse("/anthropic/{model}/{messages|stream}");
  binding_matcher_ = clientPathMatcher("/anthropic/from-the-request/stream", request_binding_);

  runSingleDecode(TranscoderProto::TO_IR, LLMProtocol::AnthropicMessages,
                  R"({"max_tokens": 16, "messages": [{"role": "user", "content": "Hi"}]})",
                  "/anthropic/claude-sonnet-4-5/stream");

  ASSERT_TRUE(status_.ok()) << status_;
  const nlohmann::json out = forwarded();
  EXPECT_EQ(out["model"], "claude-sonnet-4-5");
}

// An observer peeking `bindingRead()` before a mutating filter sets `body["model"]` must not cause
// `TO_IR` to overwrite the mutated body model with the path model when the binding keeps `model`.
TEST_F(TranscoderFilterTest, ToIrRespectsBodyModelSetAfterEarlierPeek) {
  class PeekAndMutateFilter : public AiFilter {
  public:
    Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                         AiRequestPropagator propagate_request,
                                         LocalReplier) override {
      ASSIGN_OR_CO_RETURN(AiRequestPtr request, co_await std::move(receive_request)());
      const std::optional<LlmBindingRead> before = request->bindingRead();
      EXPECT_TRUE(before.has_value());
      EXPECT_TRUE(before->model_from_path);
      request->json()["model"] = "mutated-in-body";
      co_return co_await std::move(propagate_request)(std::move(request));
    }
  };

  request_binding_ = *LlmBinding::parse("/anthropic/{model}/{messages|stream}");
  request_protocol_ = LLMProtocol::AnthropicMessages;
  int matches = 0;
  binding_matcher_ = [&matches,
                      matcher = clientPathMatcher("/anthropic/from-path/messages",
                                                  request_binding_)](LLMProtocol protocol) {
    ++matches;
    return matcher(protocol);
  };
  request_headers_ = Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                    {":path", "/anthropic/from-path/messages"}};

  runDecodeChain({std::make_shared<PeekAndMutateFilter>(),
                  std::make_shared<TranscoderFilter>(makeConfig(TranscoderProto::TO_IR),
                                                     makeContext(LLMProtocol::AnthropicMessages))},
                 R"({"max_tokens": 16, "messages": [{"role": "user", "content": "Hi"}]})");

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(forwarded()["model"], "mutated-in-body");
  EXPECT_EQ(matches, 1);
}

// A response only transcoder (`request_handling` unset) reuses the cached path match on
// `AiRequest` for `modelFromPath` instead of re-matching the request headers.
TEST_F(TranscoderFilterTest, ResponseOnlyTranscoderReusesCachedPathMatch) {
  target_protocol_ = LLMProtocol::GeminiGenerateContent;
  request_protocol_ = LLMProtocol::GeminiGenerateContent;
  binding_matcher_ =
      clientPathMatcher("/v1beta/models/cached-model:generateContent", request_binding_);
  request_headers_ = Http::TestRequestHeaderMapImpl{
      {":method", "POST"}, {":path", "/v1beta/models/header-model:generateContent"}};

  auto transcoder = std::make_shared<TranscoderFilter>(
      makeConfig(TranscoderProto::DIRECTION_UNSPECIFIED, TranscoderProto::TO_IR),
      makeContext(LLMProtocol::GeminiGenerateContent));
  FilterManager manager({transcoder});
  runDecodeChain(manager, R"({"contents": [{"role": "user", "parts": [{"text": "Hi"}]}]})");
  ASSERT_TRUE(status_.ok()) << status_;

  const std::string wire = runResponse(
      manager, R"({"candidates": [{"content": {"role": "model", "parts": [{"text": "ok"}]}}]})",
      /*sse=*/false);
  EXPECT_EQ(nlohmann::json::parse(wire)["model"], "cached-model");
}

// The bindings an instance applies follow its request leg, so the AI Protocol Manager can count a
// route binding no instance applies.
TEST_F(TranscoderFilterTest, AppliesTheBindingsOfItsRequestLeg) {
  const auto use = [this](TranscoderProto::Direction request_handling) {
    return TranscoderFilter(makeConfig(request_handling, TranscoderProto::TO_IR),
                            makeContext(LLMProtocol::OpenAiChatCompletions))
        .bindingUse();
  };
  EXPECT_TRUE(use(TranscoderProto::TO_IR).request);
  EXPECT_FALSE(use(TranscoderProto::TO_IR).response);
  EXPECT_FALSE(use(TranscoderProto::FROM_IR).request);
  EXPECT_TRUE(use(TranscoderProto::FROM_IR).response);
  // Without a request leg, the instance still reads the client's path for its response's model.
  EXPECT_TRUE(use(TranscoderProto::DIRECTION_UNSPECIFIED).request);
  EXPECT_FALSE(use(TranscoderProto::DIRECTION_UNSPECIFIED).response);
}

constexpr absl::string_view ChatToClaude =
    R"({"model": "claude-sonnet-4-5", "max_completion_tokens": 16,)"
    R"( "messages": [{"role": "user", "content": "Hi"}]})";

// The route's response binding renders the path the request leaves on.
TEST_F(TranscoderFilterTest, RouteResponseBindingSendsTheRequest) {
  target_protocol_ = LLMProtocol::AnthropicMessages;
  route_response_binding_ = *LlmBinding::parse("/gateway/{model}/{messages|messages-stream}");

  runSingleDecode(TranscoderProto::FROM_IR, LLMProtocol::OpenAiChatCompletions,
                  std::string(ChatToClaude));

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(request_headers_.getPathValue(), "/gateway/claude-sonnet-4-5/messages");
}

TEST_F(TranscoderFilterTest, FilterStateBindingReplacesTheRoutes) {
  target_protocol_ = LLMProtocol::AnthropicMessages;
  route_response_binding_ = *LlmBinding::parse("/gateway/{model}/{messages|messages-stream}");
  setBinding(FilterStateKeys::BindingResponse, "/override/{model}/{messages|messages-stream}");

  runSingleDecode(TranscoderProto::FROM_IR, LLMProtocol::OpenAiChatCompletions,
                  std::string(ChatToClaude));

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(request_headers_.getPathValue(), "/override/claude-sonnet-4-5/messages");
}

// The route's response binding is how the route's backend carries its API, so a backend that
// filter state names instead leaves in its own API's binding.
TEST_F(TranscoderFilterTest, RouteResponseBindingLapsesForAnotherBackendApi) {
  target_protocol_ = LLMProtocol::AnthropicMessages;
  route_response_binding_ = *LlmBinding::parse("/gateway/{model}/{messages|messages-stream}");
  setResponseProtocolInstruction(LLMProtocol::GeminiGenerateContent);

  runSingleDecode(TranscoderProto::FROM_IR, LLMProtocol::OpenAiChatCompletions,
                  std::string(ChatToClaude));

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(request_headers_.getPathValue(), "/v1beta/models/claude-sonnet-4-5:generateContent");
}

// A binding shared across streams records what one stream's path held on that stream alone.
TEST_F(TranscoderFilterTest, ReadOfABindingSharedByStreamsStaysWithTheStream) {
  request_binding_ = *LlmBinding::parse("/tenants/{tenant}/{model}");

  runSingleDecode(TranscoderProto::TO_IR, LLMProtocol::OpenAiChatCompletions,
                  R"({"messages": [{"role": "user", "content": "Hi"}]})", "/tenants/t-1/gpt-4o");

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(forwarded()["model"], "gpt-4o");
  const LlmBindingRead* read = LlmBindingReadObject::fromFilterState(*stream_info_.filterState());
  ASSERT_NE(read, nullptr);
  EXPECT_EQ(read->path_variables.at("tenant"), "t-1");
  EXPECT_FALSE(connection_filter_state_->hasDataWithName(FilterStateKeys::BindingRead));
}

// A request binding that does not match the path reads nothing from it; the request still goes
// through on what the body says.
TEST_F(TranscoderFilterTest, RequestBindingThatMissesThePathReadsNothing) {
  request_binding_ = *LlmBinding::parse("/anthropic/{model}/{messages|stream}");

  runSingleDecode(TranscoderProto::TO_IR, LLMProtocol::AnthropicMessages,
                  R"({"max_tokens": 16, "messages": [{"role": "user", "content": "Hi"}]})",
                  "/v1/messages");

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_FALSE(forwarded().contains("model"));
  EXPECT_EQ(LlmBindingReadObject::fromFilterState(*stream_info_.filterState()), nullptr);
  EXPECT_EQ(counterValue("transcoded"), 1);
}

// An instance that transcodes no request still reads the instructions: the backend's dialect
// decides which response leg runs, and the request pattern names the model a Gemini response
// lacks.
TEST_F(TranscoderFilterTest, ResponseOnlyInstanceFollowsTheInstructionsToo) {
  target_protocol_ = LLMProtocol::AnthropicMessages;
  request_headers_ = Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                    {":path", "/gateway/gemini-2.5-pro/chat"}};
  setResponseProtocolInstruction(LLMProtocol::GeminiGenerateContent);
  request_binding_ = *LlmBinding::parse("/gateway/{model}/{chat|chat-stream}");

  FilterManager manager({std::make_shared<TranscoderFilter>(
      makeConfig(TranscoderProto::DIRECTION_UNSPECIFIED, TranscoderProto::TO_IR),
      makeContext(LLMProtocol::OpenAiChatCompletions))});
  runDecodeChain(manager, R"({"messages": [{"role": "user", "content": "Hi"}]})");
  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(request_headers_.getPathValue(), "/gateway/gemini-2.5-pro/chat");

  const std::string wire =
      runResponse(manager,
                  R"({"candidates":[{"content":{"role":"model","parts":[{"text":"Hello back!"}]},)"
                  R"("finishReason":"STOP"}]})",
                  /*sse=*/false);
  const nlohmann::json response = nlohmann::json::parse(wire);
  EXPECT_EQ(response["object"], "chat.completion");
  EXPECT_EQ(response["model"], "gemini-2.5-pro");
  EXPECT_EQ(response["choices"][0]["message"]["content"], "Hello back!");
  EXPECT_EQ(counterValue("transcoded"), 1);
}

// The model a request leg ahead of the instance read wins over the path, which a backend-side
// instance may have rewritten since.
TEST_F(TranscoderFilterTest, ResponseOnlyInstanceTakesTheModelARequestLegRead) {
  request_headers_ =
      Http::TestRequestHeaderMapImpl{{":method", "POST"}, {":path", "/gateway/rewritten/chat"}};
  setResponseProtocolInstruction(LLMProtocol::GeminiGenerateContent);
  request_binding_ = *LlmBinding::parse("/gateway/{model}/{chat|chat-stream}");
  stream_info_.filterState()->setData(
      FilterStateKeys::BindingRead,
      std::make_shared<LlmBindingReadObject>(LlmBindingRead{nullptr, "gemini-2.5-pro", {}, {}}),
      StreamInfo::FilterState::LifeSpan::FilterChain);

  FilterManager manager({std::make_shared<TranscoderFilter>(
      makeConfig(TranscoderProto::DIRECTION_UNSPECIFIED, TranscoderProto::TO_IR),
      makeContext(LLMProtocol::OpenAiChatCompletions))});
  runDecodeChain(manager, R"({"messages": [{"role": "user", "content": "Hi"}]})");
  ASSERT_TRUE(status_.ok()) << status_;

  const std::string wire =
      runResponse(manager,
                  R"({"candidates":[{"content":{"role":"model","parts":[{"text":"Hello back!"}]},)"
                  R"("finishReason":"STOP"}]})",
                  /*sse=*/false);
  EXPECT_EQ(nlohmann::json::parse(wire)["model"], "gemini-2.5-pro");
}

// A binding that does not parse is the proxy's configuration at fault, so the request fails with
// a 500, counted as `unresolved`, before anything is transcoded.
TEST_F(TranscoderFilterTest, UnparseableBindingInstructionFailsTheRequest) {
  target_protocol_ = LLMProtocol::AnthropicMessages;
  setBinding(FilterStateKeys::BindingResponse, "/v1/{model/messages");

  runSingleDecode(TranscoderProto::FROM_IR, LLMProtocol::OpenAiChatCompletions,
                  R"({"model":"claude-sonnet-4-5","messages":[{"role":"user","content":"hi"}]})");

  EXPECT_EQ(local_reply_code_, Http::Code::InternalServerError);
  EXPECT_THAT(local_reply_details_, testing::HasSubstr("envoy.ai.binding.response"));
  EXPECT_EQ(request_headers_.getPathValue(), "/v1/chat/completions");
  EXPECT_EQ(counterValue("unresolved"), 1);
  EXPECT_EQ(counterValue("failed"), 0);
  EXPECT_EQ(counterValue("transcoded"), 0);
}

// A Vertex AI client of Claude sent to Gemini on Vertex AI, in the project and region it addressed:
// the client-side instance reads the client's path, and the backend-side one renders the Gemini
// path from what it read.
TEST_F(TranscoderFilterTest, VertexClaudeClientReachesGeminiOnVertexAi) {
  request_headers_ =
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/v1/projects/acme/locations/us-east5/publishers/"
                                               "anthropic/models/claude-sonnet-4-5@20250929:"
                                               "streamRawPredict"}};
  setResponseProtocolInstruction(LLMProtocol::GeminiGenerateContent);
  setBinding(FilterStateKeys::BindingResponse,
             "/{version}/projects/{project}/locations/{location}/publishers/google/models/"
             "{model}:{generateContent|streamGenerateContent?alt=sse}");
  setInstruction(FilterStateKeys::ModelResolved, "gemini-2.5-flash");

  const AiFilterContext context = makeContext(LLMProtocol::AnthropicMessages);
  FilterManager manager(
      {std::make_shared<TranscoderFilter>(
           makeConfig(TranscoderProto::TO_IR, TranscoderProto::FROM_IR), context),
       std::make_shared<TranscoderFilter>(
           makeConfig(TranscoderProto::FROM_IR, TranscoderProto::TO_IR), context)});
  runDecodeChain(manager, R"({
    "anthropic_version": "vertex-2023-10-16", "max_tokens": 64, "stream": true,
    "system": "Be brief.", "messages": [{"role": "user", "content": "Hi"}]
  })");

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(local_reply_code_, Http::Code::OK);
  EXPECT_EQ(request_headers_.getPathValue(),
            "/v1/projects/acme/locations/us-east5/publishers/google/models/gemini-2.5-flash:"
            "streamGenerateContent?alt=sse");
  EXPECT_EQ(forwarded(), nlohmann::json::parse(R"({
    "systemInstruction": {"parts": [{"text": "Be brief."}]},
    "contents": [{"role": "user", "parts": [{"text": "Hi"}]}],
    "generationConfig": {"maxOutputTokens": 64}
  })"));
  EXPECT_EQ(counterValue("transcoded"), 2);

  // What the client's path held is kept for the stream, for filters and access logs.
  const auto* read = stream_info_.filterState()->getDataReadOnly<LlmBindingReadObject>(
      FilterStateKeys::BindingRead);
  ASSERT_NE(read, nullptr);
  EXPECT_EQ(absl::get<absl::string_view>(read->getField("location")), "us-east5");
  EXPECT_EQ(absl::get<absl::string_view>(read->getField("model")), "claude-sonnet-4-5@20250929");

  // Gemini's stream comes back as Anthropic's, naming the model the client asked for.
  const std::string wire = runResponse(
      manager,
      R"(data: {"candidates":[{"content":{"role":"model","parts":[{"text":"Hello"}]}}],)"
      R"("modelVersion":"gemini-2.5-flash"})"
      "\r\n\r\n"
      R"(data: {"candidates":[{"content":{"role":"model","parts":[{"text":" back!"}]},)"
      R"("finishReason":"STOP"}],"usageMetadata":{"promptTokenCount":9,)"
      R"("candidatesTokenCount":3,"totalTokenCount":12},"modelVersion":"gemini-2.5-flash"})"
      "\r\n\r\n",
      /*sse=*/true);
  EXPECT_THAT(wire, testing::HasSubstr("event: message_start"));
  EXPECT_THAT(wire, testing::HasSubstr(R"("model":"claude-sonnet-4-5@20250929")"));
  EXPECT_THAT(wire, testing::HasSubstr(R"("text":" back!")"));
  EXPECT_THAT(wire, testing::HasSubstr("event: message_stop"));
  EXPECT_EQ(counterValue("failed"), 0);
}

// With its API unchanged, a Vertex AI client's request leaves in the binding it arrived in: its
// path and its `anthropic_version` survive the round trip through the IR, and only the resolved
// model changes.
TEST_F(TranscoderFilterTest, RequestWithItsApiUnchangedLeavesInTheBindingItArrivedIn) {
  target_protocol_ = LLMProtocol::AnthropicMessages;
  request_headers_ =
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/v1/projects/acme/locations/europe-west1/"
                                               "publishers/anthropic/models/"
                                               "claude-sonnet-4-5@20250929:rawPredict"}};
  setInstruction(FilterStateKeys::ModelResolved, "claude-haiku-4-5@20251001");

  const AiFilterContext context = makeContext(LLMProtocol::AnthropicMessages);
  runDecodeChain(
      {std::make_shared<TranscoderFilter>(makeConfig(TranscoderProto::TO_IR), context),
       std::make_shared<TranscoderFilter>(makeConfig(TranscoderProto::FROM_IR), context)},
      R"({"anthropic_version": "vertex-2099-01-01", "max_tokens": 16,
          "messages": [{"role": "user", "content": "Hi"}]})");

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(request_headers_.getPathValue(),
            "/v1/projects/acme/locations/europe-west1/publishers/anthropic/models/"
            "claude-haiku-4-5@20251001:rawPredict");
  const nlohmann::json out = forwarded();
  EXPECT_FALSE(out.contains("model"));
  EXPECT_EQ(out["anthropic_version"], "vertex-2099-01-01");
  EXPECT_EQ(out["max_tokens"], 16);
}

// A binding spelled out in JSON carries what a URI pattern cannot: Claude on Vertex AI takes the
// model in the path alone and `anthropic_version` in the body.
TEST_F(TranscoderFilterTest, JsonBindingSendsTheRequestToClaudeOnVertexAi) {
  target_protocol_ = LLMProtocol::AnthropicMessages;
  request_headers_ =
      Http::TestRequestHeaderMapImpl{{":method", "POST"}, {":path", "/v1/chat/completions"}};
  setBinding(FilterStateKeys::BindingResponse, R"({
    "uri_pattern": "/v1/projects/acme/locations/us-east5/publishers/anthropic/models/{model}:{rawPredict|streamRawPredict}",
    "body_mutations": [
      {"remove": "model"},
      {"append": {"record": {"key": "anthropic_version", "value": "vertex-2023-10-16"}, "action": "ADD_IF_ABSENT"}}
    ]
  })");
  setInstruction(FilterStateKeys::ModelResolved, "claude-sonnet-4-5@20250929");

  FilterManager manager({std::make_shared<TranscoderFilter>(
      makeConfig(TranscoderProto::FROM_IR, TranscoderProto::TO_IR),
      makeContext(LLMProtocol::OpenAiChatCompletions))});
  runDecodeChain(manager, R"({
    "model": "claude", "max_completion_tokens": 16, "messages": [{"role": "user", "content": "Hi"}]
  })");

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(request_headers_.getPathValue(),
            "/v1/projects/acme/locations/us-east5/publishers/anthropic/models/"
            "claude-sonnet-4-5@20250929:rawPredict");
  EXPECT_EQ(forwarded(), nlohmann::json::parse(R"({
    "anthropic_version": "vertex-2023-10-16", "max_tokens": 16,
    "messages": [{"role": "user", "content": "Hi"}]
  })"));

  const std::string wire = runResponse(
      manager,
      R"({"id":"msg_1","type":"message","role":"assistant","model":"claude-sonnet-4-5@20250929",)"
      R"("content":[{"type":"text","text":"Hello back!"}],"stop_reason":"end_turn",)"
      R"("usage":{"input_tokens":12,"output_tokens":30}})",
      /*sse=*/false);
  const nlohmann::json response = nlohmann::json::parse(wire);
  EXPECT_EQ(response["object"], "chat.completion");
  EXPECT_EQ(response["model"], "claude");
  EXPECT_EQ(response["choices"][0]["message"]["content"], "Hello back!");
}

// A variable that neither the body nor the client's path fills is the proxy's configuration at
// fault: the request fails with a 500, counted as `unresolved`, and its path is left alone.
TEST_F(TranscoderFilterTest, BindingVariableWithoutAValueFailsTheRequest) {
  target_protocol_ = LLMProtocol::GeminiGenerateContent;
  setBinding(FilterStateKeys::BindingResponse,
             "/v1/projects/{project}/locations/us-central1/publishers/google/models/"
             "{model}:generateContent");

  runSingleDecode(TranscoderProto::FROM_IR, LLMProtocol::OpenAiChatCompletions,
                  R"({"model":"gemini-2.5-flash","messages":[{"role":"user","content":"hi"}]})");

  EXPECT_EQ(local_reply_code_, Http::Code::InternalServerError);
  EXPECT_THAT(local_reply_details_, testing::HasSubstr("{project}"));
  EXPECT_EQ(request_headers_.getPathValue(), "/v1/chat/completions");
  EXPECT_EQ(counterValue("unresolved"), 1);
  EXPECT_EQ(counterValue("failed"), 0);
  EXPECT_EQ(counterValue("transcoded"), 0);
}

// When `response_handling` is unset, an SSE response also passes through untouched.
TEST_F(TranscoderFilterTest, UnsetResponseHandlingPassesSseThroughUntouched) {
  target_protocol_ = LLMProtocol::AnthropicMessages;
  request_headers_ =
      Http::TestRequestHeaderMapImpl{{":method", "POST"}, {":path", "/v1/chat/completions"}};

  const std::string wire = runResponse(
      {std::make_shared<TranscoderFilter>(makeConfig(TranscoderProto::FROM_IR),
                                          makeContext(LLMProtocol::OpenAiChatCompletions))},
      "event: message_stop\n"
      R"(data: {"type":"message_stop"})"
      "\n\n",
      /*sse=*/true);

  EXPECT_THAT(wire, testing::HasSubstr("event: message_stop"));
  EXPECT_THAT(wire, testing::HasSubstr(R"("type":"message_stop")"));
  EXPECT_THAT(wire, testing::Not(testing::HasSubstr("chat.completion.chunk")));
  EXPECT_EQ(counterValue("transcoded"), 0);
  EXPECT_EQ(counterValue("failed"), 0);
}

// A unary response that ends before any field reaches the transcoder (here an earlier filter in
// the response chain consumed it) has nothing to transcode, so nothing is counted or forwarded.
TEST_F(TranscoderFilterTest, EncodeUnaryWithNoFieldsForwardsNothing) {
  target_protocol_ = LLMProtocol::GeminiGenerateContent;
  request_headers_ =
      Http::TestRequestHeaderMapImpl{{":method", "POST"}, {":path", "/v1/chat/completions"}};

  // The response chain runs in reverse, so `DrainingAiFilter` sees the backend's response first.
  const std::string wire =
      runResponse({std::make_shared<TranscoderFilter>(
                       makeConfig(TranscoderProto::DIRECTION_UNSPECIFIED, TranscoderProto::TO_IR),
                       makeContext(LLMProtocol::OpenAiChatCompletions)),
                   std::make_shared<DrainingAiFilter>()},
                  R"({"candidates":[{"content":{"role":"model","parts":[{"text":"dropped"}]}}]})",
                  /*sse=*/false);

  EXPECT_THAT(wire, testing::Not(testing::HasSubstr("dropped")));
  EXPECT_EQ(counterValue("transcoded"), 0);
  EXPECT_EQ(counterValue("failed"), 0);
}

// A response leg that cannot be resolved (the route declared no backend protocol) forwards the
// response untranslated rather than failing it.
TEST_F(TranscoderFilterTest, UnresolvedResponseLegForwardsResponseUntranslated) {
  request_headers_ =
      Http::TestRequestHeaderMapImpl{{":method", "POST"}, {":path", "/v1/chat/completions"}};

  const std::string wire =
      runResponse({std::make_shared<TranscoderFilter>(
                      makeConfig(TranscoderProto::DIRECTION_UNSPECIFIED, TranscoderProto::TO_IR),
                      makeContext(LLMProtocol::OpenAiChatCompletions))},
                  R"({"candidates":[{"content":{"role":"model","parts":[{"text":"as is"}]}}]})",
                  /*sse=*/false);

  EXPECT_EQ(nlohmann::json::parse(wire)["candidates"][0]["content"]["parts"][0]["text"], "as is");
  EXPECT_EQ(counterValue("unresolved"), 1);
  EXPECT_EQ(counterValue("transcoded"), 0);
  EXPECT_EQ(counterValue("failed"), 0);
}

// A backend dialect with no registered transcoding pack (OpenAI Responses) refuses every SSE
// event and also refuses to end the stream: each event is forwarded untranslated, and the stream
// ends without a trailer, each refusal counted as a failure.
TEST_F(TranscoderFilterTest, EncodeSseCountsFailureWhenStreamCannotBeFinished) {
  target_protocol_ = LLMProtocol::OpenAiResponses;
  request_headers_ =
      Http::TestRequestHeaderMapImpl{{":method", "POST"}, {":path", "/v1/chat/completions"}};

  const std::string wire =
      runResponse({std::make_shared<TranscoderFilter>(
                      makeConfig(TranscoderProto::DIRECTION_UNSPECIFIED, TranscoderProto::TO_IR),
                      makeContext(LLMProtocol::OpenAiChatCompletions))},
                  "event: response.created\n"
                  R"(data: {"type":"response.created"})"
                  "\n\n",
                  /*sse=*/true);

  EXPECT_THAT(wire, testing::HasSubstr("event: response.created"));
  EXPECT_THAT(wire, testing::HasSubstr(R"("type":"response.created")"));
  EXPECT_THAT(wire, testing::Not(testing::HasSubstr("[DONE]")));
  // One refusal for the event, one for ending the stream.
  EXPECT_EQ(counterValue("failed"), 2);
  EXPECT_EQ(counterValue("transcoded"), 0);
}

// A Gemini request that stays Gemini leaves under the API version it arrived in.
TEST_F(TranscoderFilterTest, SameApiGeminiV1PreservesApiVersion) {
  target_protocol_ = LLMProtocol::GeminiGenerateContent;
  request_headers_ = Http::TestRequestHeaderMapImpl{
      {":method", "POST"}, {":path", "/v1/models/gemini-2.5-pro:generateContent"}};
  setInstruction(FilterStateKeys::ModelResolved, "gemini-2.5-flash");

  const AiFilterContext context = makeContext(LLMProtocol::GeminiGenerateContent);
  runDecodeChain(
      {std::make_shared<TranscoderFilter>(makeConfig(TranscoderProto::TO_IR), context),
       std::make_shared<TranscoderFilter>(makeConfig(TranscoderProto::FROM_IR), context)},
      R"({"contents": [{"role": "user", "parts": [{"text": "Hi"}]}]})");

  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(request_headers_.getPathValue(), "/v1/models/gemini-2.5-flash:generateContent");
}

// A `v1beta` path names its version like any other, so a response binding can render it.
TEST_F(TranscoderFilterTest, GeminiV1BetaCapturesVersionForResponseBinding) {
  target_protocol_ = LLMProtocol::GeminiGenerateContent;
  request_headers_ = Http::TestRequestHeaderMapImpl{
      {":method", "POST"}, {":path", "/v1beta/models/gemini-2.5-pro:generateContent"}};
  setBinding(FilterStateKeys::BindingResponse,
             "/{version}/publishers/google/models/"
             "{model}:{generateContent|streamGenerateContent?alt=sse}");

  const AiFilterContext context = makeContext(LLMProtocol::GeminiGenerateContent);
  runDecodeChain(
      {std::make_shared<TranscoderFilter>(makeConfig(TranscoderProto::TO_IR), context),
       std::make_shared<TranscoderFilter>(makeConfig(TranscoderProto::FROM_IR), context)},
      R"({"contents": [{"role": "user", "parts": [{"text": "Hi"}]}]})");

  EXPECT_EQ(local_reply_code_, Http::Code::OK) << local_reply_details_;
  ASSERT_TRUE(status_.ok()) << status_;
  EXPECT_EQ(request_headers_.getPathValue(),
            "/v1beta/publishers/google/models/gemini-2.5-pro:generateContent");
}

TEST(UnflattenFieldsTest, JoinsPartialStringChunks) {
  const std::vector<FlattenJsonField> fields = {
      FlattenJsonField({"id"}, "msg_1"),
      FlattenJsonField({"content", size_t{0}, "text"}, "Hel", /*is_partial=*/true),
      FlattenJsonField({"content", size_t{0}, "text"}, "lo, ", /*is_partial=*/true),
      FlattenJsonField({"content", size_t{0}, "text"}, "world"),
      FlattenJsonField({"usage"}, nlohmann::json::object()),
  };
  EXPECT_EQ(unflattenFields(fields), nlohmann::json::parse(R"({
    "id": "msg_1",
    "content": [{"text": "Hello, world"}],
    "usage": {}
  })"));
}

TEST(UnflattenFieldsTest, CompleteStringReplacesRatherThanJoins) {
  // Only a partial chunk is continued: a complete string that lands where one already is (a
  // duplicate key) replaces it, as parsing the same JSON would.
  const std::vector<FlattenJsonField> fields = {
      FlattenJsonField({"model"}, "first"),
      FlattenJsonField({"model"}, "second"),
  };
  EXPECT_EQ(unflattenFields(fields), nlohmann::json::parse(R"({"model": "second"})"));
}

// ---------------------------------------------------------------------------
// Response golden tests.

// Response-side golden cases: every unary and SSE leg for every dialect, with the expected output
// the transcoder produces. The corpus lives in `testdata/response_goldens.json`.
//
// Each case runs one transcoder instance whose `response_handling` is the case's `handling`. The
// case's `dialect` is the non-IR side of that hop: the backend for `TO_IR`, the client for
// `FROM_IR`. SSE frames are written as `{"event": ..., "data": ...}`, where `data` is the parsed
// JSON payload, or a string for a payload that is not JSON (e.g. `[DONE]`).
//
// To regenerate the expected outputs after an intentional behavior change, run this test with
// `--test_env=TRANSCODER_GOLDEN_PRINT=1 --test_output=all`: every case prints its actual output on
// a `GOLDEN_ACTUAL` line, which can be copied into the corpus.
constexpr int64_t kStreamStartUnixSeconds = 1700000000;

LLMProtocol protocolFromName(absl::string_view name) {
  if (name == "OPENAI_CHAT_COMPLETIONS") {
    return LLMProtocol::OpenAiChatCompletions;
  }
  if (name == "ANTHROPIC_MESSAGES") {
    return LLMProtocol::AnthropicMessages;
  }
  if (name == "GEMINI_GENERATE_CONTENT") {
    return LLMProtocol::GeminiGenerateContent;
  }
  ADD_FAILURE() << "unknown dialect " << name;
  return LLMProtocol::Unspecified;
}

// Writes `frames` in SSE wire format.
std::string toSseWire(const nlohmann::json& frames) {
  std::string wire;
  for (const nlohmann::json& frame : frames) {
    if (frame.contains("event")) {
      absl::StrAppend(&wire, "event: ", frame["event"].get<std::string>(), "\n");
    }
    const nlohmann::json& data = frame["data"];
    absl::StrAppend(&wire, "data: ", data.is_string() ? data.get<std::string>() : data.dump(),
                    "\n\n");
  }
  return wire;
}

// Parses an SSE stream back into frames, the inverse of `toSseWire`.
nlohmann::json fromSseWire(absl::string_view raw_wire) {
  const std::string wire = absl::StrReplaceAll(raw_wire, {{"\r\n", "\n"}});
  nlohmann::json frames = nlohmann::json::array();
  for (absl::string_view block : absl::StrSplit(wire, "\n\n", absl::SkipEmpty())) {
    nlohmann::json frame = nlohmann::json::object();
    std::string data;
    bool has_data = false;
    for (absl::string_view line : absl::StrSplit(block, '\n', absl::SkipEmpty())) {
      if (absl::ConsumePrefix(&line, "event:")) {
        frame["event"] = std::string(absl::StripLeadingAsciiWhitespace(line));
      } else if (absl::ConsumePrefix(&line, "data:")) {
        absl::ConsumePrefix(&line, " ");
        if (has_data) {
          data.push_back('\n');
        }
        absl::StrAppend(&data, line);
        has_data = true;
      } else {
        frame["other"].push_back(std::string(line));
      }
    }
    if (has_data) {
      nlohmann::json parsed = nlohmann::json::parse(data, nullptr, /*allow_exceptions=*/false);
      frame["data"] = parsed.is_discarded() ? nlohmann::json(data) : std::move(parsed);
    }
    frames.push_back(std::move(frame));
  }
  return frames;
}

class TranscoderGoldenTest : public testing::Test {
public:
  TranscoderGoldenTest()
      : api_(Api::createApiForTest(time_system_)), dispatcher_(api_->allocateDispatcher("test")) {
    time_system_.setSystemTime(std::chrono::seconds(kStreamStartUnixSeconds));
  }

  // Runs one case and returns its output in the corpus's representation.
  nlohmann::json runCase(const nlohmann::json& golden) {
    const bool to_ir = golden["handling"] == "TO_IR";
    const LLMProtocol dialect = protocolFromName(golden["dialect"].get<std::string>());

    TranscoderProto proto;
    proto.set_response_handling(to_ir ? TranscoderProto::TO_IR : TranscoderProto::FROM_IR);
    absl::StatusOr<TranscodingEngine> engine = TranscodingEngine::createDefault();
    EXPECT_TRUE(engine.ok()) << engine.status();
    auto config = std::make_shared<const TranscoderFilterConfig>(proto, std::move(*engine),
                                                                 *stats_.rootScope());

    StreamInfo::StreamInfoImpl stream_info(api_->timeSource(), nullptr,
                                           StreamInfo::FilterState::LifeSpan::FilterChain);
    Http::TestRequestHeaderMapImpl request_headers{{":method", "POST"}, {":path", "/"}};
    const AiFilterContext context{stream_info, request_headers,
                                  /*request_protocol=*/
                                  to_ir ? LLMProtocol::OpenAiChatCompletions : dialect,
                                  /*request_payload_bytes=*/0,
                                  /*response_protocol=*/
                                  to_ir ? dialect : LLMProtocol::OpenAiChatCompletions};

    FilterManager manager({std::make_shared<TranscoderFilter>(config, context)});
    InMemoryExternalBufferFactory factory;
    FakeBridge bridge(*dispatcher_);
    BufferManager out(BufferManager::Config{}, factory, bridge);
    absl::Status status;
    bool done = false;
    const auto on_done = [&](absl::Status s) {
      status = std::move(s);
      done = true;
    };

    const bool sse = golden["kind"] == "sse";
    if (sse) {
      manager.startSseResponse(factory, bridge, out, on_done);
    } else {
      manager.startUnaryResponse(factory, bridge, out, on_done);
    }
    Buffer::OwnedImpl body(sse ? toSseWire(golden["input"]) : golden["input"].dump());
    manager.onResponseData(body, /*end_stream=*/true);
    for (int i = 0; i < 50 && !done; ++i) {
      dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
    }
    EXPECT_TRUE(done);
    EXPECT_TRUE(status.ok()) << status;

    const std::string wire = bridge.injected_.toString();
    out.onDestroy();
    return sse ? fromSseWire(wire) : nlohmann::json::parse(wire);
  }

  Event::SimulatedTimeSystem time_system_;
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  NiceMock<Stats::MockIsolatedStatsStore> stats_;
};

TEST_F(TranscoderGoldenTest, ResponsesMatchGoldens) {
  const std::string corpus = TestEnvironment::readFileToStringForTest(TestEnvironment::runfilesPath(
      "test/extensions/http/ai_filters/transcoder/testdata/response_goldens.json"));
  const nlohmann::json goldens = nlohmann::json::parse(corpus);
  ASSERT_TRUE(goldens.is_array());
  ASSERT_FALSE(goldens.empty());

  const bool print = std::getenv("TRANSCODER_GOLDEN_PRINT") != nullptr;
  for (const nlohmann::json& golden : goldens) {
    const std::string name = golden["name"].get<std::string>();
    SCOPED_TRACE(name);
    const nlohmann::json actual = runCase(golden);
    if (print) {
      std::cout << "GOLDEN_ACTUAL\t" << name << "\t" << actual.dump() << std::endl;
    }
    EXPECT_EQ(actual, golden["expected"])
        << "actual:   " << actual.dump() << "\nexpected: " << golden["expected"].dump();
  }
}

// Fields as JSON, to compare and print them. Compared as dumps so that a number's type counts.
std::string describeFields(const std::vector<FlattenJsonField>& fields) {
  nlohmann::json out = nlohmann::json::array();
  for (const FlattenJsonField& field : fields) {
    nlohmann::json path = nlohmann::json::array();
    for (const FieldPathSegment& seg : field.field_path()) {
      if (absl::holds_alternative<std::string>(seg)) {
        path.push_back(absl::get<std::string>(seg));
      } else {
        path.push_back(absl::get<size_t>(seg));
      }
    }
    out.push_back({{"path", path}, {"node", field.node()}, {"partial", field.is_partial()}});
  }
  return out.dump();
}

// The filter hands the next filter `flattenJson()` of a transcoded unary body in place of what
// `FlatteningJsonDecoder` would decode from its serialization, so the two must agree exactly: on
// every document in the corpus, and on the shapes the corpus lacks.
TEST(TranscoderFlattenJsonTest, MatchesDecoderOnSerializedDocument) {
  const std::string corpus = TestEnvironment::readFileToStringForTest(TestEnvironment::runfilesPath(
      "test/extensions/http/ai_filters/transcoder/testdata/response_goldens.json"));
  std::vector<nlohmann::json> documents;
  for (const nlohmann::json& golden : nlohmann::json::parse(corpus)) {
    documents.push_back(golden["input"]);
    documents.push_back(golden["expected"]);
  }
  for (const char* edge : {
           R"({})",
           R"([])",
           R"("text")",
           R"(7)",
           R"(null)",
           R"({"a": {}, "b": [], "c": [{}, [], [[]]], "d": {"e": {"f": {}}}})",
           R"({"int": -3, "uint": 18446744073709551615, "float": 1.5, "whole_float": 2.0})",
           R"({"s": "quote \" backslash \\ newline \n tab \t unicode \u00e9 \ud83d\ude00"})",
           R"({"z": 1, "a": 2, "m": [true, false, null]})",
       }) {
    documents.push_back(nlohmann::json::parse(edge));
  }

  for (const nlohmann::json& document : documents) {
    SCOPED_TRACE(document.dump());
    FlatteningJsonDecoder decoder;
    Buffer::OwnedImpl serialized(document.dump());
    absl::StatusOr<std::vector<FlattenJsonField>> decoded =
        decoder.onData(serialized, /*end_stream=*/true);
    ASSERT_TRUE(decoded.ok()) << decoded.status();
    const std::vector<FlattenJsonField> flattened = flattenJson(document);
    EXPECT_EQ(describeFields(flattened), describeFields(*decoded));
    EXPECT_EQ(unflattenFields(flattened), document);
  }
}

} // namespace
} // namespace Transcoder
} // namespace AiFilters
} // namespace Extensions
} // namespace Envoy
