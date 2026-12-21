// Note: this should be run with --compilation_mode=opt, and would benefit from a
// quiescent system with disabled cstate power management.

#include <string>
#include <vector>

#include "envoy/extensions/filters/http/ext_authz/v3/ext_authz.pb.h"
#include "envoy/service/auth/v3/external_auth.pb.h"

#include "source/common/common/assert.h"
#include "source/common/http/header_map_impl.h"
#include "source/extensions/filters/common/ext_authz/check_request_utils.h"
#include "source/extensions/filters/common/ext_authz/ext_authz_http_impl.h"

#include "test/mocks/http/mocks.h"
#include "test/mocks/server/server_factory_context.h"

#include "absl/strings/str_cat.h"
#include "benchmark/benchmark.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace ExtAuthz {
namespace {

// The headers of a typical request from a browser or an API client.
std::vector<std::pair<std::string, std::string>> requestHeaders() {
  return {{":method", "GET"},
          {":path", "/api/2.0/resources/list?limit=100"},
          {":authority", "service.example.com"},
          {":scheme", "https"},
          {"user-agent", "Mozilla/5.0 (X11; Linux x86_64) Gecko/20100101"},
          {"accept", "application/json, text/plain"},
          {"accept-encoding", "gzip, deflate, br"},
          {"accept-language", "en-US,en;q=0.9"},
          {"authorization", "Bearer abcdefghijklmnopqrstuvwxyz0123456789"},
          {"content-type", "application/json"},
          {"cookie", "session=0123456789abcdef; theme=dark"},
          {"referer", "https://service.example.com/home"},
          {"origin", "https://service.example.com"},
          {"sec-fetch-dest", "empty"},
          {"sec-fetch-mode", "cors"},
          {"sec-fetch-site", "same-origin"},
          {"x-forwarded-for", "192.0.2.1"},
          {"x-forwarded-proto", "https"},
          {"x-request-id", "4b3c7f2e-8a51-4f0e-9d6c-1e2a3b4c5d6e"},
          {"x-example-tenant-id", "1234567890"}};
}

// An allow list of 36 header names.
std::vector<std::string> allowedRequestHeaderNames() {
  std::vector<std::string> names{"authorization", "cookie", "referer", "sec-fetch-dest",
                                 "x-forwarded-client-cert"};
  for (int i = 0; i < 30; ++i) {
    names.push_back(absl::StrCat("x-example-request-attribute-", i));
  }
  names.push_back("x-example-tenant-id");
  return names;
}

// The headers of an authorization response that sets 15 headers for the upstream request.
std::vector<std::pair<std::string, std::string>> authzResponseHeaders() {
  std::vector<std::pair<std::string, std::string>> headers{
      {":status", "200"},
      {"content-length", "0"},
      {"content-type", "text/plain"},
      {"date", "Mon, 21 Dec 2026 00:00:00 GMT"},
      {"server", "authz"}};
  for (int i = 0; i < 15; ++i) {
    headers.emplace_back(absl::StrCat("x-example-routing-decision-", i), "value");
  }
  return headers;
}

// The 34 names an authorization response may pass to the upstream request.
std::vector<std::string> allowedUpstreamHeaderNames() {
  std::vector<std::string> names;
  for (int i = 0; i < 34; ++i) {
    names.push_back(absl::StrCat("x-example-routing-decision-", i));
  }
  return names;
}

void addExactPatterns(envoy::type::matcher::v3::ListStringMatcher& list,
                      const std::vector<std::string>& names, bool ignore_case) {
  for (const auto& name : names) {
    auto* pattern = list.add_patterns();
    pattern->set_exact(name);
    pattern->set_ignore_case(ignore_case);
  }
}

void addPrefixPatterns(envoy::type::matcher::v3::ListStringMatcher& list,
                       const std::vector<std::string>& names) {
  for (const auto& name : names) {
    list.add_patterns()->set_prefix(name);
  }
}

// Builds the check request for the request headers, as the HTTP filter does for each request, and
// fails unless the allow list keeps exactly expected_headers of them.
void createHttpCheck(benchmark::State& state,
                     const envoy::type::matcher::v3::ListStringMatcher& allowed_headers,
                     int expected_headers) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks;
  const MatcherSharedPtr allowed_headers_matcher =
      CheckRequestUtils::toRequestMatchers(allowed_headers, true, context);
  Http::RequestHeaderMapPtr headers = Http::RequestHeaderMapImpl::create();
  for (const auto& [key, value] : requestHeaders()) {
    headers->addCopy(Http::LowerCaseString(key), value);
  }
  const Protobuf::Map<std::string, std::string> labels;
  const auto check = [&](envoy::service::auth::v3::CheckRequest& request) {
    CheckRequestUtils::createHttpCheck(&callbacks, *headers, {}, {}, {}, request,
                                       /*max_request_bytes=*/0, /*pack_as_bytes=*/false,
                                       /*encode_raw_headers=*/false,
                                       /*include_peer_certificate=*/false,
                                       /*include_tls_session=*/false, labels,
                                       allowed_headers_matcher, nullptr);
  };

  // A benchmark test passes on SkipWithError, so a matcher that kept the wrong number of headers
  // must abort.
  envoy::service::auth::v3::CheckRequest first_request;
  check(first_request);
  const int kept = first_request.attributes().request().http().headers_size();
  RELEASE_ASSERT(kept == expected_headers,
                 absl::StrCat("kept ", kept, " headers, not ", expected_headers));

  for (auto _ : state) { // NOLINT(clang-analyzer-deadcode.DeadStores)
    envoy::service::auth::v3::CheckRequest request;
    check(request);
    benchmark::DoNotOptimize(request);
  }
}

// A request checked against an allow list of 36 names, case-insensitive when the argument is 1. It
// keeps the five request headers the list names and the three pseudo-headers the HTTP service
// always sends.
void bmCreateHttpCheckExactAllowlist(benchmark::State& state) {
  envoy::type::matcher::v3::ListStringMatcher allowed_headers;
  addExactPatterns(allowed_headers, allowedRequestHeaderNames(), state.range(0) != 0);
  createHttpCheck(state, allowed_headers, 8);
}
BENCHMARK(bmCreateHttpCheckExactAllowlist)->ArgName("ignore_case")->Arg(0)->Arg(1);

// A request checked against the four headers that the HTTP service always sends.
void bmCreateHttpCheckDefaultAllowlist(benchmark::State& state) {
  createHttpCheck(state, envoy::type::matcher::v3::ListStringMatcher(), 4);
}
BENCHMARK(bmCreateHttpCheckDefaultAllowlist);

// A request checked against an allow list of 36 prefixes, which stays a scan.
void bmCreateHttpCheckPrefixAllowlist(benchmark::State& state) {
  envoy::type::matcher::v3::ListStringMatcher allowed_headers;
  addPrefixPatterns(allowed_headers, allowedRequestHeaderNames());
  createHttpCheck(state, allowed_headers, 8);
}
BENCHMARK(bmCreateHttpCheckPrefixAllowlist);

// Matches the headers of an OK authorization response as the HTTP client does, against an
// allowed_upstream_headers and a dynamic_metadata_from_headers list of 34 names, case-insensitive
// when the argument is 1, with the other two lists empty.
void bmMatchAuthzResponseHeaders(benchmark::State& state) {
  const bool ignore_case = state.range(0) != 0;
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  envoy::extensions::filters::http::ext_authz::v3::ExtAuthz config;
  auto* authorization_response = config.mutable_http_service()->mutable_authorization_response();
  addExactPatterns(*authorization_response->mutable_allowed_upstream_headers(),
                   allowedUpstreamHeaderNames(), ignore_case);
  addExactPatterns(*authorization_response->mutable_dynamic_metadata_from_headers(),
                   allowedUpstreamHeaderNames(), ignore_case);
  const ClientConfig client_config(config, 250, "", context);
  Http::ResponseHeaderMapPtr headers = Http::ResponseHeaderMapImpl::create();
  for (const auto& [key, value] : authzResponseHeaders()) {
    headers->addCopy(Http::LowerCaseString(key), value);
  }
  const std::vector<const Matcher*> matchers{client_config.upstreamHeaderMatchers().get(),
                                             client_config.upstreamHeaderToAppendMatchers().get(),
                                             client_config.clientHeaderOnSuccessMatchers().get(),
                                             client_config.dynamicMetadataMatchers().get()};

  const auto match = [&]() {
    size_t matched = 0;
    headers->iterate([&](const Http::HeaderEntry& header) {
      for (const Matcher* matcher : matchers) {
        matched += matcher->matches(header.key().getStringView());
      }
      return Http::HeaderMap::Iterate::Continue;
    });
    return matched;
  };

  // A benchmark test passes on SkipWithError, so a matcher that matched the wrong number of headers
  // must abort. Each of the two lists matches the 15 routing decision headers.
  const size_t expected_matches = 30;
  const size_t first_matched = match();
  RELEASE_ASSERT(first_matched == expected_matches,
                 absl::StrCat("matched ", first_matched, " headers, not ", expected_matches));

  for (auto _ : state) { // NOLINT(clang-analyzer-deadcode.DeadStores)
    benchmark::DoNotOptimize(match());
  }
}
BENCHMARK(bmMatchAuthzResponseHeaders)->ArgName("ignore_case")->Arg(0)->Arg(1);

} // namespace
} // namespace ExtAuthz
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
