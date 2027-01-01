#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "envoy/extensions/filters/http/ext_authz/v3/ext_authz.pb.h"
#include "envoy/extensions/http/ext_authz/cache/local/v3/local_cache.pb.h"
#include "envoy/registry/registry.h"

#include "source/extensions/filters/http/ext_authz/ext_authz.h"
#include "source/extensions/http/ext_authz/cache/local/config.h"
#include "source/extensions/http/ext_authz/cache/local/local_cache.h"

#include "test/mocks/http/mocks.h"
#include "test/mocks/network/connection.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/ssl/mocks.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace ExtAuthz {
namespace LocalCache {
namespace {

using Filters::Common::ExtAuthz::CheckStatus;
using Filters::Common::ExtAuthz::Response;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;

ResponseConstSharedPtr makeResponse(CheckStatus status) {
  auto response = std::make_shared<Response>();
  response->status = status;
  return response;
}

class LocalAuthCacheTest : public testing::Test {
public:
  LocalAuthCacheTest() {
    ON_CALL(callbacks_, connection())
        .WillByDefault(Return(OptRef<const Network::Connection>{connection_}));
    initializeFilterConfig("");
  }

  void initializeFilterConfig(const std::string& extra_yaml) {
    envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config;
    TestUtility::loadFromYaml(absl::StrCat(R"EOF(
grpc_service:
  envoy_grpc:
    cluster_name: ext_authz_server
)EOF",
                                           extra_yaml),
                              proto_config);
    absl::Status creation_status = absl::OkStatus();
    filter_config_ = std::make_shared<HttpFilters::ExtAuthz::FilterConfig>(
        proto_config, *stats_store_.rootScope(), *stats_store_.rootScope(), "", context_,
        creation_status);
    ASSERT_OK(creation_status);
  }

  void initializeCache(const std::string& yaml) {
    LocalCacheProto proto_config;
    TestUtility::loadFromYaml(yaml, proto_config);
    cache_ = std::make_unique<LocalAuthCache>(proto_config, "cache.", *stats_store_.rootScope(),
                                              time_system_);
  }

  LookupResult lookup(AuthCacheSession& session) {
    const RequestAttributes attributes{headers_, context_extensions_, metadata_context_,
                                       route_metadata_context_};
    return session.lookup(attributes, *filter_config_, callbacks_);
  }

  // Looks up the current request in a new session and, on a miss, inserts the response.
  LookupResult lookupAndInsert(ResponseConstSharedPtr response) {
    AuthCacheSessionPtr session = cache_->createSession();
    LookupResult result = lookup(*session);
    if (result.request_to_send != nullptr) {
      session->insert(std::move(response), nullptr);
    }
    return result;
  }

  bool isHit() {
    AuthCacheSessionPtr session = cache_->createSession();
    return lookup(*session).cached_response != nullptr;
  }

  uint64_t counter(const std::string& name) {
    return stats_store_.counterFromString(absl::StrCat("cache.", name)).value();
  }

  Stats::IsolatedStoreImpl stats_store_;
  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  Event::SimulatedTimeSystem time_system_;
  NiceMock<Envoy::Http::MockStreamDecoderFilterCallbacks> callbacks_;
  NiceMock<Network::MockConnection> connection_;
  std::shared_ptr<HttpFilters::ExtAuthz::FilterConfig> filter_config_;
  std::unique_ptr<LocalAuthCache> cache_;
  Envoy::Http::TestRequestHeaderMapImpl headers_{
      {":method", "GET"}, {":path", "/foo"}, {":authority", "example.com"}};
  Protobuf::Map<std::string, std::string> context_extensions_;
  envoy::config::core::v3::Metadata metadata_context_;
  envoy::config::core::v3::Metadata route_metadata_context_;
};

constexpr char HeaderCacheConfig[] = R"EOF(
ttl: 10s
max_entries: 100
key_headers: ["authorization"]
)EOF";

TEST_F(LocalAuthCacheTest, MissThenHit) {
  initializeCache(HeaderCacheConfig);
  headers_.addCopy("authorization", "Bearer a");

  const ResponseConstSharedPtr response = makeResponse(CheckStatus::OK);
  LookupResult miss = lookupAndInsert(response);
  ASSERT_NE(miss.request_to_send, nullptr);
  EXPECT_EQ(miss.cached_response, nullptr);

  AuthCacheSessionPtr session = cache_->createSession();
  LookupResult hit = lookup(*session);
  EXPECT_EQ(hit.cached_response, response);
  EXPECT_EQ(hit.request_to_send, nullptr);

  EXPECT_EQ(counter("miss"), 1);
  EXPECT_EQ(counter("insert"), 1);
  EXPECT_EQ(counter("hit"), 1);
  EXPECT_EQ(cache_->storeForTest().sizeForTest(), 1);
}

TEST_F(LocalAuthCacheTest, RequestToSendOnlyContainsKeyData) {
  initializeCache(R"EOF(
ttl: 10s
max_entries: 100
key_headers: ["authorization", ":path", ":method", ":authority", "x-absent"]
key_query_params: ["user", "absent"]
)EOF");
  headers_.setPath("/foo?user=a%20b&other=c");
  headers_.addCopy("authorization", "Bearer a");
  headers_.addCopy("x-not-in-key", "value");
  context_extensions_["ext"] = "value";
  (*metadata_context_.mutable_filter_metadata())["ns"]
      .mutable_fields()
      ->operator[]("k")
      .set_string_value("v");
  (*route_metadata_context_.mutable_filter_metadata())["route"]
      .mutable_fields()
      ->operator[]("k")
      .set_string_value("v");

  AuthCacheSessionPtr session = cache_->createSession();
  LookupResult result = lookup(*session);
  ASSERT_NE(result.request_to_send, nullptr);

  const auto& attributes = result.request_to_send->attributes();
  const auto& http = attributes.request().http();
  EXPECT_EQ(http.headers().size(), 4);
  EXPECT_EQ(http.headers().at("authorization"), "Bearer a");
  EXPECT_EQ(http.headers().at(":path"), "/foo?user=a%20b&other=c");
  EXPECT_FALSE(http.headers().contains("x-not-in-key"));
  EXPECT_FALSE(http.headers().contains("x-absent"));
  EXPECT_EQ(http.path(), "/foo?user=a%20b&other=c");
  EXPECT_EQ(http.method(), "GET");
  EXPECT_EQ(http.host(), "example.com");
  EXPECT_EQ(http.query(), "user=a%20b");
  EXPECT_EQ(attributes.context_extensions().at("ext"), "value");
  EXPECT_TRUE(attributes.metadata_context().filter_metadata().contains("ns"));
  EXPECT_TRUE(attributes.route_metadata_context().filter_metadata().contains("route"));
  EXPECT_FALSE(attributes.source().has_address());
  EXPECT_TRUE(attributes.source().certificate().empty());
}

TEST_F(LocalAuthCacheTest, HeadersAsBytes) {
  initializeFilterConfig("encode_raw_headers: true\n");
  initializeCache(HeaderCacheConfig);
  headers_.addCopy("authorization", "Bearer a");

  AuthCacheSessionPtr session = cache_->createSession();
  LookupResult result = lookup(*session);
  ASSERT_NE(result.request_to_send, nullptr);
  const auto& http = result.request_to_send->attributes().request().http();
  EXPECT_TRUE(http.headers().empty());
  ASSERT_EQ(http.header_map().headers_size(), 1);
  EXPECT_EQ(http.header_map().headers(0).key(), "authorization");
  EXPECT_EQ(http.header_map().headers(0).raw_value(), "Bearer a");
}

constexpr char MissRequestHeadersConfig[] = R"EOF(
ttl: 10s
max_entries: 100
key_headers: ["authorization"]
miss_request_headers:
- key: ":method"
  value: POST
- key: ":path"
  value: /authz
- key: X-Mode
  value: cache
)EOF";

TEST_F(LocalAuthCacheTest, MissRequestHeadersAreAdded) {
  initializeCache(MissRequestHeadersConfig);
  headers_.addCopy("authorization", "Bearer a");

  LookupResult miss = lookupAndInsert(makeResponse(CheckStatus::OK));
  ASSERT_NE(miss.request_to_send, nullptr);
  const auto& http = miss.request_to_send->attributes().request().http();
  EXPECT_EQ(http.headers().size(), 4);
  EXPECT_EQ(http.headers().at("authorization"), "Bearer a");
  EXPECT_EQ(http.headers().at(":method"), "POST");
  EXPECT_EQ(http.headers().at(":path"), "/authz");
  EXPECT_EQ(http.headers().at("x-mode"), "cache");
  EXPECT_EQ(http.method(), "POST");
  EXPECT_EQ(http.path(), "/authz");
  EXPECT_TRUE(http.host().empty());

  // The literal values are not part of the key: another path with the same token is a hit.
  headers_.setPath("/other");
  EXPECT_TRUE(isHit());
}

TEST_F(LocalAuthCacheTest, MissRequestHeadersAsBytes) {
  initializeFilterConfig("encode_raw_headers: true\n");
  initializeCache(MissRequestHeadersConfig);
  headers_.addCopy("authorization", "Bearer a");

  AuthCacheSessionPtr session = cache_->createSession();
  LookupResult result = lookup(*session);
  ASSERT_NE(result.request_to_send, nullptr);
  const auto& http = result.request_to_send->attributes().request().http();
  EXPECT_TRUE(http.headers().empty());
  ASSERT_EQ(http.header_map().headers_size(), 4);
  EXPECT_EQ(http.header_map().headers(1).key(), ":method");
  EXPECT_EQ(http.header_map().headers(1).raw_value(), "POST");
  EXPECT_EQ(http.header_map().headers(3).key(), "x-mode");
  EXPECT_EQ(http.header_map().headers(3).raw_value(), "cache");
  EXPECT_EQ(http.method(), "POST");
}

TEST_F(LocalAuthCacheTest, MissRequestHeadersNotAddedOnBypass) {
  initializeCache(MissRequestHeadersConfig);

  AuthCacheSessionPtr session = cache_->createSession();
  LookupResult result = lookup(*session);
  EXPECT_EQ(result.request_to_send, nullptr);
  EXPECT_EQ(result.cached_response, nullptr);
  EXPECT_EQ(counter("bypass"), 1);
}

TEST_F(LocalAuthCacheTest, MultipleHeaderValuesAreJoined) {
  initializeCache(HeaderCacheConfig);
  headers_.addCopy("authorization", "a");
  headers_.addCopy("authorization", "b");

  AuthCacheSessionPtr session = cache_->createSession();
  LookupResult result = lookup(*session);
  ASSERT_NE(result.request_to_send, nullptr);
  EXPECT_EQ(result.request_to_send->attributes().request().http().headers().at("authorization"),
            "a,b");
}

TEST_F(LocalAuthCacheTest, BypassWithoutKeyValue) {
  initializeCache(HeaderCacheConfig);

  // Absent.
  LookupResult result = lookupAndInsert(makeResponse(CheckStatus::OK));
  EXPECT_EQ(result.cached_response, nullptr);
  EXPECT_EQ(result.request_to_send, nullptr);

  // Present but empty.
  headers_.addCopy("authorization", "");
  result = lookupAndInsert(makeResponse(CheckStatus::OK));
  EXPECT_EQ(result.cached_response, nullptr);
  EXPECT_EQ(result.request_to_send, nullptr);

  EXPECT_EQ(counter("bypass"), 2);
  EXPECT_EQ(counter("miss"), 0);
  EXPECT_EQ(cache_->storeForTest().sizeForTest(), 0);
}

TEST_F(LocalAuthCacheTest, BypassWithEmptyQueryParam) {
  initializeCache(R"EOF(
ttl: 10s
max_entries: 100
key_query_params: ["user"]
)EOF");
  headers_.setPath("/foo?user=");
  AuthCacheSessionPtr session = cache_->createSession();
  LookupResult result = lookup(*session);
  EXPECT_EQ(result.request_to_send, nullptr);
  EXPECT_EQ(counter("bypass"), 1);
}

TEST_F(LocalAuthCacheTest, DifferentKeyValuesDoNotShareDecisions) {
  initializeCache(R"EOF(
ttl: 10s
max_entries: 100
key_headers: ["x-a", "x-b"]
)EOF");
  headers_.addCopy("x-a", "ab");
  headers_.addCopy("x-b", "");
  lookupAndInsert(makeResponse(CheckStatus::OK));
  EXPECT_TRUE(isHit());

  // The same bytes split differently across the fields.
  headers_.setCopy(Envoy::Http::LowerCaseString("x-a"), "a");
  headers_.setCopy(Envoy::Http::LowerCaseString("x-b"), "b");
  EXPECT_FALSE(isHit());

  // An absent field differs from an empty one.
  headers_.setCopy(Envoy::Http::LowerCaseString("x-a"), "ab");
  headers_.remove(Envoy::Http::LowerCaseString("x-b"));
  EXPECT_FALSE(isHit());
}

TEST_F(LocalAuthCacheTest, QueryParamsAreKeyedRaw) {
  initializeCache(R"EOF(
ttl: 10s
max_entries: 100
key_query_params: ["user", "role"]
)EOF");
  headers_.setPath("/foo?user=a%20b&other=1");
  LookupResult result = lookupAndInsert(makeResponse(CheckStatus::OK));
  ASSERT_NE(result.request_to_send, nullptr);
  EXPECT_EQ(result.request_to_send->attributes().request().http().query(), "user=a%20b");

  // Parameters not in the key are ignored, and names are matched decoded.
  headers_.setPath("/bar?other=2&us%65r=a%20b");
  EXPECT_TRUE(isHit());

  // Values are not decoded: an upstream may decode these encodings differently.
  for (const std::string path : {"/foo?user=a+b", "/foo?user=a%2Bb", "/foo?user=%61%20b"}) {
    headers_.setPath(path);
    EXPECT_FALSE(isHit()) << path;
  }

  // An absent parameter differs from an empty one.
  headers_.setPath("/foo?user=a%20b&role=");
  EXPECT_FALSE(isHit());

  // A parameter without a value is present and empty.
  headers_.setPath("/foo?user=a%20b&role");
  lookupAndInsert(makeResponse(CheckStatus::OK));
  headers_.setPath("/foo?user=a%20b&role=");
  EXPECT_TRUE(isHit());
}

// The upstream may use any of the values of a repeated parameter, so the cache can't tell which
// one the decision must be made for.
TEST_F(LocalAuthCacheTest, RepeatedQueryParamBypasses) {
  initializeCache(R"EOF(
ttl: 10s
max_entries: 100
key_headers: ["authorization"]
key_query_params: ["tenant"]
)EOF");
  headers_.addCopy("authorization", "Bearer a");
  for (const std::string path :
       {"/foo?tenant=a&tenant=b", "/foo?tenant=a&tenant=a", "/foo?tenant=a&t%65nant=b"}) {
    headers_.setPath(path);
    AuthCacheSessionPtr session = cache_->createSession();
    LookupResult result = lookup(*session);
    EXPECT_EQ(result.request_to_send, nullptr) << path;
    EXPECT_EQ(result.cached_response, nullptr) << path;
  }
  EXPECT_EQ(counter("bypass"), 3);
  EXPECT_EQ(counter("miss"), 0);
}

// The HTTP authorization client takes the request line from :path, so the query parameters of the
// key are sent there too.
TEST_F(LocalAuthCacheTest, QueryParamsAreSentInPath) {
  initializeCache(R"EOF(
ttl: 10s
max_entries: 100
key_query_params: ["user"]
)EOF");
  headers_.setPath("/foo?user=a%20b&other=1");
  AuthCacheSessionPtr session = cache_->createSession();
  LookupResult result = lookup(*session);
  ASSERT_NE(result.request_to_send, nullptr);
  const auto& http = result.request_to_send->attributes().request().http();
  EXPECT_EQ(http.path(), "/?user=a%20b");
  EXPECT_EQ(http.headers().at(":path"), "/?user=a%20b");
  EXPECT_EQ(http.query(), "user=a%20b");
}

TEST_F(LocalAuthCacheTest, QueryParamsAreAppendedToMissRequestPath) {
  for (const auto& [miss_path, expected] : std::vector<std::pair<std::string, std::string>>{
           {"/authz", "/authz?user=a"}, {"/authz?mode=x", "/authz?mode=x&user=a"}}) {
    initializeCache(absl::StrCat(R"EOF(
ttl: 10s
max_entries: 100
key_query_params: ["user"]
miss_request_headers:
- key: ":path"
  value: ")EOF",
                                 miss_path, "\"\n"));
    headers_.setPath("/foo?user=a");
    AuthCacheSessionPtr session = cache_->createSession();
    LookupResult result = lookup(*session);
    ASSERT_NE(result.request_to_send, nullptr);
    const auto& http = result.request_to_send->attributes().request().http();
    EXPECT_EQ(http.path(), expected);
    EXPECT_EQ(http.headers().at(":path"), expected);
  }
}

TEST_F(LocalAuthCacheTest, QueryParamsNotAddedWhenPathIsKey) {
  initializeCache(R"EOF(
ttl: 10s
max_entries: 100
key_headers: [":path"]
key_query_params: ["user"]
)EOF");
  headers_.setPath("/foo?user=a");
  AuthCacheSessionPtr session = cache_->createSession();
  LookupResult result = lookup(*session);
  ASSERT_NE(result.request_to_send, nullptr);
  EXPECT_EQ(result.request_to_send->attributes().request().http().path(), "/foo?user=a");
}

TEST_F(LocalAuthCacheTest, QueryParamsAreSentInPathAsBytes) {
  initializeFilterConfig("encode_raw_headers: true\n");
  for (const std::string& miss_headers :
       {std::string(), std::string("miss_request_headers:\n- key: \":path\"\n  value: /authz\n")}) {
    initializeCache(
        absl::StrCat("ttl: 10s\nmax_entries: 100\nkey_query_params: [\"user\"]\n", miss_headers));
    headers_.setPath("/foo?user=a");
    AuthCacheSessionPtr session = cache_->createSession();
    LookupResult result = lookup(*session);
    ASSERT_NE(result.request_to_send, nullptr);
    const auto& http = result.request_to_send->attributes().request().http();
    const std::string expected = miss_headers.empty() ? "/?user=a" : "/authz?user=a";
    EXPECT_TRUE(http.headers().empty());
    ASSERT_EQ(http.header_map().headers_size(), 1);
    EXPECT_EQ(http.header_map().headers(0).key(), ":path");
    EXPECT_EQ(http.header_map().headers(0).raw_value(), expected);
    EXPECT_EQ(http.path(), expected);
  }
}

// String fields of the check request must be valid UTF-8, as in the check request the filter
// builds.
TEST_F(LocalAuthCacheTest, InvalidUtf8KeyHeaderIsSanitized) {
  const std::string raw = "Bearer \xff";
  for (const bool as_bytes : {false, true}) {
    initializeFilterConfig(as_bytes ? "encode_raw_headers: true\n" : "");
    initializeCache(HeaderCacheConfig);
    headers_.setCopy(Envoy::Http::LowerCaseString("authorization"), raw);
    AuthCacheSessionPtr session = cache_->createSession();
    LookupResult result = lookup(*session);
    ASSERT_NE(result.request_to_send, nullptr);
    const auto& http = result.request_to_send->attributes().request().http();
    if (as_bytes) {
      // Bytes fields carry the value as is.
      EXPECT_EQ(http.header_map().headers(0).raw_value(), raw);
    } else {
      EXPECT_EQ(http.headers().at("authorization"), MessageUtil::sanitizeUtf8String(raw));
      EXPECT_NE(http.headers().at("authorization"), raw);
    }
  }
}

// The query parameters of the key are sent in string fields, so they are sanitized too. The key
// keeps the raw value, so values that sanitize to the same string don't share a decision.
TEST_F(LocalAuthCacheTest, InvalidUtf8KeyQueryParamIsSanitized) {
  const std::string sanitized = MessageUtil::sanitizeUtf8String("a\xff");
  for (const bool as_bytes : {false, true}) {
    initializeFilterConfig(as_bytes ? "encode_raw_headers: true\n" : "");
    initializeCache("ttl: 10s\nmax_entries: 100\nkey_query_params: [\"user\"]\n");
    headers_.setPath("/foo?user=a\xff");
    LookupResult result = lookupAndInsert(makeResponse(CheckStatus::OK));
    ASSERT_NE(result.request_to_send, nullptr);
    const auto& http = result.request_to_send->attributes().request().http();
    EXPECT_EQ(http.query(), absl::StrCat("user=", sanitized));
    EXPECT_EQ(http.path(), absl::StrCat("/?user=", sanitized));
    if (as_bytes) {
      EXPECT_EQ(http.header_map().headers(0).raw_value(), http.path());
    } else {
      EXPECT_EQ(http.headers().at(":path"), http.path());
    }
    EXPECT_NE(http.query(), "user=a\xff");
    EXPECT_TRUE(isHit());

    headers_.setPath("/foo?user=a\xfe");
    EXPECT_FALSE(isHit());
  }
}

// As in the check request the filter builds, a key header the header matchers keep out is not
// sent, but it stays part of the key.
TEST_F(LocalAuthCacheTest, HeaderMatchersApplyToKeyHeaders) {
  initializeFilterConfig(R"EOF(
allowed_headers:
  patterns:
  - exact: authorization
  - exact: x-allowed
  - exact: x-disallowed
  - exact: ":path"
disallowed_headers:
  patterns:
  - exact: x-disallowed
  - exact: ":path"
)EOF");
  initializeCache(R"EOF(
ttl: 10s
max_entries: 100
key_headers: ["authorization", "x-allowed", "x-disallowed", "x-not-allowed", ":path"]
miss_request_headers:
- key: x-literal
  value: "1"
)EOF");
  headers_.addCopy("authorization", "Bearer a");
  headers_.addCopy("x-allowed", "a");
  headers_.addCopy("x-disallowed", "secret");
  headers_.addCopy("x-not-allowed", "b");
  LookupResult result = lookupAndInsert(makeResponse(CheckStatus::OK));
  ASSERT_NE(result.request_to_send, nullptr);
  const auto& http = result.request_to_send->attributes().request().http();
  EXPECT_EQ(http.headers().size(), 3);
  EXPECT_EQ(http.headers().at("authorization"), "Bearer a");
  EXPECT_EQ(http.headers().at("x-allowed"), "a");
  // Literal values are not request data, like the headers_to_add of the clients.
  EXPECT_EQ(http.headers().at("x-literal"), "1");
  // The field of a pseudo-header is set even when the header is kept out.
  EXPECT_EQ(http.path(), "/foo");

  headers_.setCopy(Envoy::Http::LowerCaseString("x-disallowed"), "other");
  EXPECT_FALSE(isHit());
  headers_.setCopy(Envoy::Http::LowerCaseString("x-disallowed"), "secret");
  headers_.setCopy(Envoy::Http::LowerCaseString("x-not-allowed"), "other");
  EXPECT_FALSE(isHit());
}

// As in the check request the filter builds, a client x-envoy-auth-partial-body is never sent, in
// either header encoding. It stays part of the key.
TEST_F(LocalAuthCacheTest, PartialBodyKeyHeaderIsNotSent) {
  for (const bool as_bytes : {false, true}) {
    initializeFilterConfig(as_bytes ? "encode_raw_headers: true\n" : "");
    initializeCache(R"EOF(
ttl: 10s
max_entries: 100
key_headers: ["authorization", "x-envoy-auth-partial-body"]
)EOF");
    headers_.setCopy(Envoy::Http::LowerCaseString("authorization"), "Bearer a");
    headers_.setCopy(Envoy::Http::LowerCaseString("x-envoy-auth-partial-body"), "true");
    LookupResult result = lookupAndInsert(makeResponse(CheckStatus::OK));
    ASSERT_NE(result.request_to_send, nullptr);
    const auto& http = result.request_to_send->attributes().request().http();
    if (as_bytes) {
      EXPECT_TRUE(http.headers().empty());
      ASSERT_EQ(http.header_map().headers_size(), 1);
      EXPECT_EQ(http.header_map().headers(0).key(), "authorization");
    } else {
      EXPECT_TRUE(http.header_map().headers().empty());
      ASSERT_EQ(http.headers().size(), 1);
      EXPECT_EQ(http.headers().at("authorization"), "Bearer a");
    }
    EXPECT_TRUE(isHit());

    headers_.setCopy(Envoy::Http::LowerCaseString("x-envoy-auth-partial-body"), "false");
    EXPECT_FALSE(isHit());
  }
}

TEST_F(LocalAuthCacheTest, SchemeKeyHeaderSetsSchemeField) {
  initializeCache(R"EOF(
ttl: 10s
max_entries: 100
key_headers: ["authorization", ":scheme"]
)EOF");
  headers_.addCopy("authorization", "Bearer a");
  headers_.setScheme("https");
  AuthCacheSessionPtr session = cache_->createSession();
  LookupResult result = lookup(*session);
  ASSERT_NE(result.request_to_send, nullptr);
  const auto& http = result.request_to_send->attributes().request().http();
  EXPECT_EQ(http.scheme(), "https");
  EXPECT_EQ(http.headers().at(":scheme"), "https");
}

// Envoy stores the Host header as :authority, so host is the same key header.
TEST_F(LocalAuthCacheTest, HostIsAuthority) {
  initializeCache(R"EOF(
ttl: 10s
max_entries: 100
key_headers: ["authorization", "Host"]
)EOF");
  headers_.addCopy("authorization", "Bearer a");
  LookupResult result = lookupAndInsert(makeResponse(CheckStatus::OK));
  ASSERT_NE(result.request_to_send, nullptr);
  const auto& http = result.request_to_send->attributes().request().http();
  EXPECT_EQ(http.host(), "example.com");
  EXPECT_EQ(http.headers().at(":authority"), "example.com");
  EXPECT_EQ(http.headers().count("host"), 0);

  headers_.setHost("other.example.com");
  EXPECT_FALSE(isHit());
}

TEST_F(LocalAuthCacheTest, HostMissRequestHeaderIsAuthority) {
  initializeCache(R"EOF(
ttl: 10s
max_entries: 100
key_headers: ["authorization"]
miss_request_headers:
- key: host
  value: auth.example
)EOF");
  headers_.addCopy("authorization", "Bearer a");
  AuthCacheSessionPtr session = cache_->createSession();
  LookupResult result = lookup(*session);
  ASSERT_NE(result.request_to_send, nullptr);
  const auto& http = result.request_to_send->attributes().request().http();
  EXPECT_EQ(http.host(), "auth.example");
  EXPECT_EQ(http.headers().at(":authority"), "auth.example");
  EXPECT_EQ(http.headers().count("host"), 0);
}

TEST_F(LocalAuthCacheTest, ContextExtensionsAndMetadataArePartOfTheKey) {
  initializeCache(HeaderCacheConfig);
  headers_.addCopy("authorization", "Bearer a");
  context_extensions_["a"] = "1";
  context_extensions_["b"] = "2";
  lookupAndInsert(makeResponse(CheckStatus::OK));
  EXPECT_TRUE(isHit());

  context_extensions_["b"] = "3";
  EXPECT_FALSE(isHit());
  context_extensions_["b"] = "2";

  (*metadata_context_.mutable_filter_metadata())["ns"];
  EXPECT_FALSE(isHit());
  metadata_context_.Clear();

  (*route_metadata_context_.mutable_filter_metadata())["ns"];
  EXPECT_FALSE(isHit());
  route_metadata_context_.Clear();

  EXPECT_TRUE(isHit());
}

TEST_F(LocalAuthCacheTest, PeerCertificateIsPartOfTheKey) {
  initializeFilterConfig("include_peer_certificate: true\n");
  initializeCache(HeaderCacheConfig);
  headers_.addCopy("authorization", "Bearer a");

  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  const std::string digest_a = "digest-a";
  const std::string digest_b = "digest-b";
  const std::string pem = "pem";
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  ON_CALL(*ssl, sha256PeerCertificateDigest()).WillByDefault(ReturnRef(digest_a));
  ON_CALL(*ssl, urlEncodedPemEncodedPeerCertificate()).WillByDefault(ReturnRef(pem));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));

  LookupResult result = lookupAndInsert(makeResponse(CheckStatus::OK));
  ASSERT_NE(result.request_to_send, nullptr);
  EXPECT_EQ(result.request_to_send->attributes().source().certificate(), pem);
  EXPECT_TRUE(isHit());

  ON_CALL(*ssl, sha256PeerCertificateDigest()).WillByDefault(ReturnRef(digest_b));
  EXPECT_FALSE(isHit());

  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(false));
  EXPECT_FALSE(isHit());

  ON_CALL(connection_, ssl()).WillByDefault(Return(nullptr));
  EXPECT_FALSE(isHit());

  ON_CALL(callbacks_, connection()).WillByDefault(Return(OptRef<const Network::Connection>{}));
  EXPECT_FALSE(isHit());
}

TEST_F(LocalAuthCacheTest, PeerCertificateIgnoredWhenNotIncluded) {
  initializeCache(HeaderCacheConfig);
  headers_.addCopy("authorization", "Bearer a");

  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).Times(0);

  LookupResult result = lookupAndInsert(makeResponse(CheckStatus::OK));
  ASSERT_NE(result.request_to_send, nullptr);
  EXPECT_TRUE(result.request_to_send->attributes().source().certificate().empty());
}

TEST_F(LocalAuthCacheTest, CacheDecisions) {
  const struct {
    std::string mode;
    bool cache_allow;
    bool cache_deny;
  } cases[] = {
      {"ALLOW_AND_DENY", true, true},
      {"ALLOW_ONLY", true, false},
      {"DENY_ONLY", false, true},
  };
  for (const auto& test_case : cases) {
    SCOPED_TRACE(test_case.mode);
    initializeCache(absl::StrCat(HeaderCacheConfig, "cache_decisions: ", test_case.mode, "\n"));

    headers_.setCopy(Envoy::Http::LowerCaseString("authorization"), "allowed");
    lookupAndInsert(makeResponse(CheckStatus::OK));
    EXPECT_EQ(isHit(), test_case.cache_allow);

    headers_.setCopy(Envoy::Http::LowerCaseString("authorization"), "denied");
    lookupAndInsert(makeResponse(CheckStatus::Denied));
    EXPECT_EQ(isHit(), test_case.cache_deny);

    headers_.setCopy(Envoy::Http::LowerCaseString("authorization"), "error");
    lookupAndInsert(makeResponse(CheckStatus::Error));
    EXPECT_FALSE(isHit());
  }
}

TEST_F(LocalAuthCacheTest, InsertWithoutMissIsIgnored) {
  initializeCache(HeaderCacheConfig);
  headers_.addCopy("authorization", "Bearer a");

  // No lookup.
  cache_->createSession()->insert(makeResponse(CheckStatus::OK), nullptr);

  // Null response.
  AuthCacheSessionPtr session = cache_->createSession();
  ASSERT_NE(lookup(*session).request_to_send, nullptr);
  session->insert(nullptr, nullptr);
  EXPECT_EQ(cache_->storeForTest().sizeForTest(), 0);

  // A second insert in the same session.
  session->insert(makeResponse(CheckStatus::OK), nullptr);
  session->insert(makeResponse(CheckStatus::Denied), nullptr);
  EXPECT_EQ(counter("insert"), 1);
  AuthCacheSessionPtr hit_session = cache_->createSession();
  EXPECT_EQ(lookup(*hit_session).cached_response->status, CheckStatus::OK);
}

TEST_F(LocalAuthCacheTest, ConcurrentMissesReplaceTheEntry) {
  initializeCache(HeaderCacheConfig);
  headers_.addCopy("authorization", "Bearer a");

  AuthCacheSessionPtr first = cache_->createSession();
  AuthCacheSessionPtr second = cache_->createSession();
  ASSERT_NE(lookup(*first).request_to_send, nullptr);
  ASSERT_NE(lookup(*second).request_to_send, nullptr);
  first->insert(makeResponse(CheckStatus::OK), nullptr);
  second->insert(makeResponse(CheckStatus::Denied), nullptr);

  EXPECT_EQ(cache_->storeForTest().sizeForTest(), 1);
  AuthCacheSessionPtr session = cache_->createSession();
  EXPECT_EQ(lookup(*session).cached_response->status, CheckStatus::Denied);
}

TEST_F(LocalAuthCacheTest, Expiry) {
  initializeCache(HeaderCacheConfig);
  headers_.addCopy("authorization", "Bearer a");
  lookupAndInsert(makeResponse(CheckStatus::OK));

  time_system_.advanceTimeWait(std::chrono::milliseconds(9999));
  EXPECT_TRUE(isHit());
  time_system_.advanceTimeWait(std::chrono::milliseconds(1));
  EXPECT_FALSE(isHit());
  EXPECT_EQ(counter("expired"), 1);
  // The miss above did not insert anything, so the expired entry was removed.
  EXPECT_EQ(cache_->storeForTest().sizeForTest(), 0);
}

TEST_F(LocalAuthCacheTest, ReinsertRefreshesExpiry) {
  initializeCache(HeaderCacheConfig);
  headers_.addCopy("authorization", "Bearer a");
  lookupAndInsert(makeResponse(CheckStatus::OK));

  time_system_.advanceTimeWait(std::chrono::seconds(10));
  lookupAndInsert(makeResponse(CheckStatus::OK));
  time_system_.advanceTimeWait(std::chrono::seconds(5));
  EXPECT_TRUE(isHit());
}

TEST_F(LocalAuthCacheTest, ReplacingAnEntryRefreshesExpiry) {
  initializeCache(HeaderCacheConfig);
  headers_.addCopy("authorization", "Bearer a");
  lookupAndInsert(makeResponse(CheckStatus::OK));

  // Two concurrent misses: the second insert replaces the entry stored by the first one.
  AuthCacheSessionPtr first = cache_->createSession();
  AuthCacheSessionPtr second = cache_->createSession();
  time_system_.advanceTimeWait(std::chrono::seconds(10));
  ASSERT_NE(lookup(*first).request_to_send, nullptr);
  ASSERT_NE(lookup(*second).request_to_send, nullptr);
  first->insert(makeResponse(CheckStatus::OK), nullptr);
  time_system_.advanceTimeWait(std::chrono::seconds(5));
  second->insert(makeResponse(CheckStatus::Denied), nullptr);

  time_system_.advanceTimeWait(std::chrono::seconds(9));
  AuthCacheSessionPtr session = cache_->createSession();
  const LookupResult result = lookup(*session);
  ASSERT_NE(result.cached_response, nullptr);
  EXPECT_EQ(result.cached_response->status, CheckStatus::Denied);
  EXPECT_EQ(cache_->storeForTest().sizeForTest(), 1);
}

TEST_F(LocalAuthCacheTest, LruEviction) {
  initializeCache(R"EOF(
ttl: 10s
max_entries: 2
num_shards: 1
key_headers: ["authorization"]
)EOF");
  const auto set_key = [this](const std::string& value) {
    headers_.setCopy(Envoy::Http::LowerCaseString("authorization"), value);
  };

  set_key("a");
  lookupAndInsert(makeResponse(CheckStatus::OK));
  set_key("b");
  lookupAndInsert(makeResponse(CheckStatus::OK));
  // Use "a" so that "b" is the least recently used.
  set_key("a");
  EXPECT_TRUE(isHit());
  set_key("c");
  lookupAndInsert(makeResponse(CheckStatus::OK));

  EXPECT_EQ(counter("evicted"), 1);
  EXPECT_EQ(cache_->storeForTest().sizeForTest(), 2);
  set_key("a");
  EXPECT_TRUE(isHit());
  set_key("c");
  EXPECT_TRUE(isHit());
  set_key("b");
  EXPECT_FALSE(isHit());
}

TEST_F(LocalAuthCacheTest, ShardsNeverExceedMaxEntries) {
  initializeCache(R"EOF(
ttl: 10s
max_entries: 3
num_shards: 16
key_headers: ["authorization"]
)EOF");
  for (int i = 0; i < 50; ++i) {
    headers_.setCopy(Envoy::Http::LowerCaseString("authorization"), absl::StrCat("key-", i));
    lookupAndInsert(makeResponse(CheckStatus::OK));
  }
  EXPECT_LE(cache_->storeForTest().sizeForTest(), 3);
  EXPECT_EQ(counter("insert"), 50);
}

TEST_F(LocalAuthCacheTest, ConcurrentAccess) {
  initializeCache(R"EOF(
ttl: 10s
max_entries: 64
num_shards: 4
key_headers: ["authorization"]
)EOF");
  constexpr int Threads = 8;
  constexpr int Iterations = 500;
  std::vector<std::thread> threads;
  threads.reserve(Threads);
  for (int t = 0; t < Threads; ++t) {
    threads.emplace_back([this, t]() {
      Envoy::Http::TestRequestHeaderMapImpl headers{{":path", "/"}};
      for (int i = 0; i < Iterations; ++i) {
        headers.setCopy(Envoy::Http::LowerCaseString("authorization"),
                        absl::StrCat("key-", (i * Threads + t) % 128));
        const RequestAttributes attributes{headers, context_extensions_, metadata_context_,
                                           route_metadata_context_};
        AuthCacheSessionPtr session = cache_->createSession();
        LookupResult result = session->lookup(attributes, *filter_config_, callbacks_);
        if (result.request_to_send != nullptr) {
          session->insert(makeResponse(CheckStatus::OK), nullptr);
        }
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  EXPECT_EQ(counter("hit") + counter("miss"), Threads * Iterations);
  EXPECT_LE(cache_->storeForTest().sizeForTest(), 64);
}

class LocalAuthCacheFactoryTest : public testing::Test {
public:
  absl::StatusOr<HttpFilters::ExtAuthz::AuthCacheSharedPtr> create(const std::string& yaml) {
    LocalCacheProto proto_config;
    TestUtility::loadFromYaml(yaml, proto_config);
    auto* factory = Registry::FactoryRegistry<HttpFilters::ExtAuthz::AuthCacheFactory>::getFactory(
        "envoy.http.ext_authz.cache.local");
    EXPECT_NE(factory, nullptr);
    return factory->createAuthCache(proto_config, "cache.", *stats_store_.rootScope(), context_);
  }

  Stats::IsolatedStoreImpl stats_store_;
  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
};

TEST_F(LocalAuthCacheFactoryTest, Valid) {
  auto cache = create(HeaderCacheConfig);
  ASSERT_OK(cache);
  EXPECT_NE(*cache, nullptr);
  EXPECT_NE((*cache)->createSession(), nullptr);
}

TEST_F(LocalAuthCacheFactoryTest, RequiresKeyField) {
  auto cache = create(R"EOF(
ttl: 10s
max_entries: 100
)EOF");
  EXPECT_THAT(cache.status(), StatusHelpers::HasStatus(absl::StatusCode::kInvalidArgument,
                                                       testing::HasSubstr("key_headers")));
}

TEST_F(LocalAuthCacheFactoryTest, AcceptsMissRequestHeaders) {
  auto cache = create(absl::StrCat(MissRequestHeadersConfig, R"EOF(
- key: ":authority"
  value: auth.example
)EOF"));
  ASSERT_OK(cache);
}

TEST_F(LocalAuthCacheFactoryTest, RejectsMissRequestHeaderInKey) {
  auto cache = create(R"EOF(
ttl: 10s
max_entries: 100
key_headers: ["Authorization"]
miss_request_headers:
- key: authorization
  value: Bearer fixed
)EOF");
  EXPECT_THAT(cache.status(),
              StatusHelpers::HasStatus(absl::StatusCode::kInvalidArgument,
                                       testing::HasSubstr("can't set authorization")));
}

TEST_F(LocalAuthCacheFactoryTest, RejectsDuplicateMissRequestHeader) {
  auto cache = create(R"EOF(
ttl: 10s
max_entries: 100
key_headers: ["authorization"]
miss_request_headers:
- key: x-mode
  value: a
- key: X-Mode
  value: b
)EOF");
  EXPECT_THAT(cache.status(), StatusHelpers::HasStatus(absl::StatusCode::kInvalidArgument,
                                                       testing::HasSubstr("can't set x-mode")));
}

TEST_F(LocalAuthCacheFactoryTest, RejectsHostMissRequestHeaderWithAuthorityKey) {
  auto cache = create(R"EOF(
ttl: 10s
max_entries: 100
key_headers: [":authority"]
miss_request_headers:
- key: Host
  value: auth.example
)EOF");
  EXPECT_THAT(cache.status(), StatusHelpers::HasStatus(absl::StatusCode::kInvalidArgument,
                                                       testing::HasSubstr("can't set :authority")));
}

TEST_F(LocalAuthCacheFactoryTest, RejectsDuplicateKeyHeader) {
  for (const std::string key_headers : {"[x-a, X-A]", "[host, \":authority\"]"}) {
    auto cache = create(absl::StrCat("ttl: 10s\nmax_entries: 100\nkey_headers: ", key_headers));
    EXPECT_THAT(cache.status(), StatusHelpers::HasStatus(absl::StatusCode::kInvalidArgument,
                                                         testing::HasSubstr("more than once")))
        << key_headers;
  }
}

TEST_F(LocalAuthCacheFactoryTest, RejectsUnsupportedMissRequestPseudoHeader) {
  auto cache = create(R"EOF(
ttl: 10s
max_entries: 100
key_headers: ["authorization"]
miss_request_headers:
- key: ":scheme"
  value: https
)EOF");
  EXPECT_THAT(cache.status(),
              StatusHelpers::HasStatus(absl::StatusCode::kInvalidArgument,
                                       testing::HasSubstr("only pseudo-headers allowed")));
}

TEST_F(LocalAuthCacheFactoryTest, ValidatesConfig) {
  auto cache = create(R"EOF(
max_entries: 100
key_headers: ["authorization"]
)EOF");
  EXPECT_THAT(cache.status(), StatusHelpers::HasStatus(absl::StatusCode::kInvalidArgument,
                                                       testing::HasSubstr("Ttl")));
}

TEST_F(LocalAuthCacheFactoryTest, RejectsInvalidKeyHeaderName) {
  for (const std::string name : {"x-key\\n", "x-key\\r"}) {
    SCOPED_TRACE(name);
    auto cache = create(absl::StrCat(R"EOF(
ttl: 10s
max_entries: 100
key_headers: [")EOF",
                                     name, "\"]"));
    EXPECT_THAT(cache.status(), StatusHelpers::HasStatus(absl::StatusCode::kInvalidArgument,
                                                         testing::HasSubstr("KeyHeaders")));
  }
}

TEST_F(LocalAuthCacheFactoryTest, EmptyProto) {
  auto* factory = Registry::FactoryRegistry<HttpFilters::ExtAuthz::AuthCacheFactory>::getFactory(
      "envoy.http.ext_authz.cache.local");
  ASSERT_NE(factory, nullptr);
  EXPECT_NE(dynamic_cast<LocalCacheProto*>(factory->createEmptyConfigProto().get()), nullptr);
}

} // namespace
} // namespace LocalCache
} // namespace ExtAuthz
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
