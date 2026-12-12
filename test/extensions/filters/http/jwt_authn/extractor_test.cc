#include "envoy/extensions/filters/http/jwt_authn/v3/config.pb.h"

#include "source/common/http/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/extensions/filters/http/jwt_authn/extractor.h"

#include "test/extensions/filters/http/jwt_authn/test_common.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

using envoy::extensions::filters::http::jwt_authn::v3::JwtAuthentication;
using envoy::extensions::filters::http::jwt_authn::v3::JwtProvider;
using Envoy::Http::TestRequestHeaderMapImpl;

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace JwtAuthn {
namespace {

const char ExampleConfig[] = R"(
providers:
  provider1:
    issuer: issuer1
  provider2:
    issuer: issuer2
    from_headers:
      - name: token-header
  provider3:
    issuer: issuer3
    from_params:
      - token_param
  provider4:
    issuer: issuer4
    from_headers:
      - name: token-header
    from_params:
      - token_param
  provider5:
    issuer: issuer5
    from_headers:
      - name: prefix-header
        value_prefix: AAA
  provider6:
    issuer: issuer6
    from_headers:
      - name: prefix-header
        value_prefix: AAABBB
  provider7:
    issuer: issuer7
    from_headers:
      - name: prefix-header
        value_prefix: CCCDDD
  provider8:
    issuer: issuer8
    from_headers:
      - name: prefix-header
        value_prefix: '"CCCDDD"'
  provider9:
    issuer: issuer9
    from_cookies:
      - token-cookie
      - token-cookie-2
  provider10:
    issuer: issuer10
    from_cookies:
      - token-cookie-3
)";

class ExtractorTest : public testing::Test {
public:
  void SetUp() override { setUp(ExampleConfig); }

  void setUp(const std::string& config_str) {
    TestUtility::loadFromYaml(config_str, config_);
    JwtProviderList providers;
    for (const auto& it : config_.providers()) {
      providers.emplace_back(&it.second);
    }
    extractor_ = Extractor::create(providers);
  }

  JwtAuthentication config_;
  ExtractorConstPtr extractor_;
};

// Test not token in the request headers
TEST_F(ExtractorTest, TestNoToken) {
  auto headers = TestRequestHeaderMapImpl{};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 0);
}

// Test the token in the wrong header.
TEST_F(ExtractorTest, TestWrongHeaderToken) {
  auto headers = TestRequestHeaderMapImpl{{"wrong-token-header", "jwt_token"}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 0);
}

// Test the token in the wrong query parameter.
TEST_F(ExtractorTest, TestWrongParamToken) {
  auto headers = TestRequestHeaderMapImpl{{":path", "/path?wrong_token=jwt_token"}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 0);
}

// Test extracting token from the default header location: "Authorization"
TEST_F(ExtractorTest, TestDefaultHeaderLocation) {
  auto headers = TestRequestHeaderMapImpl{{"Authorization", "Bearer jwt_token"}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 1);

  // Only the issue1 is using default header location.
  EXPECT_EQ(tokens[0]->token(), "jwt_token");
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer1"));

  // Other issuers are using custom locations
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer2"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer3"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer4"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer5"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer6"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer7"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer8"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer9"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer10"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("unknown_issuer"));

  // Test token remove
  tokens[0]->removeJwt(headers);
  EXPECT_FALSE(headers.has(Http::CustomHeaders::get().Authorization));
}

// Test extracting JWT as Bearer token from the default header location: "Authorization" -
// using an actual (correctly-formatted) JWT:
TEST_F(ExtractorTest, TestDefaultHeaderLocationWithValidJWT) {
  auto headers =
      TestRequestHeaderMapImpl{{absl::StrCat("Authorization"), absl::StrCat("Bearer ", GoodToken)}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 1);

  // Only the issue1 is using default header location.
  EXPECT_EQ(tokens[0]->token(), GoodToken);
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer1"));
}

TEST_F(ExtractorTest, TestBearerSchemeCaseInsensitive) {
  for (const std::string prefix : {"Bearer ", "bearer ", "BEARER ", "bEaReR "}) {
    SCOPED_TRACE(prefix);
    auto headers = TestRequestHeaderMapImpl{{"Authorization", absl::StrCat(prefix, GoodToken)}};
    auto tokens = extractor_->extract(headers);
    ASSERT_EQ(tokens.size(), 1);
    EXPECT_EQ(tokens[0]->token(), GoodToken);
    EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer1"));
    EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer2"));
    tokens[0]->removeJwt(headers);
    EXPECT_FALSE(headers.has(Http::CustomHeaders::get().Authorization));
  }
}

TEST_F(ExtractorTest, TestBearerSchemeRequiresMatchingPrefix) {
  for (const std::string value :
       {"Basic jwt_token", "bearer", "bearerjwt_token", "bearer\tjwt_token"}) {
    SCOPED_TRACE(value);
    auto headers = TestRequestHeaderMapImpl{{"Authorization", value}};
    EXPECT_TRUE(extractor_->extract(headers).empty());
  }
}

TEST_F(ExtractorTest, TestConfiguredBearerSchemeCaseInsensitive) {
  JwtProvider provider;
  provider.set_issuer("issuer1");
  auto* header = provider.add_from_headers();
  header->set_name("Authorization");
  for (const std::string prefix : {"Bearer ", "bearer ", "BEARER "}) {
    SCOPED_TRACE(prefix);
    header->set_value_prefix(prefix);
    auto extractor = Extractor::create(provider);
    for (const std::string scheme : {"Bearer ", "bearer ", "bEaReR "}) {
      SCOPED_TRACE(scheme);
      auto headers = TestRequestHeaderMapImpl{{"Authorization", absl::StrCat(scheme, GoodToken)}};
      auto tokens = extractor->extract(headers);
      ASSERT_EQ(tokens.size(), 1);
      EXPECT_EQ(tokens[0]->token(), GoodToken);
      EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer1"));
    }
  }
}

TEST_F(ExtractorTest, TestCustomPrefixesRemainCaseSensitive) {
  for (const std::string header_name : {"Authorization", "custom-header"}) {
    SCOPED_TRACE(header_name);
    JwtProvider provider;
    auto* header = provider.add_from_headers();
    header->set_name(header_name);
    for (const std::string prefix : {"Custom ", "Bearer "}) {
      SCOPED_TRACE(prefix);
      if (header_name == "Authorization" && prefix == "Bearer ") {
        continue;
      }
      header->set_value_prefix(prefix);
      auto extractor = Extractor::create(provider);
      auto headers = TestRequestHeaderMapImpl{{header_name, absl::StrCat(prefix, GoodToken)}};
      auto tokens = extractor->extract(headers);
      ASSERT_EQ(tokens.size(), 1);
      EXPECT_EQ(tokens[0]->token(), GoodToken);
      headers.setCopy(Http::LowerCaseString(header_name),
                      absl::StrCat(prefix == "Custom " ? "custom " : "bearer ", GoodToken));
      EXPECT_TRUE(extractor->extract(headers).empty());
    }
  }
}

TEST_F(ExtractorTest, TestBearerSchemeCaseInsensitiveProvidersShareLocation) {
  setUp(R"(
providers:
  provider1:
    issuer: issuer1
  provider2:
    issuer: issuer2
    from_headers:
      - name: Authorization
        value_prefix: 'bearer '
)");
  auto headers = TestRequestHeaderMapImpl{{"Authorization", absl::StrCat("bEaReR ", GoodToken)}};
  auto tokens = extractor_->extract(headers);
  ASSERT_EQ(tokens.size(), 1);
  EXPECT_EQ(tokens[0]->token(), GoodToken);
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer1"));
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer2"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("unknown_issuer"));
}

TEST_F(ExtractorTest, TestBearerSchemeRuntimeChanges) {
  TestScopedRuntime scoped_runtime;
  for (const std::string enabled : {"false", "true", "false"}) {
    SCOPED_TRACE(enabled);
    scoped_runtime.mergeValues(
        {{"envoy.reloadable_features.jwt_authn_case_insensitive_bearer", enabled}});
    for (const std::string prefix : {"Bearer ", "bearer ", "BEARER ", "bEaReR "}) {
      SCOPED_TRACE(prefix);
      auto headers = TestRequestHeaderMapImpl{{"Authorization", absl::StrCat(prefix, GoodToken)}};
      auto tokens = extractor_->extract(headers);
      if (enabled == "false" && prefix != "Bearer ") {
        EXPECT_TRUE(tokens.empty());
      } else {
        ASSERT_EQ(tokens.size(), 1);
        EXPECT_EQ(tokens[0]->token(), GoodToken);
        EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer1"));
        EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer2"));
      }
    }
  }
}

TEST_F(ExtractorTest, TestBearerSchemeRuntimeChangesRestoreIssuerGrouping) {
  setUp(R"(
providers:
  provider1:
    issuer: issuer1
  provider2:
    issuer: issuer2
    from_headers:
      - name: Authorization
        value_prefix: 'bearer '
)");
  TestScopedRuntime scoped_runtime;
  for (const std::string enabled : {"false", "true", "false"}) {
    SCOPED_TRACE(enabled);
    scoped_runtime.mergeValues(
        {{"envoy.reloadable_features.jwt_authn_case_insensitive_bearer", enabled}});
    for (const std::string prefix : {"Bearer ", "bearer ", "bEaReR "}) {
      SCOPED_TRACE(prefix);
      auto headers = TestRequestHeaderMapImpl{{"Authorization", absl::StrCat(prefix, GoodToken)}};
      auto tokens = extractor_->extract(headers);
      if (enabled == "false" && prefix == "bEaReR ") {
        EXPECT_TRUE(tokens.empty());
      } else {
        ASSERT_EQ(tokens.size(), 1);
        EXPECT_EQ(tokens[0]->token(), GoodToken);
        EXPECT_EQ(tokens[0]->isIssuerAllowed("issuer1"), enabled == "true" || prefix == "Bearer ");
        EXPECT_EQ(tokens[0]->isIssuerAllowed("issuer2"), enabled == "true" || prefix == "bearer ");
        EXPECT_FALSE(tokens[0]->isIssuerAllowed("unknown_issuer"));
      }
    }
  }
}

TEST_F(ExtractorTest, TestDuplicatedHeadersWithDuplicatedTokenPrefixes) {
  auto headers = TestRequestHeaderMapImpl{{"Authorization", absl::StrCat("Bearer ", GoodToken)},
                                          {"Authorization", absl::StrCat("bearer ", GoodToken)}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 2);

  // Only the issue1 is using default header location.
  EXPECT_EQ(tokens[0]->token(), GoodToken);
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer1"));
  EXPECT_EQ(tokens[1]->token(), GoodToken);
  EXPECT_TRUE(tokens[1]->isIssuerAllowed("issuer1"));
}

TEST_F(ExtractorTest, TestDuplicatedHeadersWithUniqueTokenPrefixes) {
  auto headers = TestRequestHeaderMapImpl{{"Authorization", absl::StrCat("Bearer ", GoodToken)},
                                          {"Authorization", absl::StrCat("Basic ", "basic")}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 1);

  // Only the issue1 is using default header location.
  EXPECT_EQ(tokens[0]->token(), GoodToken);
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer1"));
}

// Test extracting JWT as Bearer token from the default header location: "Authorization" -
// using an actual (correctly-formatted) JWT but token is invalid, like: GoodToken +
// chars_after_space expected to get all token include characters after the space:
TEST_F(ExtractorTest, TestDefaultHeaderLocationWithValidJWTEndedWithSpaceAndMoreCharachters) {
  std::string chars_after_space = "jjjjjjjjjjjjjjjjjjjjjjjjjjjjjjjj";
  std::string concatenated = std::string(GoodToken) + " ." + chars_after_space;
  const char* valid_token_with_space_and_chars = concatenated.c_str();

  auto headers = TestRequestHeaderMapImpl{
      {absl::StrCat("Authorization"), absl::StrCat("Bearer ", valid_token_with_space_and_chars)}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 1);

  // Only the issue1 is using default header location.
  EXPECT_EQ(tokens[0]->token(), valid_token_with_space_and_chars);
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer1"));
}

// Test extracting token from the default query parameter: "access_token"
TEST_F(ExtractorTest, TestDefaultParamLocation) {
  auto headers = TestRequestHeaderMapImpl{{":path", "/path?access_token=jwt_token"}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 1);

  // Only the issue1 is using default header location.
  EXPECT_EQ(tokens[0]->token(), "jwt_token");
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer1"));

  // Other issuers are using custom locations
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer2"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer3"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer4"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer5"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("unknown_issuer"));

  // Test token remove from the query parameter
  tokens[0]->removeJwt(headers);
  Http::Utility::QueryParamsMulti query_params =
      Http::Utility::QueryParamsMulti::parseAndDecodeQueryString(headers.getPathValue());
  EXPECT_EQ(query_params.getFirstValue("access_token").has_value(), false);
}

// Removing the token leaves the rest of the query string untouched: original order, original
// percent-encoding, and valueless parameters stay valueless. With the runtime guard off, the old
// code decodes the query, sorts it by name and writes it back without encoding it again, which
// changes the meaning of percent-encoded values.
TEST_F(ExtractorTest, TestRemoveParamTokenKeepsOtherParams) {
  struct TestCase {
    std::string path;
    std::string in_place;
    std::string legacy;
  };
  const std::vector<TestCase> test_cases = {
      {"/p?z=1&access_token=T&a=2", "/p?z=1&a=2", "/p?a=2&z=1"},
      {"/p?b=1&a=x&b=2&access_token=T", "/p?b=1&a=x&b=2", "/p?a=x&b=1&b=2"},
      {"/p?flag&access_token=T", "/p?flag", "/p?flag="},
      {"/p?q=a%26b%3Dc&access_token=T", "/p?q=a%26b%3Dc", "/p?q=a&b=c"},
      {"/p?next=%2Fhome%23top&access_token=T", "/p?next=%2Fhome%23top", "/p?next=/home#top"},
      {"/p?sum=1%2B1&access_token=T", "/p?sum=1%2B1", "/p?sum=1+1"},
      {"/p?name=John%20Doe&access_token=T", "/p?name=John%20Doe", "/p?name=John Doe"},
      {"/p?v=%2525&access_token=T", "/p?v=%2525", "/p?v=%25"},
      {"/p?&a=1&access_token=T", "/p?&a=1", "/p?=&a=1"},
  };

  for (const bool in_place : {true, false}) {
    TestScopedRuntime scoped_runtime;
    scoped_runtime.mergeValues({{"envoy.reloadable_features.jwt_authn_remove_query_param_in_place",
                                 in_place ? "true" : "false"}});
    for (const auto& test_case : test_cases) {
      SCOPED_TRACE(absl::StrCat(test_case.path, in_place ? " (in place)" : " (legacy)"));
      auto headers = TestRequestHeaderMapImpl{{":path", test_case.path}};
      auto tokens = extractor_->extract(headers);
      ASSERT_EQ(tokens.size(), 1);
      EXPECT_EQ(tokens[0]->token(), "T");

      tokens[0]->removeJwt(headers);
      EXPECT_EQ(headers.getPathValue(), in_place ? test_case.in_place : test_case.legacy);
    }
  }
}

// The extractor matches percent-encoded parameter names, so removal must match them too. Every
// occurrence of the parameter is removed, and the "?" is dropped when nothing is left.
TEST_F(ExtractorTest, TestRemoveParamTokenEncodedNameAndDuplicates) {
  auto headers =
      TestRequestHeaderMapImpl{{":path", "/path?access%5Ftoken=jwt_token&access_token=other"}};
  auto tokens = extractor_->extract(headers);
  ASSERT_EQ(tokens.size(), 1);
  EXPECT_EQ(tokens[0]->token(), "jwt_token");

  tokens[0]->removeJwt(headers);
  EXPECT_EQ(headers.getPathValue(), "/path");
}

// Each token parameter goes together with one "&" next to it, so no stray "?" or "&" is left
// where the token was, and empty segments elsewhere in the query are kept as sent.
TEST_F(ExtractorTest, TestRemoveParamTokenEmptySegments) {
  const std::vector<std::pair<std::string, std::string>> test_cases = {
      {"/path?access_token=T&", "/path"},
      {"/path?&access_token=T", "/path"},
      {"/path?a=1&&access_token=T&b", "/path?a=1&&b"},
      {"/path?a=1&&b=2&access_token=T", "/path?a=1&&b=2"},
      {"/path?access_token=T&&", "/path?&"},
  };
  for (const auto& [path, expected] : test_cases) {
    SCOPED_TRACE(path);
    auto headers = TestRequestHeaderMapImpl{{":path", path}};
    auto tokens = extractor_->extract(headers);
    ASSERT_EQ(tokens.size(), 1);

    tokens[0]->removeJwt(headers);
    EXPECT_EQ(headers.getPathValue(), expected);
  }
}

// If the query string is gone by the time removeJwt runs (e.g. a filter rewrote the path),
// the path is left as it is.
TEST_F(ExtractorTest, TestRemoveParamTokenPathWithoutQuery) {
  auto headers = TestRequestHeaderMapImpl{{":path", "/path?access_token=jwt_token"}};
  auto tokens = extractor_->extract(headers);
  ASSERT_EQ(tokens.size(), 1);

  headers.setPath("/other");
  tokens[0]->removeJwt(headers);
  EXPECT_EQ(headers.getPathValue(), "/other");
}

// Test extracting token from the custom header: "token-header"
TEST_F(ExtractorTest, TestCustomHeaderToken) {
  auto headers = TestRequestHeaderMapImpl{{"token-header", "jwt_token"}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 1);

  // Only issuer2 and issuer4 are using "token-header" location
  EXPECT_EQ(tokens[0]->token(), "jwt_token");
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer2"));
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer4"));

  // Other issuers are not allowed from "token-header"
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer1"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer3"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer5"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("unknown_issuer"));

  // Test token remove
  tokens[0]->removeJwt(headers);
  EXPECT_FALSE(headers.has(Http::LowerCaseString("token-header")));
}

// Make sure a double custom header does not concatenate the token
TEST_F(ExtractorTest, TestDoubleCustomHeaderToken) {
  auto headers = TestRequestHeaderMapImpl{{"token-header", "jwt_token"}, {"token-header", "foo"}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 2);
  EXPECT_EQ(tokens[0]->token(), "jwt_token");
  EXPECT_EQ(tokens[1]->token(), "foo");
}

// Test extracting token from the custom header: "prefix-header"
// value prefix doesn't match. It has to be either "AAA" or "AAABBB".
TEST_F(ExtractorTest, TestPrefixHeaderNotMatch) {
  auto headers = TestRequestHeaderMapImpl{{"prefix-header", "jwt_token"}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 0);
}

// Test extracting token from the custom header: "prefix-header"
// The value matches both prefix values: "AAA" or "AAABBB".
TEST_F(ExtractorTest, TestPrefixHeaderMatch) {
  auto headers = TestRequestHeaderMapImpl{{"prefix-header", "AAABBBjwt_token"}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 2);

  // Match issuer 5 with map key as: prefix-header + AAA
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer5"));
  EXPECT_EQ(tokens[0]->token(), "BBBjwt_token");

  // Match issuer 6 with map key as: prefix-header + AAABBB which is after AAA
  EXPECT_TRUE(tokens[1]->isIssuerAllowed("issuer6"));
  EXPECT_EQ(tokens[1]->token(), "jwt_token");

  // Test token remove
  tokens[0]->removeJwt(headers);
  EXPECT_FALSE(headers.has(Http::LowerCaseString("prefix-header")));
}

// Test extracting token from the custom header: "prefix-header"
// The value is found after the "CCCDDD", then between the '=' and the ','.
TEST_F(ExtractorTest, TestPrefixHeaderFlexibleMatch1) {
  auto headers =
      TestRequestHeaderMapImpl{{"prefix-header", "preamble CCCDDD=jwt_token,extra=more"}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 1);

  // Match issuer 7 with map key as: prefix-header + 'CCCDDD'
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer7"));
  EXPECT_EQ(tokens[0]->token(), "jwt_token,extra=more");
}

TEST_F(ExtractorTest, TestPrefixHeaderFlexibleMatch2) {
  auto headers =
      TestRequestHeaderMapImpl{{"prefix-header", "CCCDDD=\"and0X3Rva2Vu\",comment=\"fish tag\""}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 1);

  // Match issuer 7 with map key as: prefix-header + AAA
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer7"));
  EXPECT_EQ(tokens[0]->token(), "and0X3Rva2Vu\",comment=\"fish tag\"");
}

TEST_F(ExtractorTest, TestPrefixHeaderFlexibleMatch3) {
  auto headers = TestRequestHeaderMapImpl{
      {"prefix-header", "creds={\"authLevel\": \"20\", \"CCCDDD\": \"and0X3Rva2Vu\"}"}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 2);

  // Match issuer 8 with map key as: prefix-header + '"CCCDDD"'
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer8"));
  EXPECT_EQ(tokens[0]->token(), "and0X3Rva2Vu\"}");

  // Match issuer 7 with map key as: prefix-header + 'CCCDDD'
  EXPECT_TRUE(tokens[1]->isIssuerAllowed("issuer7"));
  EXPECT_EQ(tokens[1]->token(), "and0X3Rva2Vu\"}");
}

// Test that when the value_prefix is present but is followed by no Base64Url-legal
// characters, extractJWT returns the whole value as-is.
TEST_F(ExtractorTest, TestPrefixHeaderNoTokenAfterPrefix) {
  auto headers = TestRequestHeaderMapImpl{{"prefix-header", "AAA "}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 1);

  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer5"));
  EXPECT_EQ(tokens[0]->token(), "AAA ");
}

// Test extracting token from the custom query parameter: "token_param"
TEST_F(ExtractorTest, TestCustomParamToken) {
  auto headers = TestRequestHeaderMapImpl{{":path", "/path?token_param=jwt_token"}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 1);

  // Both issuer3 and issuer4 have specified this custom query location.
  EXPECT_EQ(tokens[0]->token(), "jwt_token");
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer3"));
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer4"));

  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer1"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer2"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer5"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("unknown_issuer"));

  tokens[0]->removeJwt(headers);
  Http::Utility::QueryParamsMulti query_params =
      Http::Utility::QueryParamsMulti::parseAndDecodeQueryString(headers.getPathValue());
  EXPECT_EQ(query_params.getFirstValue("token_param").has_value(), false);
}

// Test extracting token from a cookie
TEST_F(ExtractorTest, TestCookieToken) {
  auto headers = TestRequestHeaderMapImpl{
      {"cookie", "token-cookie=token-cookie-value; token-cookie-2=token-cookie-value-2"},
      {"cookie", "token-cookie-3=\"token-cookie-value-3\""}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 3);

  // only issuer9 has specified "token-cookie" cookie location.
  EXPECT_EQ(tokens[0]->token(), "token-cookie-value");
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer9"));
  EXPECT_FALSE(tokens[0]->isIssuerAllowed("issuer10"));
  tokens[0]->removeJwt(headers);

  // only issuer9 has specified "token-cookie-2" cookie location.
  EXPECT_EQ(tokens[1]->token(), "token-cookie-value-2");
  EXPECT_TRUE(tokens[1]->isIssuerAllowed("issuer9"));
  EXPECT_FALSE(tokens[1]->isIssuerAllowed("issuer10"));
  tokens[1]->removeJwt(headers);

  // only issuer10 has specified "token-cookie-3" cookie location.
  EXPECT_EQ(tokens[2]->token(), "token-cookie-value-3");
  EXPECT_TRUE(tokens[2]->isIssuerAllowed("issuer10"));
  EXPECT_FALSE(tokens[2]->isIssuerAllowed("issuer9"));
  tokens[2]->removeJwt(headers);
}

// Test extracting token from a cookie, but not from default location
TEST_F(ExtractorTest, TestCookieTokenAndDefault) {
  setUp(R"(
providers:
  provider11:
    issuer: issuer11
    from_cookies:
      - token-cookie
)");
  // Headers has token in both cookie and default location.
  auto headers = TestRequestHeaderMapImpl{{"Authorization", "Bearer jwt_token"},
                                          {"cookie", "token-cookie=\"token-cookie-value\""}};
  // token from the default location is not extracted
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 1);

  EXPECT_EQ(tokens[0]->token(), "token-cookie-value");
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer11"));
}

// Test extracting multiple tokens.
TEST_F(ExtractorTest, TestMultipleTokens) {
  auto headers = TestRequestHeaderMapImpl{
      {":path", "/path?token_param=token3&access_token=token4"},
      {"token-header", "token2"},
      {"authorization", "Bearer token1"},
      {"prefix-header", "AAAtoken5"},
  };
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 5);

  EXPECT_EQ(tokens[0]->token(), "token1"); // from authorization
  EXPECT_EQ(tokens[1]->token(), "token5"); // from prefix-header
  EXPECT_EQ(tokens[2]->token(), "token2"); // from token-header
  EXPECT_EQ(tokens[3]->token(), "token4"); // from access_token param
  EXPECT_EQ(tokens[4]->token(), "token3"); // from token_param param
}

// Test selected extraction of multiple tokens.
TEST_F(ExtractorTest, TestExtractParam) {
  auto headers = TestRequestHeaderMapImpl{
      {":path", "/path?token_param=token3&access_token=token4"},
      {"token-header", "token2"},
      {"authorization", "Bearer token1"},
      {"prefix-header", "AAAtoken5"},
  };
  JwtProvider provider;
  provider.set_issuer("foo");
  auto extractor = Extractor::create(provider);
  auto tokens = extractor->extract(headers);
  EXPECT_EQ(tokens.size(), 2);
  EXPECT_EQ(tokens[0]->token(), "token1");
  EXPECT_EQ(tokens[1]->token(), "token4");
  auto header = provider.add_from_headers();
  header->set_name("prefix-header");
  header->set_value_prefix("AAA");
  provider.add_from_params("token_param");
  extractor = Extractor::create(provider);
  tokens = extractor->extract(headers);
  EXPECT_EQ(tokens.size(), 2);
  EXPECT_EQ(tokens[0]->token(), "token5");
  EXPECT_EQ(tokens[1]->token(), "token3");
}

TEST_F(ExtractorTest, TestIssuerNotSpecified) {
  setUp(R"(
providers:
  provider1:
    from_headers:
      - name: jwt1
  provider2:
    issuer: issuer2
    from_headers:
      - name: jwt2
)");

  auto headers = TestRequestHeaderMapImpl{
      {":path", "/path"},
      {"jwt1", "token1"},
      {"jwt2", "token2"},
  };
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 2);

  EXPECT_EQ(tokens[0]->token(), "token1");
  EXPECT_EQ(tokens[1]->token(), "token2");

  // Token1 allows any issuers since its provider did not specify "issuer"
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("issuer2"));
  EXPECT_TRUE(tokens[0]->isIssuerAllowed("abc"));

  // Token2 only allows "issuer2"
  EXPECT_TRUE(tokens[1]->isIssuerAllowed("issuer2"));
  EXPECT_FALSE(tokens[1]->isIssuerAllowed("abc"));
}

// A param-location token is only produced from a :path query string, but the :path header may be
// absent by the time removeJwt runs (e.g. a filter removed it). removeJwt must not crash and must
// leave the path absent.
TEST_F(ExtractorTest, TestCustomParamTokenRemoveWithoutPath) {
  auto headers = TestRequestHeaderMapImpl{{":path", "/path?token_param=jwt_token"}};
  auto tokens = extractor_->extract(headers);
  EXPECT_EQ(tokens.size(), 1);
  EXPECT_EQ(tokens[0]->token(), "jwt_token");

  // Drop the :path header before removing the JWT.
  headers.removePath();
  EXPECT_EQ(headers.Path(), nullptr);

  tokens[0]->removeJwt(headers);
  EXPECT_EQ(headers.Path(), nullptr);
}

} // namespace
} // namespace JwtAuthn
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
