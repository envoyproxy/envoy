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

#include "absl/strings/str_cat.h"
#include "benchmark/benchmark.h"
#include "tools/cpp/runfiles/runfiles.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace HttpFilters {
namespace {

// Creates one dynamic module HTTP filter per iteration and drives a whole stream through it, with
// a request body, request trailers, a response body and response trailers, so every hook the
// configuration keeps runs once. The module counts its hook calls, which are reported per stream
// as the `module_calls` counter, and a run whose count differs from `expected_calls` fails, so a
// configuration whose hooks were not disabled cannot pass for one whose hooks were.
void runStream(benchmark::State& state, const std::string& filter_config, uint64_t expected_calls,
               const std::string& language = "c") {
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
  auto dynamic_module =
      newDynamicModule(testSharedObjectPath("http_disabled_hooks", language), false);
  RELEASE_ASSERT(dynamic_module.ok(), std::string(dynamic_module.status().message()));
  auto stream_calls = dynamic_module.value()->getFunctionPointer<uint64_t (*)()>(
      "http_disabled_hooks_stream_calls");
  RELEASE_ASSERT(stream_calls.ok(), std::string(stream_calls.status().message()));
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

  const uint64_t calls_before = stream_calls.value()();
  uint64_t streams = 0;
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
    ++streams;
  }
  const uint64_t calls = stream_calls.value()() - calls_before;
  state.counters["module_calls"] =
      benchmark::Counter(static_cast<double>(calls), benchmark::Counter::kAvgIterations);
  // The benchmark main ignores an error a benchmark reports, so the check aborts to fail the run.
  RELEASE_ASSERT(calls == expected_calls * streams,
                 absl::StrCat("the module saw ", calls, " calls in ", streams, " streams, not ",
                              expected_calls, " per stream"));
}

// Every stream calls into the module to create the filter, for the request headers and to destroy
// the filter, and once more for each of the six hooks the configuration keeps.
constexpr uint64_t CallsWithEveryHookDisabled = 3;
constexpr uint64_t CallsWithNoHookDisabled = 9;

// The configuration disables all six hooks a configuration can disable, 63 being the OR of every
// envoy_dynamic_module_type_http_filter_skippable_hook bit.
void bmStreamDisablesEverySkippableHook(benchmark::State& state) {
  runStream(state, "63", CallsWithEveryHookDisabled);
}
BENCHMARK(bmStreamDisablesEverySkippableHook);

// The configuration disables no hook, as a filter that reads bodies does, which is what a module
// that never calls envoy_dynamic_module_callback_http_filter_config_disable_hooks gets.
void bmStreamDisablesNoHook(benchmark::State& state) {
  runStream(state, "0", CallsWithNoHookDisabled);
}
BENCHMARK(bmStreamDisablesNoHook);

// A Rust SDK module whose filters answer every hook with Continue and count the calls into them,
// and whose configuration disables all six hooks through EnvoyHttpFilterConfig::disable_hooks.
void bmRustStreamDisablesEverySkippableHook(benchmark::State& state) {
  runStream(state, "63", CallsWithEveryHookDisabled, "rust");
}
BENCHMARK(bmRustStreamDisablesEverySkippableHook);

// The same Rust SDK module, whose configuration disables no hook.
void bmRustStreamDisablesNoHook(benchmark::State& state) {
  runStream(state, "0", CallsWithNoHookDisabled, "rust");
}
BENCHMARK(bmRustStreamDisablesNoHook);

} // namespace
} // namespace HttpFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
