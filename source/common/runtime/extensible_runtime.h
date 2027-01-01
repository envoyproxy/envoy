#pragma once

#include "envoy/runtime/extensible_runtime.h"

#include "source/common/singleton/threadsafe_singleton.h"

#include "absl/flags/flag.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace ExtensibleRuntime {

// Process-wide singleton holding the active ExtensibleRuntime::Provider configured in bootstrap,
// if any. When a provider is registered, the functions below evaluate features through it;
// otherwise they fall back to Runtime::runtimeFeatureEnabled().
//
// Because a provider's state can change during a connection or request, repeated calls with the
// same StreamInfo are not guaranteed to return the same value. As with
// Runtime::runtimeFeatureEnabled(), callers that need the same value across multiple calls should
// evaluate the feature once and store the result.
using ProviderSingleton = InjectableSingleton<Provider>;

// Evaluate whether a runtime feature is enabled without connection or request context.
bool runtimeFeatureEnabled(absl::string_view feature);

// Evaluate whether a connection-level runtime feature is enabled.
bool connectionRuntimeFeatureEnabled(absl::string_view feature,
                                     const StreamInfo::StreamInfo& stream_info);

// Evaluate whether a request-level runtime feature is enabled.
bool requestRuntimeFeatureEnabled(absl::string_view feature,
                                  const StreamInfo::StreamInfo& stream_info);

// Same as the functions above, for callers that already hold the flag of the feature, such as the
// breaking change macros in breaking_changes.h. When no provider is registered, the flag is read
// directly instead of being looked up by the feature name.
bool runtimeFeatureEnabled(const absl::Flag<bool>& flag, absl::string_view feature);
bool connectionRuntimeFeatureEnabled(const absl::Flag<bool>& flag, absl::string_view feature,
                                     const StreamInfo::StreamInfo& stream_info);
bool requestRuntimeFeatureEnabled(const absl::Flag<bool>& flag, absl::string_view feature,
                                  const StreamInfo::StreamInfo& stream_info);

// Notify the registered provider, if any, that a downstream connection has been accepted. Called
// before any listener filter runs.
void onConnectionAccepted(const Network::ConnectionSocket& socket,
                          StreamInfo::StreamInfo& stream_info);

// Notify the registered provider, if any, that the HTTP connection manager has received the headers
// of a downstream request. Called before the connection manager processes the headers.
void onRequestHeaders(const Http::RequestHeaderMap& request_headers,
                      StreamInfo::StreamInfo& stream_info);

} // namespace ExtensibleRuntime
} // namespace Envoy
