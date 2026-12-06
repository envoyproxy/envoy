#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/core/v3/protocol.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/cert.pb.h"
#include "envoy/router/retry.h"

#include "source/common/config/metadata.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/router/retry_policy_impl.h"
#include "source/common/tls/server_context_config_impl.h"
#include "source/common/tls/server_ssl_socket.h"
#include "source/extensions/filters/http/common/pass_through_filter.h"

#include "test/integration/filters/common.h"
#include "test/integration/http_integration.h"
#include "test/test_common/registry.h"
#include "test/test_common/utility.h"

namespace Envoy {
namespace {

class SetInitialLbVersionFilter : public Http::PassThroughFilter {
public:
  constexpr static char name[] = "set-initial-lb-version-filter";

  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap&, bool) override {
    Protobuf::Struct lb_metadata;
    (*lb_metadata.mutable_fields())["version"].set_string_value("v1");
    decoder_callbacks_->streamInfo().setDynamicMetadata("envoy.lb", lb_metadata);
    return Http::FilterHeadersStatus::Continue;
  }
};

struct RetryAttemptMutations {
  std::string retry_authority;
  std::string retry_cluster_header;
  std::string retry_lb_version;
};

class DelegatingRetryState : public Router::RetryState {
public:
  DelegatingRetryState(Router::RetryStatePtr inner, RetryAttemptMutations mutations)
      : inner_(std::move(inner)), mutations_(std::move(mutations)) {}

  bool enabled() override { return inner_->enabled(); }
  std::optional<std::chrono::milliseconds>
  parseResetInterval(const Http::ResponseHeaderMap& response_headers) const override {
    return inner_->parseResetInterval(response_headers);
  }
  Router::RetryStatus shouldRetryHeaders(const Http::ResponseHeaderMap& response_headers,
                                         const Http::RequestHeaderMap& original_request,
                                         DoRetryHeaderCallback callback) override {
    return inner_->shouldRetryHeaders(response_headers, original_request, std::move(callback));
  }
  RetryDecision wouldRetryFromHeaders(const Http::ResponseHeaderMap& response_headers,
                                      const Http::RequestHeaderMap& original_request,
                                      bool& retry_as_early_data) override {
    return inner_->wouldRetryFromHeaders(response_headers, original_request, retry_as_early_data);
  }
  Router::RetryStatus shouldRetryReset(Http::StreamResetReason reset_reason, Http3Used http3_used,
                                       DoRetryResetCallback callback,
                                       bool upstream_request_started) override {
    return inner_->shouldRetryReset(reset_reason, http3_used, std::move(callback),
                                    upstream_request_started);
  }
  Router::RetryStatus shouldHedgeRetryPerTryTimeout(DoRetryCallback callback) override {
    return inner_->shouldHedgeRetryPerTryTimeout(std::move(callback));
  }
  void onHostAttempted(Upstream::HostDescriptionConstSharedPtr host) override {
    inner_->onHostAttempted(std::move(host));
  }
  bool shouldSelectAnotherHost(const Upstream::Host& host) override {
    return inner_->shouldSelectAnotherHost(host);
  }
  const Upstream::HealthyAndDegradedLoad& priorityLoadForRetry(
      StreamInfo::StreamInfo* stream_info, const Upstream::PrioritySet& priority_set,
      const Upstream::HealthyAndDegradedLoad& original_priority_load,
      const Upstream::RetryPriority::PriorityMappingFunc& priority_mapping_func) override {
    return inner_->priorityLoadForRetry(stream_info, priority_set, original_priority_load,
                                        priority_mapping_func);
  }
  uint32_t hostSelectionMaxAttempts() const override { return inner_->hostSelectionMaxAttempts(); }
  DoRetryType doRetryType() const override { return inner_->doRetryType(); }
  bool isAutomaticallyConfiguredForHttp3() const override {
    return inner_->isAutomaticallyConfiguredForHttp3();
  }
  void onRetryAttempt(Http::RequestHeaderMap& request_headers,
                      StreamInfo::StreamInfo& downstream_stream_info) override {
    if (!mutations_.retry_authority.empty()) {
      request_headers.setHost(mutations_.retry_authority);
    }
    if (!mutations_.retry_cluster_header.empty()) {
      static const Http::LowerCaseString kClusterHeader("x-cluster");
      request_headers.setCopy(kClusterHeader, mutations_.retry_cluster_header);
    }
    if (!mutations_.retry_lb_version.empty()) {
      Protobuf::Struct lb_metadata;
      (*lb_metadata.mutable_fields())["version"].set_string_value(mutations_.retry_lb_version);
      downstream_stream_info.setDynamicMetadata("envoy.lb", lb_metadata);
    }
  }
  void onResponseHeaders(Http::ResponseHeaderMap& response_headers,
                         StreamInfo::StreamInfo& stream_info) override {
    inner_->onResponseHeaders(response_headers, stream_info);
  }
  void onRetryComplete(StreamInfo::StreamInfo& stream_info) override {
    inner_->onRetryComplete(stream_info);
  }

private:
  Router::RetryStatePtr inner_;
  const RetryAttemptMutations mutations_;
};

class TestRefreshRetryPolicy : public Router::RetryPolicyImpl {
public:
  static absl::StatusOr<std::shared_ptr<TestRefreshRetryPolicy>>
  create(const envoy::config::route::v3::RetryPolicy& retry_policy,
         ProtobufMessage::ValidationVisitor& validation_visitor,
         Server::Configuration::CommonFactoryContext& common_context, bool refresh_cluster,
         RetryAttemptMutations mutations) {
    absl::Status creation_status = absl::OkStatus();
    auto ret = std::shared_ptr<TestRefreshRetryPolicy>(
        new TestRefreshRetryPolicy(retry_policy, validation_visitor, common_context,
                                   creation_status, refresh_cluster, std::move(mutations)));
    RETURN_IF_NOT_OK(creation_status);
    return ret;
  }

  bool refreshClusterOnRetry() const override { return refresh_cluster_; }

  Router::RetryStatePtr
  createRetryState(Http::RequestHeaderMap& request_headers, const Upstream::ClusterInfo& cluster,
                   Server::Configuration::CommonFactoryContext& context,
                   Event::Dispatcher& dispatcher, Upstream::ResourcePriority priority,
                   OptRef<StreamInfo::StreamInfo> stream_info) const override {
    auto inner = RetryPolicyImpl::createRetryState(request_headers, cluster, context, dispatcher,
                                                   priority, stream_info);
    if (inner == nullptr) {
      return nullptr;
    }
    return std::make_unique<DelegatingRetryState>(std::move(inner), mutations_);
  }

private:
  TestRefreshRetryPolicy(const envoy::config::route::v3::RetryPolicy& retry_policy,
                         ProtobufMessage::ValidationVisitor& validation_visitor,
                         Server::Configuration::CommonFactoryContext& common_context,
                         absl::Status& creation_status, bool refresh_cluster,
                         RetryAttemptMutations mutations)
      : RetryPolicyImpl(retry_policy, validation_visitor, common_context, creation_status),
        refresh_cluster_(refresh_cluster), mutations_(std::move(mutations)) {}

  const bool refresh_cluster_;
  const RetryAttemptMutations mutations_;
};

class TestRefreshRetryPolicyFactory : public Router::RetryPolicyFactory {
public:
  absl::StatusOr<Router::RetryPolicyConstSharedPtr>
  createRetryPolicy(const Protobuf::Message& config,
                    ProtobufMessage::ValidationVisitor& validation_visitor,
                    Server::Configuration::CommonFactoryContext& context) override {
    const auto& struct_config = Protobuf::DynamicCastMessage<Protobuf::Struct>(config);
    const auto& fields = struct_config.fields();

    envoy::config::route::v3::RetryPolicy retry_policy;
    retry_policy.mutable_num_retries()->set_value(1);
    retry_policy.mutable_retry_back_off()->mutable_base_interval()->set_nanos(1000000);
    if (const auto it = fields.find("retry_on"); it != fields.end()) {
      retry_policy.set_retry_on(it->second.string_value());
    } else {
      retry_policy.set_retry_on("5xx");
    }

    bool refresh_cluster = false;
    if (const auto it = fields.find("refresh_cluster"); it != fields.end()) {
      refresh_cluster = it->second.bool_value();
    }

    RetryAttemptMutations mutations;
    if (const auto it = fields.find("retry_authority"); it != fields.end()) {
      mutations.retry_authority = it->second.string_value();
    }
    if (const auto it = fields.find("retry_cluster_header"); it != fields.end()) {
      mutations.retry_cluster_header = it->second.string_value();
    }
    if (const auto it = fields.find("retry_lb_version"); it != fields.end()) {
      mutations.retry_lb_version = it->second.string_value();
    }

    return TestRefreshRetryPolicy::create(retry_policy, validation_visitor, context,
                                          refresh_cluster, std::move(mutations));
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }

  std::string name() const override { return "envoy.router.retry_policy.test_refresh"; }
};

class RetryRefreshIntegrationTest : public testing::TestWithParam<Network::Address::IpVersion>,
                                    public HttpIntegrationTest {
public:
  RetryRefreshIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP1, GetParam()),
        retry_policy_factory_registration_(retry_policy_factory_),
        lb_version_filter_registration_(lb_version_filter_factory_) {}

  struct UpstreamConfig {
    bool is_tls{false};
    bool autonomous{false};
  };

  void createUpstreams() override {
    for (const auto& cfg : upstream_configs_) {
      if (cfg.is_tls) {
        addFakeUpstream(createUpstreamSslContext(upstreamProtocol() == Http::CodecType::HTTP2),
                        upstreamProtocol(), /*autonomous_upstream=*/cfg.autonomous);
      } else {
        addFakeUpstream(upstreamProtocol());
      }
    }
  }

  Network::DownstreamTransportSocketFactoryPtr createUpstreamSslContext(bool use_alpn) {
    envoy::extensions::transport_sockets::tls::v3::DownstreamTlsContext tls_context;
    auto* common_tls_context = tls_context.mutable_common_tls_context();
    auto* tls_cert = common_tls_context->add_tls_certificates();
    tls_cert->mutable_certificate_chain()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/upstreamcert.pem"));
    tls_cert->mutable_private_key()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/upstreamkey.pem"));
    if (use_alpn) {
      common_tls_context->add_alpn_protocols("h2");
    }

    auto cfg = *Extensions::TransportSockets::Tls::ServerContextConfigImpl::create(
        tls_context, factory_context_, {}, false);
    return *Extensions::TransportSockets::Tls::ServerSslSocketFactory::create(
        std::move(cfg), context_manager_, upstreamStatsScope());
  }

  static void configureClusterTls(envoy::config::cluster::v3::Cluster& cluster, bool auto_sni,
                                  bool auto_san_validation, bool use_alpn,
                                  absl::string_view static_sni = "") {
    ConfigHelper::HttpProtocolOptions protocol_options;
    if (use_alpn) {
      protocol_options.mutable_explicit_http_config()->mutable_http2_protocol_options();
    } else {
      protocol_options.mutable_explicit_http_config()->mutable_http_protocol_options();
    }
    protocol_options.mutable_upstream_http_protocol_options()->set_auto_sni(auto_sni);
    protocol_options.mutable_upstream_http_protocol_options()->set_auto_san_validation(
        auto_san_validation);
    ConfigHelper::setProtocolOptions(cluster, protocol_options);

    envoy::extensions::transport_sockets::tls::v3::UpstreamTlsContext tls_context;
    auto* common_tls_context = tls_context.mutable_common_tls_context();
    auto* validation_context = common_tls_context->mutable_validation_context();
    validation_context->mutable_trusted_ca()->set_filename(
        TestEnvironment::runfilesPath("test/config/integration/certs/upstreamcacert.pem"));
    if (use_alpn) {
      common_tls_context->add_alpn_protocols("h2");
    }
    if (!static_sni.empty()) {
      tls_context.set_sni(std::string(static_sni));
    }
    cluster.mutable_transport_socket()->set_name("envoy.transport_sockets.tls");
    std::ignore = cluster.mutable_transport_socket()->mutable_typed_config()->PackFrom(tls_context);
  }

  static void setTestRetryPolicy(envoy::config::route::v3::RouteAction& route_action,
                                 const Protobuf::Struct& config_struct) {
    std::ignore = route_action.mutable_retry_policy_typed_config()->PackFrom(config_struct);
  }

  void setupCrossClusterAutoSniToStaticTls(bool runtime_enabled) {
    // cluster_0 must be autonomous so it completes the server-side TLS handshake immediately and
    // lets Envoy fail client-side SAN verification. When runtime_enabled is false, cluster_1 also
    // fails SAN verification and therefore uses autonomous mode too.
    upstream_configs_ = {{/*is_tls=*/true, /*autonomous=*/true},
                         {/*is_tls=*/true, /*autonomous=*/!runtime_enabled}};
    setUpstreamCount(2);
    setUpstreamProtocol(Http::CodecType::HTTP1);

    if (!runtime_enabled) {
      config_helper_.addRuntimeOverride(
          "envoy.reloadable_features.router_refresh_transport_and_lb_on_retry", "false");
    }

    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* static_resources = bootstrap.mutable_static_resources();
      auto* cluster_0 = static_resources->mutable_clusters(0);
      configureClusterTls(*cluster_0, /*auto_sni=*/true, /*auto_san_validation=*/true,
                          /*use_alpn=*/false);

      auto* cluster_1 = static_resources->add_clusters();
      cluster_1->CopyFrom(*cluster_0);
      cluster_1->set_name("cluster_1");
      cluster_1->mutable_load_assignment()->set_cluster_name("cluster_1");
      cluster_1->clear_typed_extension_protocol_options();
      configureClusterTls(*cluster_1, /*auto_sni=*/false, /*auto_san_validation=*/false,
                          /*use_alpn=*/false, "static.example.com");
    });

    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          auto* route_action = hcm.mutable_route_config()
                                   ->mutable_virtual_hosts(0)
                                   ->mutable_routes(0)
                                   ->mutable_route();
          route_action->set_cluster_header("x-cluster");

          Protobuf::Struct retry_cfg;
          (*retry_cfg.mutable_fields())["retry_on"].set_string_value("connect-failure");
          (*retry_cfg.mutable_fields())["refresh_cluster"].set_bool_value(true);
          (*retry_cfg.mutable_fields())["retry_cluster_header"].set_string_value("cluster_1");
          setTestRetryPolicy(*route_action, retry_cfg);
        });

    HttpIntegrationTest::initialize();
  }

  void setupLbSubsetRetry(bool runtime_enabled) {
    upstream_configs_ = {{/*is_tls=*/false, /*autonomous=*/false},
                         {/*is_tls=*/false, /*autonomous=*/false}};
    setUpstreamCount(2);
    setUpstreamProtocol(Http::CodecType::HTTP2);

    if (!runtime_enabled) {
      config_helper_.addRuntimeOverride(
          "envoy.reloadable_features.router_refresh_transport_and_lb_on_retry", "false");
    }

    const Network::Address::IpVersion ip_version = GetParam();
    config_helper_.addConfigModifier([ip_version](
                                         envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* cluster = bootstrap.mutable_static_resources()->mutable_clusters(0);
      cluster->set_lb_policy(envoy::config::cluster::v3::Cluster::ROUND_ROBIN);
      cluster->mutable_lb_subset_config()->set_fallback_policy(
          envoy::config::cluster::v3::Cluster::LbSubsetConfig::NO_FALLBACK);
      cluster->mutable_lb_subset_config()->add_subset_selectors()->add_keys("version");

      cluster->clear_load_assignment();
      auto* load_assignment = cluster->mutable_load_assignment();
      load_assignment->set_cluster_name(cluster->name());
      auto* endpoints = load_assignment->add_endpoints();

      for (const char* version : {"v1", "v2"}) {
        auto* lb_endpoint = endpoints->add_lb_endpoints();
        auto* addr = lb_endpoint->mutable_endpoint()->mutable_address()->mutable_socket_address();
        addr->set_address(Network::Test::getLoopbackAddressString(ip_version));
        addr->set_port_value(0);
        Envoy::Config::Metadata::mutableMetadataValue(*lb_endpoint->mutable_metadata(), "envoy.lb",
                                                      "version")
            .set_string_value(version);
      }
    });

    config_helper_.prependFilter(R"EOF(
name: set-initial-lb-version-filter
typed_config:
  "@type": type.googleapis.com/google.protobuf.StringValue
  value: "v1"
)EOF");
    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) {
          auto* route_action = hcm.mutable_route_config()
                                   ->mutable_virtual_hosts(0)
                                   ->mutable_routes(0)
                                   ->mutable_route();

          Protobuf::Struct retry_cfg;
          (*retry_cfg.mutable_fields())["retry_on"].set_string_value("5xx");
          (*retry_cfg.mutable_fields())["retry_lb_version"].set_string_value("v2");
          setTestRetryPolicy(*route_action, retry_cfg);
        });

    HttpIntegrationTest::initialize();
  }

  std::vector<UpstreamConfig> upstream_configs_{{/*is_tls=*/true, /*autonomous=*/false}};
  TestRefreshRetryPolicyFactory retry_policy_factory_;
  Registry::InjectFactory<Router::RetryPolicyFactory> retry_policy_factory_registration_;
  UniqueSimpleFilterConfig<SetInitialLbVersionFilter, Protobuf::StringValue>
      lb_version_filter_factory_;
  Registry::InjectFactory<Server::Configuration::NamedHttpFilterConfigFactory>
      lb_version_filter_registration_;
};

INSTANTIATE_TEST_SUITE_P(IpVersions, RetryRefreshIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(RetryRefreshIntegrationTest, RetryRefreshesAutoSniWhenAuthorityChanges) {
  upstream_configs_ = {{/*is_tls=*/true, /*autonomous=*/false}};
  setUpstreamCount(1);
  setUpstreamProtocol(Http::CodecType::HTTP1);

  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* cluster_0 = bootstrap.mutable_static_resources()->mutable_clusters(0);
    configureClusterTls(*cluster_0, /*auto_sni=*/true, /*auto_san_validation=*/true,
                        /*use_alpn=*/false);
  });

  config_helper_.addConfigModifier([](envoy::extensions::filters::network::http_connection_manager::
                                          v3::HttpConnectionManager& hcm) {
    auto* route_action =
        hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0)->mutable_route();
    Protobuf::Struct retry_cfg;
    (*retry_cfg.mutable_fields())["retry_on"].set_string_value("5xx");
    (*retry_cfg.mutable_fields())["retry_authority"].set_string_value("second.lyft.com");
    setTestRetryPolicy(*route_action, retry_cfg);
  });

  HttpIntegrationTest::initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
      {":method", "GET"},
      {":path", "/"},
      {":scheme", "http"},
      {":authority", "first.lyft.com"},
  });

  // Attempt 1 connects with SNI "first.lyft.com" and fails with 503.
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  EXPECT_EQ("first.lyft.com", fake_upstream_connection_->connection().ssl()->sni());
  EXPECT_EQ("first.lyft.com", upstream_request_->headers().getHostValue());
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);

  // Attempt 2 must open a new upstream TLS connection with refreshed SNI "second.lyft.com".
  FakeHttpConnectionPtr retry_connection;
  FakeStreamPtr retry_request;
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, retry_connection));
  ASSERT_TRUE(retry_connection->waitForNewStream(*dispatcher_, retry_request));
  ASSERT_TRUE(retry_request->waitForEndStream(*dispatcher_));
  EXPECT_EQ("second.lyft.com", retry_connection->connection().ssl()->sni());
  EXPECT_EQ("second.lyft.com", retry_request->headers().getHostValue());
  retry_request->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  ASSERT_TRUE(retry_connection->close());
  ASSERT_TRUE(retry_connection->waitForDisconnect());
  cleanupUpstreamAndDownstream();
}

TEST_P(RetryRefreshIntegrationTest,
       CrossClusterRetryClearsStaleAutoSniAndAutoSanOnStaticTlsCluster) {
  setupCrossClusterAutoSniToStaticTls(/*runtime_enabled=*/true);

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
      {":method", "GET"},
      {":path", "/"},
      {":scheme", "http"},
      {":authority", "invalid.example.com"},
      {"x-cluster", "cluster_0"},
  });

  // Attempt 1 fails SAN validation on cluster_0 because upstreamcert.pem only matches *.lyft.com.
  test_server_->waitForCounter("cluster.cluster_0.ssl.fail_verify_san", testing::Eq(1));

  // Attempt 2 fails over to cluster_1 (static SNI, no auto_sni / auto_san_validation).
  // Stale router-applied UpstreamServerName and UpstreamSubjectAltNames must be cleared so the
  // handshake succeeds with cluster_1's static SNI instead of failing SAN validation.
  ASSERT_TRUE(fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  EXPECT_EQ("static.example.com", fake_upstream_connection_->connection().ssl()->sni());
  upstream_request_->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(0U, test_server_->counter("cluster.cluster_1.ssl.fail_verify_san")->value());

  cleanupUpstreamAndDownstream();
}

TEST_P(RetryRefreshIntegrationTest, RuntimeGuardDisablesAutoSniAndSanClearOnRetry) {
  setupCrossClusterAutoSniToStaticTls(/*runtime_enabled=*/false);

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
      {":method", "GET"},
      {":path", "/"},
      {":scheme", "http"},
      {":authority", "invalid.example.com"},
      {"x-cluster", "cluster_0"},
  });

  // With the runtime flag disabled, stale UpstreamSubjectAltNames from cluster_0 stays in
  // FilterState and causes cluster_1's TLS handshake to fail SAN validation too.
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("503", response->headers().getStatusValue());
  test_server_->waitForCounter("cluster.cluster_0.ssl.fail_verify_san", testing::Eq(1));
  test_server_->waitForCounter("cluster.cluster_1.ssl.fail_verify_san", testing::Eq(1));

  cleanupUpstreamAndDownstream();
}

TEST_P(RetryRefreshIntegrationTest,
       CrossClusterRetryRefreshesUpstreamSchemeBetweenTlsAndPlaintext) {
  upstream_configs_ = {{/*is_tls=*/true, /*autonomous=*/false},
                       {/*is_tls=*/false, /*autonomous=*/false}};
  setUpstreamCount(2);
  setUpstreamProtocol(Http::CodecType::HTTP2);

  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* static_resources = bootstrap.mutable_static_resources();
    auto* cluster_0 = static_resources->mutable_clusters(0);
    configureClusterTls(*cluster_0, /*auto_sni=*/true, /*auto_san_validation=*/true,
                        /*use_alpn=*/true);

    auto* cluster_1 = static_resources->add_clusters();
    cluster_1->CopyFrom(*cluster_0);
    cluster_1->set_name("cluster_1");
    cluster_1->mutable_load_assignment()->set_cluster_name("cluster_1");
    cluster_1->clear_transport_socket();
    cluster_1->clear_typed_extension_protocol_options();
    ConfigHelper::HttpProtocolOptions plaintext_h2;
    plaintext_h2.mutable_explicit_http_config()->mutable_http2_protocol_options();
    ConfigHelper::setProtocolOptions(*cluster_1, plaintext_h2);
  });

  config_helper_.addConfigModifier([](envoy::extensions::filters::network::http_connection_manager::
                                          v3::HttpConnectionManager& hcm) {
    hcm.mutable_scheme_header_transformation()->set_match_upstream(true);
    auto* route_action =
        hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0)->mutable_route();
    route_action->set_cluster_header("x-cluster");

    Protobuf::Struct retry_cfg;
    (*retry_cfg.mutable_fields())["retry_on"].set_string_value("5xx");
    (*retry_cfg.mutable_fields())["refresh_cluster"].set_bool_value(true);
    (*retry_cfg.mutable_fields())["retry_cluster_header"].set_string_value("cluster_1");
    setTestRetryPolicy(*route_action, retry_cfg);
  });

  HttpIntegrationTest::initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
      {":method", "GET"},
      {":path", "/"},
      {":scheme", "http"},
      {":authority", "first.lyft.com"},
      {"x-cluster", "cluster_0"},
  });

  // Attempt 1 goes to TLS cluster_0 with :scheme refreshed to https.
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  EXPECT_EQ("https", upstream_request_->headers().getSchemeValue());
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);

  // Attempt 2 fails over to plaintext cluster_1 and refreshes :scheme back to http.
  FakeHttpConnectionPtr retry_connection;
  FakeStreamPtr retry_request;
  ASSERT_TRUE(fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, retry_connection));
  ASSERT_TRUE(retry_connection->waitForNewStream(*dispatcher_, retry_request));
  ASSERT_TRUE(retry_request->waitForEndStream(*dispatcher_));
  EXPECT_EQ("http", retry_request->headers().getSchemeValue());
  retry_request->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  ASSERT_TRUE(retry_connection->close());
  ASSERT_TRUE(retry_connection->waitForDisconnect());
  cleanupUpstreamAndDownstream();
}

TEST_P(RetryRefreshIntegrationTest, RetryRefreshesLbMetadataMatchCriteria) {
  setupLbSubsetRetry(/*runtime_enabled=*/true);

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  // Attempt 1 routes to the v1 endpoint (fake_upstreams_[0]) and fails with 503.
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);

  // onRetryAttempt updates envoy.lb dynamic metadata to v2; refreshed metadata_match_ routes
  // Attempt 2 to fake_upstreams_[1].
  FakeHttpConnectionPtr retry_connection;
  FakeStreamPtr retry_request;
  ASSERT_TRUE(fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, retry_connection));
  ASSERT_TRUE(retry_connection->waitForNewStream(*dispatcher_, retry_request));
  ASSERT_TRUE(retry_request->waitForEndStream(*dispatcher_));
  retry_request->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  ASSERT_TRUE(retry_connection->close());
  ASSERT_TRUE(retry_connection->waitForDisconnect());
  cleanupUpstreamAndDownstream();
}

TEST_P(RetryRefreshIntegrationTest, RuntimeGuardDisablesLbMetadataRefreshOnRetry) {
  setupLbSubsetRetry(/*runtime_enabled=*/false);

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  // Attempt 1 routes to the v1 endpoint (fake_upstreams_[0]) and fails with 503.
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);

  // With the runtime flag disabled, cached metadata_match_ stays pinned to v1 so Attempt 2 hits
  // fake_upstreams_[0] again on the multiplexed HTTP/2 connection instead of fake_upstreams_[1].
  FakeStreamPtr retry_request;
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, retry_request));
  ASSERT_TRUE(retry_request->waitForEndStream(*dispatcher_));
  retry_request->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  cleanupUpstreamAndDownstream();
}

} // namespace
} // namespace Envoy
