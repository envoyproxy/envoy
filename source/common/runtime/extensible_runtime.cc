#include "source/common/runtime/extensible_runtime.h"

#include "envoy/runtime/extensible_runtime.h"

#include "source/common/runtime/runtime_features.h"

#include "absl/flags/flag.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace ExtensibleRuntime {

bool runtimeFeatureEnabled(absl::string_view feature) {
  Provider* provider = ProviderSingleton::getExisting();
  if (provider != nullptr) {
    return provider->runtimeFeatureEnabled(feature);
  }
  return Runtime::runtimeFeatureEnabled(feature);
}

bool connectionRuntimeFeatureEnabled(absl::string_view feature,
                                     const StreamInfo::StreamInfo& stream_info) {
  Provider* provider = ProviderSingleton::getExisting();
  if (provider != nullptr) {
    return provider->connectionRuntimeFeatureEnabled(feature, stream_info);
  }
  return Runtime::runtimeFeatureEnabled(feature);
}

bool requestRuntimeFeatureEnabled(absl::string_view feature,
                                  const StreamInfo::StreamInfo& stream_info) {
  Provider* provider = ProviderSingleton::getExisting();
  if (provider != nullptr) {
    return provider->requestRuntimeFeatureEnabled(feature, stream_info);
  }
  return Runtime::runtimeFeatureEnabled(feature);
}

bool runtimeFeatureEnabled(const absl::Flag<bool>& flag, absl::string_view feature) {
  Provider* provider = ProviderSingleton::getExisting();
  if (provider != nullptr) {
    return provider->runtimeFeatureEnabled(feature);
  }
  return absl::GetFlag(flag);
}

bool connectionRuntimeFeatureEnabled(const absl::Flag<bool>& flag, absl::string_view feature,
                                     const StreamInfo::StreamInfo& stream_info) {
  Provider* provider = ProviderSingleton::getExisting();
  if (provider != nullptr) {
    return provider->connectionRuntimeFeatureEnabled(feature, stream_info);
  }
  return absl::GetFlag(flag);
}

bool requestRuntimeFeatureEnabled(const absl::Flag<bool>& flag, absl::string_view feature,
                                  const StreamInfo::StreamInfo& stream_info) {
  Provider* provider = ProviderSingleton::getExisting();
  if (provider != nullptr) {
    return provider->requestRuntimeFeatureEnabled(feature, stream_info);
  }
  return absl::GetFlag(flag);
}

void onConnectionAccepted(const Network::ConnectionSocket& socket,
                          StreamInfo::StreamInfo& stream_info) {
  Provider* provider = ProviderSingleton::getExisting();
  if (provider != nullptr) {
    provider->onConnectionAccepted(socket, stream_info);
  }
}

void onRequestHeaders(const Http::RequestHeaderMap& request_headers,
                      StreamInfo::StreamInfo& stream_info) {
  Provider* provider = ProviderSingleton::getExisting();
  if (provider != nullptr) {
    provider->onRequestHeaders(request_headers, stream_info);
  }
}

} // namespace ExtensibleRuntime
} // namespace Envoy
