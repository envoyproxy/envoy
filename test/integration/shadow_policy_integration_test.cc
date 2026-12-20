#include <algorithm>
#include <chrono>
#include <string>
#include <vector>

#include "envoy/extensions/access_loggers/file/v3/file.pb.h"
#include "envoy/extensions/filters/http/header_to_metadata/v3/header_to_metadata.pb.h"
#include "envoy/extensions/filters/http/router/v3/router.pb.h"
#include "envoy/extensions/filters/http/upstream_codec/v3/upstream_codec.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"

#include "test/integration/filters/add_body_filter.pb.h"
#include "test/integration/filters/repick_cluster_filter.h"
#include "test/integration/filters/test_filters.pb.h"
#include "test/integration/http_integration.h"
#include "test/integration/socket_interface_swap.h"
#include "test/test_common/test_runtime.h"

using testing::Eq;
using testing::Ge;
namespace Envoy {
namespace {

class ShadowPolicyIntegrationTest
    : public testing::TestWithParam<std::tuple<Network::Address::IpVersion, bool>>,
      public HttpIntegrationTest,
      public SocketInterfaceSwap {
public:
  ShadowPolicyIntegrationTest()
      : HttpIntegrationTest(Http::CodecType::HTTP2, std::get<0>(GetParam())),
        SocketInterfaceSwap(Network::Socket::Type::Stream) {
    setUpstreamProtocol(Http::CodecType::HTTP2);
    autonomous_upstream_ = true;
    setUpstreamCount(2);
  }

  // Adds a mirror policy that routes to cluster_header or cluster_name, in that order. Additionally
  // optionally registers an upstream HTTP filter on the cluster specified by
  // cluster_with_custom_filter_.
  void initialConfigSetup(const std::string& cluster_name, const std::string& cluster_header) {
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* cluster = bootstrap.mutable_static_resources()->add_clusters();
      cluster->MergeFrom(bootstrap.static_resources().clusters()[0]);
      cluster->set_name(std::string(Envoy::RepickClusterFilter::ClusterName));
      ConfigHelper::setHttp2(*cluster);
      if (cluster_with_custom_filter_.has_value()) {
        auto* cluster =
            bootstrap.mutable_static_resources()->mutable_clusters(*cluster_with_custom_filter_);

        ConfigHelper::HttpProtocolOptions protocol_options =
            MessageUtil::anyConvert<ConfigHelper::HttpProtocolOptions>(
                (*cluster->mutable_typed_extension_protocol_options())
                    ["envoy.extensions.upstreams.http.v3.HttpProtocolOptions"]);
        addUpstreamFilter(protocol_options, filter_name_);
        auto* upstream_codec = protocol_options.add_http_filters();
        upstream_codec->set_name("envoy.filters.http.upstream_codec");
        std::ignore = upstream_codec->mutable_typed_config()->PackFrom(
            envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec::
                default_instance());
        std::ignore = (*cluster->mutable_typed_extension_protocol_options())
                          ["envoy.extensions.upstreams.http.v3.HttpProtocolOptions"]
                              .PackFrom(protocol_options);
      }
    });

    // Set the mirror policy with cluster header or cluster name.
    config_helper_.addConfigModifier(
        [=, this](
            envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
                hcm) -> void {
          auto* mirror_policy = hcm.mutable_route_config()
                                    ->mutable_virtual_hosts(0)
                                    ->mutable_routes(0)
                                    ->mutable_route()
                                    ->add_request_mirror_policies();
          if (!cluster_header.empty()) {
            mirror_policy->set_cluster_header(cluster_header);
          } else {
            mirror_policy->set_cluster(cluster_name);
          }
          if (mirror_policy_modifier_ != nullptr) {
            mirror_policy_modifier_(*mirror_policy);
          }
        });
  }

  // Two cluster_1 endpoints in distinct ``version`` subsets make the chosen subset observable by
  // upstream index. Requires setUpstreamCount(3): cluster_0(1) + cluster_1(2).
  //   - cluster_1 endpoint[0] (``version: v1``) -> fake_upstreams_[1]
  //   - cluster_1 endpoint[1] (``version: v2``) -> fake_upstreams_[2]
  void setupDynamicMetadataSubsetConfig() {
    config_helper_.prependFilter(R"EOF(
name: envoy.filters.http.header_to_metadata
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.header_to_metadata.v3.Config
  request_rules:
    - header: x-version
      on_header_present:
        metadata_namespace: envoy.lb
        key: version
        type: STRING
)EOF");
    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) -> void {
          auto* metadata_match = hcm.mutable_route_config()
                                     ->mutable_virtual_hosts(0)
                                     ->mutable_routes(0)
                                     ->mutable_route()
                                     ->mutable_metadata_match();
          TestUtility::loadFromYaml(R"EOF(
            filterMetadata:
              envoy.lb:
                version: "v1"
        )EOF",
                                    *metadata_match);
        });
    config_helper_.addConfigModifier(
        [](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
          auto* clusters = bootstrap.mutable_static_resources()->mutable_clusters();
          for (auto& cluster : *clusters) {
            // Only the shadow target uses subset LB; cluster_0 stays a plain single-endpoint
            // cluster so the main request is unaffected by subset selection.
            if (cluster.name() != "cluster_1") {
              continue;
            }
            TestUtility::loadFromYaml(R"EOF(
            fallback_policy: NO_FALLBACK
            subsetSelectors:
              - keys:
                - "version"
          )EOF",
                                      *cluster.mutable_lb_subset_config());

            auto* locality = cluster.mutable_load_assignment()->mutable_endpoints(0);
            auto* endpoint_v1 = locality->mutable_lb_endpoints(0);
            // Second endpoint reuses the same loopback address (port 0) so setPorts() assigns it
            // the next fake upstream. Copy the address before setting metadata.
            auto* endpoint_v2 = locality->add_lb_endpoints();
            endpoint_v2->mutable_endpoint()->mutable_address()->CopyFrom(
                endpoint_v1->endpoint().address());

            TestUtility::loadFromYaml(R"EOF(
                filterMetadata:
                  envoy.lb:
                    version: "v1"
                )EOF",
                                      *endpoint_v1->mutable_metadata());
            TestUtility::loadFromYaml(R"EOF(
                filterMetadata:
                  envoy.lb:
                    version: "v2"
                )EOF",
                                      *endpoint_v2->mutable_metadata());
          }
        });
  }

  void sendRequestAndValidateResponse(int times_called = 1) {
    codec_client_ = makeHttpConnection(lookupPort("http"));

    IntegrationStreamDecoderPtr response =
        codec_client_->makeHeaderOnlyRequest(default_request_headers_);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().getStatusValue());
    if (filter_name_ != "add-body-filter") {
      EXPECT_EQ(10U, response->body().size());
    }
    test_server_->waitForCounter("cluster.cluster_1.internal.upstream_rq_completed",
                                 Ge(times_called));

    upstream_headers_ =
        reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[0].get())->lastRequestHeaders();
    EXPECT_TRUE(upstream_headers_ != nullptr);
    mirror_headers_ =
        reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[1].get())->lastRequestHeaders();
    EXPECT_TRUE(mirror_headers_ != nullptr);

    cleanupUpstreamAndDownstream();
  }

  void addUpstreamFilter(ConfigHelper::HttpProtocolOptions& protocol_options,
                         const std::string& name) {
    auto* filter = protocol_options.add_http_filters();
    filter->set_name(name);
    if (name == "on-local-reply-filter") {
      test::integration::filters::OnLocalReplyFilterConfig config;
      std::ignore = filter->mutable_typed_config()->PackFrom(config);
    } else if (name == "encoder-decoder-buffer-filter") {
      test::integration::filters::EncoderDecoderBufferFilterConfig config;
      std::ignore = filter->mutable_typed_config()->PackFrom(config);
    } else if (name == "add-body-filter") {
      test::integration::filters::AddBodyFilterConfig config;
      std::ignore = filter->mutable_typed_config()->PackFrom(config);
    } else {
      RELEASE_ASSERT(false, fmt::format("Unknown dynamic upstream filter: {}", name));
    }
  }

  const bool streaming_shadow_ = std::get<1>(GetParam());
  std::function<void(envoy::config::route::v3::RouteAction::RequestMirrorPolicy&)>
      mirror_policy_modifier_;
  std::optional<int> cluster_with_custom_filter_;
  std::string filter_name_ = "on-local-reply-filter";
  std::unique_ptr<Http::TestRequestHeaderMapImpl> upstream_headers_;
  std::unique_ptr<Http::TestRequestHeaderMapImpl> mirror_headers_;
  TestScopedRuntime scoped_runtime_;
};

INSTANTIATE_TEST_SUITE_P(
    IpVersionsAndStreaming, ShadowPolicyIntegrationTest,
    testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()), testing::Bool()),
    [](const ::testing::TestParamInfo<ShadowPolicyIntegrationTest::ParamType>& params) {
      return absl::StrCat(std::get<0>(params.param) == Network::Address::IpVersion::v4 ? "IPv4"
                                                                                       : "IPv6",
                          "_", std::get<1>(params.param) ? "streaming_shadow" : "buffered_shadow");
    });

TEST_P(ShadowPolicyIntegrationTest, Basic) {
  initialConfigSetup("cluster_1", "");
  initialize();

  sendRequestAndValidateResponse(1);
  sendRequestAndValidateResponse(2);

  test_server_->waitForCounter("cluster.cluster_1.upstream_rq_200", Eq(2));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.upstream_cx_total")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.upstream_cx_total")->value());
}

TEST_P(ShadowPolicyIntegrationTest, MirrorPolicyStats) {
  mirror_policy_modifier_ = [](envoy::config::route::v3::RouteAction::RequestMirrorPolicy& policy) {
    policy.set_stat_prefix("test_mirror");
  };
  initialConfigSetup("cluster_1", "");
  initialize();

  sendRequestAndValidateResponse(1);
  sendRequestAndValidateResponse(2);

  test_server_->waitForCounter("mirror.test_mirror.rq_success", Eq(2));
  EXPECT_EQ(2, test_server_->counter("mirror.test_mirror.rq_sampled")->value());
  EXPECT_EQ(0, test_server_->counter("mirror.test_mirror.rq_no_cluster")->value());
  EXPECT_EQ(2, test_server_->counter("mirror.test_mirror.rq_started")->value());
  EXPECT_EQ(0, test_server_->counter("mirror.test_mirror.rq_failure")->value());
  EXPECT_EQ(0, test_server_->counter("mirror.test_mirror.rq_cancelled")->value());
}

// A request with a body and trailers is mirrored with streamingShadow() rather than shadow().
TEST_P(ShadowPolicyIntegrationTest, MirrorPolicyStatsWithBodyAndTrailers) {
  if (!streaming_shadow_) {
    GTEST_SKIP() << "Not applicable for non-streaming shadows.";
  }
  mirror_policy_modifier_ = [](envoy::config::route::v3::RouteAction::RequestMirrorPolicy& policy) {
    policy.set_stat_prefix("test_mirror");
  };
  initialConfigSetup("cluster_1", "");
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto encoder_decoder = codec_client_->startRequest(default_request_headers_);
  IntegrationStreamDecoderPtr response = std::move(encoder_decoder.second);
  codec_client_->sendData(encoder_decoder.first, 10, false);
  codec_client_->sendTrailers(encoder_decoder.first,
                              Http::TestRequestTrailerMapImpl{{"trailer", "value"}});
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  test_server_->waitForCounter("mirror.test_mirror.rq_success", Eq(1));
  cleanupUpstreamAndDownstream();

  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.upstream_rq_200")->value());
  EXPECT_EQ(1, test_server_->counter("mirror.test_mirror.rq_sampled")->value());
  EXPECT_EQ(1, test_server_->counter("mirror.test_mirror.rq_started")->value());
  EXPECT_EQ(0, test_server_->counter("mirror.test_mirror.rq_failure")->value());
  EXPECT_EQ(0, test_server_->counter("mirror.test_mirror.rq_cancelled")->value());
}

TEST_P(ShadowPolicyIntegrationTest, MirrorPolicyStatsNon2xxIsFailure) {
  mirror_policy_modifier_ = [](envoy::config::route::v3::RouteAction::RequestMirrorPolicy& policy) {
    policy.set_stat_prefix("test_mirror");
  };
  initialConfigSetup("cluster_1", "");
  initialize();
  reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[1].get())
      ->setResponseHeaders(std::make_unique<Http::TestResponseHeaderMapImpl>(
          Http::TestResponseHeaderMapImpl({{":status", "503"}})));

  sendRequestAndValidateResponse(1);

  test_server_->waitForCounter("mirror.test_mirror.rq_failure", Eq(1));
  EXPECT_EQ(1, test_server_->counter("mirror.test_mirror.rq_started")->value());
  EXPECT_EQ(0, test_server_->counter("mirror.test_mirror.rq_success")->value());
}

TEST_P(ShadowPolicyIntegrationTest, MirrorPolicyStatsNoCluster) {
  mirror_policy_modifier_ = [](envoy::config::route::v3::RouteAction::RequestMirrorPolicy& policy) {
    policy.set_stat_prefix("test_mirror");
  };
  initialConfigSetup("", "mirror_cluster");
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  IntegrationStreamDecoderPtr response =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  cleanupUpstreamAndDownstream();

  EXPECT_EQ(1, test_server_->counter("mirror.test_mirror.rq_sampled")->value());
  EXPECT_EQ(1, test_server_->counter("mirror.test_mirror.rq_no_cluster")->value());
  EXPECT_EQ(0, test_server_->counter("mirror.test_mirror.rq_started")->value());
}

// Cluster-level mirror policies emit the same stats and replace the route-level policies.
TEST_P(ShadowPolicyIntegrationTest, ClusterMirrorPolicyStats) {
  mirror_policy_modifier_ = [](envoy::config::route::v3::RouteAction::RequestMirrorPolicy& policy) {
    policy.set_stat_prefix("route_mirror");
  };
  initialConfigSetup("cluster_1", "");
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    ConfigHelper::HttpProtocolOptions protocol_options;
    auto* policy = protocol_options.add_request_mirror_policies();
    policy->set_cluster("cluster_1");
    policy->set_stat_prefix("cluster_mirror");
    ConfigHelper::setProtocolOptions(*bootstrap.mutable_static_resources()->mutable_clusters(0),
                                     protocol_options);
  });
  initialize();

  sendRequestAndValidateResponse(1);

  test_server_->waitForCounter("mirror.cluster_mirror.rq_success", Eq(1));
  EXPECT_EQ(1, test_server_->counter("mirror.cluster_mirror.rq_sampled")->value());
  EXPECT_EQ(1, test_server_->counter("mirror.cluster_mirror.rq_started")->value());
  EXPECT_EQ(0, test_server_->counter("mirror.route_mirror.rq_sampled")->value());
  EXPECT_EQ(0, test_server_->counter("mirror.route_mirror.rq_started")->value());
}

// Mirror retry policy and timeout tests. The upstreams are driven by the tests, which answer the
// primary request and each mirror attempt.
class ShadowPolicyRetryAndTimeoutIntegrationTest : public ShadowPolicyIntegrationTest {
public:
  ShadowPolicyRetryAndTimeoutIntegrationTest() { autonomous_upstream_ = false; }

  // Mirrors to cluster_1 with a retry policy allowing one retry on retry_on.
  void configureMirrorRetryOn(const std::string& retry_on) {
    mirror_policy_modifier_ =
        [retry_on](envoy::config::route::v3::RouteAction::RequestMirrorPolicy& policy) {
          policy.set_stat_prefix("test_mirror");
          policy.mutable_retry_policy()->set_retry_on(retry_on);
          policy.mutable_retry_policy()->mutable_num_retries()->set_value(1);
        };
    initialConfigSetup("cluster_1", "");
  }

  // Sends a GET request, or a POST request with a body of body_size bytes if body_size is not 0.
  void sendRequest(uint64_t body_size = 0) {
    body_size_ = body_size;
    codec_client_ = makeHttpConnection(lookupPort("http"));
    if (body_size == 0) {
      response_ = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
      return;
    }
    response_ = codec_client_->makeRequestWithBody(
        Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                       {":path", "/test/long/url"},
                                       {":scheme", "http"},
                                       {":authority", "sni.lyft.com"}},
        body_size);
  }

  // Answers the primary request with a 200 and waits for the downstream response.
  void completePrimaryRequest() {
    ASSERT_TRUE(
        fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_main_));
    ASSERT_TRUE(
        fake_upstream_connection_main_->waitForNewStream(*dispatcher_, upstream_request_main_));
    ASSERT_TRUE(upstream_request_main_->waitForEndStream(*dispatcher_));
    EXPECT_EQ(body_size_, upstream_request_main_->bodyLength());
    upstream_request_main_->encodeHeaders(default_response_headers_, true);
    ASSERT_TRUE(response_->waitForEndStream());
    EXPECT_EQ("200", response_->headers().getStatusValue());
  }

  // Waits for the next attempt of the mirrored request, which is appended to mirror_attempts_.
  void waitForMirrorAttempt() {
    if (fake_upstream_connection_shadow_ == nullptr) {
      ASSERT_TRUE(fake_upstreams_[1]->waitForHttpConnection(*dispatcher_,
                                                            fake_upstream_connection_shadow_));
    }
    mirror_attempts_.emplace_back();
    ASSERT_TRUE(
        fake_upstream_connection_shadow_->waitForNewStream(*dispatcher_, mirror_attempts_.back()));
    ASSERT_TRUE(mirror_attempts_.back()->waitForEndStream(*dispatcher_));
    EXPECT_EQ(std::string(body_size_, 'a'), mirror_attempts_.back()->body().toString());
  }

  void respondToMirrorAttempt(const std::string& status) {
    mirror_attempts_.back()->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", status}},
                                           true);
  }

  void closeConnectionsAndCleanup() {
    for (FakeHttpConnectionPtr* connection :
         {&fake_upstream_connection_main_, &fake_upstream_connection_shadow_}) {
      if (*connection != nullptr) {
        ASSERT_TRUE((*connection)->close());
        ASSERT_TRUE((*connection)->waitForDisconnect());
      }
    }
    cleanupUpstreamAndDownstream();
  }

  void testMirrorTimeout(bool respect_expected_rq_timeout);

  uint64_t body_size_{0};
  IntegrationStreamDecoderPtr response_;
  FakeHttpConnectionPtr fake_upstream_connection_main_;
  FakeStreamPtr upstream_request_main_;
  FakeHttpConnectionPtr fake_upstream_connection_shadow_;
  std::vector<FakeStreamPtr> mirror_attempts_;
};

INSTANTIATE_TEST_SUITE_P(
    IpVersions, ShadowPolicyRetryAndTimeoutIntegrationTest,
    testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                     testing::Values(true)),
    [](const ::testing::TestParamInfo<ShadowPolicyIntegrationTest::ParamType>& params) {
      return std::get<0>(params.param) == Network::Address::IpVersion::v4 ? "IPv4" : "IPv6";
    });

// A mirror retried after a 503 counts as a single started and successful mirror.
TEST_P(ShadowPolicyRetryAndTimeoutIntegrationTest, MirrorRetryPolicy) {
  configureMirrorRetryOn("5xx");
  initialize();
  sendRequest();
  completePrimaryRequest();

  waitForMirrorAttempt();
  respondToMirrorAttempt("503");
  waitForMirrorAttempt();
  respondToMirrorAttempt("200");

  test_server_->waitForCounter("mirror.test_mirror.rq_success", Eq(1));
  EXPECT_EQ(1, test_server_->counter("mirror.test_mirror.rq_started")->value());
  EXPECT_EQ(0, test_server_->counter("mirror.test_mirror.rq_failure")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.upstream_rq_retry")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.upstream_rq_retry_success")->value());
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_rq_retry")->value());

  closeConnectionsAndCleanup();
}

// A mirror that fails all its attempts counts as a single started and failed mirror.
TEST_P(ShadowPolicyRetryAndTimeoutIntegrationTest, MirrorRetriesExhausted) {
  configureMirrorRetryOn("reset,5xx");
  initialize();
  sendRequest();
  completePrimaryRequest();

  waitForMirrorAttempt();
  mirror_attempts_.back()->encodeResetStream();
  waitForMirrorAttempt();
  respondToMirrorAttempt("503");

  test_server_->waitForCounter("mirror.test_mirror.rq_failure", Eq(1));
  EXPECT_EQ(1, test_server_->counter("mirror.test_mirror.rq_started")->value());
  EXPECT_EQ(0, test_server_->counter("mirror.test_mirror.rq_success")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.upstream_rq_retry")->value());
  EXPECT_EQ(1,
            test_server_->counter("cluster.cluster_1.upstream_rq_retry_limit_exceeded")->value());

  closeConnectionsAndCleanup();
}

// A cluster-level retry policy of the mirror cluster takes precedence over the retry policy of the
// mirror policy, as it does over route-level retry policies.
TEST_P(ShadowPolicyRetryAndTimeoutIntegrationTest, ClusterRetryPolicyOverridesMirrorRetryPolicy) {
  configureMirrorRetryOn("5xx");
  // cluster_1 is added by configureMirrorRetryOn().
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto& clusters = *bootstrap.mutable_static_resources()->mutable_clusters();
    auto it = std::find_if(clusters.begin(), clusters.end(),
                           [](const auto& cluster) { return cluster.name() == "cluster_1"; });
    ASSERT_NE(it, clusters.end());
    ConfigHelper::HttpProtocolOptions protocol_options;
    protocol_options.mutable_retry_policy()->set_retry_on("reset");
    ConfigHelper::setProtocolOptions(*it, protocol_options);
  });
  initialize();
  sendRequest();
  completePrimaryRequest();

  waitForMirrorAttempt();
  respondToMirrorAttempt("503");

  test_server_->waitForCounter("mirror.test_mirror.rq_failure", Eq(1));
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.upstream_rq_retry")->value());

  closeConnectionsAndCleanup();
}

// A mirrored body larger than the default async client buffer limit (64KiB), but within the route
// buffer limit, is retried in full.
TEST_P(ShadowPolicyRetryAndTimeoutIntegrationTest, BodyWithinBufferLimitIsRetriedInFull) {
  config_helper_.addConfigModifier([](ConfigHelper::HttpConnectionManager& hcm) {
    hcm.mutable_route_config()
        ->mutable_virtual_hosts(0)
        ->mutable_request_body_buffer_limit()
        ->set_value(1024 * 1024);
  });
  configureMirrorRetryOn("5xx");
  initialize();
  sendRequest(128 * 1024);
  completePrimaryRequest();

  waitForMirrorAttempt();
  respondToMirrorAttempt("503");
  waitForMirrorAttempt();
  respondToMirrorAttempt("200");

  test_server_->waitForCounter("mirror.test_mirror.rq_success", Eq(1));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.upstream_rq_retry")->value());
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.retry_or_shadow_abandoned")->value());

  closeConnectionsAndCleanup();
}

// A mirrored body over the route buffer limit is sent in full once, but is not retried.
TEST_P(ShadowPolicyRetryAndTimeoutIntegrationTest, BodyOverBufferLimitIsNotRetried) {
  config_helper_.addConfigModifier([](ConfigHelper::HttpConnectionManager& hcm) {
    hcm.mutable_route_config()
        ->mutable_virtual_hosts(0)
        ->mutable_request_body_buffer_limit()
        ->set_value(64 * 1024);
  });
  configureMirrorRetryOn("5xx");
  initialize();
  sendRequest(128 * 1024);
  completePrimaryRequest();

  waitForMirrorAttempt();
  respondToMirrorAttempt("503");

  test_server_->waitForCounter("mirror.test_mirror.rq_failure", Eq(1));
  EXPECT_EQ(1, test_server_->counter("mirror.test_mirror.rq_started")->value());
  EXPECT_EQ(0, test_server_->counter("mirror.test_mirror.rq_success")->value());
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.upstream_rq_retry")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.retry_or_shadow_abandoned")->value());
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.retry_or_shadow_abandoned")->value());

  closeConnectionsAndCleanup();
}

void ShadowPolicyRetryAndTimeoutIntegrationTest::testMirrorTimeout(
    bool respect_expected_rq_timeout) {
  mirror_policy_modifier_ = [](envoy::config::route::v3::RouteAction::RequestMirrorPolicy& policy) {
    policy.set_stat_prefix("test_mirror");
    policy.mutable_timeout()->set_nanos(200 * 1000 * 1000);
  };
  initialConfigSetup("cluster_1", "");
  if (respect_expected_rq_timeout) {
    config_helper_.addConfigModifier([](ConfigHelper::HttpConnectionManager& hcm) {
      envoy::extensions::filters::http::router::v3::Router router_config;
      router_config.set_respect_expected_rq_timeout(true);
      std::ignore = hcm.mutable_http_filters(hcm.http_filters_size() - 1)
                        ->mutable_typed_config()
                        ->PackFrom(router_config);
    });
  }
  initialize();
  sendRequest();

  waitForMirrorAttempt();
  // The timeout of the primary request does not leak into the mirror.
  EXPECT_EQ("200", mirror_attempts_.back()->headers().getEnvoyExpectedRequestTimeoutMsValue());

  // The mirror times out on its own timeout while the primary request is still pending.
  test_server_->waitForCounter("cluster.cluster_1.upstream_rq_timeout", Eq(1));
  test_server_->waitForCounter("mirror.test_mirror.rq_failure", Eq(1));

  completePrimaryRequest();
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_rq_timeout")->value());

  closeConnectionsAndCleanup();
}

TEST_P(ShadowPolicyRetryAndTimeoutIntegrationTest, MirrorTimeout) { testMirrorTimeout(false); }

// With respect_expected_rq_timeout, the mirror router must not take its timeout from the
// x-envoy-expected-rq-timeout-ms header set by the primary router before the headers are copied.
TEST_P(ShadowPolicyRetryAndTimeoutIntegrationTest, MirrorTimeoutWithRespectExpectedRqTimeout) {
  testMirrorTimeout(true);
}

// A per try timeout of the mirror retry policy triggers a retry, and the mirror timeout ends the
// attempts long before the retries are exhausted.
TEST_P(ShadowPolicyRetryAndTimeoutIntegrationTest, MirrorPerTryTimeoutWithinMirrorTimeout) {
  mirror_policy_modifier_ = [](envoy::config::route::v3::RouteAction::RequestMirrorPolicy& policy) {
    policy.set_stat_prefix("test_mirror");
    policy.mutable_retry_policy()->set_retry_on("5xx");
    policy.mutable_retry_policy()->mutable_num_retries()->set_value(100);
    policy.mutable_retry_policy()->mutable_per_try_timeout()->set_nanos(100 * 1000 * 1000);
    policy.mutable_timeout()->set_seconds(2);
  };
  initialConfigSetup("cluster_1", "");
  initialize();
  sendRequest();
  completePrimaryRequest();

  // The mirror attempts are not answered, so each one ends on the per try timeout.
  waitForMirrorAttempt();
  EXPECT_EQ("100", mirror_attempts_.back()->headers().getEnvoyExpectedRequestTimeoutMsValue());
  waitForMirrorAttempt();

  test_server_->waitForCounter("mirror.test_mirror.rq_failure", Eq(1));
  EXPECT_EQ(1, test_server_->counter("mirror.test_mirror.rq_started")->value());
  EXPECT_GE(test_server_->counter("cluster.cluster_1.upstream_rq_per_try_timeout")->value(), 1);
  EXPECT_GE(test_server_->counter("cluster.cluster_1.upstream_rq_retry")->value(), 1);
  EXPECT_EQ(0,
            test_server_->counter("cluster.cluster_1.upstream_rq_retry_limit_exceeded")->value());

  closeConnectionsAndCleanup();
}

// A mirror attempt reset before the end of the request leaves a retry waiting for its backoff timer
// when the request completes. Without a per try timeout, the mirror timeout still ends the mirror.
TEST_P(ShadowPolicyRetryAndTimeoutIntegrationTest, MirrorTimeoutDuringRetryBackoff) {
  mirror_policy_modifier_ = [](envoy::config::route::v3::RouteAction::RequestMirrorPolicy& policy) {
    policy.set_stat_prefix("test_mirror");
    policy.mutable_retry_policy()->set_retry_on("reset");
    policy.mutable_retry_policy()->mutable_num_retries()->set_value(1);
    // The jittered backoff is drawn below the base interval, which keeps the retry in backoff for
    // the whole test.
    policy.mutable_retry_policy()->mutable_retry_back_off()->mutable_base_interval()->set_seconds(
        1000000);
    policy.mutable_timeout()->set_nanos(200 * 1000 * 1000);
  };
  initialConfigSetup("cluster_1", "");
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto encoder_decoder =
      codec_client_->startRequest(Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                                 {":path", "/test/long/url"},
                                                                 {":scheme", "http"},
                                                                 {":authority", "sni.lyft.com"}});
  response_ = std::move(encoder_decoder.second);

  ASSERT_TRUE(
      fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_shadow_));
  mirror_attempts_.emplace_back();
  ASSERT_TRUE(
      fake_upstream_connection_shadow_->waitForNewStream(*dispatcher_, mirror_attempts_.back()));
  mirror_attempts_.back()->encodeResetStream();
  test_server_->waitForCounter("cluster.cluster_1.upstream_rq_rx_reset", Eq(1));

  // The request completes while the mirror retry is in backoff.
  body_size_ = 10;
  codec_client_->sendData(encoder_decoder.first, body_size_, true);

  test_server_->waitForCounter("mirror.test_mirror.rq_failure", Eq(1));
  EXPECT_EQ(1, test_server_->counter("mirror.test_mirror.rq_started")->value());
  EXPECT_EQ(0, test_server_->counter("mirror.test_mirror.rq_success")->value());
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_1.upstream_rq_retry")->value());

  completePrimaryRequest();
  closeConnectionsAndCleanup();
}

TEST_P(ShadowPolicyIntegrationTest, BasicWithLimits) {
  initialConfigSetup("cluster_1", "");
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    bootstrap.mutable_static_resources()
        ->mutable_clusters(0)
        ->set_connection_pool_per_downstream_connection(true);
    bootstrap.mutable_static_resources()
        ->mutable_clusters(1)
        ->set_connection_pool_per_downstream_connection(true);
  });
  initialize();

  sendRequestAndValidateResponse(1);
  sendRequestAndValidateResponse(2);

  test_server_->waitForCounter("cluster.cluster_1.upstream_rq_200", Eq(2));
  EXPECT_EQ(2, test_server_->counter("cluster.cluster_0.upstream_cx_total")->value());
  // https://github.com/envoyproxy/envoy/issues/26820
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.upstream_cx_total")->value());
}

TEST_P(ShadowPolicyIntegrationTest, RequestMirrorPolicyWithDownstreamReset) {
  if (!streaming_shadow_) {
    GTEST_SKIP() << "Not applicable for non-streaming shadows.";
  }
  autonomous_upstream_ = false;
  mirror_policy_modifier_ = [](envoy::config::route::v3::RouteAction::RequestMirrorPolicy& policy) {
    policy.set_stat_prefix("test_mirror");
  };
  initialConfigSetup("cluster_1", "");
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
  request_headers.addCopy("potato", "salad");
  std::pair<Http::RequestEncoder&, IntegrationStreamDecoderPtr> result =
      codec_client_->startRequest(request_headers, false);
  auto& encoder = result.first;
  auto response = std::move(result.second);

  FakeHttpConnectionPtr fake_upstream_connection_main;
  FakeStreamPtr upstream_request_main;
  ASSERT_TRUE(
      fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_main));
  ASSERT_TRUE(fake_upstream_connection_main->waitForNewStream(*dispatcher_, upstream_request_main));
  FakeHttpConnectionPtr fake_upstream_connection_shadow;
  FakeStreamPtr upstream_request_shadow;
  ASSERT_TRUE(
      fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_shadow));
  ASSERT_TRUE(
      fake_upstream_connection_shadow->waitForNewStream(*dispatcher_, upstream_request_shadow));
  ASSERT_TRUE(upstream_request_main->waitForHeadersComplete());
  ASSERT_TRUE(upstream_request_shadow->waitForHeadersComplete());
  EXPECT_EQ(upstream_request_main->headers().get(Http::LowerCaseString("potato"))[0]->value(),
            "salad");
  EXPECT_EQ(upstream_request_shadow->headers().get(Http::LowerCaseString("potato"))[0]->value(),
            "salad");

  codec_client_->sendReset(encoder);

  ASSERT_TRUE(upstream_request_main->waitForReset());
  ASSERT_TRUE(upstream_request_shadow->waitForReset());
  ASSERT_TRUE(fake_upstream_connection_main->close());
  ASSERT_TRUE(fake_upstream_connection_shadow->close());
  ASSERT_TRUE(fake_upstream_connection_main->waitForDisconnect());
  ASSERT_TRUE(fake_upstream_connection_shadow->waitForDisconnect());

  EXPECT_FALSE(upstream_request_main->complete());
  EXPECT_FALSE(upstream_request_shadow->complete());
  EXPECT_FALSE(response->complete());

  cleanupUpstreamAndDownstream();

  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_cx_total")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_cx_total")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_rq_tx_reset")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_rq_tx_reset")->value(), 1);
  // The mirror body was still streaming when the downstream reset, so the mirror is cancelled.
  test_server_->waitForCounter("mirror.test_mirror.rq_cancelled", Eq(1));
  EXPECT_EQ(1, test_server_->counter("mirror.test_mirror.rq_started")->value());
  EXPECT_EQ(0, test_server_->counter("mirror.test_mirror.rq_failure")->value());
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_rq_completed")->value(), 0);
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_rq_completed")->value(), 0);
}

TEST_P(ShadowPolicyIntegrationTest, RequestMirrorPolicyWithMainUpstreamReset) {
  if (!streaming_shadow_) {
    GTEST_SKIP() << "Not applicable for non-streaming shadows.";
  }
  autonomous_upstream_ = false;
  initialConfigSetup("cluster_1", "");
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
  request_headers.addCopy("potato", "salad");
  std::pair<Http::RequestEncoder&, IntegrationStreamDecoderPtr> result =
      codec_client_->startRequest(request_headers, false);
  auto response = std::move(result.second);

  FakeHttpConnectionPtr fake_upstream_connection_main;
  FakeStreamPtr upstream_request_main;
  ASSERT_TRUE(
      fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_main));
  ASSERT_TRUE(fake_upstream_connection_main->waitForNewStream(*dispatcher_, upstream_request_main));
  FakeHttpConnectionPtr fake_upstream_connection_shadow;
  FakeStreamPtr upstream_request_shadow;
  ASSERT_TRUE(
      fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_shadow));
  ASSERT_TRUE(
      fake_upstream_connection_shadow->waitForNewStream(*dispatcher_, upstream_request_shadow));
  ASSERT_TRUE(upstream_request_main->waitForHeadersComplete());
  ASSERT_TRUE(upstream_request_shadow->waitForHeadersComplete());

  // Send upstream reset on main request.
  upstream_request_main->encodeResetStream();
  ASSERT_TRUE(response->waitForReset());
  ASSERT_TRUE(upstream_request_shadow->waitForReset());

  ASSERT_TRUE(upstream_request_shadow->waitForReset());
  ASSERT_TRUE(fake_upstream_connection_main->close());
  ASSERT_TRUE(fake_upstream_connection_shadow->close());
  ASSERT_TRUE(fake_upstream_connection_main->waitForDisconnect());
  ASSERT_TRUE(fake_upstream_connection_shadow->waitForDisconnect());

  EXPECT_FALSE(upstream_request_main->complete());
  EXPECT_FALSE(upstream_request_shadow->complete());
  EXPECT_TRUE(response->complete());

  cleanupUpstreamAndDownstream();

  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_cx_total")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_cx_total")->value(), 1);
  // Main cluster saw remote reset; shadow cluster saw local reset.
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_rq_rx_reset")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_rq_tx_reset")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_rq_completed")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_rq_completed")->value(), 0);
}

TEST_P(ShadowPolicyIntegrationTest, RequestMirrorPolicyWithShadowUpstreamReset) {
  if (!streaming_shadow_) {
    GTEST_SKIP() << "Not applicable for non-streaming shadows.";
  }
  autonomous_upstream_ = false;
  initialConfigSetup("cluster_1", "");
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
  request_headers.addCopy("potato", "salad");
  std::pair<Http::RequestEncoder&, IntegrationStreamDecoderPtr> result =
      codec_client_->startRequest(request_headers, false);
  auto& encoder = result.first;
  auto response = std::move(result.second);

  FakeHttpConnectionPtr fake_upstream_connection_main;
  FakeStreamPtr upstream_request_main;
  ASSERT_TRUE(
      fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_main));
  ASSERT_TRUE(fake_upstream_connection_main->waitForNewStream(*dispatcher_, upstream_request_main));
  FakeHttpConnectionPtr fake_upstream_connection_shadow;
  FakeStreamPtr upstream_request_shadow;
  ASSERT_TRUE(
      fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_shadow));
  ASSERT_TRUE(
      fake_upstream_connection_shadow->waitForNewStream(*dispatcher_, upstream_request_shadow));
  ASSERT_TRUE(upstream_request_main->waitForHeadersComplete());
  ASSERT_TRUE(upstream_request_shadow->waitForHeadersComplete());

  // Send upstream reset on shadow request.
  upstream_request_shadow->encodeResetStream();
  test_server_->waitForCounter("cluster.cluster_1.upstream_rq_rx_reset", Eq(1));

  codec_client_->sendData(encoder, 20, true);
  ASSERT_TRUE(upstream_request_main->waitForData(*dispatcher_, 20));
  ASSERT_TRUE(upstream_request_main->waitForEndStream(*dispatcher_));
  upstream_request_main->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(fake_upstream_connection_main->close());
  ASSERT_TRUE(fake_upstream_connection_shadow->close());
  ASSERT_TRUE(fake_upstream_connection_main->waitForDisconnect());
  ASSERT_TRUE(fake_upstream_connection_shadow->waitForDisconnect());

  EXPECT_TRUE(upstream_request_main->complete());
  EXPECT_FALSE(upstream_request_shadow->complete());
  EXPECT_TRUE(response->complete());

  cleanupUpstreamAndDownstream();

  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_cx_total")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_cx_total")->value(), 1);
  // Main cluster saw no reset; shadow cluster saw remote reset.
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_rq_rx_reset")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_rq_completed")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_rq_completed")->value(), 1);
}

// Test a downstream timeout before end stream has been sent.
TEST_P(ShadowPolicyIntegrationTest, RequestMirrorPolicyWithEarlyDownstreamTimeout) {
  if (!streaming_shadow_) {
    GTEST_SKIP() << "Not applicable for non-streaming shadows.";
  }
  autonomous_upstream_ = false;
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        // 100 millisecond timeout.
        hcm.mutable_stream_idle_timeout()->set_seconds(0);
        hcm.mutable_stream_idle_timeout()->set_nanos(100 * 1000 * 1000);
      });
  initialConfigSetup("cluster_1", "");
  config_helper_.disableDelayClose();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
  request_headers.addCopy("potato", "salad");
  std::pair<Http::RequestEncoder&, IntegrationStreamDecoderPtr> result =
      codec_client_->startRequest(request_headers, false);
  auto response = std::move(result.second);

  FakeHttpConnectionPtr fake_upstream_connection_main;
  FakeStreamPtr upstream_request_main;
  ASSERT_TRUE(
      fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_main));
  ASSERT_TRUE(fake_upstream_connection_main->waitForNewStream(*dispatcher_, upstream_request_main));
  FakeHttpConnectionPtr fake_upstream_connection_shadow;
  FakeStreamPtr upstream_request_shadow;
  ASSERT_TRUE(
      fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_shadow));
  ASSERT_TRUE(
      fake_upstream_connection_shadow->waitForNewStream(*dispatcher_, upstream_request_shadow));
  ASSERT_TRUE(upstream_request_main->waitForHeadersComplete());
  ASSERT_TRUE(upstream_request_shadow->waitForHeadersComplete());

  // Eventually the request will time out.
  ASSERT_TRUE(response->waitForReset());
  ASSERT_TRUE(upstream_request_main->waitForReset());
  ASSERT_TRUE(upstream_request_shadow->waitForReset());

  // Clean up.
  ASSERT_TRUE(fake_upstream_connection_main->close());
  ASSERT_TRUE(fake_upstream_connection_shadow->close());
  ASSERT_TRUE(fake_upstream_connection_main->waitForDisconnect());
  ASSERT_TRUE(fake_upstream_connection_shadow->waitForDisconnect());

  EXPECT_FALSE(upstream_request_main->complete());
  EXPECT_FALSE(upstream_request_shadow->complete());

  cleanupUpstreamAndDownstream();

  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_cx_total")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_cx_total")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_rq_tx_reset")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_rq_tx_reset")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_rq_completed")->value(), 0);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_rq_completed")->value(), 0);
}

// Test a downstream timeout after end stream has been sent by the client where the shadow request
// completes.
TEST_P(ShadowPolicyIntegrationTest, RequestMirrorPolicyWithLateDownstreamTimeoutAndShadowComplete) {
  if (!streaming_shadow_) {
    GTEST_SKIP() << "Not applicable for non-streaming shadows.";
  }
  autonomous_upstream_ = false;
  initialConfigSetup("cluster_1", "");
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        // 100 millisecond timeout.
        hcm.mutable_stream_idle_timeout()->set_seconds(0);
        hcm.mutable_stream_idle_timeout()->set_nanos(100 * 1000 * 1000);
      });
  config_helper_.disableDelayClose();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
  request_headers.addCopy("potato", "salad");
  // Send whole request.
  std::pair<Http::RequestEncoder&, IntegrationStreamDecoderPtr> result =
      codec_client_->startRequest(request_headers, true);
  auto response = std::move(result.second);

  FakeHttpConnectionPtr fake_upstream_connection_main;
  FakeStreamPtr upstream_request_main;
  ASSERT_TRUE(
      fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_main));
  ASSERT_TRUE(fake_upstream_connection_main->waitForNewStream(*dispatcher_, upstream_request_main));
  FakeHttpConnectionPtr fake_upstream_connection_shadow;
  FakeStreamPtr upstream_request_shadow;
  ASSERT_TRUE(
      fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_shadow));
  ASSERT_TRUE(
      fake_upstream_connection_shadow->waitForNewStream(*dispatcher_, upstream_request_shadow));
  ASSERT_TRUE(upstream_request_main->waitForHeadersComplete());
  ASSERT_TRUE(upstream_request_shadow->waitForHeadersComplete());
  upstream_request_shadow->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(fake_upstream_connection_shadow->close());
  ASSERT_TRUE(fake_upstream_connection_shadow->waitForDisconnect());
  EXPECT_TRUE(upstream_request_shadow->complete());

  // Eventually the main request will time out.
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(upstream_request_main->waitForReset());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ(response->headers().getStatusValue(), "504");

  // Clean up.
  ASSERT_TRUE(fake_upstream_connection_main->close());
  ASSERT_TRUE(fake_upstream_connection_main->waitForDisconnect());

  cleanupUpstreamAndDownstream();

  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_cx_total")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_cx_total")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_rq_tx_reset")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_rq_tx_reset")->value(), 0);
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_rq_completed")->value(), 0);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_rq_completed")->value(), 1);
}

// Test a shadow timeout after the main request completes.
TEST_P(ShadowPolicyIntegrationTest, RequestMirrorPolicyWithShadowOnlyTimeout) {
  if (!streaming_shadow_) {
    GTEST_SKIP() << "Not applicable for non-streaming shadows.";
  }
  autonomous_upstream_ = false;
  initialConfigSetup("cluster_1", "");
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        // 100 millisecond timeout. The shadow inherits the timeout value from the route.
        auto* route_config = hcm.mutable_route_config();
        auto* virtual_host = route_config->mutable_virtual_hosts(0);
        auto* route = virtual_host->mutable_routes(0)->mutable_route();
        route->mutable_timeout()->set_seconds(0);
        route->mutable_timeout()->set_nanos(100 * 1000 * 1000);
      });
  config_helper_.disableDelayClose();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
  request_headers.addCopy("potato", "salad");
  // Send whole request.
  std::pair<Http::RequestEncoder&, IntegrationStreamDecoderPtr> result =
      codec_client_->startRequest(request_headers, true);
  auto response = std::move(result.second);

  FakeHttpConnectionPtr fake_upstream_connection_main;
  FakeStreamPtr upstream_request_main;
  ASSERT_TRUE(
      fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_main));
  ASSERT_TRUE(fake_upstream_connection_main->waitForNewStream(*dispatcher_, upstream_request_main));
  FakeHttpConnectionPtr fake_upstream_connection_shadow;
  FakeStreamPtr upstream_request_shadow;
  ASSERT_TRUE(
      fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_shadow));
  ASSERT_TRUE(
      fake_upstream_connection_shadow->waitForNewStream(*dispatcher_, upstream_request_shadow));
  ASSERT_TRUE(upstream_request_main->waitForHeadersComplete());
  ASSERT_TRUE(upstream_request_shadow->waitForHeadersComplete());

  upstream_request_main->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());

  // Eventually the shadow request will time out.
  ASSERT_TRUE(upstream_request_shadow->waitForReset());

  // Clean up.
  ASSERT_TRUE(fake_upstream_connection_main->close());
  ASSERT_TRUE(fake_upstream_connection_main->waitForDisconnect());
  ASSERT_TRUE(fake_upstream_connection_shadow->close());
  ASSERT_TRUE(fake_upstream_connection_shadow->waitForDisconnect());

  cleanupUpstreamAndDownstream();

  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_cx_total")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_cx_total")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_rq_tx_reset")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_rq_timeout")->value(), 1);
}

TEST_P(ShadowPolicyIntegrationTest, MainRequestOverBufferLimit) {
  if (!streaming_shadow_) {
    GTEST_SKIP() << "Not applicable for non-streaming shadows.";
  }
  autonomous_upstream_ = true;
  // A local reply is triggered so the upstream stream will be incomplete.
  autonomous_allow_incomplete_streams_ = true;

  cluster_with_custom_filter_ = 0;
  filter_name_ = "encoder-decoder-buffer-filter";
  initialConfigSetup("cluster_1", "");
  config_helper_.setBufferLimits(1024, 1024);
  config_helper_.disableDelayClose();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
  request_headers.addCopy("potato", "salad");
  // Send whole (large) request.
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/dynamo/url"},
                                     {":scheme", "http"},
                                     {":authority", "sni.lyft.com"},
                                     {"x-forwarded-for", "10.0.0.1"},
                                     {"x-envoy-retry-on", "5xx"}},
      1024 * 65);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());

  cleanupUpstreamAndDownstream();

  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_cx_total")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_cx_total")->value(), 1);
  // The encoder-decoder-buffer-filter will buffer too much data triggering a local reply.
  test_server_->waitForCounter("http.config_test.downstream_rq_4xx", Eq(1));
}

TEST_P(ShadowPolicyIntegrationTest, ShadowRequestOverBufferLimit) {
  if (!streaming_shadow_) {
    GTEST_SKIP() << "Not applicable for non-streaming shadows.";
  }
  autonomous_upstream_ = true;
  cluster_with_custom_filter_ = 1;
  filter_name_ = "encoder-decoder-buffer-filter";
  initialConfigSetup("cluster_1", "");
  config_helper_.setBufferLimits(1024, 1024);
  config_helper_.disableDelayClose();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
  request_headers.addCopy("potato", "salad");
  // Send whole (large) request.
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/dynamo/url"},
                                     {":scheme", "http"},
                                     {":authority", "sni.lyft.com"},
                                     {"x-forwarded-for", "10.0.0.1"},
                                     {"x-envoy-retry-on", "5xx"}},
      1024 * 65);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ(response->headers().getStatusValue(), "200");

  cleanupUpstreamAndDownstream();

  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_cx_total")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_cx_total")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_rq_completed")->value(), 1);
  // The request to the shadow upstream never completed due to buffer overflow.
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_rq_completed")->value(), 0);
}

TEST_P(ShadowPolicyIntegrationTest, ShadowRequestOverRouteBufferLimit) {
  if (!streaming_shadow_) {
    GTEST_SKIP() << "Not applicable for non-streaming shadows.";
  }
  autonomous_upstream_ = true;
  cluster_with_custom_filter_ = 1;
  filter_name_ = "encoder-decoder-buffer-filter";
  initialConfigSetup("cluster_1", "");
  config_helper_.addConfigModifier([](ConfigHelper::HttpConnectionManager& hcm) {
    hcm.mutable_route_config()
        ->mutable_virtual_hosts(0)
        ->mutable_request_body_buffer_limit()
        ->set_value(0);
  });
  config_helper_.disableDelayClose();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
  request_headers.addCopy("potato", "salad");
  // Send whole (large) request.
  auto response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/dynamo/url"},
                                     {":scheme", "http"},
                                     {":authority", "sni.lyft.com"},
                                     {"x-forwarded-for", "10.0.0.1"},
                                     {"x-envoy-retry-on", "5xx"}},
      1024 * 65);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ(response->headers().getStatusValue(), "200");

  cleanupUpstreamAndDownstream();

  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_cx_total")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_cx_total")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_rq_completed")->value(), 1);
  // The request to the shadow upstream never completed due to buffer overflow.
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_rq_completed")->value(), 0);
}

TEST_P(ShadowPolicyIntegrationTest, BackedUpConnectionBeforeShadowBegins) {
  if (!streaming_shadow_) {
    GTEST_SKIP() << "Not applicable for non-streaming shadows.";
  }
  autonomous_upstream_ = true;
  autonomous_allow_incomplete_streams_ = true;
  initialConfigSetup("cluster_1", "");
  // Shrink the shadow buffer size.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bs) {
    auto* shadow_cluster = bs.mutable_static_resources()->mutable_clusters(1);
    shadow_cluster->mutable_per_connection_buffer_limit_bytes()->set_value(1024);
  });

  // Add a route directly for the shadow.
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* route_1 = hcm.mutable_route_config()->mutable_virtual_hosts(0)->add_routes();
        route_1->mutable_route()->set_cluster("cluster_1");
        route_1->mutable_match()->set_prefix("/shadow");
        hcm.mutable_route_config()
            ->mutable_virtual_hosts(0)
            ->mutable_routes(0)
            ->mutable_match()
            ->set_prefix("/main");
      });
  initialize();

  write_matcher_->setDestinationPort(fake_upstreams_[1]->localAddress()->ip()->port());
  write_matcher_->setWriteReturnsEagain();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  // Send an initial request to `cluster_1` directly, which will fill the connection buffer.
  auto shadow_direct_response = codec_client_->makeRequestWithBody(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/shadow"},
                                     {":scheme", "http"},
                                     {":authority", "sni.lyft.com"},
                                     {"x-forwarded-for", "10.0.0.1"},
                                     {"x-envoy-retry-on", "5xx"}},
      1024 * 3);

  // Initiate a request to the main route.
  std::pair<Http::RequestEncoder&, IntegrationStreamDecoderPtr> result =
      codec_client_->startRequest(Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                                 {":path", "/main"},
                                                                 {":scheme", "http"},
                                                                 {":authority", "sni.lyft.com"},
                                                                 {"x-forwarded-for", "10.0.0.1"},
                                                                 {"x-envoy-retry-on", "5xx"}},
                                  false);
  auto& encoder = result.first;
  auto main_response = std::move(result.second);

  // Connecting to the shadow stream should cause backpressure due to connection backup.
  test_server_->waitForCounter("http.config_test.downstream_flow_control_paused_reading_total",
                               Eq(1));

  codec_client_->sendData(encoder, 1023, false);

  codec_client_->sendData(encoder, 10, true);
  // Main request must not have been completed due to backpressure.
  EXPECT_FALSE(main_response->waitForEndStream(std::chrono::milliseconds(500)));

  // Unblock the port for `cluster_1`
  write_matcher_->setResumeWrites();

  EXPECT_TRUE(main_response->waitForEndStream());
  EXPECT_TRUE(main_response->complete());
  EXPECT_EQ(main_response->headers().getStatusValue(), "200");
  EXPECT_TRUE(shadow_direct_response->waitForEndStream());
  EXPECT_TRUE(shadow_direct_response->complete());
  EXPECT_EQ(shadow_direct_response->headers().getStatusValue(), "200");

  // Two requests were sent over a single connection to cluster_1.
  test_server_->waitForCounter("cluster.cluster_1.upstream_rq_completed", Ge(2));
  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_cx_total")->value(), 1);
  EXPECT_EQ(test_server_->counter("http.config_test.downstream_flow_control_paused_reading_total")
                ->value(),
            1);
}

TEST_P(ShadowPolicyIntegrationTest, RequestMirrorPolicyWithShadowBackpressure) {
  if (!streaming_shadow_) {
    GTEST_SKIP() << "Not applicable for non-streaming shadows.";
  }
  autonomous_upstream_ = false;
  initialConfigSetup("cluster_1", "");
  // Shrink the shadow buffer size.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bs) {
    auto* shadow_cluster = bs.mutable_static_resources()->mutable_clusters(1);
    shadow_cluster->mutable_per_connection_buffer_limit_bytes()->set_value(1024);
  });
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
  request_headers.addCopy("potato", "salad");
  std::pair<Http::RequestEncoder&, IntegrationStreamDecoderPtr> result =
      codec_client_->startRequest(request_headers, false);
  auto& encoder = result.first;
  auto response = std::move(result.second);

  FakeHttpConnectionPtr fake_upstream_connection_main;
  FakeStreamPtr upstream_request_main;
  ASSERT_TRUE(
      fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_main));
  ASSERT_TRUE(fake_upstream_connection_main->waitForNewStream(*dispatcher_, upstream_request_main));
  FakeHttpConnectionPtr fake_upstream_connection_shadow;
  FakeStreamPtr upstream_request_shadow;
  ASSERT_TRUE(
      fake_upstreams_[1]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_shadow));
  ASSERT_TRUE(
      fake_upstream_connection_shadow->waitForNewStream(*dispatcher_, upstream_request_shadow));
  ASSERT_TRUE(upstream_request_main->waitForHeadersComplete());
  ASSERT_TRUE(upstream_request_shadow->waitForHeadersComplete());

  // This will result in one call of high watermark on the shadow stream, as
  // end_stream will not trigger watermark calls.
  codec_client_->sendData(encoder, 2048, false);
  test_server_->waitForCounter("http.config_test.downstream_flow_control_paused_reading_total",
                               Ge(1));
  codec_client_->sendData(encoder, 2048, true);
  ASSERT_TRUE(upstream_request_main->waitForData(*dispatcher_, 2048 * 2));
  ASSERT_TRUE(upstream_request_shadow->waitForData(*dispatcher_, 2048 * 2));

  ASSERT_TRUE(upstream_request_main->waitForEndStream(*dispatcher_));
  ASSERT_TRUE(upstream_request_shadow->waitForEndStream(*dispatcher_));
  upstream_request_main->encodeHeaders(default_response_headers_, true);
  upstream_request_shadow->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(fake_upstream_connection_main->close());
  ASSERT_TRUE(fake_upstream_connection_shadow->close());
  ASSERT_TRUE(fake_upstream_connection_main->waitForDisconnect());
  ASSERT_TRUE(fake_upstream_connection_shadow->waitForDisconnect());
  EXPECT_TRUE(upstream_request_main->complete());
  EXPECT_TRUE(upstream_request_shadow->complete());
  EXPECT_TRUE(response->complete());

  cleanupUpstreamAndDownstream();

  test_server_->waitForCounter("http.config_test.downstream_flow_control_paused_reading_total",
                               Eq(1));
  test_server_->waitForCounter("cluster.cluster_0.upstream_cx_total", Eq(1));
  test_server_->waitForCounter("cluster.cluster_1.upstream_cx_total", Eq(1));
  // Main cluster saw no reset; shadow cluster saw remote reset.
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_completed", Eq(1));
  test_server_->waitForCounter("cluster.cluster_1.upstream_rq_completed", Eq(1));
}

// Test request mirroring / shadowing with the cluster name in policy.
TEST_P(ShadowPolicyIntegrationTest, RequestMirrorPolicyWithCluster) {
  initialConfigSetup("cluster_1", "");
  initialize();

  sendRequestAndValidateResponse();

  EXPECT_EQ(test_server_->counter("cluster.cluster_1.upstream_cx_total")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_cx_total")->value(), 1);
}

// Test request mirroring / shadowing with upstream HTTP filters in the router.
TEST_P(ShadowPolicyIntegrationTest, RequestMirrorPolicyWithRouterUpstreamFilters) {
  initialConfigSetup("cluster_1", "");
  config_helper_.addConfigModifier([](envoy::extensions::filters::network::http_connection_manager::
                                          v3::HttpConnectionManager& hcm) -> void {
    auto* router_filter_config = hcm.mutable_http_filters(hcm.http_filters_size() - 1);
    envoy::extensions::filters::http::router::v3::Router router_filter;
    std::ignore = router_filter_config->typed_config().UnpackTo(&router_filter);
    auto* upstream_filter = router_filter.add_upstream_http_filters();
    upstream_filter->set_name("add-body-filter");
    test::integration::filters::AddBodyFilterConfig add_body_config;
    std::ignore = upstream_filter->mutable_typed_config()->PackFrom(add_body_config);
    auto* upstream_codec = router_filter.add_upstream_http_filters();
    upstream_codec->set_name("envoy.filters.http.upstream_codec");
    std::ignore = upstream_codec->mutable_typed_config()->PackFrom(
        envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec::default_instance());
    std::ignore = router_filter_config->mutable_typed_config()->PackFrom(router_filter);
  });
  filter_name_ = "add-body-filter";
  initialize();
  sendRequestAndValidateResponse();

  EXPECT_EQ(upstream_headers_->getContentLengthValue(), "4");
  EXPECT_EQ(mirror_headers_->getContentLengthValue(), "4");
}

// Test that a cluster-specified filter will override router-specified filters.
TEST_P(ShadowPolicyIntegrationTest, ClusterFilterOverridesRouterFilter) {
  initialConfigSetup("cluster_1", "");
  // main cluster adds body:
  cluster_with_custom_filter_ = 0;
  filter_name_ = "add-body-filter";

  // router filter upstream HTTP filter adds header:
  config_helper_.addConfigModifier([](envoy::extensions::filters::network::http_connection_manager::
                                          v3::HttpConnectionManager& hcm) -> void {
    auto* router_filter_config = hcm.mutable_http_filters(hcm.http_filters_size() - 1);
    envoy::extensions::filters::http::router::v3::Router router_filter;
    std::ignore = router_filter_config->typed_config().UnpackTo(&router_filter);
    auto* upstream_filter = router_filter.add_upstream_http_filters();
    upstream_filter->set_name("add-header-filter");
    test::integration::filters::AddHeaderEmptyFilterConfig add_header_config;
    std::ignore = upstream_filter->mutable_typed_config()->PackFrom(add_header_config);
    auto* upstream_codec = router_filter.add_upstream_http_filters();
    upstream_codec->set_name("envoy.filters.http.upstream_codec");
    std::ignore = upstream_codec->mutable_typed_config()->PackFrom(
        envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec::default_instance());
    std::ignore = router_filter_config->mutable_typed_config()->PackFrom(router_filter);
  });

  initialize();
  sendRequestAndValidateResponse();
  // cluster_0 (main cluster) hits AddBodyFilter
  EXPECT_EQ(upstream_headers_->getContentLengthValue(), "4");
  EXPECT_TRUE(upstream_headers_->get(Http::LowerCaseString("x-header-to-add")).empty());
  // cluster_1 (shadow_cluster) hits AddHeaderFilter.
  EXPECT_EQ(mirror_headers_->getContentLengthValue(), "");
  EXPECT_FALSE(mirror_headers_->get(Http::LowerCaseString("x-header-to-add")).empty());
}

// Test request mirroring / shadowing with the cluster header.
TEST_P(ShadowPolicyIntegrationTest, RequestMirrorPolicyWithClusterHeaderWithFilter) {
  initialConfigSetup("", "cluster_header_1");

  // Add a filter to set cluster_header in headers.
  config_helper_.addFilter(R"EOF(
    name: repick-cluster-filter
    typed_config:
      "@type": type.googleapis.com/test.integration.filters.RepickClusterFilterConfig
  )EOF");

  initialize();
  sendRequestAndValidateResponse();
}

// Test request mirroring / shadowing with the original cluster having a local reply filter.
TEST_P(ShadowPolicyIntegrationTest, OriginalClusterWithLocalReply) {
  initialConfigSetup("cluster_1", "");
  cluster_with_custom_filter_ = 0;
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("400", response->headers().getStatusValue());
}

// Test request mirroring / shadowing with the mirror cluster having a local reply filter.
TEST_P(ShadowPolicyIntegrationTest, MirrorClusterWithLocalReply) {
  initialConfigSetup("cluster_1", "");
  cluster_with_custom_filter_ = 1;
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

TEST_P(ShadowPolicyIntegrationTest, OriginalClusterWithAddBody) {
  initialConfigSetup("cluster_1", "");
  cluster_with_custom_filter_ = 0;
  filter_name_ = "add-body-filter";

  initialize();
  sendRequestAndValidateResponse();
  EXPECT_EQ(upstream_headers_->getContentLengthValue(), "4");
  EXPECT_EQ(mirror_headers_->getContentLengthValue(), "");
}

TEST_P(ShadowPolicyIntegrationTest, MirrorClusterWithAddBody) {
  auto log_file = TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
  config_helper_.addConfigModifier(
      [&](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) {
        auto* typed_config =
            hcm.mutable_http_filters(hcm.http_filters_size() - 1)->mutable_typed_config();

        envoy::extensions::filters::http::router::v3::Router router_config;
        auto* upstream_log_config = router_config.add_upstream_log();
        upstream_log_config->set_name("accesslog");
        envoy::extensions::access_loggers::file::v3::FileAccessLog access_log_config;
        access_log_config.set_path(log_file);
        access_log_config.mutable_log_format()->mutable_text_format_source()->set_inline_string(
            "%REQ(CONTENT-LENGTH)%\n");
        std::ignore = upstream_log_config->mutable_typed_config()->PackFrom(access_log_config);
        std::ignore = typed_config->PackFrom(router_config);
      });

  initialConfigSetup("cluster_1", "");
  cluster_with_custom_filter_ = 1;
  filter_name_ = "add-body-filter";

  initialize();
  sendRequestAndValidateResponse();
  EXPECT_EQ(upstream_headers_->getContentLengthValue(), "");
  EXPECT_EQ(mirror_headers_->getContentLengthValue(), "4");

  std::string log1 = waitForAccessLog(log_file, 0, true);
  std::string log2 = waitForAccessLog(log_file, 1);
  EXPECT_TRUE((log1 == "4" && log2 == "-") || (log1 == "-" && log2 == "4"));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.upstream_rq_total")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_1.upstream_rq_total")->value());
  EXPECT_EQ(1, test_server_->counter("http.config_test.rq_total")->value());
  EXPECT_EQ(1, test_server_->counter("http.async-client.rq_total")->value());
}

TEST_P(ShadowPolicyIntegrationTest, ShadowedClusterHostHeaderAppendsSuffix) {
  initialConfigSetup("cluster_1", "");
  // By default `disable_shadow_host_suffix_append` is "false".
  config_helper_.addConfigModifier(
      [=](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void {
        auto* mirror_policy = hcm.mutable_route_config()
                                  ->mutable_virtual_hosts(0)
                                  ->mutable_routes(0)
                                  ->mutable_route()
                                  ->add_request_mirror_policies();
        mirror_policy->set_cluster("cluster_1");
      });

  initialize();
  sendRequestAndValidateResponse();
  // Ensure shadowed host header has suffix "-shadow".
  EXPECT_EQ(upstream_headers_->Host()->value().getStringView(), "sni.lyft.com");
  EXPECT_EQ(mirror_headers_->Host()->value().getStringView(), "sni.lyft.com-shadow");
}

TEST_P(ShadowPolicyIntegrationTest, ShadowedClusterHostHeaderAppendsSuffixAddresses) {
  initialConfigSetup("cluster_1", "");
  // By default `disable_shadow_host_suffix_append` is "false".
  config_helper_.addConfigModifier(
      [=](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void {
        auto* mirror_policy = hcm.mutable_route_config()
                                  ->mutable_virtual_hosts(0)
                                  ->mutable_routes(0)
                                  ->mutable_route()
                                  ->add_request_mirror_policies();
        mirror_policy->set_cluster("cluster_1");
      });

  initialize();
  default_request_headers_.setHost(fake_upstreams_[0]->localAddress()->asStringView());
  sendRequestAndValidateResponse();
  // Ensure shadowed host header has suffix "-shadow".
  EXPECT_EQ(upstream_headers_->getHostValue(), fake_upstreams_[0]->localAddress()->asStringView());
  EXPECT_EQ(mirror_headers_->getHostValue(),
            absl::StrCat(version_ == Network::Address::IpVersion::v4 ? "127.0.0.1" : "[::1]",
                         "-shadow:", fake_upstreams_[0]->localAddress()->ip()->port()))
      << mirror_headers_->getHostValue();
}

TEST_P(ShadowPolicyIntegrationTest, ShadowedClusterHostHeaderDisabledAppendSuffix) {
  initialConfigSetup("cluster_1", "");
  config_helper_.addConfigModifier(
      [=](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void {
        auto* mirror_policy = hcm.mutable_route_config()
                                  ->mutable_virtual_hosts(0)
                                  ->mutable_routes(0)
                                  ->mutable_route()
                                  ->add_request_mirror_policies();
        mirror_policy->set_disable_shadow_host_suffix_append(true);
        mirror_policy->set_cluster("cluster_1");
      });

  initialize();
  sendRequestAndValidateResponse();
  // Ensure shadowed host header does not have suffix "-shadow".
  EXPECT_EQ(upstream_headers_->Host()->value().getStringView(), "sni.lyft.com");
  EXPECT_EQ(mirror_headers_->Host()->value().getStringView(), "sni.lyft.com");
}

TEST_P(ShadowPolicyIntegrationTest, ShadowedRequestMetadataLoadbalancing) {
  initialConfigSetup("cluster_1", "");
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) -> void {
        auto* metadata_match = hcm.mutable_route_config()
                                   ->mutable_virtual_hosts(0)
                                   ->mutable_routes(0)
                                   ->mutable_route()
                                   ->mutable_metadata_match();
        TestUtility::loadFromYaml(R"EOF(
            filterMetadata:
              envoy.lb:
                stack: "default"
        )EOF",
                                  *metadata_match);
      });
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    auto clusters = bootstrap.mutable_static_resources()->mutable_clusters();
    for (auto& cluster : *clusters) {
      TestUtility::loadFromYaml(R"EOF(
            subsetSelectors:
              - keys:
                - "stack"
          )EOF",
                                *cluster.mutable_lb_subset_config());

      auto lb_endpoint =
          cluster.mutable_load_assignment()->mutable_endpoints(0)->mutable_lb_endpoints(0);

      TestUtility::loadFromYaml(R"EOF(
                filterMetadata:
                  envoy.lb:
                    stack: "default"
                )EOF",
                                *lb_endpoint->mutable_metadata());
    }
  });
  initialize();
  sendRequestAndValidateResponse();
}

// Dynamic ``envoy.lb`` metadata (``version: v2``) overrides the static route ``version: v1`` for
// shadowed requests, so the shadow lands on cluster_1's ``v2`` endpoint (fake_upstreams_[2]) rather
// than its ``v1`` endpoint (fake_upstreams_[1]).
TEST_P(ShadowPolicyIntegrationTest, ShadowedRequestDynamicMetadataLoadbalancing) {
  setUpstreamCount(3);
  initialConfigSetup("cluster_1", "");
  setupDynamicMetadataSubsetConfig();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
  request_headers.addCopy("x-version", "v2");

  IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());

  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_200", 1);
  test_server_->waitForCounter("cluster.cluster_1.internal.upstream_rq_completed", 1);

  // Main request lands on cluster_0's upstream.
  EXPECT_NE(nullptr,
            reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[0].get())->lastRequestHeaders());
  // Shadow selected the ``v2`` subset: fake_upstreams_[2] receives it, fake_upstreams_[1] does not.
  EXPECT_NE(nullptr,
            reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[2].get())->lastRequestHeaders());
  EXPECT_EQ(nullptr,
            reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[1].get())->lastRequestHeaders());

  cleanupUpstreamAndDownstream();
}

// With the guard off, the shadow inherits only the static ``version: v1`` and lands on
// fake_upstreams_[1] rather than the dynamic ``v2`` endpoint (fake_upstreams_[2]).
TEST_P(ShadowPolicyIntegrationTest, ShadowedRequestDynamicMetadataLoadbalancingDisabled) {
  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.shadow_policy_inherit_dynamic_metadata", "false");
  setUpstreamCount(3);
  initialConfigSetup("cluster_1", "");
  setupDynamicMetadataSubsetConfig();
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
  request_headers.addCopy("x-version", "v2");

  IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  // The main request still resolves the dynamic subset selector and succeeds.
  EXPECT_EQ("200", response->headers().getStatusValue());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_200", 1);
  test_server_->waitForCounter("cluster.cluster_1.internal.upstream_rq_completed", 1);

  // Main request lands on cluster_0's upstream.
  EXPECT_NE(nullptr,
            reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[0].get())->lastRequestHeaders());
  // Shadow inherited only the static ``v1`` selector: fake_upstreams_[1] receives it,
  // fake_upstreams_[2] (the dynamic ``v2`` subset) does not.
  EXPECT_NE(nullptr,
            reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[1].get())->lastRequestHeaders());
  EXPECT_EQ(nullptr,
            reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[2].get())->lastRequestHeaders());

  cleanupUpstreamAndDownstream();
}

TEST_P(ShadowPolicyIntegrationTest, ShadowWithHeaderManipulation) {
  initialConfigSetup("cluster_1", "");

  // Configure the mirror policy with header manipulation
  config_helper_.addConfigModifier(
      [=](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void {
        auto* mirror_policy = hcm.mutable_route_config()
                                  ->mutable_virtual_hosts(0)
                                  ->mutable_routes(0)
                                  ->mutable_route()
                                  ->mutable_request_mirror_policies(0);

        // Add headers to the shadow request using HeaderMutation
        auto* mutation1 = mirror_policy->add_request_headers_mutations();
        auto* append1 = mutation1->mutable_append();
        append1->mutable_header()->set_key("x-mirror-test");
        append1->mutable_header()->set_value("mirror-value");
        append1->set_append_action(
            envoy::config::core::v3::HeaderValueOption::OVERWRITE_IF_EXISTS_OR_ADD);

        auto* mutation2 = mirror_policy->add_request_headers_mutations();
        auto* append2 = mutation2->mutable_append();
        append2->mutable_header()->set_key("x-mirror-static");
        append2->mutable_header()->set_value("static-value");

        // Remove sensitive headers from the shadow request using HeaderMutation
        auto* mutation3 = mirror_policy->add_request_headers_mutations();
        mutation3->set_remove("x-sensitive-header");

        auto* mutation4 = mirror_policy->add_request_headers_mutations();
        mutation4->set_remove("authorization");

        mirror_policy->set_host_rewrite_literal("shadow-target.example.com");
      });

  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Create request headers including some that should be removed in the shadow
  Http::TestRequestHeaderMapImpl request_headers = default_request_headers_;
  request_headers.addCopy("x-sensitive-header", "secret-data");
  request_headers.addCopy("authorization", "Bearer token123");
  request_headers.addCopy("x-custom-header", "should-remain");
  request_headers.addCopy("x-mirror-test", "should-be-overwritten");

  IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());

  upstream_headers_ =
      reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[0].get())->lastRequestHeaders();
  EXPECT_TRUE(upstream_headers_ != nullptr);
  // Wait for the shadow upstream to actually process the request before accessing the headers.
  test_server_->waitForCounter("cluster.cluster_1.internal.upstream_rq_completed", Ge(1));
  mirror_headers_ =
      reinterpret_cast<AutonomousUpstream*>(fake_upstreams_[1].get())->lastRequestHeaders();
  EXPECT_TRUE(mirror_headers_ != nullptr);

  // Validate that main request headers are unchanged
  EXPECT_EQ(upstream_headers_->get(Http::LowerCaseString("x-sensitive-header"))[0]->value(),
            "secret-data");
  EXPECT_EQ(upstream_headers_->get(Http::LowerCaseString("authorization"))[0]->value(),
            "Bearer token123");
  EXPECT_EQ(upstream_headers_->get(Http::LowerCaseString("x-custom-header"))[0]->value(),
            "should-remain");

  // Validate that mirror request has added headers
  EXPECT_EQ(mirror_headers_->get(Http::LowerCaseString("x-mirror-test"))[0]->value(),
            "mirror-value");
  EXPECT_EQ(mirror_headers_->get(Http::LowerCaseString("x-mirror-static"))[0]->value(),
            "static-value");

  // Validate that mirror request has removed sensitive headers
  EXPECT_TRUE(mirror_headers_->get(Http::LowerCaseString("x-sensitive-header")).empty());
  EXPECT_TRUE(mirror_headers_->get(Http::LowerCaseString("authorization")).empty());

  // Validate that non-sensitive headers are preserved in mirror
  EXPECT_EQ(mirror_headers_->get(Http::LowerCaseString("x-custom-header"))[0]->value(),
            "should-remain");

  EXPECT_EQ(mirror_headers_->getHostValue(), "shadow-target.example.com");
  EXPECT_EQ(upstream_headers_->getHostValue(), "sni.lyft.com");

  cleanupUpstreamAndDownstream();
}

} // namespace
} // namespace Envoy
