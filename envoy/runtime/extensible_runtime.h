#pragma once

#include <memory>
#include <string>

#include "envoy/common/pure.h"
#include "envoy/config/typed_config.h"

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Http {
class RequestHeaderMap;
} // namespace Http

namespace Network {
class ConnectionSocket;
} // namespace Network

namespace StreamInfo {
class StreamInfo;
} // namespace StreamInfo

namespace ExtensibleRuntime {

/**
 * Interface for custom runtime feature evaluation.
 *
 * Replaces Envoy's built-in process-wide boolean flag lookup, allowing runtime guards to be
 * evaluated by a custom backend (for example, an external feature management or experimentation
 * system) and to incorporate connection or request context when available.
 */
class Provider {
public:
  virtual ~Provider() = default;

  /**
   * Evaluate whether a runtime feature is enabled without connection or request context.
   * @param feature the runtime feature name.
   * @return bool true if the feature is enabled.
   */
  virtual bool runtimeFeatureEnabled(absl::string_view feature) const PURE;

  /**
   * Evaluate whether a connection-level runtime feature is enabled.
   * @param feature the runtime feature name.
   * @param stream_info StreamInfo providing connection-level context.
   * @return bool true if the feature is enabled.
   */
  virtual bool
  connectionRuntimeFeatureEnabled(absl::string_view feature,
                                  const StreamInfo::StreamInfo& stream_info) const PURE;

  /**
   * Evaluate whether a request-level runtime feature is enabled.
   * @param feature the runtime feature name.
   * @param stream_info StreamInfo providing request- and connection-level context.
   * @return bool true if the feature is enabled.
   */
  virtual bool requestRuntimeFeatureEnabled(absl::string_view feature,
                                            const StreamInfo::StreamInfo& stream_info) const PURE;

  /**
   * Called when a downstream connection is accepted, before any listener filter runs. A provider
   * can use this to set up the connection-level state that its evaluation methods read later, for
   * example by storing an object in the filter state of stream_info. The default implementation
   * does nothing.
   *
   * Information that listener filters detect, such as the requested server name on a TCP listener,
   * is not available yet. A connection that is handed off to another listener is reported again
   * with the StreamInfo it gets on that listener.
   * @param socket the socket of the accepted connection.
   * @param stream_info the connection-level StreamInfo.
   */
  virtual void onConnectionAccepted(const Network::ConnectionSocket& /*socket*/,
                                    StreamInfo::StreamInfo& /*stream_info*/) const {}

  /**
   * Called when the HTTP connection manager receives the headers of a downstream request, before
   * it validates or modifies the headers, selects a route, or runs HTTP filters. A provider can
   * use this to set up the request-level state that its evaluation methods read later, for example
   * by storing an object in the filter state of stream_info. The default implementation does
   * nothing.
   *
   * A request that is recreated, for example by an internal redirect, is reported again with the
   * StreamInfo of the new stream. Filter state that was stored with request life span on the
   * original stream is visible on the new one.
   *
   * Not called for a request that Envoy creates itself, for example the copy of a request made
   * for request mirroring. Such a request has a StreamInfo of its own.
   * @param request_headers the request headers as received from the codec.
   * @param stream_info the request-level StreamInfo.
   */
  virtual void onRequestHeaders(const Http::RequestHeaderMap& /*request_headers*/,
                                StreamInfo::StreamInfo& /*stream_info*/) const {}
};

using ProviderPtr = std::unique_ptr<Provider>;

/**
 * Implemented for each ExtensibleRuntime::Provider and registered via Registry::registerFactory or
 * the convenience class RegisterFactory.
 */
class ProviderFactory : public Config::TypedFactory {
public:
  ~ProviderFactory() override = default;

  /**
   * Create a particular ExtensibleRuntime::Provider implementation from a config proto.
   * @param config the custom configuration for this extensible runtime provider type.
   * @return ProviderPtr the initialized extensible runtime provider.
   */
  virtual ProviderPtr createProvider(const Protobuf::Message& config) PURE;

  std::string category() const override { return "envoy.extensible_runtime"; }
};

} // namespace ExtensibleRuntime
} // namespace Envoy
