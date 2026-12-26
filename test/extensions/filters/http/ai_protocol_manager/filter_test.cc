#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "envoy/data/ai/v3/token_usage.pb.h"
#include "envoy/extensions/filters/http/ai_protocol_manager/v3/ai_protocol_manager.pb.h"
#include "envoy/http/codes.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/coroutine/leaf_awaitable.h"
#include "source/common/coroutine/status_macros.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter_state.h"
#include "source/extensions/filters/http/ai_protocol_manager/external_buffer_impl.h"
#include "source/extensions/filters/http/ai_protocol_manager/filter.h"
#include "source/extensions/filters/http/ai_protocol_manager/serializer.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/stats/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "nlohmann/json.hpp"

using testing::NiceMock;

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {
namespace {

// Wraps the in-memory store and records each write's size and end_stream flag.
class RecordingExternalBufferFactory : public ExternalBufferFactory {
public:
  struct Write {
    uint64_t size;
    bool end_stream;
  };

  using ExternalBufferFactory::createBuffer;
  ExternalBufferPtr createBuffer(Event::Dispatcher& dispatcher) override {
    return std::make_unique<RecordingBuffer>(inner_.createBuffer(dispatcher), writes_);
  }

  std::vector<Write> writes_;

private:
  class RecordingBuffer : public ExternalBuffer {
  public:
    RecordingBuffer(ExternalBufferPtr inner, std::vector<Write>& writes)
        : inner_(std::move(inner)), writes_(writes) {}
    void write(Buffer::InstancePtr data, bool end_stream, WriteCallback cb) override {
      writes_.push_back({data->length(), end_stream});
      inner_->write(std::move(data), end_stream, std::move(cb));
    }
    void read(uint64_t offset, uint64_t length, ReadCallback cb) override {
      inner_->read(offset, length, std::move(cb));
    }
    uint64_t length() const override { return inner_->length(); }

  private:
    ExternalBufferPtr inner_;
    std::vector<Write>& writes_;
  };

  InMemoryExternalBufferFactory inner_;
};

class TrackedSchedulableCallback : public NiceMock<Event::MockSchedulableCallback> {
public:
  TrackedSchedulableCallback(Event::MockDispatcher* dispatcher, std::function<void()> cb,
                             NiceMock<Event::MockSchedulableCallback>** slot = nullptr)
      : NiceMock<Event::MockSchedulableCallback>(dispatcher, std::move(cb)), slot_(slot) {}

  ~TrackedSchedulableCallback() override {
    *alive_ = false;
    if (slot_ != nullptr && *slot_ == this) {
      *slot_ = nullptr;
    }
  }

  std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};

private:
  NiceMock<Event::MockSchedulableCallback>** slot_{nullptr};
};

class AiProtocolManagerFilterTest : public testing::Test {
public:
  AiProtocolManagerFilterTest() {
    // Capture the upstream watermark callbacks the filter registers so tests can
    // simulate upstream back-pressure.
    ON_CALL(callbacks_, addUpstreamWatermarkCallbacks(testing::_))
        .WillByDefault([this](Http::UpstreamWatermarkCallbacks& cb) { watermark_cb_ = &cb; });
    ON_CALL(callbacks_, removeUpstreamWatermarkCallbacks(testing::_))
        .WillByDefault([this](Http::UpstreamWatermarkCallbacks&) { watermark_cb_ = nullptr; });
    createFilter();
    // The in-memory buffer delivers completions via dispatcher.post(). Capture
    // those callbacks so the test can run the event loop deterministically.
    ON_CALL(callbacks_.dispatcher_, post(testing::_)).WillByDefault([this](Event::PostCb cb) {
      posted_.push_back(std::move(cb));
    });
    ON_CALL(callbacks_, injectDecodedDataToFilterChain(testing::_, testing::_))
        .WillByDefault([this](Buffer::Instance& data, bool end_stream) {
          injected_.add(data);
          injected_end_stream_ = end_stream;
          ++inject_calls_;
          // Simulate upstream back-pressure arising mid-replay: when configured,
          // raise the watermark right after the Nth injected chunk.
          if (watermark_cb_ != nullptr && inject_calls_ == raise_watermark_at_inject_) {
            watermark_cb_->onAboveWriteBufferHighWatermark();
          }
        });
    // Capture continueDecoding() so trailer-terminated streams can assert the
    // held trailers are released after the replayed body.
    ON_CALL(callbacks_, continueDecoding()).WillByDefault([this]() { ++continue_calls_; });
    // Capture local replies so rejection tests can assert code and details.
    ON_CALL(callbacks_, sendLocalReply(testing::_, testing::_, testing::_, testing::_, testing::_))
        .WillByDefault([this](Http::Code code, absl::string_view,
                              std::function<void(Http::ResponseHeaderMap&)>,
                              const std::optional<Grpc::Status::GrpcStatus>,
                              absl::string_view details) {
          local_reply_code_ = code;
          local_reply_details_ = std::string(details);
          ++local_reply_calls_;
        });
    // ChainWriter creates its replay callback on its first replay/inject, so the mock is
    // manufactured on demand rather than armed up front. replay_cb_ stays null for a stream that
    // never replays.
    auto make_schedulable_cb =
        [this](Event::MockDispatcher& dispatcher, std::function<void()> cb,
               NiceMock<Event::MockSchedulableCallback>** slot) -> Event::SchedulableCallback* {
      auto* scb = new TrackedSchedulableCallback(&dispatcher, cb, slot);
      if (slot != nullptr) {
        *slot = scb;
      }
      ON_CALL(*scb, scheduleCallbackCurrentIteration())
          .WillByDefault([this, scb, alive = scb->alive_, cb]() {
            scb->enabled_ = true;
            posted_.push_back([scb, alive, cb]() {
              if (*alive && scb->enabled_) {
                scb->enabled_ = false;
                cb();
              }
            });
          });
      ON_CALL(*scb, scheduleCallbackNextIteration())
          .WillByDefault([this, scb, alive = scb->alive_, cb]() {
            scb->enabled_ = true;
            posted_.push_back([scb, alive, cb]() {
              if (*alive && scb->enabled_) {
                scb->enabled_ = false;
                cb();
              }
            });
          });
      return scb;
    };
    ON_CALL(callbacks_.dispatcher_, createSchedulableCallback_(testing::_))
        .WillByDefault([make_schedulable_cb, this](std::function<void()> cb) {
          return make_schedulable_cb(callbacks_.dispatcher_, std::move(cb), &replay_cb_);
        });
    ON_CALL(encoder_callbacks_.dispatcher_, post(testing::_))
        .WillByDefault([this](Event::PostCb cb) { posted_.push_back(std::move(cb)); });
    ON_CALL(encoder_callbacks_.dispatcher_, createSchedulableCallback_(testing::_))
        .WillByDefault([make_schedulable_cb, this](std::function<void()> cb) {
          return make_schedulable_cb(encoder_callbacks_.dispatcher_, std::move(cb), nullptr);
        });
    ON_CALL(encoder_callbacks_, injectEncodedDataToFilterChain(testing::_, testing::_))
        .WillByDefault([this](Buffer::Instance& data, bool end_stream) {
          encoded_injected_.add(data);
          encoded_injected_end_stream_ = end_stream;
          ++encoded_inject_calls_;
        });
    ON_CALL(encoder_callbacks_, continueEncoding()).WillByDefault([this]() {
      ++encode_continue_calls_;
    });
    ON_CALL(encoder_callbacks_,
            sendLocalReply(testing::_, testing::_, testing::_, testing::_, testing::_))
        .WillByDefault([this](Http::Code code, absl::string_view,
                              std::function<void(Http::ResponseHeaderMap&)>,
                              const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
          encode_local_reply_code_ = code;
          ++encode_local_reply_calls_;
        });
  }

  // Run at trace so debug/trace-log argument expressions execute too.
  LogLevelSetter log_level_setter_{spdlog::level::trace};

  // A test wanting a different filter-level config calls this again first. A
  // zero inline string threshold leaves the field unset, so the default applies.
  void createFilter(bool parse_unconfigured_routes = false,
                    uint32_t inline_string_threshold_bytes = 0,
                    std::optional<uint32_t> max_in_memory_bytes = std::nullopt) {
    if (filter_ != nullptr) {
      filter_->onDestroy();
    }
    envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager proto;
    proto.mutable_request_handling()->set_parse_unconfigured_routes(parse_unconfigured_routes);
    if (inline_string_threshold_bytes != 0) {
      proto.mutable_request_handling()
          ->mutable_limits()
          ->mutable_inline_string_threshold_bytes()
          ->set_value(inline_string_threshold_bytes);
    }
    if (max_in_memory_bytes.has_value()) {
      proto.mutable_request_handling()->mutable_limits()->mutable_max_in_memory_bytes()->set_value(
          *max_in_memory_bytes);
    }
    filter_ = std::make_unique<AiProtocolManagerFilter>(std::make_shared<const FilterConfig>(
        proto, *stats_store_.rootScope(), AiFilterFactories{}, factory_));
    filter_->setDecoderFilterCallbacks(callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
  }

  // Parses unconfigured routes too, so a test can show the chain runs there.
  void createFilterWithAiFilters(
      AiFilterFactories ai_filter_factories,
      envoy::extensions::filters::http::ai_protocol_manager::v3::RequestHandling::
          BodyReserialization reserialize_body =
              envoy::extensions::filters::http::ai_protocol_manager::v3::RequestHandling::ALWAYS) {
    if (filter_ != nullptr) {
      filter_->onDestroy();
    }
    envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager proto;
    proto.mutable_request_handling()->set_parse_unconfigured_routes(true);
    proto.mutable_request_handling()->set_reserialize_body(reserialize_body);
    filter_ = std::make_unique<AiProtocolManagerFilter>(std::make_shared<const FilterConfig>(
        proto, *stats_store_.rootScope(), std::move(ai_filter_factories), factory_));
    filter_->setDecoderFilterCallbacks(callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
  }

  // decodeHeaders() for a stream the filter is expected to engage on.
  Http::FilterHeadersStatus decodeHeadersEngaging() {
    request_headers_ = requestHeaders();
    return filter_->decodeHeaders(request_headers_, /*end_stream=*/false);
  }

  // Engages the filter where the payload is not what the test is about:
  // parse_unconfigured_routes offloads and replays whether or not the body
  // parses.
  void engageIgnoringPayload() {
    createFilter(/*parse_unconfigured_routes=*/true);
    ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);
  }

  Http::FilterHeadersStatus decodeHeadersUnconfigured(Http::TestRequestHeaderMapImpl headers) {
    createFilter(/*parse_unconfigured_routes=*/true);
    return filter_->decodeHeaders(headers, /*end_stream=*/false);
  }

  // A route declaring a Chat Completions endpoint.
  static PerRouteProto chatRoute() {
    PerRouteProto proto;
    proto.mutable_request()->set_llm_protocol(envoy::type::ai::v3::OPENAI_CHAT_COMPLETIONS);
    return proto;
  }

  // Attaches a per-route config declaring the route an AI endpoint with a
  // request payload for the filter to hold.
  void setRouteConfig() { setRouteConfig(chatRoute()); }
  void setRouteConfig(const PerRouteProto& proto) {
    route_config_ = RouteConfig::create(proto).value();
    ON_CALL(callbacks_, mostSpecificPerFilterConfig())
        .WillByDefault(testing::Return(route_config_.get()));
    ON_CALL(encoder_callbacks_, mostSpecificPerFilterConfig())
        .WillByDefault(testing::Return(route_config_.get()));
  }

  // A valid chat-completions payload whose `model` sits between the default
  // 1KiB inline-string threshold and 4KiB, so which side of the threshold it
  // lands on is the configured value's doing.
  static std::string oversizedModelPayload() {
    return R"({"model":")" + std::string(2000, 'm') +
           R"(","messages":[{"role":"user","content":"hi"}]})";
  }

  static Http::TestRequestHeaderMapImpl requestHeaders() {
    // Best-effort parsing gates on a JSON content type.
    return Http::TestRequestHeaderMapImpl{
        {":method", "POST"}, {":path", "/chat/completions"}, {"content-type", "application/json"}};
  }

  // The filter's bridges and IngestionBufferManager instances require onDestroy() before
  // destruction (see ingestion_buffer_manager.h); Envoy guarantees that in production, so drive it
  // here to detach decode_ingestion_buffer_manager_ before ~filter_ frees it. Idempotent, so tests
  // that already called onDestroy() are fine.
  void TearDown() override { filter_->onDestroy(); }

  // Run all posted callbacks, including ones enqueued while draining.
  void drain() {
    while (!posted_.empty()) {
      Event::PostCb cb = std::move(posted_.front());
      posted_.pop_front();
      cb();
    }
  }

  uint64_t counterValue(const std::string& name) {
    const auto counter = TestUtility::findCounter(stats_store_, "ai_protocol_manager." + name);
    return counter != nullptr ? counter->value() : 0;
  }

  std::deque<Event::PostCb> posted_;
  NiceMock<Stats::MockIsolatedStatsStore> stats_store_;
  ExternalBufferFactorySharedPtr factory_{std::make_shared<InMemoryExternalBufferFactory>()};
  FilterConfigSharedPtr config_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  Http::UpstreamWatermarkCallbacks* watermark_cb_{};
  // Owned by the manager the filter builds; present so createSchedulableCallback()
  // returns a usable callback during construction.
  NiceMock<Event::MockSchedulableCallback>* replay_cb_{nullptr};
  std::unique_ptr<RouteConfig> route_config_;
  std::unique_ptr<AiProtocolManagerFilter> filter_;
  Http::TestRequestHeaderMapImpl request_headers_;

  Buffer::OwnedImpl injected_;
  bool injected_end_stream_{false};
  int inject_calls_{0};
  int continue_calls_{0};
  int raise_watermark_at_inject_{0}; // 0 = never.
  int local_reply_calls_{0};
  std::optional<Http::Code> local_reply_code_;
  std::string local_reply_details_;

  Buffer::OwnedImpl encoded_injected_;
  bool encoded_injected_end_stream_{false};
  int encoded_inject_calls_{0};
  int encode_continue_calls_{0};
  int encode_local_reply_calls_{0};
  std::optional<Http::Code> encode_local_reply_code_;
};

// With a payload to inspect, iteration pauses so the rest of the chain does not
// see the headers until it is offloaded.
TEST_F(AiProtocolManagerFilterTest, HoldsHeadersWhenBodyFollows) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);
}

// A headers-only request has no payload to inspect, so the headers flow
// immediately; holding them would deadlock since no body drives the release.
TEST_F(AiProtocolManagerFilterTest, PassesHeadersOnlyRequest) {
  Http::TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/healthz"}};
  EXPECT_EQ(filter_->decodeHeaders(headers, true), Http::FilterHeadersStatus::Continue);
}

// Headers held during decodeHeaders() are released when replay begins: the body
// is offloaded while iteration is paused, then injected back to the chain.
TEST_F(AiProtocolManagerFilterTest, ReleasesHeldHeadersOnReplay) {
  engageIgnoringPayload();

  Buffer::OwnedImpl body("{\"messages\":[\"hi\"]}");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_GE(inject_calls_, 1);
  EXPECT_TRUE(injected_end_stream_);
  EXPECT_EQ(injected_.toString(), "{\"messages\":[\"hi\"]}");
}

// The body is offloaded chunk-by-chunk and replayed verbatim once end_stream is
// seen, with end_stream propagated on the final injected frame.
TEST_F(AiProtocolManagerFilterTest, OffloadsAndReplaysBody) {
  engageIgnoringPayload();
  Buffer::OwnedImpl chunk1("{\"messages\":");
  EXPECT_EQ(filter_->decodeData(chunk1, false), Http::FilterDataStatus::StopIterationNoBuffer);
  Buffer::OwnedImpl chunk2("[\"hi\"]}");
  EXPECT_EQ(filter_->decodeData(chunk2, true), Http::FilterDataStatus::StopIterationNoBuffer);

  // Nothing has been replayed yet: writes and replay are all asynchronous.
  EXPECT_EQ(inject_calls_, 0);

  drain();

  EXPECT_GE(inject_calls_, 1);
  EXPECT_TRUE(injected_end_stream_);
  EXPECT_EQ(injected_.toString(), "{\"messages\":[\"hi\"]}");
}

// A body that arrives in a single end_stream frame is still round-tripped.
TEST_F(AiProtocolManagerFilterTest, SingleFrameBody) {
  engageIgnoringPayload();
  Buffer::OwnedImpl body("{}");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_TRUE(injected_end_stream_);
  EXPECT_EQ(injected_.toString(), "{}");
}

// An empty terminal frame has no payload to forward, so decodeData() lets the held headers and
// empty terminal frame continue directly without launching replay.
TEST_F(AiProtocolManagerFilterTest, EmptyBody) {
  engageIgnoringPayload();
  Buffer::OwnedImpl empty;
  EXPECT_EQ(filter_->decodeData(empty, true), Http::FilterDataStatus::Continue);

  EXPECT_EQ(inject_calls_, 0);
  EXPECT_TRUE(posted_.empty());
}

// A payload larger than the replay chunk size is streamed back in multiple
// bounded frames and reassembles to the original bytes.
TEST_F(AiProtocolManagerFilterTest, LargePayloadReplayedInChunks) {
  engageIgnoringPayload();
  const std::string big(200 * 1024, 'x'); // > ReadChunkSize (64KiB)
  Buffer::OwnedImpl body(big);
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_GT(inject_calls_, 1);
  EXPECT_TRUE(injected_end_stream_);
  EXPECT_EQ(injected_.length(), big.size());
  EXPECT_EQ(injected_.toString(), big);
}

// A last frame with end_stream reaches the store as one write carrying end_stream.
TEST_F(AiProtocolManagerFilterTest, FinalFrameEndStreamReachesStoreInOneWrite) {
  auto recording = std::make_shared<RecordingExternalBufferFactory>();
  factory_ = recording;
  engageIgnoringPayload();

  const std::string chunk(64 * 1024, 'x'); // At the write flush threshold.
  Buffer::OwnedImpl body(chunk);
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  ASSERT_EQ(recording->writes_.size(), 1);
  EXPECT_EQ(recording->writes_[0].size, chunk.size());
  EXPECT_TRUE(recording->writes_[0].end_stream);
  EXPECT_TRUE(injected_end_stream_);
  EXPECT_EQ(injected_.toString(), chunk);
}

// Destroying the filter mid-flight cancels pending callbacks; no replay occurs.
TEST_F(AiProtocolManagerFilterTest, DestroyBeforeReplay) {
  engageIgnoringPayload();
  Buffer::OwnedImpl body("payload");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  filter_->onDestroy();
  drain();

  EXPECT_EQ(inject_calls_, 0);
}

// The filter registers for upstream watermark callbacks so it can observe
// upstream back-pressure during replay.
TEST_F(AiProtocolManagerFilterTest, RegistersUpstreamWatermarkCallbacks) {
  engageIgnoringPayload();
  EXPECT_NE(watermark_cb_, nullptr);
}

// When the downstream chain (toward upstream) is backed up before replay starts,
// no data is injected until the back-pressure is released.
TEST_F(AiProtocolManagerFilterTest, ReplayPausesUnderUpstreamBackPressure) {
  engageIgnoringPayload();
  const std::string big(200 * 1024, 'x'); // > ReadChunkSize, multiple chunks.
  Buffer::OwnedImpl body(big);
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);

  // Upstream signals back-pressure before replay begins.
  ASSERT_NE(watermark_cb_, nullptr);
  watermark_cb_->onAboveWriteBufferHighWatermark();

  // Draining completes the write and starts replay, but replay is paused: no
  // chunk is read or injected while the high watermark is held.
  drain();
  EXPECT_EQ(inject_calls_, 0);
  EXPECT_FALSE(injected_end_stream_);

  // Releasing back-pressure schedules the resume off the watermark callback stack
  // (deferred so we never read/inject reentrantly from within it); firing the
  // continuation runs replay to completion.
  watermark_cb_->onBelowWriteBufferLowWatermark();
  ASSERT_TRUE(replay_cb_->enabled());
  replay_cb_->invokeCallback();
  drain();
  EXPECT_TRUE(injected_end_stream_);
  EXPECT_EQ(injected_.length(), big.size());
  EXPECT_EQ(injected_.toString(), big);
}

// Back-pressure arising mid-replay (the upstream fills as we inject) halts the
// synchronous read loop, and replay resumes when it clears.
TEST_F(AiProtocolManagerFilterTest, ReplayResumesMidStream) {
  engageIgnoringPayload();
  const std::string big(200 * 1024, 'x'); // 4 chunks of 64KiB + remainder.
  // Upstream backs up right after the first replayed chunk; the loop must then
  // stop until it is released.
  raise_watermark_at_inject_ = 1;
  Buffer::OwnedImpl body(big);
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);

  // Append completes, replay injects one chunk, then pauses on the watermark
  // raised during that inject.
  drain();
  EXPECT_EQ(inject_calls_, 1);
  EXPECT_FALSE(injected_end_stream_);
  EXPECT_LT(injected_.length(), big.size());

  // Release back-pressure; the resume is scheduled off the watermark callback
  // stack (deferred to avoid reentrant read/inject) and the continuation runs
  // replay to completion.
  ASSERT_NE(watermark_cb_, nullptr);
  watermark_cb_->onBelowWriteBufferLowWatermark();
  ASSERT_TRUE(replay_cb_->enabled());
  replay_cb_->invokeCallback();
  drain();
  EXPECT_TRUE(injected_end_stream_);
  EXPECT_EQ(injected_.toString(), big);
}

// High watermark callbacks can nest (stream + connection); replay resumes only
// after a matching number of low-watermark callbacks.
TEST_F(AiProtocolManagerFilterTest, NestedWatermarksRequireBalancedRelease) {
  engageIgnoringPayload();
  const std::string big(200 * 1024, 'x');
  Buffer::OwnedImpl body(big);
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);

  ASSERT_NE(watermark_cb_, nullptr);
  watermark_cb_->onAboveWriteBufferHighWatermark();
  watermark_cb_->onAboveWriteBufferHighWatermark();
  drain();
  EXPECT_EQ(inject_calls_, 0);

  // One release is not enough to resume.
  watermark_cb_->onBelowWriteBufferLowWatermark();
  drain();
  EXPECT_EQ(inject_calls_, 0);
  EXPECT_FALSE(injected_end_stream_);

  // Balanced release schedules the resume off the watermark callback stack; the
  // continuation runs replay to completion.
  watermark_cb_->onBelowWriteBufferLowWatermark();
  ASSERT_TRUE(replay_cb_->enabled());
  replay_cb_->invokeCallback();
  drain();
  EXPECT_TRUE(injected_end_stream_);
  EXPECT_EQ(injected_.toString(), big);
}

// A request whose body is terminated by trailers (last data frame has
// end_stream=false; the trailers carry END_STREAM) is not stuck: the body is
// replayed (final frame end_stream=false) and the held trailers are released
// via continueDecoding() once the body has been injected.
TEST_F(AiProtocolManagerFilterTest, TrailerTerminatedStream) {
  engageIgnoringPayload();
  Buffer::OwnedImpl body("{\"messages\":[\"hi\"]}");
  EXPECT_EQ(filter_->decodeData(body, false), Http::FilterDataStatus::StopIterationNoBuffer);
  Http::TestRequestTrailerMapImpl trailers{{"x-trailer", "1"}};
  EXPECT_EQ(filter_->decodeTrailers(trailers), Http::FilterTrailersStatus::StopIteration);

  EXPECT_EQ(inject_calls_, 0);
  EXPECT_EQ(continue_calls_, 0);

  drain();

  EXPECT_GE(inject_calls_, 1);
  EXPECT_FALSE(injected_end_stream_);
  EXPECT_EQ(injected_.toString(), "{\"messages\":[\"hi\"]}");
  EXPECT_EQ(continue_calls_, 1);
}

// A trailer-only request (headers + trailers, no body) has nothing to offload, so
// the trailers flow immediately (Continue) and nothing is injected or held.
TEST_F(AiProtocolManagerFilterTest, TrailersWithoutBody) {
  engageIgnoringPayload();

  Http::TestRequestTrailerMapImpl trailers{{"x-trailer", "1"}};
  EXPECT_EQ(filter_->decodeTrailers(trailers), Http::FilterTrailersStatus::Continue);
  drain();

  EXPECT_EQ(inject_calls_, 0);
  EXPECT_EQ(continue_calls_, 0);
}

// ---------------------------------------------------------------------------
// Encode-path (response handling) tests. The encode path is independent of the
// decode-path offload machinery: no decoder callbacks are needed.

class AiProtocolManagerFilterResponseTest : public testing::Test {
public:
  // Build a filter whose config enables token-usage extraction on every route
  // (optionally from yaml overriding the TokenUsageExtraction fields). Route
  // scoping itself is exercised by the RouteScoping tests below, which build
  // their config through setupWithProto().
  void setup(const std::string& token_usage_yaml = "{}") {
    envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager proto_config;
    TestUtility::loadFromYaml(
        fmt::format("response_handling: {{token_usage: {}}}", token_usage_yaml), proto_config);
    proto_config.mutable_response_handling()
        ->mutable_token_usage()
        ->set_include_unconfigured_routes(true);
    setupWithProto(proto_config);
  }

  // Attaches a per-route config on the encode path.
  void setEncodeRouteConfig(const PerRouteProto& proto) {
    route_config_ = RouteConfig::create(proto).value();
    ON_CALL(encoder_callbacks_, mostSpecificPerFilterConfig())
        .WillByDefault(testing::Return(route_config_.get()));
  }

  void
  setupWithProto(const envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager&
                     proto_config) {
    metadata_writes_.clear();
    typed_metadata_writes_.clear();
    config_ = std::make_shared<FilterConfig>(proto_config, *stats_store_.rootScope(),
                                             AiFilterFactories{}, factory_);
    filter_ = std::make_unique<AiProtocolManagerFilter>(config_);
    // A stream filter receives both callback sets in production; encode-path
    // code may rely on the decoder callbacks (e.g. the buffer memory account).
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
    filter_->setEncoderFilterCallbacks(encoder_callbacks_);
    ON_CALL(encoder_callbacks_.stream_info_, setDynamicMetadata(testing::_, testing::_))
        .WillByDefault([this](const std::string& ns, const Protobuf::Struct& value) {
          metadata_writes_.emplace_back(ns, value);
        });
    ON_CALL(encoder_callbacks_.stream_info_, setDynamicTypedMetadata(testing::_, testing::_))
        .WillByDefault([this](const std::string& ns, const Protobuf::Any& value) {
          typed_metadata_writes_.emplace_back(ns, value);
        });
    ON_CALL(encoder_callbacks_, addEncodedTrailers())
        .WillByDefault([this]() -> Http::ResponseTrailerMap& {
          added_trailers_++;
          if (!synthesized_trailers_) {
            synthesized_trailers_ = std::make_unique<Http::TestResponseTrailerMapImpl>();
          }
          return *synthesized_trailers_;
        });
  }

  void TearDown() override {
    // Only typed metadata is published; an untyped write anywhere is a bug.
    EXPECT_TRUE(metadata_writes_.empty());
    if (filter_ != nullptr) {
      filter_->onDestroy();
    }
  }

  // Send a 200 response header with the given content type.
  void sendHeaders(absl::string_view content_type, absl::string_view status = "200") {
    Http::TestResponseHeaderMapImpl headers{{":status", std::string(status)},
                                            {"content-type", std::string(content_type)}};
    EXPECT_EQ(filter_->encodeHeaders(headers, false), Http::FilterHeadersStatus::Continue);
  }

  // Send one response body frame; asserts pass-through leaves the bytes intact.
  void sendData(absl::string_view body, bool end_stream) {
    Buffer::OwnedImpl data(body);
    EXPECT_EQ(filter_->encodeData(data, end_stream), Http::FilterDataStatus::Continue);
    EXPECT_EQ(data.toString(), body); // Observe-only: the response is never modified.
  }

  uint64_t counterValue(const std::string& name) {
    const auto counter = TestUtility::findCounter(stats_store_, "ai_protocol_manager." + name);
    return counter != nullptr ? counter->value() : 0;
  }

  // The authoritative typed record.
  std::optional<envoy::data::ai::v3::TokenUsage>
  singleTypedWrite(const std::string& expected_namespace) {
    if (typed_metadata_writes_.size() != 1 ||
        typed_metadata_writes_[0].first != expected_namespace) {
      return std::nullopt;
    }
    envoy::data::ai::v3::TokenUsage typed;
    if (!typed_metadata_writes_[0].second.UnpackTo(&typed)) {
      return std::nullopt;
    }
    return typed;
  }

  // Run at trace so debug/trace-log argument expressions execute too.
  LogLevelSetter log_level_setter_{spdlog::level::trace};

  NiceMock<Stats::MockIsolatedStatsStore> stats_store_;
  ExternalBufferFactorySharedPtr factory_{std::make_shared<InMemoryExternalBufferFactory>()};
  FilterConfigSharedPtr config_;
  std::unique_ptr<RouteConfig> route_config_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  std::unique_ptr<AiProtocolManagerFilter> filter_;
  std::vector<std::pair<std::string, Protobuf::Struct>> metadata_writes_;
  std::vector<std::pair<std::string, Protobuf::Any>> typed_metadata_writes_;
  int added_trailers_{0};
  Http::ResponseTrailerMapPtr synthesized_trailers_;
};

// An SSE response is teed, usage extracted, and published at end of stream
// under the default namespace, while every frame passes through untouched.
TEST_F(AiProtocolManagerFilterResponseTest, SseUsagePublishedAtEndOfStream) {
  setup();
  sendHeaders("text/event-stream");
  sendData("data: {\"object\":\"chat.completion.chunk\",\"model\":\"gpt-4o\","
           "\"choices\":[{\"delta\":{\"content\":\"hi\"}}],\"usage\":null}\n\n",
           false);
  sendData("data: {\"object\":\"chat.completion.chunk\",\"model\":\"gpt-4o\",\"choices\":[],"
           "\"usage\":{\"prompt_tokens\":19,\"completion_tokens\":10,\"total_tokens\":29}}\n\n",
           false);
  sendData("data: [DONE]\n\n", true);

  EXPECT_EQ(counterValue("token_usage_found"), 1);
  EXPECT_EQ(counterValue("token_usage_total_mismatch"), 0);

  const auto typed = singleTypedWrite("envoy.ai.token_usage");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->llm_protocol(), envoy::type::ai::v3::OPENAI_CHAT_COMPLETIONS);
  // The provider total is always preserved, agreeing or not.
  EXPECT_EQ(typed->model(), "gpt-4o");
  EXPECT_EQ(typed->input_tokens().value(), 19);
  EXPECT_EQ(typed->output_tokens().value(), 10);
  EXPECT_EQ(typed->total_tokens().value(), 29);
  EXPECT_EQ(typed->provider_total_tokens().value(), 29);
  EXPECT_FALSE(typed->has_input_token_details());
  EXPECT_FALSE(typed->has_output_token_details());
  EXPECT_EQ(typed->extraction_status(), envoy::data::ai::v3::TokenUsage::COMPLETE);
}

// A degraded stream -- some usage extracted, then an event over the cap --
// still publishes at clean end of stream, but flags the counts as partial so
// a consumer can tell the emitted values may be stale (e.g. an earlier
// cumulative snapshot) rather than final.
TEST_F(AiProtocolManagerFilterResponseTest, PartialUsageReportsExtractionStatus) {
  envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager proto_config;
  auto* token_usage = proto_config.mutable_response_handling()->mutable_token_usage();
  token_usage->set_include_unconfigured_routes(true);
  token_usage->mutable_limits()->mutable_max_sse_event_size()->set_value(256);
  setupWithProto(proto_config);
  sendHeaders("text/event-stream");
  // An early cumulative Gemini snapshot extracts normally.
  sendData("data: {\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"a\"}]}}],"
           "\"usageMetadata\":{\"promptTokenCount\":6,\"candidatesTokenCount\":16,"
           "\"totalTokenCount\":22}}\n\n",
           false);
  // The larger final snapshot exceeds max_event_size and is skipped.
  sendData("data: {\"pad\":\"" + std::string(500, 'x') +
               "\",\"usageMetadata\":{\"promptTokenCount\":6,"
               "\"candidatesTokenCount\":149,\"totalTokenCount\":155}}\n\n",
           true);

  const auto typed = singleTypedWrite("envoy.ai.token_usage");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->total_tokens().value(), 22); // Stale snapshot.
  EXPECT_EQ(typed->extraction_status(), envoy::data::ai::v3::TokenUsage::PARTIAL);
  EXPECT_EQ(counterValue("sse_event_too_large"), 1);
}

// A JSON response whose content-length already exceeds the inspection cap is
// abandoned up front -- nothing is buffered or parsed -- and publishes the
// same status-only FAILED record the incrementally-discovered case does,
// carrying the configured wire API rather than UNSPECIFIED.
TEST_F(AiProtocolManagerFilterResponseTest, ContentLengthOverCapFailsExtraction) {
  envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager proto_config;
  auto* token_usage = proto_config.mutable_response_handling()->mutable_token_usage();
  token_usage->set_include_unconfigured_routes(true);
  token_usage->set_default_llm_protocol(envoy::type::ai::v3::ANTHROPIC_MESSAGES);
  token_usage->mutable_limits()->mutable_max_json_body_size()->set_value(64);
  setupWithProto(proto_config);
  Http::TestResponseHeaderMapImpl headers{
      {":status", "200"}, {"content-type", "application/json"}, {"content-length", "100"}};
  EXPECT_EQ(filter_->encodeHeaders(headers, false), Http::FilterHeadersStatus::Continue);
  sendData(std::string(100, 'x'), true); // Passes through untouched, uninspected.
  const auto typed = singleTypedWrite("envoy.ai.token_usage");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->extraction_status(), envoy::data::ai::v3::TokenUsage::FAILED);
  EXPECT_EQ(typed->llm_protocol(), envoy::type::ai::v3::ANTHROPIC_MESSAGES);
  EXPECT_EQ(counterValue("response_body_too_large"), 1);
  EXPECT_EQ(counterValue("response_parse_error"), 0); // Never buffered or parsed.
  EXPECT_EQ(counterValue("token_usage_failed"), 1);
}

// An empty JSON body delivered as a terminal DATA frame counts missing,
// exactly like the same nothing delivered as a headers-only response: the
// outcome does not depend on HTTP framing.
TEST_F(AiProtocolManagerFilterResponseTest, EmptyJsonBodyCountsMissing) {
  setup();
  sendHeaders("application/json");
  sendData("", /*end_stream=*/true);
  EXPECT_TRUE(typed_metadata_writes_.empty());
  EXPECT_EQ(counterValue("token_usage_missing"), 1);
  EXPECT_EQ(counterValue("token_usage_failed"), 0);
  EXPECT_EQ(counterValue("response_parse_error"), 0);
}

// An Anthropic in-band `error` event after usage has accumulated: the
// terminal usage update never arrives, so the record publishes as PARTIAL,
// never COMPLETE.
TEST_F(AiProtocolManagerFilterResponseTest, AnthropicStreamErrorMarksPartial) {
  setup();
  sendHeaders("text/event-stream");
  sendData("event: message_start\n"
           "data: {\"type\":\"message_start\",\"message\":{\"model\":\"claude-opus-5\","
           "\"usage\":{\"input_tokens\":2679,\"output_tokens\":3}}}\n\n",
           false);
  sendData("event: error\n"
           "data: {\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\"}}\n\n",
           true);

  const auto typed = singleTypedWrite("envoy.ai.token_usage");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->extraction_status(), envoy::data::ai::v3::TokenUsage::PARTIAL);
  EXPECT_EQ(typed->input_tokens().value(), 2679);
  EXPECT_EQ(counterValue("token_usage_partial"), 1);
}

// Complete extraction failure still publishes a status-only record: per-stream
// consumers must be able to distinguish "Envoy failed to extract" from "the
// provider supplied no usage" (which publishes nothing). The failing event
// here is an OpenAI Responses terminal event above the production 1MiB
// default cap -- a normal operational failure mode for long generations, not
// only an adversarial one.
TEST_F(AiProtocolManagerFilterResponseTest, ExtractionFailurePublishesStatusOnlyRecord) {
  setup(); // Default caps.
  sendHeaders("text/event-stream");
  // Detection locks from a small skipped-nothing chunk first.
  sendData("data: {\"object\":\"chat.completion.chunk\",\"model\":\"gpt-4o\","
           "\"choices\":[{\"delta\":{\"content\":\"hi\"}}],\"usage\":null}\n\n",
           false);
  // The only usage-bearing event exceeds the 1MiB default cap.
  sendData("data: {\"object\":\"chat.completion.chunk\",\"pad\":\"" +
               std::string(1024 * 1024 + 4096, 'x') +
               "\",\"usage\":{\"prompt_tokens\":1,\"completion_tokens\":2,"
               "\"total_tokens\":3}}\n\n",
           true);

  EXPECT_EQ(counterValue("token_usage_failed"), 1);
  EXPECT_EQ(counterValue("token_usage_partial"), 0);
  EXPECT_EQ(counterValue("token_usage_found"), 0);
  EXPECT_EQ(counterValue("token_usage_missing"), 0);

  const auto typed = singleTypedWrite("envoy.ai.token_usage");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->extraction_status(), envoy::data::ai::v3::TokenUsage::FAILED);
  EXPECT_EQ(typed->llm_protocol(), envoy::type::ai::v3::OPENAI_CHAT_COMPLETIONS);
  EXPECT_EQ(typed->model(), "gpt-4o");
  EXPECT_FALSE(typed->has_total_tokens()); // No counts recovered.
  EXPECT_FALSE(typed->has_input_tokens());
}

// A clean stream that simply carries no usage still publishes nothing.
TEST_F(AiProtocolManagerFilterResponseTest, AbsentUsagePublishesNothing) {
  setup();
  sendHeaders("text/event-stream");
  sendData("data: {\"object\":\"chat.completion.chunk\",\"choices\":[{\"delta\":{}}],"
           "\"usage\":null}\n\ndata: [DONE]\n\n",
           true);
  EXPECT_TRUE(typed_metadata_writes_.empty());
  EXPECT_EQ(counterValue("token_usage_missing"), 1);
  EXPECT_EQ(counterValue("token_usage_partial"), 0);
}

// An eligible response ending at the headers counts as missing, exactly like
// one ending in an empty terminal DATA frame: stats do not depend on codec
// framing of an empty body.
TEST_F(AiProtocolManagerFilterResponseTest, EligibleHeadersOnlyResponseCountsMissing) {
  setup();
  Http::TestResponseHeaderMapImpl headers{{":status", "200"}, {"content-type", "application/json"}};
  EXPECT_EQ(filter_->encodeHeaders(headers, true), Http::FilterHeadersStatus::Continue);
  EXPECT_EQ(counterValue("token_usage_missing"), 1);
  EXPECT_TRUE(typed_metadata_writes_.empty());
}

// A syntactically valid final document whose known count fields are unusable
// must not leave the earlier snapshot published as complete.
TEST_F(AiProtocolManagerFilterResponseTest, MalformedPresentUsageFieldMarksPartial) {
  setup();
  sendHeaders("text/event-stream");
  sendData("data: {\"usageMetadata\":{\"promptTokenCount\":6,\"candidatesTokenCount\":16,"
           "\"totalTokenCount\":22}}\n\n",
           false);
  sendData("data: {\"usageMetadata\":{\"promptTokenCount\":6,\"candidatesTokenCount\":\"149\","
           "\"totalTokenCount\":\"155\"}}\n\n",
           true);

  const auto typed = singleTypedWrite("envoy.ai.token_usage");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->total_tokens().value(), 22); // Stale snapshot.
  EXPECT_EQ(typed->extraction_status(), envoy::data::ai::v3::TokenUsage::PARTIAL);
  EXPECT_EQ(counterValue("malformed_usage_field"), 1);
  EXPECT_EQ(counterValue("token_usage_partial"), 1);
}

// With the filter installed in both chains (allowed by the API), the first
// publication owns the namespace: a second write would leave consumers with
// an ambiguous record.
TEST_F(AiProtocolManagerFilterResponseTest, DuplicatePublicationSkipped) {
  setup();
  // Simulate the upstream installation having already published.
  envoy::data::ai::v3::TokenUsage prior;
  prior.set_model("model-a");
  prior.mutable_total_tokens()->set_value(100);
  Protobuf::Any prior_any;
  MessageUtil::packFrom(prior_any, prior);
  (*encoder_callbacks_.stream_info_.metadata_
        .mutable_typed_filter_metadata())["envoy.ai.token_usage"] = prior_any;

  sendHeaders("application/json");
  sendData("{\"object\":\"chat.completion\",\"usage\":{\"prompt_tokens\":3,"
           "\"completion_tokens\":4,\"total_tokens\":7}}",
           true);

  EXPECT_TRUE(typed_metadata_writes_.empty()); // No second write.
  EXPECT_EQ(counterValue("token_usage_duplicate"), 1);
  EXPECT_EQ(counterValue("token_usage_found"), 0);
}

// The provider-reported total is surfaced separately when it disagrees with
// the canonical input + output sum; total_tokens stays internally consistent.
TEST_F(AiProtocolManagerFilterResponseTest, InconsistentProviderTotalSurfaced) {
  setup();
  sendHeaders("application/json");
  sendData("{\"object\":\"chat.completion\",\"model\":\"gpt-4o\","
           "\"usage\":{\"prompt_tokens\":3,\"completion_tokens\":4,\"total_tokens\":100}}",
           true);

  const auto typed = singleTypedWrite("envoy.ai.token_usage");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->total_tokens().value(), 7);
  EXPECT_EQ(typed->provider_total_tokens().value(), 100);
  EXPECT_EQ(typed->extraction_status(), envoy::data::ai::v3::TokenUsage::COMPLETE);
  EXPECT_EQ(counterValue("token_usage_total_mismatch"), 1);
}

// Anthropic named-event stream: input from message_start, cumulative output
// from the last message_delta, total computed at finalize.
TEST_F(AiProtocolManagerFilterResponseTest, SseAnthropicComputedTotal) {
  setup();
  sendHeaders("text/event-stream; charset=utf-8");
  sendData("event: message_start\n"
           "data: {\"type\":\"message_start\",\"message\":{\"model\":\"claude-opus-5\","
           "\"usage\":{\"input_tokens\":2679,\"output_tokens\":3}}}\n\n",
           false);
  sendData("event: message_delta\n"
           "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},"
           "\"usage\":{\"output_tokens\":15}}\n\n"
           "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n",
           true);

  const auto typed = singleTypedWrite("envoy.ai.token_usage");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->input_tokens().value(), 2679);
  EXPECT_EQ(typed->output_tokens().value(), 15);
  EXPECT_EQ(typed->total_tokens().value(), 2694);
  EXPECT_EQ(typed->llm_protocol(), envoy::type::ai::v3::ANTHROPIC_MESSAGES);
}

// A JSON body (Gemini generateContent) is parsed at end of stream.
TEST_F(AiProtocolManagerFilterResponseTest, JsonBodyGemini) {
  setup();
  sendHeaders("application/json; charset=utf-8");
  sendData("{\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"hi\"}]},"
           "\"finishReason\":\"STOP\"}],"
           "\"usageMetadata\":{\"promptTokenCount\":6,\"candidatesTokenCount\":149,"
           "\"totalTokenCount\":167,\"thoughtsTokenCount\":12},"
           "\"modelVersion\":\"gemini-2.5-flash\"}",
           true);

  const auto typed = singleTypedWrite("envoy.ai.token_usage");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->input_tokens().value(), 6);
  // Canonical inclusive output: 149 candidates + 12 thoughts.
  EXPECT_EQ(typed->output_tokens().value(), 161);
  EXPECT_EQ(typed->total_tokens().value(), 167);
  EXPECT_EQ(typed->output_token_details().reasoning_tokens().value(), 12);
  EXPECT_EQ(typed->llm_protocol(), envoy::type::ai::v3::GEMINI_GENERATE_CONTENT);
  EXPECT_EQ(typed->model(), "gemini-2.5-flash");
}

// Reviewer merge-gate case: an ordinary long OpenAI Responses generation
// embeds the complete response object in its terminal lifecycle event. Under
// the default configuration a ~64KiB response.completed event must still
// yield usage (the old 16KiB default silently dropped it).
TEST_F(AiProtocolManagerFilterResponseTest, LargeOpenAiResponsesTerminalEventDefaultConfig) {
  setup();
  sendHeaders("text/event-stream");
  sendData("event: response.output_text.delta\n"
           "data: {\"type\":\"response.output_text.delta\",\"delta\":\"hi\"}\n\n",
           false);
  const std::string big_output(64 * 1024, 'x');
  sendData("event: response.completed\n"
           "data: {\"type\":\"response.completed\",\"response\":{\"object\":\"response\","
           "\"status\":\"completed\",\"model\":\"gpt-5.4\","
           "\"output\":[{\"type\":\"message\",\"content\":[{\"type\":\"output_text\","
           "\"text\":\"" +
               big_output +
               "\"}]}],"
               "\"usage\":{\"input_tokens\":37,\"output_tokens\":21000,"
               "\"total_tokens\":21037}}}\n\n",
           true);

  const auto typed = singleTypedWrite("envoy.ai.token_usage");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->input_tokens().value(), 37);
  EXPECT_EQ(typed->output_tokens().value(), 21000);
  EXPECT_EQ(counterValue("sse_event_too_large"), 0);
  EXPECT_EQ(counterValue("token_usage_found"), 1);
}

// A stream ending in trailers (no end_stream data frame) finalizes there.
TEST_F(AiProtocolManagerFilterResponseTest, TrailersFinalize) {
  setup();
  sendHeaders("text/event-stream");
  sendData("data: {\"type\":\"message_delta\",\"usage\":{\"input_tokens\":5,"
           "\"output_tokens\":7}}\n\n",
           false);
  Http::TestResponseTrailerMapImpl trailers{{"grpc-status", "0"}};
  EXPECT_EQ(filter_->encodeTrailers(trailers), Http::FilterTrailersStatus::Continue);
  EXPECT_TRUE(singleTypedWrite("envoy.ai.token_usage").has_value());
}

// Verifies empty trailers are added when usage is published.
TEST_F(AiProtocolManagerFilterResponseTest, UsageSignalSynthesizesTrailers) {
  setup("{usage_signal: SYNTHESIZE_TRAILERS}");
  sendHeaders("application/json");
  sendData(R"({"object":"chat.completion","model":"gpt-4o","usage":)"
           R"({"prompt_tokens":5,"completion_tokens":7,"total_tokens":12}})",
           true);
  ASSERT_TRUE(singleTypedWrite("envoy.ai.token_usage").has_value());
  EXPECT_EQ(added_trailers_, 1);
  EXPECT_EQ(counterValue("usage_trailers_synthesized"), 1);
}

// Verifies trailers are not added when no usage was published.
TEST_F(AiProtocolManagerFilterResponseTest, NoTrailersWhenNothingPublished) {
  setup("{usage_signal: SYNTHESIZE_TRAILERS}");
  sendHeaders("application/json");
  sendData(R"({"object":"chat.completion","model":"gpt-4o"})", true);
  EXPECT_TRUE(typed_metadata_writes_.empty());
  EXPECT_EQ(added_trailers_, 0);
  EXPECT_EQ(counterValue("usage_trailers_synthesized"), 0);
}

// Verifies existing trailers are not duplicated.
TEST_F(AiProtocolManagerFilterResponseTest, ResponseWithOwnTrailersNotSynthesized) {
  setup("{usage_signal: SYNTHESIZE_TRAILERS}");
  sendHeaders("application/json");
  sendData(R"({"object":"chat.completion","model":"gpt-4o","usage":)"
           R"({"prompt_tokens":5,"completion_tokens":7,"total_tokens":12}})",
           false);
  Http::TestResponseTrailerMapImpl trailers{{"grpc-status", "0"}};
  EXPECT_EQ(filter_->encodeTrailers(trailers), Http::FilterTrailersStatus::Continue);
  ASSERT_TRUE(singleTypedWrite("envoy.ai.token_usage").has_value());
  EXPECT_EQ(added_trailers_, 0);
}

// Verifies no trailers are synthesized by default.
TEST_F(AiProtocolManagerFilterResponseTest, DefaultSignalAddsNoTrailers) {
  setup();
  sendHeaders("application/json");
  sendData(R"({"object":"chat.completion","model":"gpt-4o","usage":)"
           R"({"prompt_tokens":5,"completion_tokens":7,"total_tokens":12}})",
           true);
  ASSERT_TRUE(singleTypedWrite("envoy.ai.token_usage").has_value());
  EXPECT_EQ(added_trailers_, 0);
  EXPECT_EQ(counterValue("usage_trailers_synthesized"), 0);
}

// A JSON response whose body ends via trailers (no end_stream data frame) is
// still parsed: end-of-stream reaches the handler through encodeTrailers().
TEST_F(AiProtocolManagerFilterResponseTest, JsonResponseEndingInTrailers) {
  setup();
  sendHeaders("application/json");
  sendData("{\"type\":\"message\",\"usage\":{\"input_tokens\":5,\"output_tokens\":7}}",
           /*end_stream=*/false);
  Http::TestResponseTrailerMapImpl trailers{{"grpc-status", "0"}};
  EXPECT_EQ(filter_->encodeTrailers(trailers), Http::FilterTrailersStatus::Continue);

  const auto typed = singleTypedWrite("envoy.ai.token_usage");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->input_tokens().value(), 5);
  EXPECT_EQ(typed->output_tokens().value(), 7);
  EXPECT_EQ(counterValue("token_usage_found"), 1);
}

// End-of-stream arriving as an empty terminal data frame (a common Envoy
// framing) still finalizes the handler.
TEST_F(AiProtocolManagerFilterResponseTest, EmptyTerminalDataFrameFinalizes) {
  setup();
  sendHeaders("application/json");
  sendData("{\"type\":\"message\",\"usage\":{\"input_tokens\":3,\"output_tokens\":4}}",
           /*end_stream=*/false);
  sendData("", /*end_stream=*/true);
  const auto typed = singleTypedWrite("envoy.ai.token_usage");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->total_tokens().value(), 7);
}

// A stream that resets before end-of-stream publishes nothing: no metadata,
// no found/missing accounting.
TEST_F(AiProtocolManagerFilterResponseTest, ResetDoesNotPublish) {
  setup();
  sendHeaders("text/event-stream");
  sendData("data: {\"type\":\"message_delta\",\"usage\":{\"input_tokens\":5,"
           "\"output_tokens\":7}}\n\n",
           /*end_stream=*/false);
  filter_->onDestroy();
  filter_.reset();
  EXPECT_TRUE(typed_metadata_writes_.empty());
  EXPECT_EQ(counterValue("token_usage_found"), 0);
  EXPECT_EQ(counterValue("token_usage_missing"), 0);
}

// Streams that legitimately carry no usage produce the missing stat and no
// metadata.
TEST_F(AiProtocolManagerFilterResponseTest, UsageAbsentCountsMissing) {
  setup();
  sendHeaders("text/event-stream");
  sendData("data: {\"object\":\"chat.completion.chunk\",\"choices\":[{\"delta\":{}}],"
           "\"usage\":null}\n\ndata: [DONE]\n\n",
           true);
  EXPECT_TRUE(typed_metadata_writes_.empty());
  EXPECT_EQ(counterValue("token_usage_missing"), 1);
  EXPECT_EQ(counterValue("token_usage_found"), 0);
}

// A configured fallback wire API pins extraction for shapes auto-detection
// cannot place.
TEST_F(AiProtocolManagerFilterResponseTest, DefaultLLMProtocolConfig) {
  setup("{default_llm_protocol: ANTHROPIC_MESSAGES}");
  sendHeaders("application/json");
  sendData("{\"usage\":{\"input_tokens\":5,\"output_tokens\":7}}", true);
  const auto typed = singleTypedWrite("envoy.ai.token_usage");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->llm_protocol(), envoy::type::ai::v3::ANTHROPIC_MESSAGES);
}

// Token usage is scoped to declared routes by default: with
// include_unconfigured_routes unset, an unconfigured route is not inspected
// at all, and a route carrying any per-route config is.
TEST_F(AiProtocolManagerFilterResponseTest, RouteScopingDefaultsToConfiguredRoutes) {
  envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager proto_config;
  proto_config.mutable_response_handling()->mutable_token_usage();
  setupWithProto(proto_config);

  // No per-route config: inert -- no metadata and no missing accounting.
  sendHeaders("application/json");
  sendData("{\"object\":\"chat.completion\",\"usage\":{\"prompt_tokens\":3,"
           "\"completion_tokens\":4,\"total_tokens\":7}}",
           true);
  EXPECT_TRUE(typed_metadata_writes_.empty());
  EXPECT_EQ(counterValue("token_usage_found"), 0);
  EXPECT_EQ(counterValue("token_usage_missing"), 0);

  // The same response on a declared route is inspected (an empty per-route
  // config is enough to scope the route in).
  setupWithProto(proto_config);
  setEncodeRouteConfig(PerRouteProto());
  sendHeaders("application/json");
  sendData("{\"object\":\"chat.completion\",\"usage\":{\"prompt_tokens\":3,"
           "\"completion_tokens\":4,\"total_tokens\":7}}",
           true);
  ASSERT_TRUE(singleTypedWrite("envoy.ai.token_usage").has_value());
  EXPECT_EQ(counterValue("token_usage_found"), 1);
}

// A request API named in `envoy.ai.llm_protocol.request` filter state declares
// the endpoint as a per-route entry would: token usage is extracted on a route
// with no per-route config, without include_unconfigured_routes, and the
// response is read as that API.
TEST_F(AiProtocolManagerFilterResponseTest, FilterStateRequestApiScopesTheRouteIn) {
  envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager proto_config;
  proto_config.mutable_response_handling()->mutable_token_usage();
  setupWithProto(proto_config);
  encoder_callbacks_.stream_info_.filterState()->setData(
      FilterStateKeys::LlmProtocolRequest,
      std::make_shared<RequestLlmProtocol>(LLMProtocol::AnthropicMessages),
      StreamInfo::FilterState::LifeSpan::FilterChain);
  sendHeaders("application/json");
  // Anthropic-style usage keys with no shape marker: auto-detection alone
  // could not place it, so the record's API shows the declared one was used.
  sendData("{\"usage\":{\"input_tokens\":5,\"output_tokens\":7}}", true);
  const auto typed = singleTypedWrite("envoy.ai.token_usage");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->llm_protocol(), envoy::type::ai::v3::ANTHROPIC_MESSAGES);
  EXPECT_EQ(counterValue("token_usage_found"), 1);
}

// The backend API left in filter state outranks the per-route response API,
// which outranks the per-route request API, which outranks the configured
// fallback.
TEST_F(AiProtocolManagerFilterResponseTest, PerRouteProtocolPrecedence) {
  // The ambiguous body below carries Anthropic-style usage keys with no
  // detectable shape marker, so whichever protocol seeds extraction wins.
  const std::string ambiguous = "{\"usage\":{\"input_tokens\":5,\"output_tokens\":7}}";

  // filter state (ANTHROPIC_MESSAGES) > route response (GEMINI_GENERATE_CONTENT): a model
  // router that sent the request elsewhere also decides what the response is read as.
  setup("{default_llm_protocol: OPENAI_CHAT_COMPLETIONS}");
  PerRouteProto rerouted;
  rerouted.mutable_request()->set_llm_protocol(envoy::type::ai::v3::OPENAI_CHAT_COMPLETIONS);
  rerouted.mutable_response()->set_llm_protocol(envoy::type::ai::v3::GEMINI_GENERATE_CONTENT);
  setEncodeRouteConfig(rerouted);
  encoder_callbacks_.stream_info_.filterState()->setData(
      FilterStateKeys::LlmProtocolResponse,
      std::make_shared<ResponseLlmProtocol>(LLMProtocol::AnthropicMessages),
      StreamInfo::FilterState::LifeSpan::FilterChain);
  sendHeaders("application/json");
  sendData(ambiguous, true);
  {
    const auto typed = singleTypedWrite("envoy.ai.token_usage");
    ASSERT_TRUE(typed.has_value());
    EXPECT_EQ(typed->llm_protocol(), envoy::type::ai::v3::ANTHROPIC_MESSAGES);
  }

  // route response (ANTHROPIC_MESSAGES) > route request (OPENAI_CHAT_COMPLETIONS).
  setup("{default_llm_protocol: GEMINI_GENERATE_CONTENT}");
  PerRouteProto per_route;
  per_route.mutable_request()->set_llm_protocol(envoy::type::ai::v3::OPENAI_CHAT_COMPLETIONS);
  per_route.mutable_response()->set_llm_protocol(envoy::type::ai::v3::ANTHROPIC_MESSAGES);
  setEncodeRouteConfig(per_route);
  sendHeaders("application/json");
  sendData(ambiguous, true);
  {
    const auto typed = singleTypedWrite("envoy.ai.token_usage");
    ASSERT_TRUE(typed.has_value());
    EXPECT_EQ(typed->llm_protocol(), envoy::type::ai::v3::ANTHROPIC_MESSAGES);
  }

  // route request > default_llm_protocol.
  setup("{default_llm_protocol: GEMINI_GENERATE_CONTENT}");
  PerRouteProto request_only;
  request_only.mutable_request()->set_llm_protocol(envoy::type::ai::v3::ANTHROPIC_MESSAGES);
  setEncodeRouteConfig(request_only);
  sendHeaders("application/json");
  sendData(ambiguous, true);
  {
    const auto typed = singleTypedWrite("envoy.ai.token_usage");
    ASSERT_TRUE(typed.has_value());
    EXPECT_EQ(typed->llm_protocol(), envoy::type::ai::v3::ANTHROPIC_MESSAGES);
  }
}

// A configured namespace overrides the default.
TEST_F(AiProtocolManagerFilterResponseTest, CustomMetadataNamespace) {
  setup("{metadata_namespace: custom.ns}");
  sendHeaders("application/json");
  sendData("{\"type\":\"message\",\"usage\":{\"input_tokens\":1,\"output_tokens\":2}}", true);
  EXPECT_TRUE(singleTypedWrite("custom.ns").has_value());
}

// Non-2xx responses, unsupported content types, and headers-only responses are
// never inspected: no handler, no metadata, no stats.
TEST_F(AiProtocolManagerFilterResponseTest, UninspectedResponses) {
  setup();
  sendHeaders("text/event-stream", "502");
  sendData("data: {\"usageMetadata\":{\"promptTokenCount\":1}}\n\n", true);
  EXPECT_TRUE(typed_metadata_writes_.empty());
  EXPECT_EQ(counterValue("token_usage_missing"), 0);

  setup();
  sendHeaders("text/plain");
  sendData("hello", true);
  EXPECT_TRUE(typed_metadata_writes_.empty());

  setup();
  Http::TestResponseHeaderMapImpl headers{{":status", "204"}};
  EXPECT_EQ(filter_->encodeHeaders(headers, true), Http::FilterHeadersStatus::Continue);
  EXPECT_TRUE(typed_metadata_writes_.empty());
}

// Compressed responses cannot be inspected: any non-identity content-encoding
// skips extraction with a dedicated stat (the body must be decompressed before
// this filter to enable extraction).
TEST_F(AiProtocolManagerFilterResponseTest, CompressedResponseSkipped) {
  setup();
  Http::TestResponseHeaderMapImpl headers{
      {":status", "200"}, {"content-type", "application/json"}, {"content-encoding", "gzip"}};
  EXPECT_EQ(filter_->encodeHeaders(headers, false), Http::FilterHeadersStatus::Continue);
  // String juxtaposition ends the \x00 escape before 'c' (a hex digit).
  sendData("\x1f\x8b\x08\x00"
           "compressed-bytes",
           true);
  EXPECT_TRUE(typed_metadata_writes_.empty());
  EXPECT_EQ(counterValue("unsupported_content_encoding"), 1);
  EXPECT_EQ(counterValue("response_parse_error"), 0);
  EXPECT_EQ(counterValue("token_usage_missing"), 0);
}

// Content-Encoding is list-valued and repeatable: a non-identity coding
// anywhere disqualifies the response; identity-only variants (with optional
// whitespace) do not; and an encoding on a never-eligible content type counts
// nothing.
TEST_F(AiProtocolManagerFilterResponseTest, ContentEncodingMatrix) {
  // Duplicate header entries: identity then gzip.
  setup();
  {
    Http::TestResponseHeaderMapImpl headers{{":status", "200"},
                                            {"content-type", "application/json"},
                                            {"content-encoding", "identity"},
                                            {"content-encoding", "gzip"}};
    EXPECT_EQ(filter_->encodeHeaders(headers, false), Http::FilterHeadersStatus::Continue);
    sendData("{}", true);
    EXPECT_TRUE(typed_metadata_writes_.empty());
    EXPECT_EQ(counterValue("unsupported_content_encoding"), 1);
  }
  // Comma-separated codings in one entry.
  setup();
  {
    Http::TestResponseHeaderMapImpl headers{{":status", "200"},
                                            {"content-type", "application/json"},
                                            {"content-encoding", "identity, gzip"}};
    EXPECT_EQ(filter_->encodeHeaders(headers, false), Http::FilterHeadersStatus::Continue);
    sendData("{}", true);
    EXPECT_TRUE(typed_metadata_writes_.empty());
    // The fixture's stats store persists across setup() calls: cumulative.
    EXPECT_EQ(counterValue("unsupported_content_encoding"), 2);
  }
  // Identity-only, repeated and with optional whitespace: extraction proceeds.
  setup();
  {
    Http::TestResponseHeaderMapImpl headers{{":status", "200"},
                                            {"content-type", "application/json"},
                                            {"content-encoding", " identity , identity "},
                                            {"content-encoding", "identity"}};
    EXPECT_EQ(filter_->encodeHeaders(headers, false), Http::FilterHeadersStatus::Continue);
    sendData("{\"type\":\"message\",\"usage\":{\"input_tokens\":5,\"output_tokens\":7}}", true);
    EXPECT_TRUE(singleTypedWrite("envoy.ai.token_usage").has_value());
    EXPECT_EQ(counterValue("unsupported_content_encoding"), 2); // Unchanged.
  }
  // Empty list elements are malformed and disqualify the response.
  setup();
  {
    Http::TestResponseHeaderMapImpl headers{{":status", "200"},
                                            {"content-type", "application/json"},
                                            {"content-encoding", "identity,,identity"}};
    EXPECT_EQ(filter_->encodeHeaders(headers, false), Http::FilterHeadersStatus::Continue);
    sendData("{}", true);
    EXPECT_TRUE(typed_metadata_writes_.empty());
    EXPECT_EQ(counterValue("unsupported_content_encoding"), 3);
  }
  // Compressed but never-eligible content type: no handler and no stat.
  setup();
  {
    Http::TestResponseHeaderMapImpl headers{
        {":status", "200"}, {"content-type", "text/plain"}, {"content-encoding", "gzip"}};
    EXPECT_EQ(filter_->encodeHeaders(headers, false), Http::FilterHeadersStatus::Continue);
    sendData("hello", true);
    EXPECT_TRUE(typed_metadata_writes_.empty());
    EXPECT_EQ(counterValue("unsupported_content_encoding"), 3); // Unchanged.
  }
}

// Cache-read and cache-write input breakdowns publish as the nested
// input_token_details message and its Struct mirror.
TEST_F(AiProtocolManagerFilterResponseTest, InputTokenDetailsPublished) {
  setup();
  sendHeaders("application/json");
  sendData("{\"type\":\"message\",\"model\":\"claude-opus-5\","
           "\"usage\":{\"input_tokens\":100,\"output_tokens\":7,"
           "\"cache_read_input_tokens\":30,\"cache_creation_input_tokens\":20}}",
           true);

  const auto typed = singleTypedWrite("envoy.ai.token_usage");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->input_token_details().cached_tokens().value(), 30);
  EXPECT_EQ(typed->input_token_details().cache_creation_tokens().value(), 20);
  EXPECT_FALSE(typed->input_token_details().has_tool_use_tokens());
}

// Tool-use prompt tokens publish in the input breakdown too.
TEST_F(AiProtocolManagerFilterResponseTest, ToolUseInputDetailPublished) {
  setup();
  sendHeaders("application/json");
  sendData("{\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"hi\"}]}}],"
           "\"usageMetadata\":{\"promptTokenCount\":6,\"toolUsePromptTokenCount\":5,"
           "\"candidatesTokenCount\":10,\"totalTokenCount\":21}}",
           true);
  const auto typed = singleTypedWrite("envoy.ai.token_usage");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->input_token_details().tool_use_tokens().value(), 5);
  // Canonical inclusive input: 6 prompt + 5 tool-use.
  EXPECT_EQ(typed->input_tokens().value(), 11);
}

// A JSON body over the cap whose content-length is absent is only caught in
// onData: extraction fails with no protocol ever locked, and the status-only
// record publishes an unspecified protocol.
TEST_F(AiProtocolManagerFilterResponseTest, OversizedBodyWithoutContentLengthFailsUnspecified) {
  envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager proto_config;
  auto* token_usage = proto_config.mutable_response_handling()->mutable_token_usage();
  token_usage->set_include_unconfigured_routes(true);
  token_usage->mutable_limits()->mutable_max_json_body_size()->set_value(64);
  setupWithProto(proto_config);

  Http::TestResponseHeaderMapImpl headers{{":status", "200"}, {"content-type", "application/json"}};
  EXPECT_EQ(filter_->encodeHeaders(headers, false), Http::FilterHeadersStatus::Continue);
  sendData(std::string(100, 'x'), true);

  const auto typed = singleTypedWrite("envoy.ai.token_usage");
  ASSERT_TRUE(typed.has_value());
  EXPECT_EQ(typed->llm_protocol(), envoy::type::ai::v3::LLM_PROTOCOL_UNSPECIFIED);
  EXPECT_EQ(typed->extraction_status(), envoy::data::ai::v3::TokenUsage::FAILED);
  EXPECT_EQ(counterValue("response_body_too_large"), 1);
  EXPECT_EQ(counterValue("token_usage_failed"), 1);
}

// Without a token_usage config the encode path is fully inert -- whether
// response_handling itself is absent or empty.
TEST_F(AiProtocolManagerFilterResponseTest, DisabledWithoutConfig) {
  envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager empty_response;
  empty_response.mutable_response_handling(); // No token_usage inside.
  setupWithProto(empty_response);
  sendHeaders("text/event-stream");
  sendData("data: {\"object\":\"chat.completion.chunk\",\"choices\":[],"
           "\"usage\":{\"prompt_tokens\":1,\"completion_tokens\":2,\"total_tokens\":3}}\n\n"
           "data: [DONE]\n\n",
           true);
  EXPECT_TRUE(typed_metadata_writes_.empty());

  setupWithProto(envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager());
  sendHeaders("text/event-stream");
  sendData("data: {\"object\":\"chat.completion.chunk\",\"choices\":[],"
           "\"usage\":{\"prompt_tokens\":1,\"completion_tokens\":2,\"total_tokens\":3}}\n\n"
           "data: [DONE]\n\n",
           true);
  EXPECT_TRUE(typed_metadata_writes_.empty());
  EXPECT_EQ(counterValue("token_usage_found"), 0);
  EXPECT_EQ(counterValue("token_usage_missing"), 0);
}

// A declared endpoint's payload is parsed as it is offloaded and still replayed
// downstream byte for byte: parsing observes the payload, it does not rewrite it.
TEST_F(AiProtocolManagerFilterTest, ParsesDeclaredEndpointPayloadAndReplaysItVerbatim) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  const std::string payload =
      R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}],"stream":true,"max_tokens":256})";
  Buffer::OwnedImpl body(payload);
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(nlohmann::json::parse(injected_.toString()), nlohmann::json::parse(payload));
  EXPECT_TRUE(injected_end_stream_);
  EXPECT_EQ(counterValue("request_parsed"), 1);
  EXPECT_EQ(counterValue("request_parse_error"), 0);
}

// Rewrites `model` so a test can tell the chain ran ahead of replay.
class ContextRecordingAiFilter : public AiFilter {
public:
  struct Seen {
    LLMProtocol protocol;
    LLMProtocol request_protocol;
    std::string path;
    const StreamInfo::StreamInfo* stream_info;
    uint64_t payload_bytes;
    LlmBindingConstSharedPtr request_binding;
    LlmBindingConstSharedPtr response_binding;
    // The model the request's own read of its path names; empty when no binding matches.
    std::string path_model;
  };

  ContextRecordingAiFilter(const AiFilterContext& context, std::vector<Seen>& seen,
                           BindingUse binding_use = {})
      : context_(context), seen_(seen), binding_use_(binding_use) {}

  BindingUse bindingUse() const override { return binding_use_; }

  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                       AiRequestPropagator propagate_request,
                                       LocalReplier) override {
    ASSIGN_OR_CO_RETURN(AiRequestPtr request, co_await std::move(receive_request)());
    seen_.push_back({context_.request_protocol, request->protocol(),
                     std::string(context_.request_headers.getPathValue()), &context_.stream_info,
                     context_.request_payload_bytes, context_.request_binding,
                     context_.response_binding,
                     request->bindingRead().has_value() ? request->bindingRead()->model : ""});
    request->json()["model"] = "rewritten";
    co_return co_await std::move(propagate_request)(std::move(request));
  }

private:
  const AiFilterContext context_;
  std::vector<Seen>& seen_;
  const BindingUse binding_use_;
};

// Receives the request and passes it on without editing it.
class PassThroughAiFilter : public AiFilter {
public:
  bool handlesResponse() const override { return false; }

  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                       AiRequestPropagator propagate_request,
                                       LocalReplier) override {
    ASSIGN_OR_CO_RETURN(AiRequestPtr request, co_await std::move(receive_request)());
    co_return co_await std::move(propagate_request)(std::move(request));
  }
};

TEST_F(AiProtocolManagerFilterTest, ForwardsTheReceivedBodyWhenReserializationIsDisabled) {
  createFilterWithAiFilters(
      {[](const AiFilterContext&) -> AiFilterSharedPtr {
        return std::make_unique<PassThroughAiFilter>();
      }},
      envoy::extensions::filters::http::ai_protocol_manager::v3::RequestHandling::DISABLE);
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  const std::string payload =
      "{ \"model\": \"gpt-4\",  \"messages\": [ {\"role\": \"user\", \"content\": \"hi\"} ] }";
  Buffer::OwnedImpl body(payload);
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(injected_.toString(), payload);
  EXPECT_TRUE(injected_end_stream_);
}

TEST_F(AiProtocolManagerFilterTest, RunsConfiguredAiFiltersOverDeclaredPayload) {
  std::vector<ContextRecordingAiFilter::Seen> seen;
  int built = 0;
  createFilterWithAiFilters({[&](const AiFilterContext& context) -> AiFilterSharedPtr {
    ++built;
    return std::make_unique<ContextRecordingAiFilter>(context, seen);
  }});
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(built, 1);
  ASSERT_EQ(seen.size(), 1);
  EXPECT_EQ(seen[0].protocol, LLMProtocol::OpenAiChatCompletions);
  EXPECT_EQ(seen[0].request_protocol, LLMProtocol::OpenAiChatCompletions);
  EXPECT_EQ(seen[0].path, "/chat/completions");
  EXPECT_EQ(seen[0].stream_info, &callbacks_.stream_info_);
  EXPECT_EQ(nlohmann::json::parse(injected_.toString())["model"], "rewritten");
  EXPECT_TRUE(injected_end_stream_);
}

// The payload byte count a filter sees spans the whole body, not the frame that closed it.
TEST_F(AiProtocolManagerFilterTest, AiFilterContextCarriesTotalPayloadBytes) {
  std::vector<ContextRecordingAiFilter::Seen> seen;
  createFilterWithAiFilters({[&](const AiFilterContext& context) -> AiFilterSharedPtr {
    return std::make_unique<ContextRecordingAiFilter>(context, seen);
  }});
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  const std::string first = R"({"model":"gpt-4","messages":)";
  const std::string second = R"([{"role":"user","content":"hi"}]})";
  Buffer::OwnedImpl head(first);
  EXPECT_EQ(filter_->decodeData(head, false), Http::FilterDataStatus::StopIterationNoBuffer);
  Buffer::OwnedImpl tail(second);
  EXPECT_EQ(filter_->decodeData(tail, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  ASSERT_EQ(seen.size(), 1);
  EXPECT_EQ(seen[0].payload_bytes, first.size() + second.size());
}

class AiProtocolManagerFilterStateTest : public AiProtocolManagerFilterTest {
public:
  // What the AI filters see on `route`, a Chat Completions route, when filter state names `named`.
  std::vector<ContextRecordingAiFilter::Seen>
  runWithFilterState(LLMProtocol named, const PerRouteProto& route = chatRoute(),
                     BindingUse binding_use = {}) {
    std::vector<ContextRecordingAiFilter::Seen> seen;
    createFilterWithAiFilters(
        {[&seen, binding_use](const AiFilterContext& context) -> AiFilterSharedPtr {
          return std::make_unique<ContextRecordingAiFilter>(context, seen, binding_use);
        }});
    setRouteConfig(route);
    callbacks_.stream_info_.filterState()->setData(FilterStateKeys::LlmProtocolRequest,
                                                   std::make_shared<RequestLlmProtocol>(named),
                                                   StreamInfo::FilterState::LifeSpan::FilterChain);
    EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);
    Buffer::OwnedImpl body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
    EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
    drain();
    return seen;
  }
};

TEST_F(AiProtocolManagerFilterStateTest, FilterStateOutranksTheRoute) {
  const auto seen = runWithFilterState(LLMProtocol::AnthropicMessages);
  ASSERT_EQ(seen.size(), 1);
  EXPECT_EQ(seen[0].protocol, LLMProtocol::AnthropicMessages);
  EXPECT_EQ(seen[0].request_protocol, LLMProtocol::AnthropicMessages);
}

// A Chat Completions route whose clients and backend carry their APIs on bindings of its own.
PerRouteProto routeWithBindings() {
  PerRouteProto proto = AiProtocolManagerFilterTest::chatRoute();
  proto.mutable_request()->mutable_binding()->set_uri_pattern("/gateway/{model}/chat");
  proto.mutable_response()->set_llm_protocol(envoy::type::ai::v3::ANTHROPIC_MESSAGES);
  proto.mutable_response()->mutable_binding()->set_uri_pattern("/v1/messages");
  return proto;
}

TEST_F(AiProtocolManagerFilterStateTest, RouteBindingsReachTheAiFilters) {
  const auto seen = runWithFilterState(LLMProtocol::Unspecified, routeWithBindings());
  ASSERT_EQ(seen.size(), 1);
  ASSERT_NE(seen[0].request_binding, nullptr);
  EXPECT_EQ(seen[0].request_binding->pattern()->source(), "/gateway/{model}/chat");
  ASSERT_NE(seen[0].response_binding, nullptr);
  EXPECT_EQ(seen[0].response_binding->pattern()->source(), "/v1/messages");
  const absl::StatusOr<LlmBindingConstSharedPtr> published = LlmBindingObject::fromFilterState(
      *callbacks_.stream_info_.filterState(), FilterStateKeys::BindingRequest);
  ASSERT_TRUE(published.ok());
  ASSERT_NE(*published, nullptr);
  EXPECT_EQ((*published)->pattern()->source(), "/gateway/{model}/chat");
}

// The route's request binding is how its clients carry the route's API, so it lapses for a
// request that filter state names another API for.
TEST_F(AiProtocolManagerFilterStateTest, RouteRequestBindingLapsesForAnotherApi) {
  const auto seen = runWithFilterState(LLMProtocol::AnthropicMessages, routeWithBindings());
  ASSERT_EQ(seen.size(), 1);
  EXPECT_EQ(seen[0].request_binding, nullptr);
  EXPECT_NE(seen[0].response_binding, nullptr);
  EXPECT_FALSE(
      callbacks_.stream_info_.filterState()->hasDataWithName(FilterStateKeys::BindingRequest));
}

// The request is given its path and the resolved binding, so an AI filter asks the request for
// what the path names instead of reading the path itself.
TEST_F(AiProtocolManagerFilterStateTest, TheRequestReadsItsPathUnderTheResolvedBinding) {
  PerRouteProto route = chatRoute();
  route.mutable_request()->mutable_binding()->set_uri_pattern("/chat/{model}");
  const auto seen = runWithFilterState(LLMProtocol::Unspecified, route);
  ASSERT_EQ(seen.size(), 1);
  EXPECT_EQ(seen[0].path, "/chat/completions");
  EXPECT_EQ(seen[0].path_model, "completions");
}

// No binding names the path, so the request has nothing to read.
TEST_F(AiProtocolManagerFilterStateTest, TheRequestReadsNothingWhenNoBindingMatches) {
  const auto seen = runWithFilterState(LLMProtocol::Unspecified);
  ASSERT_EQ(seen.size(), 1);
  EXPECT_TRUE(seen[0].path_model.empty());
}

TEST_F(AiProtocolManagerFilterStateTest, FilterStateRequestBindingReplacesTheRoutes) {
  callbacks_.stream_info_.filterState()->setData(
      FilterStateKeys::BindingRequest, std::make_shared<LlmBindingObject>("/override/{model}"),
      StreamInfo::FilterState::LifeSpan::FilterChain);
  const auto seen = runWithFilterState(LLMProtocol::Unspecified, routeWithBindings());
  ASSERT_EQ(seen.size(), 1);
  ASSERT_NE(seen[0].request_binding, nullptr);
  EXPECT_EQ(seen[0].request_binding->pattern()->source(), "/override/{model}");
}

// Even when filter state overrides the route's API (lapsing the route's binding), a request
// binding in filter state still applies.
TEST_F(AiProtocolManagerFilterStateTest, FilterStateRequestBindingSurvivesApiOverride) {
  callbacks_.stream_info_.filterState()->setData(
      FilterStateKeys::BindingRequest,
      std::make_shared<LlmBindingObject>("/vertex-override/{model}"),
      StreamInfo::FilterState::LifeSpan::FilterChain);
  const auto seen = runWithFilterState(LLMProtocol::AnthropicMessages, routeWithBindings());
  ASSERT_EQ(seen.size(), 1);
  ASSERT_NE(seen[0].request_binding, nullptr);
  EXPECT_EQ(seen[0].request_binding->pattern()->source(), "/vertex-override/{model}");
}

TEST_F(AiProtocolManagerFilterStateTest, FilterStateRequestBindingWorksWithoutARouteEntry) {
  std::vector<ContextRecordingAiFilter::Seen> seen;
  createFilterWithAiFilters({[&](const AiFilterContext& context) -> AiFilterSharedPtr {
    return std::make_unique<ContextRecordingAiFilter>(context, seen);
  }});
  callbacks_.stream_info_.filterState()->setData(
      FilterStateKeys::LlmProtocolRequest,
      std::make_shared<RequestLlmProtocol>(LLMProtocol::AnthropicMessages),
      StreamInfo::FilterState::LifeSpan::FilterChain);
  callbacks_.stream_info_.filterState()->setData(FilterStateKeys::BindingRequest,
                                                 std::make_shared<LlmBindingObject>("/gw/{model}"),
                                                 StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"({"max_tokens":10,"messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  ASSERT_EQ(seen.size(), 1);
  ASSERT_NE(seen[0].request_binding, nullptr);
  EXPECT_EQ(seen[0].request_binding->pattern()->source(), "/gw/{model}");
}

// Unparseable filter-state binding is a proxy config error: reject with 500 before any AI filter
// runs so downstream filters cannot misreport it as a client 400 or silently ignore it.
TEST_F(AiProtocolManagerFilterStateTest, UnparseableRequestBindingFilterStateFailsWith500) {
  std::vector<ContextRecordingAiFilter::Seen> seen;
  createFilterWithAiFilters({[&](const AiFilterContext& context) -> AiFilterSharedPtr {
    return std::make_unique<ContextRecordingAiFilter>(context, seen);
  }});
  setRouteConfig(routeWithBindings());
  callbacks_.stream_info_.filterState()->setData(
      FilterStateKeys::BindingRequest, std::make_shared<LlmBindingObject>("/v1/{model/messages"),
      StreamInfo::FilterState::LifeSpan::FilterChain);

  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);
  EXPECT_EQ(local_reply_calls_, 1);
  EXPECT_EQ(local_reply_code_, Http::Code::InternalServerError);
  EXPECT_EQ(local_reply_details_, "ai_protocol_manager_invalid_request_binding");
  EXPECT_EQ(counterValue("request_binding_error"), 1);

  Buffer::OwnedImpl body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_TRUE(seen.empty());
}

TEST_F(AiProtocolManagerFilterStateTest, ConnectionScopedRequestBindingReachesAiFilters) {
  callbacks_.stream_info_.filterState()->setData(
      FilterStateKeys::BindingRequest,
      std::make_shared<LlmBindingObject>("/tenants/{tenant}/{model}"),
      StreamInfo::FilterState::LifeSpan::Connection);
  const auto seen = runWithFilterState(LLMProtocol::Unspecified);
  ASSERT_EQ(seen.size(), 1);
  ASSERT_NE(seen[0].request_binding, nullptr);
  EXPECT_EQ(seen[0].request_binding->pattern()->source(), "/tenants/{tenant}/{model}");
}

TEST_F(AiProtocolManagerFilterStateTest, FilterStateRequestBindingWorksOnUnconfiguredRoute) {
  std::vector<ContextRecordingAiFilter::Seen> seen;
  createFilterWithAiFilters({[&](const AiFilterContext& context) -> AiFilterSharedPtr {
    return std::make_unique<ContextRecordingAiFilter>(context, seen);
  }});
  callbacks_.stream_info_.filterState()->setData(FilterStateKeys::BindingRequest,
                                                 std::make_shared<LlmBindingObject>("/gw/{model}"),
                                                 StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"({"messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  ASSERT_EQ(seen.size(), 1);
  ASSERT_NE(seen[0].request_binding, nullptr);
  EXPECT_EQ(seen[0].request_binding->pattern()->source(), "/gw/{model}");
}

// Route and chain are configured apart, so a binding the route declares that no AI filter applies
// is counted where a request shows it.
TEST_F(AiProtocolManagerFilterStateTest, CountsARouteBindingNoAiFilterApplies) {
  runWithFilterState(LLMProtocol::Unspecified, routeWithBindings(), {.request = true});
  EXPECT_EQ(counterValue("route_binding_unused"), 1);
}

TEST_F(AiProtocolManagerFilterStateTest, RouteBindingsTheChainAppliesAreNotCounted) {
  runWithFilterState(LLMProtocol::Unspecified, routeWithBindings(),
                     {.request = true, .response = true});
  EXPECT_EQ(counterValue("route_binding_unused"), 0);
}

TEST_F(AiProtocolManagerFilterStateTest, UnspecifiedFilterStateLeavesTheRoute) {
  const auto seen = runWithFilterState(LLMProtocol::Unspecified);
  ASSERT_EQ(seen.size(), 1);
  EXPECT_EQ(seen[0].protocol, LLMProtocol::OpenAiChatCompletions);
  EXPECT_EQ(seen[0].request_protocol, LLMProtocol::OpenAiChatCompletions);
}

// A route-declared endpoint publishes its request API to filter state when no filter ahead
// named one, so a later reader with no route to consult -- an upstream instance of this
// filter -- learns the client's API the same way either way.
TEST_F(AiProtocolManagerFilterStateTest, PublishesTheRoutesRequestApiWhenFilterStateNamesNone) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);
  EXPECT_EQ(RequestLlmProtocol::fromFilterState(*callbacks_.stream_info_.filterState()),
            LLMProtocol::OpenAiChatCompletions);
}

// What a filter ahead named stands: the route's API is not written over it.
TEST_F(AiProtocolManagerFilterStateTest, DoesNotOverwriteARequestApiAFilterAheadNamed) {
  runWithFilterState(LLMProtocol::AnthropicMessages);
  EXPECT_EQ(RequestLlmProtocol::fromFilterState(*callbacks_.stream_info_.filterState()),
            LLMProtocol::AnthropicMessages);
}

// A route that declares an endpoint without naming its API has nothing to publish.
TEST_F(AiProtocolManagerFilterStateTest, PublishesNothingForARouteThatNamesNoApi) {
  PerRouteProto unnamed;
  unnamed.mutable_request();
  setRouteConfig(unnamed);
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);
  EXPECT_EQ(RequestLlmProtocol::fromFilterState(*callbacks_.stream_info_.filterState()),
            LLMProtocol::Unspecified);
}

// Filter state naming the client's API declares the endpoint by itself: on a route with no
// per-route entry the AI filters run, with that API, as they would on a declared route.
TEST_F(AiProtocolManagerFilterStateTest, FilterStateDeclaresAnEndpointWithoutARouteEntry) {
  std::vector<ContextRecordingAiFilter::Seen> seen;
  createFilterWithAiFilters({[&](const AiFilterContext& context) -> AiFilterSharedPtr {
    return std::make_unique<ContextRecordingAiFilter>(context, seen);
  }});
  callbacks_.stream_info_.filterState()->setData(
      FilterStateKeys::LlmProtocolRequest,
      std::make_shared<RequestLlmProtocol>(LLMProtocol::AnthropicMessages),
      StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(
      R"({"model":"claude-3","max_tokens":10,"messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  ASSERT_EQ(seen.size(), 1);
  EXPECT_EQ(seen[0].protocol, LLMProtocol::AnthropicMessages);
  EXPECT_EQ(seen[0].request_protocol, LLMProtocol::AnthropicMessages);
  EXPECT_EQ(seen[0].request_binding, nullptr);
  EXPECT_EQ(nlohmann::json::parse(injected_.toString())["model"], "rewritten");
  EXPECT_TRUE(injected_end_stream_);
}

// An endpoint filter state declares is held to a declared route's standard: a malformed body
// is rejected rather than forwarded as best-effort parsing would.
TEST_F(AiProtocolManagerFilterStateTest, AnEndpointFilterStateDeclaresIsParsedStrictly) {
  createFilter(/*parse_unconfigured_routes=*/false);
  callbacks_.stream_info_.filterState()->setData(
      FilterStateKeys::LlmProtocolRequest,
      std::make_shared<RequestLlmProtocol>(LLMProtocol::OpenAiChatCompletions),
      StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"({"model":)");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 1);
  EXPECT_EQ(local_reply_code_, Http::Code::BadRequest);
  EXPECT_EQ(counterValue("request_parse_error"), 1);
}

// Filter state is set against a request whose framing the writer may not have looked at, so
// it declares an endpoint only for a request that can be held to end of stream: a gRPC
// stream, an upgrade, or a body that is not JSON passes through untouched.
TEST_F(AiProtocolManagerFilterStateTest, FilterStateDoesNotDeclareARequestThatCannotBeHeld) {
  callbacks_.stream_info_.filterState()->setData(
      FilterStateKeys::LlmProtocolRequest,
      std::make_shared<RequestLlmProtocol>(LLMProtocol::OpenAiChatCompletions),
      StreamInfo::FilterState::LifeSpan::FilterChain);
  for (const Http::TestRequestHeaderMapImpl& headers :
       {Http::TestRequestHeaderMapImpl{
            {":method", "POST"}, {":path", "/pkg.Svc/Call"}, {"content-type", "application/grpc"}},
        Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                       {":path", "/ws"},
                                       {"connection", "upgrade"},
                                       {"upgrade", "websocket"},
                                       {"content-type", "application/json"}},
        Http::TestRequestHeaderMapImpl{
            {":method", "POST"}, {":path", "/upload"}, {"content-type", "text/plain"}}}) {
    createFilter(/*parse_unconfigured_routes=*/false);
    request_headers_ = headers;
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::Continue)
        << request_headers_.getPathValue();
  }
}

// A dynamic forward proxy's catch-all route declares no API, but its parsed payload still runs the
// AI filters.
TEST_F(AiProtocolManagerFilterTest, RunsAiFiltersOnUnconfiguredRoute) {
  std::vector<ContextRecordingAiFilter::Seen> seen;
  createFilterWithAiFilters({[&](const AiFilterContext& context) -> AiFilterSharedPtr {
    return std::make_unique<ContextRecordingAiFilter>(context, seen);
  }});
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"({"model":"gpt-4"})");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  ASSERT_EQ(seen.size(), 1);
  EXPECT_EQ(seen[0].protocol, LLMProtocol::Unspecified);
  EXPECT_EQ(seen[0].request_protocol, LLMProtocol::Unspecified);
  EXPECT_EQ(seen[0].request_binding, nullptr);
  EXPECT_EQ(nlohmann::json::parse(injected_.toString())["model"], "rewritten");
  EXPECT_TRUE(injected_end_stream_);
}

TEST_F(AiProtocolManagerFilterTest, RunsAiFiltersOnUnconfiguredRouteEndedByTrailers) {
  std::vector<ContextRecordingAiFilter::Seen> seen;
  createFilterWithAiFilters({[&](const AiFilterContext& context) -> AiFilterSharedPtr {
    return std::make_unique<ContextRecordingAiFilter>(context, seen);
  }});
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"({"model":"gpt-4"})");
  EXPECT_EQ(filter_->decodeData(body, false), Http::FilterDataStatus::StopIterationNoBuffer);
  Http::TestRequestTrailerMapImpl trailers{{"x-trailer", "1"}};
  EXPECT_EQ(filter_->decodeTrailers(trailers), Http::FilterTrailersStatus::StopIteration);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(seen.size(), 1);
  EXPECT_EQ(nlohmann::json::parse(injected_.toString())["model"], "rewritten");
  EXPECT_EQ(continue_calls_, 1);
}

// DISABLE means the same on an unconfigured route: the AI filters run, and the received bytes are
// what is forwarded.
TEST_F(AiProtocolManagerFilterTest, ForwardsTheReceivedBodyOnUnconfiguredRouteWhenDisabled) {
  std::vector<ContextRecordingAiFilter::Seen> seen;
  createFilterWithAiFilters(
      {[&](const AiFilterContext& context) -> AiFilterSharedPtr {
        return std::make_unique<ContextRecordingAiFilter>(context, seen);
      }},
      envoy::extensions::filters::http::ai_protocol_manager::v3::RequestHandling::DISABLE);
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  const std::string payload = "{ \"stream\": true,  \"model\": \"gpt-4\" }";
  Buffer::OwnedImpl body(payload);
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(seen.size(), 1);
  EXPECT_EQ(injected_.toString(), payload);
  EXPECT_TRUE(injected_end_stream_);
}

TEST_F(AiProtocolManagerFilterTest, UnparsedPayloadOnUnconfiguredRouteRunsNoAiFilters) {
  int built = 0;
  createFilterWithAiFilters({[&](const AiFilterContext&) -> AiFilterSharedPtr {
    ++built;
    return std::make_shared<PassThroughAiFilter>();
  }});
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  const std::string payload = R"({"model":)";
  Buffer::OwnedImpl body(payload);
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(built, 0);
  EXPECT_EQ(counterValue("request_passthrough"), 1);
  EXPECT_EQ(injected_.toString(), payload);
  EXPECT_TRUE(injected_end_stream_);
}

TEST_F(AiProtocolManagerFilterTest, NullAiFilterIsSkipped) {
  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr { return nullptr; }});
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  const std::string payload = R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})";
  Buffer::OwnedImpl body(payload);
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(nlohmann::json::parse(injected_.toString()), nlohmann::json::parse(payload));
  EXPECT_TRUE(injected_end_stream_);
}

// Content-Length header is set to the recalculated length when the filter manager serializes the
// payload.
TEST_F(AiProtocolManagerFilterTest, SetsContentLengthOnReplay) {
  setRouteConfig();
  request_headers_ = Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                    {":path", "/chat/completions"},
                                                    {"content-type", "application/json"},
                                                    {"content-length", "999"}};
  ASSERT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  EXPECT_EQ(request_headers_.getContentLengthValue(), "999");

  const std::string payload = R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})";
  Buffer::OwnedImpl body(payload);
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_NE(request_headers_.ContentLength(), nullptr);
  EXPECT_EQ(request_headers_.getContentLengthValue(), absl::StrCat(injected_.length()));
}

// Content-Length header is not added if it was not previously present on request headers.
TEST_F(AiProtocolManagerFilterTest, DoesNotSetContentLengthOnReplayWhenAbsent) {
  setRouteConfig();
  request_headers_ = Http::TestRequestHeaderMapImpl{
      {":method", "POST"}, {":path", "/chat/completions"}, {"content-type", "application/json"}};
  ASSERT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::StopIteration);
  EXPECT_EQ(request_headers_.ContentLength(), nullptr);

  const std::string payload = R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})";
  Buffer::OwnedImpl body(payload);
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(request_headers_.ContentLength(), nullptr);
}

// A payload whose `model` is larger than the default 1KiB inline-string
// threshold: the parser leaves the value in the external buffer.
TEST_F(AiProtocolManagerFilterTest, ModelOverInlineStringThresholdIsOffloaded) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(oversizedModelPayload());
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  const auto* index =
      callbacks_.stream_info_.filterState()->getDataReadOnly<APMRequestPayloadIndex>(
          APMRequestPayloadIndex::kFilterStateKey);
  ASSERT_NE(index, nullptr);
  EXPECT_TRUE(JsonWithExtBuf::isExternalRef(index->index().json().at("model")));
}

// The same payload is accepted once the configured threshold is raised above
// the value: the configured threshold, not the default, reaches the parser.
TEST_F(AiProtocolManagerFilterTest, RaisedInlineStringThresholdKeepsLargeValuesInline) {
  createFilter(/*parse_unconfigured_routes=*/false, /*inline_string_threshold_bytes=*/4096);
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  const std::string payload = oversizedModelPayload();
  Buffer::OwnedImpl body(payload);
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  // The DOM stores object members in a std::map, so re-serialization does not
  // preserve key order; compare the parsed JSON rather than the raw bytes.
  EXPECT_EQ(nlohmann::json::parse(injected_.toString()), nlohmann::json::parse(payload));
  EXPECT_TRUE(injected_end_stream_);
  const auto* index =
      callbacks_.stream_info_.filterState()->getDataReadOnly<APMRequestPayloadIndex>(
          APMRequestPayloadIndex::kFilterStateKey);
  ASSERT_NE(index, nullptr);
  EXPECT_TRUE(index->index().json().at("model").is_string());
}

// Malformed JSON is answered with a 400 and never reaches the upstream.
TEST_F(AiProtocolManagerFilterTest, RejectsMalformedJson) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"({"model" "gpt-4"})");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 1);
  EXPECT_EQ(local_reply_code_, Http::Code::BadRequest);
  EXPECT_EQ(local_reply_details_, "ai_protocol_manager_invalid_json");
  EXPECT_EQ(inject_calls_, 0);
  EXPECT_EQ(counterValue("request_parse_error"), 1);
  EXPECT_EQ(counterValue("request_parsed"), 0);
}

// Where Envoy and the backend could otherwise read the same body differently.
TEST_F(AiProtocolManagerFilterTest, RejectsDuplicateKeys) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"({"model":"a","model":"b"})");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 1);
  EXPECT_EQ(local_reply_code_, Http::Code::BadRequest);
  EXPECT_EQ(inject_calls_, 0);
}

// Incomplete rather than malformed; caught when the terminal frame closes.
TEST_F(AiProtocolManagerFilterTest, RejectsTruncatedJson) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"({"model":"gpt-4")");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 1);
  EXPECT_EQ(local_reply_code_, Http::Code::BadRequest);
  EXPECT_EQ(inject_calls_, 0);
}

// A stream whose framing promised a body but delivered none -- a chunked request
// with only the terminating chunk, or an empty terminal DATA frame -- carries no
// payload to validate, so it passes through just like a request that ended on
// its headers. A GET reaches the filter this way.
TEST_F(AiProtocolManagerFilterTest, EmptyBodyOnDeclaredEndpointIsPassedThrough) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl empty;
  EXPECT_EQ(filter_->decodeData(empty, true), Http::FilterDataStatus::Continue);
  EXPECT_EQ(inject_calls_, 0);
  EXPECT_TRUE(posted_.empty());

  EXPECT_EQ(local_reply_calls_, 0);
  // No payload arrived, so there is no document and nothing to count parsed.
  EXPECT_EQ(counterValue("request_parsed"), 0);
  EXPECT_EQ(counterValue("request_parse_error"), 0);
}

// Only a stream with no body at all is exempt. Once bytes have arrived they are
// a payload, and an empty terminal frame closes it rather than excusing it.
TEST_F(AiProtocolManagerFilterTest, RejectsTruncatedJsonEndedByEmptyTerminalFrame) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"({"model":"gpt-4")");
  EXPECT_EQ(filter_->decodeData(body, false), Http::FilterDataStatus::StopIterationNoBuffer);
  Buffer::OwnedImpl terminal;
  EXPECT_EQ(filter_->decodeData(terminal, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 1);
  EXPECT_EQ(local_reply_code_, Http::Code::BadRequest);
  EXPECT_EQ(inject_calls_, 0);
}

// Parsing before offloading means a bad byte early in a large upload fails the
// request immediately, and the rest of the client's data is dropped.
TEST_F(AiProtocolManagerFilterTest, RejectsMalformedJsonMidUpload) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl bad_chunk(R"({"model" "gpt-4",)");
  EXPECT_EQ(filter_->decodeData(bad_chunk, false), Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_EQ(local_reply_calls_, 1);

  // What was in flight is discarded, and nothing is replayed.
  Buffer::OwnedImpl trailing_chunk(std::string(64 * 1024, 'x'));
  EXPECT_EQ(filter_->decodeData(trailing_chunk, true),
            Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 1);
  EXPECT_EQ(inject_calls_, 0);
}

// Schema validation is an AI filter's job: without one, a well-formed payload
// the declared API would reject is forwarded.
TEST_F(AiProtocolManagerFilterTest, ForwardsSchemaInvalidPayloadWithoutValidationFilter) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  // Missing required "messages" field.
  Buffer::OwnedImpl body(R"({"model":"gpt-4"})");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(nlohmann::json::parse(injected_.toString()),
            nlohmann::json::parse(R"({"model":"gpt-4"})"));
  EXPECT_EQ(counterValue("request_parsed"), 1);
}

// Unknown fields are permitted and pass through untouched.
TEST_F(AiProtocolManagerFilterTest, PassesThroughUnknownFields) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  const std::string payload =
      R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}],"custom_tag":"blue"})";
  Buffer::OwnedImpl body(payload);
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(nlohmann::json::parse(injected_.toString()), nlohmann::json::parse(payload));
  EXPECT_TRUE(injected_end_stream_);
}

// A body ending on an empty terminal frame still gets its document closed, so a
// complete payload split that way is not mistaken for a truncated one.
TEST_F(AiProtocolManagerFilterTest, ChunkedBodyWithEmptyTerminalFrame) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl chunk1(R"({"model":"gpt-4","messages":[{"role":")");
  EXPECT_EQ(filter_->decodeData(chunk1, false), Http::FilterDataStatus::StopIterationNoBuffer);
  Buffer::OwnedImpl chunk2(R"(user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(chunk2, false), Http::FilterDataStatus::StopIterationNoBuffer);
  Buffer::OwnedImpl terminal;
  EXPECT_EQ(filter_->decodeData(terminal, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(
      nlohmann::json::parse(injected_.toString()),
      nlohmann::json::parse(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})"));
}

// With trailers, no data frame carries end_stream, so the trailers close it.
TEST_F(AiProtocolManagerFilterTest, TrailerTerminatedJsonIsParsed) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(body, false), Http::FilterDataStatus::StopIterationNoBuffer);
  Http::TestRequestTrailerMapImpl trailers{{"x-trailer", "1"}};
  EXPECT_EQ(filter_->decodeTrailers(trailers), Http::FilterTrailersStatus::StopIteration);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(
      nlohmann::json::parse(injected_.toString()),
      nlohmann::json::parse(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})"));
  EXPECT_EQ(continue_calls_, 1);
}

// The same path catches a truncated body that would otherwise be forwarded.
TEST_F(AiProtocolManagerFilterTest, RejectsTruncatedJsonTerminatedByTrailers) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"({"model":"gpt-4")");
  EXPECT_EQ(filter_->decodeData(body, false), Http::FilterDataStatus::StopIterationNoBuffer);
  Http::TestRequestTrailerMapImpl trailers{{"x-trailer", "1"}};
  EXPECT_EQ(filter_->decodeTrailers(trailers), Http::FilterTrailersStatus::StopIteration);
  drain();

  EXPECT_EQ(local_reply_calls_, 1);
  EXPECT_EQ(local_reply_code_, Http::Code::BadRequest);
  EXPECT_EQ(inject_calls_, 0);
  EXPECT_EQ(continue_calls_, 0);
}

// An undeclared route gives the filter nothing to look at: headers are not held,
// the body is not offloaded, nothing is replayed.
TEST_F(AiProtocolManagerFilterTest, PassesThroughUndeclaredRoute) {
  Http::TestRequestHeaderMapImpl headers = requestHeaders();
  EXPECT_EQ(filter_->decodeHeaders(headers, false), Http::FilterHeadersStatus::Continue);

  Buffer::OwnedImpl body(R"({"model":"gpt-4"})");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::Continue);
  drain();

  // Left in the chain's own buffer rather than round-tripped.
  EXPECT_EQ(body.toString(), R"({"model":"gpt-4"})");
  EXPECT_EQ(inject_calls_, 0);
  EXPECT_EQ(local_reply_calls_, 0);
  // A stream the filter never engages on touches none of the request counters.
  EXPECT_EQ(counterValue("request_parsed"), 0);
  EXPECT_EQ(counterValue("request_passthrough"), 0);
}

// Nor does it subscribe to watermarks or claim any replay machinery.
TEST_F(AiProtocolManagerFilterTest, PassThroughStreamCostsNothing) {
  Http::TestRequestHeaderMapImpl headers = requestHeaders();
  EXPECT_EQ(filter_->decodeHeaders(headers, false), Http::FilterHeadersStatus::Continue);

  EXPECT_EQ(watermark_cb_, nullptr);
  EXPECT_EQ(replay_cb_, nullptr);
}

// Trailers on a pass-through stream flow like everything else.
TEST_F(AiProtocolManagerFilterTest, PassesThroughTrailersOnUndeclaredRoute) {
  Http::TestRequestHeaderMapImpl headers = requestHeaders();
  EXPECT_EQ(filter_->decodeHeaders(headers, false), Http::FilterHeadersStatus::Continue);

  Buffer::OwnedImpl body(R"({"model":"gpt-4"})");
  EXPECT_EQ(filter_->decodeData(body, false), Http::FilterDataStatus::Continue);
  Http::TestRequestTrailerMapImpl trailers{{"x-trailer", "1"}};
  EXPECT_EQ(filter_->decodeTrailers(trailers), Http::FilterTrailersStatus::Continue);
  drain();

  EXPECT_EQ(inject_calls_, 0);
  EXPECT_EQ(continue_calls_, 0);
}

// A malformed payload there is forwarded untouched -- nothing is looking at it.
TEST_F(AiProtocolManagerFilterTest, PassesThroughMalformedPayloadOnUndeclaredRoute) {
  Http::TestRequestHeaderMapImpl headers = requestHeaders();
  EXPECT_EQ(filter_->decodeHeaders(headers, false), Http::FilterHeadersStatus::Continue);

  Buffer::OwnedImpl body(R"({"model" "gpt-4"})");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::Continue);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(inject_calls_, 0);
}

// Best-effort parsing runs on an undeclared route and leaves a valid payload
// untouched.
TEST_F(AiProtocolManagerFilterTest, BestEffortParsingAcceptsValidPayload) {
  createFilter(/*parse_unconfigured_routes=*/true);
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"({"model":"gpt-4"})");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(injected_.toString(), R"({"model":"gpt-4"})");
  // An unconfigured route has no schema to check, but the document is still
  // there for later filters, so it counts as parsed.
  EXPECT_EQ(counterValue("request_parsed"), 1);
  EXPECT_EQ(counterValue("request_passthrough"), 0);
}

// Best effort means exactly that: a payload that does not parse is forwarded
// unchanged rather than rejected.
TEST_F(AiProtocolManagerFilterTest, BestEffortParsingForwardsMalformedPayload) {
  createFilter(/*parse_unconfigured_routes=*/true);
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"({"model" "gpt-4"})");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(injected_.toString(), R"({"model" "gpt-4"})");
  EXPECT_TRUE(injected_end_stream_);
  // Forwarded, not failed -- so it is counted apart from the rejecting paths.
  EXPECT_EQ(counterValue("request_passthrough"), 1);
  EXPECT_EQ(counterValue("request_parse_error"), 0);
  EXPECT_EQ(counterValue("request_parsed"), 0);
}

// A payload abandoned mid-upload is still offloaded and replayed in full.
TEST_F(AiProtocolManagerFilterTest, BestEffortParsingForwardsRestOfAbandonedPayload) {
  createFilter(/*parse_unconfigured_routes=*/true);
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl chunk1(R"({"model" "gpt-4",)");
  EXPECT_EQ(filter_->decodeData(chunk1, false), Http::FilterDataStatus::StopIterationNoBuffer);
  Buffer::OwnedImpl chunk2(R"("stream":true})");
  EXPECT_EQ(filter_->decodeData(chunk2, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(injected_.toString(), R"({"model" "gpt-4","stream":true})");
}

// Best effort also tolerates an empty body, where a declared endpoint rejects it.
TEST_F(AiProtocolManagerFilterTest, BestEffortParsingForwardsEmptyBody) {
  createFilter(/*parse_unconfigured_routes=*/true);
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl empty;
  EXPECT_EQ(filter_->decodeData(empty, true), Http::FilterDataStatus::Continue);
  EXPECT_EQ(inject_calls_, 0);
  EXPECT_TRUE(posted_.empty());

  EXPECT_EQ(local_reply_calls_, 0);
}

// The one shape best effort can hold: the whole request arrives before a response
// is wanted, so pinning the headers cannot stall it.
TEST_F(AiProtocolManagerFilterTest, BestEffortEngagesOnJsonContentType) {
  EXPECT_EQ(decodeHeadersUnconfigured(Http::TestRequestHeaderMapImpl{
                {":method", "POST"}, {":path", "/v1/chat"}, {"content-type", "application/json"}}),
            Http::FilterHeadersStatus::StopIteration);
}

// Media type parameters are not part of the type, and the type is case-insensitive.
TEST_F(AiProtocolManagerFilterTest, BestEffortEngagesOnJsonContentTypeWithParameters) {
  EXPECT_EQ(decodeHeadersUnconfigured(Http::TestRequestHeaderMapImpl{
                {":method", "POST"},
                {":path", "/v1/chat"},
                {"content-type", "Application/JSON; charset=utf-8"}}),
            Http::FilterHeadersStatus::StopIteration);
}

// A "+json" structured suffix names a JSON payload just as "application/json" does.
TEST_F(AiProtocolManagerFilterTest, BestEffortEngagesOnJsonStructuredSuffix) {
  EXPECT_EQ(decodeHeadersUnconfigured(
                Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                               {":path", "/v1/chat"},
                                               {"content-type", "application/vnd.openai+json"}}),
            Http::FilterHeadersStatus::StopIteration);
}

// The stall this gate exists for. The content type carries a JSON suffix, so
// only the protocol check catches it.
TEST_F(AiProtocolManagerFilterTest, BestEffortSkipsGrpcRequest) {
  EXPECT_EQ(decodeHeadersUnconfigured(
                Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                               {":path", "/Chat/Complete"},
                                               {"content-type", "application/grpc+json"}}),
            Http::FilterHeadersStatus::Continue);
}

// Connect's streaming framing carries a JSON suffix too. (Unary Connect sends
// plain "application/json" and stays eligible.)
TEST_F(AiProtocolManagerFilterTest, BestEffortSkipsConnectStreamingRequest) {
  EXPECT_EQ(decodeHeadersUnconfigured(
                Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                               {":path", "/Chat/Complete"},
                                               {"content-type", "application/connect+json"}}),
            Http::FilterHeadersStatus::Continue);
}

// An upgraded connection is full-duplex whatever content type it carries.
TEST_F(AiProtocolManagerFilterTest, BestEffortSkipsUpgrade) {
  EXPECT_EQ(decodeHeadersUnconfigured(
                Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                               {":path", "/ws"},
                                               {"content-type", "application/json"},
                                               {"connection", "keep-alive, Upgrade"},
                                               {"upgrade", "websocket"}}),
            Http::FilterHeadersStatus::Continue);
}

// So is a CONNECT tunnel, extended or not.
TEST_F(AiProtocolManagerFilterTest, BestEffortSkipsConnect) {
  EXPECT_EQ(decodeHeadersUnconfigured(Http::TestRequestHeaderMapImpl{
                {":method", "CONNECT"}, {":path", "/"}, {"content-type", "application/json"}}),
            Http::FilterHeadersStatus::Continue);
}

// A body the parser could make nothing of is not worth holding the headers for.
TEST_F(AiProtocolManagerFilterTest, BestEffortSkipsNonJsonContentType) {
  EXPECT_EQ(
      decodeHeadersUnconfigured(Http::TestRequestHeaderMapImpl{
          {":method", "POST"}, {":path", "/upload"}, {"content-type", "application/octet-stream"}}),
      Http::FilterHeadersStatus::Continue);
}

// An absent content type says nothing about the payload, so best effort declines it.
TEST_F(AiProtocolManagerFilterTest, BestEffortSkipsMissingContentType) {
  EXPECT_EQ(decodeHeadersUnconfigured(
                Http::TestRequestHeaderMapImpl{{":method", "POST"}, {":path", "/upload"}}),
            Http::FilterHeadersStatus::Continue);
}

// Even on a declared endpoint naming a wire API, non-JSON payloads (such as
// multipart/form-data uploads, form-encoded, or binary bodies) and full-duplex
// or tunnel streams (gRPC, Connect streaming, upgrades, CONNECT) are never held
// and do not populate request-API filter state.
TEST_F(AiProtocolManagerFilterTest, DeclaredEndpointSkipsNonJsonAndFullDuplexRequests) {
  for (const Http::TestRequestHeaderMapImpl& headers :
       {Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                       {":path", "/v1/files"},
                                       {"content-type", "multipart/form-data; boundary=----abc"}},
        Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                       {":path", "/login"},
                                       {"content-type", "application/x-www-form-urlencoded"}},
        Http::TestRequestHeaderMapImpl{
            {":method", "POST"}, {":path", "/chat/completions"}, {"content-type", "text/plain"}},
        Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                       {":path", "/upload"},
                                       {"content-type", "application/octet-stream"}},
        Http::TestRequestHeaderMapImpl{{":method", "POST"}, {":path", "/upload"}},
        Http::TestRequestHeaderMapImpl{
            {":method", "POST"}, {":path", "/pkg.Svc/Call"}, {"content-type", "application/grpc"}},
        Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                       {":path", "/pkg.Svc/Call"},
                                       {"content-type", "application/grpc+json"}},
        Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                       {":path", "/pkg.Svc/Call"},
                                       {"content-type", "Application/gRPC+json"}},
        Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                       {":path", "/pkg.Svc/Call"},
                                       {"content-type", "application/grpc-web+json"}},
        Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                       {":path", "/pkg.Svc/Call"},
                                       {"content-type", "application/grpc-web-text+json"}},
        Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                       {":path", "/pkg.Svc/Call"},
                                       {"content-type", "Application/gRPC-Web-Text+json"}},
        Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                       {":path", "/pkg.Svc/Call"},
                                       {"content-type", "application/connect+json"}},
        Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                       {":path", "/pkg.Svc/Call"},
                                       {"content-type", "Application/Connect+json"}},
        Http::TestRequestHeaderMapImpl{
            {":method", "POST"}, {":path", "/stream"}, {"content-type", "application/stream+json"}},
        Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                       {":path", "/stream"},
                                       {"content-type", "Application/Stream+json; charset=utf-8"}},
        Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                       {":path", "/ws"},
                                       {"content-type", "application/json"},
                                       {"connection", "keep-alive, Upgrade"},
                                       {"upgrade", "websocket"}},
        Http::TestRequestHeaderMapImpl{
            {":method", "CONNECT"}, {":path", "/"}, {"content-type", "application/json"}}}) {
    createFilter(/*parse_unconfigured_routes=*/true);
    setRouteConfig();
    request_headers_ = headers;
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::Continue)
        << request_headers_.getPathValue();
    EXPECT_EQ(RequestLlmProtocol::fromFilterState(*callbacks_.stream_info_.filterState()),
              LLMProtocol::Unspecified)
        << request_headers_.getPathValue();

    Http::TestResponseHeaderMapImpl resp_headers{
        {":status", "200"}, {"content-type", "application/json"}, {"content-length", "2"}};
    EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);
    EXPECT_EQ(resp_headers.getContentLengthValue(), "2");
  }
}

// An unnamed per-route `request {}` (LLM_PROTOCOL_UNSPECIFIED) with no API in
// filter state has no wire contract to enforce: non-JSON HTTP POSTs (such as
// form-encoded or binary bodies) pass through untouched, and malformed JSON
// fails open rather than returning 400.
TEST_F(AiProtocolManagerFilterTest, UnnamedRequestRouteSkipsNonJsonAndFailsOpen) {
  PerRouteProto unnamed;
  unnamed.mutable_request();

  for (const Http::TestRequestHeaderMapImpl& headers :
       {Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                       {":path", "/api/4.0/login"},
                                       {"content-type", "application/x-www-form-urlencoded"}},
        Http::TestRequestHeaderMapImpl{
            {":method", "POST"}, {":path", "/upload"}, {"content-type", "text/plain"}},
        Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                       {":path", "/upload"},
                                       {"content-type", "application/octet-stream"}},
        Http::TestRequestHeaderMapImpl{{":method", "POST"}, {":path", "/upload"}}}) {
    createFilter(/*parse_unconfigured_routes=*/true);
    setRouteConfig(unnamed);
    request_headers_ = headers;
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::Continue)
        << request_headers_.getPathValue();
  }

  // With JSON Content-Type, an unnamed route parses best-effort and forwards malformed payloads.
  createFilter(/*parse_unconfigured_routes=*/false);
  setRouteConfig(unnamed);
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl bad_json(R"({"model" "gpt-4"})");
  EXPECT_EQ(filter_->decodeData(bad_json, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(injected_.toString(), R"({"model" "gpt-4"})");
  EXPECT_TRUE(injected_end_stream_);
  EXPECT_EQ(counterValue("request_passthrough"), 1);
  EXPECT_EQ(counterValue("request_parse_error"), 0);
}

// On an unnamed `request {}` route, filter state naming a wire API upgrades JSON requests to
// strict parsing while still skipping non-JSON payloads.
TEST_F(AiProtocolManagerFilterTest, UnnamedRequestRouteWithFilterStateApiIsStrictOnJson) {
  PerRouteProto unnamed;
  unnamed.mutable_request();

  // Non-JSON payload passes through even when filter state names an API.
  createFilter(/*parse_unconfigured_routes=*/false);
  setRouteConfig(unnamed);
  callbacks_.stream_info_.filterState()->setData(
      FilterStateKeys::LlmProtocolRequest,
      std::make_shared<RequestLlmProtocol>(LLMProtocol::OpenAiChatCompletions),
      StreamInfo::FilterState::LifeSpan::FilterChain);
  Http::TestRequestHeaderMapImpl form_headers{
      {":method", "POST"}, {":path", "/login"}, {"content-type", "text/plain"}};
  EXPECT_EQ(filter_->decodeHeaders(form_headers, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);

  // JSON payload is parsed strictly: malformed JSON is rejected with 400.
  createFilter(/*parse_unconfigured_routes=*/false);
  setRouteConfig(unnamed);
  callbacks_.stream_info_.filterState()->setData(
      FilterStateKeys::LlmProtocolRequest,
      std::make_shared<RequestLlmProtocol>(LLMProtocol::OpenAiChatCompletions),
      StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl bad_json(R"({"model":)");
  EXPECT_EQ(filter_->decodeData(bad_json, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 1);
  EXPECT_EQ(local_reply_code_, Http::Code::BadRequest);
  EXPECT_EQ(counterValue("request_parse_error"), 1);
}

// A declared endpoint is strict regardless of the filter-level
// parse_unconfigured_routes setting: the request declaration is what says
// this payload has to be well formed.
TEST_F(AiProtocolManagerFilterTest, RouteConfigIsStrictEvenWithBestEffortConfigured) {
  createFilter(/*parse_unconfigured_routes=*/true);
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"({"model" "gpt-4"})");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 1);
  EXPECT_EQ(local_reply_code_, Http::Code::BadRequest);
  EXPECT_EQ(inject_calls_, 0);
}

// A declared endpoint's valid payload is parsed and forwarded unchanged.
TEST_F(AiProtocolManagerFilterTest, PassThroughEndpointIsParsedAndForwarded) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(
      nlohmann::json::parse(injected_.toString()),
      nlohmann::json::parse(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})"));
}

TEST_F(AiProtocolManagerFilterTest, SetsFilterStateObjectOnParsedPayload) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 0);
  auto* fs = callbacks_.stream_info_.filterState()->getDataReadOnly<APMRequestPayloadIndex>(
      APMRequestPayloadIndex::kFilterStateKey);
  ASSERT_NE(fs, nullptr);
  EXPECT_EQ(fs->index().json()["model"], "gpt-4");
}

// Trailers arriving after a stream was rejected are dropped with StopIteration.
TEST_F(AiProtocolManagerFilterTest, TrailersDroppedAfterPayloadRejection) {
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  // Send malformed payload chunk that fails the stream.
  Buffer::OwnedImpl bad_chunk(R"({"model" "gpt-4"})");
  EXPECT_EQ(filter_->decodeData(bad_chunk, false), Http::FilterDataStatus::StopIterationNoBuffer);

  // Send trailers on the dying stream.
  Http::TestRequestTrailerMapImpl trailers;
  EXPECT_EQ(filter_->decodeTrailers(trailers), Http::FilterTrailersStatus::StopIteration);
}

class SseTaggingAiFilter : public AiFilter {
public:
  explicit SseTaggingAiFilter(std::string tag, bool fail = false)
      : tag_(std::move(tag)), fail_(fail) {}

  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                       AiRequestPropagator propagate_request,
                                       LocalReplier) override {
    ASSIGN_OR_CO_RETURN(AiRequestPtr request, co_await std::move(receive_request)());
    co_return co_await std::move(propagate_request)(std::move(request));
  }

  Coroutine::Task<absl::Status> encodeSSE(SseStreamReceiver receive_event,
                                          SseStreamPropagator propagate_event) override {
    while (true) {
      ASSIGN_OR_CO_RETURN(auto event, co_await receive_event());
      if (!event.has_value()) {
        co_return absl::OkStatus();
      }
      if (fail_) {
        co_return absl::InternalError("sse filter error");
      }
      if ((*event)->is_json()) {
        (*event)->json().json()[tag_] = true;
      }
      CO_RETURN_IF_ERROR(co_await propagate_event(std::move(*event)));
    }
  }

private:
  std::string tag_;
  bool fail_;
};

TEST_F(AiProtocolManagerFilterTest, RunsConfiguredAiFiltersOverSseResponse) {
  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
                               return std::make_shared<SseTaggingAiFilter>("first");
                             },
                             [](const AiFilterContext&) -> AiFilterSharedPtr {
                               return std::make_shared<SseTaggingAiFilter>("second");
                             }});
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  Http::TestResponseHeaderMapImpl resp_headers{
      {":status", "200"}, {"content-type", "text/event-stream"}, {"content-length", "100"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);
  EXPECT_TRUE(resp_headers.getContentLengthValue().empty());

  Buffer::OwnedImpl sse_chunk("data: {\"a\":1}\n\ndata: [DONE]\n\n");
  EXPECT_EQ(filter_->encodeData(sse_chunk, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(encode_local_reply_calls_, 0);
  EXPECT_TRUE(encoded_injected_end_stream_);
  EXPECT_EQ(encoded_injected_.toString(),
            "data: {\"a\":1,\"first\":true,\"second\":true}\n\ndata: [DONE]\n\n");
}

// A request no filter named an API for is not an AI call, so its response passes through, even one
// the AI filters could not parse.
TEST_F(AiProtocolManagerFilterTest, ResponseToUndetectedRequestPassesThrough) {
  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
    return std::make_shared<SseTaggingAiFilter>("tagged");
  }});
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4"})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  Http::TestResponseHeaderMapImpl resp_headers{
      {":status", "200"}, {"content-type", "application/json"}, {"content-length", "8"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);
  EXPECT_EQ(resp_headers.getContentLengthValue(), "8");

  Buffer::OwnedImpl resp_body("not json");
  EXPECT_EQ(filter_->encodeData(resp_body, true), Http::FilterDataStatus::Continue);
  EXPECT_EQ(resp_body.toString(), "not json");
  EXPECT_EQ(encode_local_reply_calls_, 0);
}

// An unnamed `request {}` route acts as best-effort: when a JSON request parses cleanly but no AI
// filter detects an API, the response passes through untouched even if a response-handling AI
// filter is installed.
TEST_F(AiProtocolManagerFilterTest, UnnamedRequestRouteUndetectedResponsePassesThrough) {
  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
    return std::make_shared<SseTaggingAiFilter>("tagged");
  }});
  PerRouteProto unnamed;
  unnamed.mutable_request();
  setRouteConfig(unnamed);
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"hello":"world"})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  Http::TestResponseHeaderMapImpl resp_headers{
      {":status", "200"}, {"content-type", "application/json"}, {"content-length", "8"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);
  EXPECT_EQ(resp_headers.getContentLengthValue(), "8");

  Buffer::OwnedImpl resp_body("not json");
  EXPECT_EQ(filter_->encodeData(resp_body, true), Http::FilterDataStatus::Continue);
  EXPECT_EQ(resp_body.toString(), "not json");
  EXPECT_EQ(encode_local_reply_calls_, 0);
}

// Names the request's API, as schema validation does on detecting it.
class ApiNamingAiFilter : public AiFilter {
public:
  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                       AiRequestPropagator propagate_request,
                                       LocalReplier) override {
    ASSIGN_OR_CO_RETURN(AiRequestPtr request, co_await std::move(receive_request)());
    request->setProtocol(LLMProtocol::AnthropicMessages);
    co_return co_await std::move(propagate_request)(std::move(request));
  }
};

// An API a filter detects on an unconfigured route makes the request an AI call: the API is
// published, and the response runs the AI filters.
TEST_F(AiProtocolManagerFilterTest, ResponseToDetectedRequestRunsAiFilters) {
  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
                               return std::make_shared<ApiNamingAiFilter>();
                             },
                             [](const AiFilterContext&) -> AiFilterSharedPtr {
                               return std::make_shared<SseTaggingAiFilter>("tagged");
                             }});
  // A stream has one StreamInfo; the mocks carry one each.
  ON_CALL(encoder_callbacks_, streamInfo())
      .WillByDefault(testing::ReturnRef(callbacks_.stream_info_));
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"claude"})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);
  EXPECT_EQ(RequestLlmProtocol::fromFilterState(*callbacks_.stream_info_.filterState()),
            LLMProtocol::AnthropicMessages);

  Http::TestResponseHeaderMapImpl resp_headers{{":status", "200"},
                                               {"content-type", "text/event-stream"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);
  Buffer::OwnedImpl sse_chunk("data: {\"a\":1}\n\n");
  EXPECT_EQ(filter_->encodeData(sse_chunk, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(encode_local_reply_calls_, 0);
  EXPECT_EQ(encoded_injected_.toString(), "data: {\"a\":1,\"tagged\":true}\n\n");
}

// On an unnamed `request {}` route, once an AI filter detects the request's API, response-capable
// AI filters engage on the response just as on an unconfigured route with detection.
TEST_F(AiProtocolManagerFilterTest, UnnamedRequestRouteDetectedResponseRunsAiFilters) {
  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
                               return std::make_shared<ApiNamingAiFilter>();
                             },
                             [](const AiFilterContext&) -> AiFilterSharedPtr {
                               return std::make_shared<SseTaggingAiFilter>("tagged");
                             }});
  PerRouteProto unnamed;
  unnamed.mutable_request();
  setRouteConfig(unnamed);
  ON_CALL(encoder_callbacks_, streamInfo())
      .WillByDefault(testing::ReturnRef(callbacks_.stream_info_));
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"claude"})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);
  EXPECT_EQ(RequestLlmProtocol::fromFilterState(*callbacks_.stream_info_.filterState()),
            LLMProtocol::AnthropicMessages);

  Http::TestResponseHeaderMapImpl resp_headers{{":status", "200"},
                                               {"content-type", "text/event-stream"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);
  Buffer::OwnedImpl sse_chunk("data: {\"a\":1}\n\n");
  EXPECT_EQ(filter_->encodeData(sse_chunk, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(encode_local_reply_calls_, 0);
  EXPECT_EQ(encoded_injected_.toString(), "data: {\"a\":1,\"tagged\":true}\n\n");
}

TEST_F(AiProtocolManagerFilterTest, SseResponseEndedByTrailersContinuesEncoding) {
  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
    return std::make_shared<SseTaggingAiFilter>("tagged");
  }});
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  Http::TestResponseHeaderMapImpl resp_headers{{":status", "200"},
                                               {"content-type", "text/event-stream"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);

  Buffer::OwnedImpl sse_chunk("data: {\"a\":1}\n\n");
  EXPECT_EQ(filter_->encodeData(sse_chunk, false), Http::FilterDataStatus::StopIterationNoBuffer);
  Http::TestResponseTrailerMapImpl resp_trailers{{"x-trailer", "1"}};
  EXPECT_EQ(filter_->encodeTrailers(resp_trailers), Http::FilterTrailersStatus::StopIteration);
  drain();

  EXPECT_EQ(encode_local_reply_calls_, 0);
  EXPECT_EQ(encode_continue_calls_, 1);
  EXPECT_EQ(encoded_injected_.toString(), "data: {\"a\":1,\"tagged\":true}\n\n");
}

TEST_F(AiProtocolManagerFilterTest, SseResponseFilterErrorSendsBadGatewayLocalReply) {
  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
    return std::make_shared<SseTaggingAiFilter>("tagged", /*fail=*/true);
  }});
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  Http::TestResponseHeaderMapImpl resp_headers{{":status", "200"},
                                               {"content-type", "text/event-stream"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);

  Buffer::OwnedImpl sse_chunk("data: {\"a\":1}\n\n");
  EXPECT_EQ(filter_->encodeData(sse_chunk, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(encode_local_reply_calls_, 1);
  EXPECT_EQ(encode_local_reply_code_, Http::Code::BadGateway);
}

class UnaryTaggingAiFilter : public AiFilter {
public:
  explicit UnaryTaggingAiFilter(std::string tag, std::vector<std::string>* order = nullptr,
                                bool fail = false)
      : tag_(std::move(tag)), order_(order), fail_(fail) {}

  Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                       AiRequestPropagator propagate_request,
                                       LocalReplier) override {
    ASSIGN_OR_CO_RETURN(AiRequestPtr request, co_await std::move(receive_request)());
    co_return co_await std::move(propagate_request)(std::move(request));
  }

  Coroutine::Task<absl::Status> encodeUnary(AiResponseStreamReceiver receive,
                                            AiResponseStreamPropagator propagate) override {
    if (order_ != nullptr) {
      order_->push_back(tag_);
    }
    while (true) {
      ASSIGN_OR_CO_RETURN(std::vector<FlattenJsonField> fields, co_await receive());
      if (fields.empty()) {
        break;
      }
      if (fail_) {
        co_return absl::InternalError("unary filter error");
      }
      CO_RETURN_IF_ERROR(co_await propagate(std::move(fields)));
    }
    std::vector<FlattenJsonField> tag_batch;
    tag_batch.emplace_back(std::vector<FieldPathSegment>{tag_}, nlohmann::json(true));
    CO_RETURN_IF_ERROR(co_await propagate(std::move(tag_batch)));
    co_return absl::OkStatus();
  }

private:
  std::string tag_;
  std::vector<std::string>* order_;
  bool fail_;
};

TEST_F(AiProtocolManagerFilterTest, RunsConfiguredAiFiltersOverUnaryJsonResponse) {
  std::vector<std::string> encode_order;
  createFilterWithAiFilters(
      {[&](const AiFilterContext&) -> AiFilterSharedPtr {
         return std::make_shared<UnaryTaggingAiFilter>("first", &encode_order);
       },
       [&](const AiFilterContext&) -> AiFilterSharedPtr {
         return std::make_shared<UnaryTaggingAiFilter>("second", &encode_order);
       }});
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  Http::TestResponseHeaderMapImpl resp_headers{
      {":status", "200"}, {"content-type", "application/json"}, {"content-length", "100"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);
  EXPECT_TRUE(resp_headers.getContentLengthValue().empty());

  Buffer::OwnedImpl json_chunk(R"({"id":"chatcmpl-1","a":1})");
  EXPECT_EQ(filter_->encodeData(json_chunk, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(encode_local_reply_calls_, 0);
  EXPECT_TRUE(encoded_injected_end_stream_);
  // Filters run in reverse order on the response path: "second" (N-1) before "first" (0).
  EXPECT_EQ(encode_order, (std::vector<std::string>{"second", "first"}));
  EXPECT_EQ(encoded_injected_.toString(),
            R"({"id":"chatcmpl-1","a":1,"second":true,"first":true})");
}

TEST_F(AiProtocolManagerFilterTest, UnaryJsonResponseEndedByTrailersContinuesEncoding) {
  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
    return std::make_shared<UnaryTaggingAiFilter>("tagged");
  }});
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  Http::TestResponseHeaderMapImpl resp_headers{{":status", "200"},
                                               {"content-type", "application/json"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);

  Buffer::OwnedImpl json_chunk(R"({"a":1})");
  EXPECT_EQ(filter_->encodeData(json_chunk, false), Http::FilterDataStatus::StopIterationNoBuffer);
  Http::TestResponseTrailerMapImpl resp_trailers{{"x-trailer", "1"}};
  EXPECT_EQ(filter_->encodeTrailers(resp_trailers), Http::FilterTrailersStatus::StopIteration);
  drain();

  EXPECT_EQ(encode_local_reply_calls_, 0);
  EXPECT_EQ(encode_continue_calls_, 1);
  EXPECT_EQ(encoded_injected_.toString(), R"({"a":1,"tagged":true})");
}

TEST_F(AiProtocolManagerFilterTest, UnaryJsonResponseFilterErrorSendsBadGatewayLocalReply) {
  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
    return std::make_shared<UnaryTaggingAiFilter>("tagged", /*order=*/nullptr, /*fail=*/true);
  }});
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  Http::TestResponseHeaderMapImpl resp_headers{{":status", "200"},
                                               {"content-type", "application/json"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);

  Buffer::OwnedImpl json_chunk(R"({"a":1})");
  EXPECT_EQ(filter_->encodeData(json_chunk, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(encode_local_reply_calls_, 1);
  EXPECT_EQ(encode_local_reply_code_, Http::Code::BadGateway);
}

TEST_F(AiProtocolManagerFilterTest, UnaryJsonResponseEngagesOnStructuredSuffixAndSkipsFramedRpc) {
  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
    return std::make_shared<UnaryTaggingAiFilter>("tagged");
  }});
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  // Framed RPC responses (`application/grpc+json`, `application/grpc-web+json`,
  // `application/grpc-web-text+json`, `application/connect+json`, case-insensitively) and
  // streaming multi-document JSON (`application/stream+json`) must pass through without starting
  // the unary JSON pipeline.
  for (const absl::string_view framed_ct :
       {"application/grpc+json", "Application/gRPC+json", "application/grpc-web+json",
        "application/grpc-web-text+json", "Application/gRPC-Web-Text+json",
        "application/connect+json", "Application/Connect+json", "application/stream+json",
        "Application/Stream+json; charset=utf-8"}) {
    Http::TestResponseHeaderMapImpl framed_headers{
        {":status", "200"}, {"content-type", std::string(framed_ct)}, {"content-length", "50"}};
    EXPECT_EQ(filter_->encodeHeaders(framed_headers, false), Http::FilterHeadersStatus::Continue)
        << framed_ct;
    EXPECT_EQ(framed_headers.getContentLengthValue(), "50") << framed_ct;
  }

  // A structured `+json` response suffix engages unary JSON filtering.
  Http::TestResponseHeaderMapImpl vendor_json_headers{
      {":status", "200"},
      {"content-type", "application/vnd.openai+json"},
      {"content-length", "50"}};
  EXPECT_EQ(filter_->encodeHeaders(vendor_json_headers, false),
            Http::FilterHeadersStatus::Continue);
  EXPECT_TRUE(vendor_json_headers.getContentLengthValue().empty());

  Buffer::OwnedImpl json_chunk(R"({"a":1})");
  EXPECT_EQ(filter_->encodeData(json_chunk, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(encoded_injected_.toString(), R"({"a":1,"tagged":true})");
}

TEST_F(AiProtocolManagerFilterTest,
       UnaryJsonResponseAnchorsContentLengthBeforeRemovalForTokenUsageLimit) {
  if (filter_ != nullptr) {
    filter_->onDestroy();
  }
  envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager proto;
  proto.mutable_request_handling()->set_parse_unconfigured_routes(true);
  proto.mutable_response_handling()
      ->mutable_token_usage()
      ->mutable_limits()
      ->mutable_max_json_body_size()
      ->set_value(128);
  filter_ = std::make_unique<AiProtocolManagerFilter>(std::make_shared<const FilterConfig>(
      proto, *stats_store_.rootScope(),
      AiFilterFactories{[](const AiFilterContext&) -> AiFilterSharedPtr {
        return std::make_shared<UnaryTaggingAiFilter>("tagged");
      }},
      factory_));
  filter_->setDecoderFilterCallbacks(callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  // Advertise content-length > max_json_body_size (128), while sending a body smaller than 128
  // bytes so only the header check in encodeHeaders() can trigger response_body_too_large.
  Http::TestResponseHeaderMapImpl resp_headers{
      {":status", "200"}, {"content-type", "application/json"}, {"content-length", "1000"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);
  EXPECT_TRUE(resp_headers.getContentLengthValue().empty());
  EXPECT_EQ(counterValue("response_body_too_large"), 1);

  Buffer::OwnedImpl json_chunk(
      R"({"model":"gpt-4","usage":{"prompt_tokens":5,"completion_tokens":7,"total_tokens":12}})");
  EXPECT_EQ(filter_->encodeData(json_chunk, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(counterValue("token_usage_failed"), 1);
  EXPECT_EQ(counterValue("token_usage_found"), 0);
  EXPECT_EQ(
      encoded_injected_.toString(),
      R"({"model":"gpt-4","usage":{"prompt_tokens":5,"completion_tokens":7,"total_tokens":12},"tagged":true})");
}

class FailingTestExternalBuffer : public ExternalBuffer {
public:
  enum class FailMode { Write, Read };

  FailingTestExternalBuffer(Event::Dispatcher& dispatcher, FailMode mode)
      : dispatcher_(dispatcher), mode_(mode) {}

  void write(Buffer::InstancePtr data, bool, WriteCallback cb) override {
    if (mode_ == FailMode::Write) {
      auto alive = alive_;
      dispatcher_.post([alive, cb = std::move(cb)]() mutable {
        if (*alive) {
          cb(ExternalBufferStatus::Error);
        }
      });
      return;
    }
    stored_ += data->toString();
    auto alive = alive_;
    dispatcher_.post([alive, cb = std::move(cb)]() mutable {
      if (*alive) {
        cb(ExternalBufferStatus::Ok);
      }
    });
  }

  void read(uint64_t, uint64_t, ReadCallback cb) override {
    auto alive = alive_;
    dispatcher_.post([alive, cb = std::move(cb)]() mutable {
      if (*alive) {
        cb(ExternalBufferStatus::Error, nullptr);
      }
    });
  }

  uint64_t length() const override { return stored_.size(); }

  ~FailingTestExternalBuffer() override { *alive_ = false; }

private:
  Event::Dispatcher& dispatcher_;
  FailMode mode_;
  std::string stored_;
  std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

class FailingTestExternalBufferFactory : public ExternalBufferFactory {
public:
  using ExternalBufferFactory::createBuffer;
  explicit FailingTestExternalBufferFactory(FailingTestExternalBuffer::FailMode mode)
      : mode_(mode) {}

  ExternalBufferPtr createBuffer(Event::Dispatcher& dispatcher) override {
    return std::make_unique<FailingTestExternalBuffer>(dispatcher, mode_);
  }

private:
  FailingTestExternalBuffer::FailMode mode_;
};

TEST_F(AiProtocolManagerFilterTest, ExternalBufferWriteErrorSendsSingle500) {
  ON_CALL(callbacks_, bufferLimit()).WillByDefault(testing::Return(0));
  factory_ = std::make_shared<FailingTestExternalBufferFactory>(
      FailingTestExternalBuffer::FailMode::Write);
  createFilter(/*parse_unconfigured_routes=*/true);
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  // Non-JSON payload takes the passthrough streamPayload() path, which awaits the failing external
  // write; both IngestionBufferManager and on_complete observe the failure, but
  // notifyUnrecoverableError() must emit a single 500 local reply and inject nothing.
  Buffer::OwnedImpl body("not-json");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 1);
  EXPECT_EQ(local_reply_code_, Http::Code::InternalServerError);
  EXPECT_EQ(local_reply_details_, "ai_protocol_manager_external_buffer_error");
  EXPECT_EQ(counterValue("request_external_buffer_error"), 1);
  EXPECT_EQ(inject_calls_, 0);
}

TEST_F(AiProtocolManagerFilterTest, ExternalBufferReadErrorSendsSingle500) {
  ON_CALL(callbacks_, bufferLimit()).WillByDefault(testing::Return(0));
  factory_ =
      std::make_shared<FailingTestExternalBufferFactory>(FailingTestExternalBuffer::FailMode::Read);
  createFilter(/*parse_unconfigured_routes=*/true);
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  // Oversized string value creates an ExternalRef so Serializer::serialize() reads from
  // PayloadReader -> ExternalBuffer::read(), surfacing DataLossError through RequestFilterManager
  // to AiProtocolManagerFilter's on_complete -> notifyUnrecoverableError().
  Buffer::OwnedImpl body(oversizedModelPayload());
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 1);
  EXPECT_EQ(local_reply_code_, Http::Code::InternalServerError);
  EXPECT_EQ(local_reply_details_, "ai_protocol_manager_external_buffer_error");
  EXPECT_EQ(counterValue("request_external_buffer_error"), 1);
  EXPECT_FALSE(injected_end_stream_);
}

TEST_F(AiProtocolManagerFilterTest, InvalidJsonLocalReplySuppressesLateExternalBufferWriteError) {
  ON_CALL(callbacks_, bufferLimit()).WillByDefault(testing::Return(0));
  factory_ = std::make_shared<FailingTestExternalBufferFactory>(
      FailingTestExternalBuffer::FailMode::Write);
  setRouteConfig();
  createFilter();
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  // First chunk exceeds bufferLimit(0) and starts an async failing write.
  Buffer::OwnedImpl chunk1(R"({"model":"gpt-4",)");
  EXPECT_EQ(filter_->decodeData(chunk1, false), Http::FilterDataStatus::StopIterationNoBuffer);

  // Second chunk fails JSON parsing, sending a 400 and detaching decode_bridge_.
  Buffer::OwnedImpl chunk2("not-json}");
  EXPECT_EQ(filter_->decodeData(chunk2, true), Http::FilterDataStatus::StopIterationNoBuffer);

  // Draining any queued async write completion must not emit a duplicate 500 or bump error stats.
  drain();
  EXPECT_EQ(local_reply_calls_, 1);
  EXPECT_EQ(local_reply_code_, Http::Code::BadRequest);
  EXPECT_EQ(local_reply_details_, "ai_protocol_manager_invalid_json");
  EXPECT_EQ(counterValue("request_external_buffer_error"), 0);
}

// When a self-owned decode IngestionBufferManager fails asynchronously while a parsed JSON request
// (with no ExternalRefs) is still in the AI filter pipeline, finalizeDecode()'s on_complete must
// suppress terminal end_stream injection after the 500 local reply.
TEST_F(AiProtocolManagerFilterTest, ParsedJsonAsyncExternalBufferWriteErrorSuppressesEndStream) {
  class YieldingPassThroughAiFilter : public AiFilter {
  public:
    Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                         AiRequestPropagator propagate_request,
                                         LocalReplier) override {
      ASSIGN_OR_CO_RETURN(AiRequestPtr request, co_await std::move(receive_request)());
      CO_RETURN_IF_ERROR(co_await Coroutine::yield());
      co_return co_await std::move(propagate_request)(std::move(request));
    }
  };

  ON_CALL(callbacks_, bufferLimit()).WillByDefault(testing::Return(0));
  factory_ = std::make_shared<FailingTestExternalBufferFactory>(
      FailingTestExternalBuffer::FailMode::Write);
  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
    return std::make_shared<YieldingPassThroughAiFilter>();
  }});
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  // Small valid JSON with no ExternalRefs: Serializer::serialize() completes with OkStatus()
  // without reading decode_payload_reader_, exercising on_complete's decodeRejected() guard.
  Buffer::OwnedImpl body(R"({"model":"gpt-4","a":1})");
  EXPECT_EQ(filter_->decodeData(body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 1);
  EXPECT_EQ(local_reply_code_, Http::Code::InternalServerError);
  EXPECT_EQ(local_reply_details_, "ai_protocol_manager_external_buffer_error");
  EXPECT_EQ(counterValue("request_external_buffer_error"), 1);
  EXPECT_EQ(inject_calls_, 0);
  EXPECT_FALSE(injected_end_stream_);
}

// On the SSE response path, an async ExternalBuffer::write() failure sends a single 500 local
// reply and suppresses terminal end_stream injection in onEncodeComplete() even when the AI filter
// drops all frames and finishes with OkStatus().
TEST_F(AiProtocolManagerFilterTest, SseResponseExternalBufferWriteErrorSendsSingle500) {
  class YieldingDroppingSseFilter : public AiFilter {
  public:
    Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                         AiRequestPropagator propagate_request,
                                         LocalReplier) override {
      ASSIGN_OR_CO_RETURN(AiRequestPtr request, co_await std::move(receive_request)());
      co_return co_await std::move(propagate_request)(std::move(request));
    }
    Coroutine::Task<absl::Status> encodeSSE(SseStreamReceiver receive,
                                            SseStreamPropagator) override {
      while (true) {
        ASSIGN_OR_CO_RETURN(auto event, co_await receive());
        if (!event.has_value()) {
          break;
        }
        CO_RETURN_IF_ERROR(co_await Coroutine::yield());
      }
      co_return absl::OkStatus();
    }
  };

  // Keep the small request in memory so only the 70 KiB SSE response frame spills to
  // ExternalBuffer.
  ON_CALL(callbacks_, bufferLimit()).WillByDefault(testing::Return(1024));
  factory_ = std::make_shared<FailingTestExternalBufferFactory>(
      FailingTestExternalBuffer::FailMode::Write);
  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
    return std::make_shared<YieldingDroppingSseFilter>();
  }});
  setRouteConfig();
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  Http::TestResponseHeaderMapImpl resp_headers{{":status", "200"},
                                               {"content-type", "text/event-stream"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);

  // Exceeds SseEventDecoder's 64 KiB in-memory threshold so data_store_ spills and fails writing.
  Buffer::OwnedImpl sse_chunk("data: " + std::string(70 * 1024, 'x') + "\n\n");
  EXPECT_EQ(filter_->encodeData(sse_chunk, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(encode_local_reply_calls_, 1);
  EXPECT_EQ(encode_local_reply_code_, Http::Code::InternalServerError);
  EXPECT_EQ(counterValue("response_external_buffer_error"), 1);
  EXPECT_EQ(encoded_inject_calls_, 0);
  EXPECT_FALSE(encoded_injected_end_stream_);
}

// On the SSE response path, an ExternalBuffer::read() failure during SseEventSerializer::serialize
// propagates DataLossError through onEncodeComplete() to send a single 500 local reply.
TEST_F(AiProtocolManagerFilterTest, SseResponseExternalBufferReadErrorSendsSingle500) {
  factory_ =
      std::make_shared<FailingTestExternalBufferFactory>(FailingTestExternalBuffer::FailMode::Read);
  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
    return std::make_shared<SseTaggingAiFilter>("tagged");
  }});
  setRouteConfig();
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  Http::TestResponseHeaderMapImpl resp_headers{{":status", "200"},
                                               {"content-type", "text/event-stream"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);

  // Offloaded raw SSE payload forces SseEventSerializer -> streamPayload -> ExternalBuffer::read().
  Buffer::OwnedImpl sse_chunk("data: " + std::string(70 * 1024, 'x') + "\n\n");
  EXPECT_EQ(filter_->encodeData(sse_chunk, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(encode_local_reply_calls_, 1);
  EXPECT_EQ(encode_local_reply_code_, Http::Code::InternalServerError);
  EXPECT_EQ(counterValue("response_external_buffer_error"), 1);
  EXPECT_FALSE(encoded_injected_end_stream_);
}

// An AiFilter returning a plain absl::DataLossError on the request path must not be mistaken for
// an external-buffer failure: it returns 502 (ai_protocol_manager_filter_rejected) without
// incrementing request_external_buffer_error.
TEST_F(AiProtocolManagerFilterTest, AiFilterDataLossErrorIsNotExternalBufferError) {
  class DataLossAiFilter : public AiFilter {
  public:
    Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request, AiRequestPropagator,
                                         LocalReplier) override {
      ASSIGN_OR_CO_RETURN(AiRequestPtr request, co_await std::move(receive_request)());
      (void)request;
      co_return absl::DataLossError("upstream metadata corrupt");
    }
  };

  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
    return std::make_shared<DataLossAiFilter>();
  }});
  setRouteConfig();
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4"})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(local_reply_calls_, 1);
  EXPECT_EQ(local_reply_code_, Http::Code::BadGateway);
  EXPECT_EQ(local_reply_details_, "ai_protocol_manager_filter_rejected");
  EXPECT_EQ(counterValue("request_external_buffer_error"), 0);
}

// An AiFilter returning a plain absl::DataLossError on the SSE response path must return 502
// rather than 500 or incrementing response_external_buffer_error.
TEST_F(AiProtocolManagerFilterTest, SseAiFilterDataLossErrorIsNotExternalBufferError) {
  class SseDataLossAiFilter : public AiFilter {
  public:
    Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                         AiRequestPropagator propagate_request,
                                         LocalReplier) override {
      ASSIGN_OR_CO_RETURN(AiRequestPtr request, co_await std::move(receive_request)());
      co_return co_await std::move(propagate_request)(std::move(request));
    }
    Coroutine::Task<absl::Status> encodeSSE(SseStreamReceiver receive,
                                            SseStreamPropagator) override {
      ASSIGN_OR_CO_RETURN(auto event, co_await receive());
      (void)event;
      co_return absl::DataLossError("filter detected corrupt SSE payload");
    }
  };

  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
    return std::make_shared<SseDataLossAiFilter>();
  }});
  setRouteConfig();
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4"})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  Http::TestResponseHeaderMapImpl resp_headers{{":status", "200"},
                                               {"content-type", "text/event-stream"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);

  Buffer::OwnedImpl sse_chunk("data: {\"ok\":true}\n\n");
  EXPECT_EQ(filter_->encodeData(sse_chunk, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(encode_local_reply_calls_, 1);
  EXPECT_EQ(encode_local_reply_code_, Http::Code::BadGateway);
  EXPECT_EQ(counterValue("response_external_buffer_error"), 0);
}

// An AiFilter returning absl::CancelledError on the SSE response path must fail the stream with
// 502 rather than being silently swallowed and stalling the HTTP response.
TEST_F(AiProtocolManagerFilterTest, SseAiFilterCancelledErrorSends502) {
  class SseCancelledAiFilter : public AiFilter {
  public:
    Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                         AiRequestPropagator propagate_request,
                                         LocalReplier) override {
      ASSIGN_OR_CO_RETURN(AiRequestPtr request, co_await std::move(receive_request)());
      co_return co_await std::move(propagate_request)(std::move(request));
    }
    Coroutine::Task<absl::Status> encodeSSE(SseStreamReceiver receive,
                                            SseStreamPropagator) override {
      ASSIGN_OR_CO_RETURN(auto event, co_await receive());
      (void)event;
      co_return absl::CancelledError("downstream sidecar RPC cancelled");
    }
  };

  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
    return std::make_shared<SseCancelledAiFilter>();
  }});
  setRouteConfig();
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4"})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  Http::TestResponseHeaderMapImpl resp_headers{{":status", "200"},
                                               {"content-type", "text/event-stream"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);

  Buffer::OwnedImpl sse_chunk("data: {\"ok\":true}\n\n");
  EXPECT_EQ(filter_->encodeData(sse_chunk, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(encode_local_reply_calls_, 1);
  EXPECT_EQ(encode_local_reply_code_, Http::Code::BadGateway);
  EXPECT_EQ(counterValue("response_external_buffer_error"), 0);
  EXPECT_FALSE(encoded_injected_end_stream_);
}

// When a spilled SSE frame fails its async external-buffer write (triggering a 500 local reply),
// a subsequent in-memory SSE frame propagated by the filter must not be injected into the failed
// encode filter chain.
TEST_F(AiProtocolManagerFilterTest, SseAsyncWriteErrorDoesNotInjectSubsequentFrameAfter500) {
  class DropFirstYieldAndForwardRestSseFilter : public AiFilter {
  public:
    Coroutine::Task<absl::Status> decode(AiRequestReceiver receive_request,
                                         AiRequestPropagator propagate_request,
                                         LocalReplier) override {
      ASSIGN_OR_CO_RETURN(AiRequestPtr request, co_await std::move(receive_request)());
      co_return co_await std::move(propagate_request)(std::move(request));
    }
    Coroutine::Task<absl::Status> encodeSSE(SseStreamReceiver receive,
                                            SseStreamPropagator propagate) override {
      bool first = true;
      while (true) {
        ASSIGN_OR_CO_RETURN(auto event, co_await receive());
        if (!event.has_value()) {
          break;
        }
        CO_RETURN_IF_ERROR(co_await Coroutine::yield());
        if (first) {
          first = false;
          continue;
        }
        CO_RETURN_IF_ERROR(co_await propagate(std::move(*event)));
      }
      co_return absl::OkStatus();
    }
  };

  ON_CALL(callbacks_, bufferLimit()).WillByDefault(testing::Return(1024));
  factory_ = std::make_shared<FailingTestExternalBufferFactory>(
      FailingTestExternalBuffer::FailMode::Write);
  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
    return std::make_shared<DropFirstYieldAndForwardRestSseFilter>();
  }});
  setRouteConfig();
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  Http::TestResponseHeaderMapImpl resp_headers{{":status", "200"},
                                               {"content-type", "text/event-stream"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);

  Buffer::OwnedImpl sse_chunk("data: " + std::string(70 * 1024, 'x') +
                              "\n\ndata: {\"ok\":true}\n\n");
  EXPECT_EQ(filter_->encodeData(sse_chunk, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();

  EXPECT_EQ(encode_local_reply_calls_, 1);
  EXPECT_EQ(encode_local_reply_code_, Http::Code::InternalServerError);
  EXPECT_EQ(counterValue("response_external_buffer_error"), 1);
  EXPECT_EQ(encoded_inject_calls_, 0);
  EXPECT_FALSE(encoded_injected_end_stream_);
}

// When max_in_memory_bytes is unset, the stream's decoderBufferLimit() remains the spill
// threshold: payloads up to that limit stay in memory without touching the external buffer.
TEST_F(AiProtocolManagerFilterTest, MaxInMemoryBytesUnsetUsesDecoderBufferLimit) {
  auto recording = std::make_shared<RecordingExternalBufferFactory>();
  factory_ = recording;
  ON_CALL(callbacks_, bufferLimit()).WillByDefault(testing::Return(1024));

  createFilter(/*parse_unconfigured_routes=*/true);
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);
  const std::string at_limit(1024, 'a');
  Buffer::OwnedImpl body_at_limit(at_limit);
  EXPECT_EQ(filter_->decodeData(body_at_limit, true),
            Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_TRUE(recording->writes_.empty());
  drain();
  EXPECT_TRUE(injected_end_stream_);
  EXPECT_EQ(injected_.toString(), at_limit);

  // One byte over decoderBufferLimit() spills to the external buffer.
  injected_.drain(injected_.length());
  injected_end_stream_ = false;
  createFilter(/*parse_unconfigured_routes=*/true);
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);
  const std::string over_limit(1025, 'b');
  Buffer::OwnedImpl body_over_limit(over_limit);
  EXPECT_EQ(filter_->decodeData(body_over_limit, true),
            Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_EQ(recording->writes_.size(), 1);
  EXPECT_EQ(recording->writes_[0].size, 1025);
  EXPECT_TRUE(injected_end_stream_);
  EXPECT_EQ(injected_.toString(), over_limit);
}

// When max_in_memory_bytes is below decoderBufferLimit(), payloads spill once they exceed
// max_in_memory_bytes and ingest back-pressure triggers at twice max_in_memory_bytes.
TEST_F(AiProtocolManagerFilterTest,
       MaxInMemoryBytesSpillsBelowDecoderBufferLimitAndCapsBridgeWatermark) {
  auto recording = std::make_shared<RecordingExternalBufferFactory>();
  factory_ = recording;
  ON_CALL(callbacks_, bufferLimit()).WillByDefault(testing::Return(1024));

  int pause_calls = 0;
  int resume_calls = 0;
  ON_CALL(callbacks_, onDecoderFilterAboveWriteBufferHighWatermark()).WillByDefault([&]() {
    ++pause_calls;
  });
  ON_CALL(callbacks_, onDecoderFilterBelowWriteBufferLowWatermark()).WillByDefault([&]() {
    ++resume_calls;
  });

  // A payload up to max_in_memory_bytes (64) stays in memory with zero external-buffer writes.
  createFilter(/*parse_unconfigured_routes=*/true, /*inline_string_threshold_bytes=*/0,
               /*max_in_memory_bytes=*/64);
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);
  const std::string small(64, 'a');
  Buffer::OwnedImpl small_body(small);
  EXPECT_EQ(filter_->decodeData(small_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_TRUE(recording->writes_.empty());
  drain();
  EXPECT_EQ(injected_.toString(), small);
  EXPECT_EQ(pause_calls, 0);

  // A streaming payload over 64 spills, and crossing 2 * 64 = 128 unacked bytes trips ingest
  // back-pressure well before decoderBufferLimit() (1024).
  injected_.drain(injected_.length());
  injected_end_stream_ = false;
  createFilter(/*parse_unconfigured_routes=*/true, /*inline_string_threshold_bytes=*/0,
               /*max_in_memory_bytes=*/64);
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl chunk1(std::string(64, 'x'));
  EXPECT_EQ(filter_->decodeData(chunk1, false), Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_EQ(pause_calls, 0);

  // 128 bytes total: spills (> 64) and reaches high_watermark_ (128), not yet paused.
  Buffer::OwnedImpl chunk2(std::string(64, 'y'));
  EXPECT_EQ(filter_->decodeData(chunk2, false), Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_EQ(pause_calls, 0);

  // 129 bytes total: exceeds 2 * 64 = 128, tripping back-pressure and flushing the write.
  Buffer::OwnedImpl chunk3("z");
  EXPECT_EQ(filter_->decodeData(chunk3, false), Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_EQ(pause_calls, 1);
  EXPECT_EQ(resume_calls, 0);
  ASSERT_EQ(recording->writes_.size(), 1);
  EXPECT_EQ(recording->writes_[0].size, 129);
  EXPECT_FALSE(recording->writes_[0].end_stream);

  // Completing the write releases all 129 unacked bytes (<= low_watermark_ 64) and resumes reads.
  drain();
  EXPECT_EQ(resume_calls, 1);

  Buffer::OwnedImpl empty;
  EXPECT_EQ(filter_->decodeData(empty, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  EXPECT_TRUE(injected_end_stream_);
  EXPECT_EQ(injected_.toString(), std::string(64, 'x') + std::string(64, 'y') + "z");
}

// When 2 * max_in_memory_bytes exceeds decoderBufferLimit(), the ingest watermark stays capped at
// decoderBufferLimit().
TEST_F(AiProtocolManagerFilterTest, MaxInMemoryBytesCapsDoubleWatermarkAtDecoderBufferLimit) {
  auto recording = std::make_shared<RecordingExternalBufferFactory>();
  factory_ = recording;
  ON_CALL(callbacks_, bufferLimit()).WillByDefault(testing::Return(1024));

  int pause_calls = 0;
  int resume_calls = 0;
  ON_CALL(callbacks_, onDecoderFilterAboveWriteBufferHighWatermark()).WillByDefault([&]() {
    ++pause_calls;
  });
  ON_CALL(callbacks_, onDecoderFilterBelowWriteBufferLowWatermark()).WillByDefault([&]() {
    ++resume_calls;
  });

  // Spill threshold = 768, bridge high watermark = min(2 * 768, 1024) = 1024.
  createFilter(/*parse_unconfigured_routes=*/true, /*inline_string_threshold_bytes=*/0,
               /*max_in_memory_bytes=*/768);
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl chunk1(std::string(768, 'a'));
  EXPECT_EQ(filter_->decodeData(chunk1, false), Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_EQ(pause_calls, 0);

  // Spills at 1024 bytes (> 768), at high_watermark_ (1024), not yet paused.
  Buffer::OwnedImpl chunk2(std::string(256, 'b'));
  EXPECT_EQ(filter_->decodeData(chunk2, false), Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_EQ(pause_calls, 0);

  // Crossing 1024 bytes trips back-pressure at decoderBufferLimit(), not 1536.
  Buffer::OwnedImpl chunk3("c");
  EXPECT_EQ(filter_->decodeData(chunk3, false), Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_EQ(pause_calls, 1);
  ASSERT_EQ(recording->writes_.size(), 1);
  EXPECT_EQ(recording->writes_[0].size, 1025);

  drain();
  EXPECT_EQ(resume_calls, 1);

  Buffer::OwnedImpl empty;
  EXPECT_EQ(filter_->decodeData(empty, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  EXPECT_TRUE(injected_end_stream_);
  EXPECT_EQ(injected_.toString(), std::string(768, 'a') + std::string(256, 'b') + "c");
}

// When max_in_memory_bytes exceeds decoderBufferLimit(), both the spill threshold and ingest
// watermark are capped at decoderBufferLimit().
TEST_F(AiProtocolManagerFilterTest, MaxInMemoryBytesExceedingDecoderBufferLimitIsCapped) {
  auto recording = std::make_shared<RecordingExternalBufferFactory>();
  factory_ = recording;
  ON_CALL(callbacks_, bufferLimit()).WillByDefault(testing::Return(256));

  int pause_calls = 0;
  ON_CALL(callbacks_, onDecoderFilterAboveWriteBufferHighWatermark()).WillByDefault([&]() {
    ++pause_calls;
  });

  createFilter(/*parse_unconfigured_routes=*/true, /*inline_string_threshold_bytes=*/0,
               /*max_in_memory_bytes=*/1024);
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl chunk1(std::string(256, 'a'));
  EXPECT_EQ(filter_->decodeData(chunk1, false), Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_EQ(pause_calls, 0);
  EXPECT_TRUE(recording->writes_.empty());

  // 257 bytes crosses the capped 256-byte limit: spills and pauses immediately.
  Buffer::OwnedImpl chunk2("b");
  EXPECT_EQ(filter_->decodeData(chunk2, false), Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_EQ(pause_calls, 1);
  ASSERT_EQ(recording->writes_.size(), 1);
  EXPECT_EQ(recording->writes_[0].size, 257);

  Buffer::OwnedImpl empty;
  EXPECT_EQ(filter_->decodeData(empty, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  EXPECT_TRUE(injected_end_stream_);
  EXPECT_EQ(injected_.toString(), std::string(256, 'a') + "b");
}

// Setting max_in_memory_bytes to 0 offloads from the first byte while keeping ingest
// back-pressure active at decoderBufferLimit() instead of disabling flow control.
TEST_F(AiProtocolManagerFilterTest,
       MaxInMemoryBytesZeroOffloadsImmediatelyAndPreservesIngestBackpressure) {
  auto recording = std::make_shared<RecordingExternalBufferFactory>();
  factory_ = recording;
  ON_CALL(callbacks_, bufferLimit()).WillByDefault(testing::Return(128));

  int pause_calls = 0;
  int resume_calls = 0;
  ON_CALL(callbacks_, onDecoderFilterAboveWriteBufferHighWatermark()).WillByDefault([&]() {
    ++pause_calls;
  });
  ON_CALL(callbacks_, onDecoderFilterBelowWriteBufferLowWatermark()).WillByDefault([&]() {
    ++resume_calls;
  });

  // Even a 10-byte payload (well below decoderBufferLimit() = 128) offloads immediately.
  createFilter(/*parse_unconfigured_routes=*/true, /*inline_string_threshold_bytes=*/0,
               /*max_in_memory_bytes=*/0);
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);
  Buffer::OwnedImpl tiny("0123456789");
  EXPECT_EQ(filter_->decodeData(tiny, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_EQ(recording->writes_.size(), 1);
  EXPECT_EQ(recording->writes_[0].size, 10);
  EXPECT_EQ(injected_.toString(), "0123456789");

  // Streaming past decoderBufferLimit() (128) still pauses the source.
  recording->writes_.clear();
  injected_.drain(injected_.length());
  injected_end_stream_ = false;
  createFilter(/*parse_unconfigured_routes=*/true, /*inline_string_threshold_bytes=*/0,
               /*max_in_memory_bytes=*/0);
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl chunk1(std::string(128, 'a'));
  EXPECT_EQ(filter_->decodeData(chunk1, false), Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_EQ(pause_calls, 0);

  Buffer::OwnedImpl chunk2("b");
  EXPECT_EQ(filter_->decodeData(chunk2, false), Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_EQ(pause_calls, 1);
  ASSERT_EQ(recording->writes_.size(), 1);
  EXPECT_EQ(recording->writes_[0].size, 129);

  drain();
  EXPECT_EQ(resume_calls, 1);

  Buffer::OwnedImpl empty;
  EXPECT_EQ(filter_->decodeData(empty, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  EXPECT_TRUE(injected_end_stream_);
  EXPECT_EQ(injected_.toString(), std::string(128, 'a') + "b");
}

// When the stream has no buffer limit (decoderBufferLimit() == 0), a configured
// max_in_memory_bytes still sets both the spill threshold and the 2x ingest watermark.
TEST_F(AiProtocolManagerFilterTest, MaxInMemoryBytesAppliesWhenDecoderBufferLimitIsZero) {
  auto recording = std::make_shared<RecordingExternalBufferFactory>();
  factory_ = recording;
  ON_CALL(callbacks_, bufferLimit()).WillByDefault(testing::Return(0));

  int pause_calls = 0;
  int resume_calls = 0;
  ON_CALL(callbacks_, onDecoderFilterAboveWriteBufferHighWatermark()).WillByDefault([&]() {
    ++pause_calls;
  });
  ON_CALL(callbacks_, onDecoderFilterBelowWriteBufferLowWatermark()).WillByDefault([&]() {
    ++resume_calls;
  });

  // Up to 64 bytes stays in memory even though decoderBufferLimit() is 0.
  createFilter(/*parse_unconfigured_routes=*/true, /*inline_string_threshold_bytes=*/0,
               /*max_in_memory_bytes=*/64);
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);
  const std::string small(64, 'a');
  Buffer::OwnedImpl small_body(small);
  EXPECT_EQ(filter_->decodeData(small_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_TRUE(recording->writes_.empty());
  drain();
  EXPECT_EQ(injected_.toString(), small);

  // Over 64 bytes spills and trips ingest back-pressure above 2 * 64 = 128 bytes.
  injected_.drain(injected_.length());
  injected_end_stream_ = false;
  createFilter(/*parse_unconfigured_routes=*/true, /*inline_string_threshold_bytes=*/0,
               /*max_in_memory_bytes=*/64);
  ASSERT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl chunk1(std::string(128, 'x'));
  EXPECT_EQ(filter_->decodeData(chunk1, false), Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_EQ(pause_calls, 0);

  Buffer::OwnedImpl chunk2("y");
  EXPECT_EQ(filter_->decodeData(chunk2, false), Http::FilterDataStatus::StopIterationNoBuffer);
  EXPECT_EQ(pause_calls, 1);
  ASSERT_EQ(recording->writes_.size(), 1);
  EXPECT_EQ(recording->writes_[0].size, 129);

  drain();
  EXPECT_EQ(resume_calls, 1);

  Buffer::OwnedImpl empty;
  EXPECT_EQ(filter_->decodeData(empty, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  EXPECT_TRUE(injected_end_stream_);
  EXPECT_EQ(injected_.toString(), std::string(128, 'x') + "y");
}

// When no AI filter in the chain handles responses (e.g. request_info / schema_validation only),
// responses pass through untouched: Content-Length is preserved and non-JSON/malformed bodies
// do not trigger a 502 Bad Gateway.
TEST_F(AiProtocolManagerFilterTest, RequestOnlyAiFiltersDoNotInterceptResponse) {
  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
    return std::make_shared<PassThroughAiFilter>();
  }});
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  Http::TestResponseHeaderMapImpl resp_headers{
      {":status", "200"}, {"content-type", "application/json"}, {"content-length", "8"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);
  EXPECT_EQ(resp_headers.getContentLengthValue(), "8");

  Buffer::OwnedImpl resp_body("not json");
  EXPECT_EQ(filter_->encodeData(resp_body, true), Http::FilterDataStatus::Continue);
  EXPECT_EQ(resp_body.toString(), "not json");
  EXPECT_EQ(encode_local_reply_calls_, 0);
}

// Request-only AI filters also leave SSE responses untouched.
TEST_F(AiProtocolManagerFilterTest, RequestOnlyAiFiltersDoNotInterceptSseResponse) {
  createFilterWithAiFilters({[](const AiFilterContext&) -> AiFilterSharedPtr {
    return std::make_shared<PassThroughAiFilter>();
  }});
  setRouteConfig();
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  Http::TestResponseHeaderMapImpl resp_headers{
      {":status", "200"}, {"content-type", "text/event-stream"}, {"content-length", "14"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);
  EXPECT_EQ(resp_headers.getContentLengthValue(), "14");

  Buffer::OwnedImpl resp_body("data: raw\n\n");
  EXPECT_EQ(filter_->encodeData(resp_body, true), Http::FilterDataStatus::Continue);
  EXPECT_EQ(resp_body.toString(), "data: raw\n\n");
  EXPECT_EQ(encode_local_reply_calls_, 0);
}

// A request-only AI filter chain combined with `response_handling.token_usage` on the same HTTP
// filter skips response filtering (preserving Content-Length and never mutating the body) while
// still extracting and publishing `envoy.ai.token_usage` metadata.
TEST_F(AiProtocolManagerFilterTest, RequestOnlyAiFiltersPreserveTokenUsageExtraction) {
  if (filter_ != nullptr) {
    filter_->onDestroy();
  }
  envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager proto;
  proto.mutable_request_handling();
  proto.mutable_response_handling()->mutable_token_usage();
  filter_ = std::make_unique<AiProtocolManagerFilter>(std::make_shared<const FilterConfig>(
      proto, *stats_store_.rootScope(),
      AiFilterFactories{[](const AiFilterContext&) -> AiFilterSharedPtr {
        return std::make_shared<PassThroughAiFilter>();
      }},
      factory_));
  filter_->setDecoderFilterCallbacks(callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  setRouteConfig();
  ON_CALL(encoder_callbacks_, streamInfo())
      .WillByDefault(testing::ReturnRef(callbacks_.stream_info_));
  std::string published_ns;
  Protobuf::Any published_any;
  ON_CALL(callbacks_.stream_info_, setDynamicTypedMetadata(_, _))
      .WillByDefault(testing::Invoke([&](const std::string& ns, const Protobuf::Any& value) {
        published_ns = ns;
        published_any = value;
      }));
  EXPECT_EQ(decodeHeadersEngaging(), Http::FilterHeadersStatus::StopIteration);

  Buffer::OwnedImpl req_body(R"({"model":"gpt-4o","messages":[{"role":"user","content":"hi"}]})");
  EXPECT_EQ(filter_->decodeData(req_body, true), Http::FilterDataStatus::StopIterationNoBuffer);
  drain();
  ASSERT_TRUE(injected_end_stream_);

  const std::string usage_json =
      R"({"id":"chatcmpl-1","model":"gpt-4o","usage":{"prompt_tokens":10,"completion_tokens":5,"total_tokens":15}})";
  Http::TestResponseHeaderMapImpl resp_headers{
      {":status", "200"},
      {"content-type", "application/json"},
      {"content-length", std::to_string(usage_json.size())}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);
  EXPECT_EQ(resp_headers.getContentLengthValue(), std::to_string(usage_json.size()));

  Buffer::OwnedImpl resp_body(usage_json);
  EXPECT_EQ(filter_->encodeData(resp_body, true), Http::FilterDataStatus::Continue);
  EXPECT_EQ(resp_body.toString(), usage_json);
  EXPECT_EQ(encode_local_reply_calls_, 0);
  EXPECT_EQ(counterValue("token_usage_found"), 1);

  EXPECT_EQ(published_ns, "envoy.ai.token_usage");
  envoy::data::ai::v3::TokenUsage published;
  ASSERT_TRUE(published_any.UnpackTo(&published));
  EXPECT_EQ(published.input_tokens().value(), 10);
  EXPECT_EQ(published.output_tokens().value(), 5);
  EXPECT_EQ(published.total_tokens().value(), 15);
}

// Content-Encoding on the request path mirrors response handling: any non-identity coding
// (e.g. gzip or zstd) skips holding/parsing and counts `request_unsupported_content_encoding`
// only for eligible JSON requests; identity-only variants proceed normally.
TEST_F(AiProtocolManagerFilterTest, RequestContentEncodingMatrix) {
  constexpr char kGzipBytes[] = {'\x1f', '\x8b', '\x08', '\x00', 'g', 'z', 'i', 'p'};
  // Declared named route with gzip.
  {
    createFilter();
    setRouteConfig();
    request_headers_ = Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                      {":path", "/v1/messages"},
                                                      {"content-type", "application/json"},
                                                      {"content-encoding", "gzip"}};
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::Continue);
    Buffer::OwnedImpl compressed(kGzipBytes, sizeof(kGzipBytes));
    EXPECT_EQ(filter_->decodeData(compressed, /*end_stream=*/true),
              Http::FilterDataStatus::Continue);
    EXPECT_EQ(local_reply_calls_, 0);
    EXPECT_EQ(RequestLlmProtocol::fromFilterState(*callbacks_.stream_info_.filterState()),
              LLMProtocol::Unspecified);
    EXPECT_EQ(counterValue("request_unsupported_content_encoding"), 1);
  }
  // Declared named route with repeated headers: identity then zstd.
  {
    createFilter();
    setRouteConfig();
    request_headers_ = Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                      {":path", "/v1/responses"},
                                                      {"content-type", "application/json"},
                                                      {"content-encoding", "identity"},
                                                      {"content-encoding", "zstd"}};
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::Continue);
    EXPECT_EQ(counterValue("request_unsupported_content_encoding"), 2);
  }
  // Comma-separated codings in one header entry.
  {
    createFilter();
    setRouteConfig();
    request_headers_ = Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                      {":path", "/v1/messages"},
                                                      {"content-type", "application/json"},
                                                      {"content-encoding", "identity, gzip"}};
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::Continue);
    EXPECT_EQ(counterValue("request_unsupported_content_encoding"), 3);
  }
  // Empty list element, empty value, and whitespace-only value are malformed and skipped.
  {
    uint64_t expected_count = 3;
    for (const absl::string_view value : {"identity,,identity", "", "   "}) {
      createFilter();
      setRouteConfig();
      request_headers_ = Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                        {":path", "/v1/messages"},
                                                        {"content-type", "application/json"},
                                                        {"content-encoding", std::string(value)}};
      EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
                Http::FilterHeadersStatus::Continue)
          << value;
      EXPECT_EQ(counterValue("request_unsupported_content_encoding"), ++expected_count) << value;
    }
  }
  // Unnamed per-route `request {}` (BestEffort) with gzip skips without buffering or passthrough.
  {
    createFilter(/*parse_unconfigured_routes=*/false);
    PerRouteProto unnamed;
    unnamed.mutable_request();
    setRouteConfig(unnamed);
    request_headers_ = Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                      {":path", "/v1/messages"},
                                                      {"content-type", "application/json"},
                                                      {"content-encoding", "gzip"}};
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::Continue);
    Buffer::OwnedImpl compressed(kGzipBytes, sizeof(kGzipBytes));
    EXPECT_EQ(filter_->decodeData(compressed, /*end_stream=*/true),
              Http::FilterDataStatus::Continue);
    EXPECT_EQ(counterValue("request_passthrough"), 0);
    EXPECT_EQ(counterValue("request_unsupported_content_encoding"), 7);
  }
  // Best-effort unconfigured route with compressed JSON skips without buffering.
  {
    createFilter(/*parse_unconfigured_routes=*/true);
    ON_CALL(callbacks_, mostSpecificPerFilterConfig()).WillByDefault(testing::Return(nullptr));
    request_headers_ = Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                      {":path", "/v1/messages"},
                                                      {"content-type", "application/json"},
                                                      {"content-encoding", "gzip"}};
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::Continue);
    EXPECT_EQ(counterValue("request_unsupported_content_encoding"), 8);
  }
  // Headers-only compressed JSON request has no body to inspect: skipped with no stat increment.
  {
    createFilter();
    setRouteConfig();
    request_headers_ = Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                      {":path", "/v1/messages"},
                                                      {"content-type", "application/json"},
                                                      {"content-encoding", "gzip"}};
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/true),
              Http::FilterHeadersStatus::Continue);
    EXPECT_EQ(counterValue("request_unsupported_content_encoding"), 8); // Unchanged.
  }
  // Unconfigured route with parse_unconfigured_routes=false: ineligible, so no stat increment.
  {
    createFilter(/*parse_unconfigured_routes=*/false);
    ON_CALL(callbacks_, mostSpecificPerFilterConfig()).WillByDefault(testing::Return(nullptr));
    request_headers_ = Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                      {":path", "/other"},
                                                      {"content-type", "application/json"},
                                                      {"content-encoding", "gzip"}};
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::Continue);
    EXPECT_EQ(counterValue("request_unsupported_content_encoding"), 8); // Unchanged.
  }
  // Non-JSON content type with gzip on a declared route: ineligible, so no stat increment.
  {
    createFilter();
    setRouteConfig();
    request_headers_ = Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                      {":path", "/upload"},
                                                      {"content-type", "text/plain"},
                                                      {"content-encoding", "gzip"}};
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::Continue);
    EXPECT_EQ(counterValue("request_unsupported_content_encoding"), 8); // Unchanged.
  }
  // Identity-only codings (case-insensitive, repeated, with optional whitespace) proceed normally.
  {
    createFilter();
    setRouteConfig();
    request_headers_ = Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                      {":path", "/v1/messages"},
                                                      {"content-type", "application/json"},
                                                      {"content-encoding", " identity , IDENTITY "},
                                                      {"content-encoding", "identity"}};
    EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
              Http::FilterHeadersStatus::StopIteration);
    Buffer::OwnedImpl body(R"({"model":"claude","messages":[]})");
    EXPECT_EQ(filter_->decodeData(body, /*end_stream=*/true),
              Http::FilterDataStatus::StopIterationNoBuffer);
    drain();
    EXPECT_EQ(local_reply_calls_, 0);
    EXPECT_EQ(counterValue("request_parsed"), 1);
    EXPECT_EQ(counterValue("request_unsupported_content_encoding"), 8); // Unchanged.
  }
}

// A filter-state-declared endpoint (e.g. dynamic classifier setting
// `envoy.ai.llm_protocol.request`) also skips compressed JSON requests rather than failing with
// 400 when no decompressor ran ahead of this filter.
TEST_F(AiProtocolManagerFilterTest, FilterStateDeclaredCompressedJsonRequestSkipped) {
  createFilter(/*parse_unconfigured_routes=*/false);
  callbacks_.stream_info_.filterState()->setData(
      FilterStateKeys::LlmProtocolRequest,
      std::make_shared<RequestLlmProtocol>(LLMProtocol::AnthropicMessages),
      StreamInfo::FilterState::LifeSpan::FilterChain);

  request_headers_ = Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                    {":path", "/v1/messages"},
                                                    {"content-type", "application/json"},
                                                    {"content-encoding", "gzip"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);

  constexpr char kGzipBytes[] = {'\x1f', '\x8b', '\x08', '\x00', 'g', 'z', 'i', 'p'};
  Buffer::OwnedImpl compressed(kGzipBytes, sizeof(kGzipBytes));
  EXPECT_EQ(filter_->decodeData(compressed, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_EQ(local_reply_calls_, 0);
  EXPECT_EQ(counterValue("request_parse_error"), 0);
  EXPECT_EQ(counterValue("request_unsupported_content_encoding"), 1);
}

// Skipping a compressed request does not prevent response-side token_usage extraction on an
// uncompressed 2xx response for the same declared route.
TEST_F(AiProtocolManagerFilterTest, CompressedRequestPreservesResponseTokenUsageExtraction) {
  if (filter_ != nullptr) {
    filter_->onDestroy();
  }
  envoy::extensions::filters::http::ai_protocol_manager::v3::AiProtocolManager proto;
  proto.mutable_request_handling();
  proto.mutable_response_handling()->mutable_token_usage();
  filter_ = std::make_unique<AiProtocolManagerFilter>(std::make_shared<const FilterConfig>(
      proto, *stats_store_.rootScope(), AiFilterFactories{}, factory_));
  filter_->setDecoderFilterCallbacks(callbacks_);
  filter_->setEncoderFilterCallbacks(encoder_callbacks_);

  PerRouteProto anthropic_route;
  anthropic_route.mutable_request()->set_llm_protocol(envoy::type::ai::v3::ANTHROPIC_MESSAGES);
  setRouteConfig(anthropic_route);
  ON_CALL(encoder_callbacks_, streamInfo())
      .WillByDefault(testing::ReturnRef(callbacks_.stream_info_));
  std::string published_ns;
  Protobuf::Any published_any;
  ON_CALL(callbacks_.stream_info_, setDynamicTypedMetadata(_, _))
      .WillByDefault(testing::Invoke([&](const std::string& ns, const Protobuf::Any& value) {
        published_ns = ns;
        published_any = value;
      }));

  request_headers_ = Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                    {":path", "/v1/messages"},
                                                    {"content-type", "application/json"},
                                                    {"content-encoding", "gzip"}};
  EXPECT_EQ(filter_->decodeHeaders(request_headers_, /*end_stream=*/false),
            Http::FilterHeadersStatus::Continue);
  constexpr char kGzipBytes[] = {'\x1f', '\x8b', '\x08', '\x00', 'g', 'z', 'i', 'p'};
  Buffer::OwnedImpl compressed(kGzipBytes, sizeof(kGzipBytes));
  EXPECT_EQ(filter_->decodeData(compressed, /*end_stream=*/true), Http::FilterDataStatus::Continue);
  EXPECT_EQ(counterValue("request_unsupported_content_encoding"), 1);

  const std::string usage_json =
      R"({"type":"message","model":"claude-opus-5","usage":{"input_tokens":12,"output_tokens":8}})";
  Http::TestResponseHeaderMapImpl resp_headers{{":status", "200"},
                                               {"content-type", "application/json"}};
  EXPECT_EQ(filter_->encodeHeaders(resp_headers, false), Http::FilterHeadersStatus::Continue);
  Buffer::OwnedImpl resp_body(usage_json);
  EXPECT_EQ(filter_->encodeData(resp_body, true), Http::FilterDataStatus::Continue);

  EXPECT_EQ(counterValue("token_usage_found"), 1);
  EXPECT_EQ(published_ns, "envoy.ai.token_usage");
  envoy::data::ai::v3::TokenUsage published;
  ASSERT_TRUE(published_any.UnpackTo(&published));
  EXPECT_EQ(published.llm_protocol(), envoy::type::ai::v3::ANTHROPIC_MESSAGES);
  EXPECT_EQ(published.input_tokens().value(), 12);
  EXPECT_EQ(published.output_tokens().value(), 8);
}

} // namespace
} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
