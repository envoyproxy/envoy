#include <algorithm>
#include <string>

#include "envoy/config/bootstrap/v3/bootstrap.pb.h"
#include "envoy/config/cluster/v3/cluster.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/random_generator.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/network/socket_option_impl.h"

#include "test/integration/autonomous_upstream.h"
#include "test/integration/http_integration.h"
#include "test/integration/socket_interface_swap.h"
#include "test/integration/tracked_watermark_buffer.h"
#include "test/integration/utility.h"
#include "test/mocks/http/mocks.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/printers.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

using ::testing::Eq;
using ::testing::Ge;
using ::testing::HasSubstr;

namespace Envoy {

namespace {
const uint32_t ControlFrameFloodLimit = 100;
const uint32_t AllFrameFloodLimit = 1000;

} // namespace

std::string testParamsToString(
    const ::testing::TestParamInfo<std::tuple<Network::Address::IpVersion, Http2Impl>> params) {
  const Http2Impl http2_codec_impl = std::get<1>(params.param);
  return absl::StrCat(TestUtility::ipVersionToString(std::get<0>(params.param)),
                      http2_codec_impl == Http2Impl::Oghttp2 ? "Oghttp2" : "Nghttp2");
}

// It is important that the new socket interface is installed before any I/O activity starts and
// the previous one is restored after all I/O activity stops. Since the HttpIntegrationTest
// destructor stops Envoy the SocketInterfaceSwap destructor needs to run after it. This order of
// multiple inheritance ensures that SocketInterfaceSwap destructor runs after
// Http2FrameIntegrationTest destructor completes.
// TODO(#28841) parameterize to run with and without UHV
class Http2FloodMitigationTest
    : public SocketInterfaceSwap,
      public testing::TestWithParam<std::tuple<Network::Address::IpVersion, Http2Impl>>,
      public Http2RawFrameIntegrationTest {
public:
  Http2FloodMitigationTest()
      : SocketInterfaceSwap(Network::Socket::Type::Stream),
        Http2RawFrameIntegrationTest(std::get<0>(GetParam())) {
    // This test tracks the number of buffers created, and the tag extraction check uses some
    // buffers, so disable it in this test.
    skip_tag_extraction_rule_check_ = true;

    config_helper_.addConfigModifier(
        [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
               hcm) { hcm.mutable_delayed_close_timeout()->set_seconds(1); });
    config_helper_.addConfigModifier(configureProxyStatus());
    setupHttp2ImplOverrides(std::get<1>(GetParam()));
  }

  void enableUhvRuntimeFeature() {
#ifdef ENVOY_ENABLE_UHV
    config_helper_.addRuntimeOverride("envoy.reloadable_features.enable_universal_header_validator",
                                      "true");
#endif
  }

protected:
  void initializeUpstreamFloodTest();
  std::vector<char> serializeFrames(const Http2Frame& frame, uint32_t num_frames);
  void floodServer(const Http2Frame& frame, const std::string& flood_stat, uint32_t num_frames);
  void floodServer(absl::string_view host, absl::string_view path,
                   Http2Frame::ResponseStatus expected_http_status, const std::string& flood_stat,
                   uint32_t num_frames);
  void floodClient(const Http2Frame& frame, uint32_t num_frames, const std::string& flood_stat);

  void setNetworkConnectionBufferSize();

  // Avoid hiding the other form of beginSession.
  using Http2RawFrameIntegrationTest::beginSession;
  void beginSession() override;
  void sendPrefillRequest(uint32_t data_frame_count, uint32_t data_frame_size = 10);
  void prefillOutboundDownstreamQueue(uint32_t data_frame_count, uint32_t data_frame_size = 10);
  IntegrationStreamDecoderPtr prefillOutboundUpstreamQueue(uint32_t frame_count);
  void triggerListenerDrain();
};

INSTANTIATE_TEST_SUITE_P(
    IpVersions, Http2FloodMitigationTest,
    testing::Combine(testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                     testing::ValuesIn({Http2Impl::Nghttp2, Http2Impl::Oghttp2})),
    testParamsToString);

void Http2FloodMitigationTest::initializeUpstreamFloodTest() {
  setDownstreamProtocol(Http::CodecType::HTTP2);
  setUpstreamProtocol(Http::CodecType::HTTP2);
  // set lower upstream outbound frame limits to make tests run faster
  config_helper_.setUpstreamOutboundFramesLimits(AllFrameFloodLimit, ControlFrameFloodLimit);
  initialize();
}

void Http2FloodMitigationTest::setNetworkConnectionBufferSize() {
  // nghttp2 library has its own internal mitigation for outbound control frames (see
  // NGHTTP2_DEFAULT_MAX_OBQ_FLOOD_ITEM). The default nghttp2 mitigation threshold of 1K is modified
  // to 10K in the ConnectionImpl::Http2Options::Http2Options. The mitigation is triggered when
  // there are more than 10000 PING or SETTINGS frames with ACK flag in the nghttp2 internal
  // outbound queue. It is possible to trigger this mitigation in nghttp2 before triggering Envoy's
  // own flood mitigation. This can happen when a buffer large enough to contain over 10K PING or
  // SETTINGS frames is dispatched to the nghttp2 library. To prevent this from happening the
  // network connection receive buffer needs to be smaller than 90Kb (which is 10K SETTINGS frames).
  // Set it to the arbitrarily chosen value of 32K. Note that this buffer has 16K lower bound.
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    RELEASE_ASSERT(bootstrap.mutable_static_resources()->listeners_size() >= 1, "");
    auto* listener = bootstrap.mutable_static_resources()->mutable_listeners(0);

    listener->mutable_per_connection_buffer_limit_bytes()->set_value(32 * 1024);
  });
}

void Http2FloodMitigationTest::beginSession() {
  setDownstreamProtocol(Http::CodecType::HTTP2);
  setUpstreamProtocol(Http::CodecType::HTTP2);
  // set lower outbound frame limits to make tests run faster
  config_helper_.setDownstreamOutboundFramesLimits(AllFrameFloodLimit, ControlFrameFloodLimit);
  initialize();
  // Set up a raw connection to easily send requests without reading responses. Also, set a small
  // TCP receive buffer to speed up connection backup.
  auto options = std::make_shared<Network::Socket::Options>();
  options->emplace_back(std::make_shared<Network::SocketOptionImpl>(
      envoy::config::core::v3::SocketOption::STATE_PREBIND,
      ENVOY_MAKE_SOCKET_OPTION_NAME(SOL_SOCKET, SO_RCVBUF), 1024));
  write_matcher_->setSourcePort(lookupPort("http"));
  tcp_client_ = makeTcpConnection(lookupPort("http"), options);
  startHttp2Session();
}

std::vector<char> Http2FloodMitigationTest::serializeFrames(const Http2Frame& frame,
                                                            uint32_t num_frames) {
  std::vector<char> buf(num_frames * frame.size());
  for (auto pos = buf.begin(); pos != buf.end();) {
    pos = std::copy(frame.begin(), frame.end(), pos);
  }
  return buf;
}

// Verify that the server detects the flood of the given frame.
void Http2FloodMitigationTest::floodServer(const Http2Frame& frame, const std::string& flood_stat,
                                           uint32_t num_frames) {
  auto buf = serializeFrames(frame, num_frames);

  ASSERT_TRUE(tcp_client_->write({buf.begin(), buf.end()}, false, false));

  // Envoy's flood mitigation should kill the connection
  tcp_client_->waitForDisconnect();

  EXPECT_EQ(1, test_server_->counter(flood_stat)->value());
  test_server_->waitForCounter("http.config_test.downstream_cx_delayed_close_timeout", Ge(1));
}

// Send header only request, flood client, and verify that the upstream is disconnected and client
// receives 502.
void Http2FloodMitigationTest::floodClient(const Http2Frame& frame, uint32_t num_frames,
                                           const std::string& flood_stat) {
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  // Make Envoy's writes into the upstream connection to return EAGAIN
  write_matcher_->setDestinationPort(fake_upstreams_[0]->localAddress()->ip()->port());

  auto buf = serializeFrames(frame, num_frames);

  write_matcher_->setWriteReturnsEagain();
  auto* upstream = fake_upstreams_.front().get();
  ASSERT_TRUE(upstream->rawWriteConnection(0, std::string(buf.begin(), buf.end())));

  // Upstream connection should be disconnected
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  // Downstream client should receive 502 since upstream did not send response headers yet
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("502", response->headers().getStatusValue());
  EXPECT_EQ(response->headers().getProxyStatusValue(),
            "envoy; error=http_protocol_error; "
            "details=\"upstream_reset_before_response_started{protocol_error}; UPE\"");
  if (!flood_stat.empty()) {
    EXPECT_EQ(1, test_server_->counter(flood_stat)->value());
  }
}

// Verify that the server detects the flood using specified request parameters.
void Http2FloodMitigationTest::floodServer(absl::string_view host, absl::string_view path,
                                           Http2Frame::ResponseStatus expected_http_status,
                                           const std::string& flood_stat, uint32_t num_frames) {
  uint32_t request_idx = 0;
  auto request = Http2Frame::makeRequest(Http2Frame::makeClientStreamId(request_idx), host, path);
  sendFrame(request);
  auto frame = readFrame();
  EXPECT_EQ(Http2Frame::Type::Headers, frame.type());
  EXPECT_EQ(expected_http_status, frame.responseStatus());
  write_matcher_->setWriteReturnsEagain();
  for (uint32_t frame = 0; frame < num_frames; ++frame) {
    request = Http2Frame::makeRequest(Http2Frame::makeClientStreamId(++request_idx), host, path);
    sendFrame(request);
  }
  tcp_client_->waitForDisconnect();
  if (!flood_stat.empty()) {
    EXPECT_EQ(1, test_server_->counter(flood_stat)->value());
  }
  EXPECT_EQ(1,
            test_server_->counter("http.config_test.downstream_cx_delayed_close_timeout")->value());
}

// Starts a session and sends the request that pre-fills the downstream outbound frame queue,
// without waiting for the queue to fill.
void Http2FloodMitigationTest::sendPrefillRequest(uint32_t data_frame_count,
                                                  uint32_t data_frame_size) {
  // Set large buffer limits so the test is not affected by the flow control.
  config_helper_.setBufferLimits(1024 * 1024 * 1024, 1024 * 1024 * 1024);
  autonomous_upstream_ = true;
  autonomous_allow_incomplete_streams_ = true;
  beginSession();

  // Do not read from the socket and send request that causes autonomous upstream to respond
  // with the specified number of DATA frames. This pre-fills downstream outbound frame queue
  // such the next response triggers flood protection.
  // Simulate TCP push back on the Envoy's downstream network socket, so that outbound frames
  // start to accumulate in the transport socket buffer.
  write_matcher_->setWriteReturnsEagain();

  const auto request = Http2Frame::makeRequest(
      Http2Frame::makeClientStreamId(0), "host", "/test/long/url",
      {Http2Frame::Header("response_data_blocks", absl::StrCat(data_frame_count)),
       Http2Frame::Header("response_size_bytes", absl::StrCat(data_frame_size)),
       Http2Frame::Header("no_trailers", "0")});
  sendFrame(request);
}

void Http2FloodMitigationTest::prefillOutboundDownstreamQueue(uint32_t data_frame_count,
                                                              uint32_t data_frame_size) {
  sendPrefillRequest(data_frame_count, data_frame_size);

  // Wait for some data to arrive and then wait for the upstream_rq_active to flip to 0 to indicate
  // that the first request has completed.
  test_server_->waitForCounter("cluster.cluster_0.upstream_cx_rx_bytes_total", Ge(10000));
  test_server_->waitForGauge("cluster.cluster_0.upstream_rq_active", Eq(0));
  test_server_->waitForGauge("http2.outbound_frames_active", Eq(data_frame_count + 1));
  // Verify that pre-fill did not trigger flood protection
  EXPECT_EQ(0, test_server_->counter("http2.outbound_flood")->value());
}

IntegrationStreamDecoderPtr
Http2FloodMitigationTest::prefillOutboundUpstreamQueue(uint32_t frame_count) {
  // This complex exchange below is to ensure that the upstream outbound queue is empty before
  // forcing upstream socket to return EAGAIN. Envoy's upstream codec will send a few frames (i.e.
  // SETTINGS and ACKs) after a new stream was established, and the test needs to make sure these
  // are flushed into the socket. To do so the test goes through the following steps:
  // 1. send request headers, do not end stream
  // 2. wait for headers to be received by the upstream and send response headers without ending
  // the stream
  // 3. wait for the client to receive response headers
  // 4. send 1 byte of data from the client
  // 5. wait for 1 byte of data at the upstream. Receiving this DATA frame means that all other
  // frames that Envoy sent before it were also received by the upstream and the Envoy's upstream
  // outbound queue is empty.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto encoder_decoder = codec_client_->startRequest(default_request_headers_);
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  EXPECT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  EXPECT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  EXPECT_TRUE(upstream_request_->waitForHeadersComplete());

  upstream_request_->encodeHeaders(default_response_headers_, false);

  response->waitForHeaders();
  EXPECT_EQ("200", response->headers().getStatusValue());
  codec_client_->sendData(*request_encoder_, 1, false);
  EXPECT_TRUE(upstream_request_->waitForData(*dispatcher_, 1));

  // Make Envoy's writes into the upstream connection to return EAGAIN
  write_matcher_->setDestinationPort(fake_upstreams_[0]->localAddress()->ip()->port());

  auto buf = serializeFrames(Http2Frame::makePingFrame(), frame_count);

  write_matcher_->setWriteReturnsEagain();
  auto* upstream = fake_upstreams_.front().get();
  EXPECT_TRUE(upstream->rawWriteConnection(0, std::string(buf.begin(), buf.end())));
  // Wait for pre-fill data to arrive to Envoy
  test_server_->waitForGauge("cluster.cluster_0.http2.outbound_control_frames_active",
                             Eq(frame_count));
  // Verify that pre-fill did not kill upstream connection.
  EXPECT_TRUE(fake_upstream_connection_->connected());
  return response;
}

void Http2FloodMitigationTest::triggerListenerDrain() { startServerDrain(); }

TEST_P(Http2FloodMitigationTest, Ping) {
  setNetworkConnectionBufferSize();
  beginSession();
  write_matcher_->setWriteReturnsEagain();
  floodServer(Http2Frame::makePingFrame(), "http2.outbound_control_flood",
              ControlFrameFloodLimit + 1);
}

TEST_P(Http2FloodMitigationTest, Settings) {
  setNetworkConnectionBufferSize();
  beginSession();
  write_matcher_->setWriteReturnsEagain();
  floodServer(Http2Frame::makeEmptySettingsFrame(), "http2.outbound_control_flood",
              ControlFrameFloodLimit + 1);
}

// Verify that the server can detect flood of internally generated 404 responses.
TEST_P(Http2FloodMitigationTest, 404) {
  // Change the default route to be restrictive, and send a request to a non existent route.
  config_helper_.setDefaultHostAndRoute("foo.com", "/found");
  beginSession();

  // Send requests to a non existent path to generate 404s
  floodServer("host", "/notfound", Http2Frame::ResponseStatus::NotFound, "http2.outbound_flood",
              AllFrameFloodLimit + 1);
}

// Verify that the server can detect flood of response DATA frames
TEST_P(Http2FloodMitigationTest, Data) {
  auto buffer_factory = std::make_shared<Buffer::TrackedWatermarkBufferFactory>();
  setServerBufferFactory(buffer_factory);

  // Set large buffer limits so the test is not affected by the flow control.
  config_helper_.setBufferLimits(1024 * 1024 * 1024, 1024 * 1024 * 1024);
  autonomous_upstream_ = true;
  autonomous_allow_incomplete_streams_ = true;
  beginSession();

  // Do not read from the socket and send request that causes autonomous upstream
  // to respond with 1000 DATA frames. The Http2FloodMitigationTest::beginSession()
  // sets 1000 flood limit for all frame types. Including 1 HEADERS response frame
  // 1000 DATA frames should trigger flood protection.
  // Simulate TCP push back on the Envoy's downstream network socket, so that outbound frames start
  // to accumulate in the transport socket buffer.
  write_matcher_->setWriteReturnsEagain();

  const auto request = Http2Frame::makeRequest(1, "host", "/test/long/url",
                                               {Http2Frame::Header("response_data_blocks", "1000"),
                                                Http2Frame::Header("response_size_bytes", "1"),
                                                Http2Frame::Header("no_trailers", "0")});
  sendFrame(request);

  // Wait for connection to be flooded with outbound DATA frames and disconnected.
  tcp_client_->waitForDisconnect();

  // If the server codec had incorrectly thrown an exception on flood detection it would cause
  // the entire upstream to be disconnected. Verify it is still active, and there are no destroyed
  // connections.
  ASSERT_EQ(1, test_server_->gauge("cluster.cluster_0.upstream_cx_active")->value());
  ASSERT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_cx_destroy")->value());
  // Verify that the flood check was triggered
  EXPECT_EQ(1, test_server_->counter("http2.outbound_flood")->value());
  // The factory will be used to create 4 buffers: the input and output buffers for request and
  // response pipelines.
  EXPECT_EQ(8, buffer_factory->numBuffersCreated());

  // Expect at least 1000 1 byte data frames in the output buffer. Each data frame comes with a
  // 9-byte frame header; 10 bytes per data frame, 10000 bytes total. The output buffer should also
  // contain response headers, which should be less than 100 bytes.
  EXPECT_LE(10000, buffer_factory->maxBufferSize());
  EXPECT_GE(10100, buffer_factory->maxBufferSize());

  // The response pipeline input buffer could end up with the full upstream response in 1 go, but
  // there are no guarantees of that being the case.
  EXPECT_LE(10000, buffer_factory->sumMaxBufferSizes());
  // The max size of the input and output buffers used in the response pipeline is around 10kb each.
  EXPECT_GE(22000, buffer_factory->sumMaxBufferSizes());
  // Verify that all buffers have watermarks set.
  EXPECT_THAT(buffer_factory->highWatermarkRange(),
              testing::Pair(16 * 1024 * 1024, 1024 * 1024 * 1024));
}

// Verify that the server can detect flood triggered by a DATA frame from a decoder filter call
// to sendLocalReply().
// This test also verifies that RELEASE_ASSERT in the ConnectionImpl::StreamImpl::encodeDataHelper()
// is not fired when it is called by the sendLocalReply() in the dispatching context.
TEST_P(Http2FloodMitigationTest, DataOverflowFromDecoderFilterSendLocalReply) {
  config_helper_.addConfigModifier(
      [&](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void {
        const std::string yaml_string = R"EOF(
name: send_local_reply_filter
typed_config:
  "@type": type.googleapis.com/test.integration.filters.SetResponseCodeFilterConfig
  prefix: "/call_send_local_reply"
  code: 404
  body: "something"
  )EOF";
        TestUtility::loadFromYaml(yaml_string, *hcm.add_http_filters());
        // keep router the last
        auto size = hcm.http_filters_size();
        hcm.mutable_http_filters()->SwapElements(size - 2, size - 1);
      });

  // pre-fill 2 away from overflow
  prefillOutboundDownstreamQueue(AllFrameFloodLimit - 2);

  // At this point the outbound downstream frame queue should be 2 away from overflowing.
  // Make the SetResponseCodeFilterConfig decoder filter call sendLocalReply with body.
  // HEADERS + DATA frames should overflow the queue.
  // Verify that connection was disconnected and appropriate counters were set.
  auto request2 =
      Http2Frame::makeRequest(Http2Frame::makeClientStreamId(1), "host", "/call_send_local_reply");
  sendFrame(request2);

  // Wait for connection to be flooded with outbound DATA frame and disconnected.
  tcp_client_->waitForDisconnect();

  // Verify that the upstream connection is still alive.
  ASSERT_EQ(1, test_server_->gauge("cluster.cluster_0.upstream_cx_active")->value());
  ASSERT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_cx_destroy")->value());
  // Verify that the flood check was triggered
  EXPECT_EQ(1, test_server_->counter("http2.outbound_flood")->value());
}

// Verify that the server can detect flood of response HEADERS frames
TEST_P(Http2FloodMitigationTest, Headers) {
  // pre-fill one away from overflow
  prefillOutboundDownstreamQueue(AllFrameFloodLimit - 1);

  // Send second request which should trigger headers only response.
  // Verify that connection was disconnected and appropriate counters were set.
  auto request2 = Http2Frame::makeRequest(
      Http2Frame::makeClientStreamId(1), "host", "/test/long/url",
      {Http2Frame::Header("response_data_blocks", "0"), Http2Frame::Header("no_trailers", "0")});
  sendFrame(request2);

  // Wait for connection to be flooded with outbound HEADERS frame and disconnected.
  tcp_client_->waitForDisconnect();

  // If the server codec had incorrectly thrown an exception on flood detection it would cause
  // the entire upstream to be disconnected. Verify it is still active, and there are no destroyed
  // connections.
  ASSERT_EQ(1, test_server_->gauge("cluster.cluster_0.upstream_cx_active")->value());
  ASSERT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_cx_destroy")->value());
  // Verify that the flood check was triggered
  EXPECT_EQ(1, test_server_->counter("http2.outbound_flood")->value());
}

// Verify that the server can detect overflow by 100 continue response sent by Envoy itself
TEST_P(Http2FloodMitigationTest, Envoy1xxHeaders) {
  // pre-fill one away from overflow
  prefillOutboundDownstreamQueue(AllFrameFloodLimit - 1);

  // Send second request which should trigger Envoy to respond with 100 continue.
  // Verify that connection was disconnected and appropriate counters were set.
  auto request2 = Http2Frame::makeRequest(
      Http2Frame::makeClientStreamId(1), "host", "/test/long/url",
      {Http2Frame::Header("response_data_blocks", "0"), Http2Frame::Header("no_trailers", "0"),
       Http2Frame::Header("expect", "100-continue")});
  sendFrame(request2);

  // Wait for connection to be flooded with outbound HEADERS frame and disconnected.
  tcp_client_->waitForDisconnect();

  // If the server codec had incorrectly thrown an exception on flood detection it would cause
  // the entire upstream to be disconnected. Verify it is still active, and there are no destroyed
  // connections.
  ASSERT_EQ(1, test_server_->gauge("cluster.cluster_0.upstream_cx_active")->value());
  ASSERT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_cx_destroy")->value());
  // The second upstream request should be reset since it is disconnected when sending 100 continue
  // response
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.upstream_rq_tx_reset")->value());
  // Verify that the flood check was triggered
  EXPECT_EQ(1, test_server_->counter("http2.outbound_flood")->value());
}

// Verify that the server can detect flood triggered by a HEADERS frame from a decoder filter call
// to sendLocalReply().
// This test also verifies that RELEASE_ASSERT in the
// ConnectionImpl::StreamImpl::encodeHeadersBase() is not fired when it is called by the
// sendLocalReply() in the dispatching context.
TEST_P(Http2FloodMitigationTest, HeadersOverflowFromDecoderFilterSendLocalReply) {
  config_helper_.addConfigModifier(
      [&](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void {
        const std::string yaml_string = R"EOF(
name: send_local_reply_filter
typed_config:
  "@type": type.googleapis.com/test.integration.filters.SetResponseCodeFilterConfig
  prefix: "/call_send_local_reply"
  code: 404
  )EOF";
        TestUtility::loadFromYaml(yaml_string, *hcm.add_http_filters());
        // keep router the last
        auto size = hcm.http_filters_size();
        hcm.mutable_http_filters()->SwapElements(size - 2, size - 1);
      });

  // pre-fill one away from overflow
  prefillOutboundDownstreamQueue(AllFrameFloodLimit - 1);

  // At this point the outbound downstream frame queue should be 1 away from overflowing.
  // Make the SetResponseCodeFilterConfig decoder filter call sendLocalReply without body.
  // Verify that connection was disconnected and appropriate counters were set.
  auto request2 =
      Http2Frame::makeRequest(Http2Frame::makeClientStreamId(1), "host", "/call_send_local_reply");
  sendFrame(request2);

  // Wait for connection to be flooded with outbound HEADERS frame and disconnected.
  tcp_client_->waitForDisconnect();

  // Verify that the upstream connection is still alive.
  ASSERT_EQ(1, test_server_->gauge("cluster.cluster_0.upstream_cx_active")->value());
  ASSERT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_cx_destroy")->value());
  // Verify that the flood check was triggered
  EXPECT_EQ(1, test_server_->counter("http2.outbound_flood")->value());
}

// TODO(yanavlasov): add the same tests as above for the encoder filters.
// This is currently blocked by the https://github.com/envoyproxy/envoy/pull/13256

// Verify that the server can detect flood of response METADATA frames
TEST_P(Http2FloodMitigationTest, Metadata) {
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    RELEASE_ASSERT(bootstrap.mutable_static_resources()->clusters_size() >= 1, "");
    ConfigHelper::HttpProtocolOptions protocol_options;
    protocol_options.mutable_explicit_http_config()
        ->mutable_http2_protocol_options()
        ->set_allow_metadata(true);
    ConfigHelper::setProtocolOptions(*bootstrap.mutable_static_resources()->mutable_clusters(0),
                                     protocol_options);
  });
  config_helper_.addConfigModifier(
      [&](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void { hcm.mutable_http2_protocol_options()->set_allow_metadata(true); });

  // pre-fill one away from overflow
  prefillOutboundDownstreamQueue(AllFrameFloodLimit - 1);

  // Send second request which should trigger response with METADATA frame.
  auto metadata_map_vector_ptr = std::make_unique<Http::MetadataMapVector>();
  Http::MetadataMap metadata_map = {
      {"header_key1", "header_value1"},
      {"header_key2", "header_value2"},
  };
  auto metadata_map_ptr = std::make_unique<Http::MetadataMap>(metadata_map);
  metadata_map_vector_ptr->push_back(std::move(metadata_map_ptr));
  static_cast<AutonomousUpstream*>(fake_upstreams_.front().get())
      ->setPreResponseHeadersMetadata(std::move(metadata_map_vector_ptr));

  // Verify that connection was disconnected and appropriate counters were set.
  auto request2 = Http2Frame::makeRequest(
      Http2Frame::makeClientStreamId(1), "host", "/test/long/url",
      {Http2Frame::Header("response_data_blocks", "0"), Http2Frame::Header("no_trailers", "0")});
  sendFrame(request2);

  // Wait for connection to be flooded with outbound METADATA frame and disconnected.
  tcp_client_->waitForDisconnect();

  // If the server codec had incorrectly thrown an exception on flood detection it would cause
  // the entire upstream to be disconnected. Verify it is still active, and there are no destroyed
  // connections.
  ASSERT_EQ(1, test_server_->gauge("cluster.cluster_0.upstream_cx_active")->value());
  ASSERT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_cx_destroy")->value());
  // Verify that the flood check was triggered
  EXPECT_EQ(1, test_server_->counter("http2.outbound_flood")->value());
}

// Verify that the server can detect flood of response trailers.
TEST_P(Http2FloodMitigationTest, Trailers) {
  // Set large buffer limits so the test is not affected by the flow control.
  config_helper_.setBufferLimits(1024 * 1024 * 1024, 1024 * 1024 * 1024);
  autonomous_upstream_ = true;
  autonomous_allow_incomplete_streams_ = true;
  beginSession();

  // Do not read from the socket and send request that causes autonomous upstream
  // to respond with 999 DATA frames and trailers. The Http2FloodMitigationTest::beginSession()
  // sets 1000 flood limit for all frame types. Including 1 HEADERS response frame
  // 999 DATA frames and trailers should trigger flood protection.
  // Simulate TCP push back on the Envoy's downstream network socket, so that outbound frames start
  // to accumulate in the transport socket buffer.
  write_matcher_->setWriteReturnsEagain();

  static_cast<AutonomousUpstream*>(fake_upstreams_.front().get())
      ->setResponseTrailers(std::make_unique<Http::TestResponseTrailerMapImpl>(
          Http::TestResponseTrailerMapImpl({{"foo", "bar"}})));

  const auto request =
      Http2Frame::makeRequest(Http2Frame::makeClientStreamId(0), "host", "/test/long/url",
                              {Http2Frame::Header("response_data_blocks", "999")});
  sendFrame(request);

  // Wait for connection to be flooded with outbound trailers and disconnected.
  tcp_client_->waitForDisconnect();

  // If the server codec had incorrectly thrown an exception on flood detection it would cause
  // the entire upstream to be disconnected. Verify it is still active, and there are no destroyed
  // connections.
  ASSERT_EQ(1, test_server_->gauge("cluster.cluster_0.upstream_cx_active")->value());
  ASSERT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_cx_destroy")->value());
  // Verify that the flood check was triggered
  EXPECT_EQ(1, test_server_->counter("http2.outbound_flood")->value());
}

// TODO(yanavlasov): add tests for WINDOW_UPDATE overflow from the router filter. These tests need
// missing support for write resumption from test sockets that were forced to return EAGAIN by the
// test.

// Verify that the server can detect flood of RST_STREAM frames.
TEST_P(Http2FloodMitigationTest, RST_STREAM) {
#ifdef ENVOY_ENABLE_UHV
  // TODO(#27541): the invalid frame that used to cause Envoy to send only RST_STREAM now causes
  // Envoy to also send 400 in UHV mode (it is allowed by RFC). The test needs to be fixed to make
  // server only send RST_STREAM.
  if (std::get<1>(GetParam()) == Http2Impl::Oghttp2) {
    return;
  }
#endif
  // Use invalid HTTP headers to trigger sending RST_STREAM frames.
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) -> void {
        hcm.mutable_http2_protocol_options()
            ->mutable_override_stream_error_on_invalid_http_message()
            ->set_value(true);
      });
  beginSession();

  uint32_t stream_index = 0;
  auto request =
      Http::Http2::Http2Frame::makeMalformedRequest(Http2Frame::makeClientStreamId(stream_index));
  sendFrame(request);
  auto response = readFrame();
  // Make sure we've got RST_STREAM from the server
  EXPECT_EQ(Http2Frame::Type::RstStream, response.type());

  // Simulate TCP push back on the Envoy's downstream network socket, so that outbound frames start
  // to accumulate in the transport socket buffer.
  write_matcher_->setWriteReturnsEagain();

  for (++stream_index; stream_index < ControlFrameFloodLimit + 2; ++stream_index) {
    request =
        Http::Http2::Http2Frame::makeMalformedRequest(Http2Frame::makeClientStreamId(stream_index));
    sendFrame(request);
  }
  tcp_client_->waitForDisconnect();
  EXPECT_EQ(1, test_server_->counter("http2.outbound_control_flood")->value());
  EXPECT_EQ(1,
            test_server_->counter("http.config_test.downstream_cx_delayed_close_timeout")->value());
}

// Verify detection of flood by the RST_STREAM frame sent on pending flush timeout
TEST_P(Http2FloodMitigationTest, RstStreamOverflowOnPendingFlushTimeout) {
  // Shorten only the pending flush timer. A short stream_idle_timeout would also apply to the
  // pre-fill stream and fire if its upstream response is slow to start.
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        constexpr uint64_t FlushTimeoutMs = 400;
        hcm.mutable_stream_flush_timeout()->set_nanos(FlushTimeoutMs * 1000 * 1000);
      });

  // Pending flush timer is started when upstream response has completed but there is no window to
  // send DATA downstream. The test downstream client does not update WINDOW and as such Envoy will
  // use the default 65535 bytes. First, pre-fill outbound queue with 65 byte frames, which should
  // consume 65 * 997 = 64805 bytes of downstream connection window.
  prefillOutboundDownstreamQueue(AllFrameFloodLimit - 3, 65);

  // At this point the outbound downstream frame queue should be 3 away from overflowing with 730
  // byte window. Make response to be 1 DATA frame with 1024 payload. This should overflow the
  // available downstream window and start pending flush timer. Envoy proxies 2 frames downstream,
  // HEADERS and partial DATA frame, which makes the frame queue 1 away from overflow.
  const auto request2 = Http2Frame::makeRequest(
      Http2Frame::makeClientStreamId(1), "host", "/test/long/url",
      {Http2Frame::Header("response_data_blocks", "1"),
       Http2Frame::Header("response_size_bytes", "1024"), Http2Frame::Header("no_trailers", "0")});
  sendFrame(request2);

  // Pending flush timer sends RST_STREAM frame which should overflow outbound frame queue and
  // disconnect the connection.
  tcp_client_->waitForDisconnect();

  // Verify that the flood check was triggered
  EXPECT_EQ(1, test_server_->counter("http2.outbound_flood")->value());
  // Verify that pending flush timeout was hit
  EXPECT_EQ(1, test_server_->counter("http2.tx_flush_timeout")->value());
}

// Verify detection of frame flood when sending second GOAWAY frame on drain timeout
TEST_P(Http2FloodMitigationTest, GoAwayOverflowOnDrainTimeout) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* drain_time_out = hcm.mutable_drain_timeout();
        std::chrono::milliseconds timeout(1000);
        auto seconds = std::chrono::duration_cast<std::chrono::seconds>(timeout);
        drain_time_out->set_seconds(seconds.count());

        auto* http_protocol_options = hcm.mutable_common_http_protocol_options();
        auto* idle_time_out = http_protocol_options->mutable_idle_timeout();
        idle_time_out->set_seconds(seconds.count());
      });
  // pre-fill two away from overflow
  prefillOutboundDownstreamQueue(AllFrameFloodLimit - 2);

  // connection idle timeout will send first GOAWAY frame and start drain timer
  // drain timeout will send second GOAWAY frame which should trigger flood protection
  // Wait for connection to be flooded with outbound GOAWAY frame and disconnected.
  tcp_client_->waitForDisconnect();

  // Verify that the flood check was triggered
  EXPECT_EQ(1, test_server_->counter("http2.outbound_flood")->value());
}

// Verify detection of overflowing outbound frame queue with the GOAWAY frames sent after the
// downstream idle connection timeout disconnects the connection.
// The test verifies protocol constraint violation handling in the
// Http2::ConnectionImpl::shutdownNotice() method.
TEST_P(Http2FloodMitigationTest, DownstreamIdleTimeoutTriggersFloodProtection) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* http_protocol_options = hcm.mutable_common_http_protocol_options();
        auto* idle_time_out = http_protocol_options->mutable_idle_timeout();
        std::chrono::milliseconds timeout(1000);
        auto seconds = std::chrono::duration_cast<std::chrono::seconds>(timeout);
        idle_time_out->set_seconds(seconds.count());
      });

  prefillOutboundDownstreamQueue(AllFrameFloodLimit - 1);
  tcp_client_->waitForDisconnect();

  EXPECT_EQ(1, test_server_->counter("http2.outbound_flood")->value());
  EXPECT_EQ(1, test_server_->counter("http.config_test.downstream_cx_idle_timeout")->value());
}

// Verify detection of overflowing outbound frame queue with the GOAWAY frames sent after the
// downstream connection duration timeout disconnects the connection.
// The test verifies protocol constraint violation handling in the
// Http2::ConnectionImpl::shutdownNotice() method.
TEST_P(Http2FloodMitigationTest, DownstreamConnectionDurationTimeoutTriggersFloodProtection) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* http_protocol_options = hcm.mutable_common_http_protocol_options();
        auto* max_connection_duration = http_protocol_options->mutable_max_connection_duration();
        std::chrono::milliseconds timeout(1000);
        auto seconds = std::chrono::duration_cast<std::chrono::seconds>(timeout);
        max_connection_duration->set_seconds(seconds.count());
      });
  // The duration timer runs from when the connection is made, so it also covers the pre-fill.
  // Do not wait to see the queue full: if the timer fires before the test thread has seen it, the
  // connection is already closed and the queue is empty again. The response and the GOAWAY are
  // one frame over the limit together, whichever is queued first.
  sendPrefillRequest(AllFrameFloodLimit - 1);
  tcp_client_->waitForDisconnect();

  EXPECT_EQ(1, test_server_->counter("http2.outbound_flood")->value());
  EXPECT_EQ(1,
            test_server_->counter("http.config_test.downstream_cx_max_duration_reached")->value());
}

// Verify detection of frame flood when sending GOAWAY frame during processing of response headers
// on a draining listener.
TEST_P(Http2FloodMitigationTest, GoawayOverflowDuringResponseWhenDraining) {
  // The test needs the next response to drain-close the connection. Under the default gradual
  // strategy the drain-close probability ramps from zero over the drain window, so ask for an
  // immediate drain instead of racing the ramp.
  drain_strategy_ = Server::DrainStrategy::Immediate;

  // pre-fill one away from overflow
  prefillOutboundDownstreamQueue(AllFrameFloodLimit - 1);

  triggerListenerDrain();

  // Send second request which should trigger Envoy to send GOAWAY (since it is in the draining
  // state) when processing response headers. Verify that connection was disconnected and
  // appropriate counters were set.
  auto request2 =
      Http2Frame::makeRequest(Http2Frame::makeClientStreamId(1), "host", "/test/long/url");
  sendFrame(request2);

  // Wait for connection to be flooded with outbound GOAWAY frame and disconnected.
  tcp_client_->waitForDisconnect();

  // Verify that the upstream connection is still alive.
  ASSERT_EQ(1, test_server_->gauge("cluster.cluster_0.upstream_cx_active")->value());
  ASSERT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_cx_destroy")->value());
  // Verify that the flood check was triggered
  EXPECT_EQ(1, test_server_->counter("http2.outbound_flood")->value());
  EXPECT_EQ(1, test_server_->counter("http.config_test.downstream_cx_drain_close")->value());
}

// Verify detection of frame flood when sending GOAWAY frame during call to sendLocalReply()
// from decoder filter on a draining listener.
TEST_P(Http2FloodMitigationTest, GoawayOverflowFromDecoderFilterSendLocalReplyWhenDraining) {
  config_helper_.addConfigModifier(
      [&](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void {
        const std::string yaml_string = R"EOF(
name: send_local_reply_filter
typed_config:
  "@type": type.googleapis.com/test.integration.filters.SetResponseCodeFilterConfig
  prefix: "/call_send_local_reply"
  code: 404
  )EOF";
        TestUtility::loadFromYaml(yaml_string, *hcm.add_http_filters());
        // keep router the last
        auto size = hcm.http_filters_size();
        hcm.mutable_http_filters()->SwapElements(size - 2, size - 1);
      });

  // As in GoawayOverflowDuringResponseWhenDraining, drain immediately so that the next response
  // reliably drain-closes the connection.
  drain_strategy_ = Server::DrainStrategy::Immediate;

  // pre-fill one away from overflow
  prefillOutboundDownstreamQueue(AllFrameFloodLimit - 1);

  triggerListenerDrain();

  // At this point the outbound downstream frame queue should be 1 away from overflowing.
  // Make the SetResponseCodeFilterConfig decoder filter call sendLocalReply without body which
  // should trigger Envoy to send GOAWAY (since it is in the draining state) when processing
  // sendLocalReply() headers. Verify that connection was disconnected and appropriate counters were
  // set.
  auto request2 =
      Http2Frame::makeRequest(Http2Frame::makeClientStreamId(1), "host", "/call_send_local_reply");
  sendFrame(request2);

  // Wait for connection to be flooded with outbound GOAWAY frame and disconnected.
  tcp_client_->waitForDisconnect();

  // Verify that the upstream connection is still alive.
  ASSERT_EQ(1, test_server_->gauge("cluster.cluster_0.upstream_cx_active")->value());
  ASSERT_EQ(0, test_server_->counter("cluster.cluster_0.upstream_cx_destroy")->value());
  // Verify that the flood check was triggered
  EXPECT_EQ(1, test_server_->counter("http2.outbound_flood")->value());
  EXPECT_EQ(1, test_server_->counter("http.config_test.downstream_cx_drain_close")->value());
}

// Verify that the server can detect flooding by the RST_STREAM on when upstream disconnects
// before sending response headers.
TEST_P(Http2FloodMitigationTest, RstStreamOnUpstreamRemoteCloseBeforeResponseHeaders) {
  // pre-fill 3 away from overflow
  prefillOutboundDownstreamQueue(AllFrameFloodLimit - 3);

  // Start second request.
  auto request2 =
      Http2Frame::makePostRequest(Http2Frame::makeClientStreamId(1), "host", "/test/long/url");
  sendFrame(request2);

  // Wait for it to be proxied
  test_server_->waitForCounter("cluster.cluster_0.upstream_rq_total", Ge(2));

  // Disconnect upstream connection. Since there no response headers were sent yet the router
  // filter will send 503 with body and then RST_STREAM. With these 3 frames the downstream outbound
  // frame queue should overflow.
  ASSERT_TRUE(static_cast<AutonomousUpstream*>(fake_upstreams_.front().get())->closeConnection(0));

  // Wait for connection to be flooded with outbound RST_STREAM frame and disconnected.
  tcp_client_->waitForDisconnect();

  ASSERT_EQ(1, test_server_->counter("cluster.cluster_0.upstream_cx_destroy")->value());
  // Verify that the flood check was triggered
  EXPECT_EQ(1, test_server_->counter("http2.outbound_flood")->value());
}

// Verify that the server can detect flooding by the RST_STREAM on stream idle timeout
// after sending response headers.
TEST_P(Http2FloodMitigationTest, RstStreamOnStreamIdleTimeoutAfterResponseHeaders) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* stream_idle_timeout = hcm.mutable_stream_idle_timeout();
        std::chrono::milliseconds timeout(1000);
        auto seconds = std::chrono::duration_cast<std::chrono::seconds>(timeout);
        stream_idle_timeout->set_seconds(seconds.count());
      });
  // pre-fill 2 away from overflow
  prefillOutboundDownstreamQueue(AllFrameFloodLimit - 2);

  // Start second request, which should result in response headers to be sent but the stream kept
  // open.
  auto request2 = Http2Frame::makeRequest(
      Http2Frame::makeClientStreamId(1), "host", "/test/long/url",
      {Http2Frame::Header("response_data_blocks", "0"), Http2Frame::Header("no_end_stream", "0")});
  sendFrame(request2);

  // Wait for stream idle timeout to send RST_STREAM. With the response headers frame from the
  // second response the downstream outbound frame queue should overflow.
  tcp_client_->waitForDisconnect();

  EXPECT_EQ(1, test_server_->counter("http2.outbound_flood")->value());
  EXPECT_EQ(1, test_server_->counter("http.config_test.downstream_rq_idle_timeout")->value());
}

// Verify detection of overflowing outbound frame queue with the PING frames sent by the keep alive
// timer. The test verifies protocol constraint violation handling in the
// Http2::ConnectionImpl::sendKeepalive() method.
TEST_P(Http2FloodMitigationTest, KeepAliveTimerTriggersFloodProtection) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* keep_alive = hcm.mutable_http2_protocol_options()->mutable_connection_keepalive();
        keep_alive->mutable_interval()->set_seconds(1 * TIMEOUT_FACTOR);
        keep_alive->mutable_timeout()->set_seconds(2 * TIMEOUT_FACTOR);
      });

  prefillOutboundDownstreamQueue(AllFrameFloodLimit - 1);
  tcp_client_->waitForDisconnect();

  EXPECT_EQ(1, test_server_->counter("http2.outbound_flood")->value());
}

// Verify that the server stop reading downstream connection on protocol error.
TEST_P(Http2FloodMitigationTest, TooManyStreams) {
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) -> void {
        hcm.mutable_http2_protocol_options()->mutable_max_concurrent_streams()->set_value(2);
      });
  autonomous_upstream_ = true;
  beginSession();
  // To prevent Envoy from closing client streams the upstream connection needs to push back on
  // writing by the upstream server. In this case Envoy will not see upstream responses and will
  // keep client streams open, eventually maxing them out and causing client connection to be
  // closed.
  write_matcher_->setSourcePort(fake_upstreams_[0]->localAddress()->ip()->port());

  // Exceed the number of streams allowed by the server. The server should stop reading from the
  // client.
  floodServer("host", "/test/long/url", Http2Frame::ResponseStatus::Ok, "", 3);
}

TEST_P(Http2FloodMitigationTest, EmptyHeaders) {
  config_helper_.addConfigModifier(
      [&](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void {
        hcm.mutable_http2_protocol_options()
            ->mutable_max_consecutive_inbound_frames_with_empty_payload()
            ->set_value(0);
      });
  beginSession();

  const auto request = Http2Frame::makeEmptyHeadersFrame(Http2Frame::makeClientStreamId(0));
  sendFrame(request);

  tcp_client_->waitForDisconnect();

  EXPECT_EQ(1, test_server_->counter("http2.inbound_empty_frames_flood")->value());
  EXPECT_EQ(1,
            test_server_->counter("http.config_test.downstream_cx_delayed_close_timeout")->value());
}

TEST_P(Http2FloodMitigationTest, EmptyHeadersContinuation) {
  useAccessLog("%RESPONSE_FLAGS% %RESPONSE_CODE_DETAILS%");
  beginSession();

  const uint32_t request_stream_id = Http2Frame::makeClientStreamId(0);
  auto request = Http2Frame::makeEmptyHeadersFrame(request_stream_id);
  sendFrame(request);

  for (int i = 0; i < 2; i++) {
    request = Http2Frame::makeEmptyContinuationFrame(request_stream_id);
    sendFrame(request);
  }

  tcp_client_->waitForDisconnect();

  EXPECT_THAT(waitForAccessLog(access_log_name_), HasSubstr("http2.inbound_empty_frames_flood"));
  EXPECT_EQ(1, test_server_->counter("http2.inbound_empty_frames_flood")->value());
  EXPECT_EQ(1,
            test_server_->counter("http.config_test.downstream_cx_delayed_close_timeout")->value());
}

TEST_P(Http2FloodMitigationTest, EmptyData) {
  useAccessLog("%RESPONSE_FLAGS% %RESPONSE_CODE_DETAILS%");
  beginSession();

  const uint32_t request_stream_id = Http2Frame::makeClientStreamId(0);
  auto request = Http2Frame::makePostRequest(request_stream_id, "host", "/");
  sendFrame(request);

  for (int i = 0; i < 2; i++) {
    request = Http2Frame::makeEmptyDataFrame(request_stream_id);
    sendFrame(request);
  }

  tcp_client_->waitForDisconnect();

  EXPECT_THAT(waitForAccessLog(access_log_name_), HasSubstr("http2.inbound_empty_frames_flood"));
  EXPECT_EQ(1, test_server_->counter("http2.inbound_empty_frames_flood")->value());
  EXPECT_EQ(1,
            test_server_->counter("http.config_test.downstream_cx_delayed_close_timeout")->value());
}

TEST_P(Http2FloodMitigationTest, PriorityIdleStream) {
  beginSession();

  floodServer(Http2Frame::makePriorityFrame(Http2Frame::makeClientStreamId(0),
                                            Http2Frame::makeClientStreamId(1)),
              "http2.inbound_priority_frames_flood",
              Http2::Utility::OptionsLimits::DEFAULT_MAX_INBOUND_PRIORITY_FRAMES_PER_STREAM + 1);
}

TEST_P(Http2FloodMitigationTest, PriorityOpenStream) {
  beginSession();

  // Open stream.
  const uint32_t request_stream_id = Http2Frame::makeClientStreamId(0);
  const auto request = Http2Frame::makeRequest(request_stream_id, "host", "/");
  sendFrame(request);

  floodServer(Http2Frame::makePriorityFrame(request_stream_id, Http2Frame::makeClientStreamId(1)),
              "http2.inbound_priority_frames_flood",
              Http2::Utility::OptionsLimits::DEFAULT_MAX_INBOUND_PRIORITY_FRAMES_PER_STREAM * 2 +
                  1);
}

TEST_P(Http2FloodMitigationTest, PriorityClosedStream) {
  autonomous_upstream_ = true;
  beginSession();

  // Open stream.
  const uint32_t request_stream_id = Http2Frame::makeClientStreamId(0);
  const auto request = Http2Frame::makeRequest(request_stream_id, "host", "/");
  sendFrame(request);
  // Reading response marks this stream as closed in nghttp2.
  auto frame = readFrame();
  EXPECT_EQ(Http2Frame::Type::Headers, frame.type());

  floodServer(Http2Frame::makePriorityFrame(request_stream_id, Http2Frame::makeClientStreamId(1)),
              "http2.inbound_priority_frames_flood",
              Http2::Utility::OptionsLimits::DEFAULT_MAX_INBOUND_PRIORITY_FRAMES_PER_STREAM * 2 +
                  1);
}

TEST_P(Http2FloodMitigationTest, PriorityFloodBypassAttempt) {
  autonomous_upstream_ = true;
  beginSession();

  const uint32_t num_streams = 10;

  // Open and close multiple streams to inflate opened_streams_ counter.
  for (uint32_t i = 0; i < num_streams; ++i) {
    const uint32_t stream_id = Http2Frame::makeClientStreamId(i);
    sendFrame(Http2Frame::makeRequest(
        stream_id, "host", "/",
        {Http2Frame::Header("response_data_blocks", "0"), Http2Frame::Header("no_trailers", "1")}));
    // Read response to close the stream.
    auto frame = readFrame();
    EXPECT_EQ(Http2Frame::Type::Headers, frame.type());
    EXPECT_TRUE(frame.endStream());
  }

  // opened_streams_ is 10
  // This test confirms that a PRIORITY flood is detected when detection is based on
  // active_streams instead of opened_streams.

  uint32_t num_priority_frames = 500;
  Http2Frame priority_frame = Http2Frame::makePriorityFrame(Http2Frame::makeClientStreamId(0),
                                                            Http2Frame::makeClientStreamId(1));
  auto buf = serializeFrames(priority_frame, num_priority_frames);

  ASSERT_TRUE(tcp_client_->write({buf.begin(), buf.end()}, false, false));

  tcp_client_->waitForDisconnect();

  // Verify that the flood is correctly detected.
  EXPECT_EQ(1, test_server_->counter("http2.inbound_priority_frames_flood")->value());
}

TEST_P(Http2FloodMitigationTest, PriorityFloodRollbackVerified) {
  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.http2_flood_protection_active_streams", "false");
  autonomous_upstream_ = true;
  beginSession();

  const uint32_t num_streams = 10;

  // Open and close multiple streams to inflate opened_streams_ counter.
  for (uint32_t i = 0; i < num_streams; ++i) {
    const uint32_t stream_id = Http2Frame::makeClientStreamId(i);
    sendFrame(Http2Frame::makeRequest(
        stream_id, "host", "/",
        {Http2Frame::Header("response_data_blocks", "0"), Http2Frame::Header("no_trailers", "1")}));
    // Read response to close the stream.
    auto frame = readFrame();
    EXPECT_EQ(Http2Frame::Type::Headers, frame.type());
    EXPECT_TRUE(frame.endStream());
  }

  // With the guard OFF, the limit is based on cumulative opened_streams (10).
  // Allowance: 100 * (1 + 10) = 1100.
  // We send 500 frames; they should be ACCEPTED.

  uint32_t num_priority_frames = 500;
  Http2Frame priority_frame = Http2Frame::makePriorityFrame(Http2Frame::makeClientStreamId(0),
                                                            Http2Frame::makeClientStreamId(1));
  auto buf = serializeFrames(priority_frame, num_priority_frames);

  ASSERT_TRUE(tcp_client_->write({buf.begin(), buf.end()}, false, false));

  // The connection should stay open.
  const uint32_t final_stream_id = Http2Frame::makeClientStreamId(num_streams);
  sendFrame(Http2Frame::makeRequest(final_stream_id, "host", "/"));
  auto frame2 = readFrame();
  EXPECT_EQ(Http2Frame::Type::Headers, frame2.type());

  EXPECT_TRUE(tcp_client_->connected());

  // Verify that no flood was detected.
  EXPECT_EQ(0, test_server_->counter("http2.inbound_priority_frames_flood")->value());
}

TEST_P(Http2FloodMitigationTest, WindowUpdateFloodBypassAttempt) {
  autonomous_upstream_ = true;
  beginSession();

  const uint32_t num_streams = 10;

  // Open and close multiple streams to inflate opened_streams_ counter.
  for (uint32_t i = 0; i < num_streams; ++i) {
    const uint32_t stream_id = Http2Frame::makeClientStreamId(i);
    sendFrame(Http2Frame::makeRequest(
        stream_id, "host", "/",
        {Http2Frame::Header("response_data_blocks", "0"), Http2Frame::Header("no_trailers", "1")}));
    // Read response to close the stream.
    auto frame = readFrame();
    EXPECT_EQ(Http2Frame::Type::Headers, frame.type());
    EXPECT_TRUE(frame.endStream());
  }

  // opened_streams_ is 10, but active_streams_ is 0.
  // Allowance: 5 + 2 * (0 + 10 * 0) = 5.
  // We send 10 frames; they should trigger flood protection.

  uint32_t num_window_update_frames = 10;
  Http2Frame window_update_frame = Http2Frame::makeWindowUpdateFrame(0, 1);
  auto buf = serializeFrames(window_update_frame, num_window_update_frames);

  ASSERT_TRUE(tcp_client_->write({buf.begin(), buf.end()}, false, false));

  tcp_client_->waitForDisconnect();

  // Verify that the flood is correctly detected.
  EXPECT_EQ(1, test_server_->counter("http2.inbound_window_update_frames_flood")->value());
}

TEST_P(Http2FloodMitigationTest, WindowUpdateFloodRollbackVerified) {
  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.http2_flood_protection_active_streams", "false");
  autonomous_upstream_ = true;
  beginSession();

  const uint32_t num_streams = 10;

  // Open and close multiple streams to inflate opened_streams_ counter.
  for (uint32_t i = 0; i < num_streams; ++i) {
    const uint32_t stream_id = Http2Frame::makeClientStreamId(i);
    sendFrame(Http2Frame::makeRequest(
        stream_id, "host", "/",
        {Http2Frame::Header("response_data_blocks", "0"), Http2Frame::Header("no_trailers", "1")}));
    // Read response to close the stream.
    auto frame = readFrame();
    EXPECT_EQ(Http2Frame::Type::Headers, frame.type());
    EXPECT_TRUE(frame.endStream());
  }

  // With the guard OFF, the limit is based on cumulative opened_streams (10).
  // Allowance: 5 + 2 * (10 + 10 * 0) = 25.
  // We send 10 frames; they should be ACCEPTED.

  uint32_t num_window_update_frames = 10;
  Http2Frame window_update_frame = Http2Frame::makeWindowUpdateFrame(0, 1);
  auto buf = serializeFrames(window_update_frame, num_window_update_frames);

  ASSERT_TRUE(tcp_client_->write({buf.begin(), buf.end()}, false, false));

  // The connection should stay open.
  const uint32_t final_stream_id = Http2Frame::makeClientStreamId(num_streams);
  sendFrame(Http2Frame::makeRequest(final_stream_id, "host", "/"));
  auto frame2 = readFrame();
  EXPECT_EQ(Http2Frame::Type::Headers, frame2.type());

  EXPECT_TRUE(tcp_client_->connected());

  // Verify that no flood was detected.
  EXPECT_EQ(0, test_server_->counter("http2.inbound_window_update_frames_flood")->value());
}

// Models a well-behaved client downloading a large response:
//   1. The client advertises SETTINGS_MAX_FRAME_SIZE = 1 MiB and an initial stream window of 0
//      (it is not ready to read yet), so Envoy buffers the whole 1 MiB response.
//   2. The client opens its receive window (stream and connection) to 1 MiB and Envoy flushes the
//      buffered body. How it is framed depends on the codec:
//        - nghttp2 caps DATA frames at 16 KiB (NGHTTP2_DATA_PAYLOADLEN) => 64 DATA frames.
//        - oghttp2 honors the peer's SETTINGS_MAX_FRAME_SIZE          =>  1 DATA frame.
//   3. The application consumes the body in 4 KiB reads and the client replenishes Envoy's send
//      window with a WINDOW_UPDATE after every read (256 WINDOW_UPDATE frames).
//
// ProtocolConstraints allows 5 + 2 * (streams + 10 * outbound_data_frames) inbound WINDOW_UPDATE
// frames, i.e. ~1285 for nghttp2 but only ~25 for oghttp2, so with oghttp2 legitimate flow-control
// replenishment is misclassified as a WINDOW_UPDATE flood and the connection is terminated.
TEST_P(Http2FloodMitigationTest, WindowUpdateAfterLargeResponseRealisticClient) {
  constexpr uint32_t kResponseSize = 1024 * 1024; // 1 MiB response body.

  // Let Envoy buffer the entire response without hitting watermarks, so that DATA frame sizing is
  // determined only by the codec and the client's advertised flow-control windows.
  config_helper_.setBufferLimits(/*upstream_buffer_limit=*/kResponseSize,
                                 /*downstream_buffer_limit=*/kResponseSize);
  autonomous_upstream_ = true;

  // Client advertises SETTINGS_MAX_FRAME_SIZE = 1 MiB.
  beginSession(Http2Frame::makeSettingsFrame(
      Http2Frame::SettingsFlags::None,
      {{static_cast<uint16_t>(Http2Frame::Setting::MaxFrameSize), kResponseSize},
       {static_cast<uint16_t>(Http2Frame::Setting::InitialWindowSize), 0}}));

  // Envoy proxies the client's request (headers included) to the upstream.
  // The extra headers are test-only instructions for the autonomous (fake) upstream.
  const uint32_t stream_id = Http2Frame::makeClientStreamId(0);
  sendFrame(Http2Frame::makeRequest(
      stream_id, "host", "/",
      {Http2Frame::Header(AutonomousStream::RESPONSE_SIZE_BYTES, absl::StrCat(kResponseSize)),
       Http2Frame::Header(AutonomousStream::NO_TRAILERS, "1")}));

  // Response HEADERS are not subject to flow control.
  Http2Frame headers = readFrame();
  ASSERT_EQ(Http2Frame::Type::Headers, headers.type());
  EXPECT_EQ(Http2Frame::ResponseStatus::Ok, headers.responseStatus());
  EXPECT_FALSE(headers.endStream());

  // Wait until the full 1 MiB body is sitting in the downstream codec's send buffer waiting for the
  // client's window to open. upstream_rq_completed is charged when the response headers arrive, so
  // it says nothing about how much of the body has been proxied.
  test_server_->waitForGauge("http2.pending_send_bytes", Eq(kResponseSize));

  // The client is ready to read: grow the connection window (65,535 bytes initially per RFC 9113)
  // and open the stream window to 1 MiB.
  sendFrame(Http2Frame::makeWindowUpdateFrame(0, kResponseSize));
  sendFrame(Http2Frame::makeWindowUpdateFrame(stream_id, kResponseSize));

  // Receive the response body as framed by Envoy's codec.
  uint32_t data_frames = 0;
  uint64_t body_bytes = 0;
  bool end_stream = false;

  // Client's HTTP/2 layer receives DATA frames until END_STREAM, recording how Envoy framed the
  // body. The application hasn't consumed anything yet, so no WINDOW_UPDATE frames are sent here.
  while (!end_stream) {
    ASSERT_TRUE(tcp_client_->waitForData(Http2Frame::HeaderSize));
    Http2Frame frame = readFrame();
    ASSERT_EQ(Http2Frame::Type::Data, frame.type());
    ++data_frames;
    body_bytes += frame.payloadSize();
    end_stream = frame.endStream();
    ASSERT_LE(body_bytes, kResponseSize);
  }
  // Client asked for max 1 MiB, Envoy sent 1 MiB.
  EXPECT_EQ(kResponseSize, body_bytes);

  const bool is_oghttp2 = std::get<1>(GetParam()) == Http2Impl::Oghttp2;
  const bool cap_data_frames = Runtime::runtimeFeatureEnabled(
      "envoy.reloadable_features.http2_oghttp2_cap_data_frame_payload");
  if (is_oghttp2 && !cap_data_frames) {
    // Frame size = min(connection window, stream window, peer SETTINGS_MAX_FRAME_SIZE) = 1 MiB.
    EXPECT_EQ(1, data_frames);
  } else {
    // The peer's SETTINGS_MAX_FRAME_SIZE is ignored; DATA frames are capped at 16 KiB.
    EXPECT_EQ(kResponseSize / (16 * 1024), data_frames);
  }

  // Verify the connection is still open, as seen by both the client and Envoy.
  EXPECT_TRUE(tcp_client_->connected());
  EXPECT_EQ(1, test_server_->gauge("http.config_test.downstream_cx_active")->value());
  // Verify the stream is closed.
  test_server_->waitForGauge("http2.streams_active", Eq(0));

  constexpr uint32_t kClientReadSize = 4 * 1024; // Application consumes 4 KiB per read.

  // The application consumes the body 4 KiB at a time. After each read the client returns the
  // consumed bytes to Envoy with a connection-level WINDOW_UPDATE (the stream is already closed so
  // there is no stream-level window left to replenish).
  const std::string window_update(Http2Frame::makeWindowUpdateFrame(0, kClientReadSize));
  for (uint32_t i = 0; i < (kResponseSize / kClientReadSize) && tcp_client_->connected(); ++i) {
    if (!tcp_client_->write(window_update, false, false)) {
      break;
    }
  }

  if (is_oghttp2 && !cap_data_frames) {
    // Legitimate flow-control replenishment is misclassified as a WINDOW_UPDATE flood and Envoy
    // terminates the connection.
    tcp_client_->waitForDisconnect();
    EXPECT_EQ(1, test_server_->counter("http2.inbound_window_update_frames_flood")->value());
    test_server_->waitForCounter("http.config_test.downstream_cx_delayed_close_timeout", Eq(1));
  } else {
    // The connection stays healthy: another request on the same connection succeeds.
    sendFrame(
        Http2Frame::makeRequest(Http2Frame::makeClientStreamId(1), "host", "/",
                                {Http2Frame::Header(AutonomousStream::RESPONSE_DATA_BLOCKS, "0"),
                                 Http2Frame::Header(AutonomousStream::NO_TRAILERS, "1")}));
    auto response = readFrame();
    EXPECT_EQ(Http2Frame::Type::Headers, response.type());
    EXPECT_TRUE(response.endStream());
    EXPECT_TRUE(tcp_client_->connected());
    EXPECT_EQ(0, test_server_->counter("http2.inbound_window_update_frames_flood")->value());
    tcp_client_->close();
  }
}

TEST_P(Http2FloodMitigationTest, WindowUpdate) {
  beginSession();

  // Open stream.
  const uint32_t request_stream_id = Http2Frame::makeClientStreamId(0);
  const auto request = Http2Frame::makeRequest(request_stream_id, "host", "/");
  sendFrame(request);

  // See the limit formula in the
  // `Envoy::Http::Http2::ProtocolConstraints::checkInboundFrameLimits()' method.
  constexpr uint32_t max_allowed =
      5 + 2 * (1 + Http2::Utility::OptionsLimits::
                           DEFAULT_MAX_INBOUND_WINDOW_UPDATE_FRAMES_PER_DATA_FRAME_SENT *
                       0 /* 0 DATA frames */);
  floodServer(Http2Frame::makeWindowUpdateFrame(request_stream_id, 1),
              "http2.inbound_window_update_frames_flood", max_allowed + 1);
}

// Verify that the HTTP/2 connection is terminated upon receiving invalid HEADERS frame.
TEST_P(Http2FloodMitigationTest, ZerolenHeader) {
  enableUhvRuntimeFeature();
  useAccessLog("%RESPONSE_FLAGS% %RESPONSE_CODE_DETAILS%");
  beginSession();

  // Send invalid request.
  const auto request = Http2Frame::makeMalformedRequestWithZerolenHeader(
      Http2Frame::makeClientStreamId(0), "host", "/");
  sendFrame(request);

  tcp_client_->waitForDisconnect();

  EXPECT_EQ(1, test_server_->counter("http2.rx_messaging_error")->value());
  EXPECT_EQ(1,
            test_server_->counter("http.config_test.downstream_cx_delayed_close_timeout")->value());
  EXPECT_THAT(waitForAccessLog(access_log_name_), HasSubstr("header"));
  // expect a downstream protocol error.
  EXPECT_THAT(waitForAccessLog(access_log_name_), HasSubstr("DPE"));
}

// Verify that only the offending stream is terminated upon receiving invalid HEADERS frame.
TEST_P(Http2FloodMitigationTest, ZerolenHeaderAllowed) {
#ifdef ENVOY_ENABLE_UHV
  // TODO(#27541): the invalid frame that used to cause Envoy to send only RST_STREAM now causes
  // Envoy to also send 400 in UHV mode (it is allowed by RFC). The test needs to be fixed to make
  // server only send RST_STREAM.
  if (std::get<1>(GetParam()) == Http2Impl::Oghttp2) {
    return;
  }
#endif
  useAccessLog("%RESPONSE_FLAGS% %RESPONSE_CODE_DETAILS%");
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) -> void {
        hcm.mutable_http2_protocol_options()
            ->mutable_override_stream_error_on_invalid_http_message()
            ->set_value(true);
      });
  autonomous_upstream_ = true;
  beginSession();

  // Send invalid request.
  uint32_t request_idx = 0;
  auto request = Http2Frame::makeMalformedRequestWithZerolenHeader(
      Http2Frame::makeClientStreamId(request_idx), "host", "/");
  sendFrame(request);
  // Make sure we've got RST_STREAM from the server.
  auto response = readFrame();
  EXPECT_EQ(Http2Frame::Type::RstStream, response.type());

  // Send valid request using the same connection.
  request_idx++;
  request = Http2Frame::makeRequest(Http2Frame::makeClientStreamId(request_idx), "host", "/");
  sendFrame(request);
  response = readFrame();
  EXPECT_EQ(Http2Frame::Type::Headers, response.type());
  EXPECT_EQ(Http2Frame::ResponseStatus::Ok, response.responseStatus());

  tcp_client_->close();

  EXPECT_EQ(1, test_server_->counter("http2.rx_messaging_error")->value());
  EXPECT_EQ(0,
            test_server_->counter("http.config_test.downstream_cx_delayed_close_timeout")->value());
  // expect Downstream Protocol Error
  EXPECT_THAT(waitForAccessLog(access_log_name_, 0, true), HasSubstr("header"));
  EXPECT_THAT(waitForAccessLog(access_log_name_, 0, true), HasSubstr("DPE"));
}

// Verify that the glitch score drains the connection with a GOAWAY at three quarters of its
// threshold, and closes it with a GOAWAY carrying ENHANCE_YOUR_CALM at the threshold.
TEST_P(Http2FloodMitigationTest, GlitchScoreDrainsThenCloses) {
#ifdef ENVOY_ENABLE_UHV
  // TODO(#27541): the UHV build answers the invalid request differently with oghttp2, as in the
  // zero length header test above.
  if (std::get<1>(GetParam()) == Http2Impl::Oghttp2) {
    return;
  }
#endif
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) -> void {
        auto* options = hcm.mutable_http2_protocol_options();
        options->mutable_override_stream_error_on_invalid_http_message()->set_value(true);
        options->mutable_glitch_threshold()->set_value(4);
        // Keep the drain sequence from closing the connection before the test reaches the
        // threshold.
        hcm.mutable_drain_timeout()->set_seconds(60);
      });
  beginSession();

  auto read32 = [](const Http2Frame& frame, size_t offset) -> uint32_t {
    const uint8_t* p = frame.data() + Http2Frame::HeaderSize + offset;
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
  };
  // Reads frames up to and including a GOAWAY frame.
  auto read_through_go_away = [this]() -> std::vector<Http2Frame> {
    std::vector<Http2Frame> frames;
    for (int i = 0; i < 10; ++i) {
      frames.push_back(readFrame());
      if (frames.back().type() == Http2Frame::Type::GoAway) {
        // oghttp2 adds opaque data after the error code.
        EXPECT_LE(8U, frames.back().payloadSize());
        return frames;
      }
    }
    ADD_FAILURE() << "no GOAWAY frame";
    return frames;
  };
  auto send_invalid_request = [this](uint32_t index) {
    sendFrame(Http2Frame::makeMalformedRequestWithZerolenHeader(
        Http2Frame::makeClientStreamId(index), "host", "/"));
  };

  // The drain score is (3 * 4 + 1) / 4 = 3.
  for (uint32_t i = 0; i < 2; ++i) {
    send_invalid_request(i);
    EXPECT_EQ(Http2Frame::Type::RstStream, readFrame().type());
  }
  EXPECT_EQ(0, test_server_->counter("http2.glitch_drain")->value());
  send_invalid_request(2);
  std::vector<Http2Frame> frames = read_through_go_away();
  EXPECT_EQ(static_cast<uint32_t>(Http2Frame::ErrorCode::NoError), read32(frames.back(), 4));
  test_server_->waitForCounter("http2.glitch_drain", Eq(1));
  EXPECT_EQ(0, test_server_->counter("http2.glitch_flood")->value());

  // The fourth invalid request reaches the threshold, so the valid request sent with it is refused,
  // and the GOAWAY names the invalid request's stream as the last one received.
  const uint32_t invalid_stream_id = Http2Frame::makeClientStreamId(3);
  const uint32_t refused_stream_id = Http2Frame::makeClientStreamId(4);
  const Http2Frame invalid_request =
      Http2Frame::makeMalformedRequestWithZerolenHeader(invalid_stream_id, "host", "/");
  const Http2Frame valid_request = Http2Frame::makeRequest(refused_stream_id, "host", "/");
  ASSERT_TRUE(tcp_client_->write(
      absl::StrCat(std::string(invalid_request), std::string(valid_request)), false, false));
  frames = read_through_go_away();
  bool refused = false;
  for (const Http2Frame& frame : frames) {
    if (frame.type() == Http2Frame::Type::RstStream && frame.streamId() == refused_stream_id) {
      EXPECT_EQ(static_cast<uint32_t>(Http2Frame::ErrorCode::RefusedStream), read32(frame, 0));
      refused = true;
    }
  }
  EXPECT_TRUE(refused);
  EXPECT_EQ(static_cast<uint32_t>(Http2Frame::ErrorCode::EnhanceYourCalm),
            read32(frames.back(), 4));
  EXPECT_EQ(invalid_stream_id, read32(frames.back(), 0) & 0x7fffffff);
  tcp_client_->waitForDisconnect();

  EXPECT_EQ(1, test_server_->counter("http2.glitch_drain")->value());
  EXPECT_EQ(1, test_server_->counter("http2.glitch_flood")->value());
  EXPECT_EQ(4, test_server_->counter("http2.rx_messaging_error")->value());
}

TEST_P(Http2FloodMitigationTest, UpstreamPingFlood) {
  initializeUpstreamFloodTest();
  floodClient(Http2Frame::makePingFrame(), ControlFrameFloodLimit + 1,
              "cluster.cluster_0.http2.outbound_control_flood");
}

TEST_P(Http2FloodMitigationTest, UpstreamSettings) {
  initializeUpstreamFloodTest();
  floodClient(Http2Frame::makeEmptySettingsFrame(), ControlFrameFloodLimit + 1,
              "cluster.cluster_0.http2.outbound_control_flood");
}

TEST_P(Http2FloodMitigationTest, UpstreamWindowUpdate) {
  initializeUpstreamFloodTest();
  constexpr uint32_t max_allowed =
      5 + 2 * (1 + Http2::Utility::OptionsLimits::
                           DEFAULT_MAX_INBOUND_WINDOW_UPDATE_FRAMES_PER_DATA_FRAME_SENT *
                       0 /* 0 DATA frames */);
  floodClient(Http2Frame::makeWindowUpdateFrame(0, 1), max_allowed + 1,
              "cluster.cluster_0.http2.inbound_window_update_frames_flood");
}

TEST_P(Http2FloodMitigationTest, UpstreamEmptyHeaders) {
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    RELEASE_ASSERT(bootstrap.mutable_static_resources()->clusters_size() >= 1, "");
    auto* cluster = bootstrap.mutable_static_resources()->mutable_clusters(0);

    ConfigHelper::HttpProtocolOptions protocol_options;
    protocol_options.mutable_explicit_http_config()
        ->mutable_http2_protocol_options()
        ->mutable_max_consecutive_inbound_frames_with_empty_payload()
        ->set_value(0);
    ConfigHelper::setProtocolOptions(*cluster, protocol_options);
  });
  initializeUpstreamFloodTest();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  auto* upstream = fake_upstreams_.front().get();
  auto buf = Http2Frame::makeEmptyHeadersFrame(Http2Frame::makeClientStreamId(0),
                                               Http2Frame::HeadersFlags::None);
  ASSERT_TRUE(upstream->rawWriteConnection(0, std::string(buf.begin(), buf.end())));

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("502", response->headers().getStatusValue());
  EXPECT_EQ(1,
            test_server_->counter("cluster.cluster_0.http2.inbound_empty_frames_flood")->value());
}

// Verify that the HTTP/2 connection is terminated upon receiving invalid HEADERS frame.
TEST_P(Http2FloodMitigationTest, UpstreamZerolenHeader) {
  enableUhvRuntimeFeature();
  initializeUpstreamFloodTest();
  // Send client request which will send an upstream request.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  // Send an upstream reply.
  auto* upstream = fake_upstreams_.front().get();
  const auto buf =
      Http2Frame::makeMalformedResponseWithZerolenHeader(Http2Frame::makeClientStreamId(0));
  ASSERT_TRUE(upstream->rawWriteConnection(0, std::string(buf.begin(), buf.end())));

  ASSERT_TRUE(response->waitForEndStream());
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());

  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.http2.rx_messaging_error")->value());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.upstream_cx_protocol_error")->value());
  EXPECT_EQ("502", response->headers().getStatusValue());
}

// Verify that the HTTP/2 connection is terminated upon receiving invalid HEADERS frame.
TEST_P(Http2FloodMitigationTest, UpstreamZerolenHeaderAllowed) {
  enableUhvRuntimeFeature();
  useAccessLog("%RESPONSE_FLAGS% %RESPONSE_CODE_DETAILS%");
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    RELEASE_ASSERT(bootstrap.mutable_static_resources()->clusters_size() >= 1, "");
    ConfigHelper::HttpProtocolOptions protocol_options;
    protocol_options.mutable_explicit_http_config()
        ->mutable_http2_protocol_options()
        ->mutable_override_stream_error_on_invalid_http_message()
        ->set_value(1);
    ConfigHelper::setProtocolOptions(*bootstrap.mutable_static_resources()->mutable_clusters(0),
                                     protocol_options);
  });
  initializeUpstreamFloodTest();

  // Send client request which will send an upstream request.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  // Send an upstream reply.
  auto* upstream = fake_upstreams_.front().get();
  const auto buf =
      Http2Frame::makeMalformedResponseWithZerolenHeader(Http2Frame::makeClientStreamId(0));
  ASSERT_TRUE(upstream->rawWriteConnection(0, std::string(buf.begin(), buf.end())));

  // Make sure upstream and downstream got RST_STREAM from the server.
  ASSERT_TRUE(upstream_request_->waitForReset());
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("502", response->headers().getStatusValue());

  // Send another request from downstream on the same connection, and make sure
  // a new request reaches upstream on its previous connection.
  auto response2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();
  const auto buf2 =
      Http2Frame::makeHeadersFrameWithStatus("200", Http2Frame::makeClientStreamId(1));
  ASSERT_TRUE(upstream->rawWriteConnection(0, std::string(buf2.begin(), buf2.end())));

  ASSERT_TRUE(response2->waitForEndStream());
  EXPECT_EQ("200", response2->headers().getStatusValue());

  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.http2.rx_messaging_error")->value());
  EXPECT_EQ(
      0,
      test_server_->counter("cluster.cluster_0.upstream_cx_destroy_local_with_active_rq")->value());
  // Expect a local reset due to upstream reset before a response.
  EXPECT_THAT(waitForAccessLog(access_log_name_, 0, true),
              HasSubstr("upstream_reset_before_response_started"));
  EXPECT_THAT(waitForAccessLog(access_log_name_, 0, true), HasSubstr("UPE"));
}

TEST_P(Http2FloodMitigationTest, UpstreamEmptyData) {
  initializeUpstreamFloodTest();

  // Send client request which will send an upstream request.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  // Start the response with a 200 status.
  auto* upstream = fake_upstreams_.front().get();
  Http2Frame buf = Http2Frame::makeHeadersFrameWithStatus("200", Http2Frame::makeClientStreamId(0),
                                                          Http2Frame::HeadersFlags::EndHeaders);
  ASSERT_TRUE(upstream->rawWriteConnection(0, std::string(buf.begin(), buf.end())));

  // Send empty data frames.
  for (int i = 0; i < 2; i++) {
    buf = Http2Frame::makeEmptyDataFrame(Http2Frame::makeClientStreamId(0));
    ASSERT_TRUE(upstream->rawWriteConnection(0, std::string(buf.begin(), buf.end())));
  }

  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  ASSERT_TRUE(response->waitForReset());
  EXPECT_EQ("200", response->headers().getStatusValue());
  EXPECT_EQ(1,
            test_server_->counter("cluster.cluster_0.http2.inbound_empty_frames_flood")->value());
}

TEST_P(Http2FloodMitigationTest, UpstreamEmptyHeadersContinuation) {
  initializeUpstreamFloodTest();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  auto* upstream = fake_upstreams_.front().get();
  Http2Frame buf = Http2Frame::makeEmptyHeadersFrame(Http2Frame::makeClientStreamId(0));
  ASSERT_TRUE(upstream->rawWriteConnection(0, std::string(buf.begin(), buf.end())));

  for (int i = 0; i < 2; i++) {
    buf = Http2Frame::makeEmptyContinuationFrame(Http2Frame::makeClientStreamId(0));
    ASSERT_TRUE(upstream->rawWriteConnection(0, std::string(buf.begin(), buf.end())));
  }

  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("502", response->headers().getStatusValue());
  EXPECT_EQ(1,
            test_server_->counter("cluster.cluster_0.http2.inbound_empty_frames_flood")->value());
}

TEST_P(Http2FloodMitigationTest, UpstreamPriorityNoOpenStreams) {
  initializeUpstreamFloodTest();
  floodClient(Http2Frame::makePriorityFrame(Http2Frame::makeClientStreamId(1),
                                            Http2Frame::makeClientStreamId(2)),
              Http2::Utility::OptionsLimits::DEFAULT_MAX_INBOUND_PRIORITY_FRAMES_PER_STREAM * 2 + 1,
              "cluster.cluster_0.http2.inbound_priority_frames_flood");
}

TEST_P(Http2FloodMitigationTest, UpstreamPriorityOneOpenStream) {
  initializeUpstreamFloodTest();
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  // Send response header, but keep the stream open. This should bump the number of OPEN streams
  // tracked by the upstream protocol constraints checker to 1.
  upstream_request_->encodeHeaders(default_response_headers_, false);

  auto buf = serializeFrames(
      Http2Frame::makePriorityFrame(Http2Frame::makeClientStreamId(0),
                                    Http2Frame::makeClientStreamId(1)),
      Http2::Utility::OptionsLimits::DEFAULT_MAX_INBOUND_PRIORITY_FRAMES_PER_STREAM * 2 + 1);

  auto* upstream = fake_upstreams_.front().get();
  ASSERT_TRUE(upstream->rawWriteConnection(0, std::string(buf.begin(), buf.end())));

  // Upstream connection should be disconnected
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  // Downstream client should get stream reset since upstream sent headers but did not complete the
  // stream
  ASSERT_TRUE(response->waitForReset());
  EXPECT_EQ(
      1, test_server_->counter("cluster.cluster_0.http2.inbound_priority_frames_flood")->value());
}

// Verify that protocol constraint tracker correctly applies limits to the CLOSED streams as well.
TEST_P(Http2FloodMitigationTest, UpstreamPriorityOneClosedStream) {
  initializeUpstreamFloodTest();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  // Send response header and end the stream
  upstream_request_->encodeHeaders(default_response_headers_, true);

  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  auto frame = Http2Frame::makePriorityFrame(Http2Frame::makeClientStreamId(0),
                                             Http2Frame::makeClientStreamId(1));
  auto buf = serializeFrames(
      frame, Http2::Utility::OptionsLimits::DEFAULT_MAX_INBOUND_PRIORITY_FRAMES_PER_STREAM * 2 + 1);

  auto* upstream = fake_upstreams_.front().get();
  ASSERT_TRUE(upstream->rawWriteConnection(0, std::string(buf.begin(), buf.end())));

  // Upstream connection should be disconnected
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  EXPECT_EQ(
      1, test_server_->counter("cluster.cluster_0.http2.inbound_priority_frames_flood")->value());
}

// Verify that the server can detect flooding by the RST_STREAM on stream idle timeout
// after sending response headers.
TEST_P(Http2FloodMitigationTest, UpstreamRstStreamOnStreamIdleTimeout) {
  // Set large buffer limits so the test is not affected by the flow control.
  config_helper_.setBufferLimits(1024 * 1024 * 1024, 1024 * 1024 * 1024);
  config_helper_.addConfigModifier(
      [](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
             hcm) {
        auto* stream_idle_timeout = hcm.mutable_stream_idle_timeout();
        std::chrono::milliseconds timeout(1000);
        auto seconds = std::chrono::duration_cast<std::chrono::seconds>(timeout);
        stream_idle_timeout->set_seconds(seconds.count());
      });
  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.http2_exclude_upstream_local_resets_from_control_flood", "false");
  initializeUpstreamFloodTest();
  // pre-fill upstream connection 1 away from overflow
  auto response = prefillOutboundUpstreamQueue(ControlFrameFloodLimit);

  // Stream timeout should send 408 downstream and RST_STREAM upstream.
  // Verify that when RST_STREAM overflows upstream queue it is handled correctly
  // by causing upstream connection to be disconnected.
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  ASSERT_TRUE(response->waitForReset());
  //  EXPECT_EQ("408", response->headers().getStatusValue());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.http2.outbound_control_flood")->value());
  EXPECT_EQ(1, test_server_->counter("http.config_test.downstream_rq_idle_timeout")->value());
}

// Verify that the server can detect flooding by the RST_STREAM sent to upstream when downstream
// disconnects.
TEST_P(Http2FloodMitigationTest, UpstreamRstStreamOnDownstreamRemoteClose) {
  config_helper_.addRuntimeOverride(
      "envoy.reloadable_features.http2_exclude_upstream_local_resets_from_control_flood", "false");
  initializeUpstreamFloodTest();
  // pre-fill 1 away from overflow
  auto response = prefillOutboundUpstreamQueue(ControlFrameFloodLimit);

  // Disconnect downstream connection. Envoy should send RST_STREAM to upstream which should
  // overflow the queue and cause the entire upstream connection to be disconnected.
  codec_client_->close();

  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.http2.outbound_control_flood")->value());
}

// verify that a downstream disconnect leaves the control queue full and the next PING ACK trips
// the limit
TEST_P(Http2FloodMitigationTest, UpstreamRstStreamOnDownstreamRemoteCloseIsNotControlFrame) {
  initializeUpstreamFloodTest();
  auto response = prefillOutboundUpstreamQueue(ControlFrameFloodLimit);

  codec_client_->close();
  test_server_->waitForCounter("cluster.cluster_0.http2.tx_reset", Eq(1));
  EXPECT_EQ(ControlFrameFloodLimit,
            test_server_->gauge("cluster.cluster_0.http2.outbound_control_frames_active")->value());
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.http2.outbound_control_flood")->value());
  EXPECT_TRUE(fake_upstream_connection_->connected());

  // one more PING ACK exceeds the control frame limit
  auto* upstream = fake_upstreams_.front().get();
  ASSERT_TRUE(upstream->rawWriteConnection(0, std::string(Http2Frame::makePingFrame())));
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.http2.outbound_control_flood")->value());
}

// verify that downstream cancellations leave an unrelated request on the shared upstream intact
TEST_P(Http2FloodMitigationTest, DownstreamCancellationsPreserveSharedUpstream) {
  initializeUpstreamFloodTest();
  auto response = prefillOutboundUpstreamQueue(ControlFrameFloodLimit - 1);

  auto first_client = makeHttpConnection(lookupPort("http"));
  auto first_request = first_client->startRequest(default_request_headers_);
  auto second_client = makeHttpConnection(lookupPort("http"));
  auto second_request = second_client->startRequest(default_request_headers_);
  // wait for both request HEADERS to queue behind the PING ACKs
  test_server_->waitForGauge("cluster.cluster_0.http2.outbound_frames_active",
                             Eq(ControlFrameFloodLimit + 1));

  first_client->sendReset(first_request.first);
  second_client->sendReset(second_request.first);
  test_server_->waitForCounter("cluster.cluster_0.http2.tx_reset", Eq(2));
  first_client->close();
  second_client->close();
  ASSERT_EQ(0, test_server_->counter("cluster.cluster_0.http2.outbound_control_flood")->value());

  write_matcher_->setWriteOverride(Api::IoError::none());
  codec_client_->sendData(*request_encoder_, 1, true);
  ASSERT_TRUE(upstream_request_->waitForEndStream(*dispatcher_));
  upstream_request_->encodeData(1, true);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ(1, response->body().size());
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.upstream_cx_total")->value());
}

// Verify that the server can detect flood of request METADATA frames
// TODO(#26088): re-enable once the test is flaky no longer
TEST_P(Http2FloodMitigationTest, DISABLED_RequestMetadata) {
  config_helper_.addConfigModifier([&](envoy::config::bootstrap::v3::Bootstrap& bootstrap) -> void {
    ASSERT(bootstrap.mutable_static_resources()->clusters_size() >= 1, "");
    ConfigHelper::HttpProtocolOptions protocol_options;
    protocol_options.mutable_explicit_http_config()
        ->mutable_http2_protocol_options()
        ->set_allow_metadata(true);
    ConfigHelper::setProtocolOptions(*bootstrap.mutable_static_resources()->mutable_clusters(0),
                                     protocol_options);
  });
  config_helper_.addConfigModifier(
      [&](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void { hcm.mutable_http2_protocol_options()->set_allow_metadata(true); });

  initializeUpstreamFloodTest();

  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto encoder_decoder = codec_client_->startRequest(default_request_headers_);
  request_encoder_ = &encoder_decoder.first;
  auto response = std::move(encoder_decoder.second);

  // Wait for HEADERS to show up at the upstream server.
  ASSERT_TRUE(fake_upstreams_[0]->waitForHttpConnection(*dispatcher_, fake_upstream_connection_));
  ASSERT_TRUE(fake_upstream_connection_->waitForNewStream(*dispatcher_, upstream_request_));
  ASSERT_TRUE(upstream_request_->waitForHeadersComplete());

  // Make Envoy's writes into the upstream connection to return EAGAIN, preventing proxying of the
  // METADATA frames
  write_matcher_->setDestinationPort(fake_upstreams_[0]->localAddress()->ip()->port());

  write_matcher_->setWriteReturnsEagain();

  // Send AllFrameFloodLimit + 1 number of METADATA frames from the downstream client to trigger the
  // outbound upstream flood when they are proxied.
  Http::MetadataMap metadata_map = {
      {"header_key1", "header_value1"},
      {"header_key2", "header_value2"},
  };
  Http::MetadataMapVector metadata_map_vector;
  metadata_map_vector.push_back(std::make_unique<Http::MetadataMap>(metadata_map));
  for (uint32_t frame = 0; frame < AllFrameFloodLimit + 1; ++frame) {
    request_encoder_->encodeMetadata(metadata_map_vector);
  }
  codec_client_->connection()->dispatcher().run(Event::Dispatcher::RunType::NonBlock);

  // Upstream connection should be disconnected
  // Downstream client should receive 503 since upstream did not send response headers yet
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("503", response->headers().getStatusValue());
  // Verify that the flood check was triggered.
  EXPECT_EQ(1, test_server_->counter("cluster.cluster_0.http2.outbound_flood")->value());
}

// Validate that the default configuration has flood protection enabled.
TEST_P(Http2FloodMitigationTest, UpstreamFloodDetectionIsOnByDefault) {
  setDownstreamProtocol(Http::CodecType::HTTP2);
  setUpstreamProtocol(Http::CodecType::HTTP2);
  initialize();

  floodClient(Http2Frame::makePingFrame(),
              Http2::Utility::OptionsLimits::DEFAULT_MAX_OUTBOUND_CONTROL_FRAMES + 1,
              "cluster.cluster_0.http2.outbound_control_flood");
}

TEST_P(Http2FloodMitigationTest, UpstreamRstStreamStormOnDownstreamCloseRegressionTest) {
  const uint32_t num_requests = 80;

  envoy::config::core::v3::Http2ProtocolOptions config;
  config.mutable_max_concurrent_streams()->set_value(num_requests / 2);
  mergeOptions(config);
  autonomous_upstream_ = true;
  autonomous_allow_incomplete_streams_ = true;
  config_helper_.setUpstreamOutboundFramesLimits(AllFrameFloodLimit, ControlFrameFloodLimit);
  beginSession();

  // Send a normal request and wait for the response as a way to prime the upstream connection and
  // ensure that SETTINGS are exchanged. Skipping this step may result in the upstream seeing too
  // many active streams at the same  time and terminating the connection to the proxy since stream
  // limits were not obeyed.
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  ASSERT_TRUE(response->waitForEndStream());
  EXPECT_EQ("200", response->headers().getStatusValue());

  // Open a large number of streams and wait until they are active at the proxy.
  for (uint32_t i = 0; i < num_requests; ++i) {
    auto request = Http2Frame::makeRequest(Http2Frame::makeClientStreamId(i), "host", "/",
                                           {Http2Frame::Header("no_end_stream", "1")});
    sendFrame(request);
  }
  test_server_->waitForGauge("cluster.cluster_0.upstream_rq_active", Eq(num_requests),
                             TestUtility::DefaultTimeout);

  // Disconnect downstream connection. Envoy should send RST_STREAM to cancel active upstream
  // requests.
  tcp_client_->close();

  // Wait until the disconnect is detected and all upstream connections have been closed.
  test_server_->waitForGauge("cluster.cluster_0.upstream_rq_active", Eq(0),
                             TestUtility::DefaultTimeout);

  // The disconnect shouldn't trigger an outbound control frame flood.
  EXPECT_EQ(0, test_server_->counter("cluster.cluster_0.http2.outbound_control_flood")->value());
  // Verify that the upstream connections are still active.
  EXPECT_EQ(2, test_server_->gauge("cluster.cluster_0.upstream_cx_active")->value());
}

// This test validates fix for memory leak in nghttp2 that occurs when
// nghttp2 processes RST_STREAM and GO_AWAY in the same I/O operation.
// Max concurrent request should be limited to 1.
// nghttp2 leaks HEADERS frame and bookkeeping structure.
// The failure occurs in the ASAN build only due to leak checker.
#ifndef WIN32
// Windows does not support override of the socket connect() call
TEST_P(Http2FloodMitigationTest, GoAwayAfterRequestReset) {
  if (std::get<1>(GetParam()) != Http2Impl::Nghttp2) {
    return;
  }
  setDownstreamProtocol(Http::CodecType::HTTP2);
  setUpstreamProtocol(Http::CodecType::HTTP2);
  // Limit concurrent requests to the upstream to 1
  config_helper_.addConfigModifier([](envoy::config::bootstrap::v3::Bootstrap& bootstrap) {
    ConfigHelper::HttpProtocolOptions protocol_options;
    auto* http_protocol_options =
        protocol_options.mutable_explicit_http_config()->mutable_http2_protocol_options();
    http_protocol_options->mutable_max_concurrent_streams()->set_value(1);
    ConfigHelper::setProtocolOptions(*bootstrap.mutable_static_resources()->mutable_clusters(0),
                                     protocol_options);
  });

  initialize();
  codec_client_ = makeHttpConnection(lookupPort("http"));
  auto response_1 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);
  waitForNextUpstreamRequest();

  // After we've got the first request at the upstream, make the connect() call return EAGAIN (and
  // never connect). This will make the second request to hang in Envoy waiting for either the first
  // connection to free up capacity (i.e. finish with the first request) or the second connection to
  // connect, which will never happen.
  auto* upstream = fake_upstreams_.front().get();
  write_matcher_->setDestinationPort(upstream->localAddress()->ip()->port());
  write_matcher_->setConnectBlock(true);

  auto response_2 = codec_client_->makeHeaderOnlyRequest(default_request_headers_);

  // The RST_STREAM will cause the capacity to free up on the first connection and the second
  // request to be scheduled on the first connection.
  // The GOAWAY frame will cause nghttp2 to not send any more requests. Without the fix this
  // leaks scheduled request and it is detected by ASAN run.
  const auto rst_stream = Http2Frame::makeResetStreamFrame(Http2Frame::makeClientStreamId(0),
                                                           Http2Frame::ErrorCode::NoError);
  const auto go_away = Http2Frame::makeEmptyGoAwayFrame(0, Http2Frame::ErrorCode::NoError);
  std::string buf(static_cast<std::string>(rst_stream));
  buf.append(static_cast<std::string>(go_away));
  ASSERT_TRUE(upstream->rawWriteConnection(0, buf));

  ASSERT_TRUE(response_1->waitForEndStream());
  ASSERT_TRUE(response_2->waitForEndStream());
  ASSERT_TRUE(fake_upstream_connection_->waitForDisconnect());

  EXPECT_EQ("503", response_1->headers().getStatusValue());
  EXPECT_EQ("503", response_2->headers().getStatusValue());
}
#endif

TEST_P(Http2FloodMitigationTest, HeadersContinuationObservesLimit) {
  useAccessLog("%RESPONSE_FLAGS% %RESPONSE_CODE_DETAILS%");
  beginSession();

  const uint32_t request_stream_id = Http2Frame::makeClientStreamId(0);
  auto request = Http2Frame::makeEmptyHeadersFrame(request_stream_id);
  request.appendStaticHeader(Http2Frame::StaticHeaderIndex::MethodGet);
  request.appendStaticHeader(Http2Frame::StaticHeaderIndex::SchemeHttps);
  request.appendStaticHeader(Http2Frame::StaticHeaderIndex::Path);
  request.appendHeaderWithoutIndexing(Http2Frame::StaticHeaderIndex::Authority, "www.example.com");
  request.appendHeaderWithoutIndexing(Http2Frame::Header("foo", "bar"));
  request.adjustPayloadSize();
  sendFrame(request);

  for (int i = 0; i < 20; i++) {
    request = Http2Frame::makeEmptyContinuationFrame(request_stream_id);
    for (int h = 0; h < 50; h++) {
      request.appendHeaderWithoutIndexing(
          Http2Frame::Header(absl::StrCat("baz", i, "-", h), "bats"));
    }
    request.adjustPayloadSize();
    sendFrame(request);
  }

  // Expect request to be reset due to violation of the default limit of 100 headers
  auto response = readFrame();
  EXPECT_EQ(Http2Frame::Type::RstStream, response.type());

  // Continue pumping frames and expect Envoy to close the connection.
  for (int i = 0; i < 512; i++) {
    request = Http2Frame::makeEmptyContinuationFrame(request_stream_id);
    request.appendHeaderWithoutIndexing(Http2Frame::Header(absl::StrCat("baz", i, "-0"), "bats"));
    request.adjustPayloadSize();
    sendFrame(request);
  }

  if (std::get<1>(GetParam()) == Http2Impl::Oghttp2) {
    // TODO: oghttp2 needs to support this failure.
    tcp_client_->close();
  } else {
    tcp_client_->waitForDisconnect();
  }
  EXPECT_THAT(waitForAccessLog(access_log_name_), HasSubstr("http2.too_many_headers"));
  EXPECT_EQ(1, test_server_->counter("http2.header_overflow")->value());
}

TEST_P(Http2FloodMitigationTest, HpackCookieBomb) {
  useAccessLog("%RESPONSE_FLAGS% %RESPONSE_CODE_DETAILS%");
  uint32_t max_headers_kb = 4;
  config_helper_.addConfigModifier(
      [&](envoy::extensions::filters::network::http_connection_manager::v3::HttpConnectionManager&
              hcm) -> void { hcm.mutable_max_request_headers_kb()->set_value(max_headers_kb); });
  autonomous_upstream_ = true;
  beginSession();

  // Stream 1: Setup dynamic table with large cookie.
  const uint32_t request_stream_id = Http2Frame::makeClientStreamId(0);
  uint8_t setup_flags =
      orFlags(Http2Frame::HeadersFlags::EndHeaders, Http2Frame::HeadersFlags::EndStream);
  auto setup_frame = Http2Frame::makeEmptyHeadersFrame(
      request_stream_id, static_cast<Http2Frame::HeadersFlags>(setup_flags));
  setup_frame.appendStaticHeader(Http2Frame::StaticHeaderIndex::MethodGet);
  setup_frame.appendStaticHeader(Http2Frame::StaticHeaderIndex::SchemeHttps);
  setup_frame.appendHeaderWithoutIndexing(Http2Frame::StaticHeaderIndex::Path, "/content");
  setup_frame.appendHeaderWithoutIndexing(Http2Frame::StaticHeaderIndex::Authority, "localhost");
  setup_frame.appendHeaderWithIncrementalIndexing(static_cast<Http2Frame::StaticHeaderIndex>(32),
                                                  "session=" + std::string(1024, 'X'));
  setup_frame.adjustPayloadSize();
  sendFrame(setup_frame);

  Http2Frame setup_frame_response;
  do {
    setup_frame_response = readFrame();
    if (setup_frame_response.streamId() == 0) {
      // skip SETTINGS frames from the initial setup.
      continue;
    }
    EXPECT_EQ(setup_frame_response.streamId(), request_stream_id);
  } while (!setup_frame_response.endStream());

  // Stream 3: Bomb stream (references cookie many times).
  const uint32_t bomb_stream_id = Http2Frame::makeClientStreamId(1);
  uint8_t bomb_flags =
      orFlags(Http2Frame::HeadersFlags::EndHeaders, Http2Frame::HeadersFlags::EndStream);
  auto bomb_frame = Http2Frame::makeEmptyHeadersFrame(
      bomb_stream_id, static_cast<Http2Frame::HeadersFlags>(bomb_flags));
  bomb_frame.appendStaticHeader(Http2Frame::StaticHeaderIndex::MethodGet);
  bomb_frame.appendStaticHeader(Http2Frame::StaticHeaderIndex::SchemeHttps);
  bomb_frame.appendHeaderWithoutIndexing(Http2Frame::StaticHeaderIndex::Path, "/content");
  bomb_frame.appendHeaderWithoutIndexing(Http2Frame::StaticHeaderIndex::Authority, "localhost");

  const int num_references = max_headers_kb * 6;
  for (int i = 0; i < num_references; i++) {
    bomb_frame.appendIndexedHeader(62);
  }
  bomb_frame.adjustPayloadSize();
  sendFrame(bomb_frame);

  auto bomb_response = readFrame();
  EXPECT_EQ(bomb_response.streamId(), bomb_stream_id);
  EXPECT_EQ(bomb_response.type(), Http2Frame::Type::RstStream);

  // Stream 5: Valid request after the bomb stream. Only the bomb stream is
  // reset but the connection remains open.
  const uint32_t valid_stream_id = Http2Frame::makeClientStreamId(2);
  auto valid_frame = Http2Frame::makeRequest(valid_stream_id, "localhost", "/");
  sendFrame(valid_frame);

  Http2Frame valid_response = readFrame();
  EXPECT_EQ(valid_response.streamId(), valid_stream_id);
  EXPECT_EQ(valid_response.type(), Http2Frame::Type::Headers);

  EXPECT_THAT(waitForAccessLog(access_log_name_, 1, true),
              std::get<1>(GetParam()) == Http2Impl::Oghttp2
                  // oghttp2 resets the stream from within the codec, nghttp2 does not handle this
                  // case and relies on http2/codec_impl.cc to enforce this limit.
                  ? HasSubstr("http2.remote_reset")
                  : HasSubstr("http2.header_list_size_too_large"));

  tcp_client_->close();
}

} // namespace Envoy
