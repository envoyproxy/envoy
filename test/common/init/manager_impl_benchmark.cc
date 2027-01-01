#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "source/common/init/manager_impl.h"
#include "source/common/init/target_impl.h"
#include "source/common/init/watcher_impl.h"
#include "source/common/memory/stats.h"

#include "test/benchmark/main.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "benchmark/benchmark.h"

namespace Envoy {
namespace Init {
namespace {

std::string makeManagerName(size_t target_len, int index) {
  const std::string suffix = absl::StrCat("_", index);
  if (target_len <= suffix.size() + 8) {
    return absl::StrCat("Cluster cluster", suffix);
  }
  static constexpr absl::string_view XdstpPrefix =
      "xdstp://traffic-director-global.xds.googleapis.com/envoy.config.cluster.v3.Cluster/";
  std::string name;
  name.reserve(target_len + 8);
  name.append("Cluster ");
  if (target_len > XdstpPrefix.size() + suffix.size()) {
    name.append(XdstpPrefix.data(), XdstpPrefix.size());
  } else {
    name.append("cluster_");
  }
  if (name.size() - 8 + suffix.size() < target_len) {
    name.append(target_len - (name.size() - 8) - suffix.size(), 'c');
  }
  name.append(suffix);
  return name;
}

// Measures steady-state post-init Init::ManagerImpl memory and init speed for zero-target and
// one-target managers, both with and without clearAfterInitialization().
// Note: managers.clear() runs inside PauseTiming() so bytes_per_manager reflects retained heap.
void bmInitManager(::benchmark::State& state) {
  const size_t name_len = static_cast<size_t>(state.range(0));
  const bool with_target = state.range(1) != 0;
  const bool clear_after_init = state.range(2) != 0;
  const int num_managers = benchmark::skipExpensiveBenchmarks() ? 50 : 1000;

  std::vector<std::string> names;
  names.reserve(num_managers);
  for (int i = 0; i < num_managers; ++i) {
    names.push_back(makeManagerName(name_len, i));
  }

  WatcherImpl watcher("bench_watcher", []() {});
  double last_bytes_per_manager = 0.0;
  for (auto _ : state) { // NOLINT: Silences warning about dead store
    state.PauseTiming();
    std::vector<std::unique_ptr<ManagerImpl>> managers;
    managers.reserve(num_managers);
    std::vector<std::unique_ptr<TargetImpl>> targets;
    if (with_target) {
      targets.reserve(num_managers);
      for (int i = 0; i < num_managers; ++i) {
        targets.push_back(std::make_unique<TargetImpl>("t", []() {}));
      }
    }
    const uint64_t start_mem = Memory::Stats::totalCurrentlyAllocated();
    state.ResumeTiming();

    for (int i = 0; i < num_managers; ++i) {
      auto mgr = std::make_unique<ManagerImpl>(names[i]);
      if (with_target) {
        mgr->add(*targets[i]);
      }
      mgr->initialize(watcher);
      if (with_target) {
        targets[i]->ready();
      }
      if (clear_after_init) {
        mgr->clearAfterInitialization();
      }
      managers.push_back(std::move(mgr));
    }

    state.PauseTiming();
    const uint64_t end_mem = Memory::Stats::totalCurrentlyAllocated();
    if (end_mem > start_mem) {
      last_bytes_per_manager = static_cast<double>(end_mem - start_mem) / num_managers;
    }
    managers.clear();
    targets.clear();
    state.ResumeTiming();
  }
  state.SetItemsProcessed(state.iterations() * num_managers);
  state.counters["bytes_per_manager"] = last_bytes_per_manager;
}
BENCHMARK(bmInitManager)
    ->Args({16, 0, 0})
    ->Args({16, 0, 1})
    ->Args({260, 0, 0})
    ->Args({260, 0, 1})
    ->Args({16, 1, 0})
    ->Args({16, 1, 1})
    ->Args({260, 1, 0})
    ->Args({260, 1, 1})
    ->Unit(::benchmark::kMicrosecond);

} // namespace
} // namespace Init
} // namespace Envoy
