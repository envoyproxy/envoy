#include <iostream>
#include <memory>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"

#include "source/common/common/cleanup.h"
#include "source/common/http/header_map_impl.h"
#ifdef ENVOY_ENABLE_QUIC
#include "source/common/quic/envoy_quic_server_crypto_stream_factory.h"

#include "quiche/quic/core/tls_server_handshaker.h"
#endif

#include "test/integration/autonomous_upstream.h"
#include "test/integration/http_protocol_integration.h"
#include "test/test_common/printers.h"
#include "test/test_common/registry.h"
#include "test/test_common/utility.h"

#include "absl/strings/match.h"
#include "absl/synchronization/notification.h"
#include "gtest/gtest.h"

using testing::Eq;
using testing::Ge;
namespace Envoy {

class MultiplexedUpstreamIntegrationTest : public HttpProtocolIntegrationTest {
public:
  void initialize() override {
    upstream_tls_ = true;
    config_helper_.configureUpstreamTls(use_alpn_, upstreamProtocol() == Http::CodecType::HTTP3);
    HttpProtocolIntegrationTest::initialize();
  }

  void bidirectionalStreaming(uint32_t bytes);
  void manySimultaneousRequests(uint32_t request_bytes, uint32_t max_response_bytes,
                                uint32_t num_streams = 50);
  void countConnectionTerminationOnce();
  void configureEjectionOnTwoGatewayFailures();
  void configureSplitModeEjectionOnLocalOriginFailures(uint32_t threshold);
  void closeUpstreamConnectionWithStreams(uint32_t num_streams);
  void expectEjectionsEnforced(uint64_t expected);

  bool use_alpn_{false};

  uint64_t upstreamRxResetCounterValue();
  uint64_t upstreamTxResetCounterValue();
  uint64_t downstreamRxResetCounterValue();
  uint64_t downstreamTxResetCounterValue();
};

INSTANTIATE_TEST_SUITE_P(Protocols, MultiplexedUpstreamIntegrationTest,
                         testing::ValuesIn(HttpProtocolIntegrationTest::getProtocolTestParams(
                             {Http::CodecType::HTTP2},
                             {Http::CodecType::HTTP2, Http::CodecType::HTTP3})),
                         HttpProtocolIntegrationTest::protocolTestParamsToString);

TEST_P(MultiplexedUpstreamIntegrationTest, RouterRequestAndResponseWithBodyNoBuffer) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.use_response_decoder_handle",
                                    "true");
  testRouterRequestAndResponseWithBody(1024, 512, false);
}

// Needed for test coverage.
TEST_P(MultiplexedUpstreamIntegrationTest,
       RouterRequestAndResponseWithBodyNoBufferWithoutDecoderHandle) {
  config_helper_.addRuntimeOverride("envoy.reloadable_features.use_response_decoder_handle",
                                    "false");
  testRouterRequestAndResponseWithBody(1024, 512, false);
}

TEST_P(MultiplexedUpstreamIntegrationTest, RouterRequestAndResponseWithZeroByteBodyNoBuffer) {
  testRouterRequestAndResponseWithBody(0, 0, false);
}

TEST_P(MultiplexedUpstreamIntegrationTest, RouterHeaderOnlyRequestAndResponseNoBuffer) {
  testRouterHeaderOnlyRequestAndResponse();
}

TEST_P(MultiplexedUpstreamIntegrationTest, RouterUpstreamDisconnectBeforeRequestcomplete) {
  testRouterUpstreamDisconnectBeforeRequestComplete();
}

TEST_P(MultiplexedUpstreamIntegrationTest, RouterUpstreamDisconnectBeforeResponseComplete) {
  testRouterUpstreamDisconnectBeforeResponseComplete();
}

TEST_P(MultiplexedUpstreamIntegrationTest, RouterDownstreamDisconnectBeforeRequestComplete) {
  testRouterDownstreamDisconnectBeforeRequestComplete();

  // Given the downstream disconnect, Envoy will reset the upstream stream.
  EXPECT_EQ(1, upstreamTxResetCounterValue());
  EXPECT_EQ(0, upstreamRxResetCounterValue());
}

TEST_P(MultiplexedUpstreamIntegrationTest, RouterDownstreamDisconnectBeforeResponseComplete) {
  testRouterDownstreamDisconnectBeforeResponseComplete();
}

TEST_P(MultiplexedUpstreamIntegrationTest, RouterUpstreamResponseBeforeRequestComplete) {
  testRouterUpstreamResponseBeforeRequestComplete();
}

TEST_P(MultiplexedUpstreamIntegrationTest, RouterUpstreamResponseWithErrorBeforeRequestComplete) {
  testRouterUpstreamResponseBeforeRequestComplete(400);
}

TEST_P(MultiplexedUpstreamIntegrationTest, Retry) { testRetry(); }

TEST_P(MultiplexedUpstreamIntegrationTest, GrpcRetry) { testGrpcRetry(); }

TEST_P(MultiplexedUpstreamIntegrationTest, Trailers) { testTrailers(1024, 2048, true, true); }

TEST_P(MultiplexedUpstreamIntegrationTest, RouterRequestAndResponseWithTcpKeepalive) {
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto keepalive = bootstrap.mutable_static_resources()
                         ->mutable_clusters(0)
                         ->mutable_upstream_connection_options()
                         ->mutable_tcp_keepalive();
    keepalive->mutable_keepalive_probes()->set_value(4);
    keepalive->mutable_keepalive_time()->set_value(7);
    keepalive->mutable_keepalive_interval()->set_value(1);
  });
  testRouterRequestAndResponseWithBody(1024, 512, false);
}

TEST_P(MultiplexedUpstreamIntegrationTest, TestSchemeAndXFP) {
  autonomous_upstream_ = true;
  initialize();

  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto check_preserved = ([&](absl::string_view scheme, absl::string_view xff) {
    {
      default_request_headers_.setScheme(scheme);
      default_request_headers_.setForwardedProto(xff);
      auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
      ASSERT_TRUE(response->waitForEndStream());
      auto headers = reinterpret_cast<AutonomousUpstream*>(fake_upstreams_.front().get())
                         ->lastRequestHeaders();
      // Ensure original scheme and x-forwarded-proto are preserved.
      EXPECT_EQ(headers->getSchemeValue(), scheme);
      EXPECT_EQ(headers->getForwardedProtoValue(), xff);
    }
  });

  // Ensure regardless of value, scheme and x-forwarded-proto are independently preserved.
  check_preserved("http", "https");
  check_preserved("https", "http");

  codec_client_->close();
}

// Ensure Envoy handles streaming requests and responses simultaneously.
void MultiplexedUpstreamIntegrationTest::bidirectionalStreaming(uint32_t bytes) {
  config_helper_.prependFilter(R"EOF(
    name: stream-info-to-headers-filter
    typed_config:
      "@type": type.googleapis.com/test.integration.filters.StreamInfoToHeadersFilterConfig
  )EOF");

  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Start the request.
  auto encoder_decoder =
      codec_client_->startRequest(Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                                 {":path", "/test/long/url"},
                                                                 {":scheme", "http"},
                                                                 {":authority", "sni.lyft.com"}});
  auto response = std::move(encoder_decoder.second);
  request_encoder_ = &encoder_decoder.first;
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));

  // Send part of the request body and ensure it is received upstream.
  codec_client_->sendData(*request_encoder_, bytes, false);
  ASSERT_TRUE(upstream_request_->waitForData(*dispatcher_, bytes));

  // Start sending the response and ensure it is received downstream.
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  upstream_request_->encodeData(bytes, false);
  response->waitForBodyData(bytes);

  // Finish the request.
  codec_client_->sendTrailers(*request_encoder_,
                              Http::TestRequestTrailerMapImpl{{"trailer", "foo"}});
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));

  // Finish the response.
  upstream_request_->encodeTrailers(Http::TestResponseTrailerMapImpl{{"trailer", "bar"}});
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  std::string expected_alpn = upstreamProtocol() == Http::CodecType::HTTP2 ? "h2" : "h3";
  ASSERT_FALSE(response->headers().get(Http::LowerCaseString("alpn")).empty());
  ASSERT_EQ(response->headers().get(Http::LowerCaseString("alpn"))[0]->value().getStringView(),
            expected_alpn);

  ASSERT_FALSE(response->headers().get(Http::LowerCaseString("upstream_connect_start")).empty());
  ASSERT_FALSE(response->headers().get(Http::LowerCaseString("upstream_connect_complete")).empty());
  ASSERT_FALSE(response->headers().get(Http::LowerCaseString("connection_pool_latency")).empty());

  ASSERT_FALSE(response->headers().get(Http::LowerCaseString("num_streams")).empty());
  EXPECT_EQ(
      "1",
      response->headers().get(Http::LowerCaseString("num_streams"))[0]->value().getStringView());
  EXPECT_EQ(
      fake_upstreams_[0]->localAddress()->asString(),
      response->headers().get(Http::LowerCaseString("remote_address"))[0]->value().getStringView());
}

TEST_P(MultiplexedUpstreamIntegrationTest, BidirectionalStreaming) { bidirectionalStreaming(1024); }

TEST_P(MultiplexedUpstreamIntegrationTest, LargeBidirectionalStreamingWithBufferLimits) {
  config_helper_.setBufferLimits(1024, 1024); // Set buffer limits upstream and downstream.
  bidirectionalStreaming(1024 * 32);
}

uint64_t MultiplexedUpstreamIntegrationTest::upstreamRxResetCounterValue() {
  return test_server_
      ->counter(absl::StrCat("cluster.cluster_0.", upstreamProtocolStatsRoot(), ".rx_reset"))
      ->value();
}

uint64_t MultiplexedUpstreamIntegrationTest::upstreamTxResetCounterValue() {
  return test_server_
      ->counter(absl::StrCat("cluster.cluster_0.", upstreamProtocolStatsRoot(), ".tx_reset"))
      ->value();
}

uint64_t MultiplexedUpstreamIntegrationTest::downstreamRxResetCounterValue() {
  return test_server_->counter(absl::StrCat(downstreamProtocolStatsRoot(), ".rx_reset"))->value();
}
uint64_t MultiplexedUpstreamIntegrationTest::downstreamTxResetCounterValue() {
  return test_server_->counter(absl::StrCat(downstreamProtocolStatsRoot(), ".tx_reset"))->value();
}

TEST_P(MultiplexedUpstreamIntegrationTest, BidirectionalStreamingReset) {
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Start sending the request.
  auto encoder_decoder =
      codec_client_->startRequest(Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                                 {":path", "/test/long/url"},
                                                                 {":scheme", "http"},
                                                                 {":authority", "sni.lyft.com"}});
  auto response = std::move(encoder_decoder.second);
  request_encoder_ = &encoder_decoder.first;
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));

  // Send some request data.
  codec_client_->sendData(*request_encoder_, 1024, false);
  ASSERT_TRUE(upstream_request_->waitForData(*dispatcher_, 1024));

  // Start sending the response.
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
  upstream_request_->encodeData(1024, false);
  response->waitForBodyData(1024);

  // Finish sending the request.
  codec_client_->sendTrailers(*request_encoder_,
                              Http::TestRequestTrailerMapImpl{{"trailer", "foo"}});
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));

  // Reset the stream.
  upstream_request_->encodeResetStream();
  ASSERT_TRUE(response->waitForReset());
  EXPECT_FALSE(response->complete());

  // The upstream stats should reflect receiving the reset, and downstream
  // reflect sending it on.
  EXPECT_EQ(1, upstreamRxResetCounterValue());
  EXPECT_EQ(0, upstreamTxResetCounterValue());
  EXPECT_EQ(0, downstreamRxResetCounterValue());
  EXPECT_EQ(1, downstreamTxResetCounterValue());
}

TEST_P(MultiplexedUpstreamIntegrationTest, SimultaneousRequest) {
  simultaneousRequest(1024, 512, 1023, 513);
}

TEST_P(MultiplexedUpstreamIntegrationTest, LargeSimultaneousRequestWithBufferLimits) {
  config_helper_.setBufferLimits(1024, 1024); // Set buffer limits upstream and downstream.
  simultaneousRequest(1024 * 20, 1024 * 14 + 2, 1024 * 10 + 5, 1024 * 16);
}

void MultiplexedUpstreamIntegrationTest::manySimultaneousRequests(uint32_t request_bytes,
                                                                  uint32_t max_response_bytes,
                                                                  uint32_t num_requests) {
  TestRandomGenerator rand;
  std::vector<Http::RequestEncoder*> encoders;
  std::vector<IntegrationStreamDecoderPtr> responses;
  std::vector<int> response_bytes;
  autonomous_upstream_ = true;
  initialize();

  // This flakes rarely in CI on HTTP/3 upstream params: a request that should complete comes back
  // truncated, or a 504. If it fails, print the upstream cluster's stats, which show how the
  // connection came up (including 0-RTT) and how the requests ended. See issue #49609.
  Cleanup print_stats_on_failure([this]() {
    if (!HasFailure() || test_server_ == nullptr) {
      return;
    }
    const std::string prefix = "cluster.cluster_0.";
    std::cerr
        << "manySimultaneousRequests failed, with the stats (non-zero) of the upstream cluster:"
        << std::endl;
    for (const auto& counter : test_server_->counters()) {
      if (counter->value() != 0 && absl::StartsWith(counter->name(), prefix)) {
        std::cerr << "  counter " << counter->name() << ": " << counter->value() << std::endl;
      }
    }
    for (const auto& gauge : test_server_->gauges()) {
      if (gauge->value() != 0 && absl::StartsWith(gauge->name(), prefix)) {
        std::cerr << "  gauge " << gauge->name() << ": " << gauge->value() << std::endl;
      }
    }
  });

  codec_client_ = makeHttpConnection(lookupPort("http"));
  for (uint32_t i = 0; i < num_requests; ++i) {
    response_bytes.push_back(rand.random() % (max_response_bytes));
    auto headers = Http::TestRequestHeaderMapImpl{
        {":method", "POST"},
        {":path", "/test/long/url"},
        {":scheme", "http"},
        {":authority", "sni.lyft.com"},
        {AutonomousStream::RESPONSE_SIZE_BYTES, std::to_string(response_bytes[i])},
        {AutonomousStream::EXPECT_REQUEST_SIZE_BYTES, std::to_string(request_bytes)}};
    if (i % 2 == 0) {
      headers.addCopy(AutonomousStream::RESET_AFTER_REQUEST, "yes");
    }
    auto encoder_decoder = codec_client_->startRequest(headers);
    encoders.push_back(&encoder_decoder.first);
    responses.push_back(std::move(encoder_decoder.second));
    codec_client_->sendData(*encoders[i], request_bytes, true);
  }

  for (uint32_t i = 0; i < num_requests; ++i) {
    ASSERT_TRUE(responses[i]->waitForEndStream());
    if (i % 2 != 0) {
      EXPECT_TRUE(responses[i]->complete());
      EXPECT_EQ("200", responses[i]->headers().getStatusValue());
      EXPECT_EQ(response_bytes[i], responses[i]->body().length());
    } else {
      // Upstream stream reset.
      EXPECT_EQ("503", responses[i]->headers().getStatusValue());
    }
  }

  EXPECT_EQ(0, test_server_->gauge("http2.streams_active")->value());
  EXPECT_EQ(0, test_server_->gauge("http2.pending_send_bytes")->value());
}

TEST_P(MultiplexedUpstreamIntegrationTest, ManySimultaneousRequest) {
  manySimultaneousRequests(1024, 1024, 100);
}

TEST_P(MultiplexedUpstreamIntegrationTest, TooManySimultaneousRequests) {
  manySimultaneousRequests(1024, 1024, 200);
}

TEST_P(MultiplexedUpstreamIntegrationTest, ManySimultaneousRequestsTightUpstreamLimits) {
  if (upstreamProtocol() == Http::CodecType::HTTP2) {
    return;
  }
  envoy::config::core::v3::Http2ProtocolOptions config;
  config.mutable_max_concurrent_streams()->set_value(1);
  mergeOptions(config);
  envoy::config::listener::v3::QuicProtocolOptions options;
  options.mutable_quic_protocol_options()->mutable_max_concurrent_streams()->set_value(1);
  mergeOptions(options);

  manySimultaneousRequests(1024, 1024, 10);
}

TEST_P(MultiplexedUpstreamIntegrationTest, ManySimultaneousRequestsLaxUpstreamLimits) {
  envoy::config::core::v3::Http2ProtocolOptions config;
  config.mutable_max_concurrent_streams()->set_value(10000);
  mergeOptions(config);
  envoy::config::listener::v3::QuicProtocolOptions options;
  options.mutable_quic_protocol_options()->mutable_max_concurrent_streams()->set_value(10000);
  mergeOptions(options);

  if (upstreamProtocol() == Http::CodecType::HTTP3) {
    config_helper_.addConfigModifier(
        [&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
          RELEASE_ASSERT(bootstrap.mutable_static_resources()->clusters_size() >= 1, "");
          ConfigHelper::HttpProtocolOptions protocol_options;
          protocol_options.mutable_explicit_http_config()
              ->mutable_http3_protocol_options()
              ->mutable_quic_protocol_options()
              ->mutable_max_concurrent_streams()
              ->set_value(10000);
          ConfigHelper::setProtocolOptions(
              *bootstrap.mutable_static_resources()->mutable_clusters(0), protocol_options);
        });
  }

  manySimultaneousRequests(1024, 1024, 10);
}

TEST_P(MultiplexedUpstreamIntegrationTest, ManyLargeSimultaneousRequestWithBufferLimits) {
  config_helper_.setBufferLimits(1024, 1024); // Set buffer limits upstream and downstream.
  manySimultaneousRequests(1024 * 20, 1024 * 20);
}

// TODO(kbaichoo): fix this test to work with deferred processing.
// We've augmented the pause filter to lower the watermark when the filter has raised above
// watermark but will follow up with getting the timing correct in another PR.
TEST_P(MultiplexedUpstreamIntegrationTest, DISABLED_ManyLargeSimultaneousRequestWithRandomBackup) {
  // random-pause-filter does not support HTTP3.
  if (upstreamProtocol() == Http::CodecType::HTTP3) {
    return;
  }

  config_helper_.prependFilter(R"EOF(
  name: random-pause-filter
  typed_config:
    "@type": type.googleapis.com/test.integration.filters.RandomPauseFilterConfig
  )EOF");

  // TODO(kbaichoo): either change the ordering of how the responses wait on end stream or increase
  // the timeout since there will be delays added by the pause filter.
  manySimultaneousRequests(1024 * 20, 1024 * 20, 50);
}

TEST_P(MultiplexedUpstreamIntegrationTest, UpstreamConnectionCloseWithManyStreams) {
  config_helper_.setBufferLimits(1024, 1024); // Set buffer limits upstream and downstream.
  const uint32_t num_requests = 20;
  std::vector<Http::RequestEncoder*> encoders;
  std::vector<IntegrationStreamDecoderPtr> responses;
  std::vector<FakeStreamPtr> upstream_requests;
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));
  for (uint32_t i = 0; i < num_requests; ++i) {
    auto encoder_decoder =
        codec_client_->startRequest(Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                                   {":path", "/test/long/url"},
                                                                   {":scheme", "http"},
                                                                   {":authority", "sni.lyft.com"}});
    encoders.push_back(&encoder_decoder.first);
    responses.push_back(std::move(encoder_decoder.second));

    // Ensure that we establish the first request (which will be reset) to avoid
    // a race where the reset is detected before the upstream stream is
    // established (#5316)
    if (i == 0) {
      ASSERT_TRUE(
          fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
      upstream_requests.emplace_back();
      ASSERT_TRUE(
          fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_requests.back()));
    }

    if (i != 0) {
      codec_client_->sendData(*encoders[i], 0, true);
    }
  }

  // Reset one stream to test how reset and watermarks interact.
  codec_client_->sendReset(*encoders[0]);

  // Now drain the upstream connection.
  for (uint32_t i = 1; i < num_requests; ++i) {
    upstream_requests.emplace_back();
    ASSERT_TRUE(
        fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_requests.back()));
  }
  for (uint32_t i = 1; i < num_requests; ++i) {
    ASSERT_TRUE(upstream_requests[i]->waitForEndStream(*dispatcher_));
    upstream_requests[i]->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, false);
    upstream_requests[i]->encodeData(100, false);
    // Make sure at least the headers go through, to ensure stream reset rather
    // than disconnect.
    responses[i]->waitForHeaders();
  }
  // Close the connection.
  ASSERT_TRUE(fake_upstream_connection_->close());
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  // Ensure the streams are all reset successfully.
  for (uint32_t i = 1; i < num_requests; ++i) {
    ASSERT_TRUE(responses[i]->waitForReset());
  }

  EXPECT_NE(0, downstreamRxResetCounterValue());
}

// Turns on counting each upstream connection termination once, which is off by default.
void MultiplexedUpstreamIntegrationTest::countConnectionTerminationOnce() {
  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.outlier_detection_count_connection_termination_once", "true");
}

// Ejects the upstream host on its second consecutive gateway failure, and on nothing else.
void MultiplexedUpstreamIntegrationTest::configureEjectionOnTwoGatewayFailures() {
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* outlier_detection =
        bootstrap.mutable_static_resources()->mutable_clusters(0)->mutable_outlier_detection();
    outlier_detection->mutable_consecutive_gateway_failure()->set_value(2);
    outlier_detection->mutable_enforcing_consecutive_gateway_failure()->set_value(100);
    outlier_detection->mutable_enforcing_consecutive_5xx()->set_value(0);
    outlier_detection->mutable_enforcing_success_rate()->set_value(0);
    outlier_detection->mutable_max_ejection_percent()->set_value(100);
    outlier_detection->mutable_base_ejection_time()->set_seconds(3600);
  });
}

// In split mode, ejects the upstream host once threshold consecutive locally originated failures
// accrue, and on nothing else.
void MultiplexedUpstreamIntegrationTest::configureSplitModeEjectionOnLocalOriginFailures(
    uint32_t threshold) {
  config_helper_.addConfigModifier([threshold](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* outlier_detection =
        bootstrap.mutable_static_resources()->mutable_clusters(0)->mutable_outlier_detection();
    outlier_detection->set_split_external_local_origin_errors(true);
    outlier_detection->mutable_consecutive_local_origin_failure()->set_value(threshold);
    outlier_detection->mutable_enforcing_consecutive_local_origin_failure()->set_value(100);
    outlier_detection->mutable_enforcing_local_origin_success_rate()->set_value(0);
    outlier_detection->mutable_enforcing_consecutive_5xx()->set_value(0);
    outlier_detection->mutable_enforcing_consecutive_gateway_failure()->set_value(0);
    outlier_detection->mutable_enforcing_success_rate()->set_value(0);
    outlier_detection->mutable_max_ejection_percent()->set_value(100);
    outlier_detection->mutable_base_ejection_time()->set_seconds(3600);
  });
}

// Sends header only requests until num_streams of them are in flight on one upstream connection,
// then closes that connection, which fails every request before its response.
void MultiplexedUpstreamIntegrationTest::closeUpstreamConnectionWithStreams(uint32_t num_streams) {
  std::vector<IntegrationStreamDecoderPtr> responses;
  std::vector<FakeStreamPtr> upstream_requests(num_streams);
  for (uint32_t i = 0; i < num_streams; ++i) {
    responses.push_back(codec_client_->makeHeaderOnlyRequest(default_request_headers_));
    if (i == 0) {
      ASSERT_TRUE(
          fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
    }
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_requests[i]));
  }
  ASSERT_TRUE(fake_upstream_connection_->close());
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  fake_upstream_connection_.reset();
  for (auto& response : responses) {
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ("503", response->headers().getStatusValue());
  }
}

// Checks the enforced ejections once the main thread has run every ejection that the workers
// posted before the responses above reached the client.
void MultiplexedUpstreamIntegrationTest::expectEjectionsEnforced(uint64_t expected) {
  // Shared, so a post that runs after the wait timed out still has a notification to notify.
  auto main_thread_caught_up = std::make_shared<absl::Notification>();
  test_server_->server().dispatcher().post(
      [main_thread_caught_up] { main_thread_caught_up->Notify(); });
  ASSERT_TRUE(main_thread_caught_up->WaitForNotificationWithTimeout(
      absl::FromChrono(TestUtility::DefaultTimeout)));
  EXPECT_EQ(expected,
            test_server_->counter("cluster.cluster_0.outlier_detection.ejections_enforced_total")
                ->value());
}

// Outside split mode a connect success does not clear the gateway failure count. One upstream
// connection close that fails three streams counts as one failure, so it does not eject the host,
// and the close of the next connection is the second failure.
TEST_P(MultiplexedUpstreamIntegrationTest, UpstreamConnectionCloseCountsOneOutlierFailure) {
  countConnectionTerminationOnce();
  configureEjectionOnTwoGatewayFailures();
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  ASSERT_NO_FATAL_FAILURE(closeUpstreamConnectionWithStreams(3));
  ASSERT_NO_FATAL_FAILURE(expectEjectionsEnforced(0));

  ASSERT_NO_FATAL_FAILURE(closeUpstreamConnectionWithStreams(1));
  test_server_->waitForCounter("cluster.cluster_0.outlier_detection.ejections_enforced_total",
                               Eq(1));
}

// By default each stream the close fails counts, so one close ejects the host.
TEST_P(MultiplexedUpstreamIntegrationTest, UpstreamConnectionCloseCountsEveryStreamByDefault) {
  configureEjectionOnTwoGatewayFailures();
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  ASSERT_NO_FATAL_FAILURE(closeUpstreamConnectionWithStreams(3));
  test_server_->waitForCounter("cluster.cluster_0.outlier_detection.ejections_enforced_total",
                               Eq(1));
}

// In split mode each stream's connect success at pool ready clears the local origin failure count,
// so with one failure per lost connection, two connections that close one after the other, each
// after its streams got an upstream stream, do not reach a threshold of two.
TEST_P(MultiplexedUpstreamIntegrationTest, UpstreamConnectionCloseInSplitModeCountsOneFailureEach) {
  countConnectionTerminationOnce();
  configureSplitModeEjectionOnLocalOriginFailures(2);
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  ASSERT_NO_FATAL_FAILURE(closeUpstreamConnectionWithStreams(3));
  ASSERT_NO_FATAL_FAILURE(expectEjectionsEnforced(0));
  ASSERT_NO_FATAL_FAILURE(closeUpstreamConnectionWithStreams(3));
  ASSERT_NO_FATAL_FAILURE(expectEjectionsEnforced(0));
}

// In split mode with a threshold of one, the first close ejects the host, so the lost connection
// counts at least once. With the threshold of two above, it counts no more than once.
TEST_P(MultiplexedUpstreamIntegrationTest, UpstreamConnectionCloseInSplitModeCountsAtLeastOnce) {
  countConnectionTerminationOnce();
  configureSplitModeEjectionOnLocalOriginFailures(1);
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  ASSERT_NO_FATAL_FAILURE(closeUpstreamConnectionWithStreams(3));
  test_server_->waitForCounter(
      "cluster.cluster_0.outlier_detection.ejections_enforced_consecutive_local_origin_failure",
      Eq(1));
}

// By default split mode counts each stream the close fails, so one close ejects the host.
TEST_P(MultiplexedUpstreamIntegrationTest,
       UpstreamConnectionCloseInSplitModeCountsEveryStreamByDefault) {
  configureSplitModeEjectionOnLocalOriginFailures(2);
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  ASSERT_NO_FATAL_FAILURE(closeUpstreamConnectionWithStreams(3));
  test_server_->waitForCounter(
      "cluster.cluster_0.outlier_detection.ejections_enforced_consecutive_local_origin_failure",
      Eq(1));
}

// Regression test for https://github.com/envoyproxy/envoy/issues/6744
TEST_P(MultiplexedUpstreamIntegrationTest, HittingEncoderFilterLimitForGrpc) {
  config_helper_.addConfigModifier(
      [&](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void {
        const std::string access_log_name =
            TestEnvironment::temporaryPath(TestUtility::uniqueFilename());
        // Configure just enough of an upstream access log to reference the upstream headers.
        const std::string yaml_string = fmt::format(R"EOF(
name: router
typed_config:
  "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
  upstream_log:
    name: accesslog
    filter:
      not_health_check_filter: {{}}
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.access_loggers.file.v3.FileAccessLog
      path: {}
  )EOF",
                                                    Platform::null_device_path);
        TestUtility::loadFromYaml(yaml_string, *hcm.mutable_http_filters(1));
      });

  // As with ProtocolIntegrationTest.HittingEncoderFilterLimit use a filter
  // which buffers response data but in this case, make sure the sendLocalReply
  // is gRPC.
  config_helper_.prependFilter(R"EOF(
    name: encoder-decoder-buffer-filter
    typed_config:
      "@type": type.googleapis.com/test.integration.filters.EncoderDecoderBufferFilterConfig
  )EOF");
  config_helper_.setBufferLimits(1024, 1024);
  initialize();

  // Send the request.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto encoder_decoder =
      codec_client_->startRequest(Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                                 {":path", "/test/long/url"},
                                                                 {":scheme", "http"},
                                                                 {":authority", "sni.lyft.com"},
                                                                 {"te", "trailers"}});
  auto downstream_request = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);
  Buffer::OwnedImpl data("HTTP body content goes here");
  codec_client_->sendData(*downstream_request, data, true);
  waitForNextUpstreamRequest();

  // Send the response headers.
  upstream_request_->encodeHeaders(default_response_headers_, false);

  // Now send an overly large response body. At some point, too much data will
  // be buffered, the stream will be reset, and the connection will disconnect.
  upstream_request_->encodeData(1024 * 65, false);
  ASSERT_TRUE(upstream_request_->waitForReset());
  ASSERT_TRUE(fake_upstream_connection_->close());
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());

  // As the error was internal, Envoy should reset the upstream connection.
  // Downstream gets an error, so no resets there.
  EXPECT_EQ(1, upstreamTxResetCounterValue());
  EXPECT_EQ(0, downstreamTxResetCounterValue());
  EXPECT_EQ(0, upstreamRxResetCounterValue());
  EXPECT_EQ(0, downstreamRxResetCounterValue());
}

// Tests the default limit for the number of response headers is 100. Results in a stream reset if
// exceeds.
TEST_P(MultiplexedUpstreamIntegrationTest, TestManyResponseHeadersRejected) {
  // Default limit for response headers is 100.
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  Http::TestResponseHeaderMapImpl many_headers(default_response_headers_);
  for (int i = 0; i < 100; i++) {
    many_headers.addCopy(absl::StrCat("many", i), std::string(1, 'a'));
  }
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(many_headers, true);
  ASSERT_TRUE(response->waitForEndStream());
  // Upstream stream reset triggered.
  EXPECT_EQ("503", response->headers().getStatusValue());
}

// Tests bootstrap configuration of max response headers.
TEST_P(MultiplexedUpstreamIntegrationTest, ManyResponseHeadersAccepted) {
  // Set max response header count to 200.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    ConfigHelper::HttpProtocolOptions protocol_options;
    auto* http_protocol_options = protocol_options.mutable_common_http_protocol_options();
    http_protocol_options->mutable_max_headers_count()->set_value(200);
    ConfigHelper::setProtocolOptions(*bootstrap.mutable_static_resources()->mutable_clusters(0),
                                     protocol_options);
  });
  Http::TestResponseHeaderMapImpl response_headers(default_response_headers_);
  for (int i = 0; i < 150; i++) {
    response_headers.addCopy(std::to_string(i), std::string(1, 'a'));
  }

  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeRequestWithBody(default_request_headers_, 1024);
  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(response_headers, false);
  upstream_request_->encodeData(512, true);
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_TRUE(response->complete());
}

// Tests that HTTP/2 response headers over 60 kB are rejected and result in a stream reset.
TEST_P(MultiplexedUpstreamIntegrationTest, LargeResponseHeadersRejected) {
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  Http::TestResponseHeaderMapImpl large_headers(default_response_headers_);
  large_headers.addCopy("large", std::string(60 * 1024, 'a'));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(large_headers, true);
  ASSERT_TRUE(response->waitForEndStream());
  // Upstream stream reset.
  EXPECT_EQ("503", response->headers().getStatusValue());
}

TEST_P(MultiplexedUpstreamIntegrationTest, NoInitialStreams) {
  // Set the fake upstream to start with 0 streams available.
  upstreamConfig().http2_options_.mutable_max_concurrent_streams()->set_value(0);
  EXPECT_EQ(0, upstreamConfig().http2_options_.max_concurrent_streams().value());

  envoy::config::listener::v3::QuicProtocolOptions options;
  options.mutable_quic_protocol_options()->mutable_max_concurrent_streams()->set_value(0);
  mergeOptions(options);
  // The retries below can open further HTTP/3 connections, which resume with 0-RTT. Until its
  // handshake completes, such a connection is ready for early data without knowing the cached
  // stream limit of 0, so a retry landing then is sent beyond the limit and fails a QUICHE_BUG.
  // Disable early data, so that the retries wait for the handshake.
  config_helper_.addConfigModifier(
      [&](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void {
        auto* early_data_policy = hcm.mutable_route_config()
                                      ->mutable_virtual_hosts(0)
                                      ->mutable_routes(0)
                                      ->mutable_route()
                                      ->mutable_early_data_policy();
        envoy::extensions::early_data::v3::DefaultEarlyDataPolicy config;
        early_data_policy->set_name("envoy.route.early_data_policy.default");
        std::ignore = early_data_policy->mutable_typed_config()->PackFrom(config);
      });
  initialize();

  // If this test fails, print the upstream cluster's stats, which say how many connections (and
  // 0-RTT connections) were opened, and how the tries ended.
  Cleanup print_stats_on_failure([this]() {
    if (!HasFailure() || test_server_ == nullptr) {
      return;
    }
    const std::string prefix = "cluster.cluster_0.";
    std::cerr << "NoInitialStreams failed, with the stats (non-zero) of the upstream cluster:"
              << std::endl;
    for (const auto& counter : test_server_->counters()) {
      if (counter->value() != 0 && absl::StartsWith(counter->name(), prefix)) {
        std::cerr << "  counter " << counter->name() << ": " << counter->value() << std::endl;
      }
    }
    for (const auto& gauge : test_server_->gauges()) {
      if (gauge->value() != 0 && absl::StartsWith(gauge->name(), prefix)) {
        std::cerr << "  gauge " << gauge->name() << ": " << gauge->value() << std::endl;
      }
    }
  });

  // Create the client connection and send a request. With HTTP/2 the first try can go out before
  // the upstream's SETTINGS arrive and be refused, and a retry can go to a second connection that
  // the test never accepts, so HTTP/2 requests get a per-try timeout. That timer starts when a try
  // gets a stream, so it has to outlast the test answering the stream below, which can take over
  // 100ms in sanitizer builds: if it fires first, the try is reset before the answer arrives and
  // every retry goes to a stream nothing answers. HTTP/3 learns the stream limit in the handshake,
  // so its request waits in the pool and needs no per-try timeout.
  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":path", "/test/long/url"},
                                                 {":scheme", "http"},
                                                 {":authority", "sni.lyft.com"},
                                                 {"x-forwarded-for", "10.0.0.1"},
                                                 {"x-envoy-retry-on", "5xx"},
                                                 {"x-envoy-max-retries", "100"}};
  if (upstreamProtocol() == Http::CodecType::HTTP2) {
    request_headers.addCopy("x-envoy-upstream-rq-per-try-timeout-ms",
                            absl::StrCat(2000 * TIMEOUT_FACTOR));
  }
  codec_client_ = makeRawHttpConnection(makeClientConnection(lookupPort("http")), std::nullopt);
  IntegrationStreamDecoderPtr response = codec_client_->makeHeaderOnlyRequest(request_headers);

  // There should now be an upstream connection, but no upstream stream.
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_FALSE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_,
                                                           std::chrono::milliseconds(100)));

  // Update the upstream to have 1 stream available. Now Envoy should ship the
  // original request upstream.
  fake_upstream_connection_->updateConcurrentStreams(1);
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));

  // Make sure the standard request/response pipeline works as expected.
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Regression test for https://github.com/envoyproxy/envoy/issues/13933
TEST_P(MultiplexedUpstreamIntegrationTest, MultipleRequestsLowStreamLimit) {
  autonomous_upstream_ = true;
  envoy::config::core::v3::Http2ProtocolOptions config;
  config.mutable_max_concurrent_streams()->set_value(1);
  mergeOptions(config);

  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Start sending the request, but ensure no end stream will be sent, so the
  // stream will stay in use.
  auto response = codec_client_->makeHeaderOnlyRequest(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/test/long/url"},
                                     {":scheme", "http"},
                                     {":authority", "sni.lyft.com"},
                                     {AutonomousStream::NO_END_STREAM, "true"}});
  // Wait until the response is sent to ensure the SETTINGS frame has been read
  // by Envoy.
  response->waitForHeaders();
  ASSERT_FALSE(response->complete());

  // Now send a second request and make sure it is processed. Previously it
  // would be queued on the original connection, as Envoy would ignore the
  // peer's SETTINGS frame and nghttp2 would then queue it, but now it should
  // result in a second connection and an immediate response.
  FakeStreamPtr upstream_request2;
  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response2->waitForEndStream());
  cleanupUpstreamAndDownstream();
}

TEST_P(MultiplexedUpstreamIntegrationTest, UpstreamFilterSendLocalReply) {
  if (upstreamProtocol() != Http::CodecType::HTTP2) {
    return;
  }
  autonomous_upstream_ = true;
  envoy::config::core::v3::Http2ProtocolOptions config;
  config.mutable_max_concurrent_streams()->set_value(20000);
  mergeOptions(config);
  config_helper_.prependFilter(R"EOF(
    name: local-reply-during-decode
    typed_config:
      "@type": type.googleapis.com/test.integration.filters.LocalReplyDuringDecodeConfig
  )EOF",
                               false);

  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Start sending the request, but ensure no end stream will be sent, so the
  // stream will stay in use.
  auto response = codec_client_->makeHeaderOnlyRequest(
      Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                     {":path", "/test/long/url"},
                                     {":scheme", "http"},
                                     {":authority", "sni.lyft.com"},
                                     {"wait-upstream-connection", "true"}});
  // Wait until the response is sent to ensure the SETTINGS frame has been read
  // by Envoy.
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_EQ(0, test_server_->gauge("cluster.cluster_0.http2.streams_active")->value());
}

TEST_P(MultiplexedUpstreamIntegrationTest, UpstreamFilterContinuesOnConnectionEstablished) {
  if (upstreamProtocol() != Http::CodecType::HTTP2) {
    return;
  }
  autonomous_upstream_ = true;
  config_helper_.prependFilter(R"EOF(
    name: local-reply-during-decode
    typed_config:
      "@type": type.googleapis.com/test.integration.filters.LocalReplyDuringDecodeConfig
  )EOF",
                               false);

  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(
      Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                     {":path", "/test/long/url"},
                                     {":scheme", "http"},
                                     {":authority", "sni.lyft.com"},
                                     {"wait-upstream-connection", "true"},
                                     {"skip-local-reply", "true"}});
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Regression test for https://github.com/envoyproxy/envoy/issues/13933
TEST_P(MultiplexedUpstreamIntegrationTest, UpstreamGoaway) {
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Kick off the initial request and make sure it's received upstream.
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  // Send a goaway from upstream.
  fake_upstream_connection_->encodeGoAway();
  test_server_->waitForCounter("cluster.cluster_0.upstream_cx_close_notify", Ge(1));

  // A new request should result in a new connection
  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  FakeHttpConnectionPtr fake_upstream_connection2;
  FakeStreamPtr upstream_request2;
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection2));
  ASSERT_TRUE(fake_upstream_connection2->waitForNewStream(*dispatcher_, upstream_request2));

  // Clean up
  ASSERT_TRUE(fake_upstream_connection2->close());
  ASSERT_TRUE(fake_upstream_connection2->waitForDisconnect());
  fake_upstream_connection2.reset();
  cleanupUpstreamAndDownstream();
}

TEST_P(MultiplexedUpstreamIntegrationTest, AutoRetrySafeRequestUponTooEarlyResponse) {
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Kick off the initial request and make sure it's received upstream.
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  const Http::TestResponseHeaderMapImpl too_early_response_headers{{":status", "425"}};
  upstream_request_->encodeHeaders(too_early_response_headers, true);
  if (upstreamProtocol() == Http::CodecType::HTTP2) {
    ASSERT_TRUE(response->waitForEndStream());
    // 425 response should be forwarded back to the client as HTTP/2 upstream doesn't support early
    // data.
    EXPECT_EQ("425", response->headers().getStatusValue());
    return;
  }
  // 425 response will be retried by Envoy, so expect another upstream request.
  waitForNextUpstreamRequest(0);
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.upstream_rq_retry")->value());
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());

  Http::TestRequestHeaderMapImpl request{{":method", "GET"},
                                         {":path", "/test/long/url"},
                                         {":scheme", "http"},
                                         {":authority", "sni.lyft.com"},
                                         {"Early-Data", "1"}};
  auto response2 = codec_client_->makeHeaderOnlyRequest(request);
  waitForNextUpstreamRequest(0);
  // If the request already has Early-Data header, no additional Early-Data header should be added
  // and the header should be forwarded as is.
  EXPECT_THAT(upstream_request_->headers(), ContainsHeader(Http::Headers::get().EarlyData, "1"));
  upstream_request_->encodeHeaders(too_early_response_headers, true);
  ASSERT_TRUE(response2->waitForEndStream());
  // 425 response should be forwarded back to the client.
  EXPECT_EQ("425", response2->headers().getStatusValue());

  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.upstream_rq_retry")->value());
}

TEST_P(MultiplexedUpstreamIntegrationTest, DefaultAllowsUpstreamSafeRequestsUsingEarlyData) {
#ifdef WIN32
  // TODO: debug why waiting on the 2nd upstream connection times out on Windows.
  GTEST_SKIP() << "Skipping on Windows";
#endif
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  upstream_request_.reset();

  ASSERT_TRUE(fake_upstream_connection_->close());
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  fake_upstream_connection_.reset();
  test_server_->waitForCounter("cluster.cluster_0.upstream_cx_destroy", Eq(1));

  EXPECT_EQ(0u, test_server_->counter("cluster.cluster_0.upstream_cx_connect_with_0_rtt")->value());
  test_server_->waitForCounter("cluster.cluster_0.upstream_cx_destroy", Ge(1));

  default_request_headers_.addCopy("second_request", "1");
  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  if (upstreamProtocol() == Http::CodecType::HTTP3) {
    EXPECT_EQ(1u,
              test_server_->counter("cluster.cluster_0.upstream_cx_connect_with_0_rtt")->value());
    EXPECT_EQ(1u, test_server_->counter("cluster.cluster_0.upstream_rq_0rtt")->value());
  }
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response2->waitForEndStream());
}

// Verifies that when a 0-RTT upstream HTTP/3 connection attaches an early-data request that
// exhausts its cached initial_max_streams_bidi (driving Http3::ActiveClient into State::Busy) and
// the upstream subsequently advertises a higher initial_max_streams_bidi during FinishHandshake
// before Connected is raised, Envoy transitions the client back to ReadyForEarlyData without
// triggering an ENVOY_BUG or dispatching queued early-data requests ahead of earlier non-early-data
// requests.
TEST_P(MultiplexedUpstreamIntegrationTest, ZeroRttBusyClientCapacityIncreasedBeforeHandshake) {
#ifdef WIN32
  // TODO: debug why waiting on the 2nd upstream connection times out on Windows.
  GTEST_SKIP() << "Skipping on Windows";
#endif
  if (upstreamProtocol() != Http::CodecType::HTTP3) {
    return;
  }
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* thresholds = bootstrap.mutable_static_resources()
                           ->mutable_clusters(0)
                           ->mutable_circuit_breakers()
                           ->add_thresholds();
    thresholds->set_priority(envoy::config::core::v3::RoutingPriority::DEFAULT);
    thresholds->mutable_max_connections()->set_value(1);
  });
  upstreamConfig()
      .quic_options_.mutable_quic_protocol_options()
      ->mutable_max_concurrent_streams()
      ->set_value(1);
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  // Connection 1 (warm-up): populate Envoy's QUIC session cache with a ticket and cached transport
  // parameters advertising initial_max_streams_bidi = 1.
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());
  upstream_request_.reset();

  ASSERT_TRUE(fake_upstream_connection_->close());
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  fake_upstream_connection_.reset();
  test_server_->waitForCounter("cluster.cluster_0.upstream_cx_destroy", Eq(1));
  EXPECT_EQ(0u, test_server_->counter("cluster.cluster_0.upstream_cx_connect_with_0_rtt")->value());

  // Replace the FakeUpstream on the same port with one advertising initial_max_streams_bidi = 2 so
  // Envoy resumes the cached session for 0-RTT, enters State::Busy on cached max_streams = 1, and
  // then receives max_streams = 2 during FinishHandshake before OnTlsHandshakeComplete raises
  // Connected.
  const uint32_t port = fake_upstreams_[0]->localAddress()->ip()->port();
  fake_upstreams_[0].reset();
  upstreamConfig()
      .quic_options_.mutable_quic_protocol_options()
      ->mutable_max_concurrent_streams()
      ->set_value(2);
  fake_upstreams_[0] = std::make_unique<FakeUpstream>(createUpstreamTlsContext(upstreamConfig()),
                                                      port, version_, upstreamConfig());

  IntegrationStreamDecoderPtr response_early_get;
  IntegrationStreamDecoderPtr response_queued_post;
  IntegrationStreamDecoderPtr response_queued_get;
  {
    // Hold the FakeUpstream lock so Connection 2's handshake cannot complete while we stage the
    // 0-RTT stream (exhausting cached max_streams = 1 -> Busy) and queue [POST, GET] behind it.
    absl::MutexLock l(fake_upstreams_[0]->lock());
    response_early_get = codec_client_->makeHeaderOnlyRequest(
        Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                       {":path", "/test/long/url"},
                                       {":scheme", "http"},
                                       {":authority", "sni.lyft.com"},
                                       {"x-request-order", "1-early-get"}});
    test_server_->waitForCounter("cluster.cluster_0.upstream_rq_total", Eq(2));
    EXPECT_EQ(1u,
              test_server_->counter("cluster.cluster_0.upstream_cx_connect_with_0_rtt")->value());
    EXPECT_EQ(1u, test_server_->counter("cluster.cluster_0.upstream_rq_0rtt")->value());

    response_queued_post = codec_client_->makeHeaderOnlyRequest(
        Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                       {":path", "/test/long/url"},
                                       {":scheme", "http"},
                                       {":authority", "sni.lyft.com"},
                                       {"x-request-order", "2-queued-post"}});
    test_server_->waitForGauge("cluster.cluster_0.upstream_rq_pending_active", Eq(1));

    response_queued_get = codec_client_->makeHeaderOnlyRequest(
        Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                       {":path", "/test/long/url"},
                                       {":scheme", "http"},
                                       {":authority", "sni.lyft.com"},
                                       {"x-request-order", "3-queued-get"}});
    test_server_->waitForGauge("cluster.cluster_0.upstream_rq_pending_active", Eq(2));
  }

  // Releasing the lock completes the handshake with max_streams = 2 (+1 slot). The queued POST
  // must win that slot in FIFO order ahead of the later queued GET, without incrementing
  // upstream_rq_0rtt.
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_total", Eq(3));
  test_server_->waitForGauge("cluster.cluster_0.upstream_rq_pending_active", Eq(1));
  EXPECT_EQ(1u, test_server_->counter("cluster.cluster_0.upstream_rq_0rtt")->value());

  waitForNextUpstreamConnection(std::vector<uint64_t>{0}, TestUtility::DefaultTimeout,
                                fake_upstream_connection_);
  FakeStreamPtr upstream_stream1;
  FakeStreamPtr upstream_stream2;
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_stream1));
  ASSERT_TRUE(upstream_stream1->waitForEndStream(*dispatcher_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_stream2));
  ASSERT_TRUE(upstream_stream2->waitForEndStream(*dispatcher_));

  const auto order1 = upstream_stream1->headers()
                          .get(Http::LowerCaseString("x-request-order"))[0]
                          ->value()
                          .getStringView();
  const auto order2 = upstream_stream2->headers()
                          .get(Http::LowerCaseString("x-request-order"))[0]
                          ->value()
                          .getStringView();
  // Because fake_upstreams_[0] was recreated with a fresh TLS session ticket key, 1-early-get's
  // 0-RTT packet is rejected and retransmitted in 1-RTT alongside 2-queued-post, so the two active
  // streams may arrive at FakeUpstream in either order while 3-queued-get remains queued.
  EXPECT_THAT((std::vector<absl::string_view>{order1, order2}),
              testing::UnorderedElementsAre("1-early-get", "2-queued-post"));

  upstream_stream1->encodeHeaders(default_response_headers_, true);
  upstream_stream2->encodeHeaders(default_response_headers_, true);

  FakeStreamPtr upstream_stream3;
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_stream3));
  ASSERT_TRUE(upstream_stream3->waitForEndStream(*dispatcher_));
  EXPECT_EQ("3-queued-get", upstream_stream3->headers()
                                .get(Http::LowerCaseString("x-request-order"))[0]
                                ->value()
                                .getStringView());
  upstream_stream3->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response_early_get->waitForEndStream());
  ASSERT_TRUE(response_queued_post->waitForEndStream());
  ASSERT_TRUE(response_queued_get->waitForEndStream());
  EXPECT_EQ("200", response_early_get->headers().getStatusValue());
  EXPECT_EQ("200", response_queued_post->headers().getStatusValue());
  EXPECT_EQ("200", response_queued_get->headers().getStatusValue());
  EXPECT_EQ(1u, test_server_->counter("cluster.cluster_0.upstream_rq_0rtt")->value());
  EXPECT_EQ(0u, test_server_->counter("server.envoy_bug_failures")->value());
}

TEST_P(MultiplexedUpstreamIntegrationTest, DisableUpstreamEarlyData) {
#ifdef WIN32
  // TODO: debug why waiting on the 2nd upstream connection times out on Windows.
  GTEST_SKIP() << "Skipping on Windows";
#endif
  config_helper_.addConfigModifier(
      [&](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void {
        auto* early_data_policy = hcm.mutable_route_config()
                                      ->mutable_virtual_hosts(0)
                                      ->mutable_routes(0)
                                      ->mutable_route()
                                      ->mutable_early_data_policy();
        envoy::extensions::early_data::v3::DefaultEarlyDataPolicy config;
        early_data_policy->set_name("envoy.route.early_data_policy.default");
        std::ignore = early_data_policy->mutable_typed_config()->PackFrom(config);
      });
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  upstream_request_.reset();

  ASSERT_TRUE(fake_upstream_connection_->close());
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  fake_upstream_connection_.reset();
  test_server_->waitForCounter("cluster.cluster_0.upstream_cx_destroy", Eq(1));

  EXPECT_EQ(0u, test_server_->counter("cluster.cluster_0.upstream_cx_connect_with_0_rtt")->value());

  default_request_headers_.addCopy("second_request", "1");
  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  EXPECT_EQ(upstreamProtocol() == Http::CodecType::HTTP3 ? 1u : 0u,
            test_server_->counter("cluster.cluster_0.upstream_cx_connect_with_0_rtt")->value());
  EXPECT_EQ(0u, test_server_->counter("cluster.cluster_0.upstream_rq_0rtt")->value());
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response2->waitForEndStream());
}

// Tests that Envoy will automatically retry a GET request sent over early data if the upstream
// rejects it with TooEarly response.
TEST_P(MultiplexedUpstreamIntegrationTest, UpstreamEarlyDataRejected) {
#ifdef WIN32
  // TODO: debug why waiting on the 0-rtt upstream connection times out on Windows.
  GTEST_SKIP() << "Skipping on Windows";
#endif
  if (upstreamProtocol() != Http::CodecType::HTTP3) {
    return;
  }
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  upstream_request_.reset();

  ASSERT_TRUE(fake_upstream_connection_->close());
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  fake_upstream_connection_.reset();
  test_server_->waitForCounter("cluster.cluster_0.upstream_cx_destroy", Eq(1));

  EXPECT_EQ(0u, test_server_->counter("cluster.cluster_0.upstream_cx_connect_with_0_rtt")->value());

  default_request_headers_.addCopy("second_request", "1");
  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  EXPECT_EQ(1u, test_server_->counter("cluster.cluster_0.upstream_cx_connect_with_0_rtt")->value());
  EXPECT_EQ(1u, test_server_->counter("cluster.cluster_0.upstream_rq_0rtt")->value());
  EXPECT_EQ(0u, test_server_->counter("cluster.cluster_0.upstream_rq_retry")->value());

  // TooEarly response should be retried automatically.
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "425"}}, true);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response2->waitForEndStream());
  // The retry request shouldn't be sent as early data.
  EXPECT_EQ(1u, test_server_->counter("cluster.cluster_0.upstream_rq_0rtt")->value());
  EXPECT_EQ(1u, test_server_->counter("cluster.cluster_0.upstream_rq_retry")->value());
}

#ifdef ENVOY_ENABLE_QUIC
class QuicCustomTlsServerHandshaker : public quic::TlsServerHandshaker {
public:
  QuicCustomTlsServerHandshaker(quic::QuicSession* session,
                                const quic::QuicCryptoServerConfig* crypto_config,
                                bool fail_handshake)
      : quic::TlsServerHandshaker(session, crypto_config), fail_handshake_(fail_handshake) {}

protected:
  ssl_select_cert_result_t EarlySelectCertCallback(const SSL_CLIENT_HELLO* client_hello) override {
    if (fail_handshake_) {
      ENVOY_LOG_MISC(trace, "Override handshaker return value to error");
      return ssl_select_cert_error;
    }
    return quic::TlsServerHandshaker::EarlySelectCertCallback(client_hello);
  }

private:
  bool fail_handshake_;
};

class QuicFailHandshakeCryptoServerStreamFactory
    : public Quic::EnvoyQuicCryptoServerStreamFactoryInterface {
public:
  Envoy::ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return ProtobufTypes::MessagePtr{new Envoy::Protobuf::Struct()};
  }
  std::string name() const override { return "envoy.quic.crypto_stream.server.fail_handshake"; }

  std::unique_ptr<quic::QuicCryptoServerStreamBase> createEnvoyQuicCryptoServerStream(
      const quic::QuicCryptoServerConfig* crypto_config,
      quic::QuicCompressedCertsCache* /*compressed_certs_cache*/, quic::QuicSession* session,
      quic::QuicCryptoServerStreamBase::Helper* /*helper*/,
      Envoy::OptRef<const Envoy::Network::DownstreamTransportSocketFactory>
      /*transport_socket_factory*/,
      Envoy::Event::Dispatcher& /*dispatcher*/) override {
    ASSERT(session->connection()->version().transport_version > quic::QUIC_VERSION_46);
    return std::make_unique<QuicCustomTlsServerHandshaker>(session, crypto_config, fail_handshake_);
  }

  void setFailHandshake(bool fail_handshake) { fail_handshake_ = fail_handshake; }

private:
  bool fail_handshake_;
};

TEST_P(MultiplexedUpstreamIntegrationTest, UpstreamDisconnectDuringEarlyData) {
#ifdef WIN32
  // TODO: debug why waiting on the 0-rtt upstream connection times out on Windows.
  GTEST_SKIP() << "Skipping on Windows";
#endif
  if (upstreamProtocol() != Http::CodecType::HTTP3) {
    return;
  }

  // Register and config this factory to control upstream QUIC handshakes.
  QuicFailHandshakeCryptoServerStreamFactory crypto_stream_factory;
  Registry::InjectFactory<Quic::EnvoyQuicCryptoServerStreamFactoryInterface> registered_factory(
      crypto_stream_factory);
  crypto_stream_factory.setFailHandshake(false);

  envoy::config::listener::v3::QuicProtocolOptions options;
  auto* crypto_stream_config = options.mutable_crypto_stream_config();
  crypto_stream_config->set_name("envoy.quic.crypto_stream.server.fail_handshake");
  std::ignore = crypto_stream_config->mutable_typed_config()->PackFrom(Protobuf::Struct());
  mergeOptions(options);

  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  upstream_request_.reset();

  ASSERT_TRUE(fake_upstream_connection_->close());
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  fake_upstream_connection_.reset();
  test_server_->waitForCounter("cluster.cluster_0.upstream_cx_destroy", Eq(1));

  EXPECT_EQ(0u, test_server_->counter("cluster.cluster_0.upstream_cx_connect_with_0_rtt")->value());

  // Fail the following upstream connecting attempts.
  crypto_stream_factory.setFailHandshake(true);
  default_request_headers_.addCopy("second_request", "1");
  default_request_headers_.addCopy("x-envoy-retry-on", "connect-failure");
  default_request_headers_.addCopy("x-forwarded-for", "10.0.0.1");
  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  // This connection should have failed handshake.
  waitForNextUpstreamConnection(std::vector<uint64_t>{0}, TestUtility::DefaultTimeout,
                                fake_upstream_connection_);

  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_EQ("503", response2->headers().getStatusValue());
  EXPECT_EQ(2u, test_server_->counter("cluster.cluster_0.upstream_cx_connect_with_0_rtt")->value());
  EXPECT_LE(1u, test_server_->counter("cluster.cluster_0.upstream_rq_0rtt")->value());
  EXPECT_EQ(1u, test_server_->counter("cluster.cluster_0.upstream_rq_retry")->value());
}

#endif

TEST_P(MultiplexedUpstreamIntegrationTest, DownstreamDisconnectDuringEarlyData) {
#ifdef WIN32
  // TODO: debug why waiting on the 0-rtt upstream connection times out on Windows.
  GTEST_SKIP() << "Skipping on Windows";
#endif
  if (upstreamProtocol() != Http::CodecType::HTTP3) {
    return;
  }
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  upstream_request_.reset();

  ASSERT_TRUE(fake_upstream_connection_->close());
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  fake_upstream_connection_.reset();
  test_server_->waitForCounter("cluster.cluster_0.upstream_cx_destroy", Eq(1));

  EXPECT_EQ(0u, test_server_->counter("cluster.cluster_0.upstream_cx_connect_with_0_rtt")->value());

  {
    // Lock up fake upstream so that it won't process handshake.
    absl::MutexLock l(fake_upstreams_[0]->lock());
    auto response2 = codec_client_->makeHeaderOnlyRequest(
        Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                       {":path", "/test/long/url"},
                                       {":scheme", "http"},
                                       {":authority", "sni.lyft.com"},
                                       {"second-request", "1"}});
    // Even though the fake upstream is not responding, the 2 GET requests should still be forwarded
    // as early data.
    test_server_->waitForCounter("cluster.cluster_0.upstream_rq_total", Eq(2));
    EXPECT_EQ(1u,
              test_server_->counter("cluster.cluster_0.upstream_cx_connect_with_0_rtt")->value());
    EXPECT_LE(1u, test_server_->counter("cluster.cluster_0.upstream_rq_0rtt")->value());
    codec_client_->close();
    test_server_->waitForCounter("cluster.cluster_0.upstream_rq_tx_reset", Eq(1));
  }
  // Release the upstream lock and finish the handshake.
  waitForNextUpstreamConnection(std::vector<uint64_t>{0}, TestUtility::DefaultTimeout,
                                fake_upstream_connection_);
  ASSERT_TRUE(fake_upstream_connection_->close());
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
}

TEST_P(MultiplexedUpstreamIntegrationTest, ConnPoolQueuingNonSafeRequest) {
#ifdef WIN32
  // TODO: debug why waiting on the 0-rtt upstream connection times out on Windows.
  GTEST_SKIP() << "Skipping on Windows";
#endif
  if (upstreamProtocol() != Http::CodecType::HTTP3) {
    return;
  }
  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  upstream_request_.reset();

  ASSERT_TRUE(fake_upstream_connection_->close());
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  fake_upstream_connection_.reset();
  test_server_->waitForCounter("cluster.cluster_0.upstream_cx_destroy", Eq(1));

  EXPECT_EQ(0u, test_server_->counter("cluster.cluster_0.upstream_cx_connect_with_0_rtt")->value());

  IntegrationStreamDecoderPtr response2;
  IntegrationStreamDecoderPtr response3;
  IntegrationStreamDecoderPtr response4;
  {
    // Lock up fake upstream so that it won't process handshake.
    absl::MutexLock l(fake_upstreams_[0]->lock());
    response2 = codec_client_->makeHeaderOnlyRequest(
        Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                       {":path", "/test/long/url"},
                                       {":scheme", "http"},
                                       {":authority", "sni.lyft.com"},
                                       {"second-request", "1"}});

    response3 = codec_client_->makeHeaderOnlyRequest(
        Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                       {":path", "/test/long/url"},
                                       {":scheme", "http"},
                                       {":authority", "sni.lyft.com"},
                                       {"third-request", "1"}});
    response4 = codec_client_->makeHeaderOnlyRequest(
        Http::TestRequestHeaderMapImpl{{":method", "GET"},
                                       {":path", "/test/long/url"},
                                       {":scheme", "http"},
                                       {":authority", "sni.lyft.com"},
                                       {"forth-request", "1"}});
    // Even though the fake upstream is not responding, the 2 GET requests should still be forwarded
    // as early data.
    test_server_->waitForCounter("cluster.cluster_0.upstream_rq_total", Eq(3));
    EXPECT_EQ(1u,
              test_server_->counter("cluster.cluster_0.upstream_cx_connect_with_0_rtt")->value());
    EXPECT_LE(2u, test_server_->counter("cluster.cluster_0.upstream_rq_0rtt")->value());
  }
  // Release the upstream lock and finish the handshake.
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  FakeStreamPtr upstream_request3;
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request3));
  upstream_request3->encodeHeaders(default_response_headers_, true);
  FakeStreamPtr upstream_request4;
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request4));
  upstream_request4->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response2->waitForEndStream());
  ASSERT_TRUE(response3->waitForEndStream());
  ASSERT_TRUE(response4->waitForEndStream());
}

} // namespace Envoy
