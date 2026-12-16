#include <memory>
#include <string>
#include <vector>

#include "envoy/stream_info/filter_state.h"

#include "source/common/http/filter_manager.h"
#include "source/common/network/upstream_server_name.h"
#include "source/common/stream_info/filter_state_impl.h"

#include "benchmark/benchmark.h"

namespace Envoy {
namespace StreamInfo {
namespace {

class SimpleType : public FilterState::Object {
public:
  SimpleType(int value) : value_(value) {}
  int access() const { return value_; }

private:
  int value_;
};

static void BM_FilterStateStringLookup(benchmark::State& state) {
  FilterStateImpl filter_state(FilterState::LifeSpan::FilterChain);
  const std::string name = "my_custom_key";
  filter_state.setData(name, std::make_shared<SimpleType>(42), FilterState::LifeSpan::FilterChain);

  for (auto _ : state) {
    auto* obj = filter_state.getDataReadOnly<SimpleType>(name);
    benchmark::DoNotOptimize(obj);
  }
}
BENCHMARK(BM_FilterStateStringLookup);

static void BM_FilterStateIndexedLookup(benchmark::State& state) {
  FilterStateImpl filter_state(FilterState::LifeSpan::FilterChain);
  filter_state.setIndexedData<FilterStateIndex::LocalReplyOwner>(
      std::make_shared<Http::LocalReplyOwnerObject>("my_filter"),
      FilterState::LifeSpan::FilterChain);

  for (auto _ : state) {
    auto* obj = filter_state.getIndexedDataReadOnly<FilterStateIndex::LocalReplyOwner>();
    benchmark::DoNotOptimize(obj);
  }
}
BENCHMARK(BM_FilterStateIndexedLookup);

static void BM_FilterStateStringCycle(benchmark::State& state) {
  const std::string name = "envoy.filters.network.http_connection_manager.local_reply_owner";
  for (auto _ : state) {
    FilterStateImpl filter_state(FilterState::LifeSpan::FilterChain);
    filter_state.setData(name, std::make_shared<Http::LocalReplyOwnerObject>("my_filter"),
                         FilterState::LifeSpan::FilterChain);
    auto* obj = filter_state.getDataReadOnly<Http::LocalReplyOwnerObject>(name);
    benchmark::DoNotOptimize(obj);
  }
}
BENCHMARK(BM_FilterStateStringCycle);

// As BM_FilterStateStringCycle, but with keys that have no index, so that they are stored in the
// string-keyed map; the HCM's per-connection proxy protocol state is one such key.
static void BM_FilterStateUnindexedCycle(benchmark::State& state) {
  std::vector<std::string> names;
  for (int64_t i = 0; i < state.range(0); i++) {
    names.push_back("my_custom_key_" + std::to_string(i));
  }
  for (auto _ : state) {
    FilterStateImpl filter_state(FilterState::LifeSpan::FilterChain);
    for (const auto& name : names) {
      filter_state.setData(name, std::make_shared<SimpleType>(42),
                           FilterState::LifeSpan::FilterChain);
    }
    for (const auto& name : names) {
      benchmark::DoNotOptimize(filter_state.getDataReadOnly<SimpleType>(name));
    }
  }
}
BENCHMARK(BM_FilterStateUnindexedCycle)->Arg(1)->Arg(4);

static void BM_FilterStateIndexedCycle(benchmark::State& state) {
  for (auto _ : state) {
    FilterStateImpl filter_state(FilterState::LifeSpan::FilterChain);
    filter_state.setIndexedData<FilterStateIndex::LocalReplyOwner>(
        std::make_shared<Http::LocalReplyOwnerObject>("my_filter"),
        FilterState::LifeSpan::FilterChain);
    auto* obj = filter_state.getIndexedDataReadOnly<FilterStateIndex::LocalReplyOwner>();
    benchmark::DoNotOptimize(obj);
  }
}
BENCHMARK(BM_FilterStateIndexedCycle);

static void BM_FilterStateStringComparisonPenalty(benchmark::State& state) {
  FilterStateImpl filter_state(FilterState::LifeSpan::FilterChain);
  // "envoy.network.upstream_server_name" is an indexed key (34 chars).
  // "envoy.network.upstream_server_namx" is a custom string key (34 chars) differing only in the
  // last char.
  const std::string custom_key = "envoy.network.upstream_server_namx";
  filter_state.setData(custom_key, std::make_shared<SimpleType>(42),
                       FilterState::LifeSpan::FilterChain);

  for (auto _ : state) {
    auto* obj = filter_state.getDataReadOnly<SimpleType>(custom_key);
    benchmark::DoNotOptimize(obj);
  }
}
BENCHMARK(BM_FilterStateStringComparisonPenalty);

static void BM_FilterStateIndexedUpstreamServerNameLookup(benchmark::State& state) {
  FilterStateImpl filter_state(FilterState::LifeSpan::FilterChain);
  // "envoy.network.upstream_server_name" is resolved in O(1) via its index without string lookup
  filter_state.setIndexedData<FilterStateIndex::UpstreamServerName>(
      std::make_shared<Network::UpstreamServerName>("example.com"),
      FilterState::LifeSpan::FilterChain);

  for (auto _ : state) {
    auto* obj = filter_state.getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>();
    benchmark::DoNotOptimize(obj);
  }
}
BENCHMARK(BM_FilterStateIndexedUpstreamServerNameLookup);

static void BM_FilterStateThreeLevelWellKnownKeyNameMiss(benchmark::State& state) {
  // Models an HTTP stream's three-level FilterState hierarchy (FilterChain -> Request ->
  // Connection) when looking up an unset well-known indexed key by name.
  auto connection_state = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Connection);
  FilterStateImpl stream_state(connection_state, FilterState::LifeSpan::FilterChain);
  const absl::string_view key = Network::UpstreamServerName::key();

  for (auto _ : state) {
    auto* obj = stream_state.getDataReadOnlyGeneric(key);
    benchmark::DoNotOptimize(obj);
  }
}
BENCHMARK(BM_FilterStateThreeLevelWellKnownKeyNameMiss);

static void BM_FilterStateThreeLevelIndexedMiss(benchmark::State& state) {
  auto connection_state = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Connection);
  FilterStateImpl stream_state(connection_state, FilterState::LifeSpan::FilterChain);

  for (auto _ : state) {
    auto* obj = stream_state.getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>();
    benchmark::DoNotOptimize(obj);
  }
}
BENCHMARK(BM_FilterStateThreeLevelIndexedMiss);

static void BM_FilterStateThreeLevelIndexedHit(benchmark::State& state) {
  auto connection_state = std::make_shared<FilterStateImpl>(FilterState::LifeSpan::Connection);
  connection_state->setIndexedData<FilterStateIndex::UpstreamServerName>(
      std::make_shared<Network::UpstreamServerName>("example.com"),
      FilterState::LifeSpan::Connection);
  FilterStateImpl stream_state(connection_state, FilterState::LifeSpan::FilterChain);

  for (auto _ : state) {
    auto* obj = stream_state.getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>();
    benchmark::DoNotOptimize(obj);
  }
}
BENCHMARK(BM_FilterStateThreeLevelIndexedHit);

static void BM_FilterStateIndexedFallbackLookup(benchmark::State& state) {
  // Models a well-known key written via by-name setData() (unmarked slot) and read via the
  // compile-time typed indexed getter, exercising the dynamic_cast fallback path.
  FilterStateImpl filter_state(FilterState::LifeSpan::FilterChain);
  filter_state.setData(Network::UpstreamServerName::key(),
                       std::make_shared<Network::UpstreamServerName>("example.com"),
                       FilterState::LifeSpan::FilterChain);

  for (auto _ : state) {
    auto* obj = filter_state.getIndexedDataReadOnly<FilterStateIndex::UpstreamServerName>();
    benchmark::DoNotOptimize(obj);
  }
}
BENCHMARK(BM_FilterStateIndexedFallbackLookup);

} // namespace
} // namespace StreamInfo
} // namespace Envoy
