#include <atomic>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/config/core/v3/protocol.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/extensions/filters/http/router/v3/router.pb.h"
#include "envoy/extensions/filters/http/upstream_codec/v3/upstream_codec.pb.h"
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

class BufferedRetryBodyState : public StreamInfo::FilterState::Object {
public:
  static constexpr absl::string_view key() { return "test.buffered_retry_body"; }
  std::string body;
};

// Upstream HTTP filter that buffers Attempt 1's request body into downstream FilterState and
// injects the pre-buffered body on retry attempts via addDecodedData().
class UpstreamRetryBodyBufferFilter : public Http::PassThroughFilter {
public:
  constexpr static char name[] = "upstream-retry-body-buffer-filter";

  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap&, bool end_stream) override {
    auto& downstream_info = decoder_callbacks_->upstreamCallbacks()->downstreamStreamInfo();
    if (downstream_info.attemptCount().value_or(1) == 1 && !end_stream) {
      downstream_info.setShouldDisableRequestBodyBuffering(true);
    } else if (downstream_info.attemptCount().value_or(1) > 1 && end_stream) {
      injectBufferedBody(downstream_info);
    }
    return Http::FilterHeadersStatus::Continue;
  }

  Http::FilterDataStatus decodeData(Buffer::Instance& data, bool) override {
    auto& downstream_info = decoder_callbacks_->upstreamCallbacks()->downstreamStreamInfo();
    if (downstream_info.attemptCount().value_or(1) == 1) {
      auto* state = downstream_info.filterState()->getDataMutable<BufferedRetryBodyState>(
          BufferedRetryBodyState::key());
      if (state == nullptr) {
        auto obj = std::make_shared<BufferedRetryBodyState>();
        state = obj.get();
        downstream_info.filterState()->setData(BufferedRetryBodyState::key(), std::move(obj),
                                               StreamInfo::FilterState::LifeSpan::FilterChain);
      }
      state->body.append(data.toString());
    }
    return Http::FilterDataStatus::Continue;
  }

  Http::FilterTrailersStatus decodeTrailers(Http::RequestTrailerMap&) override {
    auto& downstream_info = decoder_callbacks_->upstreamCallbacks()->downstreamStreamInfo();
    if (downstream_info.attemptCount().value_or(1) > 1) {
      injectBufferedBody(downstream_info);
    }
    return Http::FilterTrailersStatus::Continue;
  }

private:
  void injectBufferedBody(StreamInfo::StreamInfo& downstream_info) {
    const auto* state = downstream_info.filterState()->getDataReadOnly<BufferedRetryBodyState>(
        BufferedRetryBodyState::key());
    if (state != nullptr && !state->body.empty()) {
      Buffer::OwnedImpl replayed(state->body);
      decoder_callbacks_->addDecodedData(replayed, false);
    }
  }
};

TEST_P(RetryRefreshIntegrationTest, UpstreamFilterBuffersAndReplaysRequestBodyOnRetry) {
  UniqueSimpleFilterConfig<UpstreamRetryBodyBufferFilter, Protobuf::StringValue>
      upstream_filter_factory;
  Registry::InjectFactory<Server::Configuration::UpstreamHttpFilterConfigFactory>
      upstream_filter_registration(upstream_filter_factory);

  upstream_configs_ = {{/*is_tls=*/false, /*autonomous=*/false}};
  setUpstreamCount(1);
  setDownstreamProtocol(Http::CodecType::HTTP2);
  setUpstreamProtocol(Http::CodecType::HTTP2);

  config_helper_.addConfigModifier([](envoy::extensions::filters::network::http_connection_manager::
                                          v3::HttpConnectionManager& hcm) {
    auto* route_action =
        hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0)->mutable_route();
    auto* retry_policy = route_action->mutable_retry_policy();
    retry_policy->set_retry_on("5xx");
    retry_policy->mutable_num_retries()->set_value(1);
    retry_policy->mutable_retry_back_off()->mutable_base_interval()->set_nanos(1000000);

    auto* router_filter_config = hcm.mutable_http_filters(hcm.http_filters_size() - 1);
    envoy::extensions::filters::http::router::v3::Router router_filter;
    std::ignore = router_filter_config->typed_config().UnpackTo(&router_filter);
    auto* buffer_filter = router_filter.add_upstream_http_filters();
    buffer_filter->set_name(UpstreamRetryBodyBufferFilter::name);
    std::ignore = buffer_filter->mutable_typed_config()->PackFrom(Protobuf::StringValue());
    auto* codec = router_filter.add_upstream_http_filters();
    codec->set_name("envoy.filters.http.upstream_codec");
    std::ignore = codec->mutable_typed_config()->PackFrom(
        envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec::default_instance());
    std::ignore = router_filter_config->mutable_typed_config()->PackFrom(router_filter);
  });

  HttpIntegrationTest::initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Case 1: Body-only POST retry (upstream filter injects body in decodeHeaders(end_stream=true)).
  {
    const std::string payload = "upstream-buffered-body-only";
    auto response =
        codec_client_->makeRequestWithBody(Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                                          {":path", "/body-only"},
                                                                          {":scheme", "http"},
                                                                          {":authority", "host"}},
                                           payload);

    ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
    ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
    EXPECT_EQ(payload, upstream_request_->body().toString());
    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);

    FakeStreamPtr retry_request;
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, retry_request));
    ASSERT_TRUE(retry_request->waitForEndStream(*dispatcher_));
    EXPECT_EQ(payload, retry_request->body().toString());
    retry_request->encodeHeaders(default_response_headers_, true);

    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }

  // Case 2: Body + trailers POST retry (upstream filter injects body in decodeTrailers()).
  {
    const std::string payload = "upstream-buffered-with-trailers";
    auto encoder_decoder =
        codec_client_->startRequest(Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                                   {":path", "/with-trailers"},
                                                                   {":scheme", "http"},
                                                                   {":authority", "host"}});
    request_encoder_ = &encoder_decoder.first;
    auto response = std::move(encoder_decoder.second);
    codec_client_->sendData(*request_encoder_, payload, false);
    Http::TestRequestTrailerMapImpl trailers{{"x-test-trailer", "yes"}};
    codec_client_->sendTrailers(*request_encoder_, trailers);

    FakeStreamPtr attempt1;
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, attempt1));
    ASSERT_TRUE(attempt1->waitForEndStream(*dispatcher_));
    EXPECT_EQ(payload, attempt1->body().toString());
    ASSERT_NE(nullptr, attempt1->trailers());
    EXPECT_EQ("yes", attempt1->trailers()
                         ->get(Http::LowerCaseString("x-test-trailer"))[0]
                         ->value()
                         .getStringView());
    attempt1->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);

    FakeStreamPtr attempt2;
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, attempt2));
    ASSERT_TRUE(attempt2->waitForEndStream(*dispatcher_));
    EXPECT_EQ(payload, attempt2->body().toString());
    ASSERT_NE(nullptr, attempt2->trailers());
    EXPECT_EQ("yes", attempt2->trailers()
                         ->get(Http::LowerCaseString("x-test-trailer"))[0]
                         ->value()
                         .getStringView());
    attempt2->encodeHeaders(default_response_headers_, true);

    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }

  cleanupUpstreamAndDownstream();
}

// Upstream HTTP filter matching the async StopIteration + injectDecodedDataToFilterChain() replay
// flow (e.g., ai_protocol_manager) when the router sends headers with end_stream=true on retry.
class AsyncUpstreamRetryBodyBufferFilter : public Http::PassThroughFilter {
public:
  constexpr static char name[] = "async-upstream-retry-body-buffer-filter";

  void onDestroy() override {
    if (replay_cb_ != nullptr) {
      replay_cb_->cancel();
    }
  }

  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap&, bool end_stream) override {
    auto& downstream_info = decoder_callbacks_->upstreamCallbacks()->downstreamStreamInfo();
    if (downstream_info.attemptCount().value_or(1) == 1 && !end_stream) {
      downstream_info.setShouldDisableRequestBodyBuffering(true);
      return Http::FilterHeadersStatus::Continue;
    }
    if (downstream_info.attemptCount().value_or(1) > 1) {
      if (end_stream) {
        replay_cb_ = decoder_callbacks_->dispatcher().createSchedulableCallback(
            [this]() { replayBufferedBody(/*has_trailers=*/false); });
        replay_cb_->scheduleCallbackCurrentIteration();
      }
      return Http::FilterHeadersStatus::StopIteration;
    }
    return Http::FilterHeadersStatus::Continue;
  }

  Http::FilterDataStatus decodeData(Buffer::Instance& data, bool) override {
    auto& downstream_info = decoder_callbacks_->upstreamCallbacks()->downstreamStreamInfo();
    if (downstream_info.attemptCount().value_or(1) == 1) {
      auto* state = downstream_info.filterState()->getDataMutable<BufferedRetryBodyState>(
          BufferedRetryBodyState::key());
      if (state == nullptr) {
        auto obj = std::make_shared<BufferedRetryBodyState>();
        state = obj.get();
        downstream_info.filterState()->setData(BufferedRetryBodyState::key(), std::move(obj),
                                               StreamInfo::FilterState::LifeSpan::FilterChain);
      }
      state->body.append(data.toString());
    }
    return Http::FilterDataStatus::Continue;
  }

  Http::FilterTrailersStatus decodeTrailers(Http::RequestTrailerMap&) override {
    auto& downstream_info = decoder_callbacks_->upstreamCallbacks()->downstreamStreamInfo();
    if (downstream_info.attemptCount().value_or(1) > 1) {
      replay_cb_ = decoder_callbacks_->dispatcher().createSchedulableCallback(
          [this]() { replayBufferedBody(/*has_trailers=*/true); });
      replay_cb_->scheduleCallbackCurrentIteration();
      return Http::FilterTrailersStatus::StopIteration;
    }
    return Http::FilterTrailersStatus::Continue;
  }

private:
  void replayBufferedBody(bool has_trailers) {
    const auto* state =
        decoder_callbacks_->upstreamCallbacks()
            ->downstreamStreamInfo()
            .filterState()
            ->getDataReadOnly<BufferedRetryBodyState>(BufferedRetryBodyState::key());
    if (state != nullptr && !state->body.empty()) {
      const size_t split = state->body.size() / 2;
      Buffer::OwnedImpl chunk1(state->body.substr(0, split));
      decoder_callbacks_->injectDecodedDataToFilterChain(chunk1, /*end_stream=*/false);
      Buffer::OwnedImpl chunk2(state->body.substr(split));
      decoder_callbacks_->injectDecodedDataToFilterChain(chunk2, /*end_stream=*/false);
    }
    if (has_trailers) {
      decoder_callbacks_->continueDecoding();
    } else {
      Buffer::OwnedImpl end_marker;
      decoder_callbacks_->injectDecodedDataToFilterChain(end_marker, /*end_stream=*/true);
    }
  }

  Event::SchedulableCallbackPtr replay_cb_;
};

TEST_P(RetryRefreshIntegrationTest,
       UpstreamFilterAsyncReplaysRequestBodyExceedingRouterBufferLimitOnRetry) {
  UniqueSimpleFilterConfig<AsyncUpstreamRetryBodyBufferFilter, Protobuf::StringValue>
      upstream_filter_factory;
  Registry::InjectFactory<Server::Configuration::UpstreamHttpFilterConfigFactory>
      upstream_filter_registration(upstream_filter_factory);

  upstream_configs_ = {{/*is_tls=*/false, /*autonomous=*/false}};
  setUpstreamCount(1);
  setDownstreamProtocol(Http::CodecType::HTTP2);
  setUpstreamProtocol(Http::CodecType::HTTP2);

  config_helper_.addConfigModifier([](envoy::extensions::filters::network::http_connection_manager::
                                          v3::HttpConnectionManager& hcm) {
    auto* route = hcm.mutable_route_config()->mutable_virtual_hosts(0)->mutable_routes(0);
    // Keep the route buffer limit smaller than the request body so router-side retry buffering
    // would overflow and abandon retries if shouldDisableRequestBodyBuffering() were not honored.
    route->mutable_request_body_buffer_limit()->set_value(16);
    auto* retry_policy = route->mutable_route()->mutable_retry_policy();
    retry_policy->set_retry_on("5xx");
    retry_policy->mutable_num_retries()->set_value(1);
    retry_policy->mutable_retry_back_off()->mutable_base_interval()->set_nanos(1000000);

    auto* router_filter_config = hcm.mutable_http_filters(hcm.http_filters_size() - 1);
    envoy::extensions::filters::http::router::v3::Router router_filter;
    std::ignore = router_filter_config->typed_config().UnpackTo(&router_filter);
    auto* buffer_filter = router_filter.add_upstream_http_filters();
    buffer_filter->set_name(AsyncUpstreamRetryBodyBufferFilter::name);
    std::ignore = buffer_filter->mutable_typed_config()->PackFrom(Protobuf::StringValue());
    auto* codec = router_filter.add_upstream_http_filters();
    codec->set_name("envoy.filters.http.upstream_codec");
    std::ignore = codec->mutable_typed_config()->PackFrom(
        envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec::default_instance());
    std::ignore = router_filter_config->mutable_typed_config()->PackFrom(router_filter);
  });

  HttpIntegrationTest::initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Case 1: Body-only POST exceeding route request_body_buffer_limit, replayed asynchronously via
  // StopIteration on decodeHeaders(end_stream=true) + injectDecodedDataToFilterChain().
  {
    const std::string payload = "async-upstream-buffered-body-larger-than-route-buffer-limit";
    auto response =
        codec_client_->makeRequestWithBody(Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                                          {":path", "/async-body"},
                                                                          {":scheme", "http"},
                                                                          {":authority", "host"}},
                                           payload);

    ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
    ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
    EXPECT_EQ(payload, upstream_request_->body().toString());
    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);

    FakeStreamPtr retry_request;
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, retry_request));
    ASSERT_TRUE(retry_request->waitForEndStream(*dispatcher_));
    EXPECT_EQ(payload, retry_request->body().toString());
    retry_request->encodeHeaders(default_response_headers_, true);

    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }

  // Case 2: Body + trailers POST exceeding route request_body_buffer_limit, replayed
  // asynchronously via injectDecodedDataToFilterChain() + continueDecoding() in decodeTrailers().
  {
    const std::string payload = "async-upstream-buffered-body-with-trailers-exceeding-limit";
    auto encoder_decoder =
        codec_client_->startRequest(Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                                   {":path", "/async-trailers"},
                                                                   {":scheme", "http"},
                                                                   {":authority", "host"}});
    request_encoder_ = &encoder_decoder.first;
    auto response = std::move(encoder_decoder.second);
    codec_client_->sendData(*request_encoder_, payload, false);
    Http::TestRequestTrailerMapImpl trailers{{"x-test-trailer", "yes"}};
    codec_client_->sendTrailers(*request_encoder_, trailers);

    FakeStreamPtr attempt1;
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, attempt1));
    ASSERT_TRUE(attempt1->waitForEndStream(*dispatcher_));
    EXPECT_EQ(payload, attempt1->body().toString());
    ASSERT_NE(nullptr, attempt1->trailers());
    EXPECT_EQ("yes", attempt1->trailers()
                         ->get(Http::LowerCaseString("x-test-trailer"))[0]
                         ->value()
                         .getStringView());
    attempt1->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);

    FakeStreamPtr attempt2;
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, attempt2));
    ASSERT_TRUE(attempt2->waitForEndStream(*dispatcher_));
    EXPECT_EQ(payload, attempt2->body().toString());
    ASSERT_NE(nullptr, attempt2->trailers());
    EXPECT_EQ("yes", attempt2->trailers()
                         ->get(Http::LowerCaseString("x-test-trailer"))[0]
                         ->value()
                         .getStringView());
    attempt2->encodeHeaders(default_response_headers_, true);

    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }

  cleanupUpstreamAndDownstream();
}

// Upstream HTTP filter that mutates request headers only on Attempt 1 so retries can directly
// assert that Attempt 1's upstream filter mutations were rolled back.
class MutateAttempt1UpstreamFilter : public Http::PassThroughFilter {
public:
  constexpr static char name[] = "mutate-attempt1-upstream-filter";

  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap& headers, bool) override {
    if (++attempt_count_ == 1) {
      headers.setPath("/mutated-by-attempt1-upstream-filter");
      headers.setCopy(Http::LowerCaseString("authorization"), "Bearer attempt1-upstream-token");
      headers.setCopy(Http::LowerCaseString("x-upstream-filter-mutated"), "yes");
    }
    return Http::FilterHeadersStatus::Continue;
  }

  static void reset() { attempt_count_.store(0); }

private:
  static std::atomic<int> attempt_count_;
};

std::atomic<int> MutateAttempt1UpstreamFilter::attempt_count_{0};

void addWeightedClusterConfig(
    envoy::config::route::v3::WeightedCluster::ClusterWeight* cluster_weight,
    absl::string_view cluster_name, absl::string_view tag, absl::string_view host_rewrite,
    absl::string_view header_to_remove) {
  cluster_weight->set_name(std::string(cluster_name));
  cluster_weight->mutable_weight()->set_value(50);
  cluster_weight->set_host_rewrite_literal(std::string(host_rewrite));

  auto* append_hdr = cluster_weight->add_request_headers_to_add();
  append_hdr->set_append_action(
      envoy::config::core::v3::HeaderValueOption::APPEND_IF_EXISTS_OR_ADD);
  append_hdr->mutable_header()->set_key("x-cluster-append");
  append_hdr->mutable_header()->set_value(absl::StrCat("from-", tag));

  auto* add_if_absent = cluster_weight->add_request_headers_to_add();
  add_if_absent->set_append_action(envoy::config::core::v3::HeaderValueOption::ADD_IF_ABSENT);
  add_if_absent->mutable_header()->set_key("x-add-if-absent");
  add_if_absent->mutable_header()->set_value(absl::StrCat(tag, "-default"));

  auto* formatted = cluster_weight->add_request_headers_to_add();
  formatted->set_append_action(
      envoy::config::core::v3::HeaderValueOption::OVERWRITE_IF_EXISTS_OR_ADD);
  formatted->mutable_header()->set_key("x-formatted-meta");
  formatted->mutable_header()->set_value(
      absl::StrCat(tag, ":attempt=%REQ(x-envoy-attempt-count)%:"
                        "timeout=%REQ(x-envoy-expected-rq-timeout-ms)%:"
                        "istimeout=%REQ(x-envoy-is-timeout-retry)%"));

  cluster_weight->add_request_headers_to_remove(std::string(header_to_remove));
}

TEST_P(RetryRefreshIntegrationTest,
       WeightedClusterCrossClusterMultiRetryRestoresAndReFinalizesHeaders) {
  MutateAttempt1UpstreamFilter::reset();
  UniqueSimpleFilterConfig<MutateAttempt1UpstreamFilter, Protobuf::StringValue>
      upstream_filter_factory;
  Registry::InjectFactory<Server::Configuration::UpstreamHttpFilterConfigFactory>
      upstream_filter_registration(upstream_filter_factory);

  upstream_configs_ = {{/*is_tls=*/true, /*autonomous=*/false},
                       {/*is_tls=*/true, /*autonomous=*/false}};
  setUpstreamCount(2);
  setUpstreamProtocol(Http::CodecType::HTTP1);

  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* static_resources = bootstrap.mutable_static_resources();
    auto* cluster_0 = static_resources->mutable_clusters(0);
    configureClusterTls(*cluster_0, /*auto_sni=*/true, /*auto_san_validation=*/true,
                        /*use_alpn=*/false);

    auto* cluster_1 = static_resources->add_clusters();
    cluster_1->CopyFrom(*cluster_0);
    cluster_1->set_name("cluster_1");
    cluster_1->mutable_load_assignment()->set_cluster_name("cluster_1");
  });

  config_helper_.addConfigModifier([](envoy::extensions::filters::network::http_connection_manager::
                                          v3::HttpConnectionManager& hcm) {
    auto* vhost = hcm.mutable_route_config()->mutable_virtual_hosts(0);
    vhost->set_include_request_attempt_count(true);
    vhost->set_include_is_timeout_retry_header(true);

    auto* route_action = vhost->mutable_routes(0)->mutable_route();
    route_action->clear_cluster();
    auto* weighted = route_action->mutable_weighted_clusters();
    addWeightedClusterConfig(weighted->add_clusters(), "cluster_0", "c0", "c0.lyft.com",
                             "x-strip-on-c0");
    addWeightedClusterConfig(weighted->add_clusters(), "cluster_1", "c1", "c1.lyft.com",
                             "x-strip-on-c1");

    auto* retry_policy = route_action->mutable_retry_policy();
    retry_policy->set_retry_on("5xx");
    retry_policy->mutable_num_retries()->set_value(2);
    retry_policy->mutable_retry_back_off()->mutable_base_interval()->set_nanos(1000000);
    retry_policy->set_refresh_cluster_on_retry(true);
    retry_policy->set_restore_request_headers_on_retry(true);

    // Attach the upstream HTTP filter to the router filter chain.
    auto* router_filter_config = hcm.mutable_http_filters(hcm.http_filters_size() - 1);
    envoy::extensions::filters::http::router::v3::Router router_filter;
    std::ignore = router_filter_config->typed_config().UnpackTo(&router_filter);
    auto* mutator = router_filter.add_upstream_http_filters();
    mutator->set_name(MutateAttempt1UpstreamFilter::name);
    std::ignore = mutator->mutable_typed_config()->PackFrom(Protobuf::StringValue());
    auto* codec = router_filter.add_upstream_http_filters();
    codec->set_name("envoy.filters.http.upstream_codec");
    std::ignore = codec->mutable_typed_config()->PackFrom(
        envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec::default_instance());
    std::ignore = router_filter_config->mutable_typed_config()->PackFrom(router_filter);
  });

  HttpIntegrationTest::initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(Http::TestRequestHeaderMapImpl{
      {":method", "GET"},
      {":path", "/v1/chat"},
      {":scheme", "http"},
      {":authority", "original.example.com"},
      {"authorization", "Bearer client-token"},
      {"x-cluster-append", "client"},
      {"x-strip-on-c0", "present-for-c1"},
      {"x-strip-on-c1", "present-for-c0"},
      {"x-envoy-upstream-stream-duration-ms", "60000"},
      {"x-envoy-upstream-rq-timeout-ms", "15000"},
      {"x-envoy-upstream-alt-stat-name", "alt_stat_test"},
  });

  auto cluster_tag = [](uint64_t idx) -> std::string { return idx == 0 ? "c0" : "c1"; };
  auto cluster_host = [](uint64_t idx) -> std::string {
    return idx == 0 ? "c0.lyft.com" : "c1.lyft.com";
  };
  auto get_header = [](const Http::RequestHeaderMap& hdrs, absl::string_view key) -> std::string {
    const auto vals = hdrs.get(Http::LowerCaseString(key));
    std::string out;
    for (size_t i = 0; i < vals.size(); ++i) {
      if (i > 0) {
        out.push_back(',');
      }
      out.append(vals[i]->value().getStringView());
    }
    return out;
  };
  auto verify_no_control_headers = [](const Http::RequestHeaderMap& hdrs) {
    EXPECT_EQ(nullptr, hdrs.EnvoyRetryOn());
    EXPECT_EQ(nullptr, hdrs.EnvoyMaxRetries());
    EXPECT_EQ(nullptr, hdrs.EnvoyUpstreamStreamDurationMs());
    EXPECT_EQ(nullptr, hdrs.EnvoyUpstreamRequestTimeoutMs());
    EXPECT_EQ(nullptr, hdrs.EnvoyUpstreamRequestPerTryTimeoutMs());
    EXPECT_EQ(nullptr, hdrs.EnvoyUpstreamAltStatName());
  };

  // Attempt 1 lands on either cluster_0 or cluster_1.
  FakeHttpConnectionPtr conn1;
  auto first_idx_opt = waitForNextUpstreamConnection({0, 1}, TestUtility::DefaultTimeout, conn1);
  ASSERT_TRUE(first_idx_opt.has_value());
  const uint64_t first_idx = *first_idx_opt;
  const uint64_t second_idx = 1 - first_idx;

  FakeStreamPtr req1;
  ASSERT_TRUE(conn1->waitForNewStream(*dispatcher_, req1));
  ASSERT_TRUE(req1->waitForEndStream(*dispatcher_));
  EXPECT_EQ(cluster_host(first_idx), conn1->connection().ssl()->sni());
  EXPECT_EQ(cluster_host(first_idx), req1->headers().getHostValue());
  // Upstream filter mutated Attempt 1's path/authorization/marker header.
  EXPECT_EQ("/mutated-by-attempt1-upstream-filter", req1->headers().getPathValue());
  EXPECT_EQ("Bearer attempt1-upstream-token", get_header(req1->headers(), "authorization"));
  EXPECT_EQ("yes", get_header(req1->headers(), "x-upstream-filter-mutated"));
  EXPECT_EQ(absl::StrCat("client,from-", cluster_tag(first_idx)),
            get_header(req1->headers(), "x-cluster-append"));
  EXPECT_EQ(absl::StrCat(cluster_tag(first_idx), "-default"),
            get_header(req1->headers(), "x-add-if-absent"));
  EXPECT_EQ(absl::StrCat(cluster_tag(first_idx), ":attempt=1:timeout=15000:istimeout="),
            get_header(req1->headers(), "x-formatted-meta"));
  EXPECT_TRUE(req1->headers()
                  .get(Http::LowerCaseString(absl::StrCat("x-strip-on-", cluster_tag(first_idx))))
                  .empty());
  EXPECT_EQ(absl::StrCat("present-for-", cluster_tag(first_idx)),
            get_header(req1->headers(), absl::StrCat("x-strip-on-", cluster_tag(second_idx))));
  verify_no_control_headers(req1->headers());
  req1->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);

  // Attempt 2 deterministically fails over to the other weighted cluster.
  FakeHttpConnectionPtr conn2;
  FakeStreamPtr req2;
  ASSERT_TRUE(fake_upstreams_[second_idx]->waitForHttpConnection(*dispatcher_, conn2));
  ASSERT_TRUE(conn2->waitForNewStream(*dispatcher_, req2));
  ASSERT_TRUE(req2->waitForEndStream(*dispatcher_));
  EXPECT_EQ(cluster_host(second_idx), conn2->connection().ssl()->sni());
  EXPECT_EQ(cluster_host(second_idx), req2->headers().getHostValue());
  // Attempt 1's upstream filter mutations and cluster_first headers must be rolled back.
  EXPECT_EQ("/v1/chat", req2->headers().getPathValue());
  EXPECT_EQ("Bearer client-token", get_header(req2->headers(), "authorization"));
  EXPECT_TRUE(req2->headers().get(Http::LowerCaseString("x-upstream-filter-mutated")).empty());
  EXPECT_EQ(absl::StrCat("client,from-", cluster_tag(second_idx)),
            get_header(req2->headers(), "x-cluster-append"));
  EXPECT_EQ(absl::StrCat(cluster_tag(second_idx), "-default"),
            get_header(req2->headers(), "x-add-if-absent"));
  EXPECT_THAT(get_header(req2->headers(), "x-formatted-meta"),
              testing::StartsWith(absl::StrCat(cluster_tag(second_idx), ":attempt=2:timeout=")));
  EXPECT_THAT(get_header(req2->headers(), "x-formatted-meta"),
              testing::EndsWith(":istimeout=false"));
  EXPECT_EQ(absl::StrCat("present-for-", cluster_tag(second_idx)),
            get_header(req2->headers(), absl::StrCat("x-strip-on-", cluster_tag(first_idx))));
  EXPECT_TRUE(req2->headers()
                  .get(Http::LowerCaseString(absl::StrCat("x-strip-on-", cluster_tag(second_idx))))
                  .empty());
  verify_no_control_headers(req2->headers());
  req2->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "503"}}, true);

  // Attempt 3 deterministically wraps back to first_idx without duplicating APPEND_IF_EXISTS_OR_ADD
  // headers or leaking second_idx headers.
  FakeStreamPtr req3;
  ASSERT_TRUE(conn1->waitForNewStream(*dispatcher_, req3));
  ASSERT_TRUE(req3->waitForEndStream(*dispatcher_));
  EXPECT_EQ(cluster_host(first_idx), req3->headers().getHostValue());
  EXPECT_EQ("/v1/chat", req3->headers().getPathValue());
  EXPECT_EQ("Bearer client-token", get_header(req3->headers(), "authorization"));
  EXPECT_EQ(absl::StrCat("client,from-", cluster_tag(first_idx)),
            get_header(req3->headers(), "x-cluster-append"));
  EXPECT_EQ(absl::StrCat(cluster_tag(first_idx), "-default"),
            get_header(req3->headers(), "x-add-if-absent"));
  EXPECT_THAT(get_header(req3->headers(), "x-formatted-meta"),
              testing::StartsWith(absl::StrCat(cluster_tag(first_idx), ":attempt=3:timeout=")));
  EXPECT_THAT(get_header(req3->headers(), "x-formatted-meta"),
              testing::EndsWith(":istimeout=false"));
  EXPECT_TRUE(req3->headers()
                  .get(Http::LowerCaseString(absl::StrCat("x-strip-on-", cluster_tag(first_idx))))
                  .empty());
  EXPECT_EQ(absl::StrCat("present-for-", cluster_tag(first_idx)),
            get_header(req3->headers(), absl::StrCat("x-strip-on-", cluster_tag(second_idx))));
  verify_no_control_headers(req3->headers());
  req3->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  ASSERT_TRUE(conn1->close());
  ASSERT_TRUE(conn1->waitForDisconnect());
  ASSERT_TRUE(conn2->close());
  ASSERT_TRUE(conn2->waitForDisconnect());
  cleanupUpstreamAndDownstream();
}

} // namespace
} // namespace Envoy
