#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "envoy/config/core/v3/base.pb.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/http/async_client_impl.h"
#include "source/common/http/context_impl.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/router/context_impl.h"
#include "source/common/router/router.h"
#include "source/common/stream_info/stream_info_impl.h"

#include "test/common/coroutine/manual_executor.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/router/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stats/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/simulated_time_system.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Coroutine {
namespace Http {

// Fixtures and helpers shared by the tests of `http_client.h` and `http_client_utility.h`.

inline Envoy::Http::RequestHeaderMapPtr makeRequestHeaders(absl::string_view path = "/test") {
  auto headers = Envoy::Http::RequestHeaderMapImpl::create();
  headers->setMethod("POST");
  headers->setPath(path);
  headers->setHost("example.com");
  headers->setScheme("http");
  return headers;
}

inline Envoy::Http::ResponseHeaderMapPtr makeResponseHeaders(absl::string_view status = "200") {
  auto headers = Envoy::Http::ResponseHeaderMapImpl::create();
  headers->setStatus(status);
  return headers;
}

inline Buffer::InstancePtr makeBuffer(absl::string_view data) {
  return std::make_unique<Buffer::OwnedImpl>(data);
}

// Bundles a MockAsyncClientStream with a real StreamInfoImpl and captured callbacks so tests can
// drive callbacks and simulate deferredDelete at any exact point.
struct MockStreamHolder {
  explicit MockStreamHolder(Event::SimulatedTimeSystem& time_system)
      : stream_info(Envoy::Http::Protocol::Http2, time_system, nullptr,
                    StreamInfo::FilterState::LifeSpan::FilterChain),
        stream(std::make_unique<testing::StrictMock<Envoy::Http::MockAsyncClientStream>>()) {
    ON_CALL(*stream, streamInfo()).WillByDefault(testing::ReturnRef(stream_info));
    ON_CALL(std::as_const(*stream), streamInfo()).WillByDefault(testing::ReturnRef(stream_info));
  }

  StreamInfo::StreamInfoImpl stream_info;
  std::unique_ptr<testing::StrictMock<Envoy::Http::MockAsyncClientStream>> stream;
  Envoy::Http::AsyncClient::StreamCallbacks* callbacks{nullptr};
  Envoy::Http::SidestreamWatermarkCallbacks* watermark_callbacks{nullptr};
  uint32_t high_watermark_count{0};

  void aboveHighWatermark() {
    ASSERT_NE(watermark_callbacks, nullptr);
    ++high_watermark_count;
    watermark_callbacks->onSidestreamAboveHighWatermark();
  }

  void belowLowWatermark() {
    ASSERT_NE(watermark_callbacks, nullptr);
    ASSERT_GT(high_watermark_count, 0U);
    --high_watermark_count;
    watermark_callbacks->onSidestreamBelowLowWatermark();
  }

  // Matches `UpstreamRequest::cleanUp()` draining outstanding high-watermark calls before
  // delivering `onReset()` or final response frames.
  void drainWatermarks() {
    while (high_watermark_count > 0) {
      belowLowWatermark();
    }
  }

  void deliverHeaders(absl::string_view status, bool end_stream) {
    ASSERT_NE(callbacks, nullptr);
    if (end_stream) {
      drainWatermarks();
    }
    callbacks->onHeaders(makeResponseHeaders(status), end_stream);
  }

  void deliverData(absl::string_view data, bool end_stream) {
    ASSERT_NE(callbacks, nullptr);
    if (end_stream) {
      drainWatermarks();
    }
    Buffer::OwnedImpl buf(data);
    callbacks->onData(buf, end_stream);
  }

  void deliverTrailers(absl::string_view key, absl::string_view value) {
    ASSERT_NE(callbacks, nullptr);
    drainWatermarks();
    auto trailers = Envoy::Http::ResponseTrailerMapImpl::create();
    trailers->addCopy(Envoy::Http::LowerCaseString(key), value);
    callbacks->onTrailers(std::move(trailers));
  }

  void deliverComplete() {
    ASSERT_NE(callbacks, nullptr);
    callbacks->onComplete();
  }

  void deliverReset() {
    ASSERT_NE(callbacks, nullptr);
    drainWatermarks();
    callbacks->onReset();
  }

  void destroyStream() {
    stream.reset();
    callbacks = nullptr;
    watermark_callbacks = nullptr;
  }
};

// Drives the coroutine API against a `MockAsyncClient`.
class HttpClientCoroutineTest : public testing::Test {
public:
  HttpClientCoroutineTest() : executor_(std::make_shared<ManualExecutor>()) {
    EXPECT_CALL(async_client_, dispatcher()).Times(testing::AnyNumber());
  }

  std::unique_ptr<MockStreamHolder> expectStartStream(bool allow_stream_info = true) {
    auto holder = std::make_unique<MockStreamHolder>(time_system_);
    MockStreamHolder* raw = holder.get();
    EXPECT_CALL(async_client_, start(testing::_, testing::_))
        .WillOnce(testing::Invoke([raw](Envoy::Http::AsyncClient::StreamCallbacks& cb,
                                        const Envoy::Http::AsyncClient::StreamOptions&) {
          raw->callbacks = &cb;
          return raw->stream.get();
        }))
        .RetiresOnSaturation();
    EXPECT_CALL(*raw->stream, setWatermarkCallbacks(testing::_))
        .WillOnce(testing::Invoke([raw](Envoy::Http::SidestreamWatermarkCallbacks& cb) {
          raw->watermark_callbacks = &cb;
        }));
    if (allow_stream_info) {
      EXPECT_CALL(*raw->stream, streamInfo()).Times(testing::AnyNumber());
      EXPECT_CALL(std::as_const(*raw->stream), streamInfo()).Times(testing::AnyNumber());
    }
    return holder;
  }

  void expectResetOnStream(MockStreamHolder& holder) {
    EXPECT_CALL(*holder.stream, reset()).WillOnce(testing::Invoke([&holder]() {
      holder.deliverReset();
    }));
  }

  Event::SimulatedTimeSystem time_system_;
  std::shared_ptr<ManualExecutor> executor_;
  testing::StrictMock<Envoy::Http::MockAsyncClient> async_client_;
};

// Drives the coroutine API against a real `Envoy::Http::AsyncClientImpl` and router.
class HttpClientAsyncClientImplTest : public testing::Test {
public:
  HttpClientAsyncClientImplTest()
      : executor_(std::make_shared<ManualExecutor>()), http_context_(stats_store_.symbolTable()),
        router_context_(stats_store_.symbolTable()),
        router_config_(std::make_shared<Router::FilterConfig>(
            factory_context_, *stats_store_.rootScope(), http_context_.asyncClientStatPrefix(),
            *stats_store_.rootScope(), cm_, factory_context_.runtime(),
            factory_context_.api().randomGenerator(),
            Router::ShadowWriterPtr{new testing::NiceMock<Router::MockShadowWriter>()}, true, false,
            false, false, false, false, false, Protobuf::RepeatedPtrField<std::string>{},
            dispatcher_.timeSource(), http_context_, router_context_)),
        client_(std::make_unique<Envoy::Http::AsyncClientImpl>(
            cm_.thread_local_cluster_.cluster_.info_, dispatcher_, router_config_)) {
    ON_CALL(*cm_.thread_local_cluster_.conn_pool_.host_, locality())
        .WillByDefault(testing::ReturnRef(envoy::config::core::v3::Locality().default_instance()));
    cm_.initializeThreadLocalClusters({"fake_cluster"});
    ON_CALL(cm_.thread_local_cluster_, chooseHost(testing::_)).WillByDefault([this] {
      return Upstream::HostSelectionResponse{cm_.thread_local_cluster_.lb_.host_};
    });
  }

  ~HttpClientAsyncClientImplTest() override {
    client_.reset();
    dispatcher_.clearDeferredDeleteList();
  }

  void expectPoolReady() {
    EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(testing::_, testing::_, testing::_))
        .WillOnce([this](Envoy::Http::ResponseDecoder& decoder,
                         Envoy::Http::ConnectionPool::Callbacks& callbacks,
                         const Envoy::Http::ConnectionPool::Instance::StreamOptions&)
                      -> Envoy::Http::ConnectionPool::Cancellable* {
          response_decoder_ = &decoder;
          callbacks.onPoolReady(stream_encoder_, cm_.thread_local_cluster_.conn_pool_.host_,
                                upstream_stream_info_, {});
          return nullptr;
        });
  }

  Envoy::Http::MockStream& upstreamStream() {
    return dynamic_cast<Envoy::Http::MockStream&>(stream_encoder_.getStream());
  }

  std::shared_ptr<ManualExecutor> executor_;
  Stats::MockIsolatedStatsStore stats_store_;
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> factory_context_;
  testing::NiceMock<Upstream::MockClusterManager>& cm_{factory_context_.cluster_manager_};
  testing::NiceMock<Event::MockDispatcher>& dispatcher_{factory_context_.dispatcher_};
  testing::NiceMock<Envoy::Http::MockRequestEncoder> stream_encoder_;
  testing::NiceMock<StreamInfo::MockStreamInfo> upstream_stream_info_;
  Envoy::Http::ResponseDecoder* response_decoder_{nullptr};
  Envoy::Http::ContextImpl http_context_;
  Router::ContextImpl router_context_;
  Router::FilterConfigSharedPtr router_config_;
  std::unique_ptr<Envoy::Http::AsyncClientImpl> client_;
};

} // namespace Http
} // namespace Coroutine
} // namespace Envoy
