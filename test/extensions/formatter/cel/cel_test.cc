#include "envoy/config/core/v3/substitution_format_string.pb.validate.h"
#include "envoy/data/ai/v3/token_usage.pb.h"

#include "source/common/formatter/substitution_format_string.h"
#include "source/common/formatter/substitution_formatter.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/extensions/formatter/cel/cel.h"

#include "test/common/formatter/formatter_test_utility.h"
#include "test/mocks/server/factory_context.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "fmt/format.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Formatter {

using ::Envoy::StatusHelpers::HasStatus;
using ::testing::HasSubstr;

class CELFormatterTest : public ::testing::Test {
public:
  CELFormatterTest() {
    formatter_context_.setRequestHeaders(request_headers_);
    formatter_context_.setResponseHeaders(response_headers_);
    formatter_context_.setResponseTrailers(response_trailers_);
  }

  Http::TestRequestHeaderMapImpl request_headers_{
      {":method", "GET"},
      {":path", "/request/path?secret=parameter"},
      {":authority", "example.com:443"},
      {"x-envoy-original-path", "/original/path?secret=parameter"}};
  Http::TestResponseHeaderMapImpl response_headers_;
  Http::TestResponseTrailerMapImpl response_trailers_;
  StreamInfo::MockStreamInfo stream_info_;
  std::string body_;

  Envoy::Formatter::Context formatter_context_;

  envoy::config::core::v3::SubstitutionFormatString config_;
  NiceMock<Server::Configuration::MockFactoryContext> context_;
  ScopedThreadLocalServerContextSetter server_context_singleton_setter_{
      context_.server_factory_context_};

  static constexpr const char* kFilterStateKey = "envoy.filters.listener.original_dst.local_ip";
  static constexpr const char* kFallbackIP = "10.20.0.136";
  static constexpr const char* kTestIP = "10.20.0.102"; // For basic template concatenation tests
  static constexpr const char* kPortExtractionRegex = ":([0-9]+)$";
  static constexpr const char* kPortExtractionReplacement =
      "\\\\\\\\1"; // Will result in \\\\1 in YAML

  // template-level concatenation
  // Logic: If filter state key exists, use its value as-is
  // If filter state key doesn't exist, use fallback IP with extracted port
  static const std::string getFilterStateExpression() {
    // More readable approach - let's break it down into logical parts
    const std::string key_check = fmt::format("'{}' in filter_state", kFilterStateKey);
    const std::string get_existing_value = fmt::format("filter_state['{}']", kFilterStateKey);
    const std::string fallback_with_colon = fmt::format("'{}:'", kFallbackIP);
    const std::string port_extraction =
        fmt::format("re.extract(request.headers[':authority'], '{}', '{}')", kPortExtractionRegex,
                    kPortExtractionReplacement);

    // Build the three conditional parts:
    // Part 1: Use existing filter state value OR empty string
    const std::string part1 = fmt::format("%CEL({} ? {} : '')%", key_check, get_existing_value);

    // Part 2: Use empty string OR fallback IP with colon
    const std::string part2 = fmt::format("%CEL({} ? '' : {})%", key_check, fallback_with_colon);

    // Part 3: Use empty string OR extracted port
    const std::string part3 = fmt::format("%CEL({} ? '' : {})%", key_check, port_extraction);

    // Concatenate all parts at template level
    return part1 + part2 + part3;
  }

  // Helper method to create YAML config with given expression
  std::string createYamlConfig(const std::string& expression) {
    return fmt::format(R"EOF(
  text_format_source:
    inline_string: "{}"
)EOF",
                       expression);
  }
};

#ifdef USE_CEL_PARSER
TEST_F(CELFormatterTest, TestNodeId) {
  auto cel_parser = std::make_unique<CELFormatterCommandParser>();
  std::optional<size_t> max_length = std::nullopt;
  auto formatter = cel_parser->parse("CEL", "xds.node.id", max_length).value();
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter, formatter_context_, stream_info_),
              ProtoEq(ValueUtil::stringValue("node_name")));

  auto typed_formatter = cel_parser->parse("TYPED_CEL", "xds.node.id", max_length).value();
  EXPECT_THAT(
      Envoy::Formatter::formatValueForTest(*typed_formatter, formatter_context_, stream_info_),
      ProtoEq(ValueUtil::stringValue("node_name")));
}

TEST_F(CELFormatterTest, Testformat) {
  auto cel_parser = std::make_unique<CELFormatterCommandParser>();
  std::optional<size_t> max_length = std::nullopt;
  auto formatter = cel_parser->parse("CEL", "xds.node.id", max_length).value();
  EXPECT_THAT(Envoy::Formatter::formatForTest(*formatter, formatter_context_, stream_info_),
              "node_name");

  auto typed_formatter = cel_parser->parse("TYPED_CEL", "xds.node.id", max_length).value();
  EXPECT_THAT(Envoy::Formatter::formatForTest(*typed_formatter, formatter_context_, stream_info_),
              "node_name");
}

TEST_F(CELFormatterTest, TestFormatStringValue) {
  auto cel_parser = std::make_unique<CELFormatterCommandParser>();
  std::optional<size_t> max_length = std::nullopt;
  auto formatter = cel_parser->parse("CEL", "request.headers[':method']", max_length).value();
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter, formatter_context_, stream_info_),
              ProtoEq(ValueUtil::stringValue("GET")));

  auto typed_formatter =
      cel_parser->parse("TYPED_CEL", "request.headers[':method']", max_length).value();
  EXPECT_THAT(
      Envoy::Formatter::formatValueForTest(*typed_formatter, formatter_context_, stream_info_),
      ProtoEq(ValueUtil::stringValue("GET")));
}

TEST_F(CELFormatterTest, TestFormatNumberValue) {
  auto cel_parser = std::make_unique<CELFormatterCommandParser>();
  std::optional<size_t> max_length = std::nullopt;
  auto formatter =
      cel_parser->parse("CEL", "request.headers[':method'].size()", max_length).value();
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter, formatter_context_, stream_info_),
              ProtoEq(ValueUtil::stringValue("3")));

  auto typed_formatter =
      cel_parser->parse("TYPED_CEL", "request.headers[':method'].size()", max_length).value();
  EXPECT_THAT(
      Envoy::Formatter::formatValueForTest(*typed_formatter, formatter_context_, stream_info_),
      ProtoEq(ValueUtil::numberValue(3)));
}

TEST_F(CELFormatterTest, TestFormatNullValue) {
  auto cel_parser = std::make_unique<CELFormatterCommandParser>();
  std::optional<size_t> max_length = std::nullopt;
  auto formatter = cel_parser->parse("CEL", "request.headers.nope", max_length).value();
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter, formatter_context_, stream_info_),
              ProtoEq(ValueUtil::nullValue()));

  auto typed_formatter = cel_parser->parse("TYPED_CEL", "request.headers.nope", max_length).value();
  EXPECT_THAT(
      Envoy::Formatter::formatValueForTest(*typed_formatter, formatter_context_, stream_info_),
      ProtoEq(ValueUtil::nullValue()));
}

TEST_F(CELFormatterTest, TestFormatNoHeaders) {
  Envoy::Formatter::Context formatter_context;

  auto cel_parser = std::make_unique<CELFormatterCommandParser>();
  std::optional<size_t> max_length = std::nullopt;

  {
    auto formatter = cel_parser->parse("CEL", "request.headers.nope", max_length).value();
    EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter, formatter_context, stream_info_),
                ProtoEq(ValueUtil::nullValue()));

    auto typed_formatter =
        cel_parser->parse("TYPED_CEL", "request.headers.nope", max_length).value();
    EXPECT_THAT(
        Envoy::Formatter::formatValueForTest(*typed_formatter, formatter_context, stream_info_),
        ProtoEq(ValueUtil::nullValue()));
  }

  {
    auto formatter = cel_parser->parse("CEL", "response.headers.nope", max_length).value();
    EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter, formatter_context, stream_info_),
                ProtoEq(ValueUtil::nullValue()));

    auto typed_formatter =
        cel_parser->parse("TYPED_CEL", "response.headers.nope", max_length).value();
    EXPECT_THAT(
        Envoy::Formatter::formatValueForTest(*typed_formatter, formatter_context, stream_info_),
        ProtoEq(ValueUtil::nullValue()));
  }

  {
    auto formatter = cel_parser->parse("CEL", "response.trailers.nope", max_length).value();
    EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter, formatter_context, stream_info_),
                ProtoEq(ValueUtil::nullValue()));

    auto typed_formatter =
        cel_parser->parse("TYPED_CEL", "response.trailers.nope", max_length).value();
    EXPECT_THAT(
        Envoy::Formatter::formatValueForTest(*typed_formatter, formatter_context, stream_info_),
        ProtoEq(ValueUtil::nullValue()));
  }
}

TEST_F(CELFormatterTest, TestFormatBoolValue) {
  auto cel_parser = std::make_unique<CELFormatterCommandParser>();
  std::optional<size_t> max_length = std::nullopt;
  auto formatter =
      cel_parser->parse("CEL", "request.headers[':method'] == 'GET'", max_length).value();
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter, formatter_context_, stream_info_),
              ProtoEq(ValueUtil::stringValue("true")));

  auto typed_formatter =
      cel_parser->parse("TYPED_CEL", "request.headers[':method'] == 'GET'", max_length).value();
  EXPECT_THAT(
      Envoy::Formatter::formatValueForTest(*typed_formatter, formatter_context_, stream_info_),
      ProtoEq(ValueUtil::boolValue(true)));
}

TEST_F(CELFormatterTest, TestFormatDurationValue) {
  auto cel_parser = std::make_unique<CELFormatterCommandParser>();
  std::optional<size_t> max_length = std::nullopt;
  auto formatter = cel_parser->parse("CEL", "duration(\"1h30m\")", max_length).value();
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter, formatter_context_, stream_info_),
              ProtoEq(ValueUtil::stringValue("1h30m")));

  auto typed_formatter = cel_parser->parse("TYPED_CEL", "duration(\"1h30m\")", max_length).value();
  EXPECT_THAT(
      Envoy::Formatter::formatValueForTest(*typed_formatter, formatter_context_, stream_info_),
      ProtoEq(ValueUtil::stringValue("5400s")));
}

TEST_F(CELFormatterTest, TestFormatTimestampValue) {
  auto cel_parser = std::make_unique<CELFormatterCommandParser>();
  std::optional<size_t> max_length = std::nullopt;
  auto formatter =
      cel_parser->parse("CEL", "timestamp(\"2023-08-26T12:39:00-07:00\")", max_length).value();
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter, formatter_context_, stream_info_),
              ProtoEq(ValueUtil::stringValue("2023-08-26T19:39:00+00:00")));

  auto typed_formatter =
      cel_parser->parse("TYPED_CEL", "timestamp(\"2023-08-26T12:39:00-07:00\")", max_length)
          .value();
  EXPECT_THAT(
      Envoy::Formatter::formatValueForTest(*typed_formatter, formatter_context_, stream_info_),
      ProtoEq(ValueUtil::stringValue("2023-08-26T19:39:00Z")));
}

TEST_F(CELFormatterTest, TestFormatBytesValue) {
  auto cel_parser = std::make_unique<CELFormatterCommandParser>();
  std::optional<size_t> max_length = std::nullopt;
  auto formatter = cel_parser->parse("CEL", "bytes(\"hello\")", max_length).value();
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter, formatter_context_, stream_info_),
              ProtoEq(ValueUtil::stringValue("hello")));

  auto typed_formatter = cel_parser->parse("TYPED_CEL", "bytes(\"hello\")", max_length).value();
  EXPECT_THAT(
      Envoy::Formatter::formatValueForTest(*typed_formatter, formatter_context_, stream_info_),
      ProtoEq(ValueUtil::stringValue("aGVsbG8=")));
}

TEST_F(CELFormatterTest, TestFormatListValue) {
  auto cel_parser = std::make_unique<CELFormatterCommandParser>();
  std::optional<size_t> max_length = std::nullopt;
  auto formatter = cel_parser->parse("CEL", "[\"foo\", 42, true]", max_length).value();
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter, formatter_context_, stream_info_),
              ProtoEq(ValueUtil::stringValue("CelList value")));

  auto typed_formatter = cel_parser->parse("TYPED_CEL", "[\"foo\", 42, true]", max_length).value();
  EXPECT_THAT(
      Envoy::Formatter::formatValueForTest(*typed_formatter, formatter_context_, stream_info_),
      ProtoEq(ValueUtil::listValue({ValueUtil::stringValue("foo"), ValueUtil::numberValue(42),
                                    ValueUtil::boolValue(true)})));
}

TEST_F(CELFormatterTest, TestFormatMapValue) {
  auto cel_parser = std::make_unique<CELFormatterCommandParser>();
  std::optional<size_t> max_length = std::nullopt;
  auto formatter = cel_parser->parse("CEL", "{\"foo\": \"42\"}", max_length).value();
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter, formatter_context_, stream_info_),
              ProtoEq(ValueUtil::stringValue("CelMap value")));

  auto typed_formatter = cel_parser->parse("TYPED_CEL", "{\"foo\": \"42\"}", max_length).value();
  EXPECT_THAT(
      Envoy::Formatter::formatValueForTest(*typed_formatter, formatter_context_, stream_info_),
      ProtoEq(ValueUtil::structValue(MessageUtil::keyValueStruct("foo", "42"))));

  // Test something that fails to format. For whatever reason,
  // ExportAsProtoValue will not tolerate boolean keys.
  auto invalid_typed_formatter =
      cel_parser->parse("TYPED_CEL", "{true: \"42\"}", max_length).value();
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*invalid_typed_formatter, formatter_context_,
                                                   stream_info_),
              ProtoEq(ValueUtil::nullValue()));
}

TEST_F(CELFormatterTest, TestTruncation) {
  auto cel_parser = std::make_unique<CELFormatterCommandParser>();
  std::optional<size_t> max_length = 2;
  auto formatter = cel_parser->parse("CEL", "request.headers[':method']", max_length).value();
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter, formatter_context_, stream_info_),
              ProtoEq(ValueUtil::stringValue("GE")));

  auto typed_formatter =
      cel_parser->parse("TYPED_CEL", "request.headers[':method']", max_length).value();
  EXPECT_THAT(
      Envoy::Formatter::formatValueForTest(*typed_formatter, formatter_context_, stream_info_),
      ProtoEq(ValueUtil::stringValue("GE")));
}

TEST_F(CELFormatterTest, TestParseFail) {
  auto cel_parser = std::make_unique<CELFormatterCommandParser>();
  std::optional<size_t> max_length = std::nullopt;
  EXPECT_EQ(
      nullptr,
      cel_parser->parse("INVALID_CMD", "requests.headers['missing_headers']", max_length).value());
}

TEST_F(CELFormatterTest, TestNullFormatValue) {
  auto cel_parser = std::make_unique<CELFormatterCommandParser>();
  std::optional<size_t> max_length = std::nullopt;
  auto formatter =
      cel_parser->parse("CEL", "requests.headers['missing_headers']", max_length).value();
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter, formatter_context_, stream_info_),
              ProtoEq(ValueUtil::nullValue()));
}

TEST_F(CELFormatterTest, TestFormatConversionV1AlphaToDevCel) {
  auto cel_parser = std::make_unique<CELFormatterCommandParser>();
  std::optional<size_t> max_length = std::nullopt;

  // Test with a basic path expression
  auto formatter1 = cel_parser->parse("CEL", "request.path", max_length).value();
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter1, formatter_context_, stream_info_),
              ProtoEq(ValueUtil::stringValue("/request/path?secret=parameter")));

  // Test with a more complex expression
  auto formatter2 =
      cel_parser->parse("CEL", "request.headers[':method'] == 'GET'", max_length).value();
  // The formatter returns boolean expressions as strings
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter2, formatter_context_, stream_info_),
              ProtoEq(ValueUtil::stringValue("true")));

  // Test with string operations
  auto formatter3 =
      cel_parser->parse("CEL", "request.path.startsWith('/request')", max_length).value();
  // The formatter returns boolean expressions as strings
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*formatter3, formatter_context_, stream_info_),
              ProtoEq(ValueUtil::stringValue("true")));
}

TEST_F(CELFormatterTest, TestRequestHeaderWithLegacyConfiguration) {
  const std::string yaml = R"EOF(
  text_format_source:
    inline_string: "%CEL(request.headers[':method'])%"
  formatters:
    - name: envoy.formatter.cel
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.formatter.cel.v3.Cel
)EOF";
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("GET", formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestCelConfigEnablesStringFunctions) {
  const std::string yaml = R"EOF(
  text_format_source:
    inline_string: "%CEL(request.headers['x-envoy-original-path'].replace('/original', '/mutated'))%"
  formatters:
    - name: envoy.formatter.cel
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.formatter.cel.v3.Cel
        cel_config:
          enable_string_functions: true
)EOF";
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("/mutated/path?secret=parameter", formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestRequestHeader) {
  const std::string yaml = R"EOF(
  text_format_source:
    inline_string: "%CEL(request.headers[':method'])%"
)EOF";
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("GET", formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestMissingRequestHeader) {
  const std::string yaml = R"EOF(
  text_format_source:
    inline_string: "%CEL(request.headers['missing-header'])%"
)EOF";
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("-", formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestWithoutMaxLength) {
  const std::string yaml = R"EOF(
  text_format_source:
    inline_string: "%CEL(request.headers['x-envoy-original-path'])%"
)EOF";
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("/original/path?secret=parameter", formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestMaxLength) {
  const std::string yaml = R"EOF(
  text_format_source:
    inline_string: "%CEL(request.headers['x-envoy-original-path']):9%"
)EOF";
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("/original", formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestRequestHeaderAuthority) {
  const std::string yaml = R"EOF(
  text_format_source:
    inline_string: "%CEL(request.headers[':authority'])%"
)EOF";
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("example.com:443", formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestExtractPortFromAuthorityHeader) {
  const std::string yaml = fmt::format(R"EOF(
  text_format_source:
    inline_string: "%CEL(re.extract(request.headers[':authority'], '{}', '{}'))%"
)EOF",
                                       kPortExtractionRegex, kPortExtractionReplacement);
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("443", formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestExtractPortFromAuthorityHeaderNoPort) {
  // Test with authority header without port
  Http::TestRequestHeaderMapImpl request_headers_no_port{
      {":method", "GET"},
      {":path", "/request/path?secret=parameter"},
      {":authority", "example.com"},
      {"x-envoy-original-path", "/original/path?secret=parameter"}};

  Envoy::Formatter::Context formatter_context_no_port{&request_headers_no_port, &response_headers_,
                                                      &response_trailers_, body_};

  const std::string yaml = fmt::format(R"EOF(
  text_format_source:
    inline_string: "%CEL(re.extract(request.headers[':authority'], '{}', '{}'))%"
)EOF",
                                       kPortExtractionRegex, kPortExtractionReplacement);
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("-", formatter->format(formatter_context_no_port, stream_info_));
}

TEST_F(CELFormatterTest, TestExtractPortFromAuthorityHeaderIPv6) {
  // Test with IPv6 authority header
  Http::TestRequestHeaderMapImpl request_headers_ipv6{
      {":method", "GET"},
      {":path", "/request/path?secret=parameter"},
      {":authority", "[::1]:8080"},
      {"x-envoy-original-path", "/original/path?secret=parameter"}};

  Envoy::Formatter::Context formatter_context_ipv6{&request_headers_ipv6, &response_headers_,
                                                   &response_trailers_, body_};

  const std::string yaml = fmt::format(R"EOF(
  text_format_source:
    inline_string: "%CEL(re.extract(request.headers[':authority'], '{}', '{}'))%"
)EOF",
                                       kPortExtractionRegex, kPortExtractionReplacement);
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("8080", formatter->format(formatter_context_ipv6, stream_info_));
}

TEST_F(CELFormatterTest, TestWorkingConcatenationWithTemplate) {
  // WORKING: Use template-level concatenation instead of CEL + operator
  const std::string yaml = fmt::format(R"EOF(
  text_format_source:
    inline_string: "{}:%CEL(re.extract(request.headers[':authority'], '{}', '{}'))%"
)EOF",
                                       kTestIP, kPortExtractionRegex, kPortExtractionReplacement);
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("10.20.0.102:443", formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestFailingStringConcatenation) {
  // FAILING: CEL + operator doesn't work for string concatenation
  const std::string yaml = fmt::format(R"EOF(
  text_format_source:
    inline_string: "%CEL('{}:' + '443')%"
)EOF",
                                       kTestIP);
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  // This will return "-" because CEL + operator fails for strings
  EXPECT_EQ("-", formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestFilterStateConditional) {
  // WORKING VERSION: Same logic but using template-level concatenation
  // Set up mock expectations to avoid warnings (our expression checks filter state multiple times)
  // Need to handle both const and non-const versions of filterState()
  EXPECT_CALL(stream_info_, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info_.filter_state_));
  EXPECT_CALL(testing::Const(stream_info_), filterState())
      .WillRepeatedly(testing::ReturnRef(*stream_info_.filter_state_));

  const std::string yaml = createYamlConfig(getFilterStateExpression());
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  // With template-level concatenation, this works correctly
  EXPECT_EQ("10.20.0.136:443", formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestFilterStateConditionalWithKey) {
  // WORKING VERSION: Same logic with filter state key present
  // Set up mock expectations to avoid warnings
  EXPECT_CALL(stream_info_, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info_.filter_state_));
  EXPECT_CALL(testing::Const(stream_info_), filterState())
      .WillRepeatedly(testing::ReturnRef(*stream_info_.filter_state_));

  const std::string yaml = createYamlConfig(getFilterStateExpression());
  TestUtility::loadFromYaml(yaml, config_);

  // Add the filter state key to simulate it being set by previous filters
  stream_info_.filter_state_->setData(
      kFilterStateKey, std::make_unique<Router::StringAccessorImpl>("192.168.1.100:9443"));

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  // With filter state key present, it uses that value as-is (no port appending)
  EXPECT_EQ("192.168.1.100:9443", formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestFilterStateConditionalWithKeyNoPort) {
  // Test working version with authority header without port when filter state key does NOT exist
  // Set up mock expectations to avoid warnings
  EXPECT_CALL(stream_info_, filterState())
      .WillRepeatedly(testing::ReturnRef(stream_info_.filter_state_));
  EXPECT_CALL(testing::Const(stream_info_), filterState())
      .WillRepeatedly(testing::ReturnRef(*stream_info_.filter_state_));

  Http::TestRequestHeaderMapImpl request_headers_no_port{
      {":method", "GET"},
      {":path", "/request/path?secret=parameter"},
      {":authority", "example.com"},
      {"x-envoy-original-path", "/original/path?secret=parameter"}};

  Envoy::Formatter::Context formatter_context_no_port{&request_headers_no_port, &response_headers_,
                                                      &response_trailers_, body_};

  const std::string yaml = createYamlConfig(getFilterStateExpression());
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  // Should use fallback and concatenate with "-" (no port found)
  EXPECT_EQ("10.20.0.136:-", formatter->format(formatter_context_no_port, stream_info_));
}

TEST_F(CELFormatterTest, TestPortExtractionOnly) {
  // Test just the port extraction part
  const std::string yaml = fmt::format(R"EOF(
  text_format_source:
    inline_string: "%CEL(re.extract(request.headers[':authority'], '{}', '{}'))%"
)EOF",
                                       kPortExtractionRegex, kPortExtractionReplacement);
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("443", formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestContains) {
  const std::string yaml = R"EOF(
  text_format_source:
    inline_string: "%CEL(request.url_path.contains('request'))%"
)EOF";
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("true", formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestComplexCelExpression) {
  const std::string yaml = R"EOF(
  text_format_source:
    inline_string: "%CEL(request.url_path.contains('request'))% %CEL(request.headers['x-envoy-original-path']):9% %CEL(request.url_path.contains('%)'))%"
)EOF";
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("true /original false", formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestUntypedInvalidExpression) {
  const std::string yaml = R"EOF(
  text_format_source:
    inline_string: "%CEL(+++++)%"
)EOF";
  TestUtility::loadFromYaml(yaml, config_);

  EXPECT_THAT(
      Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_),
      HasStatus(absl::StatusCode::kInvalidArgument, HasSubstr("Not able to parse expression:")));
}

TEST_F(CELFormatterTest, TestTypedInvalidExpression) {
  const std::string yaml = R"EOF(
  text_format_source:
    inline_string: "%TYPED_CEL(+++++)%"
)EOF";
  TestUtility::loadFromYaml(yaml, config_);

  EXPECT_THAT(
      Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_),
      HasStatus(absl::StatusCode::kInvalidArgument, HasSubstr("Not able to parse expression:")));
}

TEST_F(CELFormatterTest, TestInvalidSemanticExpression) {
  const std::string yaml = R"EOF(
  text_format_source:
    inline_string: "%CEL(f())%"
)EOF";
  TestUtility::loadFromYaml(yaml, config_);

  EXPECT_THROW_WITH_REGEX(
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_),
      EnvoyException, "failed to create an expression: .*");
}

TEST_F(CELFormatterTest, TestRegexExtFunctions) {
  const std::string yaml = R"EOF(
  text_format_source:
    inline_string: "%CEL(request.url_path.contains('request'))% %CEL(re.extract('', '', ''))%"
)EOF";
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("true ", formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestRegexExtFunctionsWithActualExtraction) {
  const std::string yaml = R"EOF(
  text_format_source:
    inline_string: "%CEL(re.extract(request.host, '(.+?)\\\\:(\\\\d+)', '\\\\2'))%"
)EOF";
  TestUtility::loadFromYaml(yaml, config_);

  request_headers_.addCopy("host", "example.com:443");
  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("443", formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestUntypedJsonFormat) {
  const std::string yaml = R"EOF(
  json_format:
    methodSize: "%CEL(request.headers[':method'].size())%"
    shortMethod: "%CEL(request.headers[':method']):2%"
    missingHeaderUnusedMaxLength: "%CEL(request.headers.missing):2%"
)EOF";
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("{\"methodSize\":\"3\",\"missingHeaderUnusedMaxLength\":null,\"shortMethod\":\"GE\"}\n",
            formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestTypedJsonFormat) {
  const std::string yaml = R"EOF(
  json_format:
    methodSize: "%TYPED_CEL(request.headers[':method'].size())%"
    shortMethod: "%TYPED_CEL(request.headers[':method']):2%"
    missingHeaderUnusedMaxLength: "%TYPED_CEL(request.headers.missing):2%"
)EOF";
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  EXPECT_EQ("{\"methodSize\":3,\"missingHeaderUnusedMaxLength\":null,\"shortMethod\":\"GE\"}\n",
            formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestTypedFilterMetadata) {
  envoy::data::ai::v3::TokenUsage usage;
  usage.set_model("gpt-4o");
  usage.mutable_input_tokens()->set_value(12);
  usage.mutable_output_tokens()->set_value(30);
  usage.set_extraction_status(envoy::data::ai::v3::TokenUsage::COMPLETE);
  ASSERT_TRUE(
      (*stream_info_.metadata_.mutable_typed_filter_metadata())["envoy.ai.token_usage"].PackFrom(
          usage));
  EXPECT_CALL(testing::Const(stream_info_), dynamicMetadata()).Times(testing::AnyNumber());

  const std::string yaml = R"EOF(
  json_format:
    model: "%TYPED_CEL(metadata.typed_filter_metadata['envoy.ai.token_usage'].model)%"
    inputTokens: "%TYPED_CEL(metadata.typed_filter_metadata['envoy.ai.token_usage'].input_tokens)%"
    cachedTokens: "%TYPED_CEL(metadata.typed_filter_metadata['envoy.ai.token_usage'].input_token_details.cached_tokens)%"
    totalTokens: "%TYPED_CEL(has(metadata.typed_filter_metadata['envoy.ai.token_usage'].total_tokens) ? metadata.typed_filter_metadata['envoy.ai.token_usage'].total_tokens : null)%"
    status: "%TYPED_CEL(metadata.typed_filter_metadata['envoy.ai.token_usage'].extraction_status)%"
    otherNamespace: "%TYPED_CEL(metadata.typed_filter_metadata['envoy.ai.other'].model)%"
    record: "%TYPED_CEL(metadata.typed_filter_metadata['envoy.ai.token_usage'])%"
)EOF";
  TestUtility::loadFromYaml(yaml, config_);

  auto formatter =
      *Envoy::Formatter::SubstitutionFormatStringUtils::fromProtoConfig(config_, context_);
  // Unset wrapper fields read as zero unless guarded with has().
  EXPECT_EQ("{\"cachedTokens\":0,\"inputTokens\":12,\"model\":\"gpt-4o\",\"otherNamespace\":null,"
            "\"record\":{\"extraction_status\":\"COMPLETE\",\"input_tokens\":\"12\",\"model\":"
            "\"gpt-4o\",\"output_tokens\":\"30\"},\"status\":1,\"totalTokens\":null}\n",
            formatter->format(formatter_context_, stream_info_));
}

TEST_F(CELFormatterTest, TestHeaderValueListExistsOne) {
  request_headers_.addCopy("x-multi", "foo");
  request_headers_.addCopy("x-multi", "bar");
  request_headers_.addCopy("x-multi", "foo");

  envoy::config::core::v3::CelExpressionConfig cel_config;
  cel_config.set_enable_comprehension(true);
  auto builder =
      Filters::Common::Expr::getBuilder(context_.server_factory_context_, makeOptRef(cel_config));
  auto cel_parser = std::make_unique<CELFormatterCommandParser>(builder);
  std::optional<size_t> max_length = std::nullopt;

  auto single_match =
      cel_parser
          ->parse("TYPED_CEL", "request.headers.value_list('x-multi').exists_one(v, v == 'bar')",
                  max_length)
          .value();
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*single_match, formatter_context_, stream_info_),
              ProtoEq(ValueUtil::boolValue(true)));

  auto duplicate_match =
      cel_parser
          ->parse("TYPED_CEL", "request.headers.value_list('x-multi').exists_one(v, v == 'foo')",
                  max_length)
          .value();
  EXPECT_THAT(
      Envoy::Formatter::formatValueForTest(*duplicate_match, formatter_context_, stream_info_),
      ProtoEq(ValueUtil::boolValue(false)));

  auto no_match =
      cel_parser
          ->parse("TYPED_CEL", "request.headers.value_list('x-multi').exists_one(v, v == 'baz')",
                  max_length)
          .value();
  EXPECT_THAT(Envoy::Formatter::formatValueForTest(*no_match, formatter_context_, stream_info_),
              ProtoEq(ValueUtil::boolValue(false)));

  auto missing_header =
      cel_parser
          ->parse("TYPED_CEL", "request.headers.value_list('missing').exists_one(v, v == 'bar')",
                  max_length)
          .value();
  EXPECT_THAT(
      Envoy::Formatter::formatValueForTest(*missing_header, formatter_context_, stream_info_),
      ProtoEq(ValueUtil::boolValue(false)));
}

#endif

} // namespace Formatter
} // namespace Extensions
} // namespace Envoy
