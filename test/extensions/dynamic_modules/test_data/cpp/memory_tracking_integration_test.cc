#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include "source/extensions/dynamic_modules/sdk/cpp/sdk.h"

namespace Envoy {
namespace DynamicModules {

namespace {

// The memory retained by the module until a request releases it. Only the one worker thread of the
// test server touches it.
std::vector<std::unique_ptr<char[]>> retained;

} // namespace

// Retains the number of bytes in the x-retain-bytes request header, releases all the retained
// memory when the x-release request header is present, and replies without an upstream. A
// retention that the memory limit refuses is replied to with a 507. The x-retain-bytes-throwing
// request header retains with the throwing operator new, so a refusal fails the hook instead.
class MemoryFilter : public HttpFilter {
public:
  explicit MemoryFilter(HttpFilterHandle& handle) : handle_(handle) {}

  HeadersStatus onRequestHeaders(HeaderMap& headers, bool) override {
    const auto retain_bytes = headers.getOne("x-retain-bytes");
    if (!retain_bytes.empty()) {
      const size_t bytes = std::stoull(std::string(retain_bytes));
      std::unique_ptr<char[]> memory(new (std::nothrow) char[bytes]);
      if (memory == nullptr) {
        handle_.sendLocalResponse(507, {}, "", "");
        return HeadersStatus::Stop;
      }
      std::memset(memory.get(), 1, bytes);
      retained.push_back(std::move(memory));
    }
    const auto throwing_retain_bytes = headers.getOne("x-retain-bytes-throwing");
    if (!throwing_retain_bytes.empty()) {
      const size_t bytes = std::stoull(std::string(throwing_retain_bytes));
      std::unique_ptr<char[]> memory(new char[bytes]);
      std::memset(memory.get(), 1, bytes);
      retained.push_back(std::move(memory));
    }
    if (!headers.getOne("x-release").empty()) {
      retained.clear();
    }
    handle_.sendLocalResponse(200, {}, "", "");
    return HeadersStatus::Stop;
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
};

class MemoryFilterFactory : public HttpFilterFactory {
public:
  std::unique_ptr<HttpFilter> create(HttpFilterHandle& handle) override {
    return std::make_unique<MemoryFilter>(handle);
  }
};

class MemoryFilterConfigFactory : public HttpFilterConfigFactory {
public:
  std::unique_ptr<HttpFilterFactory> create(HttpFilterConfigHandle&, std::string_view) override {
    return std::make_unique<MemoryFilterFactory>();
  }
};

REGISTER_HTTP_FILTER_CONFIG_FACTORY(MemoryFilterConfigFactory, "memory");

} // namespace DynamicModules
} // namespace Envoy
