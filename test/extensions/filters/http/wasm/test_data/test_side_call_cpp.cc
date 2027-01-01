// NOLINT(namespace-envoy)
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>

#ifndef NULL_PLUGIN
#include "proxy_wasm_intrinsics_lite.h"
#else
#include "source/extensions/common/wasm/ext/envoy_null_plugin.h"
#endif

START_WASM_PLUGIN(HttpWasmTestCpp)

// Downstream filter: calls the cluster named in the x-cluster request header, with the call type
// in the x-call-type request header:
// - absent or "http": HTTP call, forwards the call response to the client;
// - "grpc": unary gRPC call, answers 200 with the gRPC status in the body;
// - "grpc_stream": gRPC stream, answers 200 with the gRPC status of the remote close in the body;
// - "grpc_service": as "grpc", with the cluster in a serialized GrpcService.
// Answers 500 if the dispatch fails.
class SideCallContext : public Context {
public:
  explicit SideCallContext(uint32_t id, RootContext* root) : Context(id, root) {}

  FilterHeadersStatus onRequestHeaders(uint32_t, bool) override;

private:
  WasmResult httpCall(const std::string& cluster);
  WasmResult grpcCall(const std::string& service);
  WasmResult grpcStream(const std::string& cluster);
};

// Answers the client of context_id with the gRPC status of its call.
void sendGrpcStatus(uint32_t context_id, GrpcStatus status) {
  getContext(context_id)->setEffectiveContext();
  sendLocalResponse(200, "", "grpc-status " + std::to_string(static_cast<uint32_t>(status)), {});
}

class GrpcStreamCloseHandler : public GrpcStreamHandlerBase {
public:
  explicit GrpcStreamCloseHandler(uint32_t context_id) : context_id_(context_id) {}

  void onReceive(size_t) override {}
  void onRemoteClose(GrpcStatus status) override {
    sendGrpcStatus(context_id_, status);
    close();
  }

private:
  const uint32_t context_id_;
};

// Upstream filter: answers every request with a 403 local reply, so the call completes inline,
// before the dispatch returns. For gRPC calls the local reply carries grpc-status 7
// (PermissionDenied).
class LocalReplyContext : public Context {
public:
  explicit LocalReplyContext(uint32_t id, RootContext* root) : Context(id, root) {}

  FilterHeadersStatus onRequestHeaders(uint32_t, bool) override {
    sendLocalResponse(403, "", "local reply from upstream wasm", {});
    return FilterHeadersStatus::StopIteration;
  }
};

static RegisterContextFactory register_SideCallContext(CONTEXT_FACTORY(SideCallContext),
                                                       ROOT_FACTORY(RootContext), "side_call");
static RegisterContextFactory register_LocalReplyContext(CONTEXT_FACTORY(LocalReplyContext),
                                                         ROOT_FACTORY(RootContext), "local_reply");

FilterHeadersStatus SideCallContext::onRequestHeaders(uint32_t, bool) {
  auto cluster = getRequestHeader("x-cluster")->toString();
  auto call_type = getRequestHeader("x-call-type")->toString();
  WasmResult result;
  if (call_type == "grpc") {
    result = grpcCall(cluster);
  } else if (call_type == "grpc_service") {
    GrpcService grpc_service;
    grpc_service.mutable_envoy_grpc()->set_cluster_name(cluster);
    std::string grpc_service_string;
    std::ignore = grpc_service.SerializeToString(&grpc_service_string);
    result = grpcCall(grpc_service_string);
  } else if (call_type == "grpc_stream") {
    result = grpcStream(cluster);
  } else {
    result = httpCall(cluster);
  }
  if (result != WasmResult::Ok) {
    sendLocalResponse(500, "", "dispatch failed", {});
  }
  return FilterHeadersStatus::StopIteration;
}

WasmResult SideCallContext::httpCall(const std::string& cluster) {
  auto context_id = id();
  auto callback = [context_id](uint32_t, size_t body_size, uint32_t) {
    auto status = getHeaderMapValue(WasmHeaderMapType::HttpCallResponseHeaders, ":status");
    auto body = getBufferBytes(WasmBufferType::HttpCallResponseBody, 0, body_size);
    getContext(context_id)->setEffectiveContext();
    // Forward the call response to the client.
    sendLocalResponse(std::atoi(status->toString().c_str()), "", body->toString(), {});
  };
  return root()->httpCall(cluster, {{":method", "GET"}, {":path", "/"}, {":authority", "side"}},
                          "", {}, 5000, callback);
}

WasmResult SideCallContext::grpcCall(const std::string& service) {
  auto context_id = id();
  auto callback = [context_id](GrpcStatus status, size_t) { sendGrpcStatus(context_id, status); };
  return root()->grpcSimpleCall(service, "side.Service", "Call", {}, "", 5000, callback);
}

WasmResult SideCallContext::grpcStream(const std::string& cluster) {
  return root()->grpcStreamHandler(cluster, "side.Service", "Stream", {},
                                   std::make_unique<GrpcStreamCloseHandler>(id()));
}

END_WASM_PLUGIN
