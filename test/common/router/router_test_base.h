#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <string>

#include "source/common/http/context_impl.h"
#include "source/common/router/config_impl.h"
#include "source/common/router/context_impl.h"
#include "source/common/router/router.h"
#include "source/common/stream_info/uint32_accessor_impl.h"

#include "test/common/http/common.h"
#include "test/mocks/common.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/router/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/upstream/cluster_manager.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Router {

using ::testing::NiceMock;
using ::testing::Return;

class RouterTestFilter : public Filter {
public:
  using Filter::Filter;
  // Filter
  RetryStatePtr createRetryState(const RetryPolicy&, Http::RequestHeaderMap&,
                                 const Upstream::ClusterInfo&,
                                 Server::Configuration::CommonFactoryContext&, Event::Dispatcher&,
                                 Upstream::ResourcePriority) override {
    EXPECT_EQ(nullptr, retry_state_);
    retry_state_ = new NiceMock<MockRetryState>();
    if (reject_all_hosts_) {
      // Set up RetryState to always reject the host
      ON_CALL(*retry_state_, shouldSelectAnotherHost(_)).WillByDefault(Return(true));
    }
    if (retry_425_response_) {
      ON_CALL(*retry_state_, wouldRetryFromRetriableStatusCode(Http::Code::TooEarly))
          .WillByDefault(Return(true));
    }
    return RetryStatePtr{retry_state_};
  }

  const Network::Connection* downstreamConnection() const override {
    // Simulate the Http::AsyncClient-driven router path (ext_authz / ratelimit
    // side calls, mirror/shadow), which has no downstream connection.
    if (downstream_connection_is_null_) {
      return nullptr;
    }
    return &downstream_connection_;
  }

  NiceMock<Network::MockConnection> downstream_connection_;
  MockRetryState* retry_state_{};
  bool reject_all_hosts_ = false;
  bool retry_425_response_ = false;
  bool downstream_connection_is_null_ = false;
};

class RouterTestBase : public testing::Test {
public:
  RouterTestBase(bool start_child_span, bool suppress_envoy_headers,
                 bool suppress_grpc_request_failure_code_stats,
                 bool flush_upstream_log_on_upstream_stream,
                 Protobuf::RepeatedPtrField<std::string> strict_headers_to_check);

  void expectResponseTimerCreate();
  void expectPerTryTimerCreate();
  void expectPerTryIdleTimerCreate(std::chrono::milliseconds timeout);
  void expectMaxStreamDurationTimerCreate(std::chrono::milliseconds duration_msec);
  AssertionResult verifyHostUpstreamStats(uint64_t success, uint64_t error);
  void verifyAttemptCountInRequestBasic(bool set_include_attempt_count_in_request,
                                        std::optional<int> preset_count, int expected_count);
  void verifyAttemptCountInResponseBasic(bool set_include_attempt_count_in_response,
                                         std::optional<int> preset_count, int expected_count);

  // Helper functions for metadata test setup
  void setRouteMetadataMatchCriteria(const std::string& yaml_content);
  void setConnectionMetadata(const std::string& yaml_content);
  void setRequestMetadata(const std::map<std::string, std::string>& fields);
  void executeMetadataTest(
      std::function<void(const std::vector<Router::MetadataMatchCriterionConstSharedPtr>&)>
          validator);

  void sendRequest(bool end_stream = true);
  void enableRedirects(uint32_t max_internal_redirects = 1);
  void setNumPreviousRedirect(uint32_t num_previous_redirects);
  void setIncludeAttemptCountInRequest(bool include);
  void setIncludeAttemptCountInResponse(bool include);
  void setUpstreamMaxStreamDuration(uint32_t seconds);
  void enableHedgeOnPerTryTimeout();

  // The router reports LocalOriginRequestComplete when a response ends. Call this in tests that
  // set strict putResult expectations for other results.
  void allowRequestCompleteReport();
  void expectNewStreamWithImmediateEncoder(Http::RequestEncoder& encoder,
                                           Http::ResponseDecoder** decoder,
                                           Http::Protocol protocol);
  // Recreates filter under test after any values that affect its constructor were changed.
  void recreateFilter();

  Event::SimulatedTimeSystem test_time_;
  std::string upstream_zone_{"to_az"};
  envoy::config::core::v3::Locality upstream_locality_;
  envoy::config::core::v3::HttpProtocolOptions common_http_protocol_options_;
  NiceMock<Stats::MockIsolatedStatsStore> stats_store_;
  Stats::StatNamePool pool_;
  NiceMock<Server::Configuration::MockServerFactoryContext> factory_context_;
  NiceMock<Upstream::MockClusterManager>& cm_{factory_context_.cluster_manager_};
  NiceMock<Runtime::MockLoader>& runtime_{factory_context_.runtime_loader_};
  NiceMock<Random::MockRandomGenerator>& random_{factory_context_.api_.random_};
  Envoy::ConnectionPool::MockCancellable cancellable_;
  Http::ContextImpl http_context_;
  Router::ContextImpl router_context_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks_;
  MockShadowWriter* shadow_writer_;
  FilterConfigSharedPtr config_;
  std::unique_ptr<RouterTestFilter> router_;
  Event::MockTimer* response_timeout_{};
  Event::MockTimer* per_try_timeout_{};
  Event::MockTimer* per_try_idle_timeout_{};
  Event::MockTimer* max_stream_duration_timer_{};
  Network::Address::InstanceConstSharedPtr host_address_{
      *Network::Utility::resolveUrl("tcp://10.0.0.5:9211")};
  NiceMock<Http::MockRequestEncoder> original_encoder_;
  NiceMock<Http::MockRequestEncoder> second_encoder_;
  NiceMock<Network::MockConnection> connection_;
  Http::ResponseDecoder* response_decoder_ = nullptr;
  Http::TestRequestHeaderMapImpl default_request_headers_;
  Http::ResponseHeaderMapPtr redirect_headers_{
      new Http::TestResponseHeaderMapImpl{{":status", "302"}, {"location", "http://www.foo.com"}}};
  NiceMock<Tracing::MockSpan> span_;
  NiceMock<StreamInfo::MockStreamInfo> upstream_stream_info_;
  std::string redirect_records_data_ = "some data";
  MetadataMatchCriteriaImplConstPtr route_criteria_;
  // Route-level stats context wired into callbacks_.route_->route_entry_.routeStatsContext().
  std::unique_ptr<RouteStatNames> route_stat_names_;
  std::unique_ptr<RouteStatsContextImpl> route_stats_context_impl_;
};

} // namespace Router
} // namespace Envoy
