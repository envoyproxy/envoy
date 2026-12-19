// Benchmarks the router's per-attempt work in UpstreamRequest: building the upstream request and
// its upstream HTTP filter chain, sending the request headers once the pool is ready, receiving a
// header-only response through the upstream codec filter, and destroying the request.
//
// The dispatcher and the downstream stream info are the production implementations, on the
// simulated time system the mocks need. The router filter callbacks, the host and the connection
// pool override the methods this path calls, while the cluster info, its stats store, the route,
// the outlier monitor and the watermark registration remain gmock, about 17 calls per iteration,
// so the absolute saving is the measure and a relative change understates it.

#include <memory>
#include <optional>

#include "envoy/http/protocol.h"

#include "source/common/event/libevent.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/status.h"
#include "source/common/network/utility.h"
#include "source/common/router/upstream_codec_filter.h"
#include "source/common/router/upstream_request.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/common/tracing/null_span_impl.h"

#include "test/common/http/common.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/router/mocks.h"
#include "test/mocks/router/router_filter_interface.h"
#include "test/mocks/upstream/host.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/utility.h"

#include "benchmark/benchmark.h"

using testing::NiceMock;

namespace Envoy {
namespace Router {
namespace {

// A connection pool that keeps the request's pool callbacks for the benchmark to complete.
class BenchConnPool : public GenericConnPool {
public:
  BenchConnPool(Upstream::HostDescriptionConstSharedPtr host,
                GenericConnectionPoolCallbacks*& callbacks)
      : host_(std::move(host)), callbacks_(callbacks) {}

  // An HTTP pool asks the response decoder for a handle for each stream, as HttpAttachContext does.
  void newStream(GenericConnectionPoolCallbacks* callbacks) override {
    callbacks_ = callbacks;
    decoder_handle_ = callbacks->upstreamToDownstream().createResponseDecoderHandle();
  }
  bool cancelAnyPendingStream() override { return false; }
  Upstream::HostDescriptionConstSharedPtr host() const override { return host_; }
  bool valid() const override { return true; }

private:
  const Upstream::HostDescriptionConstSharedPtr host_;
  GenericConnectionPoolCallbacks*& callbacks_;
  Http::ResponseDecoderHandlePtr decoder_handle_;
};

// An upstream that accepts every encode.
class BenchUpstream : public GenericUpstream {
public:
  void encodeData(Buffer::Instance&, bool) override {}
  void encodeMetadata(const Http::MetadataMapVector&) override {}
  Http::Status encodeHeaders(const Http::RequestHeaderMap&, bool) override {
    return Http::okStatus();
  }
  void encodeTrailers(const Http::RequestTrailerMap&) override {}
  void enableTcpTunneling() override {}
  void readDisable(bool) override {}
  void resetStream() override {}
  void setAccount(Buffer::BufferMemoryAccountSharedPtr) override {}
  const StreamInfo::BytesMeterSharedPtr& bytesMeter() override { return bytes_meter_; }

private:
  StreamInfo::BytesMeterSharedPtr bytes_meter_{std::make_shared<StreamInfo::BytesMeter>()};
};

// A host whose cluster and outlier detector are returned without gmock.
class BenchHost : public NiceMock<Upstream::MockHostDescription> {
public:
  const Upstream::ClusterInfo& cluster() const override { return cluster_; }
  Upstream::Outlier::DetectorHostMonitor& outlierDetector() const override {
    return bench_outlier_detector_;
  }

private:
  mutable NiceMock<Upstream::Outlier::MockDetectorHostMonitor> bench_outlier_detector_;
};

// The router's decoder filter callbacks, with a real dispatcher and downstream stream info.
class BenchDecoderFilterCallbacks : public NiceMock<Http::MockStreamDecoderFilterCallbacks> {
public:
  BenchDecoderFilterCallbacks(Event::Dispatcher& dispatcher, StreamInfo::StreamInfo& stream_info)
      : bench_dispatcher_(dispatcher), bench_stream_info_(stream_info) {}

  Event::Dispatcher& dispatcher() override { return bench_dispatcher_; }
  StreamInfo::StreamInfo& streamInfo() override { return bench_stream_info_; }
  OptRef<const Network::Connection> connection() override { return {}; }
  uint64_t streamId() const override { return 1; }
  Buffer::BufferMemoryAccountSharedPtr account() const override { return nullptr; }
  uint64_t bufferLimit() override { return 0; }
  Router::RouteConstSharedPtr routeSharedPtr() override { return route_; }
  OptRef<const Router::Route> route() override { return *route_; }
  Tracing::Span& activeSpan() override { return Tracing::NullSpan::instance(); }
  OptRef<const Tracing::Config> tracingConfig() const override { return {}; }
  const ScopeTrackedObject& scope() override { return scope_; }

private:
  Event::Dispatcher& bench_dispatcher_;
  StreamInfo::StreamInfo& bench_stream_info_;
};

// The router filter, as the upstream request sees it.
class BenchRouterFilter : public NiceMock<MockRouterFilterInterface> {
public:
  BenchRouterFilter(Event::Dispatcher& dispatcher, StreamInfo::StreamInfo& stream_info)
      : bench_callbacks_(dispatcher, stream_info) {
    HttpTestUtility::addDefaultHeaders(headers_);
  }

  Http::StreamDecoderFilterCallbacks* callbacks() override { return &bench_callbacks_; }
  Upstream::ClusterInfoConstSharedPtr cluster() override { return cluster_info_; }
  FilterConfig& config() override { return *config_; }
  TimeoutData timeout() override { return {}; }
  std::optional<std::chrono::milliseconds> dynamicMaxStreamDuration() const override {
    return std::nullopt;
  }
  Http::RequestHeaderMap* downstreamHeaders() override { return &headers_; }
  Http::RequestTrailerMap* downstreamTrailers() override { return nullptr; }
  bool downstreamResponseStarted() const override { return false; }
  bool downstreamEndStream() const override { return true; }
  uint32_t attemptCount() const override { return 1; }
  bool routeUpstreamLocalReplyThroughFilterChain() const override { return true; }
  void onUpstreamHostSelected(Upstream::HostDescriptionConstSharedPtr, bool) override {}
  void onUpstreamHeaders(uint64_t, Http::ResponseHeaderMapPtr&& headers, UpstreamRequest&,
                         bool) override {
    headers.reset();
  }

private:
  BenchDecoderFilterCallbacks bench_callbacks_;
  Http::TestRequestHeaderMapImpl headers_;
};

void bmUpstreamRequestLifecycle(benchmark::State& state) {
  // The benchmark main does not set up libevent, which a dispatcher needs.
  if (!Event::Libevent::Global::initialized()) {
    Event::Libevent::Global::initialize();
  }
  Event::SimulatedTimeSystem time_system;
  Api::ApiPtr api = Api::createApiForTest(time_system);
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("bench");
  StreamInfo::StreamInfoImpl downstream_stream_info(dispatcher->timeSource(), nullptr,
                                                    StreamInfo::FilterState::LifeSpan::Connection);
  BenchRouterFilter router_filter(*dispatcher, downstream_stream_info);
  auto host = std::make_shared<BenchHost>();
  NiceMock<Network::MockConnectionInfoProvider> address_provider;
  Network::Address::InstanceConstSharedPtr address =
      Network::Utility::parseInternetAddressAndPortNoThrow("10.0.0.1:443");
  ON_CALL(address_provider, localAddress()).WillByDefault(testing::ReturnRef(address));
  ON_CALL(address_provider, remoteAddress()).WillByDefault(testing::ReturnRef(address));
  StreamInfo::StreamInfoImpl connection_stream_info(dispatcher->timeSource(), nullptr,
                                                    StreamInfo::FilterState::LifeSpan::Connection);
  connection_stream_info.setUpstreamInfo(std::make_shared<StreamInfo::UpstreamInfoImpl>());

  for (auto _ : state) { // NOLINT: Silences warning about dead store
    GenericConnectionPoolCallbacks* pool_callbacks = nullptr;
    auto upstream_request = std::make_unique<UpstreamRequest>(
        router_filter, std::make_unique<BenchConnPool>(host, pool_callbacks), false, false, false);
    upstream_request->acceptHeadersFromRouter(true);
    pool_callbacks->onPoolReady(std::make_unique<BenchUpstream>(), host, address_provider,
                                connection_stream_info, Http::Protocol::Http11);
    Http::ResponseHeaderMapPtr response_headers = Http::ResponseHeaderMapImpl::create();
    response_headers->setStatus(200);
    pool_callbacks->upstreamToDownstream().decodeHeaders(std::move(response_headers), true);
    upstream_request.reset();
    dispatcher->clearDeferredDeleteList();
  }
}
BENCHMARK(bmUpstreamRequestLifecycle);

} // namespace
} // namespace Router
} // namespace Envoy
