#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/overload/v3/overload.pb.h"

#include "test/integration/http_integration.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace {

class AdaptiveWorkerCapacityIntegrationTest
    : public testing::TestWithParam<Network::Address::IpVersion>,
      public HttpIntegrationTest {
public:
  AdaptiveWorkerCapacityIntegrationTest()
      : HttpIntegrationTest(Http::CodecClient::Type::HTTP1, GetParam()) {
    autonomous_upstream_ = true;
  }

  void initializeWithMonitor(uint32_t concurrency = 1) {
    concurrency_ = concurrency;
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      bootstrap.mutable_stats_flush_interval()->set_nanos(50000000);
      *bootstrap.mutable_overload_manager() =
          TestUtility::parseYaml<envoy::config::overload::v3::OverloadManager>(R"EOF(
        refresh_interval:
          seconds: 0
          nanos: 10000000
        resource_monitors:
          - name: "envoy.resource_monitors.adaptive_worker_capacity"
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.resource_monitors.adaptive_worker_capacity.v3.AdaptiveWorkerCapacityConfig
              bucket_size: 10000s
              refill_rate_adaptation_time: 1s
              target_worker_utilization: 0.85
              min_bucket_utilization_for_rate_increase: 0.80
        loadshed_points:
          - name: "envoy.load_shed_points.http_connection_manager_decode_headers"
            triggers:
              - name: "envoy.resource_monitors.adaptive_worker_capacity"
                threshold:
                  value: 1.0
      )EOF");
    });
    HttpIntegrationTest::initialize();
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, AdaptiveWorkerCapacityIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(AdaptiveWorkerCapacityIntegrationTest, ServesRequestsAndRunsOverloadRefresh) {
  initializeWithMonitor(/*concurrency=*/2);

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  for (int i = 0; i < 5; ++i) {
    auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_TRUE(response->complete());
    EXPECT_EQ("200", response->headers().getStatusValue());
  }

  // Ensure all request-handling work has completed, flush any pre-request TLS histogram samples
  // into the parent store, then wait for a full post-request overload refresh cycle and worker
  // FIFO updateRefillRate() execution before asserting stats and tearing down.
  test_server_->waitForWorkerThreads();
  const auto delay_histogram = test_server_->histogram("overload.refresh_interval_delay");
  const uint64_t initial_samples =
      delay_histogram != nullptr
          ? TestUtility::readSampleCount(test_server_->server().dispatcher(), *delay_histogram)
          : 0;
  test_server_->waitForNumHistogramSamplesGe("overload.refresh_interval_delay",
                                             initial_samples + 1);
  const auto flushed_histogram = test_server_->histogram("overload.refresh_interval_delay");
  ASSERT_NE(flushed_histogram, nullptr);
  const uint64_t flushed_baseline =
      TestUtility::readSampleCount(test_server_->server().dispatcher(), *flushed_histogram);
  test_server_->waitForNumHistogramSamplesGe("overload.refresh_interval_delay",
                                             flushed_baseline + 1);
  test_server_->waitForWorkerThreads();

  EXPECT_EQ(
      0, test_server_
             ->counter("overload.envoy.resource_monitors.adaptive_worker_capacity.failed_updates")
             ->value());
  EXPECT_EQ(0, test_server_
                   ->counter("overload.envoy.load_shed_points.http_connection_manager_decode_"
                             "headers.shed_load_count")
                   ->value());
}

} // namespace
} // namespace Envoy
