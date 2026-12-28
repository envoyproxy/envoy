#include <algorithm>
#include <atomic>
#include <cassert>
#include <cctype>
#include <format>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "source/extensions/dynamic_modules/sdk/cpp/sdk.h"

namespace Envoy {
namespace DynamicModules {

// Helper assertions
void assertEq(const std::string& a, const std::string& b, const std::string& msg) {
  if (a != b) {
    // In a real environment, we might want to log or throw, but here we just assert/abort if
    // possible. Since this is loaded as a shared object, specific test frameworks might catch
    // signals.
    assert(a == b);
  }
}

void assertEq(size_t a, size_t b, const std::string& msg) { assert(a == b); }

void assertTrue(bool cond, const std::string& msg) { assert(cond); }

// -----------------------------------------------------------------------------
// ConfigScheduler
// -----------------------------------------------------------------------------

class ConfigSchedulerFilter : public HttpFilter {
public:
  ConfigSchedulerFilter(std::shared_ptr<std::atomic<bool>> shared_status)
      : shared_status_(shared_status) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    if (shared_status_->load()) {
      headers.set("x-test-status", "true");
    } else {
      headers.set("x-test-status", "false");
    }
    return HeadersStatus::Continue;
  }

  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }

  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }

  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    return HeadersStatus::Continue;
  }

  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }

  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }

  void onStreamComplete() override {}
  void onDestroy() override {}

private:
  std::shared_ptr<std::atomic<bool>> shared_status_;
};

class ConfigSchedulerFilterFactory : public HttpFilterFactory {
public:
  ConfigSchedulerFilterFactory(std::shared_ptr<std::atomic<bool>> shared_status)
      : shared_status_(shared_status) {}

  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<ConfigSchedulerFilter>(shared_status_);
  }

private:
  std::shared_ptr<std::atomic<bool>> shared_status_;
};

class ConfigSchedulerConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    auto shared_status = std::make_shared<std::atomic<bool>>(false);

    // Simulate async config update.
    handle.getScheduler()->schedule([shared_status]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(100)); // NO_CHECK_FORMAT(real_time)
      shared_status->store(true);
    });

    return std::make_unique<ConfigSchedulerFilterFactory>(shared_status);
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(ConfigSchedulerConfigFactory, "http_config_scheduler");

// -----------------------------------------------------------------------------
// Passthrough
// -----------------------------------------------------------------------------

class PassthroughFilter : public HttpFilter {
public:
  PassthroughFilter(HttpFilterHandle& handle) : handle_(handle) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    DYM_LOG(handle_, LogLevel::Trace, "on_request_headers called");
    DYM_LOG(handle_, LogLevel::Debug, "on_request_headers called");
    DYM_LOG(handle_, LogLevel::Info, "on_request_headers called");
    DYM_LOG(handle_, LogLevel::Warn, "on_request_headers called");
    DYM_LOG(handle_, LogLevel::Error, "on_request_headers called");
    DYM_LOG(handle_, LogLevel::Critical, "on_request_headers called");
    return HeadersStatus::Continue;
  }

  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }

  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }

  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    return HeadersStatus::Continue;
  }

  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }

  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }

  void onStreamComplete() override {}
  void onDestroy() override {}

private:
  HttpFilterHandle& handle_;
};

class PassthroughFilterFactory : public HttpFilterFactory {
public:
  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    DYM_LOG(handle, LogLevel::Trace, "new_http_filter called");
    DYM_LOG(handle, LogLevel::Debug, "new_http_filter called");
    DYM_LOG(handle, LogLevel::Info, "new_http_filter called");
    DYM_LOG(handle, LogLevel::Warn, "new_http_filter called");
    DYM_LOG(handle, LogLevel::Error, "new_http_filter called");
    DYM_LOG(handle, LogLevel::Critical, "new_http_filter called");
    return std::make_unique<PassthroughFilter>(handle);
  }
};

class PassthroughConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    return std::make_unique<PassthroughFilterFactory>();
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(PassthroughConfigFactory, "passthrough");

// A filter factory whose create throws so the exception barrier around the filter constructor
// export can be exercised. Without the barrier the exception would cross the ABI boundary and abort
// the worker. The caught exception leaves a null filter, so the host fails the request closed with
// a 500.
class ThrowOnNewFactory : public HttpFilterFactory {
public:
  std::unique_ptr<HttpFilter> create(HttpFilterHandle&) override {
    throw std::runtime_error("filter constructor failed on purpose");
  }
};

class ThrowOnNewConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle&, std::string_view) override {
    return std::make_unique<ThrowOnNewFactory>();
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(ThrowOnNewConfigFactory, "throw_on_filter_new");

struct ThrowInHookMetrics {
  MetricID after_throw = 0;
  MetricID destroyed = 0;
};

// Throws from the hook that the configuration names, so the tests can check how the SDK ends the
// stream. Each hook that runs after the throw increments throw_in_hook_after_throw_total, and each
// onDestroy increments throw_in_hook_destroyed_total, which the tests read once the stream is gone.
// A few configurations set up the hook that throws first:
// - scheduled and http_callout_done stop the request headers and throw from the event.
// - request_headers_after_local_reply sends a 403 from the request headers hook and then throws.
// - local_reply sends a 403 from the request headers hook, whose local reply hook throws.
// - http_stream_reset_in_local_reply starts a callout stream that the local reply hook of the
//   route's direct response resets, and the stream's reset hook throws.
// - http_stream_reset_in_own_local_reply does the same from the local reply hook of the 403 that
//   the request headers hook sends, and http_stream_reset_in_own_local_reply_and_reset also asks
//   for a reset from that hook.
// - http_stream_reset_in_request_headers starts a callout stream and resets it from the request
//   headers hook, and the stream's reset hook throws.
// - http_stream_headers starts a callout stream, stops the request headers and throws when the
//   callout's response headers arrive.
// - downstream_watermark throws from the high watermark hook.
// - http_stream_reset_in_watermark starts a callout stream that the high watermark hook resets,
//   and the stream's reset hook throws.
class ThrowInHookFilter : public HttpFilter,
                          public HttpCalloutCallback,
                          public HttpStreamCallback,
                          public DownstreamWatermarkCallbacks {
public:
  ThrowInHookFilter(HttpFilterHandle& handle, std::string hook, ThrowInHookMetrics metrics)
      : handle_(handle), hook_(std::move(hook)), metrics_(metrics) {}

  HeadersStatus onRequestHeaders(HeaderMap&, bool) override {
    reached("request_headers");
    if (hook_ == "scheduled") {
      handle_.getScheduler()->schedule([this]() { reached("scheduled"); });
      return HeadersStatus::Stop;
    }
    if (hook_ == "http_callout_done") {
      const HeaderView headers[] = {
          {":method", "GET"}, {":path", "/callout"}, {":authority", "callout"}};
      handle_.httpCallout("cluster_0", headers, "", 5000, *this);
      return HeadersStatus::Stop;
    }
    if (hook_.starts_with("http_stream_")) {
      const HeaderView headers[] = {
          {":method", "POST"}, {":path", "/stream"}, {":authority", "callout"}};
      stream_id_ = handle_
                       .startHttpStream(hook_ == "http_stream_reset_in_watermark" ? "cluster_1"
                                                                                  : "cluster_0",
                                        headers, "", hook_ == "http_stream_headers", 5000, *this)
                       .second;
    }
    if (hook_ == "http_stream_reset_in_request_headers") {
      resetCalloutStream();
    }
    if (hook_ == "http_stream_headers") {
      return HeadersStatus::Stop;
    }
    if (hook_ == "downstream_watermark" || hook_ == "http_stream_reset_in_watermark") {
      handle_.setDownstreamWatermarkCallbacks(*this);
    }
    if (hook_ == "request_headers_after_local_reply" || hook_ == "local_reply" ||
        hook_.starts_with("http_stream_reset_in_own_local_reply")) {
      handle_.sendLocalResponse(403, {}, "denied", "throw_in_hook_denied");
      reached("request_headers_after_local_reply");
    }
    return HeadersStatus::Continue;
  }
  BodyStatus onRequestBody(BodyBuffer&, bool) override {
    reached("request_body");
    return BodyStatus::Continue;
  }
  TrailersStatus onRequestTrailers(HeaderMap&) override {
    reached("request_trailers");
    return TrailersStatus::Continue;
  }
  HeadersStatus onResponseHeaders(HeaderMap&, bool) override {
    reached("response_headers");
    return HeadersStatus::Continue;
  }
  BodyStatus onResponseBody(BodyBuffer&, bool) override {
    reached("response_body");
    return BodyStatus::Continue;
  }
  TrailersStatus onResponseTrailers(HeaderMap&) override {
    reached("response_trailers");
    return TrailersStatus::Continue;
  }
  LocalReplyStatus onLocalReply(uint32_t, std::string_view, bool) override {
    reached("local_reply");
    if (hook_ == "http_stream_reset_in_local_reply" ||
        hook_.starts_with("http_stream_reset_in_own_local_reply")) {
      resetCalloutStream();
    }
    if (hook_ == "http_stream_reset_in_own_local_reply_and_reset") {
      return LocalReplyStatus::ContinueAndResetStream;
    }
    return LocalReplyStatus::Continue;
  }
  void onAboveWriteBufferHighWatermark() override {
    reached("downstream_watermark");
    if (hook_ == "http_stream_reset_in_watermark") {
      resetCalloutStream();
    }
  }
  void onBelowWriteBufferLowWatermark() override {}
  void onHttpCalloutDone(HttpCalloutResult, std::span<const HeaderView>,
                         std::span<const BufferView>) override {
    reached("http_callout_done");
  }
  void onHttpStreamHeaders(uint64_t, std::span<const HeaderView>, bool) override {
    reached("http_stream_headers");
  }
  void onHttpStreamData(uint64_t, std::span<const BufferView>, bool) override {
    reached("http_stream_data");
  }
  void onHttpStreamTrailers(uint64_t, std::span<const HeaderView>) override {
    reached("http_stream_trailers");
  }
  void onHttpStreamComplete(uint64_t) override { reached("http_stream_complete"); }
  void onHttpStreamReset(uint64_t, HttpStreamResetReason) override {
    stream_id_ = 0;
    // The hooks that reset the stream name where they do it, and the reset hook throws for both.
    reached(hook_.starts_with("http_stream_reset_in_") ? hook_ : "http_stream_reset");
  }
  void onStreamComplete() override { reached("stream_complete"); }
  void onDestroy() override { handle_.incrementCounterValue(metrics_.destroyed, 1); }

private:
  void resetCalloutStream() {
    if (stream_id_ != 0) {
      handle_.resetHttpStream(stream_id_);
    }
  }

  void reached(std::string_view hook) {
    if (threw_) {
      handle_.incrementCounterValue(metrics_.after_throw, 1);
    }
    if (hook == hook_) {
      threw_ = true;
      throw std::runtime_error("throw_in_hook: thrown on purpose");
    }
  }

  HttpFilterHandle& handle_;
  const std::string hook_;
  const ThrowInHookMetrics metrics_;
  bool threw_ = false;
  uint64_t stream_id_ = 0;
};

class ThrowInHookFilterFactory : public HttpFilterFactory {
public:
  ThrowInHookFilterFactory(std::string hook, ThrowInHookMetrics metrics)
      : hook_(std::move(hook)), metrics_(metrics) {}
  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<ThrowInHookFilter>(handle, hook_, metrics_);
  }

private:
  const std::string hook_;
  const ThrowInHookMetrics metrics_;
};

class ThrowInHookConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config) override {
    ThrowInHookMetrics metrics;
    auto res = handle.defineCounter("throw_in_hook_after_throw_total");
    assertEq((uint32_t)res.second, (uint32_t)MetricsResult::Success, "after_throw");
    metrics.after_throw = res.first;
    res = handle.defineCounter("throw_in_hook_destroyed_total");
    assertEq((uint32_t)res.second, (uint32_t)MetricsResult::Success, "destroyed");
    metrics.destroyed = res.first;
    return std::make_unique<ThrowInHookFilterFactory>(std::string(config), metrics);
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(ThrowInHookConfigFactory, "throw_in_hook");

// Only records that its response-headers callback ran. Used to check that the callback still fires
// when the response is a local reply the module did not send, such as a `direct_response` route.
class LocalReplyResponseHeadersFilter : public HttpFilter {
public:
  HeadersStatus onRequestHeaders(HeaderMap&, bool) override { return HeadersStatus::Continue; }
  HeadersStatus onResponseHeaders(HeaderMap& headers, bool) override {
    headers.set("on-response-headers", "called");
    return HeadersStatus::Continue;
  }
  BodyStatus onRequestBody(BodyBuffer&, bool) override { return BodyStatus::Continue; }
  BodyStatus onResponseBody(BodyBuffer&, bool) override { return BodyStatus::Continue; }
  TrailersStatus onRequestTrailers(HeaderMap&) override { return TrailersStatus::Continue; }
  TrailersStatus onResponseTrailers(HeaderMap&) override { return TrailersStatus::Continue; }
  void onStreamComplete() override {}
  void onDestroy() override {}
};

class LocalReplyResponseHeadersFilterFactory : public HttpFilterFactory {
public:
  std::unique_ptr<HttpFilter> create(HttpFilterHandle&) override {
    return std::make_unique<LocalReplyResponseHeadersFilter>();
  }
};

class LocalReplyResponseHeadersConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle&, std::string_view) override {
    return std::make_unique<LocalReplyResponseHeadersFilterFactory>();
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(LocalReplyResponseHeadersConfigFactory,
                                    "local_reply_response_headers");

// -----------------------------------------------------------------------------
// HeaderCallbacks
// -----------------------------------------------------------------------------

class HeaderCallbacksFilter : public HttpFilter {
public:
  HeaderCallbacksFilter(const std::map<std::string, std::string>& headers_to_add)
      : headers_to_add_(headers_to_add) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    req_headers_called_ = true;
    assertEq(std::string(headers.getOne(":path")), "/test/long/url", ":path header");
    assertEq(std::string(headers.getOne(":method")), "POST", ":method header");
    assertEq(std::string(headers.getOne("foo")), "bar", "foo header");

    for (const auto& [k, v] : headers_to_add_) {
      headers.set(k, v);
    }

    // Test setter/getter
    headers.set("new", "value1");
    assertEq(std::string(headers.getOne("new")), "value1", "new header set");

    auto vals = headers.get("new");
    assertEq(vals.size(), 1, "new header count");
    assertEq(std::string(vals[0]), "value1", "new header val");

    // Test add
    headers.add("new", "value2");
    vals = headers.get("new");
    assertEq(vals.size(), 2, "new header count after add");
    assertEq(std::string(vals[1]), "value2", "new header val 2");

    // Test remove
    headers.remove("new");
    assertEq(std::string(headers.getOne("new")), "", "new header removed");
    return HeadersStatus::Continue;
  }

  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    req_trailers_called_ = true;
    assertEq(std::string(trailers.getOne("foo")), "bar", "foo trailer");
    for (const auto& [k, v] : headers_to_add_) {
      trailers.set(k, v);
    }
    // Test setter/getter
    trailers.set("new", "value1");
    assertEq(std::string(trailers.getOne("new")), "value1", "new trailer set");

    // Test add
    trailers.add("new", "value2");
    auto vals = trailers.get("new");
    assertEq(vals.size(), 2, "new trailer count");

    // Test remove
    trailers.remove("new");
    assertEq(std::string(trailers.getOne("new")), "", "new trailer removed");
    return TrailersStatus::Continue;
  }

  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    res_headers_called_ = true;
    assertEq(std::string(headers.getOne("foo")), "bar", "foo response header");
    for (const auto& [k, v] : headers_to_add_) {
      headers.set(k, v);
    }

    headers.set("new", "value1");
    assertEq(std::string(headers.getOne("new")), "value1", "new resp header");
    headers.add("new", "value2");
    assertEq(headers.get("new").size(), 2, "new resp header count");
    headers.remove("new");
    assertEq(std::string(headers.getOne("new")), "", "new resp header removed");
    return HeadersStatus::Continue;
  }

  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    res_trailers_called_ = true;
    assertEq(std::string(trailers.getOne("foo")), "bar", "foo response trailer");
    for (const auto& [k, v] : headers_to_add_) {
      trailers.set(k, v);
    }

    trailers.set("new", "value1");
    assertEq(std::string(trailers.getOne("new")), "value1", "new resp trailer");
    trailers.add("new", "value2");
    assertEq(trailers.get("new").size(), 2, "new resp trailer count");
    trailers.remove("new");
    assertEq(std::string(trailers.getOne("new")), "", "new resp trailer removed");
    return TrailersStatus::Continue;
  }

  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }

  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }

  void onStreamComplete() override {
    assertTrue(req_headers_called_, "reqHeadersCalled");
    assertTrue(req_trailers_called_, "reqTrailersCalled");
    assertTrue(res_headers_called_, "resHeadersCalled");
    assertTrue(res_trailers_called_, "resTrailersCalled");
  }
  void onDestroy() override {}

private:
  std::map<std::string, std::string> headers_to_add_;
  bool req_headers_called_{false};
  bool req_trailers_called_{false};
  bool res_headers_called_{false};
  bool res_trailers_called_{false};
};

class HeaderCallbacksFilterFactory : public HttpFilterFactory {
public:
  HeaderCallbacksFilterFactory(std::map<std::string, std::string> headers_to_add)
      : headers_to_add_(std::move(headers_to_add)) {}

  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<HeaderCallbacksFilter>(headers_to_add_);
  }

private:
  std::map<std::string, std::string> headers_to_add_;
};

class HeaderCallbacksConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    std::map<std::string, std::string> headers_to_add;
    if (!config_view.empty()) {
      std::string str(config_view);
      size_t pos = 0;
      while ((pos = str.find(',')) != std::string::npos) {
        std::string part = str.substr(0, pos);
        size_t sep = part.find(':');
        if (sep != std::string::npos) {
          headers_to_add[part.substr(0, sep)] = part.substr(sep + 1);
        }
        str.erase(0, pos + 1);
      }
      size_t sep = str.find(':');
      if (sep != std::string::npos) {
        headers_to_add[str.substr(0, sep)] = str.substr(sep + 1);
      }
    }
    return std::make_unique<HeaderCallbacksFilterFactory>(std::move(headers_to_add));
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(HeaderCallbacksConfigFactory, "header_callbacks");

// -----------------------------------------------------------------------------
// HeaderCallbacksOnCreation
// -----------------------------------------------------------------------------

class HeaderCallbacksOnCreationFilter : public HttpFilter {
public:
  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    return HeadersStatus::Continue;
  }

  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }

  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }

  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    return HeadersStatus::Continue;
  }

  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }

  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }

  void onStreamComplete() override {}

  void onDestroy() override {}
};

class HeaderCallbacksOnCreationFilterFactory : public HttpFilterFactory {
public:
  HeaderCallbacksOnCreationFilterFactory(std::map<std::string, std::string> headers_to_add)
      : headers_to_add_(std::move(headers_to_add)) {}

  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    for (const auto& [k, v] : headers_to_add_) {
      handle.requestHeaders().set(k, v);
    }
    return std::make_unique<HeaderCallbacksOnCreationFilter>();
  }

private:
  std::map<std::string, std::string> headers_to_add_;
};

class HeaderCallbacksOnCreationConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    std::map<std::string, std::string> headers_to_add;
    if (!config_view.empty()) {
      std::string str(config_view);
      size_t pos = 0;
      while ((pos = str.find(',')) != std::string::npos) {
        std::string part = str.substr(0, pos);
        size_t sep = part.find(':');
        if (sep != std::string::npos) {
          headers_to_add[part.substr(0, sep)] = part.substr(sep + 1);
        }
        str.erase(0, pos + 1);
      }
      size_t sep = str.find(':');
      if (sep != std::string::npos) {
        headers_to_add[str.substr(0, sep)] = str.substr(sep + 1);
      }
    }
    return std::make_unique<HeaderCallbacksOnCreationFilterFactory>(std::move(headers_to_add));
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(HeaderCallbacksOnCreationConfigFactory,
                                    "header_callbacks_on_creation");

// -----------------------------------------------------------------------------
// PerRoute
// -----------------------------------------------------------------------------

class PerRouteConfig : public RouteSpecificConfig {
public:
  PerRouteConfig(std::string value) : value_(std::move(value)) {}
  std::string value_;
};

class PerRouteFilter : public HttpFilter {
public:
  PerRouteFilter(HttpFilterHandle& handle, std::string value)
      : handle_(handle), value_(std::move(value)) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    headers.set("x-config", value_);

    const auto* cfg = handle_.getMostSpecificConfig();
    if (cfg != nullptr) {
      const auto* typed_cfg = dynamic_cast<const PerRouteConfig*>(cfg);
      if (typed_cfg) {
        per_route_config_ = typed_cfg->value_;
        headers.set("x-per-route-config", per_route_config_);
      }
    }

    return HeadersStatus::Continue;
  }

  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    if (!per_route_config_.empty()) {
      headers.set("x-per-route-config-response", per_route_config_);
    }
    return HeadersStatus::Continue;
  }

  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  void onStreamComplete() override {}
  void onDestroy() override {}

private:
  HttpFilterHandle& handle_;
  std::string value_;
  std::string per_route_config_;
};

class PerRouteFilterFactory : public HttpFilterFactory {
public:
  PerRouteFilterFactory(std::string value) : value_(std::move(value)) {}

  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<PerRouteFilter>(handle, value_);
  }

private:
  std::string value_;
};

class PerRouteConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    return std::make_unique<PerRouteFilterFactory>(std::string(config_view));
  }

  std::unique_ptr<RouteSpecificConfig> createPerRoute(std::string_view config_view) override {
    return std::make_unique<PerRouteConfig>(std::string(config_view));
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(PerRouteConfigFactory, "per_route_config");

// -----------------------------------------------------------------------------
// BodyCallbacks
// -----------------------------------------------------------------------------

class BodyCallbacksFilter : public HttpFilter {
public:
  BodyCallbacksFilter(HttpFilterHandle& handle, bool immediate)
      : handle_(handle), immediate_(immediate) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    return HeadersStatus::Stop;
  }

  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    if (!end_stream) {
      assertTrue(!immediate_, "immediate_end_of_stream is true but got !endOfStream");
      return BodyStatus::StopAndBuffer;
    }
    seen_request_body_ = true;

    std::string body_content;

    for (const auto& c : handle_.bufferedRequestBody().getChunks()) {
      body_content += c.toStringView();
    }
    for (const auto& c : body.getChunks()) {
      body_content += c.toStringView();
    }

    assertEq(body_content, "request_body", "request body content");

    // Drain everything
    handle_.bufferedRequestBody().drain(handle_.bufferedRequestBody().getSize());
    body.drain(body.getSize());

    // Append new
    body.append("new_request_body");
    handle_.requestHeaders().set("content-length", "16");

    return BodyStatus::Continue;
  }

  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    return HeadersStatus::Stop;
  }

  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    if (!end_stream) {
      return BodyStatus::StopAndBuffer;
    }
    seen_response_body_ = true;

    std::string body_content;

    for (const auto& c : handle_.bufferedResponseBody().getChunks()) {
      body_content += c.toStringView();
    }
    for (const auto& c : body.getChunks()) {
      body_content += c.toStringView();
    }

    assertEq(body_content, "response_body", "response body content");

    handle_.bufferedResponseBody().drain(handle_.bufferedResponseBody().getSize());
    body.drain(body.getSize());

    body.append("new_response_body");
    handle_.responseHeaders().set("content-length", "17");

    return BodyStatus::Continue;
  }

  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }

  void onStreamComplete() override {
    assertTrue(seen_request_body_, "seenRequestBody");
    assertTrue(seen_response_body_, "seenResponseBody");
  }
  void onDestroy() override {}

private:
  HttpFilterHandle& handle_;
  bool immediate_;
  bool seen_request_body_{false};
  bool seen_response_body_{false};
};

class BodyCallbacksFilterFactory : public HttpFilterFactory {
public:
  BodyCallbacksFilterFactory(bool immediate) : immediate_(immediate) {}

  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<BodyCallbacksFilter>(handle, immediate_);
  }

private:
  bool immediate_;
};

class BodyCallbacksConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    bool immediate = (config_view == "immediate_end_of_stream");
    return std::make_unique<BodyCallbacksFilterFactory>(immediate);
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(BodyCallbacksConfigFactory, "body_callbacks");

// -----------------------------------------------------------------------------
// SendResponse
// -----------------------------------------------------------------------------

class SendResponseFilter : public HttpFilter {
public:
  SendResponseFilter(HttpFilterHandle& handle, std::string mode) : handle_(handle), mode_(mode) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    if (mode_ == "on_request_headers") {
      std::vector<HeaderView> h = {{"some_header", "some_value"}};
      handle_.sendLocalResponse(200, h, "local_response_body_from_on_request_headers",
                                "test_details");
      return HeadersStatus::StopAllAndBuffer;
    }
    return HeadersStatus::Continue;
  }

  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    if (mode_ == "on_request_body") {
      std::vector<HeaderView> h = {{"some_header", "some_value"}};
      handle_.sendLocalResponse(200, h, "local_response_body_from_on_request_body", "");
      return BodyStatus::StopAndBuffer;
    }
    return BodyStatus::Continue;
  }

  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    if (mode_ == "on_response_headers") {
      std::vector<HeaderView> h = {{"some_header", "some_value"}};
      handle_.sendLocalResponse(500, h, "local_response_body_from_on_response_headers", "");
      return HeadersStatus::StopAllAndBuffer;
    }
    return HeadersStatus::Continue;
  }

  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  void onStreamComplete() override {}
  void onDestroy() override {}

private:
  HttpFilterHandle& handle_;
  std::string mode_;
};

class SendResponseFilterFactory : public HttpFilterFactory {
public:
  SendResponseFilterFactory(std::string mode) : mode_(std::move(mode)) {}

  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<SendResponseFilter>(handle, mode_);
  }

private:
  std::string mode_;
};

class SendResponseConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    return std::make_unique<SendResponseFilterFactory>(std::string(config_view));
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(SendResponseConfigFactory, "send_response");

// -----------------------------------------------------------------------------
// HttpCallouts
// -----------------------------------------------------------------------------

class HttpCalloutsFilter : public HttpFilter, public HttpCalloutCallback {
public:
  HttpCalloutsFilter(HttpFilterHandle& handle, std::string cluster_name)
      : handle_(handle), cluster_name_(std::move(cluster_name)) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    std::vector<HeaderView> callout_headers = {
        {":path", "/"}, {":method", "GET"}, {"host", "example.com"}};
    auto result = handle_.httpCallout(cluster_name_, callout_headers, "http_callout_body", 1000,
                                      *this); // this callback needs to outlive the callout?
                                              // SDK says cb must remain valid. Since we are the
                                              // plugin and we stop, we should be fine.
    if (result.first != HttpCalloutInitResult::Success) {
      std::vector<HeaderView> h = {{"foo", "bar"}};
      handle_.sendLocalResponse(500, h, "", "");
    }
    callout_handle_ = result.second;
    return HeadersStatus::Stop;
  }

  void onHttpCalloutDone(HttpCalloutResult result, std::span<const HeaderView> headers,
                         std::span<const BufferView> body_chunks) override {
    if (cluster_name_ == "resetting_cluster") {
      assertTrue(result == HttpCalloutResult::Reset, "expected reset");
      return;
    }
    assertTrue(result == HttpCalloutResult::Success, "callout success");

    bool found = false;
    for (const auto& h : headers) {
      if (h.key() == "some_header" && h.value() == "some_value") {
        found = true;
        break;
      }
    }
    assertTrue(found, "some_header found");

    std::string full_body;
    for (const auto& b : body_chunks) {
      full_body += b.toStringView();
    }
    assertEq(full_body, "response_body_from_callout", "resp body");

    std::vector<HeaderView> h = {{"some_header", "some_value"}};
    handle_.sendLocalResponse(200, h, "local_response_body", "callout_success");
  }

  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    return HeadersStatus::Continue;
  }
  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  void onStreamComplete() override {}
  void onDestroy() override {}

private:
  HttpFilterHandle& handle_;
  std::string cluster_name_;
  uint64_t callout_handle_{0};
};

class HttpCalloutsFilterFactory : public HttpFilterFactory {
public:
  HttpCalloutsFilterFactory(std::string cluster_name) : cluster_name_(std::move(cluster_name)) {}

  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<HttpCalloutsFilter>(handle, cluster_name_);
  }

private:
  std::string cluster_name_;
};

class HttpCalloutsConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    return std::make_unique<HttpCalloutsFilterFactory>(std::string(config_view));
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(HttpCalloutsConfigFactory, "http_callouts");

// -----------------------------------------------------------------------------
// InjectHeldBody
// -----------------------------------------------------------------------------

// Holds every request body chunk with StopNoBuffer and, once the body ends, injects it upper-cased
// from a scheduled function. An injection from inside the body hook has to be dropped, so only then
// does the filter upper-case the body and inject it from the function, and an allowed in-hook
// injection sends the body unchanged, which the test catches.
class InjectHeldBodyFilter : public HttpFilter {
public:
  InjectHeldBodyFilter(HttpFilterHandle& handle) : handle_(handle) {}

  HeadersStatus onRequestHeaders(HeaderMap&, bool) override { return HeadersStatus::Continue; }

  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    for (const auto& chunk : body.getChunks()) {
      held_.append(chunk.toStringView());
    }
    if (!end_stream || handle_.injectRequestData(held_, true)) {
      return BodyStatus::StopNoBuffer;
    }
    std::transform(held_.begin(), held_.end(), held_.begin(),
                   [](unsigned char c) { return std::toupper(c); });
    handle_.getScheduler()->schedule([this]() { handle_.injectRequestData(held_, true); });
    return BodyStatus::StopNoBuffer;
  }

  TrailersStatus onRequestTrailers(HeaderMap&) override { return TrailersStatus::Continue; }
  HeadersStatus onResponseHeaders(HeaderMap&, bool) override { return HeadersStatus::Continue; }
  BodyStatus onResponseBody(BodyBuffer&, bool) override { return BodyStatus::Continue; }
  TrailersStatus onResponseTrailers(HeaderMap&) override { return TrailersStatus::Continue; }
  void onStreamComplete() override {}
  void onDestroy() override {}

private:
  HttpFilterHandle& handle_;
  std::string held_;
};

class InjectHeldBodyFilterFactory : public HttpFilterFactory {
public:
  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<InjectHeldBodyFilter>(handle);
  }
};

class InjectHeldBodyConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle&, std::string_view) override {
    return std::make_unique<InjectHeldBodyFilterFactory>();
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(InjectHeldBodyConfigFactory, "inject_held_body");

// -----------------------------------------------------------------------------
// InjectBodyAfterHeaders
// -----------------------------------------------------------------------------

// The bodies the inject_body_after_headers filter gives a header-only request and response.
constexpr std::string_view InjectedRequestBody = "injected request body";
constexpr std::string_view InjectedResponseBody = "injected response body";

// Gives a header-only request and a header-only response a body. Each headers hook returns
// `ContinueAndDontEndStream` and schedules a function, from which the filter injects the body with
// the end of the stream. An injection from inside a headers hook has to be dropped, so the filter
// injects from the functions only when Envoy dropped both.
class InjectBodyAfterHeadersFilter : public HttpFilter {
public:
  InjectBodyAfterHeadersFilter(HttpFilterHandle& handle) : handle_(handle) {}

  HeadersStatus onRequestHeaders(HeaderMap&, bool end_stream) override {
    if (!end_stream) {
      return HeadersStatus::Continue;
    }
    if (handle_.injectRequestData(InjectedRequestBody, true)) {
      dropped_in_hooks_ = false;
    }
    handle_.getScheduler()->schedule([this]() {
      if (dropped_in_hooks_) {
        handle_.injectRequestData(InjectedRequestBody, true);
      }
    });
    return HeadersStatus::ContinueAndDontEndStream;
  }

  BodyStatus onRequestBody(BodyBuffer&, bool) override { return BodyStatus::Continue; }
  TrailersStatus onRequestTrailers(HeaderMap&) override { return TrailersStatus::Continue; }

  HeadersStatus onResponseHeaders(HeaderMap&, bool end_stream) override {
    if (!end_stream) {
      return HeadersStatus::Continue;
    }
    if (handle_.injectResponseData(InjectedResponseBody, true)) {
      dropped_in_hooks_ = false;
    }
    handle_.getScheduler()->schedule([this]() {
      if (dropped_in_hooks_) {
        handle_.injectResponseData(InjectedResponseBody, true);
      }
    });
    return HeadersStatus::ContinueAndDontEndStream;
  }

  BodyStatus onResponseBody(BodyBuffer&, bool) override { return BodyStatus::Continue; }
  TrailersStatus onResponseTrailers(HeaderMap&) override { return TrailersStatus::Continue; }
  void onStreamComplete() override {}
  void onDestroy() override {}

private:
  HttpFilterHandle& handle_;
  bool dropped_in_hooks_ = true;
};

class InjectBodyAfterHeadersFilterFactory : public HttpFilterFactory {
public:
  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<InjectBodyAfterHeadersFilter>(handle);
  }
};

class InjectBodyAfterHeadersConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle&, std::string_view) override {
    return std::make_unique<InjectBodyAfterHeadersFilterFactory>();
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(InjectBodyAfterHeadersConfigFactory,
                                    "inject_body_after_headers");

// -----------------------------------------------------------------------------
// HttpFilterScheduler
// -----------------------------------------------------------------------------

class HttpFilterSchedulerFilter : public HttpFilter {
public:
  HttpFilterSchedulerFilter(HttpFilterHandle& handle) : handle_(handle) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    auto sched = handle_.getScheduler();
    sched->schedule([this, sched]() {
      event_ids_.push_back(0);
      // Event 1 needs to continue decoding
      sched->schedule([this]() {
        event_ids_.push_back(1);
        handle_.continueRequest();
      });
    });
    return HeadersStatus::StopAllAndBuffer;
  }

  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    auto sched = handle_.getScheduler();
    sched->schedule([this, sched]() {
      event_ids_.push_back(2);
      sched->schedule([this]() {
        event_ids_.push_back(3);
        handle_.continueResponse();
      });
    });
    return HeadersStatus::StopAllAndBuffer;
  }

  void onStreamComplete() override {
    assertEq(event_ids_.size(), 4, "event count");
    for (size_t i = 0; i < event_ids_.size(); ++i) {
      assertEq(event_ids_[i], i, "event id order");
    }
  }
  void onDestroy() override {}

  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }

private:
  HttpFilterHandle& handle_;
  std::vector<uint64_t> event_ids_;
};

class HttpFilterSchedulerFilterFactory : public HttpFilterFactory {
public:
  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<HttpFilterSchedulerFilter>(handle);
  }
};

class HttpFilterSchedulerConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    return std::make_unique<HttpFilterSchedulerFilterFactory>();
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(HttpFilterSchedulerConfigFactory, "http_filter_scheduler");

// -----------------------------------------------------------------------------
// SpanAcrossCallbacks
// -----------------------------------------------------------------------------

// Spawns a child span in onRequestHeaders, starts off-thread work, and finishes the span from the
// scheduled callback to show that a span can cover work that runs between event hooks.
class SpanAcrossCallbacksFilter : public HttpFilter {
public:
  SpanAcrossCallbacksFilter(HttpFilterHandle& handle) : handle_(handle) {}

  HeadersStatus onRequestHeaders(HeaderMap&, bool) override {
    auto span = handle_.getActiveSpan();
    if (span != nullptr) {
      child_span_ = span->spawnChild("off_thread_work");
    }
    auto sched = handle_.getScheduler();
    sched->schedule([this]() {
      if (child_span_ != nullptr) {
        child_span_->setTag("completed", "true");
        child_span_->finish();
        child_span_.reset();
      }
      handle_.continueRequest();
    });
    return HeadersStatus::StopAllAndBuffer;
  }

  void onStreamComplete() override {}
  void onDestroy() override {}
  TrailersStatus onRequestTrailers(HeaderMap&) override { return TrailersStatus::Continue; }
  BodyStatus onRequestBody(BodyBuffer&, bool) override { return BodyStatus::Continue; }
  HeadersStatus onResponseHeaders(HeaderMap&, bool) override { return HeadersStatus::Continue; }
  BodyStatus onResponseBody(BodyBuffer&, bool) override { return BodyStatus::Continue; }
  TrailersStatus onResponseTrailers(HeaderMap&) override { return TrailersStatus::Continue; }

private:
  HttpFilterHandle& handle_;
  std::unique_ptr<ChildSpan> child_span_;
};

class SpanAcrossCallbacksFilterFactory : public HttpFilterFactory {
public:
  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<SpanAcrossCallbacksFilter>(handle);
  }
};

class SpanAcrossCallbacksConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle&, std::string_view) override {
    return std::make_unique<SpanAcrossCallbacksFilterFactory>();
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(SpanAcrossCallbacksConfigFactory, "span_across_callbacks");

// -----------------------------------------------------------------------------
// FakeExternalCache
// -----------------------------------------------------------------------------

class FakeExternalCacheFilter : public HttpFilter {
public:
  FakeExternalCacheFilter(HttpFilterHandle& handle) : handle_(handle) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    std::string key(headers.getOne("cacahe-key"));
    auto sched = handle_.getScheduler();

    if (key == "existing") {
      sched->schedule([this]() {
        std::vector<HeaderView> h = {{"cached", "yes"}};
        handle_.sendLocalResponse(200, h, "cached_response_body", "");
      });
    } else {
      sched->schedule([this]() {
        handle_.requestHeaders().set("on-scheduled", "req");
        handle_.continueRequest();
      });
    }
    return HeadersStatus::Stop;
  }

  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    auto sched = handle_.getScheduler();
    sched->schedule([this]() {
      handle_.responseHeaders().set("on-scheduled", "res");
      handle_.continueResponse();
    });
    return HeadersStatus::Stop;
  }

  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  void onStreamComplete() override {}
  void onDestroy() override {}

private:
  HttpFilterHandle& handle_;
};

class FakeExternalCacheFilterFactory : public HttpFilterFactory {
public:
  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<FakeExternalCacheFilter>(handle);
  }
};

class FakeExternalCacheConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    return std::make_unique<FakeExternalCacheFilterFactory>();
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(FakeExternalCacheConfigFactory, "fake_external_cache");

// -----------------------------------------------------------------------------
// StatsCallbacks
// -----------------------------------------------------------------------------

struct StatsCallbacksIDs {
  MetricID reqTotal;
  MetricID reqPending;
  MetricID reqSet;
  MetricID reqVals;
  MetricID epTotal;
  MetricID epPending;
  MetricID epSet;
  MetricID epVals;
  std::string headerToCount;
  std::string headerToSet;
};

class StatsCallbacksFilter : public HttpFilter {
public:
  StatsCallbacksFilter(HttpFilterHandle& handle, StatsCallbacksIDs ids)
      : handle_(handle), ids_(ids) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    handle_.incrementCounterValue(ids_.reqTotal, 1);
    handle_.incrementGaugeValue(ids_.reqPending, 1);
    method_ = std::string(headers.getOne(":method"));
    std::vector<BufferView> tags = {{"on_request_headers"}, {method_}};

    handle_.incrementCounterValue(ids_.epTotal, 1, tags);
    handle_.incrementGaugeValue(ids_.epPending, 1, tags);

    std::string valStr(headers.getOne(ids_.headerToCount));
    if (!valStr.empty()) {
      try {
        uint64_t val = std::stoull(valStr);
        handle_.recordHistogramValue(ids_.reqVals, val);
        handle_.recordHistogramValue(ids_.epVals, val, tags);
      } catch (...) {
      }
    }

    valStr = std::string(headers.getOne(ids_.headerToSet));
    if (!valStr.empty()) {
      try {
        uint64_t val = std::stoull(valStr);
        handle_.setGaugeValue(ids_.reqSet, val);
        handle_.setGaugeValue(ids_.epSet, val, tags);
      } catch (...) {
      }
    }
    return HeadersStatus::Continue;
  }

  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    std::vector<BufferView> req_tags = {{"on_request_headers"}, {method_}};
    std::vector<BufferView> res_tags = {{"on_response_headers"}, {method_}};

    handle_.incrementCounterValue(ids_.epTotal, 1, res_tags);
    handle_.decrementGaugeValue(ids_.reqPending, 1);
    handle_.decrementGaugeValue(ids_.epPending, 1, req_tags);
    handle_.incrementGaugeValue(ids_.epPending, 1, res_tags);

    std::string valStr(headers.getOne(ids_.headerToCount));
    if (!valStr.empty()) {
      try {
        uint64_t val = std::stoull(valStr);
        handle_.recordHistogramValue(ids_.epVals, val, res_tags);
      } catch (...) {
      }
    }
    valStr = std::string(headers.getOne(ids_.headerToSet));
    if (!valStr.empty()) {
      try {
        uint64_t val = std::stoull(valStr);
        handle_.setGaugeValue(ids_.epSet, val, res_tags);
      } catch (...) {
      }
    }
    return HeadersStatus::Continue;
  }

  void onStreamComplete() override {
    std::vector<BufferView> res_tags = {{"on_response_headers"}, {method_}};
    handle_.decrementGaugeValue(ids_.epPending, 1, res_tags);
  }
  void onDestroy() override {}

  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }

private:
  HttpFilterHandle& handle_;
  StatsCallbacksIDs ids_;
  std::string method_;
};

class StatsCallbacksFilterFactory : public HttpFilterFactory {
public:
  StatsCallbacksFilterFactory(StatsCallbacksIDs ids) : ids_(ids) {}
  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<StatsCallbacksFilter>(handle, ids_);
  }

private:
  StatsCallbacksIDs ids_;
};

class StatsCallbacksConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    StatsCallbacksIDs ids;
    std::string cfg(config_view);
    size_t comma = cfg.find(',');
    if (comma != std::string::npos) {
      ids.headerToCount = cfg.substr(0, comma);
      ids.headerToSet = cfg.substr(comma + 1);
    }

    auto res = handle.defineCounter("requests_total");
    assertEq((uint32_t)res.second, (uint32_t)MetricsResult::Success, "c1");
    ids.reqTotal = res.first;

    res = handle.defineGauge("requests_pending");
    assertEq((uint32_t)res.second, (uint32_t)MetricsResult::Success, "g1");
    ids.reqPending = res.first;

    res = handle.defineGauge("requests_set_value");
    assertEq((uint32_t)res.second, (uint32_t)MetricsResult::Success, "g2");
    ids.reqSet = res.first;

    res = handle.defineHistogram("requests_header_values");
    assertEq((uint32_t)res.second, (uint32_t)MetricsResult::Success, "h1");
    ids.reqVals = res.first;

    std::vector<BufferView> tags = {{"entrypoint"}, {"method"}};
    res = handle.defineCounter("entrypoint_total", tags);
    assertEq((uint32_t)res.second, (uint32_t)MetricsResult::Success, "c2");
    ids.epTotal = res.first;

    res = handle.defineGauge("entrypoint_pending", tags);
    assertEq((uint32_t)res.second, (uint32_t)MetricsResult::Success, "g3");
    ids.epPending = res.first;

    res = handle.defineGauge("entrypoint_set_value", tags);
    assertEq((uint32_t)res.second, (uint32_t)MetricsResult::Success, "g4");
    ids.epSet = res.first;

    res = handle.defineHistogram("entrypoint_header_values", tags);
    assertEq((uint32_t)res.second, (uint32_t)MetricsResult::Success, "h2");
    ids.epVals = res.first;

    // Emit a metric directly from the config context (no per-stream filter), exercising the
    // config-scoped emission path. This would typically be done from a scheduled background task.
    auto config_total = handle.defineCounter("config_total");
    assertEq((uint32_t)config_total.second, (uint32_t)MetricsResult::Success, "c3");
    assertEq((uint32_t)handle.incrementCounterValue(config_total.first, 1),
             (uint32_t)MetricsResult::Success, "c3i");

    return std::make_unique<StatsCallbacksFilterFactory>(ids);
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(StatsCallbacksConfigFactory, "stats_callbacks");

// -----------------------------------------------------------------------------
// StreamTiming
// -----------------------------------------------------------------------------

class StreamTimingFilter : public HttpFilter {
public:
  StreamTimingFilter(HttpFilterHandle& handle, MetricID timing_observed_total)
      : handle_(handle), timing_observed_total_(timing_observed_total) {}

  HeadersStatus onRequestHeaders(HeaderMap&, bool) override { return HeadersStatus::Continue; }
  BodyStatus onRequestBody(BodyBuffer&, bool) override { return BodyStatus::Continue; }
  TrailersStatus onRequestTrailers(HeaderMap&) override { return TrailersStatus::Continue; }
  HeadersStatus onResponseHeaders(HeaderMap&, bool) override { return HeadersStatus::Continue; }
  BodyStatus onResponseBody(BodyBuffer&, bool) override { return BodyStatus::Continue; }
  TrailersStatus onResponseTrailers(HeaderMap&) override { return TrailersStatus::Continue; }

  void onStreamComplete() override {
    const TimingInfo timing = handle_.getTimingInfo();
    assertTrue(timing.start_time_unix_ns.value() > 0, "start time");
    assertTrue(timing.downstream_connection_begin_ns.has_value(), "downstream connection accepted");
    assertTrue(!timing.downstream_handshake_start_ns.has_value(),
               "no downstream TLS handshake start");
    assertTrue(!timing.downstream_handshake_complete_ns.has_value(),
               "no downstream TLS handshake completion");
    assertTrue(timing.last_downstream_header_rx_byte_received_ns.value() >= 0,
               "request headers received");
    assertTrue(timing.last_downstream_rx_byte_received_ns.value() >=
                   timing.last_downstream_header_rx_byte_received_ns.value(),
               "request received");
    assertTrue(timing.upstream_connect_start_ns.value() >= 0, "upstream connect start");
    assertTrue(timing.upstream_connect_complete_ns.value() >=
                   timing.upstream_connect_start_ns.value(),
               "upstream connect complete");
    assertTrue(!timing.upstream_handshake_complete_ns.has_value(), "no upstream TLS handshake");
    assertTrue(timing.first_upstream_tx_byte_sent_ns.value() >= 0, "upstream request start");
    assertTrue(timing.last_upstream_tx_byte_sent_ns.value() >=
                   timing.first_upstream_tx_byte_sent_ns.value(),
               "upstream request complete");
    assertTrue(timing.first_upstream_rx_byte_received_ns.value() >= 0, "upstream response start");
    assertTrue(timing.first_upstream_rx_body_byte_received_ns.value() >=
                   timing.first_upstream_rx_byte_received_ns.value(),
               "upstream response body start");
    assertTrue(timing.last_upstream_rx_byte_received_ns.value() >=
                   timing.first_upstream_rx_body_byte_received_ns.value(),
               "upstream response complete");
    assertTrue(timing.first_downstream_tx_byte_sent_ns.value() >= 0, "downstream response start");
    assertTrue(timing.last_downstream_tx_byte_sent_ns.value() >=
                   timing.first_downstream_tx_byte_sent_ns.value(),
               "downstream response complete");
    assertTrue(!timing.last_downstream_ack_received_ns.has_value(), "no TCP final ACK marker");
    assertTrue(timing.request_complete_duration_ns.value() >= 0, "request complete duration");
    assertTrue(!timing.downstream_connection_end_ns.has_value(), "connection remains open");
    assertEq(static_cast<size_t>(handle_.incrementCounterValue(timing_observed_total_, 1)),
             static_cast<size_t>(MetricsResult::Success), "timing counter");
  }

  void onDestroy() override {}

private:
  HttpFilterHandle& handle_;
  MetricID timing_observed_total_;
};

class StreamTimingFilterFactory : public HttpFilterFactory {
public:
  StreamTimingFilterFactory(MetricID timing_observed_total)
      : timing_observed_total_(timing_observed_total) {}

  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<StreamTimingFilter>(handle, timing_observed_total_);
  }

private:
  MetricID timing_observed_total_;
};

class StreamTimingConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view) override {
    const auto result = handle.defineCounter("stream_timing_observed_total");
    assertEq(static_cast<size_t>(result.second), static_cast<size_t>(MetricsResult::Success),
             "timing counter definition");
    return std::make_unique<StreamTimingFilterFactory>(result.first);
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(StreamTimingConfigFactory, "stream_timing");

// -----------------------------------------------------------------------------
// UpstreamConnectionAttempts
// -----------------------------------------------------------------------------

class UpstreamConnectionAttemptsFilter : public HttpFilter {
public:
  UpstreamConnectionAttemptsFilter(HttpFilterHandle& handle, MetricID observed_total)
      : handle_(handle), observed_total_(observed_total) {}

  HeadersStatus onRequestHeaders(HeaderMap&, bool) override { return HeadersStatus::Continue; }
  BodyStatus onRequestBody(BodyBuffer&, bool) override { return BodyStatus::Continue; }
  TrailersStatus onRequestTrailers(HeaderMap&) override { return TrailersStatus::Continue; }
  HeadersStatus onResponseHeaders(HeaderMap&, bool) override { return HeadersStatus::Continue; }
  BodyStatus onResponseBody(BodyBuffer&, bool) override { return BodyStatus::Continue; }
  TrailersStatus onResponseTrailers(HeaderMap&) override { return TrailersStatus::Continue; }

  void onStreamComplete() override {
    const auto remote_address = handle_.getUpstreamRemoteAddress();
    assertTrue(remote_address.has_value() && !remote_address->empty(), "upstream remote address");
    assertEq(handle_.getUpstreamHostsAttempted().size(), 1, "upstream hosts attempted");
    assertEq(handle_.getUpstreamConnectionIdsAttempted().size(), 1,
             "upstream connection IDs attempted");
    assertEq(static_cast<size_t>(handle_.incrementCounterValue(observed_total_, 1)),
             static_cast<size_t>(MetricsResult::Success), "upstream attempts counter");
  }

  void onDestroy() override {}

private:
  HttpFilterHandle& handle_;
  MetricID observed_total_;
};

class UpstreamConnectionAttemptsFilterFactory : public HttpFilterFactory {
public:
  UpstreamConnectionAttemptsFilterFactory(MetricID observed_total)
      : observed_total_(observed_total) {}

  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<UpstreamConnectionAttemptsFilter>(handle, observed_total_);
  }

private:
  MetricID observed_total_;
};

class UpstreamConnectionAttemptsConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view) override {
    const auto result = handle.defineCounter("upstream_connection_attempts_observed_total");
    assertEq(static_cast<size_t>(result.second), static_cast<size_t>(MetricsResult::Success),
             "upstream attempts counter definition");
    return std::make_unique<UpstreamConnectionAttemptsFilterFactory>(result.first);
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(UpstreamConnectionAttemptsConfigFactory,
                                    "upstream_connection_attempts");

// -----------------------------------------------------------------------------
// StreamingTerminal
// -----------------------------------------------------------------------------

class StreamingTerminalFilter : public HttpFilter, public DownstreamWatermarkCallbacks {
public:
  StreamingTerminalFilter(HttpFilterHandle& handle) : handle_(handle) {
    handle_.setDownstreamWatermarkCallbacks(*this);
  }

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    handle_.getScheduler()->schedule([this]() { onScheduledStartResponse(); });
    return HeadersStatus::Continue;
  }

  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    if (end_stream) {
      request_closed_ = true;
    }
    handle_.getScheduler()->schedule([this]() { onScheduledReadRequest(); });
    return BodyStatus::StopAndBuffer;
  }

  void onScheduledStartResponse() {
    std::vector<HeaderView> headers = {
        {":status", "200"}, {"x-filter", "terminal"}, {"trailers", "x-status"}};
    handle_.sendResponseHeaders(headers, false);
    handle_.sendResponseData("Who are you?", false);
  }

  void onScheduledReadRequest() {
    if (!request_closed_) {
      auto& buf = handle_.bufferedRequestBody();
      buf.drain(buf.getSize());
      sendLargeResponseChunk();
    } else {
      handle_.sendResponseData("Thanks!", false);
      std::vector<HeaderView> trailers = {
          {"x-status", "finished"},
          {"x-above-watermark-count", std::to_string(above_w_)},
          {"x-below-watermark-count", std::to_string(below_w_)},
      };
      handle_.sendResponseTrailers(trailers);
    }
  }

  void sendLargeResponseChunk() {
    if (large_response_sent_ >= 8 * 1024) {
      return;
    }
    size_t size = 1024;
    std::string chunk(size, 'a');
    handle_.sendResponseData(chunk, false);
    large_response_sent_ += size;
  }

  void onAboveWriteBufferHighWatermark() override { above_w_++; }

  void onBelowWriteBufferLowWatermark() override {
    below_w_++;
    if (above_w_ == below_w_) {
      sendLargeResponseChunk();
    }
  }

  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    return HeadersStatus::Continue;
  }
  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  void onStreamComplete() override {}
  void onDestroy() override {}

private:
  HttpFilterHandle& handle_;
  bool request_closed_{false};
  int above_w_{0};
  int below_w_{0};
  int large_response_sent_{0};
};

class StreamingTerminalFilterFactory : public HttpFilterFactory {
public:
  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<StreamingTerminalFilter>(handle);
  }
};

class StreamingTerminalConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    return std::make_unique<StreamingTerminalFilterFactory>();
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(StreamingTerminalConfigFactory, "streaming_terminal_filter");

// -----------------------------------------------------------------------------
// BufferLimit
// -----------------------------------------------------------------------------

class BufferLimitFilter : public HttpFilter, public DownstreamWatermarkCallbacks {
public:
  explicit BufferLimitFilter(HttpFilterHandle& handle) : handle_(handle) {
    handle_.setDownstreamWatermarkCallbacks(*this);
  }

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    initial_buffer_limit_ = handle_.getBufferLimit();
    constexpr uint64_t desired_limit = 65536;
    if (initial_buffer_limit_ < desired_limit) {
      handle_.setBufferLimit(desired_limit);
    }
    return HeadersStatus::Continue;
  }

  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    headers.set("x-initial-buffer-limit", std::to_string(initial_buffer_limit_));
    headers.set("x-current-buffer-limit", std::to_string(handle_.getBufferLimit()));
    headers.set("x-above-watermark-count", std::to_string(above_w_));
    headers.set("x-below-watermark-count", std::to_string(below_w_));
    return HeadersStatus::Continue;
  }

  void onAboveWriteBufferHighWatermark() override { above_w_++; }

  void onBelowWriteBufferLowWatermark() override { below_w_++; }

  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }

  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }

  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }

  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }

  void onStreamComplete() override {}

  void onDestroy() override { handle_.clearDownstreamWatermarkCallbacks(); }

private:
  HttpFilterHandle& handle_;
  uint64_t initial_buffer_limit_{0};
  int above_w_{0};
  int below_w_{0};
};

class BufferLimitFilterFactory : public HttpFilterFactory {
public:
  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<BufferLimitFilter>(handle);
  }
};

class BufferLimitConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    return std::make_unique<BufferLimitFilterFactory>();
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(BufferLimitConfigFactory, "buffer_limit_filter");

// -----------------------------------------------------------------------------
// SdkSurfaceSmoke
// -----------------------------------------------------------------------------

// -----------------------------------------------------------------------------
// HttpStreamBasic
// -----------------------------------------------------------------------------

class HttpStreamBasicFilter : public HttpFilter, public HttpStreamCallback {
public:
  HttpStreamBasicFilter(HttpFilterHandle& handle, std::string cluster)
      : handle_(handle), cluster_(std::move(cluster)) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    std::vector<HeaderView> h = {{":path", "/"}, {":method", "GET"}, {"host", "example.com"}};
    auto result = handle_.startHttpStream(cluster_, h, "", true, 5000, *this);
    if (result.first != HttpCalloutInitResult::Success) {
      std::vector<HeaderView> rh = {{"x-error", "stream_init_failed"}};
      handle_.sendLocalResponse(500, rh, "", "");
      return HeadersStatus::StopAllAndBuffer;
    }
    stream_id_ = result.second;
    bool success = handle_.sendHttpStreamData(stream_id_, "", true);
    assertTrue(success, "send basic data");
    return HeadersStatus::StopAllAndBuffer;
  }

  void onHttpStreamHeaders(uint64_t stream_id, std::span<const HeaderView> headers,
                           bool end_stream) override {
    assertEq(stream_id, stream_id_, "stream id");
    headers_received_ = true;
    bool found = false;
    for (const auto& h : headers) {
      if (h.key() == ":status" && h.value() == "200") {
        found = true;
      }
    }
    assertTrue(found, "status 200");
  }

  void onHttpStreamData(uint64_t stream_id, std::span<const BufferView> body,
                        bool end_stream) override {
    assertEq(stream_id, stream_id_, "stream id");
    data_received_ = true;
  }

  void onHttpStreamTrailers(uint64_t stream_id, std::span<const HeaderView> trailers) override {}

  void onHttpStreamComplete(uint64_t stream_id) override {
    assertEq(stream_id, stream_id_, "stream id");
    complete_ = true;
    std::vector<HeaderView> h = {{"x-stream-test", "basic"}};
    handle_.sendLocalResponse(200, h, "stream_callout_success", "");
  }

  void onHttpStreamReset(uint64_t stream_id, HttpStreamResetReason reason) override {}

  void onStreamComplete() override {
    assertTrue(headers_received_, "headers received");
    assertTrue(data_received_, "data received");
    assertTrue(complete_, "stream complete");
  }
  void onDestroy() override {}

  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    return HeadersStatus::Continue;
  }
  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }

private:
  HttpFilterHandle& handle_;
  std::string cluster_;
  uint64_t stream_id_{0};
  bool headers_received_{false};
  bool data_received_{false};
  bool complete_{false};
};

class HttpStreamBasicFilterFactory : public HttpFilterFactory {
public:
  HttpStreamBasicFilterFactory(std::string cluster) : cluster_(std::move(cluster)) {}
  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<HttpStreamBasicFilter>(handle, cluster_);
  }

private:
  std::string cluster_;
};

class HttpStreamBasicConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    return std::make_unique<HttpStreamBasicFilterFactory>(std::string(config_view));
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(HttpStreamBasicConfigFactory, "http_stream_basic");

// -----------------------------------------------------------------------------
// HttpStreamBidirectional
// -----------------------------------------------------------------------------

class HttpStreamBidiFilter : public HttpFilter, public HttpStreamCallback {
public:
  HttpStreamBidiFilter(HttpFilterHandle& handle, std::string cluster)
      : handle_(handle), cluster_(std::move(cluster)) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    std::vector<HeaderView> h = {
        {":path", "/stream"}, {":method", "POST"}, {"host", "example.com"}};
    auto result = handle_.startHttpStream(cluster_, h, "", false, 10000, *this);
    if (result.first != HttpCalloutInitResult::Success) {
      std::vector<HeaderView> rh = {{"x-error", "stream_init_failed"}};
      handle_.sendLocalResponse(500, rh, "", "");
      return HeadersStatus::StopAllAndBuffer;
    }
    stream_id_ = result.second;
    assertTrue(handle_.sendHttpStreamData(stream_id_, "chunk1", false), "c1");
    sent_chunks_++;
    assertTrue(handle_.sendHttpStreamData(stream_id_, "chunk2", false), "c2");
    sent_chunks_++;
    std::vector<HeaderView> tr = {{"x-request-trailer", "value"}};
    assertTrue(handle_.sendHttpStreamTrailers(stream_id_, tr), "tr");
    sent_trailers_ = true;
    return HeadersStatus::StopAllAndBuffer;
  }

  void onHttpStreamHeaders(uint64_t stream_id, std::span<const HeaderView> headers,
                           bool end_stream) override {
    assertEq(stream_id, stream_id_, "id");
    recv_headers_ = true;
  }
  void onHttpStreamData(uint64_t stream_id, std::span<const BufferView> body,
                        bool end_stream) override {
    assertEq(stream_id, stream_id_, "id");
    recv_chunks_++;
  }
  void onHttpStreamTrailers(uint64_t stream_id, std::span<const HeaderView> trailers) override {
    assertEq(stream_id, stream_id_, "id");
    recv_trailers_ = true;
  }

  void onHttpStreamComplete(uint64_t stream_id) override {
    assertEq(stream_id, stream_id_, "id");
    complete_ = true;
    std::vector<HeaderView> h = {
        {"x-stream-test", "bidirectional"},
        {"x-chunks-sent", std::to_string(sent_chunks_)},
        {"x-chunks-received", std::to_string(recv_chunks_)},
    };
    handle_.sendLocalResponse(200, h, "bidirectional_success", "");
  }

  void onHttpStreamReset(uint64_t stream_id, HttpStreamResetReason reason) override {}

  void onStreamComplete() override {
    assertTrue(sent_trailers_, "sentTrailers");
    assertTrue(recv_headers_, "recvHeaders");
    assertTrue(recv_chunks_ > 0, "recvChunks");
    assertTrue(recv_trailers_, "recvTrailers");
    assertTrue(complete_, "complete");
  }
  void onDestroy() override {}

  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    return HeadersStatus::Continue;
  }
  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }

private:
  HttpFilterHandle& handle_;
  std::string cluster_;
  uint64_t stream_id_{0};
  int sent_chunks_{0};
  bool sent_trailers_{false};
  bool recv_headers_{false};
  int recv_chunks_{0};
  bool recv_trailers_{false};
  bool complete_{false};
};

class HttpStreamBidiFilterFactory : public HttpFilterFactory {
public:
  HttpStreamBidiFilterFactory(std::string cluster) : cluster_(std::move(cluster)) {}
  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<HttpStreamBidiFilter>(handle, cluster_);
  }

private:
  std::string cluster_;
};

class HttpStreamBidiConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    return std::make_unique<HttpStreamBidiFilterFactory>(std::string(config_view));
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(HttpStreamBidiConfigFactory, "http_stream_bidirectional");

// -----------------------------------------------------------------------------
// UpstreamReset
// -----------------------------------------------------------------------------

class UpstreamResetFilter : public HttpFilter, public HttpStreamCallback {
public:
  UpstreamResetFilter(HttpFilterHandle& handle, std::string cluster)
      : handle_(handle), cluster_(std::move(cluster)) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    std::vector<HeaderView> h = {{":path", "/reset"}, {":method", "GET"}, {"host", "example.com"}};
    auto result = handle_.startHttpStream(cluster_, h, "", true, 5000, *this);
    if (result.first != HttpCalloutInitResult::Success) {
      std::vector<HeaderView> rh = {{"x-error", "stream_init_failed"}};
      handle_.sendLocalResponse(500, rh, "", "");
      return HeadersStatus::StopAllAndBuffer;
    }
    stream_id_ = result.second;
    return HeadersStatus::StopAllAndBuffer;
  }

  void onHttpStreamReset(uint64_t stream_id, HttpStreamResetReason reason) override {
    assertEq(stream_id, stream_id_, "id");
    std::vector<HeaderView> rh = {{"x-reset", "true"}};
    handle_.sendLocalResponse(200, rh, "upstream_reset", "");
  }

  void onHttpStreamHeaders(uint64_t stream_id, std::span<const HeaderView> headers,
                           bool end_stream) override {}
  void onHttpStreamData(uint64_t stream_id, std::span<const BufferView> body,
                        bool end_stream) override {}
  void onHttpStreamTrailers(uint64_t stream_id, std::span<const HeaderView> trailers) override {}
  void onHttpStreamComplete(uint64_t stream_id) override {}

  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    return HeadersStatus::Continue;
  }
  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  void onStreamComplete() override {}
  void onDestroy() override {}

private:
  HttpFilterHandle& handle_;
  std::string cluster_;
  uint64_t stream_id_{0};
};

class UpstreamResetFilterFactory : public HttpFilterFactory {
public:
  UpstreamResetFilterFactory(std::string cluster) : cluster_(std::move(cluster)) {}
  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<UpstreamResetFilter>(handle, cluster_);
  }

private:
  std::string cluster_;
};

class UpstreamResetConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    return std::make_unique<UpstreamResetFilterFactory>(std::string(config_view));
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(UpstreamResetConfigFactory, "upstream_reset");

// -----------------------------------------------------------------------------
// HttpConfigCallout
// -----------------------------------------------------------------------------

class HttpConfigCalloutFilter : public HttpFilter {
public:
  HttpConfigCalloutFilter(HttpFilterHandle& handle, std::shared_ptr<std::atomic<bool>> callout_done)
      : handle_(handle), callout_done_(std::move(callout_done)) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    if (callout_done_->load()) {
      std::vector<HeaderView> h = {{"x-config-callout", "success"}};
      handle_.sendLocalResponse(200, h, "", "");
    } else {
      std::vector<HeaderView> h = {{"x-config-callout", "pending"}};
      handle_.sendLocalResponse(503, h, "", "");
    }
    return HeadersStatus::Stop;
  }

  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    return HeadersStatus::Continue;
  }
  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  void onStreamComplete() override {}
  void onDestroy() override {}

private:
  HttpFilterHandle& handle_;
  std::shared_ptr<std::atomic<bool>> callout_done_;
};

class HttpConfigCalloutFilterFactory : public HttpFilterFactory {
public:
  HttpConfigCalloutFilterFactory(std::shared_ptr<std::atomic<bool>> callout_done)
      : callout_done_(std::move(callout_done)) {}

  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<HttpConfigCalloutFilter>(handle, callout_done_);
  }

private:
  std::shared_ptr<std::atomic<bool>> callout_done_;
};

class HttpConfigCalloutConfigFactory : public HttpFilterConfigFactory, public HttpCalloutCallback {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    callout_done_ = std::make_shared<std::atomic<bool>>(false);
    std::vector<HeaderView> h = {
        {":path", "/config-init"}, {":method", "GET"}, {"host", "example.com"}};
    handle.httpCallout(std::string(config_view), h, "", 1000, *this);
    return std::make_unique<HttpConfigCalloutFilterFactory>(callout_done_);
  }

  void onHttpCalloutDone(HttpCalloutResult result, std::span<const HeaderView>,
                         std::span<const BufferView>) override {
    if (result == HttpCalloutResult::Success) {
      callout_done_->store(true);
    }
  }

private:
  std::shared_ptr<std::atomic<bool>> callout_done_;
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(HttpConfigCalloutConfigFactory, "http_config_callout");

// -----------------------------------------------------------------------------
// HttpConfigStream
// -----------------------------------------------------------------------------

class HttpConfigStreamFilter : public HttpFilter {
public:
  HttpConfigStreamFilter(HttpFilterHandle& handle, std::shared_ptr<std::atomic<bool>> stream_done)
      : handle_(handle), stream_done_(std::move(stream_done)) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    if (stream_done_->load()) {
      std::vector<HeaderView> h = {{"x-config-stream", "success"}};
      handle_.sendLocalResponse(200, h, "", "");
    } else {
      std::vector<HeaderView> h = {{"x-config-stream", "pending"}};
      handle_.sendLocalResponse(503, h, "", "");
    }
    return HeadersStatus::Stop;
  }

  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    return HeadersStatus::Continue;
  }
  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  void onStreamComplete() override {}
  void onDestroy() override {}

private:
  HttpFilterHandle& handle_;
  std::shared_ptr<std::atomic<bool>> stream_done_;
};

class HttpConfigStreamFilterFactory : public HttpFilterFactory {
public:
  HttpConfigStreamFilterFactory(std::shared_ptr<std::atomic<bool>> stream_done)
      : stream_done_(std::move(stream_done)) {}

  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<HttpConfigStreamFilter>(handle, stream_done_);
  }

private:
  std::shared_ptr<std::atomic<bool>> stream_done_;
};

class HttpConfigStreamConfigFactory : public HttpFilterConfigFactory, public HttpStreamCallback {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    stream_done_ = std::make_shared<std::atomic<bool>>(false);
    std::vector<HeaderView> h = {
        {":path", "/stream-init"}, {":method", "GET"}, {"host", "example.com"}};
    handle.startHttpStream(std::string(config_view), h, "", true, 5000, *this);
    return std::make_unique<HttpConfigStreamFilterFactory>(stream_done_);
  }

  void onHttpStreamHeaders(uint64_t, std::span<const HeaderView>, bool) override {}
  void onHttpStreamData(uint64_t, std::span<const BufferView>, bool) override {}
  void onHttpStreamTrailers(uint64_t, std::span<const HeaderView>) override {}
  void onHttpStreamComplete(uint64_t) override { stream_done_->store(true); }
  void onHttpStreamReset(uint64_t, HttpStreamResetReason) override {}

private:
  std::shared_ptr<std::atomic<bool>> stream_done_;
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(HttpConfigStreamConfigFactory, "http_config_stream");

// -----------------------------------------------------------------------------
// ListMetadataCallbacks
// -----------------------------------------------------------------------------

class ListMetadataCallbacksFilter : public HttpFilter {
public:
  ListMetadataCallbacksFilter(HttpFilterHandle& handle) : handle_(handle) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool end_stream) override {
    // Build a number list: [10.0, 20.0, 30.0]
    handle_.addMetadataList("ns", "numbers", 10.0);
    handle_.addMetadataList("ns", "numbers", 20.0);
    handle_.addMetadataList("ns", "numbers", 30.0);
    // Build a string list: ["hello", "world"]
    handle_.addMetadataList("ns", "strings", "hello");
    handle_.addMetadataList("ns", "strings", "world");
    // Build a bool list: [true, false]
    handle_.addMetadataList("ns", "bools", true);
    handle_.addMetadataList("ns", "bools", false);
    return HeadersStatus::Continue;
  }

  HeadersStatus onResponseHeaders(HeaderMap& headers, bool end_stream) override {
    // Expose number list via response headers.
    auto num_size = handle_.getMetadataListSize("ns", "numbers");
    assert(num_size.has_value());
    headers.set("x-list-num-size", std::to_string(*num_size));
    for (size_t i = 0; i < *num_size; i++) {
      auto val = handle_.getMetadataListNumber("ns", "numbers", i);
      assert(val.has_value());
      headers.set("x-list-num-" + std::to_string(i), std::to_string(static_cast<int>(*val)));
    }
    // Expose string list via response headers.
    auto str_size = handle_.getMetadataListSize("ns", "strings");
    assert(str_size.has_value());
    headers.set("x-list-str-size", std::to_string(*str_size));
    for (size_t i = 0; i < *str_size; i++) {
      auto val = handle_.getMetadataListString("ns", "strings", i);
      assert(val.has_value());
      headers.set("x-list-str-" + std::to_string(i), std::string(*val));
    }
    // Expose bool list via response headers.
    auto bool_size = handle_.getMetadataListSize("ns", "bools");
    assert(bool_size.has_value());
    headers.set("x-list-bool-size", std::to_string(*bool_size));
    for (size_t i = 0; i < *bool_size; i++) {
      auto val = handle_.getMetadataListBool("ns", "bools", i);
      assert(val.has_value());
      headers.set("x-list-bool-" + std::to_string(i), *val ? "true" : "false");
    }
    return HeadersStatus::Continue;
  }

  BodyStatus onRequestBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  TrailersStatus onRequestTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  BodyStatus onResponseBody(BodyBuffer& body, bool end_stream) override {
    return BodyStatus::Continue;
  }
  TrailersStatus onResponseTrailers(HeaderMap& trailers) override {
    return TrailersStatus::Continue;
  }
  void onStreamComplete() override {}
  void onDestroy() override {}

private:
  HttpFilterHandle& handle_;
};

class ListMetadataCallbacksFilterFactory : public HttpFilterFactory {
public:
  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<ListMetadataCallbacksFilter>(handle);
  }
};

class ListMetadataCallbacksConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle&, std::string_view) override {
    return std::make_unique<ListMetadataCallbacksFilterFactory>();
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(ListMetadataCallbacksConfigFactory, "list_metadata_callbacks");

// -----------------------------------------------------------------------------
// GenericSecretCallbacks
// -----------------------------------------------------------------------------

// Subscribes to a generic secret at config load and exposes the value on the response, both as read
// per-stream and as read from the config context during initialization.
class GenericSecretCallbacksFilter : public HttpFilter {
public:
  GenericSecretCallbacksFilter(HttpFilterHandle& handle, GenericSecretID secret,
                               std::string value_at_config)
      : handle_(handle), secret_(secret), value_at_config_(std::move(value_at_config)) {}

  HeadersStatus onRequestHeaders(HeaderMap&, bool) override { return HeadersStatus::Continue; }
  BodyStatus onRequestBody(BodyBuffer&, bool) override { return BodyStatus::Continue; }
  TrailersStatus onRequestTrailers(HeaderMap&) override { return TrailersStatus::Continue; }

  HeadersStatus onResponseHeaders(HeaderMap& headers, bool) override {
    auto value = handle_.getGenericSecret(secret_);
    assert(value.has_value());
    headers.set("x-secret-value", *value);
    headers.set("x-secret-value-at-config", value_at_config_);

    // An ID that was never returned by a subscription is not readable.
    assert(!handle_.getGenericSecret(12345).has_value());

    return HeadersStatus::Continue;
  }

  BodyStatus onResponseBody(BodyBuffer&, bool) override { return BodyStatus::Continue; }
  TrailersStatus onResponseTrailers(HeaderMap&) override { return TrailersStatus::Continue; }
  void onStreamComplete() override {}
  void onDestroy() override {}

private:
  HttpFilterHandle& handle_;
  const GenericSecretID secret_;
  const std::string value_at_config_;
};

class GenericSecretCallbacksFilterFactory : public HttpFilterFactory {
public:
  GenericSecretCallbacksFilterFactory(GenericSecretID secret, std::string value_at_config)
      : secret_(secret), value_at_config_(std::move(value_at_config)) {}

  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<GenericSecretCallbacksFilter>(handle, secret_, value_at_config_);
  }

private:
  const GenericSecretID secret_;
  const std::string value_at_config_;
};

class GenericSecretCallbacksConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    // A secret that is not configured anywhere cannot be subscribed to.
    if (handle.subscribeGenericSecret("not_configured").has_value()) {
      return nullptr;
    }

    auto secret = handle.subscribeGenericSecret(config_view);
    if (!secret.has_value()) {
      return nullptr;
    }

    // The value is readable right away from the config context, since a static secret is available
    // before any request is served. The view aliases Envoy memory, so copy it.
    auto value_at_config = handle.getGenericSecret(*secret);
    if (!value_at_config.has_value()) {
      return nullptr;
    }
    return std::make_unique<GenericSecretCallbacksFilterFactory>(*secret,
                                                                 std::string(*value_at_config));
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(GenericSecretCallbacksConfigFactory,
                                    "generic_secret_callbacks");

// -----------------------------------------------------------------------------
// RuntimeValues
// -----------------------------------------------------------------------------

// Reads every runtime type at config creation on the main thread, and
// echoes the cached values back as response headers so the integration test can confirm both the
// configured-value and the fall-back-to-default paths.
struct RuntimeValues {
  bool bool_value;
  uint64_t int_value;
  double number_value;
  bool missing_bool;
  uint64_t missing_int;
  double missing_number;
};

class RuntimeValuesFilter : public HttpFilter {
public:
  explicit RuntimeValuesFilter(const RuntimeValues& values) : values_(values) {}

  HeadersStatus onRequestHeaders(HeaderMap&, bool) override { return HeadersStatus::Continue; }
  HeadersStatus onResponseHeaders(HeaderMap& headers, bool) override {
    headers.set("x-runtime-bool", values_.bool_value ? "true" : "false");
    headers.set("x-runtime-int", std::format("{}", values_.int_value));
    headers.set("x-runtime-number", std::format("{}", values_.number_value));
    headers.set("x-runtime-missing-bool", values_.missing_bool ? "true" : "false");
    headers.set("x-runtime-missing-int", std::format("{}", values_.missing_int));
    headers.set("x-runtime-missing-number", std::format("{}", values_.missing_number));
    return HeadersStatus::Continue;
  }
  BodyStatus onRequestBody(BodyBuffer&, bool) override { return BodyStatus::Continue; }
  BodyStatus onResponseBody(BodyBuffer&, bool) override { return BodyStatus::Continue; }
  TrailersStatus onRequestTrailers(HeaderMap&) override { return TrailersStatus::Continue; }
  TrailersStatus onResponseTrailers(HeaderMap&) override { return TrailersStatus::Continue; }
  void onStreamComplete() override {}
  void onDestroy() override {}

private:
  const RuntimeValues values_;
};

class RuntimeValuesFilterFactory : public HttpFilterFactory {
public:
  explicit RuntimeValuesFilterFactory(const RuntimeValues& values) : values_(values) {}
  std::unique_ptr<HttpFilter> create(HttpFilterHandle&) override {
    return std::make_unique<RuntimeValuesFilter>(values_);
  }

private:
  const RuntimeValues values_;
};

class RuntimeValuesConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view) override {
    const RuntimeValues values{
        handle.getRuntimeBool("test.runtime_bool", false),
        handle.getRuntimeInt("test.runtime_int", 7),
        handle.getRuntimeNumber("test.runtime_number", 0.5),
        handle.getRuntimeBool("test.runtime_missing_bool", true),
        handle.getRuntimeInt("test.runtime_missing_int", 1234),
        handle.getRuntimeNumber("test.runtime_missing_number", 2.5),
    };
    return std::make_unique<RuntimeValuesFilterFactory>(values);
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(RuntimeValuesConfigFactory, "runtime_values");

// -----------------------------------------------------------------------------
// LoadShedPoint
// -----------------------------------------------------------------------------

// Sends a local reply when the load shed point named in the filter config sheds the request.
// Otherwise it tells the upstream in a request header whether it got the load shed point.
class LoadShedPointFilter : public HttpFilter {
public:
  LoadShedPointFilter(HttpFilterHandle& handle, bool has_load_shed_point, bool shed_load)
      : handle_(handle), has_load_shed_point_(has_load_shed_point), shed_load_(shed_load) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool) override {
    if (!shed_load_) {
      headers.set("x-load-shed-point", has_load_shed_point_ ? "present" : "absent");
      return HeadersStatus::Continue;
    }
    handle_.sendLocalResponse(503, {}, "shed", "");
    return HeadersStatus::StopAllAndBuffer;
  }
  BodyStatus onRequestBody(BodyBuffer&, bool) override { return BodyStatus::Continue; }
  TrailersStatus onRequestTrailers(HeaderMap&) override { return TrailersStatus::Continue; }
  HeadersStatus onResponseHeaders(HeaderMap&, bool) override { return HeadersStatus::Continue; }
  BodyStatus onResponseBody(BodyBuffer&, bool) override { return BodyStatus::Continue; }
  TrailersStatus onResponseTrailers(HeaderMap&) override { return TrailersStatus::Continue; }
  void onStreamComplete() override {}
  void onDestroy() override {}

private:
  HttpFilterHandle& handle_;
  const bool has_load_shed_point_;
  const bool shed_load_;
};

class LoadShedPointFilterFactory : public HttpFilterFactory {
public:
  explicit LoadShedPointFilterFactory(std::unique_ptr<LoadShedPoint> load_shed_point)
      : load_shed_point_(std::move(load_shed_point)) {}

  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<LoadShedPointFilter>(handle, load_shed_point_ != nullptr,
                                                 load_shed_point_ != nullptr &&
                                                     load_shed_point_->shouldShedLoad());
  }

private:
  const std::unique_ptr<LoadShedPoint> load_shed_point_;
};

class LoadShedPointConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config_view) override {
    return std::make_unique<LoadShedPointFilterFactory>(handle.getLoadShedPoint(config_view));
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(LoadShedPointConfigFactory, "load_shed_point");

} // namespace DynamicModules
} // namespace Envoy
