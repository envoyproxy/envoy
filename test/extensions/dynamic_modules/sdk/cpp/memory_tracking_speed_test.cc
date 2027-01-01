// Measures what the memory tracking library adds to an allocation, against malloc and free of the
// same size. This binary links the library, so its operator new and delete are the tracked ones,
// over the malloc that the binary links, while a module inside Envoy runs over Envoy's. A module
// also reads the slot of its thread through the dynamic TLS model, such as __tls_get_addr on
// x86-64, which an executable does not.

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
  if (!envoy_dynamic_module_on_program_set_memory_limit(uint64_t{16} << 20)) {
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
BENCHMARK(bmMallocFree)->Arg(64)->Arg(4096)->Arg(16384)->ThreadRange(1, 8);

void bmTrackedNewDelete(benchmark::State& state) {
  const size_t size = static_cast<size_t>(state.range(0));
  for (auto _ : state) {
    void* memory = ::operator new(size);
    benchmark::DoNotOptimize(memory);
    ::operator delete(memory);
  }
}
BENCHMARK(bmTrackedNewDelete)->Arg(64)->Arg(4096)->Arg(16384)->ThreadRange(1, 8);
// A limit of 16 MiB makes a batch 2 KiB, so a slot keeps at most 4 KiB of credit after a free, and
// an allocation whose usable size is above that takes its credit from the shared pool and its free
// hands it back, which the default batch of 64 KiB does not. With glibc malloc, the usable sizes of
// 4 KiB and 16 KiB are 4104 and 16392 bytes, so both of those cases do.
BENCHMARK(bmTrackedNewDelete)
    ->Name("bmTrackedNewDeleteUnderLimit")
    ->Arg(64)
    ->Arg(4096)
    ->Arg(16384)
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
