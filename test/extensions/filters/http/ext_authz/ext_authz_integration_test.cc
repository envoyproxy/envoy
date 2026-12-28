// Changing the default behavior of ext_authz is generally not allowed. While you may add tests, you
// generally should not change or remove existing tests.

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/listener/v3/listener_components.pb.h"
#include "envoy/extensions/common/matching/v3/extension_matcher.pb.h"
#include "envoy/extensions/filters/common/matcher/action/v3/skip_action.pb.h"
#include "envoy/extensions/filters/http/ext_authz/v3/ext_authz.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/extensions/matching/common_inputs/network/v3/network_inputs.pb.h"
#include "envoy/extensions/matching/input_matchers/metadata/v3/metadata.pb.h"
#include "envoy/service/auth/v3/external_auth.pb.h"

#include "source/common/common/macros.h"
#include "source/common/config/well_known_names.h"
#include "source/extensions/filters/common/ext_authz/ext_authz.h"
#include "source/extensions/filters/http/ext_authz/ext_authz.h"
#include "source/extensions/network/dns_resolver/getaddrinfo/getaddrinfo.h"
#include "source/server/config_validation/server.h"

#include "test/common/grpc/grpc_client_integration.h"
#include "test/extensions/filters/http/ext_authz/logging_test_filter.pb.h"
#include "test/integration/http_integration.h"
#include "test/integration/tagged_stats_test_util.h"
#include "test/mocks/server/options.h"
#include "test/test_common/file_system_for_test.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_format.h"
#include "gtest/gtest.h"

using test::integration::filters::LoggingTestFilterConfig;
using testing::AssertionResult;
using testing::Eq;
using testing::Ge;
using testing::Not;
using testing::TestWithParam;
using testing::ValuesIn;

namespace Envoy {

using Headers = std::vector<std::pair<const std::string, const std::string>>;

constexpr char ExtAuthzFilterName[] = "envoy.filters.http.ext_authz";

struct GrpcInitializeConfigOpts {
  bool filter_disabled_by_default = false;
  bool disable_with_metadata = false;
  bool failure_mode_allow = false;
  bool encode_raw_headers = false;
  bool read_raw_header_value = false;
  uint64_t timeout_ms = 300'000; // 5 minutes.
  bool validate_mutations = false;
  bool retry_5xx = false;
  uint32_t max_denied_response_body_bytes = 0;
  // In some tests a request is never sent. If a request is never sent, stats are not set. In those
  // tests, we need to be able to override this to false.
  std::optional<bool> expect_stats_override = std::nullopt;
  // In timeout tests we expect zero response bytes.
  bool stats_expect_response_bytes = true;
  bool enforce_response_header_limits = false;
  uint32_t status_on_error_code = 0;
  bool shadow_mode = false;
  // When set, the filter's stats carry it as an extra name segment and tag.
  std::string stat_prefix;
};

struct WaitForSuccessfulUpstreamResponseOpts {
  // Fields of type Headers must be set at initialization.
  const Headers headers_to_add;
  const Headers headers_to_append;
  const Headers headers_to_remove;
  const Http::TestRequestHeaderMapImpl new_headers_from_upstream = {};
  const Http::TestRequestHeaderMapImpl headers_to_append_multiple = {};
  bool failure_mode_allowed_header = false;
};

namespace {

void cleanupExtAuthzConnection(FakeHttpConnectionPtr& connection) {
  if (connection == nullptr) {
    return;
  }

  AssertionResult result = connection->close();
  RELEASE_ASSERT(result, result.message());
  result = connection->waitForDisconnect();
  RELEASE_ASSERT(result, result.message());
  // The disconnect notification can run inside another fake-upstream event callback. Wait for
  // that callback to unwind before destroying the connection wrapper it may still reference.
  result = connection->waitForDispatcherBarrier();
  RELEASE_ASSERT(result, result.message());
  connection.reset();
}

} // namespace

class ExtAuthzGrpcIntegrationTest
    : public Grpc::BaseGrpcClientIntegrationParamTest,
      public HttpIntegrationTest,
      public testing::TestWithParam<
          std::tuple<std::tuple<Network::Address::IpVersion, Grpc::ClientType>, bool, bool>> {

public:
  ExtAuthzGrpcIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, ExtAuthzGrpcIntegrationTest::ipVersion()) {}

  // The stat names, tag-extracted names and tags asserted below must be the same whether or not
  // the HTTP filters are created with the connection manager's prefixed scope, and whether tags
  // are derived with the explicit-tags logic or extracted from the flat names with the legacy
  // regexes. Exercise both modes of the two guards without doubling the test matrix: the v4 tests
  // run the server with the new behavior and the v6 tests with the legacy one.
  bool prefixedScope() const { return version_ != Network::Address::IpVersion::v6; }

  void initialize() override {
    config_helper_.addRuntimeOverride(
        "envoy.reloadable_features.use_stats_prefix_scope_for_http_filter",
        prefixedScope() ? "true" : "false");
    Stats::TestUtil::setExplicitStatsTags(config_helper_, prefixedScope());
    HttpIntegrationTest::initialize();
    Stats::TestUtil::verifyExplicitStatsTags(*test_server_, prefixedScope());
  }

  static std::string testParamsToString(
      const ::testing::TestParamInfo<
          std::tuple<std::tuple<Network::Address::IpVersion, Grpc::ClientType>, bool, bool>>& p) {
    return fmt::format(
        "{}_{}_{}_{}", TestUtility::ipVersionToString(std::get<0>(std::get<0>(p.param))),
        std::get<1>(std::get<0>(p.param)) == Grpc::ClientType::GoogleGrpc ? "GoogleGrpc"
                                                                          : "EnvoyGrpc",
        std::get<1>(p.param) ? "RawHeaders" : "LegacyHeaders",
        std::get<2>(p.param) ? "EmitFilterStateStats" : "DoNotEmitFilterStateStats");
  }

  // BaseGrpcClientIntegrationParamTest
  Network::Address::IpVersion ipVersion() const override {
    return std::get<0>(std::get<0>(GetParam()));
  }

  Grpc::ClientType clientType() const override { return std::get<1>(std::get<0>(GetParam())); }

  bool encodeRawHeaders() const { return std::get<1>(GetParam()); }

  bool emitFilterStateStats() const { return std::get<2>(GetParam()); }

  void createUpstreams() override {
    HttpIntegrationTest::createUpstreams();
    addFakeUpstream(Http::CodecType::HTTP2);
  }

  void initializeConfig(GrpcInitializeConfigOpts opts = {}) {
    config_helper_.addConfigModifier([this,
                                      opts](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
      ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      ext_authz_cluster->set_name("ext_authz_cluster");
      ConfigHelper::setHttp2(*ext_authz_cluster);

      TestUtility::loadFromYaml(base_filter_config_, proto_config_);
      if (!opts.stat_prefix.empty()) {
        proto_config_.set_stat_prefix(opts.stat_prefix);
      }
      setGrpcService(*proto_config_.mutable_grpc_service(), "ext_authz_cluster",
                     fake_upstreams_.back()->localAddress());

      // Override timeout if needed.
      *proto_config_.mutable_grpc_service()->mutable_timeout() =
          Protobuf::util::TimeUtil::MillisecondsToDuration(opts.timeout_ms);

      if (opts.retry_5xx) {
        auto* retry_policy = proto_config_.mutable_grpc_service()->mutable_retry_policy();
        retry_policy->set_retry_on("5xx");
        retry_policy->mutable_num_retries()->set_value(2);
      }

      proto_config_.mutable_filter_enabled()->set_runtime_key("envoy.ext_authz.enable");
      proto_config_.mutable_filter_enabled()->mutable_default_value()->set_numerator(100);
      proto_config_.set_bootstrap_metadata_labels_key("labels");
      if (opts.disable_with_metadata) {
        // Disable the ext_authz filter with metadata matcher that never matches.
        auto* metadata = proto_config_.mutable_filter_enabled_metadata();
        metadata->set_filter("xyz.abc");
        metadata->add_path()->set_key("k1");
        metadata->mutable_value()->mutable_string_match()->set_exact("never_matched");
      }
      proto_config_.mutable_deny_at_disable()->set_runtime_key("envoy.ext_authz.deny_at_disable");
      proto_config_.mutable_deny_at_disable()->mutable_default_value()->set_value(false);
      proto_config_.set_transport_api_version(envoy::config::core::v3::ApiVersion::V3);

      proto_config_.set_failure_mode_allow(opts.failure_mode_allow);
      proto_config_.set_failure_mode_allow_header_add(opts.failure_mode_allow);
      proto_config_.set_validate_mutations(opts.validate_mutations);
      proto_config_.set_encode_raw_headers(encodeRawHeaders());
      proto_config_.set_read_raw_header_value(opts.read_raw_header_value);
      proto_config_.set_max_denied_response_body_bytes(opts.max_denied_response_body_bytes);

      if (emitFilterStateStats()) {
        proto_config_.set_emit_filter_state_stats(true);
        *(*proto_config_.mutable_filter_metadata()->mutable_fields())["foo"]
             .mutable_string_value() = "bar";
      }

      if (opts.enforce_response_header_limits) {
        proto_config_.set_enforce_response_header_limits(true);
      }

      if (opts.shadow_mode) {
        proto_config_.set_shadow_mode(true);
      }

      if (opts.status_on_error_code > 0) {
        proto_config_.mutable_status_on_error()->set_code(
            static_cast<envoy::type::v3::StatusCode>(opts.status_on_error_code));
      }

      // Add labels and verify they are passed.
      std::map<std::string, std::string> labels;
      labels["label_1"] = "value_1";
      labels["label_2"] = "value_2";

      Protobuf::Struct metadata;
      Protobuf::Value val;
      Protobuf::Struct* labels_obj = val.mutable_struct_value();
      for (const auto& pair : labels) {
        Protobuf::Value val;
        val.set_string_value(pair.second);
        (*labels_obj->mutable_fields())[pair.first] = val;
      }
      (*metadata.mutable_fields())["labels"] = val;

      *bootstrap.mutable_node()->mutable_metadata() = metadata;

      envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter ext_authz_filter;
      ext_authz_filter.set_name(ExtAuthzFilterName);
      std::ignore = ext_authz_filter.mutable_typed_config()->PackFrom(proto_config_);
      ext_authz_filter.set_disabled(opts.filter_disabled_by_default);
      config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(ext_authz_filter));

      if (emitFilterStateStats()) {
        LoggingTestFilterConfig logging_filter_config;
        logging_filter_config.set_logging_id("envoy.filters.http.ext_authz");
        logging_filter_config.set_upstream_cluster_name("ext_authz_cluster");
        logging_filter_config.set_expect_stats(opts.expect_stats_override.value_or(true));
        logging_filter_config.set_expect_envoy_grpc_specific_stats(clientType() ==
                                                                   Grpc::ClientType::EnvoyGrpc);
        logging_filter_config.set_expect_response_bytes(opts.stats_expect_response_bytes);
        logging_filter_config.set_expect_grpc_status(ext_authz_grpc_status_);

        // Set the same filter metadata to the ext authz filter and the logging test filter.
        *(*logging_filter_config.mutable_filter_metadata()->mutable_fields())["foo"]
             .mutable_string_value() = "bar";

        envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter logging_filter;
        logging_filter.set_name("logging_filter");
        std::ignore = logging_filter.mutable_typed_config()->PackFrom(logging_filter_config);
        config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(logging_filter));
      }
    });
  }

  void setDenyAtDisableRuntimeConfig(bool deny_at_disable, bool disable_with_metadata) {
    if (!disable_with_metadata) {
      config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
        auto* layer = bootstrap.mutable_layered_runtime()->add_layers();
        layer->set_name("enable layer");
        Protobuf::Struct& runtime = *layer->mutable_static_layer();
        bootstrap.mutable_layered_runtime()->mutable_layers(0)->set_name("base layer");

        Protobuf::Struct& enable =
            *(*runtime.mutable_fields())["envoy.ext_authz.enable"].mutable_struct_value();
        (*enable.mutable_fields())["numerator"].set_number_value(0);
      });
    }
    if (deny_at_disable) {
      config_helper_.addRuntimeOverride("envoy.ext_authz.deny_at_disable", "true");
    } else {
      config_helper_.addRuntimeOverride("envoy.ext_authz.deny_at_disable", "false");
    }
  }

  void initiateClientConnection(uint64_t request_body_length,
                                const Headers& headers_to_add = Headers{},
                                const Headers& headers_to_append = Headers{},
                                const Headers& headers_to_remove = Headers{}) {
    auto conn = makeClientConnection(lookupPort("http"));
    codec_client_ = makeHttpConnection(std::move(conn));
    Http::TestRequestHeaderMapImpl headers{
        {":method", "POST"},
        {":path", "/test"},
        {":scheme", "http"},
        {":authority", "host"},
        {"x-duplicate", "one"},
        {"x-duplicate", "two"},
        {"x-duplicate", "three"},
        {"allowed-prefix-one", "one"},
        {"allowed-prefix-two", "two"},
        {"allowed-prefix-denied", "denied"},
        {"not-allowed", "nope"},
        {"regex-food", "food"},
        {"regex-fool", "fool"},
        {"disallow-mutation-downstream-req", "authz resp cannot set or append to this header"},
        // If the below header exists in the downstream request, it is NOT copied in authz request.
        {Envoy::Extensions::Filters::Common::ExtAuthz::Headers::get().EnvoyAuthPartialBody.get(),
         "shouldn't be visible in authz request"},
    };

    // Initialize headers to append. If the authorization server returns any matching keys with one
    // of value in headers_to_add, the header entry from authorization server replaces the one in
    // headers_to_add.
    for (const auto& header_to_add : headers_to_add) {
      headers.addCopy(header_to_add.first, header_to_add.second);
    }

    // Initialize headers to append. If the authorization server returns any matching keys with one
    // of value in headers_to_append, it will be appended.
    for (const auto& headers_to_append : headers_to_append) {
      headers.addCopy(headers_to_append.first, headers_to_append.second);
    }

    // Initialize headers to be removed. If the authorization server returns any of
    // these as a header to remove, it will be removed.
    for (const auto& header_to_remove : headers_to_remove) {
      headers.addCopy(header_to_remove.first, header_to_remove.second);
    }

    TestUtility::feedBufferWithRandomCharacters(request_body_, request_body_length);
    response_ = codec_client_->makeRequestWithBody(headers, request_body_.toString());
  }

  void waitForExtAuthzRequest(const std::string& expected_check_request_yaml,
                              bool connection_already_established = false) {
    if (!connection_already_established) {
      AssertionResult result =
          fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, fake_ext_authz_connection_);
      RELEASE_ASSERT(result, result.message());
    }
    AssertionResult result =
        fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request_);
    RELEASE_ASSERT(result, result.message());

    // Check for the validity of the received CheckRequest.
    envoy::service::auth::v3::CheckRequest check_request;
    result = ext_authz_request_->waitForGrpcMessage(*dispatcher_, check_request);
    RELEASE_ASSERT(result, result.message());

    EXPECT_EQ("POST", ext_authz_request_->headers().getMethodValue());
    EXPECT_EQ("/envoy.service.auth.v3.Authorization/Check",
              ext_authz_request_->headers().getPathValue());
    EXPECT_EQ("application/grpc", ext_authz_request_->headers().getContentTypeValue());

    envoy::service::auth::v3::CheckRequest expected_check_request;
    TestUtility::loadFromYaml(expected_check_request_yaml, expected_check_request);

    auto* attributes = check_request.mutable_attributes();
    auto* http_request = attributes->mutable_request()->mutable_http();

    EXPECT_TRUE(attributes->request().has_time());
    EXPECT_EQ("value_1", attributes->destination().labels().at("label_1"));
    EXPECT_EQ("value_2", attributes->destination().labels().at("label_2"));

    if (encodeRawHeaders()) {
      EXPECT_FALSE(http_request->headers_size());
      // Verify headers in check request, making sure that duplicate headers
      // are not merged (since we are encoding the raw headers).
      std::vector<std::pair<absl::string_view, std::optional<absl::string_view>>> expected_headers{
          {"allowed-prefix-one", "one"},
          {"allowed-prefix-two", "two"},
          {"x-duplicate", "one"},
          {"x-duplicate", "two"},
          {"x-duplicate", "three"},
          {"regex-food", "food"},
          {"regex-fool", "fool"},
          {Envoy::Extensions::Filters::Common::ExtAuthz::Headers::get().EnvoyAuthPartialBody.get(),
           std::nullopt},
      };
      for (const auto& [key, value] : expected_headers) {
        bool found = false;
        for (const auto& header : http_request->header_map().headers()) {
          if (header.key() == key && (value == std::nullopt || header.raw_value() == *value)) {
            found = true;
            break;
          }
        }
        EXPECT_TRUE(found) << fmt::format("did not find expected header key/value pair: '{}': '{}'",
                                          key, value == std::nullopt ? "*" : *value);
      }
      // Check that not-allowed is not present.
      std::vector<std::pair<absl::string_view, std::optional<absl::string_view>>>
          unexpected_headers{
              // There will be a header with this key, but it should NOT have this value.
              {Envoy::Extensions::Filters::Common::ExtAuthz::Headers::get()
                   .EnvoyAuthPartialBody.get(),
               "shouldn't be visible in authz request"},
              {"not-allowed", std::nullopt},
              {"allowed-prefix-denied", std::nullopt},
          };
      for (const auto& [key, value] : unexpected_headers) {
        bool found = false;
        for (const auto& header : http_request->header_map().headers()) {
          if (header.key() == key && (value == std::nullopt || header.raw_value() == *value)) {
            found = true;
            break;
          }
        }
        EXPECT_FALSE(found) << fmt::format("found unexpected header key/value pair: '{}': '{}'",
                                           key, value == std::nullopt ? "*" : *value);
      }
    } else {
      EXPECT_FALSE(http_request->has_header_map());
      // verify headers in check request, making sure that duplicate headers
      // are merged.
      EXPECT_EQ("one", (*http_request->mutable_headers())["allowed-prefix-one"]);
      EXPECT_EQ("two", (*http_request->mutable_headers())["allowed-prefix-two"]);
      EXPECT_EQ("one,two,three", (*http_request->mutable_headers())["x-duplicate"]);
      EXPECT_EQ("food", (*http_request->mutable_headers())["regex-food"]);
      EXPECT_EQ("fool", (*http_request->mutable_headers())["regex-fool"]);
      EXPECT_FALSE(http_request->headers().contains("allowed-prefix-denied"));
      EXPECT_FALSE(http_request->headers().contains("not-allowed"));
    }

    // Clear fields which are not relevant.
    attributes->clear_source();
    attributes->clear_destination();
    attributes->clear_metadata_context();
    attributes->clear_route_metadata_context();
    attributes->mutable_request()->clear_time();
    http_request->clear_id();
    http_request->clear_headers();
    http_request->clear_header_map();
    http_request->clear_scheme();

    EXPECT_THAT(check_request, ProtoEq(expected_check_request));

    result = ext_authz_request_->waitForEndStream(*dispatcher_);
    RELEASE_ASSERT(result, result.message());
  }

  void waitForSuccessfulUpstreamResponse(const std::string& expected_response_code,
                                         WaitForSuccessfulUpstreamResponseOpts opts = {}) {
    AssertionResult result =
        fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_);
    RELEASE_ASSERT(result, result.message());
    result = fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_);
    RELEASE_ASSERT(result, result.message());
    result = upstream_request_->waitForEndStream(*dispatcher_);
    RELEASE_ASSERT(result, result.message());

    upstream_request_->encodeHeaders(
        Http::TestResponseHeaderMapImpl{{":status", "200"},
                                        {"replaceable", "set-by-upstream"},
                                        {"replaceable2", "set-by-upstream"},
                                        {"set-cookie", "cookie1=snickerdoodle"}},
        false);
    upstream_request_->encodeData(response_size_, true);

    if (opts.failure_mode_allowed_header) {
      EXPECT_THAT(upstream_request_->headers(),
                  ContainsHeader("x-envoy-auth-failure-mode-allowed", "true"));
    }
    // Check that ext_authz didn't remove this downstream header which should be immune to
    // mutations.
    EXPECT_THAT(upstream_request_->headers(),
                ContainsHeader("disallow-mutation-downstream-req",
                               "authz resp cannot set or append to this header"));

    for (const auto& header_to_add : opts.headers_to_add) {
      EXPECT_THAT(upstream_request_->headers(),
                  ContainsHeader(header_to_add.first, header_to_add.second));
      // For headers_to_add (with append = false), the original request headers have no "-replaced"
      // suffix, but the ones from the authorization server have it.
      EXPECT_TRUE(absl::EndsWith(header_to_add.second, "-replaced"));
    }

    for (const auto& header_to_append : opts.headers_to_append) {
      // The current behavior of appending is using the "appendCopy", which ALWAYS combines entries
      // with the same key into one key, and the values are separated by "," (regardless it is an
      // inline-header or not). In addition to that, it only applies to the existing headers (the
      // header is existed in the original request headers).
      EXPECT_THAT(
          upstream_request_->headers(),
          ContainsHeader(
              header_to_append.first,
              // In this test, the keys and values of the original request headers have the same
              // string value. Hence for "header2" key, the value is "header2,header2-appended".
              absl::StrCat(header_to_append.first, ",", header_to_append.second)));
      const auto value = upstream_request_->headers()
                             .get(Http::LowerCaseString(header_to_append.first))[0]
                             ->value()
                             .getStringView();
      EXPECT_TRUE(absl::EndsWith(value, "-appended"));
      const auto values = StringUtil::splitToken(value, ",");
      EXPECT_EQ(2, values.size());
    }

    if (!opts.new_headers_from_upstream.empty()) {
      // new_headers_from_upstream has append = true. The current implementation ignores to set
      // multiple headers that are not present in the original request headers. In order to add
      // headers with the same key multiple times, setting response headers with append = false and
      // append = true is required.
      EXPECT_THAT(opts.new_headers_from_upstream,
                  Not(Http::IsSubsetOfHeaders(upstream_request_->headers())));
    }

    if (!opts.headers_to_append_multiple.empty()) {
      // headers_to_append_multiple has append = false for the first entry of multiple entries, and
      // append = true for the rest entries.
      EXPECT_THAT(upstream_request_->headers(),
                  ContainsHeader("multiple", "multiple-first,multiple-second"));
    }

    for (const auto& header_to_remove : opts.headers_to_remove) {
      // The headers that were originally present in the request have now been removed.
      EXPECT_TRUE(
          upstream_request_->headers().get(Http::LowerCaseString{header_to_remove.first}).empty());
    }

    ASSERT_TRUE(response_->waitForEndStream());

    EXPECT_TRUE(upstream_request_->complete());
    EXPECT_EQ(request_body_.length(), upstream_request_->bodyLength());

    EXPECT_TRUE(response_->complete());
    EXPECT_EQ(expected_response_code, response_->headers().getStatusValue());
    EXPECT_EQ(response_size_, response_->body().size());
  }

  void sendExtAuthzResponse(const Headers& headers_to_add, const Headers& headers_to_append,
                            const Headers& headers_to_remove,
                            const Http::TestRequestHeaderMapImpl& new_headers_from_upstream,
                            const Http::TestRequestHeaderMapImpl& headers_to_append_multiple,
                            const Headers& response_headers_to_append,
                            const Headers& response_headers_to_set,
                            const Headers& response_headers_to_append_if_absent,
                            const Headers& response_headers_to_set_if_exists = {},
                            bool add_sentinel_header_append_action = false) {
    ext_authz_request_->startGrpcStream();
    envoy::service::auth::v3::CheckResponse check_response;
    check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::Ok);

    for (const auto& header_to_add : headers_to_add) {
      auto* entry = check_response.mutable_ok_response()->mutable_headers()->Add();
      entry->mutable_append()->set_value(false);
      entry->mutable_header()->set_key(header_to_add.first);
      entry->mutable_header()->set_value(header_to_add.second);
    }

    for (const auto& header_to_append : headers_to_append) {
      auto* entry = check_response.mutable_ok_response()->mutable_headers()->Add();
      entry->mutable_append()->set_value(true);
      entry->mutable_header()->set_key(header_to_append.first);
      entry->mutable_header()->set_value(header_to_append.second);
    }

    for (const auto& header_to_remove : headers_to_remove) {
      auto* entry = check_response.mutable_ok_response()->mutable_headers_to_remove();
      entry->Add(std::string(header_to_remove.first));
    }

    // Entries in this headers are not present in the original request headers.
    new_headers_from_upstream.iterate(
        [&check_response](const Http::HeaderEntry& h) -> Http::HeaderMap::Iterate {
          auto* entry = check_response.mutable_ok_response()->mutable_headers()->Add();
          // Try to append to a non-existent field.
          entry->mutable_append()->set_value(true);
          entry->mutable_header()->set_key(std::string(h.key().getStringView()));
          entry->mutable_header()->set_value(std::string(h.value().getStringView()));
          return Http::HeaderMap::Iterate::Continue;
        });

    // Entries in this headers are not present in the original request headers. But we set append =
    // true and append = false.
    headers_to_append_multiple.iterate(
        [&check_response](const Http::HeaderEntry& h) -> Http::HeaderMap::Iterate {
          auto* entry = check_response.mutable_ok_response()->mutable_headers()->Add();
          const auto key = std::string(h.key().getStringView());
          const auto value = std::string(h.value().getStringView());

          // This scenario makes sure we have set the headers to be appended later.
          entry->mutable_append()->set_value(!absl::EndsWith(value, "-first"));
          entry->mutable_header()->set_key(key);
          entry->mutable_header()->set_value(value);
          return Http::HeaderMap::Iterate::Continue;
        });

    for (const auto& response_header_to_add : response_headers_to_append) {
      auto* entry = check_response.mutable_ok_response()->mutable_response_headers_to_add()->Add();
      const auto key = std::string(response_header_to_add.first);
      const auto value = std::string(response_header_to_add.second);

      entry->mutable_append()->set_value(true);
      entry->mutable_header()->set_key(key);
      entry->mutable_header()->set_value(value);
      ENVOY_LOG_MISC(trace, "sendExtAuthzResponse: set response_header_to_add {}={}", key, value);
    }

    if (add_sentinel_header_append_action) {
      auto* entry = check_response.mutable_ok_response()->mutable_response_headers_to_add()->Add();
      entry->set_append_action(
          static_cast<envoy::config::core::v3::HeaderValueOption::HeaderAppendAction>(
              std::numeric_limits<int32_t>::max()));
      const auto key = std::string("invalid-append-action");
      const auto value = std::string("invalid-append-action-value");
      entry->mutable_header()->set_key(key);
      entry->mutable_header()->set_value(value);
      ENVOY_LOG_MISC(trace,
                     "sendExtAuthzResponse: set response header with invalid append action {}={}",
                     key, value);
    }

    for (const auto& response_header_to_set : response_headers_to_set) {
      auto* entry = check_response.mutable_ok_response()->mutable_response_headers_to_add()->Add();
      const auto key = std::string(response_header_to_set.first);
      const auto value = std::string(response_header_to_set.second);

      // Replaces the one sent by the upstream.
      entry->mutable_append()->set_value(false);
      entry->mutable_header()->set_key(key);
      entry->mutable_header()->set_value(value);
      ENVOY_LOG_MISC(trace, "sendExtAuthzResponse: set response_header_to_set {}={}", key, value);
    }

    for (const auto& response_header_to_add_if_absent : response_headers_to_append_if_absent) {
      auto* entry = check_response.mutable_ok_response()->mutable_response_headers_to_add()->Add();
      const auto key = std::string(response_header_to_add_if_absent.first);
      const auto value = std::string(response_header_to_add_if_absent.second);

      entry->set_append_action(Router::HeaderValueOption::ADD_IF_ABSENT);
      entry->mutable_header()->set_key(key);
      entry->mutable_header()->set_value(value);
      ENVOY_LOG_MISC(trace, "sendExtAuthzResponse: set response_header_to_add_if_absent {}={}", key,
                     value);
    }

    for (const auto& response_header_to_set_if_exists : response_headers_to_set_if_exists) {
      auto* entry = check_response.mutable_ok_response()->mutable_response_headers_to_add()->Add();
      const auto key = std::string(response_header_to_set_if_exists.first);
      const auto value = std::string(response_header_to_set_if_exists.second);

      // Replaces the one sent by the upstream.
      entry->set_append_action(Router::HeaderValueOption::OVERWRITE_IF_EXISTS);
      entry->mutable_header()->set_key(key);
      entry->mutable_header()->set_value(value);
      ENVOY_LOG_MISC(trace, "sendExtAuthzResponse: set response_header_to_set_if_exists {}={}", key,
                     value);
    }

    ext_authz_request_->sendGrpcMessage(check_response);
    ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);
  }

  const std::string expectedRequestBody() {
    const std::string request_body_string = request_body_.toString();
    const uint64_t request_body_length = request_body_.length();
    return request_body_length > max_request_bytes_
               ? request_body_string.substr(0, max_request_bytes_)
               : request_body_string;
  }

  void cleanup() {
    cleanupExtAuthzConnection(fake_ext_authz_connection_);
    cleanupUpstreamAndDownstream();
  }

  const std::string
  expectedCheckRequest(Http::CodecType downstream_protocol,
                       std::optional<uint64_t> override_expected_size = std::nullopt) {
    const std::string expected_downstream_protocol =
        downstream_protocol == Http::CodecType::HTTP1 ? "HTTP/1.1" : "HTTP/2";
    constexpr absl::string_view expected_format = R"EOF(
attributes:
  request:
    http:
      method: POST
      path: /test
      host: host
      size: "%d"
      body: "%s"
      protocol: %s
)EOF";

    uint64_t expected_size = override_expected_size.has_value() ? override_expected_size.value()
                                                                : request_body_.length();
    return absl::StrFormat(expected_format, expected_size, expectedRequestBody(),
                           expected_downstream_protocol);
  }

  void expectCheckRequestWithBody(Http::CodecType downstream_protocol, uint64_t request_size) {
    expectCheckRequestWithBodyWithHeaders(downstream_protocol, request_size, Headers{}, Headers{},
                                          Headers{}, Http::TestRequestHeaderMapImpl{},
                                          Http::TestRequestHeaderMapImpl{});
  }

  void expectCheckRequestWithBodyWithHeaders(
      Http::CodecType downstream_protocol, uint64_t request_size, const Headers& headers_to_add,
      const Headers& headers_to_append, const Headers& headers_to_remove,
      const Http::TestRequestHeaderMapImpl& new_headers_from_upstream,
      const Http::TestRequestHeaderMapImpl& headers_to_append_multiple) {
    initializeConfig();
    setDownstreamProtocol(downstream_protocol);
    HttpIntegrationTest::initialize();
    initiateClientConnection(request_size, headers_to_add, headers_to_append, headers_to_remove);
    waitForExtAuthzRequest(expectedCheckRequest(downstream_protocol));

    Headers updated_headers_to_add;
    for (auto& header_to_add : headers_to_add) {
      updated_headers_to_add.push_back(
          std::make_pair(header_to_add.first, header_to_add.second + "-replaced"));
    }
    Headers updated_headers_to_append;
    for (const auto& header_to_append : headers_to_append) {
      updated_headers_to_append.push_back(
          std::make_pair(header_to_append.first, header_to_append.second + "-appended"));
    }
    sendExtAuthzResponse(updated_headers_to_add, updated_headers_to_append, headers_to_remove,
                         new_headers_from_upstream, headers_to_append_multiple, Headers{},
                         Headers{}, Headers{});

    WaitForSuccessfulUpstreamResponseOpts opts{
        updated_headers_to_add,    updated_headers_to_append,  headers_to_remove,
        new_headers_from_upstream, headers_to_append_multiple,
    };
    waitForSuccessfulUpstreamResponse("200", opts);

    // The filter creates its stats in the connection manager's scope, so they carry its stat
    // prefix. The per-cluster stats asserted elsewhere in this file live in the cluster's scope
    // instead and are not prefixed by it.
    test_server_->waitForCounter("http.config_test.ext_authz.ok", Eq(1));

    cleanup();
  }

  void expectFilterDisableCheck(bool deny_at_disable, bool disable_with_metadata,
                                const std::string& expected_status) {
    GrpcInitializeConfigOpts opts;
    // Request is never sent; stats will not be emitted.
    opts.expect_stats_override = false;
    opts.disable_with_metadata = disable_with_metadata;
    initializeConfig(opts);
    setDenyAtDisableRuntimeConfig(deny_at_disable, disable_with_metadata);
    setDownstreamProtocol(Http::CodecType::HTTP2);
    HttpIntegrationTest::initialize();
    initiateClientConnection(4);
    if (!deny_at_disable) {
      waitForSuccessfulUpstreamResponse(expected_status);
    }
    test_server_->waitForCounter("http.config_test.ext_authz.disabled", Eq(1));
    cleanup();
  }

  // Runs an OK authorization response that sets x-route-key and asserts which route the request
  // resolves to. The route table has a route that only matches when x-route-key is present, so the
  // resolved route is observable through the request header it adds to the upstream request. The
  // keyed route is only reached when the route cache is cleared after the header mutation.
  void runClearRouteCacheHeadersScenario(const std::vector<std::string>& clear_route_cache_headers,
                                         const std::string& expected_route_selection) {
    config_helper_.addConfigModifier([this, clear_route_cache_headers](
                                         envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
      ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      ext_authz_cluster->set_name("ext_authz_cluster");
      ConfigHelper::setHttp2(*ext_authz_cluster);

      envoy::extensions::filters::http::ext_authz::v3::ExtAuthz ext_authz_config;
      setGrpcService(*ext_authz_config.mutable_grpc_service(), "ext_authz_cluster",
                     fake_upstreams_.back()->localAddress());
      ext_authz_config.set_transport_api_version(envoy::config::core::v3::ApiVersion::V3);
      ext_authz_config.set_clear_route_cache(true);
      for (const auto& header : clear_route_cache_headers) {
        ext_authz_config.add_clear_route_cache_headers(header);
      }

      envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter ext_authz_filter;
      ext_authz_filter.set_name(ExtAuthzFilterName);
      std::ignore = ext_authz_filter.mutable_typed_config()->PackFrom(ext_authz_config);
      config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(ext_authz_filter));
    });

    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          auto* virtual_host = hcm.mutable_route_config()->mutable_virtual_hosts(0);
          virtual_host->clear_routes();

          auto* keyed_route = virtual_host->add_routes();
          keyed_route->mutable_match()->set_prefix("/");
          auto* header_matcher = keyed_route->mutable_match()->add_headers();
          header_matcher->set_name("x-route-key");
          header_matcher->mutable_string_match()->set_exact("cleared");
          keyed_route->mutable_route()->set_cluster("cluster_0");
          auto* keyed_header = keyed_route->add_request_headers_to_add()->mutable_header();
          keyed_header->set_key("x-route-selected");
          keyed_header->set_value("by-key");

          auto* default_route = virtual_host->add_routes();
          default_route->mutable_match()->set_prefix("/");
          default_route->mutable_route()->set_cluster("cluster_0");
          auto* default_header = default_route->add_request_headers_to_add()->mutable_header();
          default_header->set_key("x-route-selected");
          default_header->set_value("default");
        });

    setDownstreamProtocol(Http::CodecType::HTTP1);
    HttpIntegrationTest::initialize();

    codec_client_ = makeHttpConnection(lookupPort("http"));
    response_ = codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
        {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}});

    AssertionResult result =
        fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, fake_ext_authz_connection_);
    RELEASE_ASSERT(result, result.message());
    result = fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request_);
    RELEASE_ASSERT(result, result.message());
    envoy::service::auth::v3::CheckRequest check_request;
    result = ext_authz_request_->waitForGrpcMessage(*dispatcher_, check_request);
    RELEASE_ASSERT(result, result.message());

    ext_authz_request_->startGrpcStream();
    envoy::service::auth::v3::CheckResponse check_response;
    check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::Ok);
    auto* mutation = check_response.mutable_ok_response()->mutable_headers()->Add();
    mutation->mutable_append()->set_value(false);
    mutation->mutable_header()->set_key("x-route-key");
    mutation->mutable_header()->set_value("cleared");
    ext_authz_request_->sendGrpcMessage(check_response);
    ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);

    waitForNextUpstreamRequest();
    // The mutation is always applied and only the route decision differs between scenarios.
    EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-route-key", "cleared"));
    EXPECT_THAT(upstream_request_->headers(),
                ContainsHeader("x-route-selected", expected_route_selection));
    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

    ASSERT_TRUE(response_->waitForEndStream());
    EXPECT_TRUE(response_->complete());
    EXPECT_EQ("200", response_->headers().getStatusValue());

    cleanup();
  }

  FakeHttpConnectionPtr fake_ext_authz_connection_;
  FakeStreamPtr ext_authz_request_;
  IntegrationStreamDecoderPtr response_;
  LoggingTestFilterConfig::GrpcStatus ext_authz_grpc_status_ = LoggingTestFilterConfig::OK;

  Buffer::OwnedImpl request_body_;
  const uint64_t response_size_ = 512;
  const uint64_t max_request_bytes_ = 1024;
  envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config_;
  const std::string base_filter_config_ = R"EOF(
    allowed_headers:
      patterns:
      - exact: X-Case-Sensitive-Header
      - exact: x-duplicate
      - exact: x-bypass
      - prefix: allowed-prefix
      - safe_regex:
          regex: regex-foo.?
    disallowed_headers:
      patterns:
      - prefix: allowed-prefix-denied

    decoder_header_mutation_rules:
      disallow_expression:
        regex: ^disallow-mutation.*

    with_request_body:
      max_request_bytes: 1024
      allow_partial_message: true
  )EOF";
};

class ExtAuthzHttpIntegrationTest
    : public HttpIntegrationTest,
      public TestWithParam<std::tuple<Network::Address::IpVersion, bool>> {
public:
  ExtAuthzHttpIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, std::get<0>(GetParam())) {}

  // The stat names, tag-extracted names and tags asserted below must be the same whether or not
  // the HTTP filters are created with the connection manager's prefixed scope, and whether tags
  // are derived with the explicit-tags logic or extracted from the flat names with the legacy
  // regexes. Exercise both modes of the two guards without doubling the test matrix: the v4 tests
  // run the server with the new behavior and the v6 tests with the legacy one.
  bool prefixedScope() const { return version_ != Network::Address::IpVersion::v6; }

  void initialize() override {
    config_helper_.addRuntimeOverride(
        "envoy.reloadable_features.use_stats_prefix_scope_for_http_filter",
        prefixedScope() ? "true" : "false");
    Stats::TestUtil::setExplicitStatsTags(config_helper_, prefixedScope());
    HttpIntegrationTest::initialize();
    Stats::TestUtil::verifyExplicitStatsTags(*test_server_, prefixedScope());
  }

  static std::string testParamsToString(
      const testing::TestParamInfo<std::tuple<Network::Address::IpVersion, bool>>& p) {
    return fmt::format("{}_{}", TestUtility::ipVersionToString(std::get<0>(p.param)),
                       std::get<1>(p.param) ? "RawHeaders" : "LegacyHeaders");
  }

  bool encodeRawHeaders() const { return std::get<1>(GetParam()); }

  void createUpstreams() override {
    HttpIntegrationTest::createUpstreams();
    addFakeUpstream(Http::CodecType::HTTP1);
  }

  void initiateClientConnection() {
    auto conn = makeClientConnection(lookupPort("http"));
    codec_client_ = makeHttpConnection(std::move(conn));
    const auto headers = Http::TestRequestHeaderMapImpl{
        {":method", "GET"},
        {":path", "/"},
        {":scheme", "http"},
        {":authority", "host"},
        {"x-case-sensitive-header", case_sensitive_header_value_},
        {"baz", "foo"},
        {"bat", "foo"},
        {"remove-me", "upstream-should-not-see-me"},
        {"x-duplicate", "one"},
        {"x-duplicate", "two"},
        {"x-duplicate", "three"},
        {"allowed-prefix-one", "one"},
        {"allowed-prefix-two", "two"},
        {"allowed-prefix-denied", "blah"},
        {"not-allowed", "nope"},
        {"authorization", "legit"},
        {"regex-food", "food"},
        {"regex-fool", "fool"},
        {"disallow-mutation-downstream-req", "authz resp cannot set or append to this header"},
        {"x-forwarded-for", "1.2.3.4"}};
    if (client_request_body_.empty()) {
      response_ = codec_client_->makeHeaderOnlyRequest(headers);
    } else {
      response_ = codec_client_->makeRequestWithBody(headers, client_request_body_, true);
    }
  }

  void waitForExtAuthzRequest() {
    AssertionResult result =
        fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, fake_ext_authz_connection_);
    RELEASE_ASSERT(result, result.message());
    result = fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request_);
    RELEASE_ASSERT(result, result.message());
    result = ext_authz_request_->waitForEndStream(*dispatcher_);
    RELEASE_ASSERT(result, result.message());

    EXPECT_THAT(ext_authz_request_->headers(), ContainsHeader("allowed-prefix-one", "one"));
    EXPECT_THAT(ext_authz_request_->headers(), ContainsHeader("allowed-prefix-two", "two"));
    EXPECT_THAT(ext_authz_request_->headers(), ContainsHeader("authorization", "legit"));
    EXPECT_THAT(ext_authz_request_->headers(), ContainsHeader("regex-food", "food"));
    EXPECT_THAT(ext_authz_request_->headers(), ContainsHeader("regex-fool", "fool"));

    EXPECT_TRUE(ext_authz_request_->headers()
                    .get(Http::LowerCaseString(std::string("not-allowed")))
                    .empty());
    EXPECT_TRUE(ext_authz_request_->headers()
                    .get(Http::LowerCaseString(std::string("allowed-prefix-denied")))
                    .empty());

    if (encodeRawHeaders()) {
      // Duplicate headers should NOT be merged.
      const auto duplicate =
          ext_authz_request_->headers().get(Http::LowerCaseString(std::string("x-duplicate")));
      EXPECT_EQ(3, duplicate.size());
      for (const auto& expected_value : {"one", "two", "three"}) {
        bool found = false;
        for (size_t i = 0; i < duplicate.size(); i++) {
          if (duplicate[i]->value().getStringView() == expected_value) {
            found = true;
            break;
          }
        }
        EXPECT_TRUE(found) << fmt::format(
            "did not find expected value of 'x-duplicate' header: '{}'", expected_value);
      }
    } else {
      // Duplicate headers in the check request should be merged.
      const auto duplicate =
          ext_authz_request_->headers().get(Http::LowerCaseString(std::string("x-duplicate")));
      EXPECT_EQ(1, duplicate.size());
      EXPECT_EQ("one,two,three", duplicate[0]->value().getStringView());
    }
  }

  void sendExtAuthzResponse() {
    // Send back authorization response with "baz" and "bat" headers.
    // Also add multiple values "append-foo" and "append-bar" for key "x-append-bat".
    // Also tell Envoy to remove "remove-me" header before sending to upstream.
    Http::TestResponseHeaderMapImpl response_headers{
        {":status", "200"},
        {"baz", "baz"},
        {"bat", "bar"},
        {"authz-add-disallow-mutation", "this should not be allowed due to disallow_expression"},
        {"x-append-bat", "append-foo"},
        {"x-append-bat", "append-bar"},
        {"x-envoy-auth-headers-to-remove", "remove-me"},
        // Try to remove this header that should not be able to be removed.
        {"x-envoy-auth-headers-to-remove", "disallow-mutation-downstream-req"},
    };
    ext_authz_request_->encodeHeaders(response_headers, true);
  }

  void cleanup() {
    cleanupExtAuthzConnection(fake_ext_authz_connection_);
    cleanupUpstreamAndDownstream();
  }

  void initializeConfig(bool legacy_allowed_headers = true, bool failure_mode_allow = true,
                        uint64_t timeout_ms = 300, uint32_t status_on_error_code = 0,
                        bool propagate_error_response = false) {
    config_helper_.addConfigModifier([this, legacy_allowed_headers, failure_mode_allow, timeout_ms,
                                      status_on_error_code, propagate_error_response](
                                         envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
      ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      ext_authz_cluster->set_name("ext_authz");

      if (legacy_allowed_headers) {
        TestUtility::loadFromYaml(legacy_default_config_, proto_config_);
      } else {
        TestUtility::loadFromYaml(default_config_, proto_config_);
      }
      proto_config_.set_failure_mode_allow(failure_mode_allow);
      proto_config_.set_failure_mode_allow_header_add(failure_mode_allow);
      proto_config_.mutable_http_service()->mutable_server_uri()->mutable_timeout()->CopyFrom(
          Protobuf::util::TimeUtil::MillisecondsToDuration(timeout_ms));
      proto_config_.set_encode_raw_headers(encodeRawHeaders());

      if (status_on_error_code > 0) {
        proto_config_.mutable_status_on_error()->set_code(
            static_cast<envoy::type::v3::StatusCode>(status_on_error_code));
      }
      proto_config_.mutable_http_service()->set_propagate_error_response(propagate_error_response);

      envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter ext_authz_filter;
      ext_authz_filter.set_name("envoy.filters.http.ext_authz");
      std::ignore = ext_authz_filter.mutable_typed_config()->PackFrom(proto_config_);

      config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(ext_authz_filter));
    });
  }

  void setup(bool legacy_allowed_headers = true) {
    initializeConfig(legacy_allowed_headers);

    HttpIntegrationTest::initialize();

    initiateClientConnection();
    waitForExtAuthzRequest();
    sendExtAuthzResponse();

    AssertionResult result =
        fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_);
    RELEASE_ASSERT(result, result.message());
    result = fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_);
    RELEASE_ASSERT(result, result.message());
    result = upstream_request_->waitForEndStream(*dispatcher_);
    RELEASE_ASSERT(result, result.message());

    // The original client request header value of "baz" is "foo". Since we configure to "override"
    // the value of "baz", we expect the request headers to be sent to upstream contain only one
    // "baz" with value "baz" (set by the authorization server).
    EXPECT_THAT(upstream_request_->headers(), ContainsHeader("baz", "baz"));

    // The original client request header value of "bat" is "foo". Since we configure to "append"
    // the value of "bat", we expect the request headers to be sent to upstream contain two "bat"s,
    // with values: "foo" and "bar" (the "bat: bar" header is appended by the authorization server).
    const auto& request_existed_headers =
        Http::TestRequestHeaderMapImpl{{"bat", "foo"}, {"bat", "bar"}};
    EXPECT_THAT(request_existed_headers, Http::IsSubsetOfHeaders(upstream_request_->headers()));

    // The original client request header does not contain x-append-bat. Since we configure to
    // "append" the value of "x-append-bat", we expect the headers to be sent to upstream contain
    // two "x-append-bat"s, instead of replacing the first with the last one, with values:
    // "append-foo" and "append-bar"
    const auto& request_nonexisted_headers = Http::TestRequestHeaderMapImpl{
        {"x-append-bat", "append-foo"}, {"x-append-bat", "append-bar"}};
    EXPECT_THAT(request_nonexisted_headers, Http::IsSubsetOfHeaders(upstream_request_->headers()));

    // The "remove-me" header that was present in the downstream request has
    // been removed by envoy as a result of being present in
    // "x-envoy-auth-headers-to-remove".
    EXPECT_TRUE(upstream_request_->headers().get(Http::LowerCaseString{"remove-me"}).empty());
    // "x-envoy-auth-headers-to-remove" itself has also been removed because
    // it's only used for communication between the authorization server and
    // envoy itself.
    EXPECT_TRUE(upstream_request_->headers()
                    .get(Http::LowerCaseString{"x-envoy-auth-headers-to-remove"})
                    .empty());
    // The side stream tried to add this header that violates the disallow_expression header
    // mutation rule. Make sure it did not get added.
    EXPECT_TRUE(upstream_request_->headers()
                    .get(Http::LowerCaseString{"authz-add-disallow-mutation"})
                    .empty());

    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
    ASSERT_TRUE(response_->waitForEndStream());
    EXPECT_TRUE(response_->complete());
    EXPECT_EQ("200", response_->headers().getStatusValue());

    cleanup();
  }

  envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config_;
  FakeHttpConnectionPtr fake_ext_authz_connection_;
  FakeStreamPtr ext_authz_request_;
  IntegrationStreamDecoderPtr response_;
  std::string client_request_body_;
  const Http::LowerCaseString case_sensitive_header_name_{"x-case-sensitive-header"};
  const std::string case_sensitive_header_value_{"Case-Sensitive"};
  // TODO: mutation rule
  const std::string legacy_default_config_ = R"EOF(
  disallowed_headers:
    patterns:
    - prefix: allowed-prefix-denied

  decoder_header_mutation_rules:
    disallow_expression:
      regex: disallow-mutation.*

  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"

    authorization_request:
      allowed_headers:
        patterns:
        - exact: X-Case-Sensitive-Header
        - exact: x-duplicate
        - prefix: allowed-prefix
        - safe_regex:
            regex: regex-foo.?

    authorization_response:
      allowed_upstream_headers:
        patterns:
        - exact: baz
        - prefix: x-success

      allowed_upstream_headers_to_append:
        patterns:
        - exact: bat
        - prefix: x-append
  )EOF";
  const std::string default_config_ = R"EOF(
  allowed_headers:
    patterns:
    - exact: X-Case-Sensitive-Header
    - exact: x-duplicate
    - prefix: allowed-prefix
    - safe_regex:
        regex: regex-foo.?
    - exact: x-forwarded-for
  disallowed_headers:
    patterns:
    - prefix: allowed-prefix-denied

  decoder_header_mutation_rules:
    disallow_expression:
      regex: disallow-mutation.*

  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"
    authorization_response:
      allowed_upstream_headers:
        patterns:
        - exact: baz
        - prefix: x-success
      allowed_upstream_headers_to_append:
        patterns:
        - exact: bat
        - prefix: x-append
  with_request_body:
    max_request_bytes: 1024
    allow_partial_message: true
  )EOF";
};

INSTANTIATE_TEST_SUITE_P(IpVersionsCientType, ExtAuthzGrpcIntegrationTest,
                         testing::Combine(GRPC_CLIENT_INTEGRATION_PARAMS, testing::Bool(),
                                          testing::Bool()),
                         ExtAuthzGrpcIntegrationTest::testParamsToString);

// Test per-route gRPC service configuration parsing
TEST_P(ExtAuthzGrpcIntegrationTest, PerRouteGrpcServiceConfigurationParsing) {
  // Create a simple per-route configuration with gRPC service
  envoy::extensions::filters::http::ext_authz::v3::ExtAuthzPerRoute per_route_config;
  per_route_config.mutable_check_settings()
      ->mutable_grpc_service()
      ->mutable_envoy_grpc()
      ->set_cluster_name("per_route_cluster");
  (*per_route_config.mutable_check_settings()->mutable_context_extensions())["route_type"] =
      "special";

  // Test configuration parsing and validation
  absl::Status creation_status = absl::OkStatus();
  Envoy::Extensions::HttpFilters::ExtAuthz::FilterConfigPerRoute config_per_route(per_route_config,
                                                                                  creation_status);
  ASSERT_OK(creation_status);

  // Verify the configuration was parsed correctly
  ASSERT_TRUE(config_per_route.grpcService().has_value());
  EXPECT_TRUE(config_per_route.grpcService()->config().has_envoy_grpc());
  EXPECT_EQ(config_per_route.grpcService()->config().envoy_grpc().cluster_name(),
            "per_route_cluster");

  // Verify context extensions are present
  const auto& check_settings = config_per_route.checkSettings();
  ASSERT_TRUE(check_settings.context_extensions().contains("route_type"));
  EXPECT_EQ(check_settings.context_extensions().at("route_type"), "special");
}

// Verifies that the request body is included in the CheckRequest when the downstream protocol is
// HTTP/1.1.
TEST_P(ExtAuthzGrpcIntegrationTest, HTTP1DownstreamRequestWithBody) {
  expectCheckRequestWithBody(Http::CodecType::HTTP1, 4);
}

// Verifies that the request body is included in the CheckRequest when the downstream protocol is
// HTTP/1.1 and the size of the request body is larger than max_request_bytes.
TEST_P(ExtAuthzGrpcIntegrationTest, HTTP1DownstreamRequestWithLargeBody) {
  expectCheckRequestWithBody(Http::CodecType::HTTP1, 2048);
}

// Verifies that the request body is included in the CheckRequest when the downstream protocol is
// HTTP/2.
TEST_P(ExtAuthzGrpcIntegrationTest, HTTP2DownstreamRequestWithBody) {
  expectCheckRequestWithBody(Http::CodecType::HTTP2, 4);
}

// Verifies that the request body is included in the CheckRequest when the downstream protocol is
// HTTP/2 and the size of the request body is larger than max_request_bytes.
TEST_P(ExtAuthzGrpcIntegrationTest, HTTP2DownstreamRequestWithLargeBody) {
  expectCheckRequestWithBody(Http::CodecType::HTTP2, 2048);
}

// Verifies that the original request headers will be added and appended when the authorization
// server returns headers_to_add, response_headers_to_add, and headers_to_append in OkResponse
// message.
TEST_P(ExtAuthzGrpcIntegrationTest, SendHeadersToAddAndToAppendToUpstream) {
  expectCheckRequestWithBodyWithHeaders(
      Http::CodecType::HTTP1, 4,
      /*headers_to_add=*/Headers{{"header1", "header1"}},
      /*headers_to_append=*/Headers{{"header2", "header2"}},
      /*headers_to_remove=*/Headers{{"remove-me", "upstream-should-not-see-me"}},
      /*new_headers_from_upstream=*/Http::TestRequestHeaderMapImpl{{"new1", "new1"}},
      /*headers_to_append_multiple=*/
      Http::TestRequestHeaderMapImpl{{"multiple", "multiple-first"},
                                     {"multiple", "multiple-second"}});
}

TEST_P(ExtAuthzGrpcIntegrationTest, AllowAtDisable) {
  expectFilterDisableCheck(/*deny_at_disable=*/false, /*disable_with_metadata=*/false, "200");
}

TEST_P(ExtAuthzGrpcIntegrationTest, AllowAtDisableWithMetadata) {
  expectFilterDisableCheck(/*deny_at_disable=*/false, /*disable_with_metadata=*/true, "200");
}

TEST_P(ExtAuthzGrpcIntegrationTest, DenyAtDisable) {
  expectFilterDisableCheck(/*deny_at_disable=*/true, /*disable_with_metadata=*/false, "403");
}

TEST_P(ExtAuthzGrpcIntegrationTest, DenyAtDisableWithMetadata) {
  expectFilterDisableCheck(/*deny_at_disable=*/true, /*disable_with_metadata=*/true, "403");
}

// If the filter is default-disabled in the chain with no per-route config, the filter
// doesn't run at all.
TEST_P(ExtAuthzGrpcIntegrationTest, HttpFilterDefaultDisabledAllow) {
  GrpcInitializeConfigOpts opts;
  opts.filter_disabled_by_default = true;
  // Request is never sent; stats will not be emitted.
  opts.expect_stats_override = false;
  initializeConfig(opts);
  setDownstreamProtocol(Http::CodecType::HTTP2);
  HttpIntegrationTest::initialize();
  initiateClientConnection(4);
  waitForSuccessfulUpstreamResponse("200");
  cleanup();
}

// If the filter is default-disabled in the chain but the per-route config enables it,
// a normal ext_authz request is expected.
TEST_P(ExtAuthzGrpcIntegrationTest, HttpFilterDefaultDisabledPerRouteEnabled) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        envoy::extensions::filters::http::ext_authz::v3::ExtAuthzPerRoute per_route;
        per_route.set_disabled(false);
        auto* per_filter_typed_config = hcm.mutable_route_config()
                                            ->mutable_virtual_hosts(0)
                                            ->mutable_routes(0)
                                            ->mutable_typed_per_filter_config();
        std::ignore =
            (*per_filter_typed_config)["envoy.filters.http.ext_authz"].PackFrom(per_route);
      });
  GrpcInitializeConfigOpts opts;
  // Request is never sent; stats will not be emitted.
  opts.filter_disabled_by_default = true;
  initializeConfig(opts);
  setDownstreamProtocol(Http::CodecType::HTTP2);
  HttpIntegrationTest::initialize();
  initiateClientConnection(4);
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP2));
  sendExtAuthzResponse({}, {}, {}, {}, {}, {}, {}, {});
  waitForSuccessfulUpstreamResponse("200");
  cleanup();
}

TEST_P(ExtAuthzGrpcIntegrationTest, CheckAfterBufferingComplete) {
  // Set up ext_authz filter.
  initializeConfig();

  // Use h1, set up the test.
  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  // Start a client connection and start request.
  Http::TestRequestHeaderMapImpl headers{
      {":method", "POST"},
      {":path", "/test"},
      {":scheme", "http"},
      {":authority", "host"},
      {"x-duplicate", "one"},
      {"x-duplicate", "two"},
      {"x-duplicate", "three"},
      {"allowed-prefix-one", "one"},
      {"allowed-prefix-two", "two"},
      {"allowed-prefix-denied", "will not be sent"},
      {"not-allowed", "nope"},
      {"regex-food", "food"},
      {"regex-fool", "fool"},
      {"disallow-mutation-downstream-req", "authz resp cannot set or append to this header"}};

  auto conn = makeClientConnection(lookupPort("http"));
  codec_client_ = makeHttpConnection(std::move(conn));

  auto encoder_decoder = codec_client_->startRequest(headers);
  response_ = std::move(encoder_decoder.second);

  // Split the request body into two parts
  TestUtility::feedBufferWithRandomCharacters(request_body_, 10000);
  std::string initial_body = request_body_.toString().substr(0, 2000);
  std::string final_body = request_body_.toString().substr(2000, 8000);

  // Send the first part of the request body without ending the stream
  codec_client_->sendData(encoder_decoder.first, initial_body, false);

  // Expect that since the buffer is full, the request is sent to the authorization server
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1, 2000));

  sendExtAuthzResponse(Headers{}, Headers{}, Headers{}, Http::TestRequestHeaderMapImpl{},
                       Http::TestRequestHeaderMapImpl{}, Headers{}, Headers{}, Headers{},
                       Headers{});

  // Send the rest of the data and end the stream
  codec_client_->sendData(encoder_decoder.first, final_body, true);

  // Expect a 200 OK response
  waitForSuccessfulUpstreamResponse("200");

  const std::string expected_body(response_size_, 'a');
  verifyResponse(std::move(response_), "200",
                 Http::TestResponseHeaderMapImpl{{":status", "200"},
                                                 {"replaceable", "set-by-upstream"},
                                                 {"set-cookie", "cookie1=snickerdoodle"}},
                 expected_body);

  cleanup();
}

TEST_P(ExtAuthzGrpcIntegrationTest, DownstreamHeadersOnSuccess) {
  // Set up ext_authz filter.
  initializeConfig();

  // Use h1, set up the test.
  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  // Start a client connection and request.
  initiateClientConnection(0);

  // Wait for the ext_authz request as a result of the client request.
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));

  // Send back an ext_authz response with response_headers_to_add set.
  sendExtAuthzResponse(
      Headers{}, Headers{}, Headers{}, Http::TestRequestHeaderMapImpl{},
      Http::TestRequestHeaderMapImpl{},
      Headers{{"downstream2", "should-be-added"}, {"set-cookie", "cookie2=gingerbread"}},
      Headers{{"replaceable", "set-by-ext-authz"}},
      Headers{{"downstream3", "should-be-added"}, {"set-cookie", "cookie3=peanutbutter"}},
      Headers{{"replaceable2", "set-by-ext-authz"}, {"new-header", "should-not-be-added"}});

  // Wait for the upstream response.
  waitForSuccessfulUpstreamResponse("200");

  EXPECT_EQ(Http::HeaderUtility::getAllOfHeaderAsString(response_->headers(),
                                                        Http::LowerCaseString("set-cookie"))
                .result()
                .value(),
            "cookie1=snickerdoodle,cookie2=gingerbread");

  // Verify the response is HTTP 200 with the header from `response_headers_to_add` above.
  const std::string expected_body(response_size_, 'a');
  verifyResponse(std::move(response_), "200",
                 Http::TestResponseHeaderMapImpl{
                     {":status", "200"},
                     {"downstream2", "should-be-added"},
                     {"downstream3", "should-be-added"},
                     {"replaceable", "set-by-ext-authz"},
                     {"replaceable2", "set-by-ext-authz"},
                 },
                 expected_body);
  cleanup();
}

TEST_P(ExtAuthzGrpcIntegrationTest, TimeoutFailClosed) {
  GrpcInitializeConfigOpts opts;
  opts.stats_expect_response_bytes = false;
  opts.failure_mode_allow = false;
  opts.timeout_ms = 1;
  ext_authz_grpc_status_ = LoggingTestFilterConfig::UNAVAILABLE;
  initializeConfig(opts);

  // Use h1, set up the test.
  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  // Start a client connection and request.
  initiateClientConnection(0);

  // Do not sendExtAuthzResponse(). Envoy should reject the request after 1 second.
  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("403", response_->headers().getStatusValue()); // Unauthorized status.

  cleanup();
}

// Test that gRPC call failure respects status_on_error configuration.
// When the gRPC call fails (e.g., timeout), the filter should use the configured
// status_on_error (503) instead of the default (403).
TEST_P(ExtAuthzGrpcIntegrationTest, GrpcCallFailureUsesStatusOnError) {
  GrpcInitializeConfigOpts opts;
  opts.stats_expect_response_bytes = false;
  opts.failure_mode_allow = false;
  opts.timeout_ms = 1;
  opts.status_on_error_code = 503;
  ext_authz_grpc_status_ = LoggingTestFilterConfig::UNAVAILABLE;
  initializeConfig(opts);

  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("503", response_->headers().getStatusValue());

  cleanup();
}

// Test that a DENIED response with a body from the authorization service is truncated if the body
// size is larger than max_denied_response_body_bytes.
TEST_P(ExtAuthzGrpcIntegrationTest, DeniedResponseWithBodyTruncation) {
  GrpcInitializeConfigOpts opts;
  opts.max_denied_response_body_bytes = 10;
  ext_authz_grpc_status_ = LoggingTestFilterConfig::PERMISSION_DENIED;
  initializeConfig(opts);

  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);

  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));

  ext_authz_request_->startGrpcStream();
  envoy::service::auth::v3::CheckResponse check_response;
  check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::PermissionDenied);
  check_response.mutable_denied_response()->set_body(
      "this-is-a-long-body-that-should-be-truncated");
  ext_authz_request_->sendGrpcMessage(check_response);
  ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("403", response_->headers().getStatusValue());
  EXPECT_EQ("this-is-a-", response_->body()); // Truncated to 10 bytes

  cleanup();
}

TEST_P(ExtAuthzGrpcIntegrationTest, Retry) {
  if (clientType() == Grpc::ClientType::GoogleGrpc) {
    GTEST_SKIP() << "Retry is only supported for Envoy gRPC";
  }

  GrpcInitializeConfigOpts opts;
  opts.retry_5xx = true;
  initializeConfig(opts);

  // Use h1, set up the test.
  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  // Start a client connection and request.
  initiateClientConnection(0);

  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));
  Http::TestResponseHeaderMapImpl response_headers{{":status", "503"}};
  ext_authz_request_->encodeHeaders(response_headers, true);

  // After the first failure, a second request is expected due to configured retries.
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1),
                         true /*connection_already_established*/);
  sendExtAuthzResponse(Headers{}, Headers{}, Headers{}, Http::TestRequestHeaderMapImpl{},
                       Http::TestRequestHeaderMapImpl{}, Headers{}, Headers{}, Headers{},
                       Headers{});
  waitForSuccessfulUpstreamResponse("200");

  // Verify retry stats are incremented correctly.
  test_server_->waitForCounter("cluster.ext_authz_cluster.upstream_rq_retry", Ge(1));
  test_server_->waitForCounter("cluster.ext_authz_cluster.upstream_rq_total", Ge(2));

  cleanup();
}

// Test behavior when validate_mutations is true & side stream provides invalid mutations (should
// respond downstream with HTTP 500 Internal Server Error).
TEST_P(ExtAuthzGrpcIntegrationTest, ValidateMutations) {
  GrpcInitializeConfigOpts opts;
  opts.validate_mutations = true;
  initializeConfig(opts);

  // Use h1, set up the test.
  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  // Start a client connection and request.
  initiateClientConnection(0);

  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));
  sendExtAuthzResponse({{"invalid-\nheader-\nname", "blah"}}, {}, {}, {}, {}, {}, {}, {});

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("500", response_->headers().getStatusValue());
  test_server_->waitForCounter("cluster.cluster_0.ext_authz.invalid", Eq(1));

  cleanup();
}

TEST_P(ExtAuthzGrpcIntegrationTest, ValidateMutationsSentinelAppendAction) {
  GrpcInitializeConfigOpts opts;
  opts.validate_mutations = true;
  initializeConfig(opts);

  // Use h1, set up the test.
  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  // Start a client connection and request.
  initiateClientConnection(0);
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));
  sendExtAuthzResponse({}, {}, {}, {}, {}, {}, {}, {}, {},
                       /*add_sentinel_header_append_action=*/true);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("500", response_->headers().getStatusValue());
  test_server_->waitForCounter("cluster.cluster_0.ext_authz.invalid", Eq(1));

  cleanup();
}

// Ignore invalid header append actions when validate_mutations is false.
TEST_P(ExtAuthzGrpcIntegrationTest, NoValidateMutationsSentinelAppendAction) {
  GrpcInitializeConfigOpts opts;
  opts.validate_mutations = false;
  initializeConfig(opts);

  // Use h1, set up the test.
  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  // Start a client connection and request.
  initiateClientConnection(0);

  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));
  sendExtAuthzResponse({}, {}, {}, {}, {}, {}, {}, {}, {},
                       /*add_sentinel_header_append_action=*/true);
  waitForSuccessfulUpstreamResponse("200");
  cleanup();
}

TEST_P(ExtAuthzGrpcIntegrationTest, TimeoutFailOpen) {
  GrpcInitializeConfigOpts init_opts;
  init_opts.stats_expect_response_bytes = false;
  init_opts.failure_mode_allow = true;
  init_opts.timeout_ms = 1;
  ext_authz_grpc_status_ = LoggingTestFilterConfig::UNAVAILABLE;
  initializeConfig(init_opts);

  // Use h1, set up the test.
  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  // Start a client connection and request.
  initiateClientConnection(0);

  // Do not sendExtAuthzResponse(). Envoy should eventually proxy the request upstream as if the
  // authz service approved the request.
  WaitForSuccessfulUpstreamResponseOpts upstream_opts;
  upstream_opts.failure_mode_allowed_header = true;
  waitForSuccessfulUpstreamResponse("200", upstream_opts);

  test_server_->waitForCounter("http.config_test.ext_authz.error", Eq(1));
  test_server_->waitForCounter("http.config_test.ext_authz.failure_mode_allowed", Eq(1));

  cleanup();
}

TEST_P(ExtAuthzGrpcIntegrationTest, FailureModeAllowNonUtf8) {
  // Set up ext_authz filter.
  GrpcInitializeConfigOpts opts;
  opts.disable_with_metadata = false;
  opts.failure_mode_allow = true;
  initializeConfig(opts);

  // Use h1, set up the test.
  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  // Start a client connection and request.
  auto conn = makeClientConnection(lookupPort("http"));
  codec_client_ = makeHttpConnection(std::move(conn));

  std::string invalid_unicode("valid_prefix");
  invalid_unicode.append(1, char(0xc3));
  invalid_unicode.append(1, char(0x28));
  invalid_unicode.append("valid_suffix");
  Http::TestRequestHeaderMapImpl headers{
      {":method", "POST"},
      {":path", "/test"},
      {":scheme", "http"},
      {":authority", "host"},
      {"x-bypass", invalid_unicode},
      {"allowed-prefix-one", "one"},
      {"allowed-prefix-two", "two"},
      {"allowed-prefix-denied", "denied"},
      {"not-allowed", "nope"},
      {"x-duplicate", "one"},
      {"x-duplicate", "two"},
      {"x-duplicate", "three"},
      {"regex-food", "food"},
      {"regex-fool", "fool"},
      {"disallow-mutation-downstream-req", "authz resp cannot set or append to this header"}};

  response_ = codec_client_->makeRequestWithBody(headers, {});

  // Wait for the ext_authz request as a result of the client request.
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));

  // Send back an ext_authz response with response_headers_to_add set.
  sendExtAuthzResponse(
      Headers{}, Headers{}, Headers{}, Http::TestRequestHeaderMapImpl{},
      Http::TestRequestHeaderMapImpl{},
      Headers{{"downstream2", "downstream-should-see-me"}, {"set-cookie", "cookie2=gingerbread"}},
      Headers{{"replaceable", "by-ext-authz"}}, Headers{}, Headers{});

  // Wait for the upstream response.
  waitForSuccessfulUpstreamResponse("200");

  EXPECT_EQ(Http::HeaderUtility::getAllOfHeaderAsString(response_->headers(),
                                                        Http::LowerCaseString("set-cookie"))
                .result()
                .value(),
            "cookie1=snickerdoodle,cookie2=gingerbread");

  // Verify the response is HTTP 200 with the header from `response_headers_to_add` above.
  const std::string expected_body(response_size_, 'a');
  verifyResponse(std::move(response_), "200",
                 Http::TestResponseHeaderMapImpl{{":status", "200"},
                                                 {"downstream2", "downstream-should-see-me"},
                                                 {"replaceable", "by-ext-authz"}},
                 expected_body);
  cleanup();
}

TEST_P(ExtAuthzGrpcIntegrationTest, FilterStatsAreTagged) {
  initializeConfig();
  setDownstreamProtocol(Http::CodecType::HTTP1);
  initialize();

  initiateClientConnection(0);
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));
  sendExtAuthzResponse({}, {}, {}, {}, {}, {}, {}, {});
  waitForSuccessfulUpstreamResponse("200");
  test_server_->waitForCounter("http.config_test.ext_authz.ok", Eq(1));

  // The filter's own stats live in the connection manager's scope and carry its prefix as a tag;
  // the stats charged to the upstream cluster carry the cluster's name instead.
  Stats::TestUtil::expectStatTags(
      *test_server_, "http.config_test.ext_authz.ok", "http.ext_authz.ok",
      {{Config::TagNames::get().HTTP_CONN_MANAGER_PREFIX, "config_test"}});
  Stats::TestUtil::expectStatTags(*test_server_, "cluster.cluster_0.ext_authz.ok",
                                  "cluster.ext_authz.ok",
                                  {{Config::TagNames::get().CLUSTER_NAME, "cluster_0"}});

  cleanup();
}

TEST_P(ExtAuthzGrpcIntegrationTest, FilterStatsWithStatPrefixAreTagged) {
  GrpcInitializeConfigOpts opts;
  opts.stat_prefix = "waf";
  initializeConfig(opts);
  setDownstreamProtocol(Http::CodecType::HTTP1);
  initialize();

  initiateClientConnection(0);
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));
  sendExtAuthzResponse({}, {}, {}, {}, {}, {}, {}, {});
  waitForSuccessfulUpstreamResponse("200");
  test_server_->waitForCounter("http.config_test.ext_authz.waf.ok", Eq(1));

  // The filter's optional stat prefix stays a segment of the flat names and is a tag of its own.
  Stats::TestUtil::expectStatTags(
      *test_server_, "http.config_test.ext_authz.waf.ok", "http.ext_authz.ok",
      {{Config::TagNames::get().HTTP_CONN_MANAGER_PREFIX, "config_test"},
       {Config::TagNames::get().EXT_AUTHZ_PREFIX, "waf"}});
  Stats::TestUtil::expectStatTags(*test_server_, "cluster.cluster_0.ext_authz.waf.ok",
                                  "cluster.ext_authz.ok",
                                  {{Config::TagNames::get().CLUSTER_NAME, "cluster_0"},
                                   {Config::TagNames::get().EXT_AUTHZ_PREFIX, "waf"}});

  cleanup();
}

INSTANTIATE_TEST_SUITE_P(IpVersions, ExtAuthzHttpIntegrationTest,
                         testing::Combine(ValuesIn(TestEnvironment::getIpVersionsForTest()),
                                          testing::Bool()),
                         ExtAuthzHttpIntegrationTest::testParamsToString);

// Verifies that by default HTTP service uses the case-sensitive string matcher
// (uses legacy config for allowed_headers).
TEST_P(ExtAuthzHttpIntegrationTest,
       DEPRECATED_FEATURE_TEST(LegacyDefaultCaseSensitiveStringMatcher)) {
  setup();
  const auto header_entry = ext_authz_request_->headers().get(case_sensitive_header_name_);
  ASSERT_TRUE(header_entry.empty());
}

// (uses legacy config for allowed_headers).
TEST_P(ExtAuthzHttpIntegrationTest, DEPRECATED_FEATURE_TEST(LegacyDirectReponse)) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* virtual_hosts = hcm.mutable_route_config()->mutable_virtual_hosts(0);
        virtual_hosts->mutable_routes(0)->clear_route();
        envoy::config::route::v3::Route* route = virtual_hosts->mutable_routes(0);
        route->mutable_direct_response()->set_status(204);
      });

  initializeConfig();
  HttpIntegrationTest::initialize();
  initiateClientConnection();
  waitForExtAuthzRequest();
  sendExtAuthzResponse();

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("204", response_->headers().Status()->value().getStringView());
}

// (uses legacy config for allowed_headers).
TEST_P(ExtAuthzHttpIntegrationTest, DEPRECATED_FEATURE_TEST(LegacyRedirectResponse)) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* virtual_hosts = hcm.mutable_route_config()->mutable_virtual_hosts(0);
        virtual_hosts->mutable_routes(0)->clear_route();
        envoy::config::route::v3::Route* route = virtual_hosts->mutable_routes(0);
        route->mutable_redirect()->set_path_redirect("/redirect");
      });

  initializeConfig();
  HttpIntegrationTest::initialize();
  initiateClientConnection();
  waitForExtAuthzRequest();
  sendExtAuthzResponse();

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("301", response_->headers().Status()->value().getStringView());
  EXPECT_EQ("http://host/redirect", response_->headers().getLocationValue());
}

// Verifies that by default HTTP service uses the case-sensitive string matcher
// (uses new config for allowed_headers).
TEST_P(ExtAuthzHttpIntegrationTest, DefaultCaseSensitiveStringMatcher) {
  setup(false);
  const auto header_entry = ext_authz_request_->headers().get(case_sensitive_header_name_);
  ASSERT_TRUE(header_entry.empty());
}

// Verifies that "X-Forwarded-For" header is unmodified.
TEST_P(ExtAuthzHttpIntegrationTest, UnmodifiedForwardedForHeader) {
  setup(false);
  EXPECT_THAT(ext_authz_request_->headers(), ContainsHeader("x-forwarded-for", "1.2.3.4"));
}

// Verifies that by default HTTP service uses the case-sensitive string matcher
// (uses new config for allowed_headers).
TEST_P(ExtAuthzHttpIntegrationTest, Body) {
  client_request_body_ = "the request body";
  setup(false);
  EXPECT_EQ(ext_authz_request_->body().toString(), client_request_body_);
}

TEST_P(ExtAuthzHttpIntegrationTest, BodyNonUtf8) {
  client_request_body_ = "valid_prefix";
  client_request_body_.append(1, char(0xc3));
  client_request_body_.append(1, char(0x28));
  client_request_body_.append("valid_suffix");
  setup(false);
  EXPECT_EQ(ext_authz_request_->body().toString(), client_request_body_);
}

// (uses new config for allowed_headers).
TEST_P(ExtAuthzHttpIntegrationTest, DirectReponse) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* virtual_hosts = hcm.mutable_route_config()->mutable_virtual_hosts(0);
        virtual_hosts->mutable_routes(0)->clear_route();
        envoy::config::route::v3::Route* route = virtual_hosts->mutable_routes(0);
        route->mutable_direct_response()->set_status(204);
      });

  initializeConfig(false);
  HttpIntegrationTest::initialize();
  initiateClientConnection();
  waitForExtAuthzRequest();
  sendExtAuthzResponse();

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("204", response_->headers().Status()->value().getStringView());
}

// Test exceeding the async client buffer limit.
TEST_P(ExtAuthzHttpIntegrationTest, ErrorReponseWithDefultBufferLimit) {
  initializeConfig(false, /*failure_mode_allow=*/false);
  config_helper_.addRuntimeOverride("http.async_response_buffer_limit", "1024");

  HttpIntegrationTest::initialize();
  initiateClientConnection();
  waitForExtAuthzRequest();

  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "200"},
      {"baz", "baz"},
      {"bat", "bar"},
      {"x-append-bat", "append-foo"},
      {"x-append-bat", "append-bar"},
      {"x-envoy-auth-headers-to-remove", "remove-me"},
  };
  ext_authz_request_->encodeHeaders(response_headers, false);
  ext_authz_request_->encodeData(2048, true);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  // A forbidden response since the onFailure is called due to the async client buffer limit.
  EXPECT_EQ("403", response_->headers().Status()->value().getStringView());
}

// (uses new config for allowed_headers).
TEST_P(ExtAuthzHttpIntegrationTest, RedirectResponse) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* virtual_hosts = hcm.mutable_route_config()->mutable_virtual_hosts(0);
        virtual_hosts->mutable_routes(0)->clear_route();
        envoy::config::route::v3::Route* route = virtual_hosts->mutable_routes(0);
        route->mutable_redirect()->set_path_redirect("/redirect");
      });

  initializeConfig(false);
  HttpIntegrationTest::initialize();
  initiateClientConnection();
  waitForExtAuthzRequest();
  sendExtAuthzResponse();

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("301", response_->headers().Status()->value().getStringView());
  EXPECT_EQ("http://host/redirect", response_->headers().getLocationValue());
}

TEST_P(ExtAuthzHttpIntegrationTest, TimeoutFailClosed) {
  initializeConfig(false, /*failure_mode_allow=*/false, /*timeout_ms=*/1);
  HttpIntegrationTest::initialize();
  initiateClientConnection();

  // Do not sendExtAuthzResponse(). Envoy should reject the request after 1 second.
  ASSERT_TRUE(response_->waitForEndStream(Envoy::Seconds(10)));
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("403", response_->headers().getStatusValue()); // Unauthorized status.

  cleanup();
}

TEST_P(ExtAuthzHttpIntegrationTest, TimeoutFailOpen) {
  initializeConfig(false, /*failure_mode_allow=*/true, /*timeout_ms=*/1);
  HttpIntegrationTest::initialize();
  initiateClientConnection();

  // Do not sendExtAuthzResponse(). Envoy should eventually proxy the request upstream as if the
  // authz service approved the request.
  AssertionResult result =
      fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_);
  RELEASE_ASSERT(result, result.message());
  result = upstream_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  EXPECT_THAT(upstream_request_->headers(),
              ContainsHeader("x-envoy-auth-failure-mode-allowed", "true"));

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("200", response_->headers().getStatusValue());

  cleanup();
}

// Test that HTTP ext_authz call failure respects status_on_error configuration.
TEST_P(ExtAuthzHttpIntegrationTest, HttpCallFailureUsesStatusOnError) {
  initializeConfig(false, /*failure_mode_allow=*/false, /*timeout_ms=*/1,
                   /*status_on_error_code=*/503);
  HttpIntegrationTest::initialize();
  initiateClientConnection();

  // Do not sendExtAuthzResponse(). Envoy should reject with configured status_on_error.
  ASSERT_TRUE(response_->waitForEndStream(Envoy::Seconds(10)));
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("503", response_->headers().getStatusValue());

  cleanup();
}

// Test that HTTP ext_authz 5xx response respects status_on_error configuration.
TEST_P(ExtAuthzHttpIntegrationTest, Http5xxResponseUsesStatusOnError) {
  initializeConfig(false, /*failure_mode_allow=*/false, /*timeout_ms=*/300000,
                   /*status_on_error_code=*/503);
  HttpIntegrationTest::initialize();
  initiateClientConnection();
  waitForExtAuthzRequest();

  // Send a 5xx response from ext_authz server.
  Http::TestResponseHeaderMapImpl response_headers{{":status", "500"}};
  ext_authz_request_->encodeHeaders(response_headers, true);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("503", response_->headers().getStatusValue());

  cleanup();
}

// Test that with propagate_error_response set, a 5xx response from the HTTP ext_authz server
// reaches the client with its status code, body and headers instead of status_on_error.
TEST_P(ExtAuthzHttpIntegrationTest, Http5xxResponsePropagatedToClient) {
  initializeConfig(false, /*failure_mode_allow=*/false, /*timeout_ms=*/300000,
                   /*status_on_error_code=*/403, /*propagate_error_response=*/true);
  HttpIntegrationTest::initialize();
  initiateClientConnection();
  waitForExtAuthzRequest();

  const std::string body{"authorization backend unavailable"};
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "503"},
      {"content-length", absl::StrCat(body.size())},
      {"x-error-detail", "backend down"},
      {"x-envoy-auth-headers-to-remove", "x-error-detail"},
  };
  ext_authz_request_->encodeHeaders(response_headers, false);
  ext_authz_request_->encodeData(body, true);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("503", response_->headers().getStatusValue());
  EXPECT_EQ(body, response_->body());
  EXPECT_EQ(absl::StrCat(body.size()), response_->headers().getContentLengthValue());
  EXPECT_THAT(response_->headers(), ContainsHeader("x-error-detail", "backend down"));
  EXPECT_TRUE(response_->headers()
                  .get(Http::LowerCaseString("x-envoy-auth-headers-to-remove"))
                  .empty());
  test_server_->waitForCounter("http.config_test.ext_authz.error", Eq(1));

  cleanup();
}

// Test that propagate_error_response leaves failure_mode_allow in charge of a 5xx response, so
// the request still reaches the upstream.
TEST_P(ExtAuthzHttpIntegrationTest, Http5xxResponsePropagatedFailOpen) {
  initializeConfig(false, /*failure_mode_allow=*/true, /*timeout_ms=*/300000,
                   /*status_on_error_code=*/0, /*propagate_error_response=*/true);
  HttpIntegrationTest::initialize();
  initiateClientConnection();
  waitForExtAuthzRequest();

  ext_authz_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, false);
  ext_authz_request_->encodeData("authorization backend unavailable", true);

  AssertionResult result =
      fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_);
  RELEASE_ASSERT(result, result.message());
  result = upstream_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());
  EXPECT_THAT(upstream_request_->headers(),
              ContainsHeader("x-envoy-auth-failure-mode-allowed", "true"));

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("200", response_->headers().getStatusValue());

  cleanup();
}

// Test that propagate_error_response leaves the router's own 504 for a timed-out check alone, so
// the client still gets status_on_error with no body.
TEST_P(ExtAuthzHttpIntegrationTest, Http5xxPropagationTimeoutUsesStatusOnError) {
  initializeConfig(false, /*failure_mode_allow=*/false, /*timeout_ms=*/1,
                   /*status_on_error_code=*/0, /*propagate_error_response=*/true);
  HttpIntegrationTest::initialize();
  initiateClientConnection();

  // Do not sendExtAuthzResponse(). The check times out and the router answers it with a 504.
  ASSERT_TRUE(response_->waitForEndStream(Envoy::Seconds(10)));
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("403", response_->headers().getStatusValue());
  EXPECT_EQ("", response_->body());

  cleanup();
}

// Test that propagate_error_response leaves a timed-out check to failure_mode_allow, so the
// request still reaches the upstream.
TEST_P(ExtAuthzHttpIntegrationTest, Http5xxPropagationTimeoutFailOpen) {
  initializeConfig(false, /*failure_mode_allow=*/true, /*timeout_ms=*/1,
                   /*status_on_error_code=*/0, /*propagate_error_response=*/true);
  HttpIntegrationTest::initialize();
  initiateClientConnection();

  AssertionResult result =
      fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_);
  RELEASE_ASSERT(result, result.message());
  result = upstream_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());
  EXPECT_THAT(upstream_request_->headers(),
              ContainsHeader("x-envoy-auth-failure-mode-allowed", "true"));

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("200", response_->headers().getStatusValue());

  cleanup();
}

// Verifies that headers from a denied authorization response (non-200s) are properly
// forwarded to the client when allowed_client_headers is configured.
TEST_P(ExtAuthzHttpIntegrationTest, DeniedResponseHeadersForwarding) {
  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
    ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
    ext_authz_cluster->set_name("ext_authz");

    const std::string ext_authz_config = R"EOF(
    http_service:
      server_uri:
        uri: "ext_authz:9000"
        cluster: "ext_authz"
        timeout: 300s
      authorization_response:
        allowed_client_headers:
          patterns:
          - exact: "location"
            ignore_case: true
          - exact: "set-cookie"
            ignore_case: true
          - exact: "cache-control"
            ignore_case: true
          - exact: "x-custom-denied-header"
            ignore_case: true
    failure_mode_allow: false
    )EOF";
    TestUtility::loadFromYaml(ext_authz_config, proto_config_);
    proto_config_.set_encode_raw_headers(encodeRawHeaders());

    envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter ext_authz_filter;
    ext_authz_filter.set_name("envoy.filters.http.ext_authz");
    std::ignore = ext_authz_filter.mutable_typed_config()->PackFrom(proto_config_);

    config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(ext_authz_filter));
  });

  HttpIntegrationTest::initialize();

  auto conn = makeClientConnection(lookupPort("http"));
  codec_client_ = makeHttpConnection(std::move(conn));
  response_ = codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
      {":method", "GET"},
      {":path", "/"},
      {":scheme", "http"},
      {":authority", "host"},
  });

  AssertionResult result =
      fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, fake_ext_authz_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request_);
  RELEASE_ASSERT(result, result.message());
  result = ext_authz_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Send a 302 redirect response with headers that should be forwarded to the client.
  Http::TestResponseHeaderMapImpl ext_authz_response_headers{
      {":status", "302"},
      {"location", "https://auth.example.com/login?redirect=https://app.example.com/"},
      {"set-cookie", "session=abc123; Path=/; HttpOnly; Secure"},
      {"cache-control", "no-cache, no-store"},
      {"x-custom-denied-header", "custom-value"},
      {"x-should-not-forward", "this-header-should-not-appear"},
  };
  ext_authz_request_->encodeHeaders(ext_authz_response_headers, false);
  ext_authz_request_->encodeData("Found", true);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());

  // Verify the response status is 302.
  EXPECT_EQ("302", response_->headers().getStatusValue());

  // Verify that allowed_client_headers are forwarded to the client.
  EXPECT_EQ("https://auth.example.com/login?redirect=https://app.example.com/",
            response_->headers().getLocationValue());
  EXPECT_EQ(
      "session=abc123; Path=/; HttpOnly; Secure",
      response_->headers().get(Http::LowerCaseString("set-cookie"))[0]->value().getStringView());
  EXPECT_EQ(
      "no-cache, no-store",
      response_->headers().get(Http::LowerCaseString("cache-control"))[0]->value().getStringView());
  EXPECT_EQ("custom-value", response_->headers()
                                .get(Http::LowerCaseString("x-custom-denied-header"))[0]
                                ->value()
                                .getStringView());

  // Verify that headers not in allowed_client_headers are not forwarded.
  EXPECT_TRUE(response_->headers().get(Http::LowerCaseString("x-should-not-forward")).empty());

  // Verify the body is forwarded.
  EXPECT_EQ("Found", response_->body());

  test_server_->waitForCounter("http.config_test.ext_authz.denied", Eq(1));

  cleanup();
}

// Verifies that multiple set-cookie headers from a denied authorization response are properly
// forwarded to the client.
TEST_P(ExtAuthzHttpIntegrationTest, DeniedResponseMultipleSetCookieHeaders) {
  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
    ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
    ext_authz_cluster->set_name("ext_authz");

    const std::string ext_authz_config = R"EOF(
    http_service:
      server_uri:
        uri: "ext_authz:9000"
        cluster: "ext_authz"
        timeout: 300s
      authorization_response:
        allowed_client_headers:
          patterns:
          - exact: "set-cookie"
            ignore_case: true
    failure_mode_allow: false
    )EOF";
    TestUtility::loadFromYaml(ext_authz_config, proto_config_);
    proto_config_.set_encode_raw_headers(encodeRawHeaders());

    envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter ext_authz_filter;
    ext_authz_filter.set_name("envoy.filters.http.ext_authz");
    std::ignore = ext_authz_filter.mutable_typed_config()->PackFrom(proto_config_);

    config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(ext_authz_filter));
  });

  HttpIntegrationTest::initialize();

  auto conn = makeClientConnection(lookupPort("http"));
  codec_client_ = makeHttpConnection(std::move(conn));
  response_ = codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
      {":method", "GET"},
      {":path", "/"},
      {":scheme", "http"},
      {":authority", "host"},
  });

  AssertionResult result =
      fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, fake_ext_authz_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request_);
  RELEASE_ASSERT(result, result.message());
  result = ext_authz_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Send a 401 response with multiple set-cookie headers.
  Http::TestResponseHeaderMapImpl ext_authz_response_headers{{":status", "401"}};
  ext_authz_response_headers.addCopy(Http::LowerCaseString("set-cookie"),
                                     "csrf_token=xyz789; Path=/; Secure");
  ext_authz_response_headers.addCopy(Http::LowerCaseString("set-cookie"),
                                     "session_hint=expired; Path=/; Max-Age=0");
  ext_authz_request_->encodeHeaders(ext_authz_response_headers, true);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());

  // Verify the response status is 401.
  EXPECT_EQ("401", response_->headers().getStatusValue());

  // Verify that multiple set-cookie headers are forwarded.
  const auto set_cookie_headers = response_->headers().get(Http::LowerCaseString("set-cookie"));
  EXPECT_EQ(2, set_cookie_headers.size());

  cleanup();
}

// Verifies that headers from a successful authorization response are properly
// forwarded to the client when allowed_client_headers_on_success is configured.
TEST_P(ExtAuthzHttpIntegrationTest, SuccessResponseHeadersForwarding) {
  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
    ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
    ext_authz_cluster->set_name("ext_authz");

    const std::string ext_authz_config = R"EOF(
    http_service:
      server_uri:
        uri: "ext_authz:9000"
        cluster: "ext_authz"
        timeout: 300s
      authorization_response:
        allowed_client_headers_on_success:
          patterns:
          - exact: "set-cookie"
            ignore_case: true
          - exact: "x-custom-success-header"
            ignore_case: true
          - exact: "cache-control"
            ignore_case: true
    failure_mode_allow: false
    )EOF";
    TestUtility::loadFromYaml(ext_authz_config, proto_config_);
    proto_config_.set_encode_raw_headers(encodeRawHeaders());

    envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter ext_authz_filter;
    ext_authz_filter.set_name("envoy.filters.http.ext_authz");
    std::ignore = ext_authz_filter.mutable_typed_config()->PackFrom(proto_config_);

    config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(ext_authz_filter));
  });

  HttpIntegrationTest::initialize();

  auto conn = makeClientConnection(lookupPort("http"));
  codec_client_ = makeHttpConnection(std::move(conn));
  response_ = codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
      {":method", "GET"},
      {":path", "/"},
      {":scheme", "http"},
      {":authority", "host"},
  });

  AssertionResult result =
      fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, fake_ext_authz_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request_);
  RELEASE_ASSERT(result, result.message());
  result = ext_authz_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Send a 200 OK response with headers that should be forwarded to the client.
  Http::TestResponseHeaderMapImpl ext_authz_response_headers{
      {":status", "200"},
      {"set-cookie", "session=abc123; Path=/; HttpOnly; Secure"},
      {"x-custom-success-header", "custom-value"},
      {"cache-control", "private, max-age=3600"},
      {"x-should-not-forward", "this-header-should-not-appear"},
  };
  ext_authz_request_->encodeHeaders(ext_authz_response_headers, true);

  // Wait for the request to be forwarded to upstream.
  result = fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_);
  RELEASE_ASSERT(result, result.message());
  result = upstream_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Send upstream response.
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());

  // Verify the response status is 200.
  EXPECT_EQ("200", response_->headers().getStatusValue());

  // Verify that allowed_client_headers_on_success are forwarded to the client.
  EXPECT_EQ(
      "session=abc123; Path=/; HttpOnly; Secure",
      response_->headers().get(Http::LowerCaseString("set-cookie"))[0]->value().getStringView());
  EXPECT_EQ("custom-value", response_->headers()
                                .get(Http::LowerCaseString("x-custom-success-header"))[0]
                                ->value()
                                .getStringView());
  EXPECT_EQ(
      "private, max-age=3600",
      response_->headers().get(Http::LowerCaseString("cache-control"))[0]->value().getStringView());

  // Verify that headers not in allowed_client_headers_on_success are not forwarded.
  EXPECT_TRUE(response_->headers().get(Http::LowerCaseString("x-should-not-forward")).empty());

  cleanup();
}

// Verifies that multiple set-cookie headers from a successful authorization response are properly
// forwarded to the client.
TEST_P(ExtAuthzHttpIntegrationTest, SuccessResponseMultipleSetCookieHeaders) {
  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
    ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
    ext_authz_cluster->set_name("ext_authz");

    const std::string ext_authz_config = R"EOF(
    http_service:
      server_uri:
        uri: "ext_authz:9000"
        cluster: "ext_authz"
        timeout: 300s
      authorization_response:
        allowed_client_headers_on_success:
          patterns:
          - exact: "set-cookie"
            ignore_case: true
    failure_mode_allow: false
    )EOF";
    TestUtility::loadFromYaml(ext_authz_config, proto_config_);
    proto_config_.set_encode_raw_headers(encodeRawHeaders());

    envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter ext_authz_filter;
    ext_authz_filter.set_name("envoy.filters.http.ext_authz");
    std::ignore = ext_authz_filter.mutable_typed_config()->PackFrom(proto_config_);

    config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(ext_authz_filter));
  });

  HttpIntegrationTest::initialize();

  auto conn = makeClientConnection(lookupPort("http"));
  codec_client_ = makeHttpConnection(std::move(conn));
  response_ = codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
      {":method", "GET"},
      {":path", "/"},
      {":scheme", "http"},
      {":authority", "host"},
  });

  AssertionResult result =
      fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, fake_ext_authz_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request_);
  RELEASE_ASSERT(result, result.message());
  result = ext_authz_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Send a 200 OK response with multiple set-cookie headers.
  Http::TestResponseHeaderMapImpl ext_authz_response_headers{{":status", "200"}};
  ext_authz_response_headers.addCopy(Http::LowerCaseString("set-cookie"),
                                     "session=abc123; Path=/; HttpOnly; Secure");
  ext_authz_response_headers.addCopy(Http::LowerCaseString("set-cookie"),
                                     "user=john; Path=/; Max-Age=3600");
  ext_authz_request_->encodeHeaders(ext_authz_response_headers, true);

  // Wait for the request to be forwarded to upstream.
  result = fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_);
  RELEASE_ASSERT(result, result.message());
  result = upstream_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Send upstream response.
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());

  // Verify the response status is 200.
  EXPECT_EQ("200", response_->headers().getStatusValue());

  // Verify that multiple set-cookie headers are forwarded.
  const auto set_cookie_headers = response_->headers().get(Http::LowerCaseString("set-cookie"));
  EXPECT_EQ(2, set_cookie_headers.size());

  cleanup();
}

// Verifies that allowed_client_headers_on_success works independently of allowed_upstream_headers.
// Headers can be forwarded to the client without being forwarded to the upstream.
TEST_P(ExtAuthzHttpIntegrationTest, SuccessClientHeadersIndependentOfUpstreamHeaders) {
  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
    ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
    ext_authz_cluster->set_name("ext_authz");

    // Configure allowed_client_headers_on_success with set-cookie, but do NOT include it
    // in allowed_upstream_headers. The header should still reach the client.
    const std::string ext_authz_config = R"EOF(
    http_service:
      server_uri:
        uri: "ext_authz:9000"
        cluster: "ext_authz"
        timeout: 300s
      authorization_response:
        allowed_upstream_headers:
          patterns:
          - exact: "x-upstream-only"
            ignore_case: true
        allowed_client_headers_on_success:
          patterns:
          - exact: "set-cookie"
            ignore_case: true
          - exact: "x-client-only"
            ignore_case: true
    failure_mode_allow: false
    )EOF";
    TestUtility::loadFromYaml(ext_authz_config, proto_config_);
    proto_config_.set_encode_raw_headers(encodeRawHeaders());

    envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter ext_authz_filter;
    ext_authz_filter.set_name("envoy.filters.http.ext_authz");
    std::ignore = ext_authz_filter.mutable_typed_config()->PackFrom(proto_config_);

    config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(ext_authz_filter));
  });

  HttpIntegrationTest::initialize();

  auto conn = makeClientConnection(lookupPort("http"));
  codec_client_ = makeHttpConnection(std::move(conn));
  response_ = codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
      {":method", "GET"},
      {":path", "/"},
      {":scheme", "http"},
      {":authority", "host"},
  });

  AssertionResult result =
      fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, fake_ext_authz_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request_);
  RELEASE_ASSERT(result, result.message());
  result = ext_authz_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Send a 200 OK response with headers for both upstream and client.
  Http::TestResponseHeaderMapImpl ext_authz_response_headers{
      {":status", "200"},
      {"set-cookie", "session=abc123"},
      {"x-client-only", "client-value"},
      {"x-upstream-only", "upstream-value"},
  };
  ext_authz_request_->encodeHeaders(ext_authz_response_headers, true);

  // Wait for the request to be forwarded to upstream.
  result = fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_);
  RELEASE_ASSERT(result, result.message());
  result = upstream_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Verify upstream receives x-upstream-only but NOT set-cookie or x-client-only.
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-upstream-only", "upstream-value"));
  EXPECT_TRUE(upstream_request_->headers().get(Http::LowerCaseString("set-cookie")).empty());
  EXPECT_TRUE(upstream_request_->headers().get(Http::LowerCaseString("x-client-only")).empty());

  // Send upstream response.
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());

  // Verify the response status is 200.
  EXPECT_EQ("200", response_->headers().getStatusValue());

  // Verify that allowed_client_headers_on_success are forwarded to the client,
  // independent of allowed_upstream_headers.
  EXPECT_EQ(
      "session=abc123",
      response_->headers().get(Http::LowerCaseString("set-cookie"))[0]->value().getStringView());
  EXPECT_EQ(
      "client-value",
      response_->headers().get(Http::LowerCaseString("x-client-only"))[0]->value().getStringView());

  // Verify x-upstream-only is NOT forwarded to client since it's not in
  // allowed_client_headers_on_success.
  EXPECT_TRUE(response_->headers().get(Http::LowerCaseString("x-upstream-only")).empty());

  cleanup();
}

// Verifies that when allowed_client_headers_on_success is not set, no headers from the
// authorization response are forwarded to the client on success.
TEST_P(ExtAuthzHttpIntegrationTest, SuccessNoClientHeadersWhenNotConfigured) {
  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
    ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
    ext_authz_cluster->set_name("ext_authz");

    // Do NOT configure allowed_client_headers_on_success.
    const std::string ext_authz_config = R"EOF(
    http_service:
      server_uri:
        uri: "ext_authz:9000"
        cluster: "ext_authz"
        timeout: 300s
      authorization_response:
        allowed_upstream_headers:
          patterns:
          - exact: "x-upstream-header"
            ignore_case: true
    failure_mode_allow: false
    )EOF";
    TestUtility::loadFromYaml(ext_authz_config, proto_config_);
    proto_config_.set_encode_raw_headers(encodeRawHeaders());

    envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter ext_authz_filter;
    ext_authz_filter.set_name("envoy.filters.http.ext_authz");
    std::ignore = ext_authz_filter.mutable_typed_config()->PackFrom(proto_config_);

    config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(ext_authz_filter));
  });

  HttpIntegrationTest::initialize();

  auto conn = makeClientConnection(lookupPort("http"));
  codec_client_ = makeHttpConnection(std::move(conn));
  response_ = codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
      {":method", "GET"},
      {":path", "/"},
      {":scheme", "http"},
      {":authority", "host"},
  });

  AssertionResult result =
      fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, fake_ext_authz_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request_);
  RELEASE_ASSERT(result, result.message());
  result = ext_authz_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Send a 200 OK response with headers.
  Http::TestResponseHeaderMapImpl ext_authz_response_headers{
      {":status", "200"},
      {"set-cookie", "session=abc123"},
      {"x-upstream-header", "upstream-value"},
  };
  ext_authz_request_->encodeHeaders(ext_authz_response_headers, true);

  // Wait for the request to be forwarded to upstream.
  result = fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_);
  RELEASE_ASSERT(result, result.message());
  result = upstream_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Verify upstream receives x-upstream-header.
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-upstream-header", "upstream-value"));

  // Send upstream response.
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());

  // Verify the response status is 200.
  EXPECT_EQ("200", response_->headers().getStatusValue());

  // Verify that NO headers from authorization response are forwarded to the client
  // since allowed_client_headers_on_success is not configured.
  EXPECT_TRUE(response_->headers().get(Http::LowerCaseString("set-cookie")).empty());
  EXPECT_TRUE(response_->headers().get(Http::LowerCaseString("x-upstream-header")).empty());

  cleanup();
}

// Verifies that when allowed_client_headers is configured with any header, the default headers
// are automatically forwarded to the client on denied responses, as documented in the proto.
TEST_P(ExtAuthzHttpIntegrationTest, DeniedResponseDefaultHeadersAutoIncluded) {
  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
    ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
    ext_authz_cluster->set_name("ext_authz");

    // Only configure set-cookie in allowed_client_headers. Per documentation, Location,
    // Status, Content-Length, and WWW-Authenticate should be automatically included.
    const std::string ext_authz_config = R"EOF(
    http_service:
      server_uri:
        uri: "ext_authz:9000"
        cluster: "ext_authz"
        timeout: 300s
      authorization_response:
        allowed_client_headers:
          patterns:
          - exact: "set-cookie"
            ignore_case: true
    failure_mode_allow: false
    )EOF";
    TestUtility::loadFromYaml(ext_authz_config, proto_config_);
    proto_config_.set_encode_raw_headers(encodeRawHeaders());

    envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter ext_authz_filter;
    ext_authz_filter.set_name("envoy.filters.http.ext_authz");
    std::ignore = ext_authz_filter.mutable_typed_config()->PackFrom(proto_config_);

    config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(ext_authz_filter));
  });

  HttpIntegrationTest::initialize();

  auto conn = makeClientConnection(lookupPort("http"));
  codec_client_ = makeHttpConnection(std::move(conn));
  response_ = codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
      {":method", "GET"},
      {":path", "/"},
      {":scheme", "http"},
      {":authority", "host"},
  });

  AssertionResult result =
      fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, fake_ext_authz_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request_);
  RELEASE_ASSERT(result, result.message());
  result = ext_authz_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Send a 302 redirect response. Location is NOT explicitly in allowed_client_headers,
  // but should be automatically included per documentation.
  Http::TestResponseHeaderMapImpl ext_authz_response_headers{
      {":status", "302"},
      {"location", "https://auth.example.com/login"},
      {"set-cookie", "session=abc123"},
      {"www-authenticate", "Bearer realm=\"example\""},
      {"x-should-not-forward", "this-header-should-not-appear"},
  };
  ext_authz_request_->encodeHeaders(ext_authz_response_headers, true);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());

  // Verify the response status is 302.
  EXPECT_EQ("302", response_->headers().getStatusValue());

  // Verify that set-cookie (explicitly configured) is forwarded.
  EXPECT_EQ(
      "session=abc123",
      response_->headers().get(Http::LowerCaseString("set-cookie"))[0]->value().getStringView());

  // Verify that Location is automatically forwarded even though it's not explicitly configured.
  EXPECT_EQ("https://auth.example.com/login", response_->headers().getLocationValue());

  // Verify that WWW-Authenticate is automatically forwarded.
  EXPECT_EQ("Bearer realm=\"example\"", response_->headers()
                                            .get(Http::LowerCaseString("www-authenticate"))[0]
                                            ->value()
                                            .getStringView());

  // Verify that headers not in allowed_client_headers (and not auto-included) are NOT forwarded.
  EXPECT_TRUE(response_->headers().get(Http::LowerCaseString("x-should-not-forward")).empty());

  cleanup();
}

TEST_P(ExtAuthzHttpIntegrationTest, HttpRetryPolicy) {
  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
    ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
    ext_authz_cluster->set_name("ext_authz");

    const std::string ext_authz_config = R"EOF(
    http_service:
      server_uri:
        uri: "ext_authz:9000"
        cluster: "ext_authz"
        timeout: 300s
      authorization_response:
        allowed_upstream_headers:
          patterns:
          - exact: baz
          - exact: bat
      retry_policy:
        retry_on: "5xx,gateway-error,connect-failure,reset"
        num_retries: 2
        retry_back_off:
          base_interval: 0.01s
          max_interval: 0.1s
    failure_mode_allow: false
    )EOF";
    TestUtility::loadFromYaml(ext_authz_config, proto_config_);
    proto_config_.set_encode_raw_headers(encodeRawHeaders());

    envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter ext_authz_filter;
    ext_authz_filter.set_name("envoy.filters.http.ext_authz");
    std::ignore = ext_authz_filter.mutable_typed_config()->PackFrom(proto_config_);

    config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(ext_authz_filter));
  });

  HttpIntegrationTest::initialize();

  auto conn = makeClientConnection(lookupPort("http"));
  codec_client_ = makeHttpConnection(std::move(conn));
  const auto headers = Http::TestRequestHeaderMapImpl{
      {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}};
  response_ = codec_client_->makeHeaderOnlyRequest(headers);

  // Wait for the first ext_authz request.
  AssertionResult result =
      fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, fake_ext_authz_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request_);
  RELEASE_ASSERT(result, result.message());
  result = ext_authz_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Send a 503 error response to trigger retry.
  Http::TestResponseHeaderMapImpl error_response_headers{{":status", "503"}};
  ext_authz_request_->encodeHeaders(error_response_headers, true);

  // Wait for the retry request to the ext_authz server.
  FakeStreamPtr ext_authz_retry_request;
  result = fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_retry_request);
  RELEASE_ASSERT(result, result.message());
  result = ext_authz_retry_request->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Send a successful response on the retry.
  Http::TestResponseHeaderMapImpl success_response_headers{
      {":status", "200"},
      {"baz", "baz"},
      {"bat", "bar"},
  };
  ext_authz_retry_request->encodeHeaders(success_response_headers, true);

  // The request should now proceed to upstream.
  result = fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_);
  RELEASE_ASSERT(result, result.message());
  result = upstream_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Verify the request was modified by the successful ext_authz response.
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("baz", "baz"));

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("200", response_->headers().getStatusValue());

  cleanup();
}

// Test that user-configured retry_on conditions are respected in HTTP ext_authz.
TEST_P(ExtAuthzHttpIntegrationTest, HttpRetryPolicyRespectedNotOverridden) {
  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
    ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
    ext_authz_cluster->set_name("ext_authz");

    // Configure retry_on with "retriable-4xx" which is not one of the hardcoded values we were
    // setting previously, "5xx,gateway-error,connect-failure,reset".
    // Before the fix, this would be ignored and only 5xx/gateway-error/etc would trigger retries.
    // After the fix, 4XX should trigger a retry as well.
    const std::string ext_authz_config = R"EOF(
    http_service:
      server_uri:
        uri: "ext_authz:9000"
        cluster: "ext_authz"
        timeout: 300s
      authorization_response:
        allowed_upstream_headers:
          patterns:
          - exact: baz
      retry_policy:
        retry_on: "retriable-4xx"
        num_retries: 1
        retry_back_off:
          base_interval: 0.01s
          max_interval: 0.1s
    failure_mode_allow: false
    )EOF";
    TestUtility::loadFromYaml(ext_authz_config, proto_config_);
    proto_config_.set_encode_raw_headers(encodeRawHeaders());

    envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter ext_authz_filter;
    ext_authz_filter.set_name("envoy.filters.http.ext_authz");
    std::ignore = ext_authz_filter.mutable_typed_config()->PackFrom(proto_config_);

    config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(ext_authz_filter));
  });

  HttpIntegrationTest::initialize();

  auto conn = makeClientConnection(lookupPort("http"));
  codec_client_ = makeHttpConnection(std::move(conn));
  const auto headers = Http::TestRequestHeaderMapImpl{
      {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}};
  response_ = codec_client_->makeHeaderOnlyRequest(headers);

  // Wait for the first ext_authz request.
  AssertionResult result =
      fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, fake_ext_authz_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request_);
  RELEASE_ASSERT(result, result.message());
  result = ext_authz_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Send a 409 Conflict error response to trigger retry (retriable-4xx).
  // Before the fixes we made, no retry happens because "retriable-4xx" was overridden by the
  // hardcoded defaults. After the fix, retry should happen because user's "retriable-4xx"
  // gets respected and not overridden.
  Http::TestResponseHeaderMapImpl error_response_headers{{":status", "409"}};
  ext_authz_request_->encodeHeaders(error_response_headers, true);

  // Wait for the retry request to the ext_authz server.
  // This will TIMEOUT before the fixes we made, and SUCCEED after the fixes.
  FakeStreamPtr ext_authz_retry_request;
  result = fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_retry_request);
  RELEASE_ASSERT(result, result.message());
  result = ext_authz_retry_request->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Send a successful response on the retry.
  Http::TestResponseHeaderMapImpl success_response_headers{
      {":status", "200"},
      {"baz", "test-value"},
  };
  ext_authz_retry_request->encodeHeaders(success_response_headers, true);

  // The request should now proceed to upstream.
  result = fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_);
  RELEASE_ASSERT(result, result.message());
  result = upstream_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  // Verify the request was modified by the successful ext_authz response.
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("baz", "test-value"));

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("200", response_->headers().getStatusValue());

  cleanup();
}

class ExtAuthzLocalReplyIntegrationTest : public HttpIntegrationTest,
                                          public TestWithParam<Network::Address::IpVersion> {
public:
  ExtAuthzLocalReplyIntegrationTest() : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam()) {}

  void createUpstreams() override {
    HttpIntegrationTest::createUpstreams();
    addFakeUpstream(Http::CodecType::HTTP1);
  }

  void cleanup() {
    cleanupExtAuthzConnection(fake_ext_authz_connection_);
    cleanupUpstreamAndDownstream();
  }

  FakeHttpConnectionPtr fake_ext_authz_connection_;
};

INSTANTIATE_TEST_SUITE_P(IpVersions, ExtAuthzLocalReplyIntegrationTest,
                         ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// This integration test uses ext_authz combined with `local_reply_config`.
// * If ext_authz response status is 401; its response headers and body are sent to the client.
// * But if `local_reply_config` is specified, the response body and its content-length and type
//   are controlled by the `local_reply_config`.
// This integration test verifies that content-type and content-length generated
// from `local_reply_config` are not overridden by ext_authz response.
TEST_P(ExtAuthzLocalReplyIntegrationTest, DeniedHeaderTest) {
  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
    ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
    ext_authz_cluster->set_name("ext_authz");

    envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config;
    const std::string ext_authz_config = R"EOF(
  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"
      timeout: 300s
  )EOF";
    TestUtility::loadFromYaml(ext_authz_config, proto_config);

    envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter ext_authz_filter;
    ext_authz_filter.set_name("envoy.filters.http.ext_authz");
    std::ignore = ext_authz_filter.mutable_typed_config()->PackFrom(proto_config);
    config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(ext_authz_filter));
  });

  const std::string local_reply_yaml = R"EOF(
body_format:
  json_format:
    code: "%RESPONSE_CODE%"
    message: "%LOCAL_REPLY_BODY%"
  )EOF";
  envoy::extensions::filters::network::http_connection_manager::v3::LocalReplyConfig
      local_reply_config;
  TestUtility::loadFromYaml(local_reply_yaml, local_reply_config);
  config_helper_.setLocalReply(local_reply_config);

  HttpIntegrationTest::initialize();

  auto conn = makeClientConnection(lookupPort("http"));
  codec_client_ = makeHttpConnection(std::move(conn));
  auto response = codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
      {":method", "GET"},
      {":path", "/"},
      {":scheme", "http"},
      {":authority", "host"},
  });

  AssertionResult result =
      fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, fake_ext_authz_connection_);
  RELEASE_ASSERT(result, result.message());
  FakeStreamPtr ext_authz_request;
  result = fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request);
  RELEASE_ASSERT(result, result.message());
  result = ext_authz_request->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  Http::TestResponseHeaderMapImpl ext_authz_response_headers{
      {":status", "401"},
      {"content-type", "fake-type"},
  };
  ext_authz_request->encodeHeaders(ext_authz_response_headers, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());

  EXPECT_EQ("401", response->headers().Status()->value().getStringView());
  // Without fixing the bug, "content-type" and "content-length" are overridden by the ext_authz
  // responses as its "content-type: fake-type" and "content-length: 0".
  EXPECT_EQ("application/json", response->headers().ContentType()->value().getStringView());
  EXPECT_EQ("26", response->headers().ContentLength()->value().getStringView());

  const std::string expected_body = R"({
      "code": 401,
      "message": ""
})";
  EXPECT_TRUE(TestUtility::jsonStringEqual(response->body(), expected_body));

  cleanup();
}

// This will trigger the http async client sendLocalReply since the websocket upgrade failed.
// Verify that there is no response code duplication and crash in the async stream destructor.
TEST_P(ExtAuthzLocalReplyIntegrationTest, AsyncClientSendLocalReply) {
  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
    ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
    ext_authz_cluster->set_name("ext_authz");

    envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config;
    // Explicitly allow upgrade and connection header.
    const std::string ext_authz_config = R"EOF(
  http_service:
    server_uri:
      uri: "ext_authz:9000"
      cluster: "ext_authz"
      timeout: 300s
  allowed_headers:
    patterns:
    - exact: upgrade
    - exact: connection
  )EOF";
    TestUtility::loadFromYaml(ext_authz_config, proto_config);

    envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter ext_authz_filter;
    ext_authz_filter.set_name("envoy.filters.http.ext_authz");
    std::ignore = ext_authz_filter.mutable_typed_config()->PackFrom(proto_config);
    config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(ext_authz_filter));
  });

  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) { hcm.add_upgrade_configs()->set_upgrade_type("websocket"); });

  const std::string local_reply_yaml = R"EOF(
body_format:
  json_format:
    code: "%RESPONSE_CODE%"
    message: "%LOCAL_REPLY_BODY%"
  )EOF";
  envoy::extensions::filters::network::http_connection_manager::v3::LocalReplyConfig
      local_reply_config;
  TestUtility::loadFromYaml(local_reply_yaml, local_reply_config);
  config_helper_.setLocalReply(local_reply_config);

  HttpIntegrationTest::initialize();

  auto conn = makeClientConnection(lookupPort("http"));
  codec_client_ = makeHttpConnection(std::move(conn));
  auto response = codec_client_->makeHeaderOnlyRequest(
      Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                     {":path", "/"},
                                     {":scheme", "http"},
                                     {":authority", "host"},
                                     {"upgrade", "websocket"},
                                     {"connection", "Upgrade"}});

  AssertionResult result =
      fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, fake_ext_authz_connection_);
  RELEASE_ASSERT(result, result.message());
  FakeStreamPtr ext_authz_request;
  result = fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request);
  RELEASE_ASSERT(result, result.message());

  // This will fail the websocket upgrade.
  Http::TestResponseHeaderMapImpl ext_authz_response_headers{
      {":status", "401"},
      {"content-type", "fake-type"},
  };
  ext_authz_request->encodeHeaders(ext_authz_response_headers, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());

  EXPECT_EQ("401", response->headers().Status()->value().getStringView());
  EXPECT_EQ("application/json", response->headers().ContentType()->value().getStringView());
  EXPECT_EQ("26", response->headers().ContentLength()->value().getStringView());

  const std::string expected_body = R"({
      "code": 401,
      "message": ""
})";
  EXPECT_TRUE(TestUtility::jsonStringEqual(response->body(), expected_body));

  cleanup();
}

TEST_P(ExtAuthzGrpcIntegrationTest, GoogleAsyncClientCreation) {
  initializeConfig();
  setDownstreamProtocol(Http::CodecType::HTTP2);
  HttpIntegrationTest::initialize();

  int expected_grpc_client_creation_count = 0;

  initiateClientConnection(4, Headers{}, Headers{});
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecClient::Type::HTTP2));
  sendExtAuthzResponse(Headers{}, Headers{}, Headers{}, Http::TestRequestHeaderMapImpl{},
                       Http::TestRequestHeaderMapImpl{}, Headers{}, Headers{}, Headers{});

  if (clientType() == Grpc::ClientType::GoogleGrpc) {

    // Make sure Google grpc client is created before the request coming in.
    // Since this is not laziness creation, it should create one client per
    // thread before the traffic comes.
    expected_grpc_client_creation_count =
        test_server_->counter("grpc.ext_authz_cluster.google_grpc_client_creation")->value();
  }

  waitForSuccessfulUpstreamResponse("200");

  Http::TestRequestHeaderMapImpl headers{
      {":method", "POST"}, {":path", "/test"}, {":scheme", "http"}, {":authority", "host"}};
  TestUtility::feedBufferWithRandomCharacters(request_body_, 4);
  response_ = codec_client_->makeRequestWithBody(headers, request_body_.toString());

  auto result = fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request_);
  RELEASE_ASSERT(result, result.message());

  envoy::service::auth::v3::CheckRequest check_request;
  result = ext_authz_request_->waitForGrpcMessage(*dispatcher_, check_request);
  RELEASE_ASSERT(result, result.message());

  EXPECT_EQ("POST", ext_authz_request_->headers().getMethodValue());
  EXPECT_EQ("/envoy.service.auth.v3.Authorization/Check",
            ext_authz_request_->headers().getPathValue());
  EXPECT_EQ("application/grpc", ext_authz_request_->headers().getContentTypeValue());
  result = ext_authz_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  if (clientType() == Grpc::ClientType::GoogleGrpc) {
    // Make sure no more Google grpc client is created no matter how many requests coming in.
    EXPECT_EQ(expected_grpc_client_creation_count,
              test_server_->counter("grpc.ext_authz_cluster.google_grpc_client_creation")->value());
  }
  sendExtAuthzResponse(Headers{}, Headers{}, Headers{}, Http::TestRequestHeaderMapImpl{},
                       Http::TestRequestHeaderMapImpl{}, Headers{}, Headers{}, Headers{});

  result = fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_);
  RELEASE_ASSERT(result, result.message());
  result = upstream_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  upstream_request_->encodeData(response_size_, true);

  ASSERT_TRUE(response_->waitForEndStream());

  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(request_body_.length(), upstream_request_->bodyLength());

  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("200", response_->headers().getStatusValue());
  EXPECT_EQ(response_size_, response_->body().size());

  if (clientType() == Grpc::ClientType::GoogleGrpc) {
    // Make sure no more Google grpc client is created no matter how many requests coming in.
    EXPECT_EQ(expected_grpc_client_creation_count,
              test_server_->counter("grpc.ext_authz_cluster.google_grpc_client_creation")->value());
  }

  cleanup();
}

// Verifies that the downstream request fails when the ext_authz response
// would cause the request headers to exceed their limit.
TEST_P(ExtAuthzGrpcIntegrationTest, DownstreamRequestFailsOnHeaderLimit) {
  // Set a low header limit on the HttpConnectionManager. The default request sent by
  // initiateClientConnection() has 15 headers. The ext_authz response can add one header before
  // violating this limit.
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        hcm.mutable_common_http_protocol_options()->mutable_max_headers_count()->set_value(16);
      });

  initializeConfig();
  setDownstreamProtocol(Http::CodecType::HTTP2);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);

  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecClient::Type::HTTP2));
  sendExtAuthzResponse({{"header16", "value"}, {"header17", "value"}}, {}, {}, {}, {}, {}, {}, {});

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("500", response_->headers().getStatusValue());
  cleanup();
}

// Verifies that the downstream request fails when the ext_authz response
// would cause the request headers to exceed their size limit.
TEST_P(ExtAuthzGrpcIntegrationTest, DownstreamRequestFailsOnHeaderSizeLimit) {
  // Set a low header size limit on the HttpConnectionManager.
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) { hcm.mutable_max_request_headers_kb()->set_value(2); });

  initializeConfig();
  setDownstreamProtocol(Http::CodecType::HTTP2);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);

  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecClient::Type::HTTP2));
  sendExtAuthzResponse({{"big-header", std::string(2 * 1024, 'a')}}, {}, {}, {}, {}, {}, {}, {});

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("500", response_->headers().getStatusValue());
  cleanup();
}

// Verifies that response header mutations are bound by the response header map header count limit.
TEST_P(ExtAuthzGrpcIntegrationTest, EncodeHeadersToAddExceedsLimit) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        // The same value is used for request and response, I chose a huge number to make sure the
        // request is unaffected.
        hcm.mutable_common_http_protocol_options()->mutable_max_headers_count()->set_value(100);
      });

  initializeConfig({.enforce_response_header_limits = true});
  setDownstreamProtocol(Http::CodecType::HTTP2);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);

  Headers response_headers_to_append{};
  for (size_t i = 0; i < 120; ++i) {
    response_headers_to_append.push_back(std::make_pair(absl::StrCat("new-header-", i), "value"));
  }
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecClient::Type::HTTP2));
  sendExtAuthzResponse({}, {}, {}, {}, {},
                       /*response_headers_to_append*/ response_headers_to_append, {}, {});

  AssertionResult result =
      fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_);
  RELEASE_ASSERT(result, result.message());
  result = upstream_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("500", response_->headers().getStatusValue());
  cleanup();
}

// Test that response headers are not added if they would exceed the header count limit, but
// existing headers can still be modified.
TEST_P(ExtAuthzGrpcIntegrationTest, EncodeHeadersToSetExceedsLimit) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        hcm.mutable_common_http_protocol_options()->mutable_max_headers_count()->set_value(100);
      });

  initializeConfig({.enforce_response_header_limits = true});
  setDownstreamProtocol(Http::CodecType::HTTP2);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);

  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecClient::Type::HTTP2));

  Headers response_headers_to_set{};
  for (size_t i = 0; i < 120; ++i) {
    response_headers_to_set.push_back(std::make_pair(absl::StrCat("new-header-", i), "value"));
  }
  response_headers_to_set.push_back(std::make_pair("upstream-header", "new-value"));

  sendExtAuthzResponse({}, {}, {}, {}, {}, {}, /*response_headers_to_set=*/response_headers_to_set,
                       {});

  AssertionResult result =
      fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_);
  RELEASE_ASSERT(result, result.message());
  result = upstream_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  upstream_request_->encodeHeaders(
      Http::TestResponseHeaderMapImpl{{":status", "200"}, {"upstream-header", "old-value"}}, true);

  ASSERT_TRUE(response_->waitForEndStream());

  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("500", response_->headers().getStatusValue());
  cleanup();
}

TEST_P(ExtAuthzGrpcIntegrationTest, EncodeHeadersToAppendIfAbsentExceedsLimit) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        hcm.mutable_common_http_protocol_options()->mutable_max_headers_count()->set_value(100);
      });

  initializeConfig({.enforce_response_header_limits = true});
  setDownstreamProtocol(Http::CodecType::HTTP2);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);

  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecClient::Type::HTTP2));

  Headers response_headers_to_append_if_absent{};
  for (size_t i = 0; i < 120; ++i) {
    response_headers_to_append_if_absent.push_back(
        std::make_pair(absl::StrCat("new-header-", i), "value"));
  }

  sendExtAuthzResponse(
      {}, {}, {}, {}, {}, {}, {},
      /*response_headers_to_append_if_absent=*/response_headers_to_append_if_absent);

  AssertionResult result =
      fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_);
  RELEASE_ASSERT(result, result.message());
  result = upstream_request_->waitForEndStream(*dispatcher_);
  RELEASE_ASSERT(result, result.message());

  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);

  ASSERT_TRUE(response_->waitForEndStream());

  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("500", response_->headers().getStatusValue());
  cleanup();
}

// Test that an error response with custom status, headers, and body is correctly sent to the
// client.
TEST_P(ExtAuthzGrpcIntegrationTest, ErrorResponseWithCustomAttributes) {
  ext_authz_grpc_status_ = LoggingTestFilterConfig::INTERNAL;
  initializeConfig();

  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);

  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));

  // Send error_response with custom attributes.
  ext_authz_request_->startGrpcStream();
  envoy::service::auth::v3::CheckResponse check_response;
  check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::Internal);
  auto* error_response = check_response.mutable_error_response();
  error_response->mutable_status()->set_code(envoy::type::v3::ServiceUnavailable);
  error_response->set_body("{\"error\": \"auth service unavailable\"}");

  auto* header1 = error_response->mutable_headers()->Add();
  header1->mutable_header()->set_key("x-error-code");
  header1->mutable_header()->set_value("AUTH_SERVICE_ERROR");

  auto* header2 = error_response->mutable_headers()->Add();
  header2->mutable_header()->set_key("x-error-message");
  header2->mutable_header()->set_value("Service temporarily unavailable");

  ext_authz_request_->sendGrpcMessage(check_response);
  ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("503", response_->headers().getStatusValue());
  EXPECT_EQ(
      "AUTH_SERVICE_ERROR",
      response_->headers().get(Http::LowerCaseString("x-error-code"))[0]->value().getStringView());
  EXPECT_EQ("Service temporarily unavailable", response_->headers()
                                                   .get(Http::LowerCaseString("x-error-message"))[0]
                                                   ->value()
                                                   .getStringView());
  EXPECT_EQ("{\"error\": \"auth service unavailable\"}", response_->body());

  cleanup();
}

// Test that an error response respects failure_mode_allow configuration.
TEST_P(ExtAuthzGrpcIntegrationTest, ErrorResponseWithFailureModeAllow) {
  GrpcInitializeConfigOpts opts;
  opts.failure_mode_allow = true;
  ext_authz_grpc_status_ = LoggingTestFilterConfig::INTERNAL;
  initializeConfig(opts);

  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);

  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));

  // Send error_response - should be ignored due to failure_mode_allow.
  ext_authz_request_->startGrpcStream();
  envoy::service::auth::v3::CheckResponse check_response;
  check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::Internal);
  auto* error_response = check_response.mutable_error_response();
  error_response->mutable_status()->set_code(envoy::type::v3::InternalServerError);
  error_response->set_body("This should be ignored");

  auto* header = error_response->mutable_headers()->Add();
  header->mutable_header()->set_key("x-should-not-appear");
  header->mutable_header()->set_value("ignored");

  ext_authz_request_->sendGrpcMessage(check_response);
  ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);

  // Request should be allowed and forwarded to upstream.
  waitForSuccessfulUpstreamResponse("200");

  // Verify error headers are not present in the response.
  EXPECT_TRUE(response_->headers().get(Http::LowerCaseString("x-should-not-appear")).empty());

  cleanup();
}

// Test that an error response body is truncated if it exceeds max_denied_response_body_bytes.
TEST_P(ExtAuthzGrpcIntegrationTest, ErrorResponseWithBodyTruncation) {
  GrpcInitializeConfigOpts opts;
  opts.max_denied_response_body_bytes = 15;
  ext_authz_grpc_status_ = LoggingTestFilterConfig::INTERNAL;
  initializeConfig(opts);

  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);

  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));

  ext_authz_request_->startGrpcStream();
  envoy::service::auth::v3::CheckResponse check_response;
  check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::Internal);
  auto* error_response = check_response.mutable_error_response();
  error_response->mutable_status()->set_code(envoy::type::v3::InternalServerError);
  error_response->set_body("this-is-a-very-long-error-body-that-should-be-truncated");

  ext_authz_request_->sendGrpcMessage(check_response);
  ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("500", response_->headers().getStatusValue());
  EXPECT_EQ("this-is-a-very-", response_->body()); // Truncated to 15 bytes

  cleanup();
}

// Test that error response with both headers_to_set and headers_to_append works correctly.
TEST_P(ExtAuthzGrpcIntegrationTest, ErrorResponseWithSetAndAppendHeaders) {
  ext_authz_grpc_status_ = LoggingTestFilterConfig::UNAVAILABLE;
  initializeConfig();

  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);

  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));

  ext_authz_request_->startGrpcStream();
  envoy::service::auth::v3::CheckResponse check_response;
  check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::Unavailable);
  auto* error_response = check_response.mutable_error_response();
  error_response->mutable_status()->set_code(envoy::type::v3::ServiceUnavailable);
  error_response->set_body("Service error");

  // Add header with append = false (headers_to_set).
  auto* header_set = error_response->mutable_headers()->Add();
  header_set->mutable_append()->set_value(false);
  header_set->mutable_header()->set_key("x-error-set");
  header_set->mutable_header()->set_value("set-value");

  // Add header with append = true (headers_to_append).
  auto* header_append = error_response->mutable_headers()->Add();
  header_append->mutable_append()->set_value(true);
  header_append->mutable_header()->set_key("x-error-append");
  header_append->mutable_header()->set_value("append-value");

  ext_authz_request_->sendGrpcMessage(check_response);
  ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("503", response_->headers().getStatusValue());
  EXPECT_EQ(
      "set-value",
      response_->headers().get(Http::LowerCaseString("x-error-set"))[0]->value().getStringView());
  EXPECT_EQ("append-value", response_->headers()
                                .get(Http::LowerCaseString("x-error-append"))[0]
                                ->value()
                                .getStringView());
  EXPECT_EQ("Service error", response_->body());

  cleanup();
}

// Test that error response with invalid headers is rejected when validate_mutations is enabled.
TEST_P(ExtAuthzGrpcIntegrationTest, ErrorResponseWithInvalidHeaders) {
  GrpcInitializeConfigOpts opts;
  opts.validate_mutations = true;
  ext_authz_grpc_status_ = LoggingTestFilterConfig::INTERNAL;
  initializeConfig(opts);

  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);

  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));

  ext_authz_request_->startGrpcStream();
  envoy::service::auth::v3::CheckResponse check_response;
  check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::Internal);
  auto* error_response = check_response.mutable_error_response();
  error_response->mutable_status()->set_code(envoy::type::v3::InternalServerError);
  error_response->set_body("This body should be cleared due to invalid headers");

  // Add invalid header with newlines.
  auto* header = error_response->mutable_headers()->Add();
  header->mutable_header()->set_key("invalid\nheader");
  header->mutable_header()->set_value("value");

  ext_authz_request_->sendGrpcMessage(check_response);
  ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  // Should fall back to default 403 status.
  EXPECT_EQ("403", response_->headers().getStatusValue());
  // Body should be empty due to validation failure.
  EXPECT_TRUE(response_->body().empty());

  cleanup();
}

// Test ExtensionWithMatcher with DynamicMetadataInput for conditional ext_authz invocation.
TEST_P(ExtAuthzGrpcIntegrationTest, ExtensionWithMatcherDynamicMetadata) {
  // Setup ext_authz cluster and filter configuration.
  // This must be in a config modifier because we need fake_upstreams_ to be populated.
  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
    ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
    ext_authz_cluster->set_name("ext_authz_cluster");
    ConfigHelper::setHttp2(*ext_authz_cluster);

    // Build ext_authz filter config.
    envoy::extensions::filters::http::ext_authz::v3::ExtAuthz ext_authz_config;
    setGrpcService(*ext_authz_config.mutable_grpc_service(), "ext_authz_cluster",
                   fake_upstreams_.back()->localAddress());
    ext_authz_config.set_transport_api_version(envoy::config::core::v3::ApiVersion::V3);

    // Build the ExtensionWithMatcher wrapper.
    envoy::extensions::common::matching::v3::ExtensionWithMatcher extension_with_matcher;
    extension_with_matcher.mutable_extension_config()->set_name("envoy.filters.http.ext_authz");
    std::ignore =
        extension_with_matcher.mutable_extension_config()->mutable_typed_config()->PackFrom(
            ext_authz_config);

    // Build the matcher with DynamicMetadataInput using matcher list.
    auto* matcher_list = extension_with_matcher.mutable_xds_matcher()->mutable_matcher_list();
    auto* field_matcher = matcher_list->add_matchers();
    auto* single_predicate = field_matcher->mutable_predicate()->mutable_single_predicate();

    // Set up the DynamicMetadataInput.
    envoy::extensions::matching::common_inputs::network::v3::DynamicMetadataInput metadata_input;
    metadata_input.set_filter("envoy.filters.http.ext_authz");
    metadata_input.add_path()->set_key("require_auth");
    single_predicate->mutable_input()->set_name("envoy.matching.inputs.dynamic_metadata");
    std::ignore =
        single_predicate->mutable_input()->mutable_typed_config()->PackFrom(metadata_input);

    // Set up the metadata input matcher to match when value equals "false".
    envoy::extensions::matching::input_matchers::metadata::v3::Metadata meta_matcher;
    meta_matcher.mutable_value()->mutable_string_match()->set_exact("false");
    single_predicate->mutable_custom_match()->set_name("envoy.matching.matchers.metadata_matcher");
    std::ignore =
        single_predicate->mutable_custom_match()->mutable_typed_config()->PackFrom(meta_matcher);

    // Set up the on_match action to skip the filter when metadata matches "false".
    envoy::extensions::filters::common::matcher::action::v3::SkipFilter skip_action;
    field_matcher->mutable_on_match()->mutable_action()->set_name("skip");
    std::ignore =
        field_matcher->mutable_on_match()->mutable_action()->mutable_typed_config()->PackFrom(
            skip_action);

    // Create the HttpFilter with ExtensionWithMatcher as typed_config.
    envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter http_filter;
    http_filter.set_name("ext-authz-with-matcher");
    std::ignore = http_filter.mutable_typed_config()->PackFrom(extension_with_matcher);
    config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(http_filter));

    // Add Lua filter before ext_authz to set dynamic metadata.
    // We use string values "true"/"false" because the exact_match_map expects strings.
    config_helper_.prependFilter(R"EOF(
    name: envoy.filters.http.lua
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.lua.v3.Lua
      default_source_code:
        inline_string: |
          function envoy_on_request(request_handle)
            local path = request_handle:headers():get(":path")
            if string.match(path, "^/secure") then
              request_handle:streamInfo():dynamicMetadata():set("envoy.filters.http.ext_authz", "require_auth", "true")
            else
              request_handle:streamInfo():dynamicMetadata():set("envoy.filters.http.ext_authz", "require_auth", "false")
            end
          end
  )EOF");
  });

  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  // Test 1: Request to /public path should skip ext_authz (require_auth = false).
  {
    auto conn = makeClientConnection(lookupPort("http"));
    codec_client_ = makeHttpConnection(std::move(conn));
    auto response = codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
        {":method", "GET"}, {":path", "/public"}, {":scheme", "http"}, {":authority", "host"}});
    // ext_authz should be skipped, so no check request should be sent.
    // The request should proceed directly to upstream.
    waitForNextUpstreamRequest();
    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().getStatusValue());
    cleanupUpstreamAndDownstream();
  }

  // Test 2: Request to /secure path should invoke ext_authz (require_auth = true).
  {
    auto conn = makeClientConnection(lookupPort("http"));
    codec_client_ = makeHttpConnection(std::move(conn));
    auto response = codec_client_->makeHeaderOnlyRequest(
        Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                       {":path", "/secure/data"},
                                       {":scheme", "http"},
                                       {":authority", "host"}});
    // ext_authz should be invoked, wait for the check request.
    // Use simplified waiting logic since we don't set up labels.
    AssertionResult result =
        fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, fake_ext_authz_connection_);
    RELEASE_ASSERT(result, result.message());
    result = fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request_);
    RELEASE_ASSERT(result, result.message());

    envoy::service::auth::v3::CheckRequest check_request;
    result = ext_authz_request_->waitForGrpcMessage(*dispatcher_, check_request);
    RELEASE_ASSERT(result, result.message());

    // Send authorization response (OK).
    ext_authz_request_->startGrpcStream();
    envoy::service::auth::v3::CheckResponse check_response;
    check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::Ok);
    ext_authz_request_->sendGrpcMessage(check_response);
    ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);

    // Now wait for upstream request.
    waitForNextUpstreamRequest();
    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().getStatusValue());
    cleanupUpstreamAndDownstream();
  }

  // Test 3: Request to /secure path with authorization denied.
  {
    auto conn = makeClientConnection(lookupPort("http"));
    codec_client_ = makeHttpConnection(std::move(conn));
    auto response = codec_client_->makeHeaderOnlyRequest(
        Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                       {":path", "/secure/admin"},
                                       {":scheme", "http"},
                                       {":authority", "host"}});
    // ext_authz should be invoked.
    AssertionResult result =
        fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request_);
    RELEASE_ASSERT(result, result.message());

    envoy::service::auth::v3::CheckRequest check_request;
    result = ext_authz_request_->waitForGrpcMessage(*dispatcher_, check_request);
    RELEASE_ASSERT(result, result.message());

    // Send authorization response (DENIED).
    ext_authz_request_->startGrpcStream();
    envoy::service::auth::v3::CheckResponse check_response;
    check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::PermissionDenied);
    ext_authz_request_->sendGrpcMessage(check_response);
    ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);

    // Request should be denied without reaching upstream.
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_TRUE(response->complete());
    EXPECT_EQ("403", response->headers().getStatusValue());
    cleanup();
  }
}

// Verifies that when clear_route_cache_headers lists the header the authorization response mutates,
// the route cache is cleared and the request re-resolves to the route that matches on that header.
TEST_P(ExtAuthzGrpcIntegrationTest, ClearRouteCacheHeadersClearsOnListedHeader) {
  runClearRouteCacheHeadersScenario({"x-route-key"}, "by-key");
}

// Verifies that when clear_route_cache_headers does not list the header the authorization response
// mutates, the route cache is not cleared and the request keeps its originally resolved route.
TEST_P(ExtAuthzGrpcIntegrationTest, ClearRouteCacheHeadersKeepsRouteOnUnlistedHeader) {
  runClearRouteCacheHeadersScenario({"x-unrelated-header"}, "default");
}

// Verify that in shadow mode a denied response does not terminate the request — the request
// reaches the upstream and the client gets a 200 — and that the ShadowDecision is readable
// via %FILTER_STATE(<filter name>)% in access logs.
TEST_P(ExtAuthzGrpcIntegrationTest, ShadowModeDeniedReachesUpstream) {
  GrpcInitializeConfigOpts opts;
  opts.shadow_mode = true;
  ext_authz_grpc_status_ = LoggingTestFilterConfig::PERMISSION_DENIED;
  initializeConfig(opts);

  setDownstreamProtocol(Http::CodecType::HTTP1);
  useAccessLog("%FILTER_STATE(envoy.filters.http.ext_authz.shadow:PLAIN)%");
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));

  // Auth server denies the request.
  ext_authz_request_->startGrpcStream();
  envoy::service::auth::v3::CheckResponse check_response;
  check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::PermissionDenied);
  check_response.mutable_denied_response()->mutable_status()->set_code(
      envoy::type::v3::StatusCode::Forbidden);
  check_response.mutable_denied_response()->set_body("you shall not pass");
  ext_authz_request_->sendGrpcMessage(check_response);
  ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);

  // In shadow mode the request should reach the upstream despite the deny.
  waitForSuccessfulUpstreamResponse("200");

  // The shadow decision is exposed in the access log via FilterState.
  const std::string log = waitForAccessLog(access_log_name_);
  EXPECT_THAT(log, testing::HasSubstr("DENIED"));
  EXPECT_THAT(log, testing::HasSubstr("403"));

  cleanup();
}

// Verify that gRPC CheckResponse OK headers read raw_value (including non-UTF-8 bytes) and fall
// back to value when raw_value is empty when read_raw_header_value is enabled.
TEST_P(ExtAuthzGrpcIntegrationTest, OkResponseWithRawValueAndValueFallback) {
  GrpcInitializeConfigOpts opts;
  opts.read_raw_header_value = true;
  opts.validate_mutations = true;
  initializeConfig(opts);
  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0, {}, {{"x-append-target", "initial"}});
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));

  std::string non_utf8_bytes("raw_");
  non_utf8_bytes.append(1, char(0xc3));
  non_utf8_bytes.append(1, char(0x28));
  non_utf8_bytes.append("_end");

  ext_authz_request_->startGrpcStream();
  envoy::service::auth::v3::CheckResponse check_response;
  check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::Ok);
  auto* ok_response = check_response.mutable_ok_response();

  auto* upstream_raw = ok_response->add_headers();
  upstream_raw->mutable_append()->set_value(false);
  upstream_raw->mutable_header()->set_key("x-upstream-raw");
  upstream_raw->mutable_header()->set_raw_value(non_utf8_bytes);

  auto* upstream_append_raw = ok_response->add_headers();
  upstream_append_raw->mutable_append()->set_value(true);
  upstream_append_raw->mutable_header()->set_key("x-append-target");
  upstream_append_raw->mutable_header()->set_raw_value("raw-appended");

  auto* upstream_fallback = ok_response->add_headers();
  upstream_fallback->mutable_append()->set_value(false);
  upstream_fallback->mutable_header()->set_key("x-upstream-fallback");
  upstream_fallback->mutable_header()->set_value("legacy-upstream");

  auto* upstream_both = ok_response->add_headers();
  upstream_both->mutable_append()->set_value(false);
  upstream_both->mutable_header()->set_key("x-upstream-both");
  upstream_both->mutable_header()->set_value("legacy-ignored");
  upstream_both->mutable_header()->set_raw_value("raw-preferred");

  auto* downstream_raw = ok_response->add_response_headers_to_add();
  downstream_raw->mutable_append()->set_value(false);
  downstream_raw->mutable_header()->set_key("x-downstream-raw");
  downstream_raw->mutable_header()->set_raw_value(non_utf8_bytes);

  auto* downstream_fallback = ok_response->add_response_headers_to_add();
  downstream_fallback->mutable_append()->set_value(false);
  downstream_fallback->mutable_header()->set_key("x-downstream-fallback");
  downstream_fallback->mutable_header()->set_value("legacy-downstream");

  auto* downstream_both = ok_response->add_response_headers_to_add();
  downstream_both->mutable_append()->set_value(false);
  downstream_both->mutable_header()->set_key("x-downstream-both");
  downstream_both->mutable_header()->set_value("legacy-downstream-ignored");
  downstream_both->mutable_header()->set_raw_value("raw-downstream-preferred");

  auto* downstream_action_raw = ok_response->add_response_headers_to_add();
  downstream_action_raw->set_append_action(
      envoy::config::core::v3::HeaderValueOption::OVERWRITE_IF_EXISTS_OR_ADD);
  downstream_action_raw->mutable_header()->set_key("replaceable2");
  downstream_action_raw->mutable_header()->set_raw_value(non_utf8_bytes);

  ext_authz_request_->sendGrpcMessage(check_response);
  ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);

  waitForSuccessfulUpstreamResponse("200");
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-upstream-raw", non_utf8_bytes));
  EXPECT_THAT(upstream_request_->headers(),
              ContainsHeader("x-append-target", "initial,raw-appended"));
  EXPECT_THAT(upstream_request_->headers(),
              ContainsHeader("x-upstream-fallback", "legacy-upstream"));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-upstream-both", "raw-preferred"));
  EXPECT_THAT(response_->headers(), ContainsHeader("x-downstream-raw", non_utf8_bytes));
  EXPECT_THAT(response_->headers(), ContainsHeader("x-downstream-fallback", "legacy-downstream"));
  EXPECT_THAT(response_->headers(),
              ContainsHeader("x-downstream-both", "raw-downstream-preferred"));
  EXPECT_THAT(response_->headers(), ContainsHeader("replaceable2", non_utf8_bytes));

  cleanup();
}

// Verify that non-UTF-8 obs-text raw_value headers flow end-to-end over HTTP/2 downstream.
TEST_P(ExtAuthzGrpcIntegrationTest, OkResponseWithRawValueHttp2Downstream) {
  GrpcInitializeConfigOpts opts;
  opts.read_raw_header_value = true;
  opts.validate_mutations = true;
  initializeConfig(opts);
  setDownstreamProtocol(Http::CodecType::HTTP2);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP2));

  std::string non_utf8_bytes("h2_raw_");
  non_utf8_bytes.append(1, char(0xc3));
  non_utf8_bytes.append(1, char(0x28));

  ext_authz_request_->startGrpcStream();
  envoy::service::auth::v3::CheckResponse check_response;
  check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::Ok);
  auto* ok_response = check_response.mutable_ok_response();

  auto* upstream_raw = ok_response->add_headers();
  upstream_raw->mutable_append()->set_value(false);
  upstream_raw->mutable_header()->set_key("x-upstream-raw");
  upstream_raw->mutable_header()->set_raw_value(non_utf8_bytes);

  auto* downstream_raw = ok_response->add_response_headers_to_add();
  downstream_raw->mutable_append()->set_value(false);
  downstream_raw->mutable_header()->set_key("x-downstream-raw");
  downstream_raw->mutable_header()->set_raw_value(non_utf8_bytes);

  auto* downstream_fallback = ok_response->add_response_headers_to_add();
  downstream_fallback->mutable_append()->set_value(false);
  downstream_fallback->mutable_header()->set_key("x-downstream-fallback");
  downstream_fallback->mutable_header()->set_value("legacy-downstream");

  ext_authz_request_->sendGrpcMessage(check_response);
  ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);

  waitForSuccessfulUpstreamResponse("200");
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-upstream-raw", non_utf8_bytes));
  EXPECT_THAT(response_->headers(), ContainsHeader("x-downstream-raw", non_utf8_bytes));
  EXPECT_THAT(response_->headers(), ContainsHeader("x-downstream-fallback", "legacy-downstream"));

  cleanup();
}

// Verify that gRPC CheckResponse denied headers read raw_value (including non-UTF-8 bytes) and
// fall back to value when raw_value is empty when read_raw_header_value is enabled.
TEST_P(ExtAuthzGrpcIntegrationTest, DeniedResponseWithRawValueAndValueFallback) {
  GrpcInitializeConfigOpts opts;
  opts.read_raw_header_value = true;
  opts.validate_mutations = true;
  ext_authz_grpc_status_ = LoggingTestFilterConfig::PERMISSION_DENIED;
  initializeConfig(opts);
  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));

  std::string non_utf8_bytes("denied_");
  non_utf8_bytes.append(1, char(0xc3));
  non_utf8_bytes.append(1, char(0x28));

  ext_authz_request_->startGrpcStream();
  envoy::service::auth::v3::CheckResponse check_response;
  check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::PermissionDenied);
  auto* denied_response = check_response.mutable_denied_response();
  denied_response->set_body("denied");

  auto* denied_raw = denied_response->add_headers();
  denied_raw->mutable_header()->set_key("x-denied-raw");
  denied_raw->mutable_header()->set_raw_value(non_utf8_bytes);

  auto* denied_fallback = denied_response->add_headers();
  denied_fallback->mutable_header()->set_key("x-denied-fallback");
  denied_fallback->mutable_header()->set_value("legacy-denied");

  ext_authz_request_->sendGrpcMessage(check_response);
  ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("403", response_->headers().getStatusValue());
  EXPECT_THAT(response_->headers(), ContainsHeader("x-denied-raw", non_utf8_bytes));
  EXPECT_THAT(response_->headers(), ContainsHeader("x-denied-fallback", "legacy-denied"));

  cleanup();
}

// Verify that gRPC CheckResponse error_response headers read raw_value (including non-UTF-8 bytes)
// and fall back to value when raw_value is empty for both append=false and append=true when
// read_raw_header_value is enabled.
TEST_P(ExtAuthzGrpcIntegrationTest, ErrorResponseWithRawValueAndValueFallback) {
  GrpcInitializeConfigOpts opts;
  opts.read_raw_header_value = true;
  opts.validate_mutations = true;
  ext_authz_grpc_status_ = LoggingTestFilterConfig::INTERNAL;
  initializeConfig(opts);
  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));

  std::string non_utf8_bytes("error_");
  non_utf8_bytes.append(1, char(0xc3));
  non_utf8_bytes.append(1, char(0x28));

  ext_authz_request_->startGrpcStream();
  envoy::service::auth::v3::CheckResponse check_response;
  check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::Internal);
  auto* error_response = check_response.mutable_error_response();
  error_response->mutable_status()->set_code(envoy::type::v3::ServiceUnavailable);
  error_response->set_body("error");

  auto* error_raw_set = error_response->add_headers();
  error_raw_set->mutable_append()->set_value(false);
  error_raw_set->mutable_header()->set_key("x-error-raw-set");
  error_raw_set->mutable_header()->set_raw_value(non_utf8_bytes);

  auto* error_raw_append = error_response->add_headers();
  error_raw_append->mutable_append()->set_value(true);
  error_raw_append->mutable_header()->set_key("x-error-raw-append");
  error_raw_append->mutable_header()->set_raw_value(non_utf8_bytes);

  auto* error_fallback_set = error_response->add_headers();
  error_fallback_set->mutable_append()->set_value(false);
  error_fallback_set->mutable_header()->set_key("x-error-fallback-set");
  error_fallback_set->mutable_header()->set_value("legacy-error-set");

  auto* error_fallback_append = error_response->add_headers();
  error_fallback_append->mutable_append()->set_value(true);
  error_fallback_append->mutable_header()->set_key("x-error-fallback-append");
  error_fallback_append->mutable_header()->set_value("legacy-error-append");

  auto* error_both = error_response->add_headers();
  error_both->mutable_append()->set_value(false);
  error_both->mutable_header()->set_key("x-error-both");
  error_both->mutable_header()->set_value("legacy-ignored");
  error_both->mutable_header()->set_raw_value("raw-error-preferred");

  ext_authz_request_->sendGrpcMessage(check_response);
  ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("503", response_->headers().getStatusValue());
  EXPECT_EQ("error", response_->body());
  EXPECT_THAT(response_->headers(), ContainsHeader("x-error-raw-set", non_utf8_bytes));
  EXPECT_THAT(response_->headers(), ContainsHeader("x-error-raw-append", non_utf8_bytes));
  EXPECT_THAT(response_->headers(), ContainsHeader("x-error-fallback-set", "legacy-error-set"));
  EXPECT_THAT(response_->headers(),
              ContainsHeader("x-error-fallback-append", "legacy-error-append"));
  EXPECT_THAT(response_->headers(), ContainsHeader("x-error-both", "raw-error-preferred"));

  cleanup();
}

// Verify that disallowed bytes (e.g. \r) in raw_value are rejected with 500 when
// read_raw_header_value and validate_mutations are enabled.
TEST_P(ExtAuthzGrpcIntegrationTest, InvalidRawValueRejectedWhenValidateMutationsEnabled) {
  GrpcInitializeConfigOpts opts;
  opts.read_raw_header_value = true;
  opts.validate_mutations = true;
  initializeConfig(opts);
  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));

  ext_authz_request_->startGrpcStream();
  envoy::service::auth::v3::CheckResponse check_response;
  check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::Ok);
  auto* invalid_raw = check_response.mutable_ok_response()->add_headers();
  invalid_raw->mutable_append()->set_value(false);
  invalid_raw->mutable_header()->set_key("x-invalid-raw");
  invalid_raw->mutable_header()->set_raw_value("bad\rvalue");

  ext_authz_request_->sendGrpcMessage(check_response);
  ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);

  ASSERT_TRUE(response_->waitForEndStream());
  EXPECT_TRUE(response_->complete());
  EXPECT_EQ("500", response_->headers().getStatusValue());
  test_server_->waitForCounter("cluster.cluster_0.ext_authz.invalid", Eq(1));

  cleanup();
}

// Verify that by default (read_raw_header_value = false), raw_value is ignored and only value is
// read.
TEST_P(ExtAuthzGrpcIntegrationTest, ReadRawHeaderValueDisabledByDefault) {
  GrpcInitializeConfigOpts opts;
  opts.validate_mutations = true;
  initializeConfig(opts);
  setDownstreamProtocol(Http::CodecType::HTTP1);
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));

  ext_authz_request_->startGrpcStream();
  envoy::service::auth::v3::CheckResponse check_response;
  check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::Ok);
  auto* ok_response = check_response.mutable_ok_response();

  auto* upstream_raw_only = ok_response->add_headers();
  upstream_raw_only->mutable_append()->set_value(false);
  upstream_raw_only->mutable_header()->set_key("x-raw-only");
  upstream_raw_only->mutable_header()->set_raw_value("ignored-raw");

  auto* upstream_both = ok_response->add_headers();
  upstream_both->mutable_append()->set_value(false);
  upstream_both->mutable_header()->set_key("x-both");
  upstream_both->mutable_header()->set_value("legacy-upstream");
  upstream_both->mutable_header()->set_raw_value("ignored-raw");

  auto* downstream_raw_only = ok_response->add_response_headers_to_add();
  downstream_raw_only->mutable_append()->set_value(false);
  downstream_raw_only->mutable_header()->set_key("x-downstream-raw-only");
  downstream_raw_only->mutable_header()->set_raw_value("ignored-raw");

  auto* downstream_both = ok_response->add_response_headers_to_add();
  downstream_both->mutable_append()->set_value(false);
  downstream_both->mutable_header()->set_key("x-downstream-both");
  downstream_both->mutable_header()->set_value("legacy-downstream");
  downstream_both->mutable_header()->set_raw_value("ignored-raw");

  ext_authz_request_->sendGrpcMessage(check_response);
  ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);

  waitForSuccessfulUpstreamResponse("200");
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-raw-only", ""));
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader("x-both", "legacy-upstream"));
  EXPECT_THAT(response_->headers(), ContainsHeader("x-downstream-raw-only", ""));
  EXPECT_THAT(response_->headers(), ContainsHeader("x-downstream-both", "legacy-downstream"));

  cleanup();
}

// Verify that in shadow mode, a denied response with non-UTF-8 raw_value headers allows the
// request to reach upstream and emits valid ShadowDecision JSON in the access log.
TEST_P(ExtAuthzGrpcIntegrationTest, ShadowModeDeniedWithRawValue) {
  GrpcInitializeConfigOpts opts;
  opts.shadow_mode = true;
  opts.read_raw_header_value = true;
  opts.validate_mutations = true;
  ext_authz_grpc_status_ = LoggingTestFilterConfig::PERMISSION_DENIED;
  initializeConfig(opts);

  setDownstreamProtocol(Http::CodecType::HTTP1);
  useAccessLog("%FILTER_STATE(envoy.filters.http.ext_authz.shadow:PLAIN)%");
  HttpIntegrationTest::initialize();

  initiateClientConnection(0);
  waitForExtAuthzRequest(expectedCheckRequest(Http::CodecType::HTTP1));

  std::string non_utf8_bytes("denied_");
  non_utf8_bytes.append(1, char(0xc3));
  non_utf8_bytes.append(1, char(0x28));

  ext_authz_request_->startGrpcStream();
  envoy::service::auth::v3::CheckResponse check_response;
  check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::PermissionDenied);
  auto* denied_response = check_response.mutable_denied_response();
  denied_response->mutable_status()->set_code(envoy::type::v3::StatusCode::Forbidden);

  auto* denied_raw = denied_response->add_headers();
  denied_raw->mutable_header()->set_key("x-denied-raw");
  denied_raw->mutable_header()->set_raw_value(non_utf8_bytes);

  auto* denied_utf8 = denied_response->add_headers();
  denied_utf8->mutable_header()->set_key("x-denied-utf8");
  denied_utf8->mutable_header()->set_value("legacy-denied");

  ext_authz_request_->sendGrpcMessage(check_response);
  ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);

  waitForSuccessfulUpstreamResponse("200");

  const std::string log = waitForAccessLog(access_log_name_);
  EXPECT_THAT(log, Not(testing::HasSubstr("Failed to convert")));
  EXPECT_THAT(log, testing::HasSubstr("DENIED"));
  EXPECT_THAT(log, testing::HasSubstr("403"));

  envoy::extensions::filters::http::ext_authz::v3::ShadowDecision shadow_decision;
  TestUtility::loadFromJson(log, shadow_decision);
  EXPECT_EQ(shadow_decision.check_result(),
            envoy::extensions::filters::http::ext_authz::v3::ShadowDecision::DENIED);
  EXPECT_EQ(shadow_decision.status_code(), 403);
  ASSERT_EQ(shadow_decision.response_headers().size(), 2);
  EXPECT_EQ(shadow_decision.response_headers()[0].key(), "x-denied-raw");
  EXPECT_TRUE(shadow_decision.response_headers()[0].value().empty());
  EXPECT_EQ(shadow_decision.response_headers()[0].raw_value(), non_utf8_bytes);
  EXPECT_EQ(shadow_decision.response_headers()[1].key(), "x-denied-utf8");
  EXPECT_EQ(shadow_decision.response_headers()[1].value(), "legacy-denied");
  EXPECT_TRUE(shadow_decision.response_headers()[1].raw_value().empty());

  cleanup();
}

// Regression test for https://github.com/envoyproxy/envoy/issues/17344
TEST(ExtConfigValidateTest, Validate) {
  Server::TestComponentFactory component_factory;
  EXPECT_TRUE(validateConfig(testing::NiceMock<Server::MockOptions>(TestEnvironment::runfilesPath(
                                 "test/extensions/filters/http/ext_authz/ext_authz.yaml")),
                             Network::Address::InstanceConstSharedPtr(), component_factory,
                             Thread::threadFactoryForTest(), Filesystem::fileSystemForTest()));
}

class ExtAuthzConnectQueryParamMutationTest
    : public Grpc::BaseGrpcClientIntegrationParamTest,
      public HttpIntegrationTest,
      public testing::TestWithParam<std::tuple<Network::Address::IpVersion, Grpc::ClientType>> {
public:
  ExtAuthzConnectQueryParamMutationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, std::get<0>(GetParam())) {}

  Network::Address::IpVersion ipVersion() const override { return std::get<0>(GetParam()); }

  Grpc::ClientType clientType() const override { return std::get<1>(GetParam()); }

  void createUpstreams() override {
    HttpIntegrationTest::createUpstreams();
    addFakeUpstream(Http::CodecType::HTTP2);
  }

  void initializeFilter(bool validate_mutations = false) {
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* ext_authz_cluster = bootstrap.mutable_static_resources()->add_clusters();
      ext_authz_cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      ext_authz_cluster->set_name("ext_authz_cluster");
      ConfigHelper::setHttp2(*ext_authz_cluster);
    });

    // Prepend the ext_authz HTTP filter to the HCM filter chain.
    envoy::extensions::filters::http::ext_authz::v3::ExtAuthz proto_config;
    proto_config.set_transport_api_version(envoy::config::core::v3::ApiVersion::V3);
    proto_config.mutable_grpc_service()->mutable_envoy_grpc()->set_cluster_name(
        "ext_authz_cluster");
    proto_config.mutable_grpc_service()->mutable_timeout()->set_seconds(300);
    proto_config.set_validate_mutations(validate_mutations);

    envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter filter;
    filter.set_name("envoy.filters.http.ext_authz");
    std::ignore = filter.mutable_typed_config()->PackFrom(proto_config);
    config_helper_.prependFilter(MessageUtil::getJsonStringFromMessageOrError(filter));

    // Configure the HCM and route to accept CONNECT (so the filter chain,
    // including ext_authz, runs for a path-less CONNECT request).
    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          ConfigHelper::setConnectConfig(hcm, /*terminate_connect=*/false,
                                         /*allow_post=*/false, /*http3=*/false);
        });

    initialize();
  }

  void waitForAuthzRequest() {
    ASSERT_TRUE(
        fake_upstreams_.back()->waitForHttpConnection(*dispatcher_, fake_ext_authz_connection_));
    ASSERT_TRUE(fake_ext_authz_connection_->waitForNewStream(*dispatcher_, ext_authz_request_));
    ASSERT_TRUE(ext_authz_request_->waitForEndStream(*dispatcher_));
  }

  void sendAuthzResponse(envoy::service::auth::v3::CheckResponse& check_response) {
    ext_authz_request_->startGrpcStream();
    ext_authz_request_->sendGrpcMessage(check_response);
    ext_authz_request_->finishGrpcStream(Grpc::Status::Ok);
  }

  void cleanup() {
    cleanupExtAuthzConnection(fake_ext_authz_connection_);
    cleanupUpstreamAndDownstream();
  }

  FakeHttpConnectionPtr fake_ext_authz_connection_;
  FakeStreamPtr ext_authz_request_;
};

INSTANTIATE_TEST_SUITE_P(
    IpVersions, ExtAuthzConnectQueryParamMutationTest,
    testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                     testing::Values(Grpc::ClientType::EnvoyGrpc)));

TEST_P(ExtAuthzConnectQueryParamMutationTest, ConnectQueryParamNullDerefIgnore) {
  initializeFilter(false);

  // Downstream CONNECT — no :path header is set by the HTTP/1 codec.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl connect_headers{{":method", "CONNECT"},
                                                 {":authority", "foo.lyft.com:80"}};
  auto encoder_decoder = codec_client_->startRequest(connect_headers);
  auto response = std::move(encoder_decoder.second);

  // Envoy → ext_authz gRPC side-channel.
  waitForAuthzRequest();

  // Malicious ext_authz server: OK status, but instructs Envoy to mutate query
  // parameters on a request that has no :path.
  envoy::service::auth::v3::CheckResponse check_response;
  check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::Ok);
  auto* qp = check_response.mutable_ok_response()->add_query_parameters_to_set();
  qp->set_key("k");
  qp->set_value("v");
  sendAuthzResponse(check_response);

  // Since validate_mutations is false, Envoy should ignore the query parameter mutations
  // and proceed to upstream without crashing.
  AssertionResult result =
      fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_);
  RELEASE_ASSERT(result, result.message());
  result = fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_);
  RELEASE_ASSERT(result, result.message());

  // Respond from upstream.
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  response->waitForHeaders();
  EXPECT_EQ("200", response->headers().getStatusValue());

  // Cleanly terminate the tunnel.
  ASSERT_TRUE(fake_upstream_connection_->close());
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  cleanup();
}

TEST_P(ExtAuthzConnectQueryParamMutationTest, ConnectQueryParamNullDerefReject) {
  initializeFilter(true);

  // Downstream CONNECT — no :path header is set by the HTTP/1 codec.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl connect_headers{{":method", "CONNECT"},
                                                 {":authority", "foo.lyft.com:80"}};
  auto encoder_decoder = codec_client_->startRequest(connect_headers);
  auto response = std::move(encoder_decoder.second);

  // Envoy → ext_authz gRPC side-channel.
  waitForAuthzRequest();

  // Malicious ext_authz server: OK status, but instructs Envoy to mutate query
  // parameters on a request that has no :path.
  envoy::service::auth::v3::CheckResponse check_response;
  check_response.mutable_status()->set_code(Grpc::Status::WellKnownGrpcStatus::Ok);
  auto* qp = check_response.mutable_ok_response()->add_query_parameters_to_set();
  qp->set_key("k");
  qp->set_value("v");
  sendAuthzResponse(check_response);

  // Since validate_mutations is true, Envoy should reject the request with 500.
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("500", response->headers().getStatusValue());

  cleanup();
}

} // namespace Envoy
