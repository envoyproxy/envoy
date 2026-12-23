#include "test/extensions/matching/input_matchers/cel_matcher/cel_matcher_test.h"

#include <exception>
#include <memory>

#include "envoy/config/common/matcher/v3/matcher.pb.validate.h"
#include "envoy/config/core/v3/address.pb.h"
#include "envoy/config/core/v3/extension.pb.h"
#include "envoy/extensions/matching/input_matchers/cel/v3/cel.pb.h"
#include "envoy/matcher/matcher.h"
#include "envoy/registry/registry.h"

#include "source/common/matcher/matcher.h"
#include "source/common/protobuf/utility.h"
#include "source/extensions/matching/http/cel_input/cel_input.h"
#include "source/extensions/matching/input_matchers/cel_matcher/config.h"
#include "source/extensions/matching/input_matchers/cel_matcher/matcher.h"

#include "test/common/matcher/test_utility.h"
#include "test/mocks/matcher/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/registry.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "xds/type/matcher/v3/matcher.pb.validate.h"
#include "xds/type/v3/typed_struct.pb.h"

namespace Envoy {
namespace Extensions {
namespace Matching {
namespace InputMatchers {
namespace CelMatcher {

using ::Envoy::Http::LowerCaseString;
using ::Envoy::Http::TestRequestHeaderMapImpl;
using ::Envoy::Http::TestResponseHeaderMapImpl;
using ::Envoy::Http::TestResponseTrailerMapImpl;
using ::Envoy::Matcher::HasInsufficientData;
using ::Envoy::Matcher::HasNoMatch;
using ::Envoy::Matcher::HasStringAction;

enum class ExpressionType {
  CheckedExpression = 0,
  ParsedExpression = 1,
  NoExpression = 2,
};

constexpr absl::string_view kFilterNamespace = "cel_matcher";
constexpr absl::string_view kMetadataKey = "service_name";
constexpr absl::string_view kMetadataValue = "test_service";

class CelMatcherTest : public ::testing::Test {
public:
  CelMatcherTest()
      : inject_action_(action_factory_),
        cluster_info_(std::make_shared<testing::NiceMock<Upstream::MockClusterInfo>>()),
        route_(std::make_shared<NiceMock<Router::MockRoute>>()),
        data_(Envoy::Http::Matching::HttpMatchingDataImpl(stream_info_)) {}

  void buildCustomHeader(const absl::flat_hash_map<std::string, std::string>& custom_value_pairs,
                         TestRequestHeaderMapImpl& headers) {
    // Add custom_value_pairs to the request header.
    for (auto const& pair : custom_value_pairs) {
      headers.setCopy(LowerCaseString(pair.first), pair.second);
    }
  }

  Matcher::MatchTreeSharedPtr<Envoy::Http::HttpMatchingData>
  buildMatcherTree(const std::string& cel_expr_config,
                   ExpressionType expr_type = ExpressionType::CheckedExpression,
                   bool use_cel = false) {
    xds::type::matcher::v3::CelMatcher cel_matcher;
    switch (expr_type) {
    case ExpressionType::CheckedExpression: {
      if (use_cel) {
        ::cel::expr::CheckedExpr checked_expr;
        std::ignore = Protobuf::TextFormat::ParseFromString(cel_expr_config, &checked_expr);
        cel_matcher.mutable_expr_match()->mutable_cel_expr_checked()->MergeFrom(checked_expr);
      } else {
        google::api::expr::v1alpha1::CheckedExpr checked_expr;
        std::ignore = Protobuf::TextFormat::ParseFromString(cel_expr_config, &checked_expr);
        cel_matcher.mutable_expr_match()->mutable_checked_expr()->MergeFrom(checked_expr);
      }
      break;
    }
    case ExpressionType::ParsedExpression: {
      if (use_cel) {
        ::cel::expr::ParsedExpr parsed_expr;
        std::ignore = Protobuf::TextFormat::ParseFromString(cel_expr_config, &parsed_expr);
        cel_matcher.mutable_expr_match()->mutable_cel_expr_parsed()->MergeFrom(parsed_expr);
      } else {
        google::api::expr::v1alpha1::ParsedExpr parsed_expr;
        std::ignore = Protobuf::TextFormat::ParseFromString(cel_expr_config, &parsed_expr);
        cel_matcher.mutable_expr_match()->mutable_parsed_expr()->MergeFrom(parsed_expr);
      }
      break;
    }
    case ExpressionType::NoExpression:
      break;
    }

    return buildMatcherTreeWithCustomMatch(cel_matcher);
  }

  // Builds a match tree with a single CEL predicate whose custom matcher is configured with the
  // given proto, which may be either CEL matcher config type.
  Matcher::MatchTreeSharedPtr<Envoy::Http::HttpMatchingData>
  buildMatcherTreeWithCustomMatch(const Protobuf::Message& custom_match_config) {
    xds::type::matcher::v3::Matcher matcher;
    auto* inner_matcher = matcher.mutable_matcher_list()->add_matchers();
    auto* single_predicate = inner_matcher->mutable_predicate()->mutable_single_predicate();

    xds::type::matcher::v3::HttpAttributesCelMatchInput cel_match_input;
    single_predicate->mutable_input()->set_name("envoy.matching.inputs.cel_data_input");
    std::ignore =
        single_predicate->mutable_input()->mutable_typed_config()->PackFrom(cel_match_input);

    auto* custom_matcher = single_predicate->mutable_custom_match();
    std::ignore = custom_matcher->mutable_typed_config()->PackFrom(custom_match_config);

    xds::type::matcher::v3::Matcher::OnMatch on_match;
    std::string on_match_config = R"EOF(
    action:
      name: test_action
      typed_config:
        "@type": type.googleapis.com/google.protobuf.StringValue
        value: match!!
  )EOF";
    MessageUtil::loadFromYaml(on_match_config, on_match,
                              ProtobufMessage::getStrictValidationVisitor());

    inner_matcher->mutable_on_match()->MergeFrom(on_match);

    auto string_factory_on_match = Matcher::TestDataInputStringFactory("value");

    Matcher::MockMatchTreeValidationVisitor<Envoy::Http::HttpMatchingData> validation_visitor;
    EXPECT_CALL(validation_visitor,
                performDataInputValidation(
                    _, "type.googleapis.com/xds.type.matcher.v3.HttpAttributesCelMatchInput"));
    Matcher::MatchTreeFactory<Envoy::Http::HttpMatchingData, absl::string_view> matcher_factory(
        context_, factory_context_, validation_visitor);
    auto match_tree = matcher_factory.create(matcher);

    return match_tree();
  }

  void setUpstreamClusterMetadata(const std::string& namespace_str, const std::string& metadata_key,
                                  const std::string& metadata_value) {
    Envoy::Config::Metadata::mutableMetadataValue(metadata_, namespace_str, metadata_key)
        .set_string_value(metadata_value);
    EXPECT_CALL(*cluster_info_, metadata()).WillRepeatedly(testing::ReturnPointee(&metadata_));
    stream_info_.setUpstreamClusterInfo(cluster_info_);
  }

  void setUpstreamRouteMetadata(const std::string& namespace_str, const std::string& metadata_key,
                                const std::string& metadata_value) {
    Envoy::Config::Metadata::mutableMetadataValue(metadata_, namespace_str, metadata_key)
        .set_string_value(metadata_value);
    EXPECT_CALL(*route_, metadata()).WillRepeatedly(testing::ReturnPointee(&metadata_));
    stream_info_.route_ = route_;
  }

  void setDynamicMetadata(const std::string& namespace_str, const std::string& metadata_key,
                          const std::string& metadata_value) {
    Envoy::Config::Metadata::mutableMetadataValue(stream_info_.metadata_, namespace_str,
                                                  metadata_key)
        .set_string_value(metadata_value);
  }

  Matcher::StringActionFactory action_factory_;
  Registry::InjectFactory<Matcher::ActionFactory<absl::string_view>> inject_action_;
  std::shared_ptr<testing::NiceMock<Upstream::MockClusterInfo>> cluster_info_;
  std::shared_ptr<NiceMock<Router::MockRoute>> route_;
  testing::NiceMock<StreamInfo::MockStreamInfo> stream_info_;
  absl::string_view context_ = "";
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> factory_context_;
  envoy::config::core::v3::Metadata metadata_;

  TestRequestHeaderMapImpl default_headers_{
      {":method", "GET"}, {":scheme", "http"}, {":authority", "host"}};

  Envoy::Http::Matching::HttpMatchingDataImpl data_;
};

TEST_F(CelMatcherTest, CelMatcherRequestHeaderMatched) {
  auto matcher_tree = buildMatcherTree(RequestHeaderCelExprString);

  TestRequestHeaderMapImpl request_headers = default_headers_;
  buildCustomHeader({{"authenticated_user", "staging"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  // The match was complete, match found.
  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelMatcherTest, CelMatcherRequestHeaderNotMatched) {
  auto matcher_tree = buildMatcherTree(RequestHeaderCelExprString);

  // Build header with request header value field mismatched case.
  TestRequestHeaderMapImpl request_headers = default_headers_;
  buildCustomHeader({{"authenticated_user", "NOT_MATCHED"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());

  // Build header with request header key field mismatched case.
  TestRequestHeaderMapImpl request_headers_2 = default_headers_;
  buildCustomHeader({{"NOT_MATCHED", "staging"}}, request_headers_2);
  Envoy::Http::Matching::HttpMatchingDataImpl data_2 =
      Envoy::Http::Matching::HttpMatchingDataImpl(stream_info_);
  data_2.onRequestHeaders(request_headers_2);
  EXPECT_THAT(matcher_tree->match(data_2), HasNoMatch());
}

TEST_F(CelMatcherTest, CelMatcherClusterMetadataMatched) {
  setUpstreamClusterMetadata(std::string(kFilterNamespace), std::string(kMetadataKey),
                             std::string(kMetadataValue));
  auto matcher_tree = buildMatcherTree(absl::StrFormat(
      UpstreamClusterMetadataCelString, kFilterNamespace, kMetadataKey, kMetadataValue));
  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelMatcherTest, CelMatcherClusterMetadataNotMatched) {
  setUpstreamClusterMetadata(std::string(kFilterNamespace), std::string(kMetadataKey),
                             "wrong_service");
  auto matcher_tree = buildMatcherTree(absl::StrFormat(
      UpstreamClusterMetadataCelString, kFilterNamespace, kMetadataKey, kMetadataValue));

  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

TEST_F(CelMatcherTest, CelMatcherRouteMetadataMatched) {
  setUpstreamRouteMetadata(std::string(kFilterNamespace), std::string(kMetadataKey),
                           std::string(kMetadataValue));
  auto matcher_tree = buildMatcherTree(absl::StrFormat(
      UpstreamRouteMetadataCelString, kFilterNamespace, kMetadataKey, kMetadataValue));
  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelMatcherTest, CelMatcherRouteMetadataNotMatched) {
  setUpstreamRouteMetadata(std::string(kFilterNamespace), std::string(kMetadataKey),
                           "wrong_service");
  auto matcher_tree = buildMatcherTree(absl::StrFormat(
      UpstreamClusterMetadataCelString, kFilterNamespace, kMetadataKey, kMetadataValue));

  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

TEST_F(CelMatcherTest, CelMatcherDynamicMetadataMatched) {
  setDynamicMetadata(std::string(kFilterNamespace), std::string(kMetadataKey),
                     std::string(kMetadataValue));
  auto matcher_tree = buildMatcherTree(
      absl::StrFormat(DynamicMetadataCelString, kFilterNamespace, kMetadataKey, kMetadataValue));
  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelMatcherTest, CelMatcherDynamicMetadataNotMatched) {
  setDynamicMetadata(std::string(kFilterNamespace), std::string(kMetadataKey), "wrong_service");
  auto matcher_tree = buildMatcherTree(
      absl::StrFormat(DynamicMetadataCelString, kFilterNamespace, kMetadataKey, kMetadataValue));

  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

TEST_F(CelMatcherTest, CelMatcherTypedDynamicMetadataMatched) {
  ::envoy::config::core::v3::Pipe pipe;
  pipe.set_path("/foo/bar/baz.fads");
  Protobuf::Any typed_metadata;
  std::ignore = typed_metadata.PackFrom(pipe);
  stream_info_.metadata_.mutable_typed_filter_metadata()->insert(
      {std::string(kFilterNamespace), typed_metadata});
  auto matcher_tree = buildMatcherTree(absl::StrFormat(
      TypedDynamicMetadataCelString, kFilterNamespace, "path", "/foo/bar/baz.fads"));
  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelMatcherTest, CelMatcherRequestHeaderPathMatched) {
  auto matcher_tree = buildMatcherTree(RequestPathCelExprString);

  TestRequestHeaderMapImpl request_headers = default_headers_;
  buildCustomHeader({{":path", "/foo"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelMatcherTest, CelMatcherRequestHeaderPathMatchedUseCelExpr) {
  auto matcher_tree =
      buildMatcherTree(RequestPathCelExprString, ExpressionType::CheckedExpression, true);

  TestRequestHeaderMapImpl request_headers = default_headers_;
  buildCustomHeader({{":path", "/foo"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelMatcherTest, CelMatcherRequestHeaderPathNotMatched) {
  auto matcher_tree = buildMatcherTree(RequestPathCelExprString);

  TestRequestHeaderMapImpl request_headers = default_headers_;
  // The matching condition is: request.path == '/foo'.
  buildCustomHeader({{":path", "/bar"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

TEST_F(CelMatcherTest, CelMatcherRequestInsufficientDataResponseHeaderMatched) {
  auto matcher_tree = buildMatcherTree(ResponseHeaderAndPathCelExprString);

  TestRequestHeaderMapImpl request_headers;
  buildCustomHeader({{":path", "/foo"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasInsufficientData());

  TestResponseHeaderMapImpl response_headers;
  response_headers.addCopy(LowerCaseString(":status"), "200");
  response_headers.addCopy(LowerCaseString("content-type"), "text/plain");
  response_headers.addCopy(LowerCaseString("content-length"), "3");
  data_.onResponseHeaders(response_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelMatcherTest, CelMatcherRequestNoInsufficientDataIfRuntimeGuardFalse) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_cel_response_path_matching", "false"}});
  auto matcher_tree = buildMatcherTree(ResponseHeaderAndPathCelExprString);

  TestRequestHeaderMapImpl request_headers;
  buildCustomHeader({{":path", "/foo"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

TEST_F(CelMatcherTest, CelMatcherRequestInsufficientDataResponseHeaderNotMatched) {
  auto matcher_tree = buildMatcherTree(ResponseHeaderAndPathCelExprString);

  TestRequestHeaderMapImpl request_headers;
  buildCustomHeader({{":path", "/foo"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasInsufficientData());

  TestResponseHeaderMapImpl response_headers;
  response_headers.addCopy(LowerCaseString(":status"), "200");
  response_headers.addCopy(LowerCaseString("content-type"), "text/html");
  response_headers.addCopy(LowerCaseString("content-length"), "3");
  data_.onResponseHeaders(response_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

TEST_F(CelMatcherTest, CelMatcherWithResponseShortCircuitedWithMatchingRequest) {
  auto matcher_tree = buildMatcherTree(ResponseHeaderOrPathCelExprString);

  TestRequestHeaderMapImpl request_headers;
  buildCustomHeader({{":path", "/foo"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelMatcherTest, CelMatcherNoMatchRequestButOrResponseMatches) {
  auto matcher_tree = buildMatcherTree(ResponseHeaderOrPathCelExprString);

  TestRequestHeaderMapImpl request_headers;
  buildCustomHeader({{":path", "/bar"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasInsufficientData());

  TestResponseHeaderMapImpl response_headers;
  response_headers.addCopy(LowerCaseString(":status"), "200");
  response_headers.addCopy(LowerCaseString("content-type"), "text/plain");
  response_headers.addCopy(LowerCaseString("content-length"), "3");
  data_.onResponseHeaders(response_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelMatcherTest, CelMatcherWithResponseShortCircuitedWithNonMatchingRequest) {
  auto matcher_tree = buildMatcherTree(ResponseHeaderAndPathCelExprString);

  TestRequestHeaderMapImpl request_headers;
  buildCustomHeader({{":path", "/bar"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

TEST_F(CelMatcherTest, CelMatcherResponseHeaderMatched) {
  auto matcher_tree = buildMatcherTree(ResponseHeaderCelExprString);

  TestResponseHeaderMapImpl response_headers;
  response_headers.addCopy(LowerCaseString(":status"), "200");
  response_headers.addCopy(LowerCaseString("content-type"), "text/plain");
  response_headers.addCopy(LowerCaseString("content-length"), "3");
  data_.onResponseHeaders(response_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelMatcherTest, CelMatcherResponseHeaderNotMatched) {
  auto matcher_tree = buildMatcherTree(ResponseHeaderCelExprString);

  TestResponseHeaderMapImpl response_headers = {{"content-type", "text/html"}};
  data_.onResponseHeaders(response_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

TEST_F(CelMatcherTest, CelMatcherResponseTrailerMatched) {
  auto matcher_tree = buildMatcherTree(ResponseTrailerCelExprString);

  TestResponseTrailerMapImpl response_trailers = {{"transfer-encoding", "chunked"}};
  data_.onResponseTrailers(response_trailers);

  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelMatcherTest, CelMatcherResponseTrailerNotMatched) {
  auto matcher_tree = buildMatcherTree(ResponseTrailerCelExprString);

  TestResponseTrailerMapImpl response_trailers = {{"transfer-encoding", "chunked_not_matched"}};
  data_.onResponseTrailers(response_trailers);

  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

TEST_F(CelMatcherTest, CelMatcherRequestHeaderAndPathMatched) {
  auto matcher_tree = buildMatcherTree(RequestHeaderAndPathCelString);

  TestRequestHeaderMapImpl request_headers = default_headers_;
  buildCustomHeader({{"user", "staging"}, {":path", "/foo"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelMatcherTest, CelMatcherRequestHeaderAndPathNotMatched) {
  auto matcher_tree = buildMatcherTree(RequestHeaderAndPathCelString);

  TestRequestHeaderMapImpl request_headers = default_headers_;
  buildCustomHeader({{"user", "prod"}, {":path", "/foo"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

TEST_F(CelMatcherTest, CelMatcherRequestHeaderOrPathMatched) {
  auto matcher_tree = buildMatcherTree(RequestHeaderOrPathCelString);

  TestRequestHeaderMapImpl request_headers = default_headers_;
  buildCustomHeader({{"user", "prod"}, {":path", "/foo"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelMatcherTest, CelMatcherRequestHeaderOrPathNotMatched) {
  auto matcher_tree = buildMatcherTree(RequestHeaderOrPathCelString);

  TestRequestHeaderMapImpl request_headers = default_headers_;
  buildCustomHeader({{"user", "prod"}, {":path", "/bar"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

TEST_F(CelMatcherTest, CelMatcherRequestResponseMatched) {
  auto matcher_tree = buildMatcherTree(RequestAndResponseCelString);

  TestRequestHeaderMapImpl request_headers = default_headers_;
  buildCustomHeader({{"user", "staging"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  TestResponseHeaderMapImpl response_headers = {{"content-type", "text/plain"}};
  data_.onResponseHeaders(response_headers);

  TestResponseTrailerMapImpl response_trailers = {{"transfer-encoding", "chunked"}};
  data_.onResponseTrailers(response_trailers);

  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelMatcherTest, CelMatcherRequestResponseNotMatched) {
  auto matcher_tree = buildMatcherTree(RequestAndResponseCelString);

  TestRequestHeaderMapImpl request_headers = default_headers_;
  buildCustomHeader({{"user", "staging"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  TestResponseHeaderMapImpl response_headers = {{"content-type", "text/html"}};
  data_.onResponseHeaders(response_headers);

  TestResponseTrailerMapImpl response_trailers = {{"transfer-encoding", "chunked"}};
  data_.onResponseTrailers(response_trailers);

  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

TEST_F(CelMatcherTest, CelMatcherRequestResponseMatchedWithParsedExpr) {
  auto matcher_tree =
      buildMatcherTree(RequestAndResponseCelString, ExpressionType::ParsedExpression);

  TestRequestHeaderMapImpl request_headers = default_headers_;
  buildCustomHeader({{"user", "staging"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  TestResponseHeaderMapImpl response_headers = {{"content-type", "text/plain"}};
  data_.onResponseHeaders(response_headers);

  TestResponseTrailerMapImpl response_trailers = {{"transfer-encoding", "chunked"}};
  data_.onResponseTrailers(response_trailers);

  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelMatcherTest, CelMatcherRequestResponseNotMatchedWithParsedExpr) {
  auto matcher_tree =
      buildMatcherTree(RequestAndResponseCelString, ExpressionType::ParsedExpression);

  TestRequestHeaderMapImpl request_headers = default_headers_;
  buildCustomHeader({{"user", "staging"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  TestResponseHeaderMapImpl response_headers = {{"content-type", "text/html"}};
  data_.onResponseHeaders(response_headers);

  TestResponseTrailerMapImpl response_trailers = {{"transfer-encoding", "chunked"}};
  data_.onResponseTrailers(response_trailers);

  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

TEST_F(CelMatcherTest, CelMatcherRequestResponseNotMatchedWithParsedExprUseCel) {
  auto matcher_tree =
      buildMatcherTree(RequestAndResponseCelString, ExpressionType::ParsedExpression, true);

  TestRequestHeaderMapImpl request_headers = default_headers_;
  buildCustomHeader({{"user", "staging"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  TestResponseHeaderMapImpl response_headers = {{"content-type", "text/html"}};
  data_.onResponseHeaders(response_headers);

  TestResponseTrailerMapImpl response_trailers = {{"transfer-encoding", "chunked"}};
  data_.onResponseTrailers(response_trailers);

  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

TEST_F(CelMatcherTest, NoCelExpression) {
  EXPECT_THROW_WITH_REGEX(
      buildMatcherTree(RequestHeaderCelExprString, ExpressionType::NoExpression), EnvoyException,
      ".*CEL expression not set.*");
}

// Add a test case specifically for testing format conversion
TEST_F(CelMatcherTest, FormatConversionV1AlphaToDevCel) {
  // Use RequestHeaderCelExprString which is already defined and works
  auto matcher_tree = buildMatcherTree(RequestHeaderCelExprString);

  TestRequestHeaderMapImpl request_headers = default_headers_;
  buildCustomHeader({{"authenticated_user", "staging"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  const auto result = matcher_tree->match(data_);
  // The match was complete, match found since user is "staging"
  EXPECT_TRUE(result.isMatch());
  EXPECT_NE(result.action(), nullptr);
}

// Test that we can parse and evaluate expressions in dev.cel format
TEST_F(CelMatcherTest, DevCelExpressionFormat) {
  // Use the same RequestHeaderCelExprString with use_cel=true
  auto matcher_tree =
      buildMatcherTree(RequestHeaderCelExprString, ExpressionType::ParsedExpression, true);

  TestRequestHeaderMapImpl request_headers = default_headers_;
  buildCustomHeader({{"authenticated_user", "staging"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  const auto result = matcher_tree->match(data_);
  // The match was complete, match found
  EXPECT_TRUE(result.isMatch());
  EXPECT_NE(result.action(), nullptr);
}

// Test with different types of expressions and formats
TEST_F(CelMatcherTest, MixedFormatExpressions) {
  // Use RequestHeaderCelExprString with CheckedExpression format
  auto matcher_tree1 =
      buildMatcherTree(RequestHeaderCelExprString, ExpressionType::CheckedExpression);

  TestRequestHeaderMapImpl request_headers = default_headers_;
  buildCustomHeader({{"authenticated_user", "staging"}}, request_headers);
  data_.onRequestHeaders(request_headers);

  const auto result1 = matcher_tree1->match(data_);
  EXPECT_TRUE(result1.isMatch());
  EXPECT_NE(result1.action(), nullptr);
}

// CEL matcher config with CEL runtime options, using the Envoy CelMatcher type.
class CelConfigMatcherTest : public CelMatcherTest {
public:
  Matcher::MatchTreeSharedPtr<Envoy::Http::HttpMatchingData>
  buildConfigMatcherTree(const std::string& parsed_expr_config,
                         const envoy::config::core::v3::CelExpressionConfig* cel_config) {
    envoy::extensions::matching::input_matchers::cel::v3::CelMatcher cel_matcher;
    ::cel::expr::ParsedExpr parsed_expr;
    EXPECT_TRUE(Protobuf::TextFormat::ParseFromString(parsed_expr_config, &parsed_expr));
    *cel_matcher.mutable_expr_match()->mutable_cel_expr_parsed() = parsed_expr;
    if (cel_config != nullptr) {
      *cel_matcher.mutable_cel_config() = *cel_config;
    }
    return buildMatcherTreeWithCustomMatch(cel_matcher);
  }

  void setRequestHeader(absl::string_view value) {
    TestRequestHeaderMapImpl request_headers = default_headers_;
    buildCustomHeader({{"x-test", std::string(value)}}, request_headers);
    request_headers_ = request_headers;
    data_.onRequestHeaders(request_headers_);
  }

  TestRequestHeaderMapImpl request_headers_;
};

// One factory accepts both config types.
TEST_F(CelConfigMatcherTest, FactoryAcceptsBothConfigTypes) {
  auto* factory = Registry::FactoryRegistry<Envoy::Matcher::InputMatcherFactory>::getFactory(
      "envoy.matching.matchers.cel_matcher");
  ASSERT_NE(factory, nullptr);
  EXPECT_THAT(
      factory->configTypes(),
      testing::UnorderedElementsAre("envoy.extensions.matching.input_matchers.cel.v3.CelMatcher",
                                    "xds.type.matcher.v3.CelMatcher"));
  EXPECT_EQ(Registry::FactoryRegistry<Envoy::Matcher::InputMatcherFactory>::getFactoryByType(
                "envoy.extensions.matching.input_matchers.cel.v3.CelMatcher"),
            factory);
  EXPECT_EQ(Registry::FactoryRegistry<Envoy::Matcher::InputMatcherFactory>::getFactoryByType(
                "xds.type.matcher.v3.CelMatcher"),
            factory);
}

TEST_F(CelConfigMatcherTest, LegacyConfigIgnoresEnvoyRuntimeOptions) {
  auto* factory = Registry::FactoryRegistry<Envoy::Matcher::InputMatcherFactory>::getFactoryByType(
      "xds.type.matcher.v3.CelMatcher");
  ASSERT_NE(factory, nullptr);
  auto legacy = factory->createEmptyConfigProtoForType("xds.type.matcher.v3.CelMatcher");
  ASSERT_EQ(legacy->GetTypeName(), "xds.type.matcher.v3.CelMatcher");

  envoy::extensions::matching::input_matchers::cel::v3::CelMatcher config;
  ASSERT_TRUE(Protobuf::TextFormat::ParseFromString(
      RequestHeaderStringConcatCelString, config.mutable_expr_match()->mutable_cel_expr_parsed()));
  config.mutable_cel_config()->set_enable_string_concat(true);
  std::string serialized_config;
  ASSERT_TRUE(config.SerializeToString(&serialized_config));
  ASSERT_TRUE(legacy->ParseFromString(serialized_config));

  auto matcher_tree = buildMatcherTreeWithCustomMatch(*legacy);
  setRequestHeader("ab");
  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

TEST_F(CelConfigMatcherTest, TypedStructRespectsInnerType) {
  xds::type::v3::TypedStruct typed_struct;
  typed_struct.set_type_url(
      "type.googleapis.com/envoy.extensions.matching.input_matchers.cel.v3.CelMatcher");
  envoy::extensions::matching::input_matchers::cel::v3::CelMatcher cel_matcher;
  ::cel::expr::ParsedExpr parsed_expr;
  ASSERT_TRUE(
      Protobuf::TextFormat::ParseFromString(RequestHeaderStringConcatCelString, &parsed_expr));
  *cel_matcher.mutable_expr_match()->mutable_cel_expr_parsed() = parsed_expr;
  cel_matcher.mutable_cel_config()->set_enable_string_concat(true);
  MessageUtil::jsonConvert(cel_matcher, *typed_struct.mutable_value());
  auto matcher_tree = buildMatcherTreeWithCustomMatch(typed_struct);

  setRequestHeader("ab");
  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));

  // The same payload contains an unknown field under the legacy xDS type.
  typed_struct.set_type_url("type.googleapis.com/xds.type.matcher.v3.CelMatcher");
  EXPECT_THROW_WITH_REGEX(buildMatcherTreeWithCustomMatch(typed_struct), EnvoyException,
                          "cel_config|celConfig");
}

TEST_F(CelConfigMatcherTest, StringConcatEnabled) {
  envoy::config::core::v3::CelExpressionConfig cel_config;
  cel_config.set_enable_string_concat(true);
  auto matcher_tree = buildConfigMatcherTree(RequestHeaderStringConcatCelString, &cel_config);

  setRequestHeader("ab");
  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelConfigMatcherTest, StringConcatEnabledNotMatched) {
  envoy::config::core::v3::CelExpressionConfig cel_config;
  cel_config.set_enable_string_concat(true);
  auto matcher_tree = buildConfigMatcherTree(RequestHeaderStringConcatCelString, &cel_config);

  setRequestHeader("ba");
  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

// Without cel_config, string concatenation is not available, the same as with
// xds.type.matcher.v3.CelMatcher: evaluation fails and the matcher does not match.
TEST_F(CelConfigMatcherTest, StringConcatDisabledByDefault) {
  auto matcher_tree = buildConfigMatcherTree(RequestHeaderStringConcatCelString, nullptr);

  setRequestHeader("ab");
  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

TEST_F(CelConfigMatcherTest, StringConcatDisabledInConfig) {
  envoy::config::core::v3::CelExpressionConfig cel_config;
  cel_config.set_enable_string_concat(false);
  auto matcher_tree = buildConfigMatcherTree(RequestHeaderStringConcatCelString, &cel_config);

  setRequestHeader("ab");
  EXPECT_THAT(matcher_tree->match(data_), HasNoMatch());
}

TEST_F(CelConfigMatcherTest, StringFunctionsEnabled) {
  envoy::config::core::v3::CelExpressionConfig cel_config;
  cel_config.set_enable_string_functions(true);
  auto matcher_tree = buildConfigMatcherTree(RequestHeaderLowerAsciiCelString, &cel_config);

  setRequestHeader("STAGING");
  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

// Without cel_config, the string extension functions are not registered, so an expression that
// calls one is rejected when the matcher is created.
TEST_F(CelConfigMatcherTest, StringFunctionsDisabledByDefault) {
  EXPECT_THROW_WITH_REGEX(buildConfigMatcherTree(RequestHeaderLowerAsciiCelString, nullptr),
                          EnvoyException, ".*No overload found.*lowerAscii.*");
}

// An expression that does not use the optional functions works without cel_config.
TEST_F(CelConfigMatcherTest, NoCelConfig) {
  auto matcher_tree = buildConfigMatcherTree(RequestHeaderEqualsCelString, nullptr);

  setRequestHeader("ab");
  EXPECT_THAT(matcher_tree->match(data_), HasStringAction("match!!"));
}

TEST_F(CelConfigMatcherTest, NoCelExpression) {
  envoy::extensions::matching::input_matchers::cel::v3::CelMatcher cel_matcher;
  // expr_match is present but holds no expression.
  cel_matcher.mutable_expr_match();
  cel_matcher.mutable_cel_config()->set_enable_string_concat(true);
  EXPECT_THROW_WITH_REGEX(buildMatcherTreeWithCustomMatch(cel_matcher), EnvoyException,
                          ".*CEL expression not set.*");
}

} // namespace CelMatcher
} // namespace InputMatchers
} // namespace Matching
} // namespace Extensions
} // namespace Envoy
