#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/thread_local/thread_local.h"

#include "test/integration/http_protocol_integration.h"

#include "absl/synchronization/notification.h"

using testing::Eq;
using testing::Ge;
namespace Envoy {
namespace {

class CircuitBreakersIntegrationTest : public HttpProtocolIntegrationTest {
public:
  void initialize() override { HttpProtocolIntegrationTest::initialize(); }
};

// TODO(#26236): Fix test suite for HTTP/3.
INSTANTIATE_TEST_SUITE_P(
    Protocols, CircuitBreakersIntegrationTest,
    testing::ValuesIn(HttpProtocolIntegrationTest::getProtocolTestParamsWithoutHTTP3()),
    HttpProtocolIntegrationTest::protocolTestParamsToString);

// This test checks that triggered max requests circuit breaker
// doesn't force outlier detectors to eject an upstream host.
// See https://github.com/envoyproxy/envoy/issues/25487
TEST_P(CircuitBreakersIntegrationTest, CircuitBreakersWithOutlierDetection) {
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* static_resources = bootstrap.mutable_static_resources();
    auto* cluster = static_resources->mutable_clusters(0);

    // Somewhat contrived with 0, but this is the simplest way to test right now.
    auto* circuit_breakers = cluster->mutable_circuit_breakers();
    circuit_breakers->add_thresholds()->mutable_max_requests()->set_value(0);

    auto* outlier_detection = cluster->mutable_outlier_detection();
    outlier_detection->mutable_consecutive_gateway_failure()->set_value(1);
    outlier_detection->mutable_consecutive_5xx()->set_value(1);
    outlier_detection->mutable_consecutive_local_origin_failure()->set_value(1);

    outlier_detection->mutable_enforcing_consecutive_gateway_failure()->set_value(100);
    outlier_detection->mutable_enforcing_consecutive_5xx()->set_value(100);
    outlier_detection->mutable_enforcing_consecutive_local_origin_failure()->set_value(100);

    outlier_detection->set_split_external_local_origin_errors(true);

    outlier_detection->mutable_max_ejection_percent()->set_value(100);
    outlier_detection->mutable_interval()->set_nanos(1);
    outlier_detection->mutable_base_ejection_time()->set_seconds(3600);
    outlier_detection->mutable_max_ejection_time()->set_seconds(3600);
  });

  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeRequestWithBody(default_request_headers_, 1024);

  test_server_->waitForGauge("cluster.cluster_0.upstream_rq_active", Eq(0));
  test_server_->waitForGauge("cluster.cluster_0.upstream_rq_pending_active", Eq(0));

  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_EQ("503", response->headers().getStatusValue());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_503", Ge(1));

  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_rq_active_overflow")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_rq_pending_overflow")->value(), 0);

  EXPECT_EQ(test_server_->counter("cluster.cluster_0.outlier_detection.ejections_enforced_total")
                ->value(),
            0);
}

TEST_P(CircuitBreakersIntegrationTest, CircuitBreakerRuntime) {
  config_helper_.addRuntimeOverride("circuit_breakers.cluster_0.default.max_requests", "0");
  config_helper_.addRuntimeOverride("circuit_breakers.cluster_0.default.max_retries", "1024");

  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* static_resources = bootstrap.mutable_static_resources();
    auto* cluster = static_resources->mutable_clusters(0);

    auto* outlier_detection = cluster->mutable_outlier_detection();
    outlier_detection->mutable_consecutive_gateway_failure()->set_value(1);
    outlier_detection->mutable_consecutive_5xx()->set_value(1);
    outlier_detection->mutable_consecutive_local_origin_failure()->set_value(1);

    outlier_detection->mutable_enforcing_consecutive_gateway_failure()->set_value(100);
    outlier_detection->mutable_enforcing_consecutive_5xx()->set_value(100);
    outlier_detection->mutable_enforcing_consecutive_local_origin_failure()->set_value(100);

    outlier_detection->set_split_external_local_origin_errors(true);

    outlier_detection->mutable_max_ejection_percent()->set_value(100);
    outlier_detection->mutable_interval()->set_nanos(1);
    outlier_detection->mutable_base_ejection_time()->set_seconds(3600);
    outlier_detection->mutable_max_ejection_time()->set_seconds(3600);
  });

  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeRequestWithBody(default_request_headers_, 1024);

  test_server_->waitForGauge("cluster.cluster_0.upstream_rq_active", Eq(0));
  test_server_->waitForGauge("cluster.cluster_0.upstream_rq_pending_active", Eq(0));

  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_EQ("503", response->headers().getStatusValue());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_503", Ge(1));

  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_rq_active_overflow")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_rq_pending_overflow")->value(), 0);

  EXPECT_EQ(test_server_->counter("cluster.cluster_0.outlier_detection.ejections_enforced_total")
                ->value(),
            0);
#ifdef ENVOY_ADMIN_FUNCTIONALITY
  auto codec_client2 = makeHttpConnection(lookupPort("admin"));
  default_request_headers_.setPath("/runtime");
  response = codec_client2->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  codec_client2->close();

  const std::string expected_json1 = R"EOF(
  "circuit_breakers.cluster_0.default.max_retries": {
)EOF";
  EXPECT_TRUE(absl::StrContains(response->body(), expected_json1)) << response->body();

  const std::string expected_json2 = R"EOF("final_value": "1024")EOF";
  EXPECT_TRUE(absl::StrContains(response->body(), expected_json2)) << response->body();
#endif
}

TEST_P(CircuitBreakersIntegrationTest, CircuitBreakerRuntimeProto) {
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* static_resources = bootstrap.mutable_static_resources();
    auto* cluster = static_resources->mutable_clusters(0);

    auto* outlier_detection = cluster->mutable_outlier_detection();
    outlier_detection->mutable_consecutive_gateway_failure()->set_value(1);
    outlier_detection->mutable_consecutive_5xx()->set_value(1);
    outlier_detection->mutable_consecutive_local_origin_failure()->set_value(1);

    outlier_detection->mutable_enforcing_consecutive_gateway_failure()->set_value(100);
    outlier_detection->mutable_enforcing_consecutive_5xx()->set_value(100);
    outlier_detection->mutable_enforcing_consecutive_local_origin_failure()->set_value(100);

    outlier_detection->set_split_external_local_origin_errors(true);

    outlier_detection->mutable_max_ejection_percent()->set_value(100);
    outlier_detection->mutable_interval()->set_nanos(1);
    outlier_detection->mutable_base_ejection_time()->set_seconds(3600);
    outlier_detection->mutable_max_ejection_time()->set_seconds(3600);

    auto* layer = bootstrap.mutable_layered_runtime()->add_layers();
    layer->set_name("enable layer");
    Protobuf::Struct& runtime = *layer->mutable_static_layer();

    (*runtime.mutable_fields())["circuit_breakers.cluster_0.default.max_requests"].set_number_value(
        0);
    (*runtime.mutable_fields())["circuit_breakers.cluster_0.default.max_retries"].set_number_value(
        1024);
  });

  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeRequestWithBody(default_request_headers_, 1024);

  test_server_->waitForGauge("cluster.cluster_0.upstream_rq_active", Eq(0));
  test_server_->waitForGauge("cluster.cluster_0.upstream_rq_pending_active", Eq(0));

  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_EQ("503", response->headers().getStatusValue());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_503", Ge(1));

  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_rq_active_overflow")->value(), 1);
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.upstream_rq_pending_overflow")->value(), 0);

  EXPECT_EQ(test_server_->counter("cluster.cluster_0.outlier_detection.ejections_enforced_total")
                ->value(),
            0);
#ifdef ENVOY_ADMIN_FUNCTIONALITY
  auto codec_client2 = makeHttpConnection(lookupPort("admin"));
  default_request_headers_.setPath("/runtime");
  response = codec_client2->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  codec_client2->close();

  const std::string expected_json1 = R"EOF(
  "circuit_breakers.cluster_0.default.max_retries": {
)EOF";
  EXPECT_TRUE(absl::StrContains(response->body(), expected_json1)) << response->body();

  const std::string expected_json2 = R"EOF("final_value": "1024")EOF";
  EXPECT_TRUE(absl::StrContains(response->body(), expected_json2)) << response->body();
#endif
}

class OutlierDetectionIntegrationTest : public HttpProtocolIntegrationTest {
public:
  void initialize() override { HttpProtocolIntegrationTest::initialize(); }

  // Wait for worker thread to receive and process cluster membership update after
  // main thread ejected unhealthy hosts.
  void waitForLbUpdateOnWorkerThread() {
    // Wait for main thread to update cluster members. Because update_merge_window == 0
    // main thread will post updates to worker right after counter reaches 0.
    test_server_->waitForGauge("cluster.cluster_0.membership_healthy", Eq(0));
    absl::Notification done_notification;
    ThreadLocal::TypedSlotPtr<> slot;
    // After main thread sent LB update to workers, make main thread send a barrier event to worker
    // thread and wait for notification from worker that it processed LB update. Since there
    // is only one worker, one notification is enough.
    test_server_->server().dispatcher().post([&] {
      slot = ThreadLocal::TypedSlot<>::makeUnique(test_server_->server().threadLocal());
      slot->set(
          [](Envoy::Event::Dispatcher&) -> std::shared_ptr<Envoy::ThreadLocal::ThreadLocalObject> {
            return nullptr;
          });

      slot->runOnAllThreads([](OptRef<ThreadLocal::ThreadLocalObject>) {},
                            [&slot, &done_notification] {
                              slot.reset(nullptr);
                              done_notification.Notify();
                            });
    });
    done_notification.WaitForNotification();
  }

  // Outlier detection posts ejections from the worker to the main thread. The main thread runs
  // posted callbacks in order, so once this one runs, every ejection posted before it has landed.
  void waitForMainThreadBarrier() {
    absl::Notification barrier;
    test_server_->server().dispatcher().post([&barrier] { barrier.Notify(); });
    barrier.WaitForNotification();
  }

  // Config for a split mode cluster that ejects after two consecutive local origin failures.
  void setUpSplitLocalOriginCluster(bool request_failures_guard) {
    config_helper_.addRuntimeOverride(
        "envoy.reloadable_features.outlier_split_local_origin_request_failures",
        request_failures_guard ? "true" : "false");
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* cluster = bootstrap.mutable_static_resources()->mutable_clusters(0);
      cluster->mutable_common_lb_config()->mutable_healthy_panic_threshold()->set_value(0);
      cluster->mutable_common_lb_config()->mutable_update_merge_window()->set_seconds(0);
      TestUtility::loadFromYaml(R"EOF(
        consecutive_local_origin_failure: 2
        enforcing_consecutive_local_origin_failure: 100
        split_external_local_origin_errors: true
        max_ejection_percent: 100
        base_ejection_time: 3600s
        )EOF",
                                *cluster->mutable_outlier_detection());
    });
  }

  // Sends two requests to an upstream that accepts them and never answers. Each request times out
  // in the router, after a successful connect.
  void sendTwoRequestsToHungUpstream() {
    // The timeout header is only honored for internal requests, which x-forwarded-for makes this.
    default_request_headers_.setCopy(Http::LowerCaseString("x-forwarded-for"), "10.0.0.1");
    default_request_headers_.setCopy(Http::LowerCaseString("x-envoy-upstream-rq-timeout-ms"),
                                     "200");
    for (int i = 0; i < 2; i++) {
      SCOPED_TRACE(absl::StrCat("request ", i));
      codec_client_ = makeHttpConnection(lookupPort("http"));
      auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
      waitForNextUpstreamRequest();
      timeSystem().advanceTimeWait(std::chrono::milliseconds(201));
      ASSERT_TRUE(response->waitForEndStream());
      EXPECT_EQ("504", response->headers().getStatusValue());
      if (upstreamProtocol() == Http::CodecType::HTTP1) {
        // Envoy closes an HTTP/1 connection to abandon the request.
        ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
        fake_upstream_connection_.reset();
      } else {
        ASSERT_TRUE(upstream_request_->waitForReset());
      }
      codec_client_->close();
    }
  }
};

INSTANTIATE_TEST_SUITE_P(
    Protocols, OutlierDetectionIntegrationTest,
    testing::ValuesIn(HttpProtocolIntegrationTest::getProtocolTestParamsWithoutHTTP3()),

    HttpProtocolIntegrationTest::protocolTestParamsToString);

// Test verifies that empty outlier detection setting in protocol options
// do not interfere with existing outlier detection.
TEST_P(OutlierDetectionIntegrationTest, NoClusterOverwrite) {
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* static_resources = bootstrap.mutable_static_resources();
    auto* cluster = static_resources->mutable_clusters(0);

    cluster->mutable_common_lb_config()->mutable_healthy_panic_threshold()->set_value(0);
    cluster->mutable_common_lb_config()->mutable_update_merge_window()->set_seconds(0);

    auto* outlier_detection = cluster->mutable_outlier_detection();

    TestUtility::loadFromYaml(R"EOF(
      consecutive_5xx: 2
      max_ejection_percent: 100
        )EOF",
                              *outlier_detection);

    ConfigHelper::HttpProtocolOptions protocol_options;
    std::string protocol_options_yaml;
    if (absl::StrContains(::testing::UnitTest::GetInstance()->current_test_info()->name(),
                          "Http2Upstream")) {
      protocol_options_yaml += R"EOF(
         explicit_http_config:
           http2_protocol_options: {}
    )EOF";
    } else {
      ASSERT(absl::StrContains(::testing::UnitTest::GetInstance()->current_test_info()->name(),
                               "HttpUpstream"));
      protocol_options_yaml += R"EOF(
         explicit_http_config:
           http_protocol_options: {}
    )EOF";
    }
    TestUtility::loadFromYaml(protocol_options_yaml, protocol_options);
    ConfigHelper::setProtocolOptions(*bootstrap.mutable_static_resources()->mutable_clusters(0),
                                     protocol_options);
  });

  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  // return en error from upstream server.
  default_response_headers_.setStatus(500);
  for (auto i = 1; i <= 2; i++) {
    auto response =
        sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);

    ASSERT_TRUE(response->waitForEndStream());
    // 500 error should be propagated to downstream client.
    EXPECT_EQ("500", response->headers().getStatusValue());
  }

  // Wait for the main thread to eject the host
  test_server_->waitForCounter("cluster.cluster_0.outlier_detection.ejections_enforced_total",
                               Eq(1));
  waitForLbUpdateOnWorkerThread();
  // Send another request. It should not reach upstream and should be handled by envoy.
  // The only existing endpoint in the cluster has been marked as unhealthy.
  IntegrationStreamDecoderPtr response =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("503", response->headers().getStatusValue());

  cleanupUpstreamAndDownstream();
}

// Test verifies that non-5xx codes defined in cluster's protocol options
// are thread as errors and cause outlier detection to mark a host as unhealthy.
TEST_P(OutlierDetectionIntegrationTest, ClusterOverwriteNon5xxAsErrors) {
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* static_resources = bootstrap.mutable_static_resources();
    auto* cluster = static_resources->mutable_clusters(0);

    cluster->mutable_common_lb_config()->mutable_healthy_panic_threshold()->set_value(0);
    cluster->mutable_common_lb_config()->mutable_update_merge_window()->set_seconds(0);

    auto* outlier_detection = cluster->mutable_outlier_detection();

    TestUtility::loadFromYaml(R"EOF(
      consecutive_5xx: 2
      max_ejection_percent: 100
        )EOF",
                              *outlier_detection);

    ConfigHelper::HttpProtocolOptions protocol_options;
    std::string protocol_options_yaml;
    if (absl::StrContains(::testing::UnitTest::GetInstance()->current_test_info()->name(),
                          "Http2Upstream")) {
      protocol_options_yaml += R"EOF(
         explicit_http_config:
           http2_protocol_options: {}
    )EOF";
    } else {
      ASSERT(absl::StrContains(::testing::UnitTest::GetInstance()->current_test_info()->name(),
                               "HttpUpstream"));
      protocol_options_yaml += R"EOF(
         explicit_http_config:
           http_protocol_options: {}
    )EOF";
    }

    // Configure any response with code 300-305 or response test-header containing
    // string "treat-as-error" to be treated as 5xx code.
    protocol_options_yaml += R"EOF(
         outlier_detection:
           error_matcher:
             or_match:
               rules:
               - http_response_headers_match:
                   headers:
                     - name: ":status"
                       range_match:
                         start: 300
                         end: 305
               - http_response_headers_match:
                   headers:
                     - name: "test-header"
                       string_match:
                         contains: "treat-as-error"
    )EOF",

        TestUtility::loadFromYaml(protocol_options_yaml, protocol_options);
    ConfigHelper::setProtocolOptions(*bootstrap.mutable_static_resources()->mutable_clusters(0),
                                     protocol_options);
  });

  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  // respond with status code 301. It should be treated as error.
  default_response_headers_.setStatus(301);
  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("301", response->headers().getStatusValue());

  // Respond with status code 200 with "test-header".
  // It should be treated as error.
  default_response_headers_.setStatus(200);
  default_response_headers_.appendCopy(Http::LowerCaseString("test-header"), "treat-as-error");

  response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  // Wait for the main thread to eject the host
  test_server_->waitForCounter("cluster.cluster_0.outlier_detection.ejections_enforced_total",
                               Eq(1));
  waitForLbUpdateOnWorkerThread();
  // Now send a request. It will be captured by Envoy and 503 will be returned as the only upstream
  // is unhealthy now..
  response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("503", response->headers().getStatusValue());

  cleanupUpstreamAndDownstream();
}
// Test verifies that 5xx gateway errors configured in cluster protocol options are
// forwarded to outlier detection in the original form and are not converted to code 500.
TEST_P(OutlierDetectionIntegrationTest, ClusterOverwriteGatewayErrors) {
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* static_resources = bootstrap.mutable_static_resources();
    auto* cluster = static_resources->mutable_clusters(0);

    cluster->mutable_common_lb_config()->mutable_healthy_panic_threshold()->set_value(0);
    cluster->mutable_common_lb_config()->mutable_update_merge_window()->set_seconds(0);

    auto* outlier_detection = cluster->mutable_outlier_detection();

    TestUtility::loadFromYaml(R"EOF(
      consecutive_5xx: 0
      consecutive_gateway_failure: 2
      enforcing_consecutive_gateway_failure: 100
      max_ejection_percent: 100
        )EOF",
                              *outlier_detection);

    ConfigHelper::HttpProtocolOptions protocol_options;
    std::string protocol_options_yaml;
    if (absl::StrContains(::testing::UnitTest::GetInstance()->current_test_info()->name(),
                          "Http2Upstream")) {
      protocol_options_yaml += R"EOF(
         explicit_http_config:
           http2_protocol_options: {}
    )EOF";
    } else {
      ASSERT(absl::StrContains(::testing::UnitTest::GetInstance()->current_test_info()->name(),
                               "HttpUpstream"));
      protocol_options_yaml += R"EOF(
         explicit_http_config:
           http_protocol_options: {}
    )EOF";
    }

    protocol_options_yaml += R"EOF(
         outlier_detection:
           error_matcher:
               http_response_headers_match:
                 headers:
                   - name: ":status"
                     range_match:
                       start: 502
                       end: 503
    )EOF",

        TestUtility::loadFromYaml(protocol_options_yaml, protocol_options);
    ConfigHelper::setProtocolOptions(*bootstrap.mutable_static_resources()->mutable_clusters(0),
                                     protocol_options);
  });

  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  default_response_headers_.setStatus(502);
  for (auto i = 1; i <= 2; i++) {
    auto response =
        sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);

    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("502", response->headers().getStatusValue());
  }

  // Wait for the main thread to eject the host
  test_server_->waitForCounter("cluster.cluster_0.outlier_detection.ejections_enforced_total",
                               Eq(1));
  waitForLbUpdateOnWorkerThread();
  // Now send a request. It will be captured by Envoy and 503 will be returned as the only upstream
  // is unhealthy now..
  IntegrationStreamDecoderPtr response =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("503", response->headers().getStatusValue());

  cleanupUpstreamAndDownstream();
}

// An upstream that accepts connections and requests but never answers is ejected in split mode.
// Every attempt connects successfully before it times out, so only the request level counter can
// reach the threshold.
TEST_P(OutlierDetectionIntegrationTest, SplitModeEjectsHostThatNeverAnswers) {
  setUpSplitLocalOriginCluster(true);
  initialize();
  sendTwoRequestsToHungUpstream();

  test_server_->waitForCounter("cluster.cluster_0.outlier_detection.ejections_enforced_total",
                               Eq(1));
  cleanupUpstreamAndDownstream();
}

// With the runtime guard off, each successful connect resets the timeouts, so the host stays in.
TEST_P(OutlierDetectionIntegrationTest, SplitModeDoesNotEjectHungHostWithGuardOff) {
  setUpSplitLocalOriginCluster(false);
  initialize();
  sendTwoRequestsToHungUpstream();

  // Both timeouts must have been processed before checking that nothing was ejected.
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_timeout", Ge(2));
  // An ejection is posted to the main thread, so flush it before reading the counter.
  waitForMainThreadBarrier();
  EXPECT_EQ(test_server_->counter("cluster.cluster_0.outlier_detection.ejections_enforced_total")
                ->value(),
            0);
  cleanupUpstreamAndDownstream();
}

// A request queued behind a host at its connection limit, or on HTTP/2 at its one stream, fails
// once the cluster's pending request timeout passes, which sits below the connect timeout. The
// router retries it under connect-failure, and outlier detection, set to eject on the first local
// origin failure, does not count it. The first request also waits in the queue while its own
// connection is established, so the timeout leaves a loopback connect ample time on a slow build.
TEST_P(CircuitBreakersIntegrationTest, PendingRequestTimeoutIsRetriedWithoutEjection) {
  // Keep the harness from merging its default connect timeout over the one set below.
  config_helper_.setConnectTimeout(std::chrono::seconds(2));
  config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* cluster = bootstrap.mutable_static_resources()->mutable_clusters(0);
    envoy::config::cluster::v3::Cluster cluster_patch;
    TestUtility::loadFromYaml(R"EOF(
connect_timeout: 2s
circuit_breakers:
  thresholds:
  - max_connections: 1
queuing_policies:
  pending_rq_timeout: 1s
outlier_detection:
  split_external_local_origin_errors: true
  consecutive_local_origin_failure: 1
  enforcing_consecutive_local_origin_failure: 100
  max_ejection_percent: 100
  interval: 0.000000001s
  base_ejection_time: 3600s
)EOF",
                              cluster_patch);
    // A Duration merges field by field, so drop the default connect timeout before the merge.
    cluster->clear_connect_timeout();
    cluster->MergeFrom(cluster_patch);
    if (upstreamProtocol() == Http::CodecType::HTTP2) {
      // One stream on the only connection, so that a second request waits for that stream.
      ConfigHelper::HttpProtocolOptions protocol_options;
      protocol_options.mutable_explicit_http_config()
          ->mutable_http2_protocol_options()
          ->mutable_max_concurrent_streams()
          ->set_value(1);
      ConfigHelper::setProtocolOptions(*cluster, protocol_options);
    }
  });
  initialize();

  // The first request takes the only connection, and on HTTP/2 its only stream, and gets no
  // response yet.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto first_response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  // The second request queues for that connection or its stream, times out, is retried, and times
  // out again.
  IntegrationCodecClientPtr second_client = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl retried_headers = default_request_headers_;
  // An internal address keeps the retry headers, which are stripped from external requests.
  retried_headers.addCopy("x-forwarded-for", "10.0.0.1");
  retried_headers.addCopy("x-envoy-retry-on", "connect-failure");
  retried_headers.addCopy("x-envoy-max-retries", "1");
  auto second_response = second_client->makeHeaderOnlyRequest(retried_headers);
  ASSERT_TRUE(second_response->waitForEndStream());
  EXPECT_EQ("503", second_response->headers().getStatusValue());
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_pending_timeout", Eq(2));
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.upstream_rq_retry")->value());
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.outlier_detection.ejections_enforced_total")
                   ->value());
  second_client->close();

  // The first request still completes on its connection, which no timeout closed.
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(first_response->waitForEndStream());
  EXPECT_EQ("200", first_response->headers().getStatusValue());

  cleanupUpstreamAndDownstream();
}

} // namespace
} // namespace Envoy
