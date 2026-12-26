#include "envoy/extensions/filters/http/a2a/v3/a2a.pb.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/extensions/filters/http/a2a/a2a_filter.h"

#include "test/mocks/http/mocks.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::NiceMock;
using testing::Return;

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace A2a {
namespace {

class A2aFilterTest : public testing::Test {
public:
  A2aFilterTest() : stats_(A2aFilterStats{A2A_FILTER_STATS(POOL_COUNTER(scope_))}) {
    envoy::extensions::filters::http::a2a::v3::A2a proto_config;
    proto_config.set_traffic_mode(envoy::extensions::filters::http::a2a::v3::A2a::PASS_THROUGH);
    config_ = std::make_shared<A2aFilterConfig>(proto_config, "test_prefix", *scope_.rootScope());
    filter_ = std::make_unique<A2aFilter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  }

  void setRejectMode() {
    envoy::extensions::filters::http::a2a::v3::A2a proto_config;
    proto_config.set_traffic_mode(envoy::extensions::filters::http::a2a::v3::A2a::REJECT);
    config_ = std::make_shared<A2aFilterConfig>(proto_config, "test_prefix", *scope_.rootScope());
    filter_ = std::make_unique<A2aFilter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  }

  void configure(envoy::extensions::filters::http::a2a::v3::A2a::TrafficMode mode,
                 uint32_t max_request_body_size) {
    envoy::extensions::filters::http::a2a::v3::A2a proto_config;
    proto_config.set_traffic_mode(mode);
    proto_config.mutable_max_request_body_size()->set_value(max_request_body_size);
    config_ = std::make_shared<A2aFilterConfig>(proto_config, "test_prefix", *scope_.rootScope());
    filter_ = std::make_unique<A2aFilter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  }

  Stats::IsolatedStoreImpl scope_;
  A2aFilterStats stats_;
  A2aFilterConfigSharedPtr config_;
  std::unique_ptr<A2aFilter> filter_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
};

TEST_F(A2aFilterTest, ValidWellKnownGetRequest) {
  Http::TestRequestHeaderMapImpl headers{{":method", "GET"},
                                         {":path", "/.well-known/agent-card.json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
}

TEST_F(A2aFilterTest, ValidWellKnownGetRequestWithQuery) {
  Http::TestRequestHeaderMapImpl headers{{":method", "GET"},
                                         {":path", "/.well-known/agent-card.json?version=1"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
}

TEST_F(A2aFilterTest, ValidPostRequest) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(A2aFilterTest, ValidPostRequestWithA2aContentType) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/a2a+json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(A2aFilterTest, InvalidPostRequestJsonPrefixMismatch) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/jsonp"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

TEST_F(A2aFilterTest, InvalidPostRequestA2aJsonPrefixMismatch) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/a2a+jsonp"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

TEST_F(A2aFilterTest, ValidPostRequestWithJsonAndCharset) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json; charset=utf-8"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(A2aFilterTest, ValidPostRequestWithJsonAndWhitespace) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/json "}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(A2aFilterTest, ValidPostRequestWithA2aJsonAndCharset) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {"content-type", "application/a2a+json; charset=utf-8"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(A2aFilterTest, InvalidPostRequestNoJson) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "text/plain"}};

  // PASS_THROUGH mode
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
}

TEST_F(A2aFilterTest, InvalidPostRequestRejectMode) {
  envoy::extensions::filters::http::a2a::v3::A2a proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::a2a::v3::A2a::REJECT);
  config_ = std::make_shared<A2aFilterConfig>(proto_config, "test_prefix", *scope_.rootScope());
  filter_ = std::make_unique<A2aFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "text/plain"}};

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::BadRequest, _, _, _, _));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
}

TEST_F(A2aFilterTest, RejectsNonDiscoveryGetRequestInRejectMode) {
  envoy::extensions::filters::http::a2a::v3::A2a proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::a2a::v3::A2a::REJECT);
  config_ = std::make_shared<A2aFilterConfig>(proto_config, "test_prefix", *scope_.rootScope());
  filter_ = std::make_unique<A2aFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/internal/admin"}};

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest, "Only A2A traffic is allowed", _, _, _));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, true));
  EXPECT_EQ(1, config_->stats().requests_rejected_.value());
}

TEST_F(A2aFilterTest, DecodeDataValidJson) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  const std::string json = R"({
    "jsonrpc": "2.0",
    "method": "message/send",
    "id": "123",
    "params": {
      "taskId": "task-abc"
    }
  })";
  Buffer::OwnedImpl buffer(json);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

TEST_F(A2aFilterTest, DecodeDataInvalidJson) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  const std::string json = R"({ invalid json })";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::BadRequest, _, _, _, _));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

TEST_F(A2aFilterTest, DecodeDataPartialJson) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  const std::string part1 = R"({ "jsonrpc": "2.0", )";
  Buffer::OwnedImpl buffer1(part1);

  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, filter_->decodeData(buffer1, false));

  const std::string part2 = R"("method": "message/send", "id": "1", "params": {}})";
  Buffer::OwnedImpl buffer2(part2);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer2, true));
}

TEST_F(A2aFilterTest, DecodeDataBodyTooLarge) {
  envoy::extensions::filters::http::a2a::v3::A2a proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::a2a::v3::A2a::PASS_THROUGH);
  proto_config.mutable_max_request_body_size()->set_value(10); // Very small limit
  config_ = std::make_shared<A2aFilterConfig>(proto_config, "test_prefix", *scope_.rootScope());
  filter_ = std::make_unique<A2aFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  const std::string json = R"({ "jsonrpc": "2.0", "method": "long_method_name_exceeding_limit" })";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::PayloadTooLarge, "request body is too large.", _, _, _));
  // Should increment body_too_large stat

  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
  EXPECT_EQ(1, config_->stats().body_too_large_.value());
}

TEST_F(A2aFilterTest, DecodeDataBodyTooLargePartial) {
  envoy::extensions::filters::http::a2a::v3::A2a proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::a2a::v3::A2a::PASS_THROUGH);
  proto_config.mutable_max_request_body_size()->set_value(20);
  config_ = std::make_shared<A2aFilterConfig>(proto_config, "test_prefix", *scope_.rootScope());
  filter_ = std::make_unique<A2aFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  const std::string part1 = R"({ "jsonrpc": "2.0")"; // 17 bytes
  Buffer::OwnedImpl buffer1(part1);
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, filter_->decodeData(buffer1, false));

  const std::string part2 = R"(, "method": "foo" })"; // Exceeds limit total
  Buffer::OwnedImpl buffer2(part2);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::PayloadTooLarge, "request body is too large.", _, _, _));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer2, true));
  EXPECT_EQ(1, config_->stats().body_too_large_.value());
}

TEST_F(A2aFilterTest, DecodeDataFragmentedBuffer) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer;
  std::string fragment1 = R"({ "jsonrpc")";
  std::string fragment2 = R"(: "2.0", "method")";
  std::string fragment3 = R"(: "message/send", "id": "123" })";

  // Use appendSliceForTest to simulate raw slices.
  buffer.appendSliceForTest(fragment1);
  buffer.appendSliceForTest(fragment2);
  buffer.appendSliceForTest(fragment3);

  // Verify multiple slices are present
  EXPECT_GT(buffer.getRawSlices().size(), 1);

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

TEST_F(A2aFilterTest, DecodeDataResumesParsing) {
  // This test proves that bytes_parsed_ correctly tracks progress.
  // If bytes_parsed_ was not working, the second call to decodeData would
  // try to parse the beginning of the buffer again, which would likely fail
  // or result in incorrect state.

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  // Chunk 1
  const std::string part1 = R"({ "jsonrpc": "2.0", )";
  Buffer::OwnedImpl buffer1(part1);

  // Expect StopIterationAndBuffer to buffer data
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, filter_->decodeData(buffer1, false));

  // Chunk 2 - separate buffer
  const std::string part2 = R"("method": "message/send", "id": "1", "params": {}})";
  Buffer::OwnedImpl buffer2(part2);

  // If bytes_parsed_ works, it resumes parsing from where part1 ended.
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer2, true));
}

TEST_F(A2aFilterTest, DecodeDataIncompleteAtEndStream) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  const std::string json = R"({ "jsonrpc": "2.0" )"; // incomplete
  Buffer::OwnedImpl buffer(json);

  // When end_stream is true but JSON is incomplete/invalid
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::BadRequest, _, _, _, _));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

TEST_F(A2aFilterTest, NonJsonOrA2aRequestPassthrough) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "text/plain"}};
  // is_json_post_request_ = false
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer("some data");
  // Should return Continue immediately
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

TEST_F(A2aFilterTest, ParsingAlreadyComplete) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  // A complete request. The root object closes, but parsing completes only at end_stream so that
  // any bytes after the root object are still checked.
  const std::string json =
      R"({ "jsonrpc": "2.0", "method": "tasks/pushNotificationConfig/delete", "id": "1", "params": {"id": "t1", "pushNotificationConfigId": "c1"} })";
  Buffer::OwnedImpl buffer(json);
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, filter_->decodeData(buffer, false));

  Buffer::OwnedImpl empty;
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(empty, true)); // Complete

  // A later call returns Continue immediately as parsing_complete_ is true.
  Buffer::OwnedImpl buffer2(" more data");
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer2, true));
}

TEST_F(A2aFilterTest, MaxBodySizeZeroMeansUnlimited) {
  envoy::extensions::filters::http::a2a::v3::A2a proto_config;
  proto_config.mutable_max_request_body_size()->set_value(0); // Unlimited
  config_ = std::make_shared<A2aFilterConfig>(proto_config, "test_prefix", *scope_.rootScope());
  filter_ = std::make_unique<A2aFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  // Large payload
  std::string large_json = R"({ "jsonrpc": "2.0", "method": "message/send", "params": { "data": ")";
  large_json.append(10000, 'a'); // 10KB data
  large_json.append(R"(" } })");

  Buffer::OwnedImpl buffer(large_json);

  // Should succeed despite being large
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

TEST_F(A2aFilterTest, RejectInvalidA2aRequest) {
  // Configured to REJECT
  envoy::extensions::filters::http::a2a::v3::A2a proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::a2a::v3::A2a::REJECT);
  config_ = std::make_shared<A2aFilterConfig>(proto_config, "test_prefix", *scope_.rootScope());
  filter_ = std::make_unique<A2aFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  // Valid JSON but invalid A2A (missing jsonrpc version for example)
  const std::string json = R"({ "method": "message/send" })";
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             "request must be a valid JSON-RPC 2.0 message for A2A", _, _, _));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

TEST_F(A2aFilterTest, DecodeDataSetsDynamicMetadata) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  const std::string json = R"({
    "jsonrpc": "2.0",
    "method": "message/send",
    "id": "123",
    "params": {
      "taskId": "task-abc"
    }
  })";
  Buffer::OwnedImpl buffer(json);

  // Expectations
  EXPECT_CALL(decoder_callbacks_, filterConfigName()).WillOnce(Return("a2a_filter"));
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("a2a_filter", _));

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// A "method" key repeated after every field the filter extracts for the first method must still be
// parsed: a last-key-wins upstream acts on the later value, so the metadata has to reflect it.
TEST_F(A2aFilterTest, RepeatedMethodAfterAllFieldsIsParsed) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":4,"method":"tasks/get",)"
      R"("params":{"id":"task-1","historyLength":1,"metadata":{}},"x":1,"method":"tasks/cancel"})");

  Protobuf::Struct captured;
  EXPECT_CALL(decoder_callbacks_, filterConfigName()).WillOnce(Return("a2a_filter"));
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("a2a_filter", _))
      .WillOnce(testing::SaveArg<1>(&captured));

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
  EXPECT_EQ("tasks/cancel", captured.fields().at("method").string_value());
}

// The same request split so the repeated "method" arrives in a later data chunk. The filter must
// not finish after the first chunk, or the later key would never be parsed.
TEST_F(A2aFilterTest, RepeatedMethodInLaterChunkIsParsed) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl first(R"({"jsonrpc":"2.0","id":4,"method":"tasks/get",)"
                          R"("params":{"id":"task-1","historyLength":1,"metadata":{}},"x":1)");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, filter_->decodeData(first, false));

  Buffer::OwnedImpl second(
      R"(,"method":"tasks/pushNotificationConfig/set","params":{"taskId":)"
      R"("task-1","pushNotificationConfig":{"url":"https://example.com/hook"}}})");

  Protobuf::Struct captured;
  EXPECT_CALL(decoder_callbacks_, filterConfigName()).WillOnce(Return("a2a_filter"));
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("a2a_filter", _))
      .WillOnce(testing::SaveArg<1>(&captured));

  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(second, true));
  ASSERT_EQ("tasks/pushNotificationConfig/set", captured.fields().at("method").string_value());
  EXPECT_EQ("https://example.com/hook", captured.fields()
                                            .at("params")
                                            .struct_value()
                                            .fields()
                                            .at("pushNotificationConfig")
                                            .struct_value()
                                            .fields()
                                            .at("url")
                                            .string_value());
}

// A body larger than max_request_body_size is rejected even when every extracted field comes before
// the limit, since the rest of the body, which may repeat a key, cannot be parsed.
TEST_F(A2aFilterTest, BodyOverLimitAfterAllFieldsIsRejected) {
  envoy::extensions::filters::http::a2a::v3::A2a proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::a2a::v3::A2a::PASS_THROUGH);
  proto_config.mutable_max_request_body_size()->set_value(120);
  config_ = std::make_shared<A2aFilterConfig>(proto_config, "test_prefix", *scope_.rootScope());
  filter_ = std::make_unique<A2aFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  // The fields for tasks/get end at byte 101, inside the 120 byte limit.
  std::string json = R"({"jsonrpc":"2.0","id":4,"method":"tasks/get",)"
                     R"("params":{"id":"task-1","historyLength":1,"metadata":{}},"x":1,"pad":")";
  json.append(200, 'a');
  json.append(R"(","method":"tasks/cancel"})");
  Buffer::OwnedImpl buffer(json);

  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::PayloadTooLarge, "request body is too large.", _, _, _));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
  EXPECT_EQ(1, config_->stats().body_too_large_.value());
}

// A non-string "method" after a valid one decides the request, as a last-key-wins upstream sees it,
// so the request is not valid A2A.
TEST_F(A2aFilterTest, LaterNonStringMethodIsRejected) {
  setRejectMode();
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"id":"t1"},"method":5})");
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             "request must be a valid JSON-RPC 2.0 message for A2A", _, _, _));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

// A string "method" after a non-string one is the method the upstream acts on.
TEST_F(A2aFilterTest, LaterStringMethodIsUsed) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":{"name":"tasks/get"},"method":"tasks/cancel",)"
      R"("params":{"id":"t1"}})");
  Protobuf::Struct captured;
  EXPECT_CALL(decoder_callbacks_, filterConfigName()).WillOnce(Return("a2a_filter"));
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("a2a_filter", _))
      .WillOnce(testing::SaveArg<1>(&captured));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
  EXPECT_EQ("tasks/cancel", captured.fields().at("method").string_value());
}

// A "jsonrpc" other than "2.0" after a valid one decides the request, so it is not valid A2A.
TEST_F(A2aFilterTest, LaterInvalidJsonRpcVersionIsRejected) {
  setRejectMode();
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"id":"t1"},"jsonrpc":"1.0"})");
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             "request must be a valid JSON-RPC 2.0 message for A2A", _, _, _));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

// A "jsonrpc" of "2.0" after an invalid one decides the request, so it is valid A2A.
TEST_F(A2aFilterTest, LaterValidJsonRpcVersionIsAccepted) {
  setRejectMode();
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(
      R"({"jsonrpc":"1.0","id":1,"method":"tasks/get","params":{"id":"t1"},"jsonrpc":"2.0"})");
  Protobuf::Struct captured;
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_, filterConfigName()).WillOnce(Return("a2a_filter"));
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("a2a_filter", _))
      .WillOnce(testing::SaveArg<1>(&captured));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
  EXPECT_EQ("tasks/get", captured.fields().at("method").string_value());
}

// A repeated "params" object replaces the earlier one, so a block only the first copy carries does
// not reach the metadata when the upstream never gets it.
TEST_F(A2aFilterTest, RepeatedParamsObjectReplacesEarlierCopy) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(R"({"jsonrpc":"2.0","id":1,"method":"message/send",)"
                           R"("params":{"metadata":{"authentication":{"role":"admin"}}},)"
                           R"("params":{"message":{"role":"user","messageId":"m1"}}})");
  Protobuf::Struct captured;
  EXPECT_CALL(decoder_callbacks_, filterConfigName()).WillOnce(Return("a2a_filter"));
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("a2a_filter", _))
      .WillOnce(testing::SaveArg<1>(&captured));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  const auto& params = captured.fields().at("params").struct_value().fields();
  EXPECT_FALSE(params.contains("metadata"));
  EXPECT_EQ("user", params.at("message").struct_value().fields().at("role").string_value());
}

// A repeated list key replaces the earlier list instead of appending to it.
TEST_F(A2aFilterTest, RepeatedListReplacesEarlierCopy) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(R"({"jsonrpc":"2.0","id":1,"method":"message/send","params":{"message":)"
                           R"({"parts":[{"kind":"text","text":"first"}],)"
                           R"("parts":[{"kind":"text","text":"second"}]}}})");
  Protobuf::Struct captured;
  EXPECT_CALL(decoder_callbacks_, filterConfigName()).WillOnce(Return("a2a_filter"));
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("a2a_filter", _))
      .WillOnce(testing::SaveArg<1>(&captured));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  const auto& parts = captured.fields()
                          .at("params")
                          .struct_value()
                          .fields()
                          .at("message")
                          .struct_value()
                          .fields()
                          .at("parts")
                          .list_value();
  ASSERT_EQ(1, parts.values_size());
  EXPECT_EQ("second", parts.values(0).struct_value().fields().at("text").string_value());
}

// An object with an empty key does not end its parent object, so the fields after it stay in
// "params" instead of overwriting top-level fields such as "method".
TEST_F(A2aFilterTest, EmptyKeyObjectDoesNotMoveFieldsToRoot) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(R"({"jsonrpc":"2.0","id":1,"method":"tasks/get",)"
                           R"("params":{"":{},"id":"t1","method":"tasks/cancel"}})");
  Protobuf::Struct captured;
  EXPECT_CALL(decoder_callbacks_, filterConfigName()).WillOnce(Return("a2a_filter"));
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("a2a_filter", _))
      .WillOnce(testing::SaveArg<1>(&captured));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  EXPECT_EQ("tasks/get", captured.fields().at("method").string_value());
  EXPECT_EQ(1, captured.fields().at("id").number_value());
  EXPECT_EQ("t1", captured.fields().at("params").struct_value().fields().at("id").string_value());
}

// A key that contains a "." is its own key, so it cannot overwrite a field whose name follows the
// last ".".
TEST_F(A2aFilterTest, DottedKeyDoesNotOverwriteField) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(R"({"jsonrpc":"2.0","id":1,"method":"tasks/get",)"
                           R"("params":{"id":"t1","x.id":"t2"},"x.method":"tasks/cancel"})");
  Protobuf::Struct captured;
  EXPECT_CALL(decoder_callbacks_, filterConfigName()).WillOnce(Return("a2a_filter"));
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("a2a_filter", _))
      .WillOnce(testing::SaveArg<1>(&captured));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));

  EXPECT_EQ("tasks/get", captured.fields().at("method").string_value());
  EXPECT_EQ("t1", captured.fields().at("params").struct_value().fields().at("id").string_value());
}

// Bytes after the root object are still parsed, so a body that is not a single JSON value is
// rejected.
TEST_F(A2aFilterTest, TrailingBytesAfterRootObjectAreRejected) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(R"({"jsonrpc":"2.0","id":1,"method":"tasks/get"} garbage)");
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::BadRequest, _, _, _, _));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
  EXPECT_EQ(1, config_->stats().invalid_json_.value());
}

// The same check holds when the trailing bytes arrive in a later chunk.
TEST_F(A2aFilterTest, TrailingBytesInLaterChunkAreRejected) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl first(R"({"jsonrpc":"2.0","id":1,"method":"tasks/get"})");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, filter_->decodeData(first, false));

  Buffer::OwnedImpl second("garbage");
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::BadRequest, _, _, _, _));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(second, true));
  EXPECT_EQ(1, config_->stats().invalid_json_.value());
}

// Whitespace after the root object is valid JSON.
TEST_F(A2aFilterTest, TrailingWhitespaceAfterRootObjectIsAccepted) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tasks/get\"} \r\n\t ");
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

// Padding after the root object that takes the body past max_request_body_size gets a 413.
TEST_F(A2aFilterTest, PaddingAfterRootObjectOverLimitIsRejected) {
  envoy::extensions::filters::http::a2a::v3::A2a proto_config;
  proto_config.set_traffic_mode(envoy::extensions::filters::http::a2a::v3::A2a::PASS_THROUGH);
  proto_config.mutable_max_request_body_size()->set_value(100);
  config_ = std::make_shared<A2aFilterConfig>(proto_config, "test_prefix", *scope_.rootScope());
  filter_ = std::make_unique<A2aFilter>(config_);
  filter_->setDecoderFilterCallbacks(decoder_callbacks_);

  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  std::string json = R"({"jsonrpc":"2.0","id":1,"method":"tasks/get"})";
  json.append(200, ' ');
  Buffer::OwnedImpl buffer(json);
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::PayloadTooLarge, "request body is too large.", _, _, _));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
  EXPECT_EQ(1, config_->stats().body_too_large_.value());
}

// A root object that ends exactly at max_request_body_size waits for end_stream: an empty final
// chunk completes the request, while any further byte is over the limit.
TEST_F(A2aFilterTest, RootObjectEndingAtLimit) {
  const std::string json = R"({"jsonrpc":"2.0","id":1,"method":"tasks/get"})";
  for (const bool more_bytes : {false, true}) {
    envoy::extensions::filters::http::a2a::v3::A2a proto_config;
    proto_config.set_traffic_mode(envoy::extensions::filters::http::a2a::v3::A2a::PASS_THROUGH);
    proto_config.mutable_max_request_body_size()->set_value(json.size());
    config_ = std::make_shared<A2aFilterConfig>(proto_config, "test_prefix", *scope_.rootScope());
    filter_ = std::make_unique<A2aFilter>(config_);
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);

    Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                           {"content-type", "application/json"}};
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

    Buffer::OwnedImpl first(json);
    EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, filter_->decodeData(first, false));

    Buffer::OwnedImpl second(more_bytes ? " " : "");
    if (more_bytes) {
      EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::PayloadTooLarge,
                                                     "request body is too large.", _, _, _));
      EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(second, true));
    } else {
      EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(second, true));
    }
    testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);
  }
}

// A body that is a JSON array completes at end_stream and is not valid A2A.
TEST_F(A2aFilterTest, EmptyArrayBody) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
  Buffer::OwnedImpl buffer("[]");
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
}

TEST_F(A2aFilterTest, EmptyArrayBodyIsRejectedInRejectMode) {
  setRejectMode();
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
  Buffer::OwnedImpl buffer("[]");
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             "request must be a valid JSON-RPC 2.0 message for A2A", _, _, _));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

// A batch is a root list, not a single request, so REJECT mode rejects it even when its first
// element is a valid request.
TEST_F(A2aFilterTest, BatchBodyIsRejectedInRejectMode) {
  setRejectMode();
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
  Buffer::OwnedImpl buffer(
      R"([{"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"id":"t1"}}])");
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::BadRequest,
                             "request must be a valid JSON-RPC 2.0 message for A2A", _, _, _));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
}

// A complete body that is not a root object and ends exactly at the limit is judged by finishParse,
// like a body one byte under the limit, and does not get a 413.
TEST_F(A2aFilterTest, ArrayEndingAtLimit) {
  const std::string json = "[1,2]";
  for (const auto mode : {envoy::extensions::filters::http::a2a::v3::A2a::PASS_THROUGH,
                          envoy::extensions::filters::http::a2a::v3::A2a::REJECT}) {
    for (const uint32_t limit :
         {static_cast<uint32_t>(json.size()), static_cast<uint32_t>(json.size() + 1)}) {
      configure(mode, limit);
      Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                             {"content-type", "application/json"}};
      EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

      Buffer::OwnedImpl buffer(json);
      EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);
      if (mode == envoy::extensions::filters::http::a2a::v3::A2a::REJECT) {
        EXPECT_CALL(decoder_callbacks_,
                    sendLocalReply(Http::Code::BadRequest,
                                   "request must be a valid JSON-RPC 2.0 message for A2A", _, _,
                                   _));
        EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(buffer, true));
      } else {
        EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
        EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, true));
      }
      EXPECT_EQ(0, config_->stats().body_too_large_.value());
      testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);
      testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_.stream_info_);
    }
  }
}

// An unfinished body that reaches the limit waits for more data, and a byte past the limit gets a
// 413.
TEST_F(A2aFilterTest, UnfinishedBodyAtLimitIsRejectedWhenMoreBytesArrive) {
  const std::string json = R"({"jsonrpc":"2.0","id":1,"method":"tasks/get")";
  configure(envoy::extensions::filters::http::a2a::v3::A2a::PASS_THROUGH, json.size());
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl first(json);
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, filter_->decodeData(first, false));

  Buffer::OwnedImpl second("}");
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::PayloadTooLarge, "request body is too large.", _, _, _));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(second, true));
  EXPECT_EQ(1, config_->stats().body_too_large_.value());
}

// A body that ends with trailers is finished in decodeTrailers, so the last "method" sets the
// metadata, as it does for a body that ends with end_stream on a data frame.
TEST_F(A2aFilterTest, BodyEndingWithTrailersSetsMetadata) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "application/json"}};
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

  Buffer::OwnedImpl buffer(R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"id":"t1"},)"
                           R"("method":"tasks/cancel"})");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, filter_->decodeData(buffer, false));

  Protobuf::Struct captured;
  EXPECT_CALL(decoder_callbacks_, filterConfigName()).WillOnce(Return("a2a_filter"));
  EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata("a2a_filter", _))
      .WillOnce(testing::SaveArg<1>(&captured));
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  Http::TestRequestTrailerMapImpl trailers{{"x-trailer", "1"}};
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(trailers));
  ASSERT_TRUE(captured.fields().contains("method"));
  EXPECT_EQ("tasks/cancel", captured.fields().at("method").string_value());
}

// A body that ends with trailers and is not valid A2A gets the same decision as at end_stream: a
// 400 in REJECT mode, and no metadata in PASS_THROUGH mode.
TEST_F(A2aFilterTest, InvalidBodyEndingWithTrailers) {
  for (const auto mode : {envoy::extensions::filters::http::a2a::v3::A2a::PASS_THROUGH,
                          envoy::extensions::filters::http::a2a::v3::A2a::REJECT}) {
    configure(mode, 8192);
    Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                           {"content-type", "application/json"}};
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

    Buffer::OwnedImpl buffer(R"({"jsonrpc":"1.0","id":1,"method":"tasks/get"})");
    EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, filter_->decodeData(buffer, false));

    EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);
    Http::TestRequestTrailerMapImpl trailers{{"x-trailer", "1"}};
    if (mode == envoy::extensions::filters::http::a2a::v3::A2a::REJECT) {
      EXPECT_CALL(decoder_callbacks_,
                  sendLocalReply(Http::Code::BadRequest,
                                 "request must be a valid JSON-RPC 2.0 message for A2A", _, _, _));
      EXPECT_EQ(Http::FilterTrailersStatus::StopIteration, filter_->decodeTrailers(trailers));
    } else {
      EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
      EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(trailers));
    }
    testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);
    testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_.stream_info_);
  }
}

// An unfinished body that ends with trailers gets the same 400 as one that ends with end_stream.
TEST_F(A2aFilterTest, UnfinishedBodyEndingWithTrailersIsRejected) {
  for (const auto mode : {envoy::extensions::filters::http::a2a::v3::A2a::PASS_THROUGH,
                          envoy::extensions::filters::http::a2a::v3::A2a::REJECT}) {
    configure(mode, 8192);
    Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                           {"content-type", "application/json"}};
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

    Buffer::OwnedImpl buffer(R"({"jsonrpc":"2.0","id":1,"method":"tasks/get")");
    EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, filter_->decodeData(buffer, false));

    const uint64_t invalid_json_before = config_->stats().invalid_json_.value();
    EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);
    EXPECT_CALL(decoder_callbacks_,
                sendLocalReply(Http::Code::BadRequest, "not a valid JSON (incomplete).", _, _, _));
    Http::TestRequestTrailerMapImpl trailers{{"x-trailer", "1"}};
    EXPECT_EQ(Http::FilterTrailersStatus::StopIteration, filter_->decodeTrailers(trailers));
    EXPECT_EQ(invalid_json_before + 1, config_->stats().invalid_json_.value());
    testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);
    testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_.stream_info_);
  }
}

// Headers followed only by trailers carry no body, and get the same 400 as an empty final data
// frame.
TEST_F(A2aFilterTest, NoBodyEndingWithTrailers) {
  for (const auto mode : {envoy::extensions::filters::http::a2a::v3::A2a::PASS_THROUGH,
                          envoy::extensions::filters::http::a2a::v3::A2a::REJECT}) {
    for (const bool use_trailers : {true, false}) {
      configure(mode, 8192);
      Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                             {"content-type", "application/json"}};
      EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));

      EXPECT_CALL(decoder_callbacks_.stream_info_, setDynamicMetadata(_, _)).Times(0);
      EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::BadRequest,
                                                     "not a valid JSON (incomplete).", _, _, _));
      if (use_trailers) {
        Http::TestRequestTrailerMapImpl trailers{{"x-trailer", "1"}};
        EXPECT_EQ(Http::FilterTrailersStatus::StopIteration, filter_->decodeTrailers(trailers));
      } else {
        Buffer::OwnedImpl empty;
        EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_->decodeData(empty, true));
      }
      testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);
      testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_.stream_info_);
    }
  }
}

// Trailers on a request the filter does not parse pass through.
TEST_F(A2aFilterTest, TrailersOnNonA2aRequestPassThrough) {
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"}, {"content-type", "text/plain"}};
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, false));
  Http::TestRequestTrailerMapImpl trailers{{"x-trailer", "1"}};
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(trailers));
}

} // namespace
} // namespace A2a
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
