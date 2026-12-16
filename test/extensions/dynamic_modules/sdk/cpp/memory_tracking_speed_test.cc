// Measures what the memory tracking library adds to an allocation, against malloc and free of the
// same size. This binary links the library, so its operator new and delete are the tracked ones.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>

#include "source/extensions/dynamic_modules/abi/abi.h"

#include "benchmark/benchmark.h"

// The library logs through this callback, which the benchmark does not read.
extern "C" void envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level,
                                                     envoy_dynamic_module_type_module_buffer,
                                                     envoy_dynamic_module_type_module_buffer,
                                                     uint32_t) {}

namespace Envoy {
namespace DynamicModules {
namespace {

void setLimit(const benchmark::State&) {
  if (!envoy_dynamic_module_on_program_set_memory_limit(uint64_t{1} << 30)) {
    std::abort();
  }
}

void removeLimit(const benchmark::State&) {
  if (!envoy_dynamic_module_on_program_set_memory_limit(0)) {
    std::abort();
  }
}

void bmMallocFree(benchmark::State& state) {
  const size_t size = static_cast<size_t>(state.range(0));
  for (auto _ : state) {
    void* memory = std::malloc(size);
    benchmark::DoNotOptimize(memory);
    std::free(memory);
  }
}
BENCHMARK(bmMallocFree)->Arg(64)->Arg(4096)->ThreadRange(1, 8);

void bmTrackedNewDelete(benchmark::State& state) {
  const size_t size = static_cast<size_t>(state.range(0));
  for (auto _ : state) {
    void* memory = ::operator new(size);
    benchmark::DoNotOptimize(memory);
    ::operator delete(memory);
  }
}
BENCHMARK(bmTrackedNewDelete)->Arg(64)->Arg(4096)->ThreadRange(1, 8);
// Under a limit every reservation of credit checks it.
BENCHMARK(bmTrackedNewDelete)
    ->Name("bmTrackedNewDeleteUnderLimit")
    ->Arg(64)
    ->Arg(4096)
    ->ThreadRange(1, 8)
    ->Setup(setLimit)
    ->Teardown(removeLimit);

} // namespace
} // namespace DynamicModules
} // namespace Envoy

// The benchmark test wrapper passes Envoy's own flags too, which this main leaves unparsed.
int main(int argc, char** argv) {
  benchmark::Initialize(&argc, argv);
  benchmark::RunSpecifiedBenchmarks();
  benchmark::Shutdown();
  return 0;
}
