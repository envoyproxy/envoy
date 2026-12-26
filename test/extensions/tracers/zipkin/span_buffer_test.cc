#include "envoy/config/trace/v3/zipkin.pb.h"

#include "source/common/network/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/extensions/tracers/zipkin/span_buffer.h"
#include "source/extensions/tracers/zipkin/util.h"

#include "test/test_common/simulated_time_system.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_format.h"
#include "gtest/gtest.h"

using testing::HasSubstr;

namespace Envoy {
namespace Extensions {
namespace Tracers {
namespace Zipkin {
namespace {

class EmptyTracer : public TracerInterface {
public:
  SpanPtr startSpan(const Tracing::Config&, const std::string&, SystemTime) override {
    return nullptr;
  }
  SpanPtr startSpan(const Tracing::Config&, const std::string&, SystemTime,
                    const SpanContext&) override {
    return nullptr;
  }
  void reportSpan(Span&&) override {}
  envoy::config::trace::v3::ZipkinConfig::TraceContextOption traceContextOption() const override {
    return envoy::config::trace::v3::ZipkinConfig::USE_B3;
  }
};

// If this default timestamp is wrapped as double (using ValueUtil::numberValue()) and then it is
// serialized using Protobuf::util::MessageToJsonString, it renders as: 1.58432429547687e+15.
constexpr uint64_t DEFAULT_TEST_TIMESTAMP = 1584324295476870;
constexpr uint64_t ANNOTATION_TEST_TIMESTAMP = 1584324295476871;
constexpr uint64_t DEFAULT_TEST_DURATION = 2584324295476870;
const Util::Replacements DEFAULT_TEST_REPLACEMENTS = {
    {"DEFAULT_TEST_TIMESTAMP", std::to_string(DEFAULT_TEST_TIMESTAMP)},
    {"ANNOTATION_TEST_TIMESTAMP", std::to_string(ANNOTATION_TEST_TIMESTAMP)}};
const Util::Replacements DEFAULT_TEST_DURATIONS = {
    {"DEFAULT_TEST_DURATION", std::to_string(DEFAULT_TEST_DURATION)}};

enum class IpType { V4, V6 };

Endpoint createEndpoint(const IpType ip_type) {
  Endpoint endpoint;
  endpoint.setAddress(ip_type == IpType::V6 ? Envoy::Network::Utility::parseInternetAddressNoThrow(
                                                  "2001:db8:85a3::8a2e:370:4444", 7334, true)
                                            : Envoy::Network::Utility::parseInternetAddressNoThrow(
                                                  "1.2.3.4", 8080, false));
  endpoint.setServiceName("service1");
  return endpoint;
}

Annotation createAnnotation(const absl::string_view value, const IpType ip_type) {
  Annotation annotation;
  annotation.setValue(value.data());
  annotation.setTimestamp(ANNOTATION_TEST_TIMESTAMP);
  annotation.setEndpoint(createEndpoint(ip_type));
  return annotation;
}

// This simulates Span::Log calls, which adds annotation to a span other than "cs" and "sr".
Annotation createLog(const absl::string_view value) {
  Annotation log;
  log.setValue(value.data());
  log.setTimestamp(ANNOTATION_TEST_TIMESTAMP);
  return log;
}

BinaryAnnotation createTag() {
  BinaryAnnotation tag;
  tag.setKey("response_size");
  // ensure duration replacement doesn't override this value.
  tag.setValue(std::to_string(DEFAULT_TEST_DURATION));
  return tag;
}

Span createSpan(const std::vector<absl::string_view>& annotation_values, const IpType ip_type) {
  Event::SimulatedTimeSystem simulated_time_system;
  EmptyTracer tracer;
  Span span(simulated_time_system, tracer);
  span.setId(1);
  span.setTraceId(1);
  span.setDuration(DEFAULT_TEST_DURATION);
  std::vector<Annotation> annotations;
  annotations.reserve(annotation_values.size());
  for (absl::string_view value : annotation_values) {
    if (absl::StartsWith(value, "log_")) {
      annotations.push_back(createLog(value));
    } else {
      annotations.push_back(createAnnotation(value, ip_type));
    }
  }
  span.setAnnotations(annotations);
  span.setBinaryAnnotations({createTag()});
  return span;
}

// To render a string with DEFAULT_TEST_TIMESTAMP and DEFAULT_TEST_DURATION placeholder with
// DEFAULT_TEST_TIMESTAMP and DEFAULT_TEST_DURATION values.
std::string withDefaultTimestampAndDuration(const std::string& expected) {
  const auto with_default_timestamp = absl::StrReplaceAll(expected, DEFAULT_TEST_REPLACEMENTS);
  return absl::StrReplaceAll(with_default_timestamp, DEFAULT_TEST_DURATIONS);
}

// To wrap JSON array string in a object for JSON string comparison through JsonStringEq test
// utility. Every DEFAULT_TEST_TIMESTAMP and DEFAULT_TEST_DURATION strings found in array_string
// will be replaced by DEFAULT_TEST_REPLACEMENTS and DEFAULT_TEST_DURATIONS respectively. i.e. to
// replace every DEFAULT_TEST_TIMESTAMP string occurrence with DEFAULT_TEST_TIMESTAMP value (the
// same with DEFAULT_TEST_DURATION).
std::string wrapAsObject(absl::string_view array_string) {
  return withDefaultTimestampAndDuration(absl::StrFormat(R"({"root":%s})", array_string));
}

void expectSerializedBuffer(SpanBuffer& buffer, const bool delay_allocation,
                            const std::vector<std::string>& expected_list) {
  Event::SimulatedTimeSystem test_time;

  EXPECT_EQ(0ULL, buffer.pendingSpans());
  EXPECT_EQ("[]", buffer.serialize());

  if (delay_allocation) {
    EXPECT_FALSE(buffer.addSpan(createSpan({"cs", "sr"}, IpType::V4)));
    buffer.allocateBuffer(expected_list.size() + 1);
  }

  EmptyTracer tracer;

  // Add span after allocation, but missing required annotations should be false.
  EXPECT_FALSE(buffer.addSpan(Span(test_time.timeSystem(), tracer)));
  EXPECT_FALSE(buffer.addSpan(createSpan({"aa"}, IpType::V4)));

  for (uint64_t i = 0; i < expected_list.size(); i++) {
    buffer.addSpan(createSpan({"cs", "sr"}, IpType::V4));
    EXPECT_EQ(i + 1, buffer.pendingSpans());
    EXPECT_THAT(wrapAsObject(expected_list.at(i)), JsonStringEq(wrapAsObject(buffer.serialize())));
  }

  // Add a valid span. Valid means can be serialized to v2.
  EXPECT_TRUE(buffer.addSpan(createSpan({"cs"}, IpType::V4)));
  // While the span is valid, however the buffer is full.
  EXPECT_FALSE(buffer.addSpan(createSpan({"cs", "sr"}, IpType::V4)));

  buffer.clear();
  EXPECT_EQ(0ULL, buffer.pendingSpans());
  EXPECT_EQ("[]", buffer.serialize());
}

template <typename Type> std::string serializedMessageToJson(const std::string& serialized) {
  Type message;
  std::ignore = message.ParseFromString(serialized);
  std::string json;
  Protobuf::util::MessageToJsonString(message, &json).IgnoreError();
  return json;
}

TEST(ZipkinSpanBufferTest, TestSerializeTimestamp) {
  const std::string default_timestamp_string = std::to_string(DEFAULT_TEST_TIMESTAMP);

  Protobuf::Struct object;
  auto* fields = object.mutable_fields();
  Util::Replacements replacements;
  (*fields)["timestamp"] = Util::uint64Value(DEFAULT_TEST_TIMESTAMP, "timestamp", replacements);

  ASSERT_EQ(1, replacements.size());
  EXPECT_EQ(absl::StrCat("\"timestamp\":\"", default_timestamp_string, "\""),
            replacements.at(0).first);
  EXPECT_EQ(absl::StrCat("\"timestamp\":", default_timestamp_string), replacements.at(0).second);
}

TEST(ZipkinSpanBufferTest, ConstructBuffer) {
  const std::string expected = "[{"
                               R"("traceId":"0000000000000001",)"
                               R"("id":"0000000000000001",)"
                               R"("kind":"CLIENT",)"
                               R"("timestamp":ANNOTATION_TEST_TIMESTAMP,)"
                               R"("duration":DEFAULT_TEST_DURATION,)"
                               R"("localEndpoint":{)"
                               R"("serviceName":"service1",)"
                               R"("ipv4":"1.2.3.4",)"
                               R"("port":8080},)"
                               R"("tags":{)"
                               R"("response_size":"DEFAULT_TEST_DURATION"}},)"
                               R"({)"
                               R"("traceId":"0000000000000001",)"
                               R"("id":"0000000000000001",)"
                               R"("kind":"SERVER",)"
                               R"("timestamp":ANNOTATION_TEST_TIMESTAMP,)"
                               R"("duration":DEFAULT_TEST_DURATION,)"
                               R"("localEndpoint":{)"
                               R"("serviceName":"service1",)"
                               R"("ipv4":"1.2.3.4",)"
                               R"("port":8080},)"
                               R"("tags":{)"
                               R"("response_size":"DEFAULT_TEST_DURATION"},)"
                               R"("shared":true)"
                               "}]";
  const bool shared = true;
  const bool delay_allocation = true;

  SpanBuffer buffer1(envoy::config::trace::v3::ZipkinConfig::HTTP_JSON, shared);
  expectSerializedBuffer(buffer1, delay_allocation, {expected});

  // Prepare 2 slots, since we will add one more inside the `expectSerializedBuffer` function.
  // SpanBuffer
  SpanBuffer buffer2(envoy::config::trace::v3::ZipkinConfig::HTTP_JSON, shared, 2);
  expectSerializedBuffer(buffer2, !delay_allocation, {expected});

  const std::string expected2 = "[{"
                                R"("traceId":"0000000000000001",)"
                                R"("id":"0000000000000001",)"
                                R"("kind":"CLIENT",)"
                                R"("timestamp":ANNOTATION_TEST_TIMESTAMP,)"
                                R"("duration":DEFAULT_TEST_DURATION,)"
                                R"("localEndpoint":{)"
                                R"("serviceName":"service1",)"
                                R"("ipv4":"1.2.3.4",)"
                                R"("port":8080},)"
                                R"("tags":{)"
                                R"("response_size":"DEFAULT_TEST_DURATION"}},)"
                                R"({)"
                                R"("traceId":"0000000000000001",)"
                                R"("id":"0000000000000001",)"
                                R"("kind":"SERVER",)"
                                R"("timestamp":ANNOTATION_TEST_TIMESTAMP,)"
                                R"("duration":DEFAULT_TEST_DURATION,)"
                                R"("localEndpoint":{)"
                                R"("serviceName":"service1",)"
                                R"("ipv4":"1.2.3.4",)"
                                R"("port":8080},)"
                                R"("tags":{)"
                                R"("response_size":"DEFAULT_TEST_DURATION"},)"
                                "}]";

  // Test the buffer construct when `shared_span_context` is set to false
  SpanBuffer buffer3(envoy::config::trace::v3::ZipkinConfig::HTTP_JSON, !shared);
  expectSerializedBuffer(buffer3, delay_allocation, {expected2});
}

TEST(ZipkinSpanBufferTest, SerializeSpan) {
  const bool shared = true;
  SpanBuffer buffer1(envoy::config::trace::v3::ZipkinConfig::HTTP_JSON, shared, 2);
  buffer1.addSpan(createSpan({"cs", "log_1"}, IpType::V4));
  EXPECT_THAT(
      wrapAsObject("[{"
                   R"("traceId":"0000000000000001",)"
                   R"("id":"0000000000000001",)"
                   R"("kind":"CLIENT",)"
                   R"("timestamp":ANNOTATION_TEST_TIMESTAMP,)"
                   R"("duration":DEFAULT_TEST_DURATION,)"
                   R"("localEndpoint":{)"
                   R"("serviceName":"service1",)"
                   R"("ipv4":"1.2.3.4",)"
                   R"("port":8080},)"
                   R"("annotations":[{"timestamp":ANNOTATION_TEST_TIMESTAMP,"value":"log_1"}],)"
                   R"("tags":{)"
                   R"("response_size":"DEFAULT_TEST_DURATION"},)"
                   "}]"),
      JsonStringEq(wrapAsObject(buffer1.serialize())));

  SpanBuffer buffer1_v6(envoy::config::trace::v3::ZipkinConfig::HTTP_JSON, shared, 2);
  buffer1_v6.addSpan(createSpan({"cs"}, IpType::V6));
  EXPECT_THAT(wrapAsObject("[{"
                           R"("traceId":"0000000000000001",)"
                           R"("id":"0000000000000001",)"
                           R"("kind":"CLIENT",)"
                           R"("timestamp":ANNOTATION_TEST_TIMESTAMP,)"
                           R"("duration":DEFAULT_TEST_DURATION,)"
                           R"("localEndpoint":{)"
                           R"("serviceName":"service1",)"
                           R"("ipv6":"2001:db8:85a3::8a2e:370:4444",)"
                           R"("port":7334},)"
                           R"("tags":{)"
                           R"("response_size":"DEFAULT_TEST_DURATION"},)"
                           "}]"),
              JsonStringEq(wrapAsObject(buffer1_v6.serialize())));

  SpanBuffer buffer2(envoy::config::trace::v3::ZipkinConfig::HTTP_JSON, shared, 2);
  buffer2.addSpan(createSpan({"cs", "sr"}, IpType::V4));
  EXPECT_THAT(wrapAsObject("[{"
                           R"("traceId":"0000000000000001",)"
                           R"("id":"0000000000000001",)"
                           R"("kind":"CLIENT",)"
                           R"("timestamp":ANNOTATION_TEST_TIMESTAMP,)"
                           R"("duration":DEFAULT_TEST_DURATION,)"
                           R"("localEndpoint":{)"
                           R"("serviceName":"service1",)"
                           R"("ipv4":"1.2.3.4",)"
                           R"("port":8080},)"
                           R"("tags":{)"
                           R"("response_size":"DEFAULT_TEST_DURATION"}},)"
                           R"({)"
                           R"("traceId":"0000000000000001",)"
                           R"("id":"0000000000000001",)"
                           R"("kind":"SERVER",)"
                           R"("timestamp":ANNOTATION_TEST_TIMESTAMP,)"
                           R"("duration":DEFAULT_TEST_DURATION,)"
                           R"("localEndpoint":{)"
                           R"("serviceName":"service1",)"
                           R"("ipv4":"1.2.3.4",)"
                           R"("port":8080},)"
                           R"("tags":{)"
                           R"("response_size":"DEFAULT_TEST_DURATION"},)"
                           R"("shared":true)"
                           "}]"),
              JsonStringEq(wrapAsObject(buffer2.serialize())));

  SpanBuffer buffer3(envoy::config::trace::v3::ZipkinConfig::HTTP_JSON, !shared, 2);
  buffer3.addSpan(createSpan({"cs", "sr"}, IpType::V4));
  EXPECT_THAT(wrapAsObject("[{"
                           R"("traceId":"0000000000000001",)"
                           R"("id":"0000000000000001",)"
                           R"("kind":"CLIENT",)"
                           R"("timestamp":ANNOTATION_TEST_TIMESTAMP,)"
                           R"("duration":DEFAULT_TEST_DURATION,)"
                           R"("localEndpoint":{)"
                           R"("serviceName":"service1",)"
                           R"("ipv4":"1.2.3.4",)"
                           R"("port":8080},)"
                           R"("tags":{)"
                           R"("response_size":"DEFAULT_TEST_DURATION"}},)"
                           R"({)"
                           R"("traceId":"0000000000000001",)"
                           R"("id":"0000000000000001",)"
                           R"("kind":"SERVER",)"
                           R"("timestamp":ANNOTATION_TEST_TIMESTAMP,)"
                           R"("duration":DEFAULT_TEST_DURATION,)"
                           R"("localEndpoint":{)"
                           R"("serviceName":"service1",)"
                           R"("ipv4":"1.2.3.4",)"
                           R"("port":8080},)"
                           R"("tags":{)"
                           R"("response_size":"DEFAULT_TEST_DURATION"})"
                           "}]"),
              JsonStringEq(wrapAsObject(buffer3.serialize())));

  SpanBuffer buffer4(envoy::config::trace::v3::ZipkinConfig::HTTP_PROTO, shared, 2);
  buffer4.addSpan(createSpan({"cs"}, IpType::V4));
  EXPECT_EQ(withDefaultTimestampAndDuration("{"
                                            R"("spans":[{)"
                                            R"("traceId":"AAAAAAAAAAE=",)"
                                            R"("id":"AAAAAAAAAAE=",)"
                                            R"("kind":"CLIENT",)"
                                            R"("timestamp":"ANNOTATION_TEST_TIMESTAMP",)"
                                            R"("duration":"DEFAULT_TEST_DURATION",)"
                                            R"("localEndpoint":{)"
                                            R"("serviceName":"service1",)"
                                            R"("ipv4":"AQIDBA==",)"
                                            R"("port":8080},)"
                                            R"("tags":{)"
                                            R"("response_size":"DEFAULT_TEST_DURATION"})"
                                            "}]}"),
            serializedMessageToJson<zipkin::proto3::ListOfSpans>(buffer4.serialize()));

  SpanBuffer buffer4_v6(envoy::config::trace::v3::ZipkinConfig::HTTP_PROTO, shared, 2);
  buffer4_v6.addSpan(createSpan({"cs", "log_1"}, IpType::V6));
  EXPECT_EQ(withDefaultTimestampAndDuration(
                "{"
                R"("spans":[{)"
                R"("traceId":"AAAAAAAAAAE=",)"
                R"("id":"AAAAAAAAAAE=",)"
                R"("kind":"CLIENT",)"
                R"("timestamp":"ANNOTATION_TEST_TIMESTAMP",)"
                R"("duration":"DEFAULT_TEST_DURATION",)"
                R"("localEndpoint":{)"
                R"("serviceName":"service1",)"
                R"("ipv6":"IAENuIWjAAAAAIouA3BERA==",)"
                R"("port":7334},)"
                R"("annotations":[{"timestamp":"ANNOTATION_TEST_TIMESTAMP","value":"log_1"}],)"
                R"("tags":{)"
                R"("response_size":"DEFAULT_TEST_DURATION"})"
                "}]}"),
            serializedMessageToJson<zipkin::proto3::ListOfSpans>(buffer4_v6.serialize()));

  SpanBuffer buffer5(envoy::config::trace::v3::ZipkinConfig::HTTP_PROTO, shared, 2);
  buffer5.addSpan(createSpan({"cs", "sr"}, IpType::V4));
  EXPECT_EQ(withDefaultTimestampAndDuration("{"
                                            R"("spans":[{)"
                                            R"("traceId":"AAAAAAAAAAE=",)"
                                            R"("id":"AAAAAAAAAAE=",)"
                                            R"("kind":"CLIENT",)"
                                            R"("timestamp":"ANNOTATION_TEST_TIMESTAMP",)"
                                            R"("duration":"DEFAULT_TEST_DURATION",)"
                                            R"("localEndpoint":{)"
                                            R"("serviceName":"service1",)"
                                            R"("ipv4":"AQIDBA==",)"
                                            R"("port":8080},)"
                                            R"("tags":{)"
                                            R"("response_size":"DEFAULT_TEST_DURATION"}},)"
                                            R"({)"
                                            R"("traceId":"AAAAAAAAAAE=",)"
                                            R"("id":"AAAAAAAAAAE=",)"
                                            R"("kind":"SERVER",)"
                                            R"("timestamp":"ANNOTATION_TEST_TIMESTAMP",)"
                                            R"("duration":"DEFAULT_TEST_DURATION",)"
                                            R"("localEndpoint":{)"
                                            R"("serviceName":"service1",)"
                                            R"("ipv4":"AQIDBA==",)"
                                            R"("port":8080},)"
                                            R"("tags":{)"
                                            R"("response_size":"DEFAULT_TEST_DURATION"},)"
                                            R"("shared":true)"
                                            "}]}"),
            serializedMessageToJson<zipkin::proto3::ListOfSpans>(buffer5.serialize()));

  SpanBuffer buffer6(envoy::config::trace::v3::ZipkinConfig::HTTP_PROTO, !shared, 2);
  buffer6.addSpan(createSpan({"cs", "sr"}, IpType::V4));
  EXPECT_EQ(withDefaultTimestampAndDuration("{"
                                            R"("spans":[{)"
                                            R"("traceId":"AAAAAAAAAAE=",)"
                                            R"("id":"AAAAAAAAAAE=",)"
                                            R"("kind":"CLIENT",)"
                                            R"("timestamp":"ANNOTATION_TEST_TIMESTAMP",)"
                                            R"("duration":"DEFAULT_TEST_DURATION",)"
                                            R"("localEndpoint":{)"
                                            R"("serviceName":"service1",)"
                                            R"("ipv4":"AQIDBA==",)"
                                            R"("port":8080},)"
                                            R"("tags":{)"
                                            R"("response_size":"DEFAULT_TEST_DURATION"}},)"
                                            R"({)"
                                            R"("traceId":"AAAAAAAAAAE=",)"
                                            R"("id":"AAAAAAAAAAE=",)"
                                            R"("kind":"SERVER",)"
                                            R"("timestamp":"ANNOTATION_TEST_TIMESTAMP",)"
                                            R"("duration":"DEFAULT_TEST_DURATION",)"
                                            R"("localEndpoint":{)"
                                            R"("serviceName":"service1",)"
                                            R"("ipv4":"AQIDBA==",)"
                                            R"("port":8080},)"
                                            R"("tags":{)"
                                            R"("response_size":"DEFAULT_TEST_DURATION"})"
                                            "}]}"),
            serializedMessageToJson<zipkin::proto3::ListOfSpans>(buffer6.serialize()));
}

TEST(ZipkinSpanBufferTest, SerializeSpanBigEndianIds) {
  Event::SimulatedTimeSystem simulated_time_system;
  EmptyTracer tracer;
  Span span(simulated_time_system, tracer);
  span.setTraceIdHigh(0x0102030405060708ULL);
  span.setTraceId(0x090a0b0c0d0e0f10ULL);
  span.setId(0x1122334455667788ULL);
  span.setParentId(0x99aabbccddeeff00ULL);
  span.setAnnotations({createAnnotation("cs", IpType::V4)});

  SpanBuffer buffer(envoy::config::trace::v3::ZipkinConfig::HTTP_PROTO, true, 1);
  ASSERT_TRUE(buffer.addSpan(std::move(span)));

  zipkin::proto3::ListOfSpans spans;
  ASSERT_TRUE(spans.ParseFromString(buffer.serialize()));
  ASSERT_EQ(1, spans.spans_size());
  EXPECT_EQ(std::string("\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f\x10", 16),
            spans.spans(0).trace_id());
  EXPECT_EQ(std::string("\x11\x22\x33\x44\x55\x66\x77\x88", 8), spans.spans(0).id());
  EXPECT_EQ(std::string("\x99\xaa\xbb\xcc\xdd\xee\xff\x00", 8), spans.spans(0).parent_id());
}

TEST(ZipkinSpanBufferTest, SerializeSpanLegacyHostEndianIdsWithRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.zipkin_proto_big_endian_span_id", "false"}});

  Event::SimulatedTimeSystem simulated_time_system;
  EmptyTracer tracer;
  Span span(simulated_time_system, tracer);
  span.setTraceIdHigh(0x0102030405060708ULL);
  span.setTraceId(0x090a0b0c0d0e0f10ULL);
  span.setId(0x1122334455667788ULL);
  span.setParentId(0x99aabbccddeeff00ULL);
  span.setAnnotations({createAnnotation("cs", IpType::V4)});

  SpanBuffer buffer(envoy::config::trace::v3::ZipkinConfig::HTTP_PROTO, true, 1);
  ASSERT_TRUE(buffer.addSpan(std::move(span)));

  zipkin::proto3::ListOfSpans spans;
  ASSERT_TRUE(spans.ParseFromString(buffer.serialize()));
  ASSERT_EQ(1, spans.spans_size());
  EXPECT_EQ(std::string("\x01\x02\x03\x04\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e\x0f\x10", 16),
            spans.spans(0).trace_id());
#ifdef ABSL_IS_BIG_ENDIAN
  EXPECT_EQ(std::string("\x11\x22\x33\x44\x55\x66\x77\x88", 8), spans.spans(0).id());
  EXPECT_EQ(std::string("\x99\xaa\xbb\xcc\xdd\xee\xff\x00", 8), spans.spans(0).parent_id());
#else
  EXPECT_EQ(std::string("\x88\x77\x66\x55\x44\x33\x22\x11", 8), spans.spans(0).id());
  EXPECT_EQ(std::string("\x00\xff\xee\xdd\xcc\xbb\xaa\x99", 8), spans.spans(0).parent_id());
#endif
}

TEST(ZipkinSpanBufferTest, TestSerializeTimestampInTheFuture) {
  Protobuf::Struct objectWithScientificNotation;
  auto* objectWithScientificNotationFields = objectWithScientificNotation.mutable_fields();
  (*objectWithScientificNotationFields)["timestamp"] = ValueUtil::numberValue(
      DEFAULT_TEST_TIMESTAMP); // the value of DEFAULT_TEST_TIMESTAMP is 1584324295476870.
  const auto objectWithScientificNotationJson =
      MessageUtil::getJsonStringFromMessageOrError(objectWithScientificNotation, false, true);
  // Since we use ValueUtil::numberValue to set the timestamp, we expect to
  // see the value is rendered with scientific notation (1.58432429547687e+15).
  EXPECT_EQ(R"({"timestamp":1.58432429547687e+15})", objectWithScientificNotationJson);

  Protobuf::Struct object;
  auto* objectFields = object.mutable_fields();
  Util::Replacements replacements;
  (*objectFields)["timestamp"] =
      Util::uint64Value(DEFAULT_TEST_TIMESTAMP, "timestamp", replacements);
  const auto objectJson = MessageUtil::getJsonStringFromMessageOrError(object, false, true);
  // We still have "1584324295476870" from MessageUtil::getJsonStringFromMessageOrError here.
  EXPECT_EQ(R"({"timestamp":"1584324295476870"})", objectJson);
  // However, then the replacement correctly replaces "1584324295476870" with 1584324295476870
  // (without quotes).
  EXPECT_EQ(R"({"timestamp":1584324295476870})", absl::StrReplaceAll(objectJson, replacements));

  SpanBuffer bufferDeprecatedJsonV1(envoy::config::trace::v3::ZipkinConfig::HTTP_JSON, true, 2);
  bufferDeprecatedJsonV1.addSpan(createSpan({"cs"}, IpType::V4));
  // We do "HasSubstr" here since we could not compare the serialized JSON of a Protobuf::Struct
  // object, since the positions of keys are not consistent between calls.
  EXPECT_THAT(bufferDeprecatedJsonV1.serialize(), HasSubstr(R"("timestamp":1584324295476871)"));
  EXPECT_THAT(bufferDeprecatedJsonV1.serialize(),
              Not(HasSubstr(R"("timestamp":1.58432429547687e+15)")));
  EXPECT_THAT(bufferDeprecatedJsonV1.serialize(),
              Not(HasSubstr(R"("timestamp":"1584324295476871")")));
  EXPECT_THAT(bufferDeprecatedJsonV1.serialize(), HasSubstr(R"("duration":2584324295476870)"));
  EXPECT_THAT(bufferDeprecatedJsonV1.serialize(),
              Not(HasSubstr(R"("duration":2.584324295476870e+15)")));
  EXPECT_THAT(bufferDeprecatedJsonV1.serialize(),
              Not(HasSubstr(R"("duration":"2584324295476870")")));
}

TEST(ZipkinSpanBufferTest, TestDeprecationOfHttpJsonV1) {
  EXPECT_THROW_WITH_MESSAGE(
      SpanBuffer buffer1(
          envoy::config::trace::v3::ZipkinConfig::DEPRECATED_AND_UNAVAILABLE_DO_NOT_USE, false),
      Envoy::EnvoyException,
      "hidden_envoy_deprecated_HTTP_JSON_V1 has been deprecated. Please use a non-default "
      "envoy::config::trace::v3::ZipkinConfig::CollectorEndpointVersion value.");
}

} // namespace
} // namespace Zipkin
} // namespace Tracers
} // namespace Extensions
} // namespace Envoy
