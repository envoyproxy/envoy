#include "source/common/common/utility.h"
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
                                 std::shared_ptr<UpstreamCodecFilter>* codec_filter = nullptr) {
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
                                stream_info_, std::nullopt);

    bridge = &pool_callbacks->upstreamToDownstream();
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

// An upstream filter can raise watermarks before the connection pool has a stream, e.g. ext_proc
// when its side stream backs up while it holds the request headers. The codec filter applies the
// outstanding ones once the stream is attached.
TEST_F(UpstreamRequestTest, EncoderFilterWatermarkBeforePoolReady) {
  auto filter = std::make_shared<NiceMock<Http::MockStreamFilter>>();

  EXPECT_CALL(*router_filter_interface_.cluster_info_, createFilterChain(_))
      .WillOnce([&](Http::FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.setFilterConfigName("");
        callbacks.addStreamFilter(filter);
        callbacks.addStreamDecoderFilter(std::make_shared<UpstreamCodecFilter>());
        return true;
      });

  initialize();
  ASSERT_NE(filter->encoder_callbacks_, nullptr);

  GenericConnectionPoolCallbacks* pool_callbacks = nullptr;
  EXPECT_CALL(*conn_pool_, newStream(_)).WillOnce([&](GenericConnectionPoolCallbacks* callbacks) {
    pool_callbacks = callbacks;
  });
  EXPECT_CALL(*filter, decodeHeaders(_, false))
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
  upstream_request_->acceptHeadersFromRouter(false);
  ASSERT_NE(pool_callbacks, nullptr);

  filter->encoder_callbacks_->onEncoderFilterAboveWriteBufferHighWatermark();
  filter->encoder_callbacks_->onEncoderFilterAboveWriteBufferHighWatermark();
  filter->encoder_callbacks_->onEncoderFilterBelowWriteBufferLowWatermark();

  auto upstream = std::make_unique<NiceMock<MockGenericUpstream>>();
  MockGenericUpstream* upstream_ptr = upstream.get();
  EXPECT_CALL(*upstream_ptr, readDisable(true));
  pool_callbacks->onPoolReady(std::move(upstream), host_, connection_info_provider_, stream_info_,
                              Http::Protocol::Http2);
  testing::Mock::VerifyAndClearExpectations(upstream_ptr);

  EXPECT_CALL(*upstream_ptr, readDisable(false));
  filter->encoder_callbacks_->onEncoderFilterBelowWriteBufferLowWatermark();
  testing::Mock::VerifyAndClearExpectations(upstream_ptr);

  EXPECT_CALL(router_filter_interface_.callbacks_, resetStream(_, _));
  filter->decoder_callbacks_->resetStream();
}

// Lowers the filter's encoder watermark from onUpstreamConnectionEstablished().
class LowerWatermarkOnConnect : public Http::UpstreamCallbacks {
public:
  explicit LowerWatermarkOnConnect(Http::MockStreamFilter& filter) : filter_(filter) {}

  void onHostSelected(const Upstream::HostDescriptionConstSharedPtr&) override {}
  void onUpstreamConnectionEstablished() override {
    filter_.encoder_callbacks_->onEncoderFilterBelowWriteBufferLowWatermark();
  }

private:
  Http::MockStreamFilter& filter_;
};

// Filters ahead of the codec filter get onUpstreamConnectionEstablished() first, when the stream is
// already attached. A low watermark raised there cancels the deferred high instead of resuming a
// stream that was never paused.
TEST_F(UpstreamRequestTest, EncoderFilterWatermarkLoweredOnConnectionEstablished) {
  auto filter = std::make_shared<NiceMock<Http::MockStreamFilter>>();
  Http::MockStreamFilter* filter_ptr = filter.get();
  LowerWatermarkOnConnect lowerer(*filter);
  ON_CALL(*filter, setDecoderFilterCallbacks(_))
      .WillByDefault([filter_ptr, &lowerer](Http::StreamDecoderFilterCallbacks& callbacks) {
        filter_ptr->decoder_callbacks_ = &callbacks;
        callbacks.upstreamCallbacks()->addUpstreamCallbacks(lowerer);
      });

  EXPECT_CALL(*router_filter_interface_.cluster_info_, createFilterChain(_))
      .WillOnce([&](Http::FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.setFilterConfigName("");
        callbacks.addStreamFilter(filter);
        callbacks.addStreamDecoderFilter(std::make_shared<UpstreamCodecFilter>());
        return true;
      });

  initialize();
  ASSERT_NE(filter->encoder_callbacks_, nullptr);

  GenericConnectionPoolCallbacks* pool_callbacks = nullptr;
  EXPECT_CALL(*conn_pool_, newStream(_)).WillOnce([&](GenericConnectionPoolCallbacks* callbacks) {
    pool_callbacks = callbacks;
  });
  EXPECT_CALL(*filter, decodeHeaders(_, false))
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
  upstream_request_->acceptHeadersFromRouter(false);
  ASSERT_NE(pool_callbacks, nullptr);

  filter->encoder_callbacks_->onEncoderFilterAboveWriteBufferHighWatermark();

  auto upstream = std::make_unique<NiceMock<MockGenericUpstream>>();
  MockGenericUpstream* upstream_ptr = upstream.get();
  EXPECT_CALL(*upstream_ptr, readDisable(_)).Times(0);
  pool_callbacks->onPoolReady(std::move(upstream), host_, connection_info_provider_, stream_info_,
                              Http::Protocol::Http2);
  testing::Mock::VerifyAndClearExpectations(upstream_ptr);

  EXPECT_CALL(router_filter_interface_.callbacks_, resetStream(_, _));
  filter->decoder_callbacks_->resetStream();
  upstream_request_.reset();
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
  EXPECT_CALL(router_filter_interface_.callbacks_,
              sendLocalReply(Http::Code::Forbidden, _, _, _, _));
  upstream_request_->acceptHeadersFromRouter(false);

  EXPECT_TRUE(filter->on_host_selected_called_);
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
  EXPECT_CALL(router_filter_interface_.callbacks_,
              sendLocalReply(Http::Code::Forbidden, _, _, _, _));
  upstream_request_->acceptHeadersFromRouter(false);

  EXPECT_TRUE(filter1->on_host_selected_called_);
  EXPECT_FALSE(filter2->on_host_selected_called_);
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

} // namespace
} // namespace Router
} // namespace Envoy
