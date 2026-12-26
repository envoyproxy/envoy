#include <memory>

#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/extensions/request_id/uuid/v3/uuid.pb.h"

#include "source/common/router/upstream_codec_filter.h"
#include "source/common/stream_info/filter_state_impl.h"
#include "source/common/stream_info/internal_connection_tunnel_state.h"
#include "source/common/tcp_proxy/tcp_proxy.h"
#include "source/common/tcp_proxy/upstream.h"

#include "test/common/formatter/command_extension.h"
#include "test/common/memory/memory_test_utility.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/http/stream_encoder.h"
#include "test/mocks/router/router_filter_interface.h"
#include "test/mocks/router/upstream_request.h"
#include "test/mocks/server/factory_context.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/mocks/tcp/mocks.h"
#include "test/mocks/upstream/host.h"
#include "test/mocks/upstream/load_balancer_context.h"
#include "test/test_common/environment.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/registry.h"
#include "test/test_common/test_runtime.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::AnyNumber;
using testing::EndsWith;
using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace TcpProxy {
namespace {
using envoy::extensions::filters::network::tcp_proxy::v3::TcpProxy;

class HttpUpstreamTest : public testing::TestWithParam<Http::CodecType> {
public:
  HttpUpstreamTest() {
    EXPECT_CALL(encoder_, getStream()).Times(AnyNumber());
    EXPECT_CALL(encoder_, encodeHeaders(_, false));
    EXPECT_CALL(encoder_, http1StreamEncoderOptions()).Times(AnyNumber());
    EXPECT_CALL(encoder_, enableTcpTunneling()).Times(AnyNumber());
    if (GetParam() == Http::CodecType::HTTP1) {
      ON_CALL(encoder_, http1StreamEncoderOptions())
          .WillByDefault(Return(Http::Http1StreamEncoderOptionsOptRef(stream_encoder_options_)));
    }
    EXPECT_CALL(stream_encoder_options_, enableHalfClose()).Times(AnyNumber());
    tcp_proxy_.mutable_tunneling_config()->set_hostname("default.host.com:443");
  }

  std::shared_ptr<StreamInfo::InternalConnectionTunnelState> enableResponsePublication() {
    tcp_proxy_.mutable_tunneling_config()->set_propagate_response_headers(true);
    auto state = std::make_shared<StreamInfo::InternalConnectionTunnelState>();
    downstream_stream_info_.filterState()->setData(
        StreamInfo::InternalConnectionTunnelState::serverKey(), state,
        StreamInfo::FilterState::Connection);
    return state;
  }

  void setupUpstream() {
    config_ = std::make_unique<TunnelingConfigHelperImpl>(scope_, tcp_proxy_, context_);
    upstream_ = std::make_unique<HttpUpstream>(callbacks_, *this->config_, downstream_stream_info_,
                                               GetParam());
    upstream_->setRequestEncoder(encoder_, true);
  }

  NiceMock<StreamInfo::MockStreamInfo> downstream_stream_info_;
  Http::MockRequestEncoder encoder_;
  Http::MockHttp1StreamEncoderOptions stream_encoder_options_;
  NiceMock<Tcp::ConnectionPool::MockUpstreamCallbacks> callbacks_;
  TcpProxy tcp_proxy_;
  NiceMock<Stats::MockStore> store_;
  Stats::MockScope& scope_{store_.mockScope()};
  std::unique_ptr<TunnelingConfigHelper> config_;
  std::unique_ptr<HttpUpstream> upstream_;
  NiceMock<Server::Configuration::MockFactoryContext> context_;
};

INSTANTIATE_TEST_SUITE_P(H1H2H3Codecs, HttpUpstreamTest,
                         ::testing::Values(Http::CodecType::HTTP1, Http::CodecType::HTTP2,
                                           Http::CodecType::HTTP3));

TEST_P(HttpUpstreamTest, WriteUpstream) {
  this->setupUpstream();
  EXPECT_CALL(this->encoder_, encodeData(BufferString("foo"), false));
  Buffer::OwnedImpl buffer1("foo");
  this->upstream_->encodeData(buffer1, false);

  EXPECT_CALL(this->encoder_, encodeData(BufferString("bar"), true));
  Buffer::OwnedImpl buffer2("bar");
  this->upstream_->encodeData(buffer2, true);

  // New upstream with no encoder.
  this->upstream_ = std::make_unique<HttpUpstream>(this->callbacks_, *this->config_,
                                                   this->downstream_stream_info_, GetParam());
  this->upstream_->encodeData(buffer2, true);
}

TEST_P(HttpUpstreamTest, WriteDownstream) {
  this->setupUpstream();
  EXPECT_CALL(this->callbacks_, onUpstreamData(BufferString("foo"), false));
  Buffer::OwnedImpl buffer1("foo");
  this->upstream_->responseDecoder().decodeData(buffer1, false);

  EXPECT_CALL(this->callbacks_, onUpstreamData(BufferString("bar"), true));
  Buffer::OwnedImpl buffer2("bar");
  this->upstream_->responseDecoder().decodeData(buffer2, true);
}

TEST_P(HttpUpstreamTest, InvalidUpgradeWithEarlyFin) {
  auto tunnel_state = enableResponsePublication();
  this->setupUpstream();
  EXPECT_CALL(this->callbacks_, onEvent(_));
  Http::ResponseHeaderMapPtr headers{new Http::TestResponseHeaderMapImpl{{":status", "200"}}};
  this->upstream_->responseDecoder().decodeHeaders(std::move(headers), true);
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(tunnel_state->getField(":status")));
  EXPECT_EQ(nullptr, tunnel_state->serializeAsProto());
}

TEST_P(HttpUpstreamTest, InvalidUpgradeWithNon200) {
  auto tunnel_state = enableResponsePublication();
  this->setupUpstream();
  EXPECT_CALL(this->callbacks_, onEvent(_));
  Http::ResponseHeaderMapPtr headers{new Http::TestResponseHeaderMapImpl{{":status", "301"}}};
  this->upstream_->responseDecoder().decodeHeaders(std::move(headers), false);
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(tunnel_state->getField(":status")));
  EXPECT_EQ(nullptr, tunnel_state->serializeAsProto());
}

// The outer request uses the client side of an internal connection. Only a successful,
// still-open tunnel may publish information to that connection's access logs.
TEST_P(HttpUpstreamTest, PublishesEstablishedTunnelHeaders) {
  auto tunnel_state = enableResponsePublication();
  setupUpstream();
  Http::ResponseHeaderMapPtr headers{
      new Http::TestResponseHeaderMapImpl{{":status", "200"}, {"x-destination-ip", "192.0.2.1"}}};
  upstream_->responseDecoder().decodeHeaders(std::move(headers), false);
  // Readers reach the headers through the shared tunnel state, which holds the same header map as
  // the existing propagate_response_headers object.
  EXPECT_TRUE(tunnel_state->hasFieldSupport());
  const absl::string_view ip =
      absl::get<absl::string_view>(tunnel_state->getField("X-Destination-IP"));
  EXPECT_EQ("192.0.2.1", ip);
  EXPECT_NE(nullptr, tunnel_state->serializeAsProto());
  const auto* response =
      downstream_stream_info_.filterState()->getDataReadOnly<TunnelResponseHeaders>(
          TunnelResponseHeaders::key());
  ASSERT_NE(nullptr, response);
  const auto values = response->value().get(Http::LowerCaseString("x-destination-ip"));
  ASSERT_EQ(1, values.size());
  EXPECT_EQ(ip.data(), values[0]->value().getStringView().data());
}

TEST_P(HttpUpstreamTest, DoesNotPublishTunnelHeadersByDefault) {
  auto tunnel_state = std::make_shared<StreamInfo::InternalConnectionTunnelState>();
  downstream_stream_info_.filterState()->setData(
      StreamInfo::InternalConnectionTunnelState::serverKey(), tunnel_state,
      StreamInfo::FilterState::LifeSpan::Connection);
  setupUpstream();
  Http::ResponseHeaderMapPtr headers{new Http::TestResponseHeaderMapImpl{{":status", "200"}}};
  upstream_->responseDecoder().decodeHeaders(std::move(headers), false);
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(tunnel_state->getField(":status")));
  EXPECT_EQ(nullptr, tunnel_state->serializeAsProto());
  EXPECT_FALSE(
      downstream_stream_info_.filterState()->hasDataWithName(TunnelResponseHeaders::key()));
}

TEST(InternalConnectionTunnelStateTest, MissingAndRepeatedFieldsAreAbsent) {
  Http::ResponseHeaderMapPtr headers{new Http::TestResponseHeaderMapImpl{
      {":status", "200"}, {"x-ip", "192.0.2.1"}, {"x-ip", "192.0.2.2"}, {"x-empty", ""}}};
  StreamInfo::InternalConnectionTunnelState state;
  state.setResponseHeaders(std::make_shared<TunnelResponseHeaders>(std::move(headers)));
  EXPECT_TRUE(state.hasFieldSupport());
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(state.getField("missing")));
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(state.getField("x-ip")));
  EXPECT_EQ("", absl::get<absl::string_view>(state.getField("x-empty")));
}

// The downstream propagate_response_headers object keeps its existing behavior: no field access.
TEST(TunnelResponseHeadersTest, HasNoFieldSupport) {
  TunnelResponseHeaders response(Http::ResponseHeaderMapPtr{
      new Http::TestResponseHeaderMapImpl{{":status", "200"}, {"x-ip", "192.0.2.1"}}});
  EXPECT_FALSE(response.hasFieldSupport());
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(response.getField("x-ip")));
}

TEST(TunnelingConfigHelperImplTest, SharesTheHeaderObjectAndPreservesFailureDiagnostics) {
  NiceMock<Server::Configuration::MockFactoryContext> context;
  NiceMock<Stats::MockStore> store;
  TcpProxy config;
  auto* tunneling = config.mutable_tunneling_config();
  tunneling->set_hostname("example.com:443");
  tunneling->set_propagate_response_headers(true);
  TunnelingConfigHelperImpl helper(store.mockScope(), config, context);
  auto server = std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::Connection);

  // The option is harmless on a normal TCP listener, which has no shared tunnel state.
  Http::ResponseHeaderMapPtr ordinary{new Http::TestResponseHeaderMapImpl{{":status", "200"}}};
  helper.propagateResponseHeaders(std::move(ordinary), server, true);
  EXPECT_TRUE(server->hasDataWithName(TunnelResponseHeaders::key()));
  auto tunnel_state = std::make_shared<StreamInfo::InternalConnectionTunnelState>();
  server->setData(StreamInfo::InternalConnectionTunnelState::serverKey(), tunnel_state,
                  StreamInfo::FilterState::Connection);
  Http::ResponseHeaderMapPtr failed{new Http::TestResponseHeaderMapImpl{{":status", "503"}}};
  helper.propagateResponseHeaders(std::move(failed), server, false);
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(tunnel_state->getField(":status")));
  EXPECT_EQ(std::nullopt, tunnel_state->serializeAsString());
  EXPECT_EQ(nullptr, tunnel_state->serializeAsProto());
  EXPECT_EQ("503", server->getDataReadOnly<TunnelResponseHeaders>(TunnelResponseHeaders::key())
                       ->value()
                       .get(Http::Headers::get().Status)[0]
                       ->value()
                       .getStringView());
  Http::ResponseHeaderMapPtr accepted{new Http::TestResponseHeaderMapImpl{{":status", "200"}}};
  helper.propagateResponseHeaders(std::move(accepted), server, true);
  // Both readers see the same header map, without a copy.
  const absl::string_view status = absl::get<absl::string_view>(tunnel_state->getField(":status"));
  EXPECT_EQ("200", status);
  EXPECT_EQ(status.data(),
            server->getDataReadOnly<TunnelResponseHeaders>(TunnelResponseHeaders::key())
                ->value()
                .get(Http::Headers::get().Status)[0]
                ->value()
                .getStringView()
                .data());
}

TEST_P(HttpUpstreamTest, ReadDisable) {
  this->setupUpstream();
  EXPECT_CALL(this->encoder_.stream_, readDisable(true));
  EXPECT_TRUE(this->upstream_->readDisable(true));

  EXPECT_CALL(this->encoder_.stream_, readDisable(false));
  EXPECT_TRUE(this->upstream_->readDisable(false));

  // New upstream with no encoder.
  this->upstream_ = std::make_unique<HttpUpstream>(this->callbacks_, *this->config_,
                                                   this->downstream_stream_info_, GetParam());
  EXPECT_FALSE(this->upstream_->readDisable(true));
}

TEST_P(HttpUpstreamTest, AddBytesSentCallbackForCoverage) {
  this->setupUpstream();
  this->upstream_->addBytesSentCallback([&](uint64_t) { return true; });
}

TEST_P(HttpUpstreamTest, DownstreamDisconnect) {
  this->setupUpstream();
  EXPECT_CALL(this->encoder_.stream_, resetStream(Http::StreamResetReason::LocalReset));
  EXPECT_CALL(this->callbacks_, onEvent(_)).Times(0);
  EXPECT_TRUE(this->upstream_->onDownstreamEvent(Network::ConnectionEvent::LocalClose) == nullptr);
}

TEST_P(HttpUpstreamTest, UpstreamReset) {
  this->setupUpstream();
  EXPECT_CALL(this->encoder_.stream_, resetStream(_)).Times(0);
  EXPECT_CALL(this->callbacks_, onEvent(Network::ConnectionEvent::LocalClose));
  this->upstream_->onResetStream(Http::StreamResetReason::ConnectionTermination, "");
  EXPECT_EQ(this->upstream_->detectedCloseType(), StreamInfo::DetectedCloseType::Normal);
}

// Remote-originated reset reasons should produce RemoteClose.
TEST_P(HttpUpstreamTest, UpstreamRemoteResetProducesRemoteClose) {
  this->setupUpstream();
  testing::Mock::VerifyAndClearExpectations(&this->encoder_);
  EXPECT_CALL(this->encoder_, getStream()).Times(AnyNumber());
  EXPECT_CALL(this->encoder_, encodeHeaders(_, false)).Times(AnyNumber());
  EXPECT_CALL(this->encoder_, http1StreamEncoderOptions()).Times(AnyNumber());
  EXPECT_CALL(this->encoder_, enableTcpTunneling()).Times(AnyNumber());

  const Http::StreamResetReason remote_reasons[] = {
      Http::StreamResetReason::RemoteReset,
      Http::StreamResetReason::RemoteRefusedStreamReset,
      Http::StreamResetReason::RemoteConnectionFailure,
      Http::StreamResetReason::RemoteResetNoError,
  };

  for (const auto reason : remote_reasons) {
    this->setupUpstream();
    EXPECT_CALL(this->encoder_.stream_, resetStream(_)).Times(0);
    EXPECT_CALL(this->callbacks_, onEvent(Network::ConnectionEvent::RemoteClose));
    this->upstream_->onResetStream(reason, "");
    EXPECT_EQ(this->upstream_->detectedCloseType(), StreamInfo::DetectedCloseType::RemoteReset);
  }
}

// Local-originated reset reasons should produce LocalClose.
TEST_P(HttpUpstreamTest, UpstreamLocalResetProducesLocalClose) {
  this->setupUpstream();
  testing::Mock::VerifyAndClearExpectations(&this->encoder_);
  EXPECT_CALL(this->encoder_, getStream()).Times(AnyNumber());
  EXPECT_CALL(this->encoder_, encodeHeaders(_, false)).Times(AnyNumber());
  EXPECT_CALL(this->encoder_, http1StreamEncoderOptions()).Times(AnyNumber());
  EXPECT_CALL(this->encoder_, enableTcpTunneling()).Times(AnyNumber());

  const Http::StreamResetReason local_reasons[] = {
      Http::StreamResetReason::LocalReset,
      Http::StreamResetReason::LocalRefusedStreamReset,
      Http::StreamResetReason::LocalConnectionFailure,
      Http::StreamResetReason::ConnectionTimeout,
      Http::StreamResetReason::ConnectionTermination,
      Http::StreamResetReason::ConnectError,
      Http::StreamResetReason::Overflow,
      Http::StreamResetReason::ProtocolError,
      Http::StreamResetReason::OverloadManager,
      Http::StreamResetReason::Http1PrematureUpstreamHalfClose,
  };

  for (const auto reason : local_reasons) {
    this->setupUpstream();
    EXPECT_CALL(this->encoder_.stream_, resetStream(_)).Times(0);
    EXPECT_CALL(this->callbacks_, onEvent(Network::ConnectionEvent::LocalClose));
    this->upstream_->onResetStream(reason, "");
    EXPECT_EQ(this->upstream_->detectedCloseType(), StreamInfo::DetectedCloseType::Normal);
  }
}

TEST_P(HttpUpstreamTest, UpstreamRemoteResetAfterStreamCompleteProducesLocalClose) {
  this->setupUpstream();
  testing::Mock::VerifyAndClearExpectations(&this->encoder_);
  EXPECT_CALL(this->encoder_, getStream()).Times(AnyNumber());
  EXPECT_CALL(this->encoder_, encodeHeaders(_, false)).Times(AnyNumber());
  EXPECT_CALL(this->encoder_, http1StreamEncoderOptions()).Times(AnyNumber());
  EXPECT_CALL(this->encoder_, enableTcpTunneling()).Times(AnyNumber());

  EXPECT_CALL(this->callbacks_, onEvent(_)).Times(AnyNumber());

  const Http::StreamResetReason remote_reasons[] = {
      Http::StreamResetReason::RemoteReset,
      Http::StreamResetReason::RemoteRefusedStreamReset,
      Http::StreamResetReason::RemoteConnectionFailure,
      Http::StreamResetReason::RemoteResetNoError,
  };
  for (const auto reason : remote_reasons) {
    this->setupUpstream();
    this->upstream_->doneReading();
    EXPECT_CALL(this->encoder_.stream_, resetStream(_)).Times(0);
    EXPECT_CALL(this->callbacks_, onEvent(Network::ConnectionEvent::LocalClose));
    this->upstream_->onResetStream(reason, "");
    EXPECT_EQ(this->upstream_->detectedCloseType(), StreamInfo::DetectedCloseType::Normal);
  }
}

TEST_P(HttpUpstreamTest, UpstreamRemoteResetBeforeStreamCompleteProducesRemoteClose) {
  this->setupUpstream();
  testing::Mock::VerifyAndClearExpectations(&this->encoder_);
  EXPECT_CALL(this->encoder_, getStream()).Times(AnyNumber());
  EXPECT_CALL(this->encoder_, encodeHeaders(_, false)).Times(AnyNumber());
  EXPECT_CALL(this->encoder_, http1StreamEncoderOptions()).Times(AnyNumber());
  EXPECT_CALL(this->encoder_, enableTcpTunneling()).Times(AnyNumber());

  // Stream has NOT completed - doneReading() is intentionally not called.
  // Remote reset before completion SHOULD propagate as RemoteReset downstream.
  EXPECT_CALL(this->encoder_.stream_, resetStream(_)).Times(0);
  EXPECT_CALL(this->callbacks_, onEvent(Network::ConnectionEvent::RemoteClose));
  this->upstream_->onResetStream(Http::StreamResetReason::RemoteReset, "");
  EXPECT_EQ(this->upstream_->detectedCloseType(), StreamInfo::DetectedCloseType::RemoteReset);
}

TEST_P(HttpUpstreamTest, UpstreamWatermarks) {
  this->setupUpstream();
  EXPECT_CALL(this->callbacks_, onAboveWriteBufferHighWatermark());
  this->upstream_->onAboveWriteBufferHighWatermark();

  EXPECT_CALL(this->callbacks_, onBelowWriteBufferLowWatermark());
  this->upstream_->onBelowWriteBufferLowWatermark();
}

class MockHttpConnPoolCallbacks : public HttpConnPool::Callbacks {
public:
  MOCK_METHOD(void, onSuccess, (Http::RequestEncoder * request_encoder));
  MOCK_METHOD(void, onFailure, ());
};

TEST_P(HttpUpstreamTest, DownstreamDisconnectBeforeConnectResponse) {
  this->setupUpstream();
  auto conn_pool_callbacks = std::make_unique<MockHttpConnPoolCallbacks>();
  auto conn_pool_callbacks_raw = conn_pool_callbacks.get();
  this->upstream_->setConnPoolCallbacks(std::move(conn_pool_callbacks));
  EXPECT_CALL(*conn_pool_callbacks_raw, onFailure());
  EXPECT_CALL(*conn_pool_callbacks_raw, onSuccess(_)).Times(0);
  EXPECT_TRUE(this->upstream_->onDownstreamEvent(Network::ConnectionEvent::LocalClose) == nullptr);
}

TEST_P(HttpUpstreamTest, OnSuccessCalledOnValidResponse) {
  this->setupUpstream();
  auto conn_pool_callbacks = std::make_unique<MockHttpConnPoolCallbacks>();
  auto conn_pool_callbacks_raw = conn_pool_callbacks.get();
  this->upstream_->setConnPoolCallbacks(std::move(conn_pool_callbacks));
  EXPECT_CALL(*conn_pool_callbacks_raw, onFailure()).Times(0);
  EXPECT_CALL(*conn_pool_callbacks_raw, onSuccess(_));
  Http::ResponseHeaderMapPtr headers{new Http::TestResponseHeaderMapImpl{{":status", "200"}}};
  this->upstream_->responseDecoder().decodeHeaders(std::move(headers), false);
}

TEST_P(HttpUpstreamTest, OnFailureCalledOnInvalidResponse) {
  this->setupUpstream();
  auto conn_pool_callbacks = std::make_unique<MockHttpConnPoolCallbacks>();
  auto conn_pool_callbacks_raw = conn_pool_callbacks.get();
  this->upstream_->setConnPoolCallbacks(std::move(conn_pool_callbacks));
  EXPECT_CALL(*conn_pool_callbacks_raw, onFailure());
  EXPECT_CALL(*conn_pool_callbacks_raw, onSuccess(_)).Times(0);
  Http::ResponseHeaderMapPtr headers{new Http::TestResponseHeaderMapImpl{{":status", "404"}}};
  this->upstream_->responseDecoder().decodeHeaders(std::move(headers), false);
}

TEST_P(HttpUpstreamTest, TunnelResponseStatusCapturedOnInvalidResponse) {
  this->setupUpstream();
  auto conn_pool_callbacks = std::make_unique<MockHttpConnPoolCallbacks>();
  auto conn_pool_callbacks_raw = conn_pool_callbacks.get();
  this->upstream_->setConnPoolCallbacks(std::move(conn_pool_callbacks));
  auto mock_upstream_info = std::make_shared<NiceMock<StreamInfo::MockUpstreamInfo>>();
  ON_CALL(this->downstream_stream_info_, upstreamInfo()).WillByDefault(Return(mock_upstream_info));
  EXPECT_CALL(*mock_upstream_info,
              setUpstreamTransportFailureReason(absl::string_view("tunnel_response:403")));
  EXPECT_CALL(*conn_pool_callbacks_raw, onFailure());
  EXPECT_CALL(*conn_pool_callbacks_raw, onSuccess(_)).Times(0);
  Http::ResponseHeaderMapPtr headers{new Http::TestResponseHeaderMapImpl{{":status", "403"}}};
  this->upstream_->responseDecoder().decodeHeaders(std::move(headers), false);
  EXPECT_EQ(this->upstream_->tunnelResponseStatus(), 403);
}

TEST_P(HttpUpstreamTest, TunnelResponseStatusCaptured401) {
  this->setupUpstream();
  auto conn_pool_callbacks = std::make_unique<MockHttpConnPoolCallbacks>();
  auto conn_pool_callbacks_raw = conn_pool_callbacks.get();
  this->upstream_->setConnPoolCallbacks(std::move(conn_pool_callbacks));
  EXPECT_CALL(*conn_pool_callbacks_raw, onFailure());
  Http::ResponseHeaderMapPtr headers{new Http::TestResponseHeaderMapImpl{{":status", "401"}}};
  this->upstream_->responseDecoder().decodeHeaders(std::move(headers), false);
  EXPECT_EQ(this->upstream_->tunnelResponseStatus(), 401);
}

TEST_P(HttpUpstreamTest, TunnelResponseStatusCaptured500) {
  this->setupUpstream();
  auto conn_pool_callbacks = std::make_unique<MockHttpConnPoolCallbacks>();
  auto conn_pool_callbacks_raw = conn_pool_callbacks.get();
  this->upstream_->setConnPoolCallbacks(std::move(conn_pool_callbacks));
  EXPECT_CALL(*conn_pool_callbacks_raw, onFailure());
  Http::ResponseHeaderMapPtr headers{new Http::TestResponseHeaderMapImpl{{":status", "500"}}};
  this->upstream_->responseDecoder().decodeHeaders(std::move(headers), false);
  EXPECT_EQ(this->upstream_->tunnelResponseStatus(), 500);
}

TEST_P(HttpUpstreamTest, TunnelResponseStatusNotSetOnValidResponse) {
  this->setupUpstream();
  auto conn_pool_callbacks = std::make_unique<MockHttpConnPoolCallbacks>();
  auto conn_pool_callbacks_raw = conn_pool_callbacks.get();
  this->upstream_->setConnPoolCallbacks(std::move(conn_pool_callbacks));
  EXPECT_CALL(*conn_pool_callbacks_raw, onSuccess(_));
  Http::ResponseHeaderMapPtr headers{new Http::TestResponseHeaderMapImpl{{":status", "200"}}};
  this->upstream_->responseDecoder().decodeHeaders(std::move(headers), false);
  EXPECT_EQ(this->upstream_->tunnelResponseStatus(), 0);
}

TEST_P(HttpUpstreamTest, DumpsResponseDecoderWithoutAllocatingMemory) {
  std::array<char, 256> buffer;
  OutputBufferStream ostream{buffer.data(), buffer.size()};
  this->setupUpstream();

  Memory::TestUtil::MemoryTest memory_test;
  this->upstream_->responseDecoder().dumpState(ostream, 1);
  EXPECT_EQ(memory_test.consumedBytes(), 0);
  EXPECT_THAT(ostream.contents(), EndsWith("has not implemented dumpState\n"));
}

TEST_P(HttpUpstreamTest, UpstreamTrailersMarksDoneReading) {
  this->setupUpstream();
  EXPECT_CALL(this->encoder_.stream_, resetStream(_)).Times(0);
  this->upstream_->doneWriting();
  Http::ResponseTrailerMapPtr trailers{new Http::TestResponseTrailerMapImpl{{"key", "value"}}};
  this->upstream_->responseDecoder().decodeTrailers(std::move(trailers));
}

TEST_P(HttpUpstreamTest, UpstreamTrailersPropagateFinDownstream) {
  setupUpstream();
  EXPECT_CALL(encoder_.stream_, resetStream(_)).Times(0);
  upstream_->doneWriting();
  EXPECT_CALL(callbacks_, onUpstreamData(BufferString(""), true));
  Http::ResponseTrailerMapPtr trailers{new Http::TestResponseTrailerMapImpl{{"key", "value"}}};
  upstream_->responseDecoder().decodeTrailers(std::move(trailers));
}

class HttpUpstreamRequestEncoderTest : public testing::TestWithParam<Http::CodecType> {
public:
  HttpUpstreamRequestEncoderTest() {
    EXPECT_CALL(encoder_, getStream()).Times(AnyNumber());
    EXPECT_CALL(encoder_, http1StreamEncoderOptions()).Times(AnyNumber());
    EXPECT_CALL(this->encoder_, enableTcpTunneling()).Times(AnyNumber());

    if (GetParam() == Http::CodecType::HTTP1) {
      ON_CALL(encoder_, http1StreamEncoderOptions())
          .WillByDefault(Return(Http::Http1StreamEncoderOptionsOptRef(stream_encoder_options_)));
      is_http2_ = false;
    }
    tcp_proxy_.mutable_tunneling_config()->set_hostname("default.host.com:443");
  }

  void setupUpstream() {
    config_ = std::make_unique<TunnelingConfigHelperImpl>(scope_, tcp_proxy_, context_);
    upstream_ = std::make_unique<HttpUpstream>(callbacks_, *this->config_,
                                               this->downstream_stream_info_, GetParam());
  }

  void populateMetadata(envoy::config::core::v3::Metadata& metadata, const std::string& ns,
                        const std::string& key, const std::string& value) {
    Protobuf::Struct struct_obj;
    auto& fields_map = *struct_obj.mutable_fields();
    fields_map[key] = ValueUtil::stringValue(value);
    (*metadata.mutable_filter_metadata())[ns] = struct_obj;
  }

  NiceMock<StreamInfo::MockStreamInfo> downstream_stream_info_;
  Http::MockRequestEncoder encoder_;
  Http::MockHttp1StreamEncoderOptions stream_encoder_options_;
  NiceMock<Tcp::ConnectionPool::MockUpstreamCallbacks> callbacks_;
  NiceMock<Server::Configuration::MockFactoryContext> context_;

  std::unique_ptr<HttpUpstream> upstream_;
  TcpProxy tcp_proxy_;
  NiceMock<Stats::MockStore> store_;
  Stats::MockScope& scope_{store_.mockScope()};
  std::unique_ptr<TunnelingConfigHelper> config_;
  bool is_http2_ = true;
};

INSTANTIATE_TEST_SUITE_P(H1H2H3Codecs, HttpUpstreamRequestEncoderTest,
                         ::testing::Values(Http::CodecType::HTTP1, Http::CodecType::HTTP2,
                                           Http::CodecType::HTTP3));

TEST_P(HttpUpstreamRequestEncoderTest, RequestEncoder) {
  this->setupUpstream();
  std::unique_ptr<Http::RequestHeaderMapImpl> expected_headers;
  expected_headers = Http::createHeaderMap<Http::RequestHeaderMapImpl>({
      {Http::Headers::get().Method, "CONNECT"},
      {Http::Headers::get().Host, this->config_->host(this->downstream_stream_info_)},
  });

  EXPECT_CALL(this->encoder_, encodeHeaders(HeaderMapEqualRef(expected_headers.get()), false));
  this->upstream_->setRequestEncoder(this->encoder_, false);
}

TEST_P(HttpUpstreamRequestEncoderTest, RequestEncoderUsePost) {
  this->tcp_proxy_.mutable_tunneling_config()->set_use_post(true);
  this->setupUpstream();
  std::unique_ptr<Http::RequestHeaderMapImpl> expected_headers;
  expected_headers = Http::createHeaderMap<Http::RequestHeaderMapImpl>({
      {Http::Headers::get().Method, "POST"},
      {Http::Headers::get().Host, this->config_->host(this->downstream_stream_info_)},
      {Http::Headers::get().Path, "/"},
  });

  if (this->is_http2_) {
    expected_headers->addReference(Http::Headers::get().Scheme,
                                   Http::Headers::get().SchemeValues.Http);
  }

  EXPECT_CALL(this->encoder_, encodeHeaders(HeaderMapEqualRef(expected_headers.get()), false));
  this->upstream_->setRequestEncoder(this->encoder_, false);
}

TEST_P(HttpUpstreamRequestEncoderTest, RequestEncoderUsePostWithCustomPath) {
  this->tcp_proxy_.mutable_tunneling_config()->set_use_post(true);
  this->tcp_proxy_.mutable_tunneling_config()->set_post_path("/test");
  this->setupUpstream();
  std::unique_ptr<Http::RequestHeaderMapImpl> expected_headers;
  expected_headers = Http::createHeaderMap<Http::RequestHeaderMapImpl>({
      {Http::Headers::get().Method, "POST"},
      {Http::Headers::get().Host, this->config_->host(this->downstream_stream_info_)},
      {Http::Headers::get().Path, "/test"},
  });

  if (this->is_http2_) {
    expected_headers->addReference(Http::Headers::get().Scheme,
                                   Http::Headers::get().SchemeValues.Http);
  }

  EXPECT_CALL(this->encoder_, encodeHeaders(HeaderMapEqualRef(expected_headers.get()), false));
  this->upstream_->setRequestEncoder(this->encoder_, false);
}

TEST_P(HttpUpstreamRequestEncoderTest, RequestIdGeneratedWhenEnabled) {
  envoy::extensions::filters::network::http_connection_manager::v3::RequestIDExtension reqid_ext;
  envoy::extensions::request_id::uuid::v3::UuidRequestIdConfig uuid_cfg;
  std::ignore = reqid_ext.mutable_typed_config()->PackFrom(uuid_cfg);
  *this->tcp_proxy_.mutable_tunneling_config()->mutable_request_id_extension() = reqid_ext;
  this->setupUpstream();

  EXPECT_CALL(this->encoder_, encodeHeaders(_, false))
      .WillOnce([&](const Http::RequestHeaderMap& headers, bool) {
        const auto* rid = headers.RequestId();
        EXPECT_NE(rid, nullptr);
        if (rid != nullptr) {
          EXPECT_FALSE(rid->value().empty());
        }
        return Http::okStatus();
      });

  this->upstream_->setRequestEncoder(this->encoder_, false);
}

MATCHER(HasNonEmptyTunnelRequestId, "Struct has non-empty tunnel_request_id") {
  const Protobuf::Struct& st = arg;
  const auto& fields = st.fields();
  auto it = fields.find("tunnel_request_id");
  return it != fields.end() && !it->second.string_value().empty();
}

TEST_P(HttpUpstreamRequestEncoderTest, RequestIdStoredInDynamicMetadataWhenEnabled) {
  envoy::extensions::filters::network::http_connection_manager::v3::RequestIDExtension reqid_ext;
  envoy::extensions::request_id::uuid::v3::UuidRequestIdConfig uuid_cfg;
  std::ignore = reqid_ext.mutable_typed_config()->PackFrom(uuid_cfg);
  *this->tcp_proxy_.mutable_tunneling_config()->mutable_request_id_extension() = reqid_ext;
  this->setupUpstream();
  EXPECT_CALL(this->downstream_stream_info_,
              setDynamicMetadata("envoy.filters.network.tcp_proxy", HasNonEmptyTunnelRequestId()));
  EXPECT_CALL(this->encoder_, encodeHeaders(_, false)).WillOnce(Return(Http::okStatus()));
  this->upstream_->setRequestEncoder(this->encoder_, false);
}

TEST_P(HttpUpstreamRequestEncoderTest, RequestIdHeaderOverrideAndMetadataKeyOverride) {
  envoy::extensions::filters::network::http_connection_manager::v3::RequestIDExtension reqid_ext;
  envoy::extensions::request_id::uuid::v3::UuidRequestIdConfig uuid_cfg;
  std::ignore = reqid_ext.mutable_typed_config()->PackFrom(uuid_cfg);
  auto* tunneling = this->tcp_proxy_.mutable_tunneling_config();
  *tunneling->mutable_request_id_extension() = reqid_ext;
  tunneling->set_request_id_header("x-rid");
  tunneling->set_request_id_metadata_key("rid");
  this->setupUpstream();

  EXPECT_CALL(this->encoder_, encodeHeaders(_, false))
      .WillOnce([&](const Http::RequestHeaderMap& headers, bool) {
        // The default x-request-id should be removed if a custom header is configured.
        EXPECT_EQ(nullptr, headers.RequestId());
        const auto custom = headers.get(Http::LowerCaseString("x-rid"));
        EXPECT_EQ(1, custom.size());
        EXPECT_FALSE(custom[0]->value().empty());
        return Http::okStatus();
      });

  EXPECT_CALL(this->downstream_stream_info_, setDynamicMetadata(_, _))
      .WillOnce([](absl::string_view ns, const Protobuf::Struct& st) {
        EXPECT_EQ(ns, "envoy.filters.network.tcp_proxy");
        const auto& fields = st.fields();
        auto it = fields.find("rid");
        EXPECT_TRUE(it != fields.end());
      });

  this->upstream_->setRequestEncoder(this->encoder_, false);
}

TEST_P(HttpUpstreamRequestEncoderTest, RequestEncoderConnectWithCustomPath) {
  this->tcp_proxy_.mutable_tunneling_config()->set_use_post(false);
  this->tcp_proxy_.mutable_tunneling_config()->set_post_path("/test");
  EXPECT_THROW_WITH_MESSAGE(this->setupUpstream(), EnvoyException,
                            "Can't set a post path when POST method isn't used");
}

TEST_P(HttpUpstreamRequestEncoderTest, RequestEncoderHeaders) {
  auto* header = this->tcp_proxy_.mutable_tunneling_config()->add_headers_to_add();
  auto* hdr = header->mutable_header();
  hdr->set_key("header0");
  hdr->set_value("value0");

  header = this->tcp_proxy_.mutable_tunneling_config()->add_headers_to_add();
  hdr = header->mutable_header();
  hdr->set_key("header1");
  hdr->set_value("value1");
  header->set_append_action(envoy::config::core::v3::HeaderValueOption::APPEND_IF_EXISTS_OR_ADD);

  header = this->tcp_proxy_.mutable_tunneling_config()->add_headers_to_add();
  hdr = header->mutable_header();
  hdr->set_key("header1");
  hdr->set_value("value2");
  header->set_append_action(envoy::config::core::v3::HeaderValueOption::APPEND_IF_EXISTS_OR_ADD);

  this->setupUpstream();
  std::unique_ptr<Http::RequestHeaderMapImpl> expected_headers;
  expected_headers = Http::createHeaderMap<Http::RequestHeaderMapImpl>({
      {Http::Headers::get().Method, "CONNECT"},
      {Http::Headers::get().Host, this->config_->host(this->downstream_stream_info_)},
  });

  expected_headers->setCopy(Http::LowerCaseString("header0"), "value0");
  expected_headers->addCopy(Http::LowerCaseString("header1"), "value1");
  expected_headers->addCopy(Http::LowerCaseString("header1"), "value2");

  EXPECT_CALL(this->encoder_, encodeHeaders(HeaderMapEqualRef(expected_headers.get()), false));
  this->upstream_->setRequestEncoder(this->encoder_, false);
}

TEST_P(HttpUpstreamRequestEncoderTest, ConfigReuse) {
  auto* header = this->tcp_proxy_.mutable_tunneling_config()->add_headers_to_add();
  auto* hdr = header->mutable_header();
  hdr->set_key("key");
  hdr->set_value("value1");
  header->set_append_action(envoy::config::core::v3::HeaderValueOption::APPEND_IF_EXISTS_OR_ADD);

  header = this->tcp_proxy_.mutable_tunneling_config()->add_headers_to_add();
  hdr = header->mutable_header();
  hdr->set_key("key");
  hdr->set_value("value2");
  header->set_append_action(envoy::config::core::v3::HeaderValueOption::APPEND_IF_EXISTS_OR_ADD);

  this->setupUpstream();
  std::unique_ptr<Http::RequestHeaderMapImpl> expected_headers;
  expected_headers = Http::createHeaderMap<Http::RequestHeaderMapImpl>({
      {Http::Headers::get().Method, "CONNECT"},
      {Http::Headers::get().Host, this->config_->host(this->downstream_stream_info_)},
  });

  expected_headers->setCopy(Http::LowerCaseString("key"), "value1");
  expected_headers->addCopy(Http::LowerCaseString("key"), "value2");

  expected_headers->setCopy(Http::LowerCaseString("key"), "value1");
  expected_headers->addCopy(Http::LowerCaseString("key"), "value2");

  EXPECT_CALL(this->encoder_, encodeHeaders(HeaderMapEqualRef(expected_headers.get()), false));
  this->upstream_->setRequestEncoder(this->encoder_, false);

  Http::MockRequestEncoder another_encoder;
  auto another_upstream = std::make_unique<HttpUpstream>(this->callbacks_, *this->config_,
                                                         this->downstream_stream_info_, GetParam());
  EXPECT_CALL(another_encoder, getStream()).Times(AnyNumber());
  EXPECT_CALL(another_encoder, http1StreamEncoderOptions()).Times(AnyNumber());
  EXPECT_CALL(another_encoder, enableTcpTunneling()).Times(AnyNumber());
  if (GetParam() == Http::CodecType::HTTP1) {
    ON_CALL(another_encoder, http1StreamEncoderOptions())
        .WillByDefault(
            Return(Http::Http1StreamEncoderOptionsOptRef(this->stream_encoder_options_)));
  }
  EXPECT_CALL(another_encoder, encodeHeaders(HeaderMapEqualRef(expected_headers.get()), false));
  another_upstream->setRequestEncoder(another_encoder, false);
}

TEST_P(HttpUpstreamRequestEncoderTest, RequestEncoderHeadersWithDownstreamInfo) {
  auto* header = this->tcp_proxy_.mutable_tunneling_config()->add_headers_to_add();
  auto* hdr = header->mutable_header();
  hdr->set_key("header0");
  hdr->set_value("value0");

  header = this->tcp_proxy_.mutable_tunneling_config()->add_headers_to_add();
  hdr = header->mutable_header();
  hdr->set_key("downstream_local_port");
  hdr->set_value("%DOWNSTREAM_LOCAL_PORT%");
  header->set_append_action(envoy::config::core::v3::HeaderValueOption::APPEND_IF_EXISTS_OR_ADD);

  this->setupUpstream();
  std::unique_ptr<Http::RequestHeaderMapImpl> expected_headers;
  expected_headers = Http::createHeaderMap<Http::RequestHeaderMapImpl>({
      {Http::Headers::get().Method, "CONNECT"},
      {Http::Headers::get().Host, this->config_->host(this->downstream_stream_info_)},
  });

  expected_headers->setCopy(Http::LowerCaseString("header0"), "value0");
  expected_headers->addCopy(Http::LowerCaseString("downstream_local_port"), "80");
  auto ip_versions = TestEnvironment::getIpVersionsForTest();
  ASSERT_FALSE(ip_versions.empty());

  auto ip_port = Network::Utility::getAddressWithPort(
      *Network::Test::getCanonicalLoopbackAddress(ip_versions[0]), 80);
  Network::ConnectionInfoSetterImpl connection_info(ip_port, ip_port);
  EXPECT_CALL(this->downstream_stream_info_, downstreamAddressProvider)
      .WillRepeatedly(testing::ReturnRef(connection_info));
  EXPECT_CALL(this->encoder_, encodeHeaders(HeaderMapEqualRef(expected_headers.get()), false));
  this->upstream_->setRequestEncoder(this->encoder_, false);
}

TEST(TunnelingConfigHelperImplTest, FormatterExtensionRendersInHeader) {
  Envoy::Formatter::TestCommandFactory test_factory;
  Registry::InjectFactory<Envoy::Formatter::CommandParserFactory> register_factory(test_factory);

  NiceMock<Server::Configuration::MockFactoryContext> context;
  NiceMock<Stats::MockStore> store;
  Stats::MockScope& scope = store.mockScope();

  TcpProxy config;
  auto* tunneling = config.mutable_tunneling_config();
  tunneling->set_hostname("host.example.com:443");
  auto* formatter = tunneling->add_formatters();
  formatter->set_name("envoy.formatter.TestFormatter");
  std::ignore = formatter->mutable_typed_config()->PackFrom(Protobuf::StringValue());
  auto* header = tunneling->add_headers_to_add();
  header->mutable_header()->set_key("x-custom");
  header->mutable_header()->set_value("%COMMAND_EXTENSION()%");

  TunnelingConfigHelperImpl helper(scope, config, context);

  Http::TestRequestHeaderMapImpl headers;
  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  helper.headerEvaluator().evaluateHeaders(headers, {&headers, nullptr}, stream_info);
  EXPECT_EQ(headers.get_("x-custom"), "TestFormatter");
}

TEST_P(HttpUpstreamRequestEncoderTest,
       RequestEncoderHostnameWithDownstreamInfoRequestedServerName) {
  this->tcp_proxy_.mutable_tunneling_config()->set_hostname("%REQUESTED_SERVER_NAME%:443");
  this->setupUpstream();

  std::unique_ptr<Http::RequestHeaderMapImpl> expected_headers;
  expected_headers = Http::createHeaderMap<Http::RequestHeaderMapImpl>({
      {Http::Headers::get().Method, "CONNECT"},
      {Http::Headers::get().Host, "www.google.com:443"},
  });

  auto ip_versions = TestEnvironment::getIpVersionsForTest();
  ASSERT_FALSE(ip_versions.empty());

  auto ip_port = Network::Utility::getAddressWithPort(
      *Network::Test::getCanonicalLoopbackAddress(ip_versions[0]), 80);
  Network::ConnectionInfoSetterImpl connection_info(ip_port, ip_port);
  connection_info.setRequestedServerName("www.google.com");
  EXPECT_CALL(this->downstream_stream_info_, downstreamAddressProvider)
      .Times(2)
      .WillRepeatedly(testing::ReturnRef(connection_info));
  EXPECT_CALL(this->encoder_, encodeHeaders(HeaderMapEqualRef(expected_headers.get()), false));
  this->upstream_->setRequestEncoder(this->encoder_, false);
}

TEST_P(HttpUpstreamRequestEncoderTest, RequestEncoderHostnameWithDownstreamInfoDynamicMetadata) {
  this->tcp_proxy_.mutable_tunneling_config()->set_hostname(
      "%DYNAMIC_METADATA(tunnel:address)%:443");
  this->setupUpstream();

  std::unique_ptr<Http::RequestHeaderMapImpl> expected_headers;
  expected_headers = Http::createHeaderMap<Http::RequestHeaderMapImpl>({
      {Http::Headers::get().Method, "CONNECT"},
      {Http::Headers::get().Host, "www.google.com:443"},
  });

  auto ip_versions = TestEnvironment::getIpVersionsForTest();
  ASSERT_FALSE(ip_versions.empty());

  envoy::config::core::v3::Metadata metadata;
  this->populateMetadata(metadata, "tunnel", "address", "www.google.com");

  EXPECT_CALL(testing::Const(this->downstream_stream_info_), dynamicMetadata())
      .WillRepeatedly(testing::ReturnRef(metadata));
  EXPECT_CALL(this->encoder_, encodeHeaders(HeaderMapEqualRef(expected_headers.get()), false));
  this->upstream_->setRequestEncoder(this->encoder_, false);
}

class CombinedUpstreamTest : public testing::Test {
public:
  CombinedUpstreamTest() {
    EXPECT_CALL(encoder_, getStream()).Times(AnyNumber());
    EXPECT_CALL(encoder_, http1StreamEncoderOptions()).Times(AnyNumber());
    EXPECT_CALL(encoder_, enableTcpTunneling()).Times(AnyNumber());
    EXPECT_CALL(stream_encoder_options_, enableHalfClose()).Times(AnyNumber());
    tcp_proxy_.mutable_tunneling_config()->set_hostname("default.host.com:443");
  }

  std::shared_ptr<StreamInfo::InternalConnectionTunnelState> enableResponsePublication() {
    tcp_proxy_.mutable_tunneling_config()->set_propagate_response_headers(true);
    auto state = std::make_shared<StreamInfo::InternalConnectionTunnelState>();
    downstream_stream_info_.filterState()->setData(
        StreamInfo::InternalConnectionTunnelState::serverKey(), state,
        StreamInfo::FilterState::Connection);
    return state;
  }

  void setup() {
    tunnel_config_ = std::make_unique<TunnelingConfigHelperImpl>(scope_, tcp_proxy_, context_);
    conn_pool_ = std::make_unique<HttpConnPool>(nullptr, cluster_, &lb_context_, *tunnel_config_,
                                                callbacks_, decoder_callbacks_,
                                                Http::CodecType::HTTP2, downstream_stream_info_);
    upstream_ = std::make_unique<CombinedUpstream>(*conn_pool_, callbacks_, decoder_callbacks_,
                                                   *tunnel_config_, downstream_stream_info_);
    auto mock_conn_pool = std::make_unique<NiceMock<Router::MockGenericConnPool>>();
    std::unique_ptr<Router::GenericConnPool> generic_conn_pool = std::move(mock_conn_pool);
    config_ = std::make_shared<Config>(tcp_proxy_, factory_context_);
    filter_ =
        std::make_unique<Filter>(config_, factory_context_.serverFactoryContext().clusterManager());
    filter_->initializeReadFilterCallbacks(filter_callbacks_);
    auto mock_upst = std::make_unique<NiceMock<Router::MockUpstreamRequest>>(
        *upstream_, std::move(generic_conn_pool));
    mock_router_upstream_request_ = mock_upst.get();
    upstream_->setRouterUpstreamRequest(std::move(mock_upst));
    EXPECT_CALL(*mock_router_upstream_request_, acceptHeadersFromRouter(false));
    EXPECT_NO_THROW(tunnel_config_->serverFactoryContext());
    upstream_->newStream(*filter_);
  }

  void verifyDownstreamResponseStarted(const std::string& status, bool end_stream,
                                       bool expect_success) {
    setup();
    auto conn_pool_callbacks = std::make_unique<MockHttpConnPoolCallbacks>();
    auto* conn_pool_callbacks_raw = conn_pool_callbacks.get();
    upstream_->setConnPoolCallbacks(std::move(conn_pool_callbacks));
    if (expect_success) {
      EXPECT_CALL(*conn_pool_callbacks_raw, onSuccess(_));
      EXPECT_CALL(*conn_pool_callbacks_raw, onFailure()).Times(0);
    } else {
      EXPECT_CALL(*conn_pool_callbacks_raw, onFailure());
      EXPECT_CALL(*conn_pool_callbacks_raw, onSuccess(_)).Times(0);
    }
    Http::ResponseHeaderMapPtr headers{new Http::TestResponseHeaderMapImpl{{":status", status}}};
    upstream_->onUpstreamHeaders(std::stoul(status), std::move(headers),
                                 *mock_router_upstream_request_, end_stream);
    EXPECT_EQ(expect_success, upstream_->downstreamResponseStarted());
    if (!expect_success) {
      EXPECT_FALSE(upstream_->readDisable(true));
    }
  }

  void verifyReadDisableAfterValidResponse(bool guard_enabled) {
    class TestCombinedUpstream : public CombinedUpstream {
    public:
      using CombinedUpstream::CombinedUpstream;
      void onUpstreamHostSelected(Upstream::HostDescriptionConstSharedPtr, bool) override {}
    };

    class MockRouterGenericUpstream : public Router::GenericUpstream {
    public:
      MockRouterGenericUpstream() {
        ON_CALL(*this, bytesMeter()).WillByDefault(ReturnRef(bytes_meter_));
      }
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

    TestScopedRuntime scoped_runtime;
    scoped_runtime.mergeValues(
        {{"envoy.reloadable_features.upstream_filter_manager_watermark_propagation",
          guard_enabled ? "true" : "false"}});

    EXPECT_CALL(*decoder_callbacks_.cluster_info_, createFilterChain(_))
        .WillOnce([](Http::FilterChainFactoryCallbacks& callbacks) {
          callbacks.addStreamDecoderFilter(std::make_shared<Router::UpstreamCodecFilter>());
          return true;
        });

    tunnel_config_ = std::make_unique<TunnelingConfigHelperImpl>(scope_, tcp_proxy_, context_);
    conn_pool_ = std::make_unique<HttpConnPool>(nullptr, cluster_, &lb_context_, *tunnel_config_,
                                                callbacks_, decoder_callbacks_,
                                                Http::CodecType::HTTP2, downstream_stream_info_);
    upstream_ = std::make_unique<TestCombinedUpstream>(*conn_pool_, callbacks_, decoder_callbacks_,
                                                       *tunnel_config_, downstream_stream_info_);
    auto mock_conn_pool = std::make_unique<NiceMock<Router::MockGenericConnPool>>();
    auto* mock_conn_pool_raw = mock_conn_pool.get();
    config_ = std::make_shared<Config>(tcp_proxy_, factory_context_);
    filter_ =
        std::make_unique<Filter>(config_, factory_context_.serverFactoryContext().clusterManager());
    filter_->initializeReadFilterCallbacks(filter_callbacks_);
    auto real_upstream_request = std::make_unique<Router::UpstreamRequest>(
        *upstream_, std::move(mock_conn_pool), false, true, true);
    auto* upstream_request_raw = real_upstream_request.get();
    upstream_->setRouterUpstreamRequest(std::move(real_upstream_request));

    Router::GenericConnectionPoolCallbacks* pool_callbacks = nullptr;
    EXPECT_CALL(*mock_conn_pool_raw, newStream(_))
        .WillOnce([&](Router::GenericConnectionPoolCallbacks* cb) { pool_callbacks = cb; });
    upstream_->newStream(*filter_);
    ASSERT_NE(pool_callbacks, nullptr);

    auto mock_upstream = std::make_unique<NiceMock<MockRouterGenericUpstream>>();
    auto* mock_upstream_raw = mock_upstream.get();
    auto host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
    auto address = Network::Utility::parseInternetAddressAndPortNoThrow("1.2.3.4:5678");
    Network::ConnectionInfoSetterImpl connection_info(address, address);
    NiceMock<StreamInfo::MockStreamInfo> upstream_stream_info;
    pool_callbacks->onPoolReady(std::move(mock_upstream), host, connection_info,
                                upstream_stream_info, Http::Protocol::Http2);
    auto& bridge = pool_callbacks->upstreamToDownstream();

    // Pre-header readDisable is deferred until a valid response header arrives.
    EXPECT_CALL(*mock_upstream_raw, readDisable(_)).Times(0);
    EXPECT_TRUE(upstream_->readDisable(true));

    EXPECT_CALL(*mock_upstream_raw, readDisable(true));
    bridge.decodeHeaders(
        Http::ResponseHeaderMapPtr{new Http::TestResponseHeaderMapImpl{{":status", "200"}}}, false);
    EXPECT_TRUE(upstream_->downstreamResponseStarted());

    // Post-header readDisable(false/true/false) propagates immediately instead of staying deferred.
    EXPECT_CALL(*mock_upstream_raw, readDisable(false));
    EXPECT_TRUE(upstream_->readDisable(false));
    EXPECT_CALL(*mock_upstream_raw, readDisable(true));
    EXPECT_TRUE(upstream_->readDisable(true));
    EXPECT_CALL(*mock_upstream_raw, readDisable(false));
    EXPECT_TRUE(upstream_->readDisable(false));

    // Once the upstream resets, subsequent readDisable calls return false without touching it.
    upstream_->onUpstreamReset(Http::StreamResetReason::RemoteReset, "", *upstream_request_raw);
    EXPECT_CALL(*mock_upstream_raw, readDisable(_)).Times(0);
    EXPECT_FALSE(upstream_->readDisable(true));
    EXPECT_FALSE(upstream_->readDisable(false));
    upstream_.reset();
    conn_pool_.reset();
  }

  Router::MockUpstreamRequest* mock_router_upstream_request_{};
  NiceMock<Server::Configuration::MockFactoryContext> factory_context_;
  ConfigSharedPtr config_;
  NiceMock<Network::MockReadFilterCallbacks> filter_callbacks_;
  std::unique_ptr<Filter> filter_;

  NiceMock<StreamInfo::MockStreamInfo> downstream_stream_info_;
  Http::MockRequestEncoder encoder_;
  Http::MockHttp1StreamEncoderOptions stream_encoder_options_;
  NiceMock<Tcp::ConnectionPool::MockUpstreamCallbacks> callbacks_;
  TcpProxy tcp_proxy_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  NiceMock<Upstream::MockThreadLocalCluster> cluster_;
  NiceMock<Upstream::MockLoadBalancerContext> lb_context_;
  std::unique_ptr<HttpConnPool> conn_pool_;
  NiceMock<Stats::MockStore> store_;
  Stats::MockScope& scope_{store_.mockScope()};
  std::unique_ptr<TunnelingConfigHelper> tunnel_config_;
  std::unique_ptr<CombinedUpstream> upstream_;
  NiceMock<Server::Configuration::MockFactoryContext> context_;
};
TEST_F(CombinedUpstreamTest, RouterFilterInterface) {
  this->setup();
  EXPECT_EQ(this->upstream_->startUpstreamSecureTransport(), false);
  EXPECT_EQ(this->upstream_->getUpstreamConnectionSslInfo(), nullptr);
  auto mock_conn_pool = std::make_unique<NiceMock<Router::MockGenericConnPool>>();
  std::unique_ptr<Router::GenericConnPool> generic_conn_pool = std::move(mock_conn_pool);
  auto mock_upst = std::make_unique<NiceMock<Router::MockUpstreamRequest>>(
      *this->upstream_, std::move(generic_conn_pool));
  EXPECT_NO_THROW(this->upstream_->onUpstream1xxHeaders(nullptr, *mock_upst.get()));
  EXPECT_NO_THROW(this->upstream_->onUpstreamMetadata(nullptr));
  EXPECT_NO_THROW(this->upstream_->onPerTryTimeout(*mock_upst.get()));
  EXPECT_NO_THROW(this->upstream_->onPerTryIdleTimeout(*mock_upst.get()));
  EXPECT_NO_THROW(this->upstream_->onStreamMaxDurationReached(*mock_upst.get()));
  EXPECT_EQ(this->upstream_->dynamicMaxStreamDuration(), std::nullopt);
  EXPECT_EQ(this->upstream_->downstreamTrailers(), nullptr);
  EXPECT_EQ(this->upstream_->downstreamResponseStarted(), false);
  EXPECT_EQ(this->upstream_->downstreamEndStream(), false);
  EXPECT_EQ(this->upstream_->attemptCount(), 0);
  EXPECT_FALSE(this->upstream_->routeUpstreamLocalReplyThroughFilterChain());
}

TEST_F(CombinedUpstreamTest, WriteUpstream) {
  this->setup();
  EXPECT_CALL(*this->mock_router_upstream_request_,
              acceptDataFromRouter(BufferString("foo"), false /*end_stream*/));
  Buffer::OwnedImpl buffer1("foo");
  this->upstream_->encodeData(buffer1, false);

  EXPECT_CALL(*this->mock_router_upstream_request_,
              acceptDataFromRouter(BufferString("bar"), true /*end_stream*/));
  Buffer::OwnedImpl buffer2("bar");
  this->upstream_->encodeData(buffer2, true);

  // New upstream with no encoder.
  this->upstream_ = std::make_unique<CombinedUpstream>(*conn_pool_, callbacks_, decoder_callbacks_,
                                                       *tunnel_config_, downstream_stream_info_);
  this->upstream_->encodeData(buffer2, true);
}

TEST_F(CombinedUpstreamTest, CombinedUpstreamGeneratesRequestIdWhenEnabled) {
  envoy::extensions::filters::network::http_connection_manager::v3::RequestIDExtension reqid_ext;
  envoy::extensions::request_id::uuid::v3::UuidRequestIdConfig uuid_cfg;
  std::ignore = reqid_ext.mutable_typed_config()->PackFrom(uuid_cfg);
  *this->tcp_proxy_.mutable_tunneling_config()->mutable_request_id_extension() = reqid_ext;
  this->setup();
  auto* headers = this->upstream_->downstreamHeaders();
  ASSERT_NE(headers, nullptr);
  const auto* rid = headers->RequestId();
  EXPECT_NE(rid, nullptr);
  if (rid != nullptr) {
    EXPECT_FALSE(rid->value().empty());
  }
}

TEST_F(CombinedUpstreamTest, WriteDownstream) {
  this->setup();
  EXPECT_CALL(this->callbacks_, onUpstreamData(BufferString("foo"), false));
  Buffer::OwnedImpl buffer1("foo");
  this->upstream_->responseDecoder().decodeData(buffer1, false);

  EXPECT_CALL(this->callbacks_, onUpstreamData(BufferString("bar"), true));
  Buffer::OwnedImpl buffer2("bar");
  this->upstream_->responseDecoder().decodeData(buffer2, true);
}

TEST_F(CombinedUpstreamTest, InvalidUpgradeWithEarlyFin) {
  auto tunnel_state = enableResponsePublication();
  this->setup();
  EXPECT_CALL(this->callbacks_, onEvent(_));
  Http::ResponseHeaderMapPtr headers{new Http::TestResponseHeaderMapImpl{{":status", "200"}}};
  this->upstream_->responseDecoder().decodeHeaders(std::move(headers), true);
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(tunnel_state->getField(":status")));
  EXPECT_EQ(nullptr, tunnel_state->serializeAsProto());
}

TEST_F(CombinedUpstreamTest, InvalidUpgradeWithNon200) {
  auto tunnel_state = enableResponsePublication();
  this->setup();
  EXPECT_CALL(this->callbacks_, onEvent(_));
  Http::ResponseHeaderMapPtr headers{new Http::TestResponseHeaderMapImpl{{":status", "301"}}};
  this->upstream_->responseDecoder().decodeHeaders(std::move(headers), false);
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(tunnel_state->getField(":status")));
  EXPECT_EQ(nullptr, tunnel_state->serializeAsProto());
}

TEST_F(CombinedUpstreamTest, PublishesEstablishedTunnelHeaders) {
  auto tunnel_state = enableResponsePublication();
  setup();
  Http::ResponseHeaderMapPtr headers{
      new Http::TestResponseHeaderMapImpl{{":status", "200"}, {"x-destination-ip", "192.0.2.1"}}};
  upstream_->responseDecoder().decodeHeaders(std::move(headers), false);
  // Readers reach the headers through the shared tunnel state, which holds the same header map as
  // the existing propagate_response_headers object.
  EXPECT_TRUE(tunnel_state->hasFieldSupport());
  const absl::string_view ip =
      absl::get<absl::string_view>(tunnel_state->getField("X-Destination-IP"));
  EXPECT_EQ("192.0.2.1", ip);
  EXPECT_NE(nullptr, tunnel_state->serializeAsProto());
  const auto* response =
      downstream_stream_info_.filterState()->getDataReadOnly<TunnelResponseHeaders>(
          TunnelResponseHeaders::key());
  ASSERT_NE(nullptr, response);
  const auto values = response->value().get(Http::LowerCaseString("x-destination-ip"));
  ASSERT_EQ(1, values.size());
  EXPECT_EQ(ip.data(), values[0]->value().getStringView().data());
}

TEST_F(CombinedUpstreamTest, ReadDisable) {
  this->setup();
  EXPECT_TRUE(this->upstream_->readDisable(true));

  EXPECT_TRUE(this->upstream_->readDisable(false));

  // New upstream with no encoder.
  this->upstream_ = std::make_unique<CombinedUpstream>(*conn_pool_, callbacks_, decoder_callbacks_,
                                                       *tunnel_config_, downstream_stream_info_);
  EXPECT_FALSE(this->upstream_->readDisable(true));
}

TEST_F(CombinedUpstreamTest, AddBytesSentCallbackForCoverage) {
  this->setup();
  this->upstream_->addBytesSentCallback([&](uint64_t) { return true; });
}

TEST_F(CombinedUpstreamTest, DownstreamDisconnect) {
  this->setup();
  EXPECT_CALL(this->callbacks_, onEvent(_)).Times(0);
  EXPECT_TRUE(this->upstream_->onDownstreamEvent(Network::ConnectionEvent::LocalClose) == nullptr);
}

// A connect failure from the pool reaches the TCP proxy as a remote close, which sets the upstream
// connection failure response flag while connecting.
TEST_F(CombinedUpstreamTest, PoolConnectFailureRaisesRemoteClose) {
  this->setup();
  auto host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  EXPECT_CALL(this->callbacks_, onEvent(Network::ConnectionEvent::RemoteClose));
  this->mock_router_upstream_request_->onPoolFailure(
      ConnectionPool::PoolFailureReason::LocalConnectionFailure, "connect failure", host);
}

// A connect timeout carries the host, so it reaches the TCP proxy as a remote close, although the
// router resets it with the same reason as a pending timeout.
TEST_F(CombinedUpstreamTest, PoolConnectTimeoutRaisesRemoteClose) {
  this->setup();
  auto host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  EXPECT_CALL(this->callbacks_, onEvent(Network::ConnectionEvent::RemoteClose));
  this->mock_router_upstream_request_->onPoolFailure(ConnectionPool::PoolFailureReason::Timeout,
                                                     "connect timeout", host);
}

// A pool overflow reports no host, and it reaches the TCP proxy as a remote close.
TEST_F(CombinedUpstreamTest, PoolOverflowWithoutHostRaisesRemoteClose) {
  this->setup();
  EXPECT_CALL(this->callbacks_, onEvent(Network::ConnectionEvent::RemoteClose));
  this->mock_router_upstream_request_->onPoolFailure(ConnectionPool::PoolFailureReason::Overflow,
                                                     "", nullptr);
}

// A request whose wait in the pool's queue timed out took no host, so it reaches the TCP proxy as a
// local close, as in the classic mode, and no host is charged for it.
TEST_F(CombinedUpstreamTest, PoolPendingTimeoutRaisesLocalClose) {
  this->setup();
  auto host = std::make_shared<NiceMock<Upstream::MockHostDescription>>();
  EXPECT_CALL(this->callbacks_, onEvent(Network::ConnectionEvent::LocalClose));
  this->mock_router_upstream_request_->onPoolFailure(
      ConnectionPool::PoolFailureReason::PendingTimeout, "pending request timeout", host);
}

TEST_F(CombinedUpstreamTest, OnSuccessCalledOnValidResponse) {
  this->setup();
  auto conn_pool_callbacks = std::make_unique<MockHttpConnPoolCallbacks>();
  auto conn_pool_callbacks_raw = conn_pool_callbacks.get();
  this->upstream_->setConnPoolCallbacks(std::move(conn_pool_callbacks));
  EXPECT_CALL(*conn_pool_callbacks_raw, onFailure()).Times(0);
  EXPECT_CALL(*conn_pool_callbacks_raw, onSuccess(_));
  Http::ResponseHeaderMapPtr headers{new Http::TestResponseHeaderMapImpl{{":status", "200"}}};
  this->upstream_->responseDecoder().decodeHeaders(std::move(headers), false);
}

TEST_F(CombinedUpstreamTest, OnFailureCalledOnInvalidResponse) {
  this->setup();
  auto conn_pool_callbacks = std::make_unique<MockHttpConnPoolCallbacks>();
  auto conn_pool_callbacks_raw = conn_pool_callbacks.get();
  this->upstream_->setConnPoolCallbacks(std::move(conn_pool_callbacks));
  EXPECT_CALL(*conn_pool_callbacks_raw, onFailure());
  EXPECT_CALL(*conn_pool_callbacks_raw, onSuccess(_)).Times(0);
  Http::ResponseHeaderMapPtr headers{new Http::TestResponseHeaderMapImpl{{":status", "404"}}};
  this->upstream_->responseDecoder().decodeHeaders(std::move(headers), false);
}

TEST_F(CombinedUpstreamTest, TunnelResponseStatusCapturedOnInvalidResponse) {
  this->setup();
  auto conn_pool_callbacks = std::make_unique<MockHttpConnPoolCallbacks>();
  auto conn_pool_callbacks_raw = conn_pool_callbacks.get();
  this->upstream_->setConnPoolCallbacks(std::move(conn_pool_callbacks));
  auto mock_upstream_info = std::make_shared<NiceMock<StreamInfo::MockUpstreamInfo>>();
  ON_CALL(this->downstream_stream_info_, upstreamInfo()).WillByDefault(Return(mock_upstream_info));
  EXPECT_CALL(*mock_upstream_info,
              setUpstreamTransportFailureReason(absl::string_view("tunnel_response:403")));
  EXPECT_CALL(*conn_pool_callbacks_raw, onFailure());
  EXPECT_CALL(*conn_pool_callbacks_raw, onSuccess(_)).Times(0);
  Http::ResponseHeaderMapPtr headers{new Http::TestResponseHeaderMapImpl{{":status", "403"}}};
  this->upstream_->responseDecoder().decodeHeaders(std::move(headers), false);
  EXPECT_EQ(this->upstream_->tunnelResponseStatus(), 403);
}

TEST_F(CombinedUpstreamTest, TunnelResponseStatusNotSetOnValidResponse) {
  this->setup();
  auto conn_pool_callbacks = std::make_unique<MockHttpConnPoolCallbacks>();
  auto conn_pool_callbacks_raw = conn_pool_callbacks.get();
  this->upstream_->setConnPoolCallbacks(std::move(conn_pool_callbacks));
  EXPECT_CALL(*conn_pool_callbacks_raw, onSuccess(_));
  Http::ResponseHeaderMapPtr headers{new Http::TestResponseHeaderMapImpl{{":status", "200"}}};
  this->upstream_->responseDecoder().decodeHeaders(std::move(headers), false);
  EXPECT_EQ(this->upstream_->tunnelResponseStatus(), 0);
}

TEST_F(CombinedUpstreamTest, DumpsResponseDecoderWithoutAllocatingMemory) {
  std::array<char, 256> buffer;
  OutputBufferStream ostream{buffer.data(), buffer.size()};
  this->setup();

  Memory::TestUtil::MemoryTest memory_test;
  this->upstream_->responseDecoder().dumpState(ostream, 1);
  EXPECT_EQ(memory_test.consumedBytes(), 0);
  EXPECT_THAT(ostream.contents(), EndsWith("has not implemented dumpState\n"));
}
TEST_F(CombinedUpstreamTest, UpstreamTrailersMarksDoneReading) {
  this->setup();
  this->upstream_->doneWriting();
  Http::ResponseTrailerMapPtr trailers{new Http::TestResponseTrailerMapImpl{{"key", "value"}}};
  this->upstream_->responseDecoder().decodeTrailers(std::move(trailers));
}

// TCP tunneling opts out of routing upstream HTTP filter local replies through the upstream filter
// chain. The local reply goes to the decoder filter callbacks of the TCP proxy filter and does not
// reach CombinedUpstream as a tunnel response.
TEST_F(CombinedUpstreamTest, UpstreamFilterLocalReplyGoesToDecoderFilterCallbacks) {
  class HostRejectingFilter : public Http::StreamDecoderFilter, public Http::UpstreamCallbacks {
  public:
    // Http::StreamDecoderFilter
    void onDestroy() override {}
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
      callbacks_->upstreamCallbacks()->addUpstreamCallbacks(*this);
    }

    // Http::UpstreamCallbacks
    void onHostSelected(const Upstream::HostDescriptionConstSharedPtr&) override {
      callbacks_->sendLocalReply(Http::Code::Forbidden, "rejected", nullptr, std::nullopt,
                                 "host_rejected");
    }
    void onUpstreamConnectionEstablished() override {}

    Http::StreamDecoderFilterCallbacks* callbacks_{};
  };

  auto rejecting_filter = std::make_shared<HostRejectingFilter>();
  EXPECT_CALL(*decoder_callbacks_.cluster_info_, createFilterChain(_))
      .WillOnce([rejecting_filter](Http::FilterChainFactoryCallbacks& callbacks) {
        callbacks.setFilterConfigName("rejecting_filter");
        callbacks.addStreamDecoderFilter(rejecting_filter);
        return false;
      });

  tunnel_config_ = std::make_unique<TunnelingConfigHelperImpl>(scope_, tcp_proxy_, context_);
  conn_pool_ = std::make_unique<HttpConnPool>(nullptr, cluster_, &lb_context_, *tunnel_config_,
                                              callbacks_, decoder_callbacks_,
                                              Http::CodecType::HTTP2, downstream_stream_info_);
  upstream_ = std::make_unique<CombinedUpstream>(*conn_pool_, callbacks_, decoder_callbacks_,
                                                 *tunnel_config_, downstream_stream_info_);
  auto mock_conn_pool = std::make_unique<NiceMock<Router::MockGenericConnPool>>();
  auto* mock_conn_pool_raw = mock_conn_pool.get();
  config_ = std::make_shared<Config>(tcp_proxy_, factory_context_);
  filter_ =
      std::make_unique<Filter>(config_, factory_context_.serverFactoryContext().clusterManager());
  filter_->initializeReadFilterCallbacks(filter_callbacks_);
  upstream_->setRouterUpstreamRequest(std::make_unique<Router::UpstreamRequest>(
      *upstream_, std::move(mock_conn_pool), false, true, true));

  EXPECT_CALL(*mock_conn_pool_raw, newStream(_)).Times(0);
  EXPECT_CALL(decoder_callbacks_,
              sendLocalReply(Http::Code::Forbidden, _, _, _, testing::Eq("host_rejected")))
      .WillOnce([] {});
  EXPECT_CALL(callbacks_, onEvent(_)).Times(0);
  EXPECT_CALL(callbacks_, onUpstreamData(_, _)).Times(0);
  upstream_->newStream(*filter_);
}

TEST_F(CombinedUpstreamTest, DownstreamResponseNotStartedOnInvalidResponse) {
  verifyDownstreamResponseStarted("404", false, false);
}

TEST_F(CombinedUpstreamTest, DownstreamResponseNotStartedOnEarlyEndStream) {
  verifyDownstreamResponseStarted("200", true, false);
}

TEST_F(CombinedUpstreamTest, DownstreamResponseStartedOnValidResponse) {
  verifyDownstreamResponseStarted("200", false, true);
}

TEST_F(CombinedUpstreamTest, ReadDisableForwardedAfterValidResponseGuardEnabled) {
  verifyReadDisableAfterValidResponse(true);
}

TEST_F(CombinedUpstreamTest, ReadDisableForwardedAfterValidResponseGuardDisabled) {
  verifyReadDisableAfterValidResponse(false);
}

} // namespace
} // namespace TcpProxy
} // namespace Envoy
