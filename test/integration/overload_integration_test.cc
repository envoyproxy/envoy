#include <unordered_map>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/overload/v3/overload.pb.h"

#include "source/common/protobuf/utility.h"

#include "test/config/utility.h"
#include "test/integration/base_overload_integration_test.h"
#include "test/integration/downstream_connection_tracker.h"
#include "test/integration/filters/block_filter.pb.h"
#include "test/integration/http_protocol_integration.h"
#include "test/integration/ssl_utility.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/test_runtime.h"
#ifdef ENVOY_ENABLE_QUIC
#include "test/extensions/quic/proof_source/pending_proof_source.pb.h"
#endif

#include "absl/strings/str_cat.h"

using testing::Eq;
using testing::Ge;

namespace Envoy {

using testing::HasSubstr;

namespace {
constexpr absl::string_view ProbeHeaderExemption = R"EOF(
  matcher_list:
    matchers:
    - predicate:
        single_predicate:
          input:
            name: envoy.matching.inputs.request_headers
            typed_config:
              "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
              header_name: x-health-probe
          value_match:
            exact: "true"
      on_match:
        action:
          name: bypass_overload
          typed_config:
            "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.BypassOverload
)EOF";
} // namespace

class OverloadIntegrationTest : public BaseOverloadIntegrationTest,
                                public HttpProtocolIntegrationTest {
protected:
  void initializeOverloadManager(const envoy::config::overload::v3::OverloadAction& overload_action,
                                 std::optional<bool> append_local_overload_header = std::nullopt,
                                 absl::string_view exemption = "") {
    setupOverloadManagerConfig(overload_action);
    if (!exemption.empty()) {
      config_helper_.addConfigModifier(
          [exemption = std::string(exemption)](
              envoy::extensions::filters::network::http_connection_manager::v3::
                  HttpConnectionManager& hcm) {
            TestUtility::loadFromYaml(exemption, *hcm.mutable_overload_exemption_matcher());
          });
    }
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      *bootstrap.mutable_overload_manager() = this->overload_manager_config_;
    });

    if (append_local_overload_header.has_value() && append_local_overload_header.value()) {
      config_helper_.addConfigModifier(
          [=](envoy::extensions::filters::network::http_connection_manager::v3::
                  HttpConnectionManager& cm) -> void { cm.set_append_local_overload(true); });
    }

    initialize();
    updateResource(0);
  }

  void initializeWithBypassOverloadManager(
      const envoy::config::overload::v3::OverloadAction& overload_action) {
    setupOverloadManagerConfig(overload_action);
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      *bootstrap.mutable_overload_manager() = this->overload_manager_config_;
    });
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
      listener->set_bypass_overload_manager(true);
      auto* new_listener = bootstrap.mutable_static_resources()->add_listeners();
      new_listener->CopyFrom(*listener);
      new_listener->set_name("http_2");
      new_listener->set_bypass_overload_manager(false);
    });
    initialize();
    updateResource(0);
  }
};

INSTANTIATE_TEST_SUITE_P(Protocols, OverloadIntegrationTest,
                         testing::ValuesIn(HttpProtocolIntegrationTest::getProtocolTestParams(
                             {Http::CodecClient::Type::HTTP1, Http::CodecClient::Type::HTTP2,
                              Http::CodecClient::Type::HTTP3},
                             {FakeHttpConnection::Type::HTTP1, FakeHttpConnection::Type::HTTP2})),
                         HttpProtocolIntegrationTest::protocolTestParamsToString);

TEST_P(OverloadIntegrationTest, CloseStreamsWhenOverloaded) {
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::OverloadAction>(R"EOF(
      name: "envoy.overload_actions.stop_accepting_requests"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.9
    )EOF"));

  // Put envoy in overloaded state and check that it drops new requests.
  // Test both header-only and header+body requests since the code paths are slightly different.
  updateResource(0.9);
  test_server_->waitForGauge("overload.envoy.overload_actions.stop_accepting_requests.active",
                             Eq(1));

  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":path", "/test/long/url"},
                                                 {":scheme", "http"},
                                                 {":authority", "sni.lyft.com"}};
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response = codec_client_->makeRequestWithBody(request_headers, 10);
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("503", response->headers().getStatusValue());
  // Verify that no local overload header is added by default
  EXPECT_EQ(true, response->headers().get(Http::Headers::get().EnvoyLocalOverloaded).empty());
  EXPECT_EQ("envoy overloaded", response->body());
  codec_client_->close();

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  response = codec_client_->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("503", response->headers().getStatusValue());
  EXPECT_EQ(true, response->headers().get(Http::Headers::get().EnvoyLocalOverloaded).empty());
  EXPECT_EQ("envoy overloaded", response->body());
  codec_client_->close();

  // Deactivate overload state and check that new requests are accepted.
  updateResource(0.8);
  test_server_->waitForGauge("overload.envoy.overload_actions.stop_accepting_requests.active",
                             Eq(0));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  response = sendRequestAndWaitForResponse(request_headers, 0, default_response_headers_, 0);

  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(0U, upstream_request_->bodyLength());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(0U, response->body().size());
}

TEST_P(OverloadIntegrationTest, HttpRequestExemption) {
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::OverloadAction>(R"EOF(
      name: envoy.overload_actions.stop_accepting_requests
      triggers:
      - name: envoy.resource_monitors.testonly.fake_resource_monitor
        threshold:
          value: 0.9
    )EOF"),
      std::nullopt, ProbeHeaderExemption);
  updateResource(1);
  test_server_->waitForGauge("overload.envoy.overload_actions.stop_accepting_requests.active",
                             Eq(1));

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl headers(default_request_headers_);
  headers.addCopy("x-health-probe", "true");
  auto response = sendRequestAndWaitForResponse(headers, 0, default_response_headers_, 0);
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(0, test_server_->counter("http.config_test.downstream_rq_overload_close")->value());
  // Ordinary requests on the same HCM still receive an overload rejection.
  auto rejected = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(rejected->waitForEndStream());
  EXPECT_EQ("503", rejected->headers().getStatusValue());
  EXPECT_EQ(1, test_server_->counter("http.config_test.downstream_rq_overload_close")->value());
  codec_client_->close();
}

TEST_P(OverloadIntegrationTest, AppendLocalOverloadHeader) {
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::OverloadAction>(R"EOF(
      name: "envoy.overload_actions.stop_accepting_requests"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.9
    )EOF"),
      true);

  // Put envoy in overloaded state and check that it drops new requests and the local overload is
  // correctly added. Test both header-only and header+body requests since the code paths are
  // slightly different.
  updateResource(0.9);
  test_server_->waitForGauge("overload.envoy.overload_actions.stop_accepting_requests.active",
                             Eq(1));

  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":path", "/test/long/url"},
                                                 {":scheme", "http"},
                                                 {":authority", "sni.lyft.com"}};
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response = codec_client_->makeRequestWithBody(request_headers, 10);
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("503", response->headers().getStatusValue());
  EXPECT_EQ(Http::Headers::get().EnvoyOverloadedValues.True,
            response->headers()
                .get(Http::Headers::get().EnvoyLocalOverloaded)[0]
                ->value()
                .getStringView());
  EXPECT_EQ("envoy overloaded", response->body());
  codec_client_->close();

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  response = codec_client_->makeHeaderOnlyRequest(request_headers);
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("503", response->headers().getStatusValue());
  EXPECT_EQ(Http::Headers::get().EnvoyOverloadedValues.True,
            response->headers()
                .get(Http::Headers::get().EnvoyLocalOverloaded)[0]
                ->value()
                .getStringView());
  EXPECT_EQ("envoy overloaded", response->body());
  codec_client_->close();
}

TEST_P(OverloadIntegrationTest, DisableKeepaliveWhenOverloaded) {
  if (downstreamProtocol() != Http::CodecType::HTTP1) {
    return; // only relevant for downstream HTTP1.x connections
  }

  // Keepalive behavior does not need the default five-second drain period.
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             cm) {
        *cm.mutable_drain_timeout() = ProtobufUtil::TimeUtil::MillisecondsToDuration(100);
      });

  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::OverloadAction>(R"EOF(
      name: "envoy.overload_actions.disable_http_keepalive"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.8
    )EOF"));

  // Put envoy in overloaded state and check that it disables keepalive
  updateResource(0.8);
  test_server_->waitForGauge("overload.envoy.overload_actions.disable_http_keepalive.active",
                             Eq(1));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":path", "/test/long/url"},
                                                 {":scheme", "http"},
                                                 {":authority", "sni.lyft.com"}};
  auto response = sendRequestAndWaitForResponse(request_headers, 1, default_response_headers_, 1);
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ("close", response->headers().getConnectionValue());

  // Deactivate overload state and check that keepalive is not disabled
  updateResource(0.7);
  test_server_->waitForGauge("overload.envoy.overload_actions.disable_http_keepalive.active",
                             Eq(0));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  response = sendRequestAndWaitForResponse(request_headers, 1, default_response_headers_, 1);

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(nullptr, response->headers().Connection());
}

TEST_P(OverloadIntegrationTest, StopAcceptingConnectionsWhenOverloaded) {
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::OverloadAction>(R"EOF(
      name: "envoy.overload_actions.stop_accepting_connections"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.95
    )EOF"));

  // Put envoy in overloaded state and check that it doesn't accept the new client connection.
  updateResource(0.95);
  test_server_->waitForGauge("overload.envoy.overload_actions.stop_accepting_connections.active",
                             Eq(1));
  IntegrationStreamDecoderPtr response;
  if (downstreamProtocol() == Http::CodecClient::Type::HTTP3) {
    // For HTTP/3, excess connections are force-rejected.
    codec_client_ = makeRawHttpConnection(makeClientConnection((lookupPort("http"))), std::nullopt);
    EXPECT_TRUE(codec_client_->disconnected());
  } else {
    // For HTTP/2 and below, excess connection won't be accepted, but will hang out
    // in a pending state and resume below.
    codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
    response = codec_client_->makeRequestWithBody(default_request_headers_, 10);
    EXPECT_FALSE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_,
                                                           std::chrono::milliseconds(1000)));
  }

  // Reduce load a little to allow the connection to be accepted.
  updateResource(0.9);
  test_server_->waitForGauge("overload.envoy.overload_actions.stop_accepting_connections.active",
                             Eq(0));
  if (downstreamProtocol() == Http::CodecClient::Type::HTTP3) {
    codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
    response = codec_client_->makeRequestWithBody(default_request_headers_, 10);
  }
  EXPECT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  EXPECT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForHeadersComplete());
  ASSERT_TRUE(upstream_request_->waitForData(*dispatcher_, 10));
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "202"}}, true);
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("202", response->headers().getStatusValue());
  codec_client_->close();
}

TEST_P(OverloadIntegrationTest, ListenerBypassWithNonMatchingExemption) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        TestUtility::loadFromYaml(std::string(ProbeHeaderExemption),
                                  *hcm.mutable_overload_exemption_matcher());
      });
  initializeWithBypassOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::OverloadAction>(R"EOF(
      name: envoy.overload_actions.stop_accepting_requests
      triggers:
      - name: envoy.resource_monitors.testonly.fake_resource_monitor
        threshold:
          value: 0.9
    )EOF"));
  updateResource(1);
  test_server_->waitForGauge("overload.envoy.overload_actions.stop_accepting_requests.active",
                             Eq(1));

  // No probe header: the HCM matcher does not match, but the listener bypass still applies.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  codec_client_->close();
}

TEST_P(OverloadIntegrationTest, BypassOverloadManagerTest) {
  initializeWithBypassOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::OverloadAction>(R"EOF(
      name: "envoy.overload_actions.stop_accepting_requests"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.9
    )EOF"));

  // Put envoy in overloaded state and validate that it doesn't drop new requests
  // because we chose to bypass the overload manager on this listener.
  updateResource(1);
  test_server_->waitForGauge("overload.envoy.overload_actions.stop_accepting_requests.active",
                             Eq(1));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response =
      sendRequestAndWaitForResponse(default_request_headers_, 0, default_response_headers_, 0);

  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_EQ(0U, upstream_request_->bodyLength());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(0U, response->body().size());
  codec_client_->close();

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http_2"))));
  response = codec_client_->makeRequestWithBody(default_request_headers_, 10);
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_TRUE(response->complete());
  EXPECT_EQ("503", response->headers().getStatusValue());
  // Verify that no local overload header is added by default
  EXPECT_EQ(true, response->headers().get(Http::Headers::get().EnvoyLocalOverloaded).empty());
  EXPECT_EQ("envoy overloaded", response->body());
  codec_client_->close();
}

TEST_P(OverloadIntegrationTest, MultipleResourceMonitorsOfSameTypeDifferentNames) {
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* overload_manager = bootstrap.mutable_overload_manager();
    overload_manager->mutable_refresh_interval()->set_seconds(0);
    overload_manager->mutable_refresh_interval()->set_nanos(1000000);

    auto* m1 = overload_manager->add_resource_monitors();
    m1->set_name("custom_monitor_alpha");
    m1->mutable_typed_config()->set_type_url("type.googleapis.com/test.common.config.DummyConfig");

    auto* m2 = overload_manager->add_resource_monitors();
    m2->set_name("custom_monitor_beta");
    m2->mutable_typed_config()->set_type_url("type.googleapis.com/test.common.config.DummyConfig");

    auto* action = overload_manager->add_actions();
    action->set_name("envoy.overload_actions.stop_accepting_requests");
    auto* trigger = action->add_triggers();
    trigger->set_name("custom_monitor_beta");
    trigger->mutable_threshold()->set_value(0.5);
  });

  initialize();

  ASSERT_GE(fake_resource_monitor_factory_.monitors().size(), 2);
  auto* monitor_alpha = fake_resource_monitor_factory_.monitors()[0];
  auto* monitor_beta = fake_resource_monitor_factory_.monitors()[1];

  // Set pressure on monitor_alpha to 0.9 and monitor_beta to 0.2.
  monitor_alpha->setResourcePressure(0.9);
  monitor_beta->setResourcePressure(0.2);

  test_server_->waitForGauge("overload.custom_monitor_alpha.pressure", Eq(90));
  test_server_->waitForGauge("overload.custom_monitor_beta.pressure", Eq(20));

  // Action stop_accepting_requests is bound to custom_monitor_beta (threshold
  // 0.5), so it should be inactive (0).
  test_server_->waitForGauge("overload.envoy.overload_actions.stop_accepting_requests.active",
                             Eq(0));

  // Now set monitor_beta pressure to 0.8 (> 0.5 threshold).
  monitor_beta->setResourcePressure(0.8);
  test_server_->waitForGauge("overload.custom_monitor_beta.pressure", Eq(80));

  // Action stop_accepting_requests should now become active (1).
  test_server_->waitForGauge("overload.envoy.overload_actions.stop_accepting_requests.active",
                             Eq(1));
}

// TODO: add another test for HTTP2
TEST_P(OverloadIntegrationTest, CloseIdleQuicConnectionsWhenOverloaded) {
  if (downstreamProtocol() != Http::CodecType::HTTP3) {
    return; // only relevant for HTTP/3
  }

  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::OverloadAction>(R"EOF(
      name: "envoy.overload_actions.close_idle_http_connections"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          scaled:
            scaling_threshold: 0.8
            saturation_threshold: 0.9
    )EOF"));

  // 1. Establish a QUIC connection
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  // Wait for the connection to be fully established.
  test_server_->waitForCounter("http.config_test.downstream_cx_http3_total", Ge(1));
  test_server_->waitForGauge("http.config_test.downstream_cx_http3_idle", Eq(1));

  // 2. Send a request and wait for the response to complete.
  Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                 {":path", "/test/long/url"},
                                                 {":scheme", "http"},
                                                 {":authority", "sni.lyft.com"}};
  auto response = sendRequestAndWaitForResponse(request_headers, 0, default_response_headers_, 0);
  EXPECT_TRUE(upstream_request_->complete());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  test_server_->waitForGauge("http.config_test.downstream_cx_http3_idle", Eq(1));

  // At this point, the EnvoyQuicServerSession should have added itself to the
  // EnvoyQuicDispatcher's idle list.

  // 2. Trigger the overload state
  updateResource(0.95); // Set pressure to 0.95, above the 0.9 saturation threshold
  test_server_->waitForGauge("overload.envoy.overload_actions.close_idle_http_connections.active",
                             Eq(1));

  // 3. Wait past the 10s saturated min_time_before_termination_allowed for the
  // worker's idle connection timer (which runs every 100ms) to close the idle
  // QUIC session. Pass dispatcher_ so the client's 25ms delayed-ACK timer can
  // fire and ACK the response FIN, closing the QUIC stream on the server and
  // adding the session back to the idle list.
  const std::string close_idle_counter_name =
      version_ == Network::Address::IpVersion::v4
          ? "listener.127.0.0.1_0.downstream_cx_overload_close_idle"
          : "listener.[__1]_0.downstream_cx_overload_close_idle";
  test_server_->waitForCounter(close_idle_counter_name, Eq(1),
                               std::chrono::milliseconds(15000) * TIMEOUT_FACTOR,
                               dispatcher_.get());

  // 4. Wait for the connection to be closed by the server.
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // Check that the close reason was correct (this stat is incremented in
  // EnvoyQuicDispatcher)
  test_server_->waitForCounter("http.config_test.downstream_cx_destroy", Ge(1));
  test_server_->waitForGauge("http.config_test.downstream_cx_http3_idle", Eq(0));

  codec_client_->close();

  // Deactivate overload state
  updateResource(0.7);
  test_server_->waitForGauge("overload.envoy.overload_actions.close_idle_http_connections.active",
                             Eq(0));
}

class Http2RawFrameOverloadIntegrationTest : public Event::TestUsingSimulatedTime,
                                             public BaseOverloadIntegrationTest,
                                             public Http2RawFrameIntegrationTest,
                                             public testing::Test {
public:
  Http2RawFrameOverloadIntegrationTest()
      : Http2RawFrameIntegrationTest(Envoy::Network::Address::IpVersion::v4) {
    setupHttp2ImplOverrides(Envoy::Http2Impl::Oghttp2);
  }

protected:
  void initializeOverloadManager(
      const envoy::config::overload::v3::ScaleTimersOverloadActionConfig& config) {
    envoy::config::overload::v3::OverloadAction overload_action =
        TestUtility::parseYaml<envoy::config::overload::v3::OverloadAction>(R"EOF(
      name: "envoy.overload_actions.reduce_timeouts"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          scaled:
            scaling_threshold: 0.5
            saturation_threshold: 0.9
    )EOF");
    std::ignore = overload_action.mutable_typed_config()->PackFrom(config);
    setupOverloadManagerConfig(overload_action);
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      *bootstrap.mutable_overload_manager() = this->overload_manager_config_;
    });
  }
};

class OverloadScaledTimerIntegrationTest : public Event::TestUsingSimulatedTime,
                                           public OverloadIntegrationTest {
protected:
  DownstreamConnectionTracker downstream_connections_{config_helper_, *dispatcher_};

  void initializeOverloadManager(
      const envoy::config::overload::v3::ScaleTimersOverloadActionConfig& config) {
    envoy::config::overload::v3::OverloadAction overload_action =
        TestUtility::parseYaml<envoy::config::overload::v3::OverloadAction>(R"EOF(
      name: "envoy.overload_actions.reduce_timeouts"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          scaled:
            scaling_threshold: 0.5
            saturation_threshold: 0.9
    )EOF");
    std::ignore = overload_action.mutable_typed_config()->PackFrom(config);
    if (downstreamProtocol() != Http::CodecType::HTTP1) {
      // These tests exercise scaled timeouts, not the subsequent GOAWAY drain and delayed close.
      // HTTP/1 keeps its drain period so the tests can send a final request before disconnecting.
      config_helper_.addConfigModifier(
          [](envoy::extensions::filters::network::http_connection_manager::v3::
                 HttpConnectionManager& cm) {
            cm.mutable_drain_timeout()->Clear();
            cm.mutable_delayed_close_timeout()->Clear();
          });
    }
    OverloadIntegrationTest::initializeOverloadManager(overload_action);
  }
};

INSTANTIATE_TEST_SUITE_P(Protocols, OverloadScaledTimerIntegrationTest,
                         testing::ValuesIn(HttpProtocolIntegrationTest::getProtocolTestParams()),
                         HttpProtocolIntegrationTest::protocolTestParamsToString);

TEST_P(OverloadScaledTimerIntegrationTest, CloseIdleHttpConnections) {
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::ScaleTimersOverloadActionConfig>(R"EOF(
      timer_scale_factors:
        - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
          min_timeout: 5s
    )EOF"));

  const Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                       {":path", "/test/long/url"},
                                                       {":scheme", "http"},
                                                       {":authority", "sni.lyft.com"}};

  // Create an HTTP connection and complete a request.
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response = codec_client_->makeRequestWithBody(request_headers, 10);
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForHeadersComplete());
  ASSERT_TRUE(upstream_request_->waitForData(*dispatcher_, 10));
  if (GetParam().downstream_protocol == Http::CodecType::HTTP2) {
    test_server_->waitForGauge("http.config_test.downstream_cx_http2_idle", Eq(0));
  } else if (GetParam().downstream_protocol == Http::CodecType::HTTP3) {
    test_server_->waitForGauge("http.config_test.downstream_cx_http3_idle", Eq(0));
  }
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response->waitForEndStream());

  // At this point, the connection should be idle but still open.
  ASSERT_TRUE(codec_client_->connected());
  if (GetParam().downstream_protocol == Http::CodecType::HTTP2) {
    test_server_->waitForGauge("http.config_test.downstream_cx_http2_idle", Eq(1));
  } else if (GetParam().downstream_protocol == Http::CodecType::HTTP3) {
    test_server_->waitForGauge("http.config_test.downstream_cx_http3_idle", Eq(1));
  }

  // Set the load so the timer is reduced but not to the minimum value.
  updateResource(0.8);
  test_server_->waitForGauge("overload.envoy.overload_actions.reduce_timeouts.scale_percent",
                             Ge(50));
  // Advancing past the minimum time shouldn't close the connection.
  timeSystem().advanceTimeWait(std::chrono::seconds(5));

  // Increase load so that the minimum time has now elapsed.
  updateResource(0.9);
  test_server_->waitForGauge("overload.envoy.overload_actions.reduce_timeouts.scale_percent",
                             Eq(100));

  // Wait for the proxy to notice and take action for the overload.
  test_server_->waitForCounter("http.config_test.downstream_cx_idle_timeout", Ge(1));
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  if (GetParam().downstream_protocol == Http::CodecType::HTTP1) {
    // For HTTP1, Envoy will start draining but will wait to close the
    // connection. If a new stream comes in, it will set the connection header
    // to "close" on the response and close the connection after.
    auto response = codec_client_->makeRequestWithBody(request_headers, 10);
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
    ASSERT_TRUE(upstream_request_->waitForHeadersComplete());
    ASSERT_TRUE(upstream_request_->waitForData(*dispatcher_, 10));
    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ(response->headers().getConnectionValue(), "close");
  } else {
    ASSERT_TRUE(codec_client_->waitForDisconnect());
    EXPECT_TRUE(codec_client_->sawGoAway());
    if (GetParam().downstream_protocol == Http::CodecType::HTTP2) {
      test_server_->waitForGauge("http.config_test.downstream_cx_http2_idle", Eq(0));
    } else if (GetParam().downstream_protocol == Http::CodecType::HTTP3) {
      test_server_->waitForGauge("http.config_test.downstream_cx_http3_idle", Eq(0));
    }
  }
  codec_client_->close();
}

TEST_P(OverloadScaledTimerIntegrationTest, MaxConnectionDuration) {
  config_helper_.addConfigModifier(
      [=](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              cm) -> void {
        cm.mutable_common_http_protocol_options()->mutable_max_connection_duration()->MergeFrom(
            ProtobufUtil::TimeUtil::SecondsToDuration(20));
      });

  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::ScaleTimersOverloadActionConfig>(R"EOF(
      timer_scale_factors:
        - timer: HTTP_DOWNSTREAM_CONNECTION_MAX
          min_timeout: 5s
    )EOF"));

  const Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                       {":path", "/test/long/url"},
                                                       {":scheme", "http"},
                                                       {":authority", "sni.lyft.com"}};

  // Create an HTTP connection and complete a request.
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response = codec_client_->makeRequestWithBody(request_headers, 10);
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForHeadersComplete());
  ASSERT_TRUE(upstream_request_->waitForData(*dispatcher_, 10));
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response->waitForEndStream());

  // At this point, the connection should be idle but still open.
  ASSERT_TRUE(codec_client_->connected());

  // Set the load so the timer is reduced but not to the minimum value.
  updateResource(0.8);
  test_server_->waitForGauge("overload.envoy.overload_actions.reduce_timeouts.scale_percent",
                             Ge(50));
  // Advancing past the minimum time shouldn't close the connection.
  timeSystem().advanceTimeWait(std::chrono::seconds(5));

  // Increase load so that the minimum time has now elapsed.
  updateResource(0.9);
  test_server_->waitForGauge("overload.envoy.overload_actions.reduce_timeouts.scale_percent",
                             Eq(100));

  // Wait for the proxy to notice and take action for the overload.
  test_server_->waitForCounter("http.config_test.downstream_cx_max_duration_reached", Ge(1));
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  if (GetParam().downstream_protocol == Http::CodecType::HTTP1) {
    // For HTTP1, Envoy will start draining but will wait to close the
    // connection. If a new stream comes in, it will set the connection header
    // to "close" on the response and close the connection after.
    auto response = codec_client_->makeRequestWithBody(request_headers, 10);
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
    ASSERT_TRUE(upstream_request_->waitForHeadersComplete());
    ASSERT_TRUE(upstream_request_->waitForData(*dispatcher_, 10));
    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ(response->headers().getConnectionValue(), "close");
  } else {
    ASSERT_TRUE(codec_client_->waitForDisconnect());
    EXPECT_TRUE(codec_client_->sawGoAway());
  }
  codec_client_->close();
}

TEST_P(OverloadScaledTimerIntegrationTest, Http1SafeMaxConnectionDuration) {
  config_helper_.addConfigModifier(
      [=](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              cm) -> void {
        cm.set_http1_safe_max_connection_duration(true);
        // Drain timeout is not used for max_connection_duration if
        // http1_safe_max_connection_duration is enabled.
        cm.mutable_drain_timeout()->CopyFrom(ProtobufUtil::TimeUtil::SecondsToDuration(0));
        // Close the connection only once the final response has been written. A delayed close
        // timer runs on simulated time and can fire before the response is written, so the
        // client would see the connection close instead of the response.
        cm.mutable_delayed_close_timeout()->CopyFrom(ProtobufUtil::TimeUtil::SecondsToDuration(0));
        cm.mutable_common_http_protocol_options()->mutable_max_connection_duration()->MergeFrom(
            ProtobufUtil::TimeUtil::SecondsToDuration(20));
      });

  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::ScaleTimersOverloadActionConfig>(R"EOF(
      timer_scale_factors:
        - timer: HTTP_DOWNSTREAM_CONNECTION_MAX
          min_timeout: 5s
    )EOF"));

  const Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                       {":path", "/test/long/url"},
                                                       {":scheme", "http"},
                                                       {":authority", "sni.lyft.com"}};

  // Create an HTTP connection and complete a request.
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response = codec_client_->makeRequestWithBody(request_headers, 10);
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForHeadersComplete());
  ASSERT_TRUE(upstream_request_->waitForData(*dispatcher_, 10));
  upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
  ASSERT_TRUE(response->waitForEndStream());

  // At this point, the connection should be idle but still open.
  ASSERT_TRUE(codec_client_->connected());

  // Set the load so the timer is reduced but not to the minimum value.
  updateResource(0.8);
  test_server_->waitForGauge("overload.envoy.overload_actions.reduce_timeouts.scale_percent",
                             Ge(50));
  // Advancing past the minimum time shouldn't close the connection.
  timeSystem().advanceTimeWait(std::chrono::seconds(5));

  // Increase load so that the minimum time has now elapsed.
  updateResource(0.9);
  test_server_->waitForGauge("overload.envoy.overload_actions.reduce_timeouts.scale_percent",
                             Eq(100));

  // Wait for the proxy to notice and take action for the overload.
  test_server_->waitForCounter("http.config_test.downstream_cx_max_duration_reached", Ge(1));
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  if (GetParam().downstream_protocol == Http::CodecType::HTTP1) {
    // There's no drain timer. We can even advance time again and the connection will still be
    // intact.
    timeSystem().advanceTimeWait(std::chrono::seconds(5));
    // For HTTP1, Envoy will start draining but will wait to close the
    // connection. If a new stream comes in, it will set the connection header
    // to "close" on the response and close the connection after.
    auto response = codec_client_->makeRequestWithBody(request_headers, 10);
    ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
    ASSERT_TRUE(upstream_request_->waitForHeadersComplete());
    ASSERT_TRUE(upstream_request_->waitForData(*dispatcher_, 10));
    upstream_request_->encodeHeaders(Http::TestResponseHeaderMapImpl{{":status", "200"}}, true);
    ASSERT_TRUE(response->waitForEndStream());
    EXPECT_EQ(response->headers().getConnectionValue(), "close");
  } else {
    ASSERT_TRUE(codec_client_->waitForDisconnect());
    EXPECT_TRUE(codec_client_->sawGoAway());
  }
  codec_client_->close();
}

TEST_P(OverloadScaledTimerIntegrationTest, HTTP3CloseIdleHttpConnectionsDuringHandshake) {
  if (downstreamProtocol() != Http::CodecClient::Type::HTTP3) {
    return;
  }
  TestScopedRuntime scoped_runtime;

#ifdef ENVOY_ENABLE_QUIC
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* proof_source_config = bootstrap.mutable_static_resources()
                                    ->mutable_listeners(0)
                                    ->mutable_udp_listener_config()
                                    ->mutable_quic_options()
                                    ->mutable_proof_source_config();
    proof_source_config->set_name("envoy.quic.proof_source.pending_signing");
    test::extensions::quic::proof_source::PendingProofSourceConfig config;
    std::ignore = proof_source_config->mutable_typed_config()->PackFrom(config);
  });
#else
  FAIL() << "This test is not expected to run with quic disabled.";
#endif

  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::ScaleTimersOverloadActionConfig>(R"EOF(
      timer_scale_factors:
        - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
          min_timeout: 3s
    )EOF"));

  // Set the load so the timer is reduced but not to the minimum value.
  updateResource(0.8);
  test_server_->waitForGauge("overload.envoy.overload_actions.reduce_timeouts.scale_percent",
                             Ge(50));
  // Create an HTTP connection without finishing the handshake.
  codec_client_ =
      makeRawHttpConnection(makeClientConnection((lookupPort("http"))), std::nullopt, std::nullopt,
                            /*wait_till_connected=*/false);
  EXPECT_FALSE(codec_client_->connected());
  ASSERT_TRUE(downstream_connections_.waitForConnection(1));

  // Advancing past the minimum time shouldn't close the connection.
  timeSystem().advanceTimeWait(std::chrono::seconds(3));
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_FALSE(codec_client_->connected());
  EXPECT_FALSE(codec_client_->disconnected());

  // Increase load more so that the timer is reduced to the minimum.
  updateResource(0.9);
  test_server_->waitForGauge("overload.envoy.overload_actions.reduce_timeouts.scale_percent",
                             Eq(100));

  // Create another HTTP connection without finishing handshake.
  IntegrationCodecClientPtr codec_client2 =
      makeRawHttpConnection(makeClientConnection((lookupPort("http"))), std::nullopt, std::nullopt,
                            /*wait_till_connected=*/false);
  EXPECT_FALSE(codec_client2->connected());
  ASSERT_TRUE(downstream_connections_.waitForConnection(2));
  // Advancing past the minimum time and wait for the proxy to notice and close both connections.
  timeSystem().advanceTimeWait(std::chrono::seconds(3));
  test_server_->waitForCounter("http.config_test.downstream_cx_idle_timeout", Ge(2));
  ASSERT_TRUE(codec_client_->waitForDisconnect());
  EXPECT_FALSE(codec_client_->sawGoAway());
  EXPECT_FALSE(codec_client2->connected());
  ASSERT_TRUE(codec_client2->waitForDisconnect());
  EXPECT_FALSE(codec_client2->sawGoAway());
}

TEST_P(OverloadScaledTimerIntegrationTest, HTTP3CloseMaxDurationHttpConnectionsDuringHandshake) {
  if (downstreamProtocol() != Http::CodecClient::Type::HTTP3) {
    return;
  }
  TestScopedRuntime scoped_runtime;

  config_helper_.addConfigModifier(
      [=](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              cm) -> void {
        cm.mutable_common_http_protocol_options()->mutable_max_connection_duration()->MergeFrom(
            ProtobufUtil::TimeUtil::SecondsToDuration(20));
      });

#ifdef ENVOY_ENABLE_QUIC
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* proof_source_config = bootstrap.mutable_static_resources()
                                    ->mutable_listeners(0)
                                    ->mutable_udp_listener_config()
                                    ->mutable_quic_options()
                                    ->mutable_proof_source_config();
    proof_source_config->set_name("envoy.quic.proof_source.pending_signing");
    test::extensions::quic::proof_source::PendingProofSourceConfig config;
    std::ignore = proof_source_config->mutable_typed_config()->PackFrom(config);
  });
#else
  FAIL() << "This test is not expected to run with quic disabled.";
#endif

  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::ScaleTimersOverloadActionConfig>(R"EOF(
      timer_scale_factors:
        - timer: HTTP_DOWNSTREAM_CONNECTION_MAX
          min_timeout: 3s
    )EOF"));

  // Set the load so the timer is reduced but not to the minimum value.
  updateResource(0.8);
  test_server_->waitForGauge("overload.envoy.overload_actions.reduce_timeouts.scale_percent",
                             Ge(50));
  // Create an HTTP connection without finishing the handshake.
  codec_client_ =
      makeRawHttpConnection(makeClientConnection((lookupPort("http"))), std::nullopt, std::nullopt,
                            /*wait_till_connected=*/false);
  EXPECT_FALSE(codec_client_->connected());
  ASSERT_TRUE(downstream_connections_.waitForConnection(1));

  // Advancing past the minimum time shouldn't close the connection.
  timeSystem().advanceTimeWait(std::chrono::seconds(3));
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_FALSE(codec_client_->connected());
  EXPECT_FALSE(codec_client_->disconnected());

  // Increase load more so that the timer is reduced to the minimum.
  updateResource(0.9);
  test_server_->waitForGauge("overload.envoy.overload_actions.reduce_timeouts.scale_percent",
                             Eq(100));

  // Create another HTTP connection without finishing handshake.
  IntegrationCodecClientPtr codec_client2 =
      makeRawHttpConnection(makeClientConnection((lookupPort("http"))), std::nullopt, std::nullopt,
                            /*wait_till_connected=*/false);
  EXPECT_FALSE(codec_client2->connected());
  ASSERT_TRUE(downstream_connections_.waitForConnection(2));
  // Advancing past the minimum time and wait for the proxy to notice and close both connections.
  timeSystem().advanceTimeWait(std::chrono::seconds(3));
  test_server_->waitForCounter("http.config_test.downstream_cx_max_duration_reached", Ge(2));
  ASSERT_TRUE(codec_client_->waitForDisconnect());
  EXPECT_FALSE(codec_client_->sawGoAway());
  EXPECT_FALSE(codec_client2->connected());
  ASSERT_TRUE(codec_client2->waitForDisconnect());
  EXPECT_FALSE(codec_client2->sawGoAway());
}

TEST_P(OverloadScaledTimerIntegrationTest, CloseIdleHttpStream) {
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::ScaleTimersOverloadActionConfig>(R"EOF(
      timer_scale_factors:
        - timer: HTTP_DOWNSTREAM_STREAM_IDLE
          min_timeout: 5s
    )EOF"));

  const Http::TestRequestHeaderMapImpl request_headers{{":method", "GET"},
                                                       {":path", "/test/long/url"},
                                                       {":scheme", "http"},
                                                       {":authority", "sni.lyft.com"}};

  // Create an HTTP connection and start a request.
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response = codec_client_->makeRequestWithBody(request_headers, 10);
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForHeadersComplete());
  // At this point, Envoy is waiting for the upstream to respond, but that won't
  // happen before it hits the stream timeout.

  // Set the load so the timer is reduced but not to the minimum value.
  updateResource(0.8);
  test_server_->waitForGauge("overload.envoy.overload_actions.reduce_timeouts.scale_percent",
                             Ge(50));
  // Advancing past the minimum time shouldn't end the stream.
  timeSystem().advanceTimeWait(std::chrono::seconds(5));

  // Increase load so that the minimum time has now elapsed.
  updateResource(0.9);
  test_server_->waitForGauge("overload.envoy.overload_actions.reduce_timeouts.scale_percent",
                             Eq(100));

  // Wait for the proxy to notice and take action for the overload.
  test_server_->waitForCounter("http.config_test.downstream_rq_idle_timeout", Ge(1));
  ASSERT_TRUE(response->waitForEndStream());

  EXPECT_EQ(response->headers().getStatusValue(), "504");
  EXPECT_THAT(response->body(), HasSubstr("stream timeout"));
}

TEST_F(Http2RawFrameOverloadIntegrationTest, FlushTimeoutWhenDownstreamBlocked) {
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::ScaleTimersOverloadActionConfig>(R"EOF(
      timer_scale_factors:
        - timer: HTTP_DOWNSTREAM_STREAM_FLUSH
          min_timeout: 1s
    )EOF"));

  // Create a downstream connection with an initial stream window size of 1 rather than the default
  // 65535.
  beginSession(Http2Frame::makeSettingsFrame(
      Http2Frame::SettingsFlags::None,
      {{static_cast<uint16_t>(Http2Frame::Setting::InitialWindowSize), 1}}));

  // Simulate increased load so the timer is reduced to the minimum value.
  updateResource(0.9);
  test_server_->waitForGauge("overload.envoy.overload_actions.reduce_timeouts.scale_percent",
                             Eq(100));

  // Send a headers-only request.
  sendFrame(Http2Frame::makeRequest(1, /*host=*/"sni.lyft.com", /*path=*/"/test/long/url"));

  // Respond from upstream with more data than the downstream window will allow.
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, false);
  upstream_request_->encodeData(2, true);

  // Read the response headers.
  Http2Frame response_headers = readFrame();
  EXPECT_EQ(response_headers.streamId(), 1);
  EXPECT_EQ(response_headers.type(), Http2Frame::Type::Headers);

  // Downstream receive window is 1, so the Envoy will encode 1 byte and buffer 1 byte.
  Http2Frame response_data = readFrame();
  EXPECT_EQ(response_data.streamId(), 1);
  EXPECT_EQ(response_data.type(), Http2Frame::Type::Data);
  EXPECT_EQ(response_data.payloadSize(), 1);

  // The client DOES NOT send a window update, so eventually Envoy's flush timer will fire...
  timeSystem().advanceTimeWait(std::chrono::seconds(2));
  test_server_->waitForCounter("http2.tx_flush_timeout", Ge(1));

  // ... Which will cause the stream to be reset.
  Http2Frame reset_frame = readFrame();
  EXPECT_EQ(reset_frame.streamId(), 1);
  EXPECT_EQ(reset_frame.type(), Http2Frame::Type::RstStream);

  tcp_client_->close();
  test_server_->waitForGauge("http.config_test.downstream_rq_active", Eq(0));
}

TEST_P(OverloadScaledTimerIntegrationTest, TlsHandshakeTimeout) {
  if (downstreamProtocol() == Http::CodecClient::Type::HTTP3 ||
      upstreamProtocol() == Http::CodecClient::Type::HTTP3) {
    // TODO(#26236): Fix this test for H3.
    return;
  }
  // Set up the Envoy to expect a TLS connection, with a 20 second timeout that can scale down to 5
  // seconds.
  config_helper_.addSslConfig();
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    auto* filter_chain =
        bootstrap.mutable_static_resources()->mutable_listeners(0)->mutable_filter_chains(0);
    auto* connect_timeout = filter_chain->mutable_transport_socket_connect_timeout();
    connect_timeout->set_seconds(20);
    connect_timeout->set_nanos(0);
  });
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::ScaleTimersOverloadActionConfig>(R"EOF(
      timer_scale_factors:
        - timer: TRANSPORT_SOCKET_CONNECT
          min_timeout: 5s
    )EOF"));

  // Set up a delinquent transport socket that causes the dispatcher to exit on every read & write
  // instead of actually doing anything useful.
  auto bad_transport_socket = std::make_unique<NiceMock<Network::MockTransportSocket>>();
  Network::TransportSocketCallbacks* transport_callbacks;
  EXPECT_CALL(*bad_transport_socket, setTransportSocketCallbacks)
      .WillOnce(SaveArgAddress(&transport_callbacks));
  ON_CALL(*bad_transport_socket, doRead).WillByDefault([&] {
    Buffer::OwnedImpl buffer;
    transport_callbacks->connection().dispatcher().exit();
    // Read some amount of data; what's more important is whether the socket was remote-closed. That
    // needs to be propagated to the socket.
    return Network::IoResult{transport_callbacks->ioHandle().read(buffer, 2 * 1024).return_value_ ==
                                     0
                                 ? Network::PostIoAction::Close
                                 : Network::PostIoAction::KeepOpen,
                             0, false};
  });
  ON_CALL(*bad_transport_socket, doWrite).WillByDefault([&] {
    transport_callbacks->connection().dispatcher().exit();
    return Network::IoResult{Network::PostIoAction::KeepOpen, 0, false};
  });

  ConnectionStatusCallbacks connect_callbacks;
  Network::Address::InstanceConstSharedPtr address =
      Ssl::getSslAddress(version_, lookupPort("http"));
  auto bad_ssl_client =
      dispatcher_->createClientConnection(address, Network::Address::InstanceConstSharedPtr(),
                                          std::move(bad_transport_socket), nullptr, nullptr);
  bad_ssl_client->addConnectionCallbacks(connect_callbacks);
  bad_ssl_client->enableHalfClose(true);
  bad_ssl_client->connect();

  // Run the dispatcher until it exits due to a read/write.
  dispatcher_->run(Event::Dispatcher::RunType::RunUntilExit);

  // At this point, the connection should be idle but the SSL handshake isn't done.
  EXPECT_FALSE(connect_callbacks.connected());
  ASSERT_TRUE(downstream_connections_.waitForConnection());

  // Set the load so the timer is reduced but not to the minimum value.
  updateResource(0.8);
  test_server_->waitForGauge("overload.envoy.overload_actions.reduce_timeouts.scale_percent",
                             Ge(50));

  // Advancing past the minimum time shouldn't close the connection, but it shouldn't complete it
  // either.
  timeSystem().advanceTimeWait(std::chrono::seconds(5));
  EXPECT_FALSE(connect_callbacks.connected());

  // At this point, Envoy has been waiting for the (bad) client to finish the TLS handshake for 5
  // seconds. Increase the load so that the minimum time has now elapsed. This should cause Envoy to
  // close the connection on its end.
  updateResource(0.9);
  test_server_->waitForGauge("overload.envoy.overload_actions.reduce_timeouts.scale_percent",
                             Eq(100));

  // The bad client will continue attempting to read, eventually noticing the remote close and
  // closing the connection.
  ASSERT_TRUE(IntegrationUtil::runDispatcherUntil(
      *dispatcher_, [&connect_callbacks] { return connect_callbacks.closed(); },
      "TLS peer disconnect after handshake timeout"));

  // The transport-level connection was never completed, and the connection was closed.
  EXPECT_FALSE(connect_callbacks.connected());
  EXPECT_TRUE(connect_callbacks.closed());
}

class MultipleReduceTimeoutsActionsIntegrationTest : public Event::TestUsingSimulatedTime,
                                                     public OverloadIntegrationTest {
protected:
  MultipleReduceTimeoutsActionsIntegrationTest() {
    second_factory_ = std::make_unique<FakeResourceMonitorFactory2>();
    inject_second_factory_ =
        std::make_unique<Registry::InjectFactory<Server::Configuration::ResourceMonitorFactory>>(
            *second_factory_);
  }

  void updateSecondResource(double pressure) {
    auto* monitor = second_factory_->monitor();
    ASSERT(monitor != nullptr);
    monitor->setResourcePressure(pressure);
  }

  void initializeOverloadManager() {
    overload_manager_config_ = TestUtility::parseYaml<envoy::config::overload::v3::OverloadManager>(
        R"EOF(
        refresh_interval:
          seconds: 0
          nanos: 1000000
        resource_monitors:
          - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
            typed_config:
              "@type": type.googleapis.com/test.common.config.DummyConfig
          - name: "envoy.resource_monitors.testonly.fake_resource_monitor2"
            typed_config:
              "@type": type.googleapis.com/google.protobuf.Timestamp
        actions:
          - name: "envoy.overload_actions.reduce_timeouts"
            triggers:
              - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
                scaled:
                  scaling_threshold: 0.5
                  saturation_threshold: 0.9
            typed_config:
              "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
              timer_scale_factors:
                - timer: HTTP_DOWNSTREAM_CONNECTION_MAX
                  min_timeout: 3s
          - name: "connection_idle_timeouts"
            triggers:
              - name: "envoy.resource_monitors.testonly.fake_resource_monitor2"
                scaled:
                  scaling_threshold: 0.5
                  saturation_threshold: 0.9
            typed_config:
              "@type": type.googleapis.com/envoy.config.overload.v3.ScaleTimersOverloadActionConfig
              timer_scale_factors:
                - timer: HTTP_DOWNSTREAM_CONNECTION_IDLE
                  min_timeout: 5s
      )EOF");
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      *bootstrap.mutable_overload_manager() = this->overload_manager_config_;
    });
    config_helper_.addConfigModifier(
        [=](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
                cm) -> void {
          auto* options = cm.mutable_common_http_protocol_options();
          options->mutable_idle_timeout()->MergeFrom(ProtobufUtil::TimeUtil::SecondsToDuration(20));
          options->mutable_max_connection_duration()->MergeFrom(
              ProtobufUtil::TimeUtil::SecondsToDuration(20));
        });
    initialize();
    updateResource(0);
    updateSecondResource(0);
  }

private:
  class FakeResourceMonitorFactory2;
  class FakeResourceMonitor2 : public Server::ResourceMonitor {
  public:
    FakeResourceMonitor2(Event::Dispatcher& dispatcher) : dispatcher_(dispatcher) {}
    void updateResourceUsage(Server::ResourceUpdateCallbacks& callbacks) override {
      Server::ResourceUsage usage;
      usage.resource_pressure_ = pressure_;
      callbacks.onSuccess(usage);
    }
    void setResourcePressure(double pressure) {
      dispatcher_.post([this, pressure] { pressure_ = pressure; });
    }

  private:
    Event::Dispatcher& dispatcher_;
    double pressure_{0.0};
  };

  class FakeResourceMonitorFactory2 : public Server::Configuration::ResourceMonitorFactory {
  public:
    absl::StatusOr<Server::ResourceMonitorPtr>
    createResourceMonitor(const Protobuf::Message&,
                          Server::Configuration::ResourceMonitorFactoryContext& context) override {
      auto monitor = std::make_unique<FakeResourceMonitor2>(context.mainThreadDispatcher());
      monitor_ = monitor.get();
      return monitor;
    }
    ProtobufTypes::MessagePtr createEmptyConfigProto() override {
      // Registered factories require distinct config proto types.
      return std::make_unique<Protobuf::Timestamp>();
    }
    std::string name() const override {
      return "envoy.resource_monitors.testonly.fake_resource_monitor2";
    }
    FakeResourceMonitor2* monitor() const { return monitor_; }

  private:
    FakeResourceMonitor2* monitor_{nullptr};
  };

  std::unique_ptr<FakeResourceMonitorFactory2> second_factory_;
  std::unique_ptr<Registry::InjectFactory<Server::Configuration::ResourceMonitorFactory>>
      inject_second_factory_;
};

INSTANTIATE_TEST_SUITE_P(Protocols, MultipleReduceTimeoutsActionsIntegrationTest,
                         testing::ValuesIn(HttpProtocolIntegrationTest::getProtocolTestParams()),
                         HttpProtocolIntegrationTest::protocolTestParamsToString);

TEST_P(MultipleReduceTimeoutsActionsIntegrationTest, TimerTypesScaleIndependently) {
  initializeOverloadManager();

  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  ASSERT_TRUE(codec_client_->connected());

  // Scale max duration to 3 seconds; named idle timeout remains 20 seconds.
  updateResource(0.9);
  test_server_->waitForGauge("overload.envoy.overload_actions.reduce_timeouts.scale_percent",
                             Eq(100));
  test_server_->waitForGauge("overload.connection_idle_timeouts.scale_percent", Eq(0));
  timeSystem().advanceTimeWait(std::chrono::seconds(3));
  test_server_->waitForCounter("http.config_test.downstream_cx_max_duration_reached", Eq(1));
  const uint64_t max_duration_count =
      test_server_->counter("http.config_test.downstream_cx_max_duration_reached")->value();
  EXPECT_EQ(0, test_server_->counter("http.config_test.downstream_cx_idle_timeout")->value());
  codec_client_->close();

  // Scale idle timeout to 5 seconds; the new connection's max duration remains 20 seconds.
  updateResource(0);
  updateSecondResource(0.9);
  test_server_->waitForGauge("overload.envoy.overload_actions.reduce_timeouts.scale_percent",
                             Eq(0));
  test_server_->waitForGauge("overload.connection_idle_timeouts.scale_percent", Eq(100));
  codec_client_ = makeHttpConnection(makeClientConnection(lookupPort("http")));
  ASSERT_TRUE(codec_client_->connected());
  timeSystem().advanceTimeWait(std::chrono::seconds(5));
  test_server_->waitForCounter("http.config_test.downstream_cx_idle_timeout", Eq(1));
  EXPECT_EQ(max_duration_count,
            test_server_->counter("http.config_test.downstream_cx_max_duration_reached")->value());
  codec_client_->close();
}

class LoadShedPointIntegrationTest : public BaseOverloadIntegrationTest,
                                     public HttpProtocolIntegrationTest {
protected:
  void initializeOverloadManager(const envoy::config::overload::v3::LoadShedPoint& config,
                                 absl::string_view exemption = "") {
    setupOverloadManagerConfig(config);
    if (!exemption.empty()) {
      config_helper_.addConfigModifier(
          [exemption = std::string(exemption)](
              envoy::extensions::filters::network::http_connection_manager::v3::
                  HttpConnectionManager& hcm) {
            TestUtility::loadFromYaml(exemption, *hcm.mutable_overload_exemption_matcher());
          });
    }
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      *bootstrap.mutable_overload_manager() = this->overload_manager_config_;
    });
    initialize();
    updateResource(0);
    updateSynchronousFeedbackResource(0);
  }
  void
  initializeWithBypassOverloadManager(const envoy::config::overload::v3::LoadShedPoint& config) {
    setupOverloadManagerConfig(config);
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      *bootstrap.mutable_overload_manager() = this->overload_manager_config_;
    });
    config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);
      listener->set_bypass_overload_manager(true);
      // add a listener that doesn't bypass overload manager.
      auto* new_listener = bootstrap.mutable_static_resources()->add_listeners();
      new_listener->CopyFrom(*listener);
      new_listener->set_name("http_2");
      new_listener->set_bypass_overload_manager(false);
    });
    initialize();
    updateResource(0);
  }
};

INSTANTIATE_TEST_SUITE_P(Protocols, LoadShedPointIntegrationTest,
                         testing::ValuesIn(HttpProtocolIntegrationTest::getProtocolTestParams(
                             {Http::CodecClient::Type::HTTP1, Http::CodecClient::Type::HTTP2,
                              Http::CodecClient::Type::HTTP3},
                             {FakeHttpConnection::Type::HTTP1})),
                         HttpProtocolIntegrationTest::protocolTestParamsToString);

TEST_P(LoadShedPointIntegrationTest, HttpRequestExemption) {
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: envoy.load_shed_points.http_connection_manager_decode_headers
      triggers:
      - name: envoy.resource_monitors.testonly.fake_resource_monitor
        threshold:
          value: 0.9
    )EOF"),
      ProbeHeaderExemption);
  updateResource(1);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http_connection_manager_decode_headers.scale_percent",
      Eq(100));

  codec_client_ = makeHttpConnection(lookupPort("http"));
  Http::TestRequestHeaderMapImpl headers(default_request_headers_);
  headers.addCopy("x-health-probe", "true");
  auto response = sendRequestAndWaitForResponse(headers, 0, default_response_headers_, 0);
  ASSERT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(0, test_server_->counter("http.config_test.downstream_rq_overload_close")->value());
  EXPECT_EQ(0, test_server_
                   ->counter("overload.envoy.load_shed_points.http_connection_manager_decode_"
                             "headers.shed_load_count")
                   ->value());
  // Ordinary requests on the same HCM still receive an overload rejection.
  auto rejected = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(rejected->waitForEndStream());
  EXPECT_EQ("503", rejected->headers().getStatusValue());
  EXPECT_EQ(1, test_server_->counter("http.config_test.downstream_rq_overload_close")->value());
  EXPECT_EQ(1, test_server_
                   ->counter("overload.envoy.load_shed_points.http_connection_manager_decode_"
                             "headers.shed_load_count")
                   ->value());
  codec_client_->close();
}

TEST_P(LoadShedPointIntegrationTest, ListenerAcceptShedsLoad) {
  // QUIC uses UDP, not TCP.
  if (downstreamProtocol() == Http::CodecClient::Type::HTTP3) {
    return;
  }
  autonomous_upstream_ = true;
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.tcp_listener_accept"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));

  // Put envoy in overloaded state and check that it rejects the new client connection.
  updateResource(0.95);
  test_server_->waitForGauge("overload.envoy.load_shed_points.tcp_listener_accept.scale_percent",
                             Eq(100));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  if (version_ == Network::Address::IpVersion::v4) {
    test_server_->waitForCounter("listener.127.0.0.1_0.downstream_cx_overload_reject", Eq(1));
  } else {
    test_server_->waitForCounter("listener.[__1]_0.downstream_cx_overload_reject", Eq(1));
  }
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // Disable overload, we should allow connections.
  updateResource(0.80);
  test_server_->waitForGauge("overload.envoy.load_shed_points.tcp_listener_accept.scale_percent",
                             Eq(0));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
}

TEST_P(LoadShedPointIntegrationTest, AcceptNewHttpStreamShedsLoad) {
  autonomous_upstream_ = true;
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.http_connection_manager_decode_headers"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));

  // Put envoy in overloaded state and check that it sends a local reply for the
  // new stream.
  updateResource(0.95);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http_connection_manager_decode_headers.scale_percent",
      Eq(100));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response_that_will_be_local_reply =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  test_server_->waitForCounter("http.config_test.downstream_rq_overload_close", Eq(1));
  ASSERT_TRUE(response_that_will_be_local_reply->waitForEndStream());
  EXPECT_EQ(response_that_will_be_local_reply->headers().getStatusValue(), "503");

  // Disable overload, Envoy should proxy the request.
  updateResource(0.80);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http_connection_manager_decode_headers.scale_percent",
      Eq(0));

  auto response_that_will_be_proxied =
      codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response_that_will_be_proxied->waitForEndStream());
  EXPECT_EQ(response_that_will_be_proxied->headers().getStatusValue(), "200");
  // Should not be incremented as we didn't reject the request.
  test_server_->waitForCounter("http.config_test.downstream_rq_overload_close", Eq(1));
}

TEST_P(LoadShedPointIntegrationTest, Http1ServerDispatchAbortShedsLoadWhenNewRequest) {
  // Test only applies to HTTP1.
  if (downstreamProtocol() != Http::CodecClient::Type::HTTP1) {
    return;
  }
  autonomous_upstream_ = true;
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.http1_server_abort_dispatch"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));
  test_server_->waitForCounter("http.config_test.downstream_rq_overload_close", Eq(0));

  // Put envoy in overloaded state and check that the dispatch fails.
  updateResource(0.95);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http1_server_abort_dispatch.scale_percent", Eq(100));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto [encoder, decoder] = codec_client_->startRequest(default_request_headers_);

  // We should get rejected local reply and connection close.
  test_server_->waitForCounter("http.config_test.downstream_rq_overload_close", Eq(1));
  ASSERT_TRUE(decoder->waitForEndStream());
  EXPECT_EQ(decoder->headers().getStatusValue(), "500");
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // Disable overload, we should allow connections.
  updateResource(0.80);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http1_server_abort_dispatch.scale_percent", Eq(0));
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ(response->headers().getStatusValue(), "200");
}

// Test using 100-continue to start the response before doing triggering Overload.
// Even though Envoy has encoded the 1xx headers, 1xx headers are not the actual response
// so Envoy should still send the local reply when shedding load.
TEST_P(LoadShedPointIntegrationTest,
       Http1ServerDispatchAbortShedsLoadWithLocalReplyWhen1xxResponseStarted) {
  // Test only applies to HTTP1.
  if (downstreamProtocol() != Http::CodecClient::Type::HTTP1) {
    return;
  }

  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.http1_server_abort_dispatch"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));
  test_server_->waitForCounter("http.config_test.downstream_rq_overload_close", Eq(0));

  // Start the 100-continue request
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto encoder_decoder =
      codec_client_->startRequest(Http::TestRequestHeaderMapImpl{{":method", "POST"},
                                                                 {":path", "/dynamo/url"},
                                                                 {":scheme", "http"},
                                                                 {":authority", "sni.lyft.com"},
                                                                 {"expect", "100-contINUE"}});

  // Wait for 100-continue
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  // The continue headers should arrive immediately.
  response->waitFor1xxHeaders();
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));

  // Put envoy in overloaded state and check that it rejects the continuing
  // dispatch.
  updateResource(0.95);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http1_server_abort_dispatch.scale_percent", Eq(100));
  codec_client_->sendData(*request_encoder_, 10, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ(response->headers().getStatusValue(), "500");
  test_server_->waitForCounter("http.config_test.downstream_rq_overload_close", Eq(1));
}

TEST_P(LoadShedPointIntegrationTest, Http1ServerDispatchShouldNotAbortEncodingUpstreamResponse) {
  // Test only applies to HTTP1.
  if (downstreamProtocol() != Http::CodecClient::Type::HTTP1) {
    return;
  }
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.http1_server_abort_dispatch"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));
  test_server_->waitForCounter("http.config_test.downstream_rq_overload_close", Eq(0));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  waitForNextUpstreamRequest();

  upstream_request_->encodeHeaders(default_response_headers_, false);

  // Put envoy in overloaded state, the response should succeed.
  updateResource(0.95);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http1_server_abort_dispatch.scale_percent", Eq(100));
  upstream_request_->encodeData(100, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ(response->headers().getStatusValue(), "200");
  test_server_->waitForCounter("http.config_test.downstream_rq_overload_close", Eq(0));
}

TEST_P(LoadShedPointIntegrationTest, Http1ServerDispatchAbortClosesConnectionWhenResponseStarted) {
  // Test only applies to HTTP1.
  if (downstreamProtocol() != Http::CodecClient::Type::HTTP1) {
    return;
  }
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.http1_server_abort_dispatch"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));
  test_server_->waitForCounter("http.config_test.downstream_rq_overload_close", Eq(0));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto encoder_decoder = codec_client_->startRequest(Http::TestRequestHeaderMapImpl{
      {":method", "POST"},
      {":path", "/dynamo/url"},
      {":scheme", "http"},
      {":authority", "sni.lyft.com"},
  });

  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  upstream_request_->encodeHeaders(default_response_headers_, false);
  response->waitForHeaders();

  // Put envoy in overloaded state, the next dispatch should fail.
  updateResource(0.95);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http1_server_abort_dispatch.scale_percent", Eq(100));

  Buffer::OwnedImpl data("hello world");
  request_encoder_->encodeData(data, true);

  ASSERT_TRUE(codec_client_->waitForDisconnect());
  EXPECT_FALSE(response->complete());
  test_server_->waitForCounter("http.config_test.downstream_rq_overload_close", Eq(1));
}

TEST_P(LoadShedPointIntegrationTest, Http2ServerDispatchSendsGoAwayCompletingPendingRequests) {
  // Test only applies to HTTP2.
  if (downstreamProtocol() != Http::CodecClient::Type::HTTP2) {
    return;
  }
  config_helper_.addConfigModifier(
      [=](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              cm) -> void {
        cm.mutable_drain_timeout()->MergeFrom(ProtobufUtil::TimeUtil::SecondsToDuration(7));
      });
  autonomous_upstream_ = true;
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.http2_server_go_away_on_dispatch"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto [first_request_encoder, first_request_decoder] =
      codec_client_->startRequest(default_request_headers_);
  test_server_->waitForCounter("http.config_test.downstream_rq_http2_total", Eq(1));

  // Put envoy in overloaded state to send GOAWAY frames.
  updateResource(0.95);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http2_server_go_away_on_dispatch.scale_percent", Eq(100));

  auto second_request_decoder = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  // Wait for reply of the first request which should be allowed to complete.
  // The downstream should also receive the GOAWAY.
  Buffer::OwnedImpl first_request_body{"foo"};
  first_request_encoder.encodeData(first_request_body, true);
  ASSERT_TRUE(first_request_decoder->waitForEndStream());

  // This is the initial GOAWAY, with max stream ID.
  EXPECT_TRUE(codec_client_->sawGoAway());

  // This waits for the final GOAWAY, with a real stream ID.
  test_server_->waitForCounter("http2.goaway_sent", Eq(1));

  if (Runtime::runtimeFeatureEnabled("envoy.reloadable_features.http2_fix_goaway_loadshed_point")) {
    // Because the load shed operation uses a two-phase GOAWAY, a request initiated before the drain
    // timer fires will be processed as usual.
    EXPECT_TRUE(second_request_decoder->waitForEndStream());

    ASSERT_TRUE(codec_client_->waitForDisconnect());
  } else {
    // The GOAWAY gets submitted with the first created stream as the last stream
    // that will be processed on this connection, so the second stream's frames
    // are ignored.
    EXPECT_FALSE(second_request_decoder->complete());
  }

  updateResource(0.80);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http2_server_go_away_on_dispatch.scale_percent", Eq(0));
}

TEST_P(LoadShedPointIntegrationTest, Http2ServerDispatchSendsGoAwayAndClosesConnection) {
  // Test only applies to HTTP2.
  if (downstreamProtocol() != Http::CodecClient::Type::HTTP2) {
    return;
  }
  autonomous_upstream_ = true;
  autonomous_allow_incomplete_streams_ = true;
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.http2_server_go_away_and_close_on_dispatch"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto [first_request_encoder, first_request_decoder] =
      codec_client_->startRequest(default_request_headers_);
  test_server_->waitForCounter("http.config_test.downstream_rq_http2_total", Eq(1));

  // Put envoy in overloaded state to send GOAWAY frames and close the connection.
  updateResource(0.95);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http2_server_go_away_and_close_on_dispatch.scale_percent",
      Eq(100));

  auto second_request_decoder = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  // The downstream should receive the GOAWAY and the connection should be closed.
  ASSERT_TRUE(codec_client_->waitForDisconnect());
  EXPECT_TRUE(codec_client_->sawGoAway());
  test_server_->waitForCounter("http2.goaway_sent", Eq(1));

  // The second request is ignored and will not complete, since the connection manager stops network
  // filter iteration.
  EXPECT_FALSE(second_request_decoder->complete());
}

TEST_P(LoadShedPointIntegrationTest, Http2ServerResetStreamOnBeginHeaders) {
  if (downstreamProtocol() != Http::CodecClient::Type::HTTP2) {
    return;
  }
  autonomous_upstream_ = true;
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.http2_server_reset_stream_on_begin_headers"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  updateResource(0.95);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http2_server_reset_stream_on_begin_headers.scale_percent",
      Eq(100));

  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForReset());
  EXPECT_EQ(Http::StreamResetReason::RemoteRefusedStreamReset, response->resetReason());
  test_server_->waitForCounter("http2.stream_refused_errors", Eq(1));

  updateResource(0.80);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http2_server_reset_stream_on_begin_headers.scale_percent",
      Eq(0));

  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_TRUE(response2->complete());
  EXPECT_EQ("200", response2->headers().getStatusValue());
}

TEST_P(LoadShedPointIntegrationTest, HttpConnectionMnagerCloseConnectionCreatingCodec) {
  if (downstreamProtocol() == Http::CodecClient::Type::HTTP3) {
    return;
  }
  autonomous_upstream_ = true;
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.hcm_ondata_creating_codec"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  updateResource(0.95);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.hcm_ondata_creating_codec.scale_percent", Eq(100));
  auto encoder_decoder = codec_client_->startRequest(default_request_headers_);

  test_server_->waitForCounter("http.config_test.downstream_rq_overload_close", Eq(1));
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  updateResource(0.80);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.hcm_ondata_creating_codec.scale_percent", Eq(0));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  test_server_->waitForCounter("http.config_test.downstream_rq_overload_close", Eq(1));
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ(response->headers().getStatusValue(), "200");
}

TEST_P(LoadShedPointIntegrationTest, HttpDownstreamFilterLoadShed) {
  autonomous_upstream_ = true;
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.http_downstream_filter_check"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  // Put envoy in overloaded state and check that it sends a local reply from router.
  updateResource(0.95);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http_downstream_filter_check.scale_percent", Eq(100));
  auto response_with_local_reply = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response_with_local_reply->waitForEndStream());
  EXPECT_EQ(response_with_local_reply->headers().getStatusValue(), "503");

  updateResource(0.80);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http_downstream_filter_check.scale_percent", Eq(0));

  auto response_that_is_proxied = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response_that_is_proxied->waitForEndStream());
  EXPECT_EQ(response_that_is_proxied->headers().getStatusValue(), "200");
}

TEST_P(LoadShedPointIntegrationTest, ConnectionPoolNewConnectionLoadShed) {
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.connection_pool_new_connection"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));

  updateResource(0.95);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.connection_pool_new_connection.scale_percent", Eq(100));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ(response->headers().getStatusValue(), "503");
  codec_client_->close();
}

TEST_P(LoadShedPointIntegrationTest, ConnectionPoolLoadShedWithExistingConnections) {
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.connection_pool_new_connection"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));

  updateResource(0.80);
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response1->waitForEndStream());
  EXPECT_EQ(response1->headers().getStatusValue(), "200");

  updateResource(0.95);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.connection_pool_new_connection.scale_percent", Eq(100));

  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_EQ(response2->headers().getStatusValue(), "200");
  codec_client_->close();
}

TEST_P(LoadShedPointIntegrationTest, HttpConnManagerDoesNotShedLoadWhenBypassed) {
  // QUIC uses UDP, not TCP.
  if (downstreamProtocol() == Http::CodecClient::Type::HTTP3) {
    return;
  }
  autonomous_upstream_ = true;
  initializeWithBypassOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.http_connection_manager_decode_headers"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));

  // Put envoy in overloaded state and check that
  // the listener that bypasses the overload manager does not reject the new request.
  updateResource(0.95);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http_connection_manager_decode_headers.scale_percent",
      Eq(100));
  auto codec_client = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response_that_is_proxied = codec_client->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response_that_is_proxied->waitForEndStream());
  EXPECT_EQ(response_that_is_proxied->headers().getStatusValue(), "200");
  codec_client->close();

  // Check that the other listener gets its requests rejected.
  auto codec_client2 = makeHttpConnection(makeClientConnection((lookupPort("http_2"))));
  auto response_gets_local_reply = codec_client2->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response_gets_local_reply->waitForEndStream());
  EXPECT_EQ(response_gets_local_reply->headers().getStatusValue(), "503");
  codec_client2->close();
}

TEST_P(LoadShedPointIntegrationTest, ListenerAcceptDoesNotShedLoadWhenBypassed) {
  // QUIC uses UDP, not TCP.
  if (downstreamProtocol() == Http::CodecClient::Type::HTTP3) {
    return;
  }
  autonomous_upstream_ = true;
  initializeWithBypassOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.tcp_listener_accept"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));

  // Put envoy in overloaded state and check that it does not reject the new client connection
  // on the listener that bypasses overload manager.
  updateResource(0.95);
  test_server_->waitForGauge("overload.envoy.load_shed_points.tcp_listener_accept.scale_percent",
                             Eq(100));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  codec_client_->close();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  // on the other listener though, we should reject the connection
  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http_2"))));
  if (version_ == Network::Address::IpVersion::v4) {
    test_server_->waitForCounter("listener.127.0.0.1_0.downstream_cx_overload_reject", Eq(1));
  } else {
    test_server_->waitForCounter("listener.[__1]_0.downstream_cx_overload_reject", Eq(1));
  }
  ASSERT_TRUE(codec_client_->waitForDisconnect());
}

TEST_P(LoadShedPointIntegrationTest, Http3ServerDispatchSendsGoAwayAndClosesConnection) {
  // Test only applies to HTTP3.
  if (downstreamProtocol() != Http::CodecClient::Type::HTTP3) {
    return;
  }
  autonomous_upstream_ = true;
  autonomous_allow_incomplete_streams_ = true;
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.http3_server_go_away_and_close_on_dispatch"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto [first_request_encoder, first_request_decoder] =
      codec_client_->startRequest(default_request_headers_);
  test_server_->waitForCounter("http.config_test.downstream_rq_http3_total", Eq(1));

  // Put envoy in overloaded state to send GOAWAY frames and close the
  // connection on new stream creation.
  updateResource(0.95);
  test_server_->waitForGauge("overload.envoy.load_shed_points.http3_server_go_away_and_close_on_"
                             "dispatch.scale_percent",
                             Eq(100));

  // Sending data on the existing in-flight stream should not trigger GOAWAY or close the
  // connection.
  Buffer::OwnedImpl first_request_body{"foo"};
  first_request_encoder.encodeData(first_request_body, true);
  ASSERT_TRUE(first_request_decoder->waitForEndStream());
  EXPECT_TRUE(first_request_decoder->complete());
  EXPECT_FALSE(codec_client_->sawGoAway());

  auto second_request_decoder = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  // The downstream should receive the GOAWAY and the connection should be
  // closed when creating the new stream.
  ASSERT_TRUE(codec_client_->waitForDisconnect());
  EXPECT_TRUE(codec_client_->sawGoAway());

  // The second request will not complete.
  EXPECT_FALSE(second_request_decoder->complete());
}

TEST_P(LoadShedPointIntegrationTest, Http3ServerDispatchSendsGoAwayCompletingPendingRequests) {
  // Test only applies to HTTP3.
  if (downstreamProtocol() != Http::CodecClient::Type::HTTP3) {
    return;
  }
  autonomous_upstream_ = true;
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.http3_server_go_away_on_dispatch"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto [first_request_encoder, first_request_decoder] =
      codec_client_->startRequest(default_request_headers_);
  test_server_->waitForCounter("http.config_test.downstream_rq_http3_total", Eq(1));

  // Put envoy in overloaded state to send GOAWAY frames.
  updateResource(0.95);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http3_server_go_away_on_dispatch.scale_"
      "percent",
      Eq(100));

  auto second_request_decoder = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  // Wait for reply of the first request which should be allowed to complete.
  // The downstream should also receive the GOAWAY.
  Buffer::OwnedImpl first_request_body{"foo"};
  first_request_encoder.encodeData(first_request_body, true);
  ASSERT_TRUE(first_request_decoder->waitForEndStream());

  EXPECT_TRUE(codec_client_->sawGoAway());

  // SendH3GoAway will process pending streams up to maximum possible,
  // so the second request should also complete.
  EXPECT_TRUE(second_request_decoder->waitForEndStream());
  EXPECT_TRUE(second_request_decoder->complete());
  test_server_->waitForCounter("http3.goaway_sent", Eq(1));
  test_server_->waitForCounter(
      "overload.envoy.load_shed_points.http3_server_go_away_on_dispatch.shed_load_count", Eq(1));

  codec_client_->close();
  ASSERT_TRUE(codec_client_->waitForDisconnect());

  updateResource(0.80);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http3_server_go_away_on_dispatch.scale_"
      "percent",
      Eq(0));
}

TEST_P(LoadShedPointIntegrationTest,
       SynchronousFeedbackResourceMonitorShedsLoadAndNotifiesOnAccept) {
  autonomous_upstream_ = true;
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.http_connection_manager_decode_headers"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_synchronous_feedback_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));

  // 1. Pressure below threshold: request is accepted and onLoadAccepted() is invoked on worker.
  updateSynchronousFeedbackResource(0.0);
  const uint64_t initial_accepted = synchronousFeedbackLoadAcceptedCount();

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response1->waitForEndStream());
  EXPECT_EQ(response1->headers().getStatusValue(), "200");
  EXPECT_EQ(synchronousFeedbackLoadAcceptedCount(), initial_accepted + 1);

  // 2. Pressure above threshold: worker synchronously sheds load (503) without calling
  // onLoadAccepted().
  updateSynchronousFeedbackResource(0.95);

  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  test_server_->waitForCounter("http.config_test.downstream_rq_overload_close", Eq(1));
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_EQ(response2->headers().getStatusValue(), "503");
  EXPECT_EQ(synchronousFeedbackLoadAcceptedCount(), initial_accepted + 1);

  // 3. Pressure drops below threshold: next request immediately succeeds and notifies
  // onLoadAccepted().
  updateSynchronousFeedbackResource(0.50);

  auto response3 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response3->waitForEndStream());
  EXPECT_EQ(response3->headers().getStatusValue(), "200");
  EXPECT_EQ(synchronousFeedbackLoadAcceptedCount(), initial_accepted + 2);
}

TEST_P(LoadShedPointIntegrationTest, HybridRegularAndSynchronousFeedbackResourceMonitorShedsLoad) {
  autonomous_upstream_ = true;
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.http_connection_manager_decode_headers"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
        - name: "envoy.resource_monitors.testonly.fake_synchronous_feedback_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));

  // 1. Both monitors below threshold -> request accepted and onLoadAccepted() called.
  updateResource(0.0);
  updateSynchronousFeedbackResource(0.0);
  const uint64_t initial_accepted = synchronousFeedbackLoadAcceptedCount();
  auto response1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response1->waitForEndStream());
  EXPECT_EQ(response1->headers().getStatusValue(), "200");
  EXPECT_EQ(synchronousFeedbackLoadAcceptedCount(), initial_accepted + 1);

  // 2. Regular monitor overloaded (0.95), synchronous feedback monitor low (0.10) -> shed (503),
  // onLoadAccepted() NOT called.
  updateResource(0.95);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http_connection_manager_decode_headers.scale_percent",
      Eq(100));
  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_EQ(response2->headers().getStatusValue(), "503");
  EXPECT_EQ(synchronousFeedbackLoadAcceptedCount(), initial_accepted + 1);

  // 3. Regular monitor low (0.10), synchronous feedback monitor overloaded (0.95) -> shed (503)
  // synchronously, onLoadAccepted() NOT called.
  updateResource(0.10);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.http_connection_manager_decode_headers.scale_percent",
      Eq(0));
  updateSynchronousFeedbackResource(0.95);
  auto response3 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response3->waitForEndStream());
  EXPECT_EQ(response3->headers().getStatusValue(), "503");
  EXPECT_EQ(synchronousFeedbackLoadAcceptedCount(), initial_accepted + 1);
}

// Verifies that worker thread watchdog configuration is correctly applied and triggers megamiss
// events when a worker thread is non-responsive.
TEST_P(OverloadIntegrationTest, WorkerWatchdogMegaMiss) {
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* watchdogs = bootstrap.mutable_watchdogs();
    // Configure a short megamiss timeout for workers.
    watchdogs->mutable_worker_watchdog()->mutable_megamiss_timeout()->set_nanos(100 * 1000 * 1000);
    // Configure a long megamiss timeout for the main thread to avoid accidental triggers.
    watchdogs->mutable_main_thread_watchdog()->mutable_megamiss_timeout()->set_seconds(60);
  });

  // Use BlockFilter to block the worker thread for 400ms, which is longer than the megamiss
  // timeout.
  config_helper_.prependFilter(
      absl::StrCat("name: block-filter\ntyped_config: \n",
                   "  \"@type\": type.googleapis.com/test.integration.filters.BlockFilterConfig\n",
                   "  block_duration: 0.4s\n"));

  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  // Verify that the worker-specific megamiss counter is incremented.
  test_server_->waitForCounter("server.worker_0.watchdog_mega_miss", Ge(1));
  // Verify that the global workers megamiss counter is incremented.
  test_server_->waitForCounter("workers.watchdog_mega_miss", Ge(1));

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

// Verifies that when the runtime guard is disabled, worker threads fallback to the main thread
// watchdog configuration.
TEST_P(OverloadIntegrationTest, WorkerWatchdogMegaMissDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.restart_features.worker_threads_watchdog_fix", "false"}});

  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    auto* watchdogs = bootstrap.mutable_watchdogs();
    // Configure a short megamiss timeout for workers.
    watchdogs->mutable_worker_watchdog()->mutable_megamiss_timeout()->set_nanos(100 * 1000 * 1000);
    // Configure a long megamiss timeout for the main thread.
    // Since the fix is disabled, workers should use this long timeout.
    watchdogs->mutable_main_thread_watchdog()->mutable_megamiss_timeout()->set_seconds(60);
  });

  // Use BlockFilter to block the worker thread for 400ms.
  config_helper_.prependFilter(
      absl::StrCat("name: block-filter\ntyped_config: \n",
                   "  \"@type\": type.googleapis.com/test.integration.filters.BlockFilterConfig\n",
                   "  block_duration: 0.4s\n"));

  initialize();

  codec_client_ = makeHttpConnection(makeClientConnection((lookupPort("http"))));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  // Since workers are using the main thread watchdog config (60s timeout),
  // a 400ms block should NOT trigger a megamiss.
  // We wait a bit to be sure, then check the counter is still 0.
  absl::SleepFor(absl::Milliseconds(600));

  EXPECT_EQ(test_server_->counter("server.worker_0.watchdog_mega_miss")->value(), 0);
  EXPECT_EQ(test_server_->counter("workers.watchdog_mega_miss")->value(), 0);

  waitForNextUpstreamRequest();
  upstream_request_->encodeHeaders(default_response_headers_, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_TRUE(response->complete());
  EXPECT_EQ("200", response->headers().getStatusValue());
}

class TcpProxyLoadShedPointIntegrationTest
    : public BaseOverloadIntegrationTest,
      public BaseIntegrationTest,
      public testing::TestWithParam<Network::Address::IpVersion> {
public:
  TcpProxyLoadShedPointIntegrationTest()
      : BaseIntegrationTest(GetParam(), ConfigHelper::tcpProxyConfig()) {
    // Disable half-close so server-initiated closes trigger a full RemoteClose on the client.
    enableHalfClose(false);
  }

  void
  initializeOverloadManager(const envoy::config::overload::v3::LoadShedPoint& load_shed_point) {
    setupOverloadManagerConfig(load_shed_point);
    config_helper_.addConfigModifier([this](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
      *bootstrap.mutable_overload_manager() = this->overload_manager_config_;
    });
    initialize();
    updateResource(0);
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, TcpProxyLoadShedPointIntegrationTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(TcpProxyLoadShedPointIntegrationTest, TcpProxyUpstreamConnectShedsLoad) {
  initializeOverloadManager(
      TestUtility::parseYaml<envoy::config::overload::v3::LoadShedPoint>(R"EOF(
      name: "envoy.load_shed_points.tcp_proxy_upstream_connect"
      triggers:
        - name: "envoy.resource_monitors.testonly.fake_resource_monitor"
          threshold:
            value: 0.90
    )EOF"));

  // Put envoy in overloaded state and check that it drops the downstream connection
  // when establishing upstream connection.
  updateResource(0.95);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.tcp_proxy_upstream_connect.scale_percent", Eq(100));

  IntegrationTcpClientPtr tcp_client = makeTcpConnection(lookupPort("listener_0"));
  // Pass ignore_spurious_events = true to loop until disconnected_ == true.
  // In heavily loaded CI environments (especially under MSAN/ASAN/TSAN), the socket's Connected
  // event and RemoteClose event can arrive in separate dispatcher iterations. Without this flag,
  // the default single block step unblocks on the Connected event and immediately asserts
  // EXPECT_TRUE(disconnected_) before the second iteration has a chance to process the disconnect.
  tcp_client->waitForDisconnect(/*ignore_spurious_events=*/true);
  test_server_->waitForCounter("tcp.tcpproxy_stats.downstream_cx_overload_close", Eq(1));

  // Disable overload, connections should succeed.
  updateResource(0.80);
  test_server_->waitForGauge(
      "overload.envoy.load_shed_points.tcp_proxy_upstream_connect.scale_percent", Eq(0));

  IntegrationTcpClientPtr tcp_client2 = makeTcpConnection(lookupPort("listener_0"));
  FakeRawConnectionPtr fake_upstream_connection;
  ASSERT_TRUE(fake_upstreams_[0]->waitForRawConnection(fake_upstream_connection));
  ASSERT_TRUE(tcp_client2->write("hello"));
  std::string data;
  ASSERT_TRUE(fake_upstream_connection->waitForData(5, &data));
  EXPECT_EQ("hello", data);
  tcp_client2->close();
}

} // namespace Envoy
