// An HTTP filter module built with the C++ SDK that counts the calls Envoy makes into its
// per-stream event hooks. The filter config is a comma separated list of sets of hooks, each a
// decimal number or the name of one SkippableHttpFilterHook value, and the configuration passes
// each set to HttpFilterConfigHandle::disableHooks in turn while it is created.

#include <charconv>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

#include "source/extensions/dynamic_modules/sdk/cpp/sdk.h"

namespace Envoy {
namespace DynamicModules {
namespace {

// Calls into the six hooks a configuration can disable.
uint64_t skippable_hook_calls = 0;
// What HttpFilterConfigHandle::disableHooks returned to the last call of the last configuration
// this module created.
bool last_disable_hooks_result = false;

std::optional<uint64_t> parseHooks(std::string_view text) {
  if (text == "RequestBody") {
    return SkippableHttpFilterHook::RequestBody;
  }
  if (text == "RequestTrailers") {
    return SkippableHttpFilterHook::RequestTrailers;
  }
  if (text == "ResponseHeaders") {
    return SkippableHttpFilterHook::ResponseHeaders;
  }
  if (text == "ResponseBody") {
    return SkippableHttpFilterHook::ResponseBody;
  }
  if (text == "ResponseTrailers") {
    return SkippableHttpFilterHook::ResponseTrailers;
  }
  if (text == "StreamComplete") {
    return SkippableHttpFilterHook::StreamComplete;
  }
  uint64_t hooks = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), hooks);
  if (error != std::errc() || end != text.data() + text.size()) {
    return std::nullopt;
  }
  return hooks;
}

class DisabledHooksFilter : public HttpFilter {
public:
  HeadersStatus onRequestHeaders(HeaderMap&, bool) override { return HeadersStatus::Continue; }
  BodyStatus onRequestBody(BodyBuffer&, bool) override {
    skippable_hook_calls++;
    return BodyStatus::Continue;
  }
  TrailersStatus onRequestTrailers(HeaderMap&) override {
    skippable_hook_calls++;
    return TrailersStatus::Continue;
  }
  HeadersStatus onResponseHeaders(HeaderMap&, bool) override {
    skippable_hook_calls++;
    return HeadersStatus::Continue;
  }
  BodyStatus onResponseBody(BodyBuffer&, bool) override {
    skippable_hook_calls++;
    return BodyStatus::Continue;
  }
  TrailersStatus onResponseTrailers(HeaderMap&) override {
    skippable_hook_calls++;
    return TrailersStatus::Continue;
  }
  void onStreamComplete() override { skippable_hook_calls++; }
  void onDestroy() override {}
};

class DisabledHooksFilterFactory : public HttpFilterFactory {
public:
  std::unique_ptr<HttpFilter> create(HttpFilterHandle&) override {
    return std::make_unique<DisabledHooksFilter>();
  }
};

class DisabledHooksConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle& handle,
                                            std::string_view config) override {
    while (true) {
      const size_t comma = config.find(',');
      const std::optional<uint64_t> hooks = parseHooks(config.substr(0, comma));
      if (!hooks.has_value()) {
        return nullptr;
      }
      last_disable_hooks_result = handle.disableHooks(*hooks);
      if (comma == std::string_view::npos) {
        break;
      }
      config.remove_prefix(comma + 1);
    }
    return std::make_unique<DisabledHooksFilterFactory>();
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(DisabledHooksConfigFactory, "disabled_hooks");

} // namespace
} // namespace DynamicModules
} // namespace Envoy

// The tests read the counter and the result through the module handle.
extern "C" uint64_t http_disabled_hooks_skippable_calls() {
  return Envoy::DynamicModules::skippable_hook_calls;
}
extern "C" bool http_disabled_hooks_last_disable_result() {
  return Envoy::DynamicModules::last_disable_hooks_result;
}
