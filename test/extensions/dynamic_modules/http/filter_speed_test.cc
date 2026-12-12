#include <memory>
#include <string>

#include "source/common/buffer/buffer_impl.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/extensions/dynamic_modules/dynamic_modules.h"
#include "source/extensions/filters/http/dynamic_modules/filter.h"
#include "source/extensions/filters/http/dynamic_modules/filter_config.h"

#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/environment.h"
#include "test/test_common/utility.h"

#include "benchmark/benchmark.h"
#include "tools/cpp/runfiles/runfiles.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace HttpFilters {
namespace {

// Creates one dynamic module HTTP filter per iteration and drives a whole stream through it, with
// a request body, request trailers, a response body and response trailers, so every per-stream
// hook runs once. When the module counts its hook calls, the calls per stream are reported as the
// `module_calls` counter.
void runStream(benchmark::State& state, const std::string& module_name,
               const std::string& filter_config, const std::string& language = "c") {
  // The benchmark main sets up no runfiles, so the test modules are found through TEST_SRCDIR,
  // which bazel test sets and a direct run of the binary sets to its runfiles directory. The
  // runfiles live for the whole process, since TestEnvironment keeps a pointer to them.
  static bazel::tools::cpp::runfiles::Runfiles* const runfiles = [] {
    std::string error;
    auto* created =
        bazel::tools::cpp::runfiles::Runfiles::CreateForTest(BAZEL_CURRENT_REPOSITORY, &error);
    RELEASE_ASSERT(created != nullptr, error);
    return created;
  }();
  TestEnvironment::setRunfiles(runfiles);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Stats::IsolatedStoreImpl stats_store;
  auto dynamic_module = newDynamicModule(testSharedObjectPath(module_name, language), false);
  RELEASE_ASSERT(dynamic_module.ok(), std::string(dynamic_module.status().message()));
  auto stream_calls =
      dynamic_module.value()->getFunctionPointer<uint64_t (*)()>("http_skipped_hooks_stream_calls");
  auto config = newDynamicModuleHttpFilterConfig(
      "speed_test", filter_config, DefaultMetricsNamespace, false,
      std::move(dynamic_module.value()), *stats_store.createScope(""), context);
  RELEASE_ASSERT(config.ok(), std::string(config.status().message()));

  Http::TestRequestHeaderMapImpl request_headers{
      {":method", "POST"}, {":path", "/upload"}, {":authority", "example.com"}};
  Http::TestRequestTrailerMapImpl request_trailers{{"request-checksum", "abc"}};
  Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  Http::TestResponseTrailerMapImpl response_trailers{{"grpc-status", "0"}};
  Buffer::OwnedImpl request_body("request body");
  Buffer::OwnedImpl response_body("response body");

  const uint64_t calls_before = stream_calls.ok() ? stream_calls.value()() : 0;
  for (auto _ : state) { // NOLINT
    auto filter =
        std::make_shared<DynamicModuleHttpFilter>(config.value(), stats_store.symbolTable(), 0);
    filter->initializeInModuleFilter();
    benchmark::DoNotOptimize(filter->decodeHeaders(request_headers, false));
    benchmark::DoNotOptimize(filter->decodeData(request_body, false));
    benchmark::DoNotOptimize(filter->decodeTrailers(request_trailers));
    benchmark::DoNotOptimize(filter->encodeHeaders(response_headers, false));
    benchmark::DoNotOptimize(filter->encodeData(response_body, false));
    benchmark::DoNotOptimize(filter->encodeTrailers(response_trailers));
    filter->onStreamComplete();
    filter->onDestroy();
  }
  if (stream_calls.ok()) {
    state.counters["module_calls"] =
        benchmark::Counter(static_cast<double>(stream_calls.value()() - calls_before),
                           benchmark::Counter::kAvgIterations);
  }
}

// The configuration asks Envoy to skip all six skippable hooks, 63 being the OR of every
// envoy_dynamic_module_type_http_filter_skippable_hook bit.
void bmStreamSkipsEverySkippableHook(benchmark::State& state) {
  runStream(state, "http_skipped_hooks", "63");
}
BENCHMARK(bmStreamSkipsEverySkippableHook);

// The configuration answers the query with no hook to skip, as a filter that reads bodies does.
void bmStreamSkipsNoHook(benchmark::State& state) { runStream(state, "http_skipped_hooks", "0"); }
BENCHMARK(bmStreamSkipsNoHook);

// The module does not export the query, as a module built before it existed.
void bmStreamWithoutSkippedHooksQuery(benchmark::State& state) { runStream(state, "no_op", ""); }
BENCHMARK(bmStreamWithoutSkippedHooksQuery);

// A Rust SDK module whose filters answer every hook with Continue and count the calls into them,
// and whose configuration skips all six skippable hooks through HttpFilterConfig::skipped_hooks.
void bmRustStreamSkipsEverySkippableHook(benchmark::State& state) {
  runStream(state, "http_skipped_hooks", "63", "rust");
}
BENCHMARK(bmRustStreamSkipsEverySkippableHook);

} // namespace
} // namespace HttpFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
