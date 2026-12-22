#include "source/common/common/utility.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/utility.h"
#include "source/common/router/upstream_codec_filter.h"
#include "source/common/router/upstream_request.h"

#include "test/common/http/common.h"
#include "test/common/memory/memory_test_utility.h"
#include "test/mocks/router/router_filter_interface.h"
#include "test/test_common/test_runtime.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using ::testing::_;
using ::testing::AnyNumber;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::NiceMock;
using ::testing::Return;
using ::testing::ReturnRef;

namespace Envoy {
namespace Router {
namespace {

class MockGenericUpstream : public Router::GenericUpstream {
public:
  MockGenericUpstream() { ON_CALL(*this, bytesMeter()).WillByDefault(ReturnRef(bytes_meter_)); }
  MOCK_METHOD(void, encodeData, (Buffer::Instance&, bool), (override));
  MOCK_METHOD(void, encodeMetadata, (const Http::MetadataMapVector&), (override));
  MOCK_METHOD(Http::Status, encodeHeaders, (const Http::RequestHeaderMap&, bool), (override));
  MOCK_METHOD(void, encodeTrailers, (const Http::RequestTrailerMap&), (override));
  MOCK_METHOD(void, enableTcpTunneling, (), (override));
  MOCK_METHOD(void, readDisable, (bool), (override));
  MOCK_METHOD(void, resetStream, (), (override));
  MOCK_METHOD(void, setAccount, (Buffer::BufferMemoryAccountSharedPtr), (override));
  MOCK_METHOD(const StreamInfo::BytesMeterSharedPtr&, bytesMeter, (), (override));

  StreamInfo::BytesMeterSharedPtr bytes_meter_{std::make_shared<StreamInfo::BytesMeter>()};
};

class UpstreamRequestTest : public testing::Test {
public:
  UpstreamRequestTest() : pool_(*symbol_table_) {
    HttpTestUtility::addDefaultHeaders(downstream_request_header_map_);
    ON_CALL(router_filter_interface_, downstreamHeaders())
        .WillByDefault(Return(&downstream_request_header_map_));
    address_ = Network::Utility::parseInternetAddressAndPortNoThrow("1.2.3.4:5678");
    ON_CALL(connection_info_provider_, localAddress()).WillByDefault(ReturnRef(address_));
    ON_CALL(connection_info_provider_, remoteAddress()).WillByDefault(ReturnRef(address_));
  }

  void initialize() {
    auto conn_pool = std::make_unique<NiceMock<Router::MockGenericConnPool>>();
    conn_pool_ = conn_pool.get();
    ON_CALL(*conn_pool_, host()).WillByDefault(Return(host_));
    upstream_request_ =
        std::make_unique<UpstreamRequest>(router_filter_interface_, std::move(conn_pool), false,
                                          true, false /*enable_tcp_tunneling*/);
  }
  Http::FilterFactoryCb createDecoderFilterFactoryCb(Http::StreamDecoderFilterSharedPtr filter) {
    return [filter](Http::FilterChainFactoryCallbacks& callbacks) {
      callbacks.addStreamDecoderFilter(filter);
    };
  }

  void setupUpstreamAndGetBridge(MockGenericUpstream*& mock_upstream, UpstreamToDownstream*& bridge,
                                 std::shared_ptr<UpstreamCodecFilter>* codec_filter = nullptr,
                                 std::optional<Http::Protocol> protocol = std::nullopt) {
    std::shared_ptr<Http::MockStreamDecoderFilter> filter(
        new NiceMock<Http::MockStreamDecoderFilter>());

    EXPECT_CALL(*router_filter_interface_.cluster_info_, createFilterChain(_))
        .WillOnce([&](Http::FilterChainFactoryCallbacks& callbacks) -> bool {
          callbacks.setFilterConfigName("");
          callbacks.addStreamDecoderFilter(filter);
          auto f = std::make_shared<UpstreamCodecFilter>();
          if (codec_filter != nullptr) {
            *codec_filter = f;
          }
          callbacks.addStreamDecoderFilter(f);
          return true;
        });

    initialize();

    GenericConnectionPoolCallbacks* pool_callbacks = nullptr;
    EXPECT_CALL(*conn_pool_, newStream(_)).WillOnce([&](GenericConnectionPoolCallbacks* callbacks) {
      pool_callbacks = callbacks;
    });

    upstream_request_->acceptHeadersFromRouter(false);
    ASSERT_NE(pool_callbacks, nullptr);

    auto mock_upstream_unique = std::make_unique<NiceMock<MockGenericUpstream>>();
    mock_upstream = mock_upstream_unique.get();

    pool_callbacks->onPoolReady(std::move(mock_upstream_unique), host_, connection_info_provider_,
                                stream_info_, protocol);

    bridge = &pool_callbacks->upstreamToDownstream();
  }

  void expectFilterChain(Http::StreamEncoderFilterSharedPtr encoder_filter,
                         Http::StreamDecoderFilterSharedPtr decoder_filter) {
    EXPECT_CALL(*router_filter_interface_.cluster_info_, createFilterChain(_))
        .WillOnce([encoder_filter, decoder_filter](Http::FilterChainFactoryCallbacks& callbacks) {
          if (encoder_filter != nullptr) {
            callbacks.setFilterConfigName("encoder_filter");
            callbacks.addStreamEncoderFilter(encoder_filter);
          }
          if (decoder_filter != nullptr) {
            callbacks.setFilterConfigName("decoder_filter");
            callbacks.addStreamDecoderFilter(decoder_filter);
          }
          callbacks.setFilterConfigName("codec_filter");
          callbacks.addStreamDecoderFilter(std::make_shared<UpstreamCodecFilter>());
          return true;
        });
  }

  void startActiveUpstream(Http::StreamEncoderFilterSharedPtr encoder_filter,
                           Http::StreamDecoderFilterSharedPtr decoder_filter, bool end_stream,
                           MockGenericUpstream*& mock_upstream,
                           GenericConnectionPoolCallbacks*& pool_callbacks) {
    expectFilterChain(encoder_filter, decoder_filter);
    initialize();
    EXPECT_CALL(*conn_pool_, newStream(_))
        .WillOnce([&pool_callbacks](GenericConnectionPoolCallbacks* callbacks) {
          pool_callbacks = callbacks;
        });
    upstream_request_->acceptHeadersFromRouter(end_stream);
    ASSERT_NE(pool_callbacks, nullptr);
    auto mock_upstream_unique = std::make_unique<NiceMock<MockGenericUpstream>>();
    mock_upstream = mock_upstream_unique.get();
    EXPECT_CALL(*mock_upstream, encodeHeaders(_, end_stream)).WillOnce(Return(Http::okStatus()));
    pool_callbacks->onPoolReady(std::move(mock_upstream_unique), host_, connection_info_provider_,
                                stream_info_, std::nullopt);
  }

  Upstream::MockHostLbPolicyData& addUpstreamRequestOutcomeRecipientToHost() {
    auto outcome_data = std::make_unique<Upstream::MockHostLbPolicyData>(
        /*receives_orca_load_report=*/false, /*receives_upstream_request_outcome=*/true);
    Upstream::MockHostLbPolicyData& outcome_data_ref = *outcome_data;
    host_->addLbPolicyData(std::move(outcome_data));
    return outcome_data_ref;
  }

  Router::MockGenericConnPool* conn_pool_{}; // Owned by the upstream request
  Http::TestRequestHeaderMapImpl downstream_request_header_map_{};
  Stats::TestUtil::TestSymbolTable symbol_table_;
  Stats::StatNamePool pool_;
  NiceMock<Server::Configuration::MockFactoryContext> context_;
  NiceMock<MockRouterFilterInterface> router_filter_interface_;
  std::unique_ptr<Router::FilterConfig> router_config_; // must outlive `UpstreamRequest`
  std::unique_ptr<UpstreamRequest> upstream_request_;
  std::shared_ptr<NiceMock<Upstream::MockHostDescription>> host_{
      new NiceMock<Upstream::MockHostDescription>()};
  NiceMock<Network::MockConnectionInfoProvider> connection_info_provider_;
  Network::Address::InstanceConstSharedPtr address_;
  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
};

// UpstreamRequest is responsible processing for passing 101 upgrade headers to onUpstreamHeaders.
TEST_F(UpstreamRequestTest, Decode101UpgradeHeaders) {
  initialize();

  auto upgrade_headers = std::make_unique<Http::TestResponseHeaderMapImpl>(
      Http::TestResponseHeaderMapImpl({{":status", "101"}}));
  EXPECT_CALL(router_filter_interface_, onUpstreamHeaders(_, _, _, _));
  upstream_request_->decodeHeaders(std::move(upgrade_headers), false);
}

// UpstreamRequest is responsible for ignoring non-{100,101} 1xx headers.
TEST_F(UpstreamRequestTest, IgnoreOther1xxHeaders) {
  initialize();
  auto other_headers = std::make_unique<Http::TestResponseHeaderMapImpl>(
      Http::TestResponseHeaderMapImpl({{":status", "102"}}));
  EXPECT_CALL(router_filter_interface_, onUpstreamHeaders(_, _, _, _)).Times(0);
  upstream_request_->decodeHeaders(std::move(other_headers), false);
}

TEST_F(UpstreamRequestTest, TestAccessors) {
  initialize();
  auto response_headers = std::make_unique<Http::TestResponseHeaderMapImpl>(
      Http::TestResponseHeaderMapImpl({{":status", "200"}}));
  EXPECT_CALL(router_filter_interface_, onUpstreamHeaders(_, _, _, _));
  upstream_request_->decodeHeaders(std::move(response_headers), false);
}

// A reset caused by a connection to an internal listener records the transport failure reason in
// the upstream info.
TEST_F(UpstreamRequestTest, ConnectionResetRecordsTransportFailureReason) {
  initialize();
  upstream_request_->streamInfo().upstreamInfo()->setUpstreamRemoteAddress(
      std::make_shared<Network::Address::EnvoyInternalInstance>("internal_listener"));
  EXPECT_CALL(router_filter_interface_,
              onUpstreamReset(Http::StreamResetReason::ConnectionTermination, "failure reason", _));
  upstream_request_->onResetStream(Http::StreamResetReason::ConnectionTermination,
                                   "failure reason");
  EXPECT_EQ("failure reason",
            upstream_request_->streamInfo().upstreamInfo()->upstreamTransportFailureReason());
}

// The details of a reset of a connection that is not to an internal listener are not recorded.
TEST_F(UpstreamRequestTest, NonInternalConnectionResetDoesNotRecordTransportFailureReason) {
  initialize();
  upstream_request_->streamInfo().upstreamInfo()->setUpstreamRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 80));
  EXPECT_CALL(router_filter_interface_,
              onUpstreamReset(Http::StreamResetReason::ConnectionTermination, "failure reason", _));
  upstream_request_->onResetStream(Http::StreamResetReason::ConnectionTermination,
                                   "failure reason");
  EXPECT_EQ("", upstream_request_->streamInfo().upstreamInfo()->upstreamTransportFailureReason());
}

// The details of a reset that is not caused by the connection are not a transport failure reason.
TEST_F(UpstreamRequestTest, StreamResetDoesNotRecordTransportFailureReason) {
  initialize();
  upstream_request_->streamInfo().upstreamInfo()->setUpstreamRemoteAddress(
      std::make_shared<Network::Address::EnvoyInternalInstance>("internal_listener"));
  EXPECT_CALL(router_filter_interface_,
              onUpstreamReset(Http::StreamResetReason::RemoteReset, "details", _));
  upstream_request_->onResetStream(Http::StreamResetReason::RemoteReset, "details");
  EXPECT_EQ("", upstream_request_->streamInfo().upstreamInfo()->upstreamTransportFailureReason());
}

TEST_F(UpstreamRequestTest, ConnectionResetTransportFailureReasonRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.internal_listener_propagate_close_details", "false"}});
  initialize();
  upstream_request_->streamInfo().upstreamInfo()->setUpstreamRemoteAddress(
      std::make_shared<Network::Address::EnvoyInternalInstance>("internal_listener"));
  EXPECT_CALL(router_filter_interface_,
              onUpstreamReset(Http::StreamResetReason::ConnectionTermination, "failure reason", _));
  upstream_request_->onResetStream(Http::StreamResetReason::ConnectionTermination,
                                   "failure reason");
  EXPECT_EQ("", upstream_request_->streamInfo().upstreamInfo()->upstreamTransportFailureReason());
}

// UpstreamRequest is responsible for adding proper gRPC annotations to spans.
TEST_F(UpstreamRequestTest, DecodeHeadersGrpcSpanAnnotations) {
  envoy::extensions::filters::http::router::v3::Router router_proto;
  const std::string stats_prefix = "prefix.";
  auto extra_context = Server::Configuration::ExtraFactoryContext::create(context_, stats_prefix);
  router_config_ =
      *Router::FilterConfig::create(context_.server_factory_context_, extra_context,
                                    ShadowWriterPtr(new MockShadowWriter()), router_proto);
  EXPECT_CALL(router_filter_interface_, config()).WillRepeatedly(ReturnRef(*router_config_));

  // Enable tracing in config.
  router_filter_interface_.callbacks_.tracing_config_.spawn_upstream_span_ = true;

  // Set expectations on span.
  auto* child_span = new NiceMock<Tracing::MockSpan>();
  EXPECT_CALL(router_filter_interface_.callbacks_.active_span_, spawnChild_)
      .WillOnce(Return(child_span));
  EXPECT_CALL(*child_span, setTag).Times(AnyNumber());
  EXPECT_CALL(*child_span, setTag(Eq("grpc.status_code"), Eq("1")));
  EXPECT_CALL(*child_span, setTag(Eq("grpc.message"), Eq("failure")));

  // System under test.
  initialize();
  auto upgrade_headers =
      std::make_unique<Http::TestResponseHeaderMapImpl>(Http::TestResponseHeaderMapImpl(
          {{":status", "200"}, {"grpc-status", "1"}, {"grpc-message", "failure"}}));
  EXPECT_CALL(router_filter_interface_, onUpstreamHeaders(_, _, _, _));
  upstream_request_->decodeHeaders(std::move(upgrade_headers), false);
}

// UpstreamRequest is responsible for adding proper gRPC annotations to spans.
TEST_F(UpstreamRequestTest,
       DEPRECATED_FEATURE_TEST(DecodeHeadersGrpcSpanAnnotationsWithStartChildSpan)) {
  // Enable tracing in config.
  envoy::extensions::filters::http::router::v3::Router router_proto;
  router_proto.set_start_child_span(true);
  const std::string stats_prefix = "prefix.";
  auto extra_context = Server::Configuration::ExtraFactoryContext::create(context_, stats_prefix);
  router_config_ =
      *Router::FilterConfig::create(context_.server_factory_context_, extra_context,
                                    ShadowWriterPtr(new MockShadowWriter()), router_proto);
  EXPECT_CALL(router_filter_interface_, config()).WillRepeatedly(ReturnRef(*router_config_));

  // Set expectations on span.
  auto* child_span = new NiceMock<Tracing::MockSpan>();
  EXPECT_CALL(router_filter_interface_.callbacks_.active_span_, spawnChild_)
      .WillOnce(Return(child_span));
  EXPECT_CALL(*child_span, setTag).Times(AnyNumber());
  EXPECT_CALL(*child_span, setTag(Eq("grpc.status_code"), Eq("1")));
  EXPECT_CALL(*child_span, setTag(Eq("grpc.message"), Eq("failure")));

  // System under test.
  initialize();
  auto upgrade_headers =
      std::make_unique<Http::TestResponseHeaderMapImpl>(Http::TestResponseHeaderMapImpl(
          {{":status", "200"}, {"grpc-status", "1"}, {"grpc-message", "failure"}}));
  EXPECT_CALL(router_filter_interface_, onUpstreamHeaders(_, _, _, _));
  upstream_request_->decodeHeaders(std::move(upgrade_headers), false);
}

// Test sending headers from the router to upstream.
TEST_F(UpstreamRequestTest, AcceptRouterHeaders) {
  TestScopedRuntime scoped_runtime;
  std::shared_ptr<Http::MockStreamDecoderFilter> filter(
      new NiceMock<Http::MockStreamDecoderFilter>());

  EXPECT_CALL(*router_filter_interface_.cluster_info_, createFilterChain(_))
      .WillOnce([&](Http::FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(filter);
        callbacks.setFilterConfigName("");
        callbacks.addStreamDecoderFilter(filter);
        callbacks.addStreamDecoderFilter(std::make_shared<UpstreamCodecFilter>());
        return true;
      });

  initialize();
  ASSERT_TRUE(filter->callbacks_ != nullptr);

  // Test filter manager accessors.
  EXPECT_FALSE(filter->callbacks_->informationalHeaders().has_value());
  EXPECT_FALSE(filter->callbacks_->responseHeaders().has_value());
  EXPECT_FALSE(filter->callbacks_->http1StreamEncoderOptions().has_value());
  EXPECT_EQ(&filter->callbacks_->tracingConfig().value().get(),
            &router_filter_interface_.callbacks_.tracingConfig().value().get());
  EXPECT_EQ(filter->callbacks_->clusterInfo(), router_filter_interface_.callbacks_.clusterInfo());
  EXPECT_EQ(&filter->callbacks_->activeSpan(), &router_filter_interface_.callbacks_.activeSpan());
  EXPECT_EQ(&filter->callbacks_->streamInfo(), &router_filter_interface_.callbacks_.streamInfo());

  EXPECT_CALL(*conn_pool_, newStream(_)).WillOnce([&](GenericConnectionPoolCallbacks* callbacks) {
    std::stringstream out;
    callbacks->upstreamToDownstream().dumpState(out, 0);
    std::string state = out.str();
    EXPECT_THAT(state, testing::HasSubstr("UpstreamRequest"));
    EXPECT_EQ(callbacks->upstreamToDownstream().connection().ptr(),
              router_filter_interface_.callbacks_.connection().ptr());
    return nullptr;
  });

  EXPECT_CALL(*filter, decodeHeaders(_, false));
  upstream_request_->acceptHeadersFromRouter(false);

  EXPECT_CALL(router_filter_interface_.callbacks_, resetStream(_, _));
  filter->callbacks_->resetStream();
}

TEST_F(UpstreamRequestTest, ConnectionPoolLatencyTime) {
  initialize();

  const auto latency_to_add = std::chrono::microseconds(10);

  EXPECT_CALL(*conn_pool_, newStream(_)).WillOnce([&](GenericConnectionPoolCallbacks* callbacks) {
    router_filter_interface_.callbacks_.dispatcher_.globalTimeSystem().advanceTimeWait(
        latency_to_add);

    callbacks->onPoolFailure(ConnectionPool::PoolFailureReason::LocalConnectionFailure,
                             "Some Failure", nullptr);
    return nullptr;
  });

  upstream_request_->acceptHeadersFromRouter(false);
  const StreamInfo::UpstreamTiming& timing =
      upstream_request_->streamInfo().upstreamInfo()->upstreamTiming();
  ASSERT_TRUE(timing.connectionPoolCallbackLatency().has_value());
  EXPECT_EQ(timing.connectionPoolCallbackLatency().value(), latency_to_add);
}

// UpstreamRequest dumpState without allocating memory.
TEST_F(UpstreamRequestTest, DumpsStateWithoutAllocatingMemory) {
  initialize();
  // Set up router filter
  auto connection_info_provider =
      router_filter_interface_.client_connection_.stream_info_.downstream_connection_info_provider_;
  connection_info_provider->setRemoteAddress(
      Network::Utility::parseInternetAddressAndPortNoThrow("1.2.3.4:5678"));
  connection_info_provider->setLocalAddress(
      Network::Utility::parseInternetAddressAndPortNoThrow("5.6.7.8:5678"));
  connection_info_provider->setDirectRemoteAddressForTest(
      Network::Utility::parseInternetAddressAndPortNoThrow("1.2.3.4:5678"));

  // Dump State
  std::array<char, 1024> buffer;
  OutputBufferStream ostream{buffer.data(), buffer.size()};
  Memory::TestUtil::MemoryTest memory_test;
  upstream_request_->dumpState(ostream, 0);
  EXPECT_EQ(memory_test.consumedBytes(), 0);

  // Check Contents
  EXPECT_THAT(ostream.contents(), HasSubstr("UpstreamRequest "));
  EXPECT_THAT(ostream.contents(), HasSubstr("addressProvider: \n  ConnectionInfoSetterImpl "));
  EXPECT_THAT(ostream.contents(), HasSubstr("request_headers: \n"));
}

TEST_F(UpstreamRequestTest, TestSetStreamInfoFields) {
  initialize();
  EXPECT_EQ(upstream_request_->streamInfo().route(), router_filter_interface_.callbacks_.route());
}

TEST_F(UpstreamRequestTest, TestSetStreamInfoHost) {
  initialize();
  EXPECT_EQ(upstream_request_->streamInfo().upstreamInfo()->upstreamHost(), host_);
}

// A simple upstream filter that registers itself as an UpstreamCallbacks.
class TestUpstreamFilter : public Http::StreamDecoderFilter, public Http::UpstreamCallbacks {
public:
  // Http::StreamDecoderFilter
  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap&, bool) override {
    return Http::FilterHeadersStatus::Continue;
  }
  Http::FilterDataStatus decodeData(Buffer::Instance&, bool) override {
    return Http::FilterDataStatus::Continue;
  }
  Http::FilterTrailersStatus decodeTrailers(Http::RequestTrailerMap&) override {
    return Http::FilterTrailersStatus::Continue;
  }
  void setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) override {
    callbacks_ = &callbacks;
    callbacks.upstreamCallbacks()->addUpstreamCallbacks(*this);
  }
  void onDestroy() override {}

  // Http::UpstreamCallbacks
  void onHostSelected(const Upstream::HostDescriptionConstSharedPtr& host) override {
    on_host_selected_called_ = true;
    last_host_ = host;
    if (reject_connection_) {
      callbacks_->sendLocalReply(Http::Code::Forbidden, "Connection rejected", nullptr,
                                 std::nullopt, "upstream_filter_rejection");
    }
  }
  void onUpstreamConnectionEstablished() override {}

  Http::StreamDecoderFilterCallbacks* callbacks_{};
  bool on_host_selected_called_{false};
  bool reject_connection_{false};
  Upstream::HostDescriptionConstSharedPtr last_host_;
};

TEST_F(UpstreamRequestTest, OnHostSelectedCallbackInvoked) {
  auto filter = std::make_shared<TestUpstreamFilter>();

  EXPECT_CALL(*router_filter_interface_.cluster_info_, createFilterChain(_))
      .WillOnce([&](Http::FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.addStreamDecoderFilter(filter);
        callbacks.addStreamDecoderFilter(std::make_shared<UpstreamCodecFilter>());
        return true;
      });

  initialize();

  EXPECT_CALL(*conn_pool_, newStream(_));
  upstream_request_->acceptHeadersFromRouter(false);

  EXPECT_TRUE(filter->on_host_selected_called_);
  EXPECT_EQ(filter->last_host_, host_);
}

TEST_F(UpstreamRequestTest, OnHostSelectedRejectionViaSendLocalReply) {
  auto filter = std::make_shared<TestUpstreamFilter>();
  filter->reject_connection_ = true;

  EXPECT_CALL(*router_filter_interface_.cluster_info_, createFilterChain(_))
      .WillOnce([&](Http::FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.addStreamDecoderFilter(filter);
        callbacks.addStreamDecoderFilter(std::make_shared<UpstreamCodecFilter>());
        return true;
      });

  initialize();

  EXPECT_CALL(*conn_pool_, newStream(_)).Times(0);
  EXPECT_CALL(router_filter_interface_.callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  // The rejected host is reported to the router like a failed pool attempt, so that retry host
  // predicates see it.
  EXPECT_CALL(router_filter_interface_, onUpstreamHostSelected(_, false))
      .WillOnce(Invoke([this](Upstream::HostDescriptionConstSharedPtr host, bool) {
        EXPECT_EQ(host_.get(), host.get());
      }));
  EXPECT_CALL(router_filter_interface_, onUpstreamHeaders(403, _, _, false));
  EXPECT_CALL(router_filter_interface_,
              onUpstreamData(BufferString("Connection rejected"), _, true));
  upstream_request_->acceptHeadersFromRouter(false);

  EXPECT_TRUE(filter->on_host_selected_called_);
  EXPECT_TRUE(upstream_request_->sentLocalReply());
  EXPECT_TRUE(upstream_request_->routeLocalReplyThroughFilterChain());
  EXPECT_EQ(&upstream_request_->localReplyStreamInfo(), &upstream_request_->streamInfo());
  EXPECT_EQ(upstream_request_->streamInfo().responseCodeDetails(), "upstream_filter_rejection");
  EXPECT_EQ(upstream_request_->upstreamHost().ptr(), host_.get());
}

// With the runtime guard disabled, an upstream filter local reply goes straight to the downstream
// filter manager, as before upstream filter local replies were routed through the upstream filter
// chain.
TEST_F(UpstreamRequestTest, OnHostSelectedRejectionWithRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.upstream_filter_local_reply_via_upstream_filter_chain",
        "false"}});
  auto filter = std::make_shared<TestUpstreamFilter>();
  filter->reject_connection_ = true;

  expectFilterChain(nullptr, filter);
  initialize();

  EXPECT_CALL(*conn_pool_, newStream(_)).Times(0);
  EXPECT_CALL(router_filter_interface_.callbacks_,
              sendLocalReply(Http::Code::Forbidden, _, _, _, "upstream_filter_rejection"));
  EXPECT_CALL(router_filter_interface_, onUpstreamHeaders(_, _, _, _)).Times(0);
  upstream_request_->acceptHeadersFromRouter(false);

  EXPECT_TRUE(filter->on_host_selected_called_);
  EXPECT_FALSE(upstream_request_->sentLocalReply());
  EXPECT_FALSE(upstream_request_->routeLocalReplyThroughFilterChain());
  EXPECT_EQ(&upstream_request_->localReplyStreamInfo(),
            &router_filter_interface_.callbacks_.streamInfo());
}

// A router filter interface can opt out of routing upstream filter local replies through the
// upstream filter chain. The local reply then goes straight to the downstream filter manager, even
// with the runtime guard enabled.
TEST_F(UpstreamRequestTest, OnHostSelectedRejectionWithInterfaceOptOut) {
  EXPECT_CALL(router_filter_interface_, routeUpstreamLocalReplyThroughFilterChain())
      .WillRepeatedly(Return(false));
  auto filter = std::make_shared<TestUpstreamFilter>();
  filter->reject_connection_ = true;

  expectFilterChain(nullptr, filter);
  initialize();

  EXPECT_CALL(*conn_pool_, newStream(_)).Times(0);
  EXPECT_CALL(router_filter_interface_.callbacks_,
              sendLocalReply(Http::Code::Forbidden, _, _, _, "upstream_filter_rejection"));
  EXPECT_CALL(router_filter_interface_, onUpstreamHeaders(_, _, _, _)).Times(0);
  upstream_request_->acceptHeadersFromRouter(false);

  EXPECT_TRUE(filter->on_host_selected_called_);
  EXPECT_FALSE(upstream_request_->sentLocalReply());
  EXPECT_FALSE(upstream_request_->routeLocalReplyThroughFilterChain());
  EXPECT_EQ(&upstream_request_->localReplyStreamInfo(),
            &router_filter_interface_.callbacks_.streamInfo());
}

// With the opt-out, the codec filter records a protocol error on the downstream stream info and
// its local reply goes to the downstream filter manager.
TEST_F(UpstreamRequestTest, CodecFilterProtocolErrorWithInterfaceOptOut) {
  EXPECT_CALL(router_filter_interface_, routeUpstreamLocalReplyThroughFilterChain())
      .WillRepeatedly(Return(false));
  expectFilterChain(nullptr, nullptr);
  initialize();

  GenericConnectionPoolCallbacks* pool_callbacks = nullptr;
  EXPECT_CALL(*conn_pool_, newStream(_))
      .WillOnce([&pool_callbacks](GenericConnectionPoolCallbacks* callbacks) {
        pool_callbacks = callbacks;
      });
  upstream_request_->acceptHeadersFromRouter(true);
  ASSERT_NE(pool_callbacks, nullptr);

  auto mock_upstream = std::make_unique<NiceMock<MockGenericUpstream>>();
  EXPECT_CALL(*mock_upstream, encodeHeaders(_, true))
      .WillOnce(Return(Http::codecClientError("missing required header")));
  EXPECT_CALL(router_filter_interface_.callbacks_,
              sendLocalReply(Http::Code::ServiceUnavailable, _, _, _, _));
  EXPECT_CALL(router_filter_interface_, onUpstreamHeaders(_, _, _, _)).Times(0);
  pool_callbacks->onPoolReady(std::move(mock_upstream), host_, connection_info_provider_,
                              stream_info_, std::nullopt);

  EXPECT_FALSE(upstream_request_->sentLocalReply());
  EXPECT_TRUE(router_filter_interface_.callbacks_.streamInfo().hasResponseFlag(
      StreamInfo::CoreResponseFlag::DownstreamProtocolError));
  EXPECT_FALSE(upstream_request_->streamInfo().hasResponseFlag(
      StreamInfo::CoreResponseFlag::DownstreamProtocolError));
}

TEST_F(UpstreamRequestTest, OnHostSelectedMultipleCallbacksStopsAfterSendLocalReply) {
  auto filter1 = std::make_shared<TestUpstreamFilter>();
  filter1->reject_connection_ = true; // First filter rejects via sendLocalReply

  auto filter2 = std::make_shared<TestUpstreamFilter>();

  EXPECT_CALL(*router_filter_interface_.cluster_info_, createFilterChain(_))
      .WillOnce([&](Http::FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.addStreamDecoderFilter(filter1);
        callbacks.addStreamDecoderFilter(filter2);
        callbacks.addStreamDecoderFilter(std::make_shared<UpstreamCodecFilter>());
        return true;
      });

  initialize();

  EXPECT_CALL(*conn_pool_, newStream(_)).Times(0);
  EXPECT_CALL(router_filter_interface_.callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_CALL(router_filter_interface_, onUpstreamHeaders(403, _, _, false));
  EXPECT_CALL(router_filter_interface_,
              onUpstreamData(BufferString("Connection rejected"), _, true));
  upstream_request_->acceptHeadersFromRouter(false);

  EXPECT_TRUE(filter1->on_host_selected_called_);
  EXPECT_FALSE(filter2->on_host_selected_called_);
}

TEST_F(UpstreamRequestTest, DecodeHeadersLocalReplyPassesThroughEncoderFilter) {
  auto encoder_filter = std::make_shared<NiceMock<Http::MockStreamEncoderFilter>>();
  auto decoder_filter = std::make_shared<NiceMock<Http::MockStreamDecoderFilter>>();

  expectFilterChain(encoder_filter, decoder_filter);
  initialize();

  EXPECT_CALL(*conn_pool_, newStream(_));
  EXPECT_CALL(*conn_pool_, cancelAnyPendingStream()).WillOnce(Return(true));
  EXPECT_CALL(*decoder_filter, decodeHeaders(_, true)).WillOnce([&](Http::RequestHeaderMap&, bool) {
    decoder_filter->callbacks_->sendLocalReply(Http::Code::BadRequest, "bad request", nullptr,
                                               std::nullopt, "decoder_local_reply");
    return Http::FilterHeadersStatus::StopIteration;
  });
  EXPECT_CALL(*encoder_filter, encodeHeaders(_, false))
      .WillOnce([](Http::ResponseHeaderMap& headers, bool) {
        headers.addCopy(Http::LowerCaseString("x-upstream-encoder"), "true");
        return Http::FilterHeadersStatus::Continue;
      });
  EXPECT_CALL(*encoder_filter, encodeData(BufferString("bad request"), true))
      .WillOnce(Return(Http::FilterDataStatus::Continue));

  EXPECT_CALL(router_filter_interface_.callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_CALL(router_filter_interface_, onUpstreamHeaders(400, _, _, false))
      .WillOnce([](uint64_t, Http::ResponseHeaderMapPtr&& headers, UpstreamRequest&, bool) {
        EXPECT_EQ(
            headers->get(Http::LowerCaseString("x-upstream-encoder"))[0]->value().getStringView(),
            "true");
      });
  EXPECT_CALL(router_filter_interface_, onUpstreamData(BufferString("bad request"), _, true));

  upstream_request_->acceptHeadersFromRouter(true);

  EXPECT_TRUE(upstream_request_->sentLocalReply());
  EXPECT_EQ(0U, upstream_request_->streamInfo().bytesReceived());
  EXPECT_EQ(upstream_request_->streamInfo().responseCodeDetails(), "decoder_local_reply");

  // A late local reply after cleanUp() destroys the filters is safely ignored.
  upstream_request_->cleanUp();
  decoder_filter->callbacks_->sendLocalReply(Http::Code::InternalServerError, "after destroy",
                                             nullptr, std::nullopt, "ignored_details");
  EXPECT_EQ(upstream_request_->streamInfo().responseCodeDetails(), "decoder_local_reply");
}

// An upstream filter local reply in decodeData resets the active upstream stream, drops any
// deferred readDisable() queued while downstream was above high watermark, and runs upstream
// encoder filters before forwarding to the router.
TEST_F(UpstreamRequestTest,
       DecodeDataLocalReplyResetsUpstreamDropsDeferredReadDisableAndRunsEncoderFilter) {
  auto encoder_filter = std::make_shared<NiceMock<Http::MockStreamEncoderFilter>>();
  auto decoder_filter = std::make_shared<NiceMock<Http::MockStreamDecoderFilter>>();
  EXPECT_CALL(*decoder_filter, decodeHeaders(_, false))
      .WillOnce(Return(Http::FilterHeadersStatus::Continue));

  MockGenericUpstream* mock_upstream = nullptr;
  GenericConnectionPoolCallbacks* pool_callbacks = nullptr;
  startActiveUpstream(encoder_filter, decoder_filter, false, mock_upstream, pool_callbacks);

  // Queue a deferred upstream readDisable() before the response starts; clearRequestEncoder() must
  // drop it when the local reply resets the upstream.
  ASSERT_EQ(1U, router_filter_interface_.callbacks_.callbacks_.size());
  ON_CALL(router_filter_interface_, downstreamResponseStarted()).WillByDefault(Return(false));
  EXPECT_CALL(*mock_upstream, readDisable(_)).Times(0);
  router_filter_interface_.callbacks_.callbacks_.front()->onAboveWriteBufferHighWatermark();

  EXPECT_CALL(*decoder_filter, decodeData(_, true)).WillOnce([&](Buffer::Instance&, bool) {
    decoder_filter->callbacks_->sendLocalReply(Http::Code::PayloadTooLarge, "too large", nullptr,
                                               std::nullopt, "data_local_reply");
    return Http::FilterDataStatus::StopIterationNoBuffer;
  });
  EXPECT_CALL(*mock_upstream, resetStream());
  EXPECT_CALL(*encoder_filter, encodeHeaders(_, false))
      .WillOnce(Return(Http::FilterHeadersStatus::Continue));
  EXPECT_CALL(*encoder_filter, encodeData(BufferString("too large"), true))
      .WillOnce(Return(Http::FilterDataStatus::Continue));
  EXPECT_CALL(router_filter_interface_, onUpstreamHeaders(413, _, _, false));
  EXPECT_CALL(router_filter_interface_, onUpstreamData(BufferString("too large"), _, true));

  Buffer::OwnedImpl body("request body");
  upstream_request_->acceptDataFromRouter(body, true);

  EXPECT_TRUE(upstream_request_->sentLocalReply());
  EXPECT_EQ(upstream_request_->streamInfo().responseCodeDetails(), "data_local_reply");
}

TEST_F(UpstreamRequestTest, ReentrantResetDuringDecodeData) {
  MockGenericUpstream* mock_upstream_ptr = nullptr;
  UpstreamToDownstream* bridge = nullptr;
  std::shared_ptr<UpstreamCodecFilter> codec_filter;
  setupUpstreamAndGetBridge(mock_upstream_ptr, bridge, &codec_filter);

  EXPECT_CALL(*mock_upstream_ptr, encodeData(_, _))
      .WillOnce([&, bridge, mock_upstream_ptr](Buffer::Instance&, bool) {
        bridge->onResetStream(Http::StreamResetReason::LocalReset, "test_failure");
        mock_upstream_ptr->bytes_meter_ = nullptr;
      });

  EXPECT_CALL(router_filter_interface_, onUpstreamReset(Http::StreamResetReason::LocalReset,
                                                        HasSubstr("test_failure|codec_error"), _));

  Buffer::OwnedImpl data("hello");
  Http::FilterDataStatus status = codec_filter->decodeData(data, false);
  EXPECT_EQ(status, Http::FilterDataStatus::StopIterationNoBuffer);
  upstream_request_.reset();
}

TEST_F(UpstreamRequestTest, ReentrantResetDuringDecodeTrailers) {
  MockGenericUpstream* mock_upstream_ptr = nullptr;
  UpstreamToDownstream* bridge = nullptr;
  std::shared_ptr<UpstreamCodecFilter> codec_filter;
  setupUpstreamAndGetBridge(mock_upstream_ptr, bridge, &codec_filter);

  EXPECT_CALL(*mock_upstream_ptr, encodeTrailers(_))
      .WillOnce([&, bridge, mock_upstream_ptr](const Http::RequestTrailerMap&) {
        bridge->onResetStream(Http::StreamResetReason::LocalReset, "test_failure");
        mock_upstream_ptr->bytes_meter_ = nullptr;
      });

  EXPECT_CALL(router_filter_interface_, onUpstreamReset(Http::StreamResetReason::LocalReset,
                                                        HasSubstr("test_failure|codec_error"), _));

  Http::TestRequestTrailerMapImpl trailers;
  Http::FilterTrailersStatus status = codec_filter->decodeTrailers(trailers);
  EXPECT_EQ(status, Http::FilterTrailersStatus::StopIteration);
  upstream_request_.reset();
}

TEST_F(UpstreamRequestTest, ReentrantResetDuringDecodeMetadata) {
  MockGenericUpstream* mock_upstream_ptr = nullptr;
  UpstreamToDownstream* bridge = nullptr;
  std::shared_ptr<UpstreamCodecFilter> codec_filter;
  setupUpstreamAndGetBridge(mock_upstream_ptr, bridge, &codec_filter);

  EXPECT_CALL(*mock_upstream_ptr, encodeMetadata(_))
      .WillOnce([&, bridge, mock_upstream_ptr](const Http::MetadataMapVector&) {
        bridge->onResetStream(Http::StreamResetReason::LocalReset, "test_failure");
        mock_upstream_ptr->bytes_meter_ = nullptr;
      });

  EXPECT_CALL(router_filter_interface_, onUpstreamReset(Http::StreamResetReason::LocalReset,
                                                        HasSubstr("test_failure|codec_error"), _));

  Http::MetadataMap metadata;
  Http::FilterMetadataStatus status = codec_filter->decodeMetadata(metadata);
  EXPECT_EQ(status, Http::FilterMetadataStatus::StopIterationForLocalReply);
  upstream_request_.reset();
}

// If the upstream request is destroyed while its codec stream is still live (for example, an
// upstream HTTP filter answered the request itself, so the codec never saw end of stream), the
// codec filter must reset the stream. Otherwise the codec client keeps the stream, and its
// callbacks still point at the destroyed GenericUpstream.
TEST_F(UpstreamRequestTest, UnfinishedCodecStreamIsResetOnDestroy) {
  MockGenericUpstream* mock_upstream_ptr = nullptr;
  UpstreamToDownstream* bridge = nullptr;
  setupUpstreamAndGetBridge(mock_upstream_ptr, bridge);

  EXPECT_CALL(*mock_upstream_ptr, resetStream());
  upstream_request_.reset();
}

// Once the codec has delivered the end of the response, the stream belongs to the codec again and
// may already be freed, so destroying the upstream request must not touch it.
TEST_F(UpstreamRequestTest, CompletedCodecStreamIsNotResetOnDestroy) {
  MockGenericUpstream* mock_upstream_ptr = nullptr;
  UpstreamToDownstream* bridge = nullptr;
  setupUpstreamAndGetBridge(mock_upstream_ptr, bridge);

  bridge->decodeHeaders(std::make_unique<Http::TestResponseHeaderMapImpl>(
                            Http::TestResponseHeaderMapImpl({{":status", "200"}})),
                        true);

  EXPECT_CALL(*mock_upstream_ptr, resetStream()).Times(0);
  upstream_request_.reset();
}

// A 101 is the host's final answer to an upgrade, so it is reported.
TEST_F(UpstreamRequestTest, UpstreamRequestOutcomeReportsSwitchingProtocols) {
  Upstream::MockHostLbPolicyData& outcome_data = addUpstreamRequestOutcomeRecipientToHost();
  MockGenericUpstream* mock_upstream_ptr = nullptr;
  UpstreamToDownstream* bridge = nullptr;
  setupUpstreamAndGetBridge(mock_upstream_ptr, bridge);

  EXPECT_CALL(outcome_data, onUpstreamRequestOutcome(_))
      .WillOnce([](const Upstream::UpstreamRequestOutcome& outcome) {
        EXPECT_EQ(std::optional<uint64_t>(101), outcome.response_code);
      });
  bridge->decodeHeaders(std::make_unique<Http::TestResponseHeaderMapImpl>(
                            Http::TestResponseHeaderMapImpl({{":status", "101"}})),
                        false);
  upstream_request_.reset();
}

// A websocket upgrade holds its body until the host's 101, so an attempt that ends before then is
// reported once its request headers were sent.
TEST_F(UpstreamRequestTest, UpstreamRequestOutcomeForUnansweredWebsocketUpgrade) {
  downstream_request_header_map_.setConnection("upgrade");
  downstream_request_header_map_.setUpgrade("websocket");
  Upstream::MockHostLbPolicyData& outcome_data = addUpstreamRequestOutcomeRecipientToHost();
  MockGenericUpstream* mock_upstream_ptr = nullptr;
  UpstreamToDownstream* bridge = nullptr;
  setupUpstreamAndGetBridge(mock_upstream_ptr, bridge, /*codec_filter=*/nullptr,
                            Http::Protocol::Http11);

  EXPECT_CALL(outcome_data, onUpstreamRequestOutcome(_))
      .WillOnce([](const Upstream::UpstreamRequestOutcome& outcome) {
        EXPECT_EQ(std::nullopt, outcome.response_code);
      });
  upstream_request_.reset();
}

// A generic upgrade holds its body until the host accepts the upgrade, so an attempt that ends
// before then is reported once its request headers were sent.
TEST_F(UpstreamRequestTest, UpstreamRequestOutcomeForUnansweredGenericUpgrade) {
  downstream_request_header_map_.setConnection("upgrade");
  downstream_request_header_map_.setUpgrade("custom-protocol");
  Upstream::MockHostLbPolicyData& outcome_data = addUpstreamRequestOutcomeRecipientToHost();
  MockGenericUpstream* mock_upstream_ptr = nullptr;
  UpstreamToDownstream* bridge = nullptr;
  setupUpstreamAndGetBridge(mock_upstream_ptr, bridge, /*codec_filter=*/nullptr,
                            Http::Protocol::Http11);

  EXPECT_CALL(outcome_data, onUpstreamRequestOutcome(_))
      .WillOnce([](const Upstream::UpstreamRequestOutcome& outcome) {
        EXPECT_EQ(std::nullopt, outcome.response_code);
      });
  upstream_request_.reset();
}

// A response that the upstream synthesizes while the request headers are encoded, as the TCP
// upstream does, is not the host's, so it is not reported.
TEST_F(UpstreamRequestTest, UpstreamRequestOutcomeNotReportedForSynthesizedResponse) {
  Upstream::MockHostLbPolicyData& outcome_data = addUpstreamRequestOutcomeRecipientToHost();
  EXPECT_CALL(outcome_data, onUpstreamRequestOutcome(_)).Times(0);
  expectFilterChain(nullptr, nullptr);
  initialize();
  GenericConnectionPoolCallbacks* pool_callbacks = nullptr;
  EXPECT_CALL(*conn_pool_, newStream(_))
      .WillOnce([&pool_callbacks](GenericConnectionPoolCallbacks* callbacks) {
        pool_callbacks = callbacks;
      });
  upstream_request_->acceptHeadersFromRouter(false);
  ASSERT_NE(pool_callbacks, nullptr);

  auto mock_upstream = std::make_unique<NiceMock<MockGenericUpstream>>();
  EXPECT_CALL(*mock_upstream, encodeHeaders(_, false))
      .WillOnce([&pool_callbacks](const Http::RequestHeaderMap&, bool) {
        pool_callbacks->upstreamToDownstream().decodeHeaders(
            std::make_unique<Http::TestResponseHeaderMapImpl>(
                Http::TestResponseHeaderMapImpl({{":status", "200"}})),
            false);
        return Http::okStatus();
      });
  pool_callbacks->onPoolReady(std::move(mock_upstream), host_, connection_info_provider_,
                              stream_info_, std::nullopt);
  upstream_request_.reset();
}

// The HTTP/2 and HTTP/3 codecs pass an informational status they do not handle, such as 105, as
// response headers. It is not the host's answer, so an attempt that ends after it is reported
// without a status.
TEST_F(UpstreamRequestTest, UpstreamRequestOutcomeAfterUnhandledInformationalHeaders) {
  Upstream::MockHostLbPolicyData& outcome_data = addUpstreamRequestOutcomeRecipientToHost();
  MockGenericUpstream* mock_upstream_ptr = nullptr;
  UpstreamToDownstream* bridge = nullptr;
  std::shared_ptr<UpstreamCodecFilter> codec_filter;
  setupUpstreamAndGetBridge(mock_upstream_ptr, bridge, &codec_filter);
  Buffer::OwnedImpl request_body("request body");
  codec_filter->decodeData(request_body, true);

  bridge->decodeHeaders(std::make_unique<Http::TestResponseHeaderMapImpl>(
                            Http::TestResponseHeaderMapImpl({{":status", "105"}})),
                        false);
  EXPECT_CALL(outcome_data, onUpstreamRequestOutcome(_))
      .WillOnce([](const Upstream::UpstreamRequestOutcome& outcome) {
        EXPECT_EQ(std::nullopt, outcome.response_code);
      });
  upstream_request_.reset();
}

// Upstream filter local replies reset the upstream before the reply is encoded back through the
// upstream filter chain. Response buffer watermark callbacks raised while encoding that reply must
// not touch the cleared upstream.
TEST_F(UpstreamRequestTest, CodecFilterWatermarksAfterUpstreamResetAreNoops) {
  MockGenericUpstream* mock_upstream_ptr = nullptr;
  UpstreamToDownstream* bridge = nullptr;
  std::shared_ptr<UpstreamCodecFilter> codec_filter;
  setupUpstreamAndGetBridge(mock_upstream_ptr, bridge, &codec_filter);

  EXPECT_CALL(*mock_upstream_ptr, readDisable(_)).Times(0);
  EXPECT_CALL(*mock_upstream_ptr, resetStream());
  upstream_request_->resetStream();

  codec_filter->onAboveWriteBufferHighWatermark();
  codec_filter->onBelowWriteBufferLowWatermark();
  upstream_request_.reset();
}

// When an upstream encoder filter triggers sendLocalReply() inside encodeHeaders(),
// setResponseHeaders() must retain the superseded header map rather than freeing it while
// encodeHeaders() still holds a reference on the stack. The superseded map shares the deferred
// deletion of the current response headers, so it outlives the UpstreamRequest.
TEST_F(UpstreamRequestTest, EncoderFilterLocalReplyDuringEncodeHeadersKeepsOriginalHeadersAlive) {
  class DestructionTrackingResponseHeaderMap : public Http::TestResponseHeaderMapImpl {
  public:
    DestructionTrackingResponseHeaderMap(
        std::initializer_list<std::pair<std::string, std::string>> values, bool& destroyed)
        : Http::TestResponseHeaderMapImpl(values), destroyed_(destroyed) {}
    ~DestructionTrackingResponseHeaderMap() override { destroyed_ = true; }

  private:
    bool& destroyed_;
  };

  auto encoder_filter = std::make_shared<NiceMock<Http::MockStreamEncoderFilter>>();
  MockGenericUpstream* mock_upstream = nullptr;
  GenericConnectionPoolCallbacks* pool_callbacks = nullptr;
  startActiveUpstream(encoder_filter, nullptr, true, mock_upstream, pool_callbacks);

  bool original_headers_destroyed = false;
  bool destroyed_while_on_stack = false;
  EXPECT_CALL(*encoder_filter, encodeHeaders(_, false))
      .WillOnce([&](Http::ResponseHeaderMap&, bool) {
        encoder_filter->callbacks_->sendLocalReply(Http::Code::BadGateway, "bad response", nullptr,
                                                   std::nullopt, "encoder_local_reply");
        destroyed_while_on_stack = original_headers_destroyed;
        return Http::FilterHeadersStatus::StopIteration;
      });
  EXPECT_CALL(*mock_upstream, resetStream());
  EXPECT_CALL(router_filter_interface_, onUpstreamHeaders(502, _, _, false));
  EXPECT_CALL(router_filter_interface_, onUpstreamData(BufferString("bad response"), _, true));

  auto original_headers = std::make_unique<DestructionTrackingResponseHeaderMap>(
      std::initializer_list<std::pair<std::string, std::string>>{{":status", "200"}},
      original_headers_destroyed);
  pool_callbacks->upstreamToDownstream().decodeHeaders(std::move(original_headers), false);

  EXPECT_FALSE(destroyed_while_on_stack);
  upstream_request_.reset();
  EXPECT_FALSE(original_headers_destroyed);
  router_filter_interface_.callbacks_.dispatcher_.clearDeferredDeleteList();
  EXPECT_TRUE(original_headers_destroyed);
}

// When both last_upstream_tx_byte_sent_ and last_upstream_rx_byte_received_ are set,
// UpstreamRequest::resetStream() skips resetting the completed codec stream, but must still call
// clearRequestEncoder() so subsequent callbacks do not access a released upstream.
TEST_F(UpstreamRequestTest, ResetStreamClearsRequestEncoderAfterUpstreamTxAndRxComplete) {
  MockGenericUpstream* mock_upstream_ptr = nullptr;
  UpstreamToDownstream* bridge = nullptr;
  std::shared_ptr<UpstreamCodecFilter> codec_filter;
  setupUpstreamAndGetBridge(mock_upstream_ptr, bridge, &codec_filter);

  auto& time_system = router_filter_interface_.callbacks_.dispatcher_.globalTimeSystem();
  auto& timing = upstream_request_->streamInfo().upstreamInfo()->upstreamTiming();
  timing.onLastUpstreamTxByteSent(time_system);
  timing.onFirstUpstreamRxByteReceived(time_system);
  timing.onLastUpstreamRxByteReceived(time_system);

  EXPECT_CALL(*mock_upstream_ptr, resetStream()).Times(0);
  EXPECT_CALL(*mock_upstream_ptr, readDisable(_)).Times(0);
  upstream_request_->resetStream();

  codec_filter->onAboveWriteBufferHighWatermark();
  codec_filter->onBelowWriteBufferLowWatermark();
  upstream_request_.reset();
}

} // namespace
} // namespace Router
} // namespace Envoy
