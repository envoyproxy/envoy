// NOLINT(namespace-envoy)
#include <cstdlib>
#include <string>
#include <string_view>

#ifndef NULL_PLUGIN
#include "proxy_wasm_intrinsics.h"
#else
#include "source/extensions/common/wasm/ext/envoy_null_plugin.h"
#endif

START_WASM_PLUGIN(HttpWasmTestCpp)

// Downstream filter: makes an HTTP call to the cluster named in the x-cluster request header and
// forwards the call response to the client, or answers 500 if the dispatch fails.
class HttpCallContext : public Context {
public:
  explicit HttpCallContext(uint32_t id, RootContext* root) : Context(id, root) {}

  FilterHeadersStatus onRequestHeaders(uint32_t, bool) override;
};

// Upstream filter: answers every request with a 403 local reply, so the HTTP call completes
// inline, inside httpCall().
class LocalReplyContext : public Context {
public:
  explicit LocalReplyContext(uint32_t id, RootContext* root) : Context(id, root) {}

  FilterHeadersStatus onRequestHeaders(uint32_t, bool) override {
    sendLocalResponse(403, "", "local reply from upstream wasm", {});
    return FilterHeadersStatus::StopIteration;
  }
};

static RegisterContextFactory register_HttpCallContext(CONTEXT_FACTORY(HttpCallContext),
                                                       ROOT_FACTORY(RootContext), "http_call");
static RegisterContextFactory register_LocalReplyContext(CONTEXT_FACTORY(LocalReplyContext),
                                                         ROOT_FACTORY(RootContext), "local_reply");

FilterHeadersStatus HttpCallContext::onRequestHeaders(uint32_t, bool) {
  auto context_id = id();
  auto callback = [context_id](uint32_t, size_t body_size, uint32_t) {
    auto status = getHeaderMapValue(WasmHeaderMapType::HttpCallResponseHeaders, ":status");
    auto body = getBufferBytes(WasmBufferType::HttpCallResponseBody, 0, body_size);
    getContext(context_id)->setEffectiveContext();
    // Forward the call response to the client.
    sendLocalResponse(std::atoi(status->toString().c_str()), "", body->toString(), {});
  };
  auto cluster = getRequestHeader("x-cluster")->toString();
  if (root()->httpCall(cluster, {{":method", "GET"}, {":path", "/"}, {":authority", "side"}}, "",
                       {}, 5000, callback) != WasmResult::Ok) {
    sendLocalResponse(500, "", "dispatch failed", {});
  }
  return FilterHeadersStatus::StopIteration;
}

END_WASM_PLUGIN
