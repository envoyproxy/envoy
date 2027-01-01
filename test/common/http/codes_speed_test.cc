// Note: this should be run with --compilation_mode=opt, and would benefit from a
// quiescent system with disabled cstate power management.

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "envoy/config/metrics/v3/stats.pb.h"
#include "envoy/stats/stats.h"

#include "source/common/http/codes.h"
#include "source/common/stats/allocator.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/common/stats/symbol_table.h"
#include "source/common/stats/tag_producer_impl.h"
#include "source/common/stats/thread_local_store.h"

#include "benchmark/benchmark.h"

namespace Envoy {
namespace Http {

template <class SymbolTableClass> class CodeUtilitySpeedTest {
public:
  // ResponseStatInfo::prefix_ is left empty by the router, ext_authz and ratelimit; only the
  // router's alt-stat-prefix path supplies a non-empty one. Both shapes are benchmarked.
  explicit CodeUtilitySpeedTest(bool empty_prefix)
      : global_store_(symbol_table_), cluster_store_(symbol_table_),
        // Cluster stats are charged to a "cluster.<name>." scope in production.
        cluster_scope_(cluster_store_.createScope("cluster.test-cluster")),
        code_stats_(symbol_table_), pool_(symbol_table_), from_az_(pool_.add("from_az")),
        prefix_(empty_prefix ? Stats::StatName() : pool_.add("prefix")),
        req_vcluster_name_(pool_.add("req_vcluster_name")),
        test_cluster_(pool_.add("test-cluster")), test_vhost_(pool_.add("test-vhost")),
        to_az_(pool_.add("to_az")), vhost_name_(pool_.add("vhost_name")) {}

  void addResponse(uint64_t code, bool canary, bool internal_request,
                   Stats::StatName request_vhost_name = Stats::StatName(),
                   Stats::StatName request_vcluster_name = Stats::StatName(),
                   Stats::StatName request_route_name = Stats::StatName(),
                   Stats::StatName from_az = Stats::StatName(),
                   Stats::StatName to_az = Stats::StatName()) {
    Http::CodeStats::ResponseStatInfo info{*global_store_.rootScope(),
                                           *cluster_scope_,
                                           prefix_,
                                           code,
                                           internal_request,
                                           request_vhost_name,
                                           request_route_name,
                                           request_vcluster_name,
                                           from_az,
                                           to_az,
                                           canary};

    code_stats_.chargeResponseStat(info, false);
  }

  void addResponses() {
    addResponse(201, false, false);
    addResponse(301, false, true);
    addResponse(401, false, false);
    addResponse(501, false, true);
    addResponse(200, true, true);
    addResponse(300, false, false);
    Stats::StatName empty_stat_name;
    addResponse(500, true, false);
    addResponse(200, false, false, test_vhost_, test_cluster_);
    addResponse(200, false, false, empty_stat_name, empty_stat_name, from_az_, to_az_);
  }

  void responseTiming() {
    Stats::StatName empty_stat_name;
    Http::CodeStats::ResponseTimingInfo info{*global_store_.rootScope(),
                                             *cluster_scope_,
                                             prefix_,
                                             std::chrono::milliseconds(5),
                                             true,
                                             true,
                                             vhost_name_,
                                             empty_stat_name,
                                             req_vcluster_name_,
                                             from_az_,
                                             to_az_};
    code_stats_.chargeResponseTiming(info);
  }

  SymbolTableClass symbol_table_;
  Stats::IsolatedStoreImpl global_store_;
  Stats::IsolatedStoreImpl cluster_store_;
  Stats::ScopeSharedPtr cluster_scope_;
  Http::CodeStatsImpl code_stats_;
  Stats::StatNamePool pool_;
  const Stats::StatName from_az_;
  const Stats::StatName prefix_;
  const Stats::StatName req_vcluster_name_;
  const Stats::StatName test_cluster_;
  const Stats::StatName test_vhost_;
  const Stats::StatName to_az_;
  const Stats::StatName vhost_name_;
};

// Charges the response stats to a ThreadLocalStoreImpl as the server does, with a tagged cluster
// scope, in either the explicit-tags or the tag-extraction mode.
class StoreCodeStatsSpeedTest {
public:
  explicit StoreCodeStatsSpeedTest(bool explicit_tags)
      : alloc_(symbol_table_), store_(alloc_), pool_(symbol_table_), from_az_(pool_.add("from_az")),
        req_vcluster_name_(pool_.add("req_vcluster_name")),
        test_cluster_(pool_.add("test-cluster")), test_vhost_(pool_.add("test-vhost")),
        to_az_(pool_.add("to_az")), vhost_name_(pool_.add("vhost_name")) {
    store_.setTagProducer(Stats::TagProducerImpl::createTagProducer(
                              envoy::config::metrics::v3::StatsConfig(), Stats::TagVector())
                              .value());
    store_.setUseExplicitTags(explicit_tags);
    if (explicit_tags) {
      code_stats_ = std::make_unique<Http::TaggedCodeStatsImpl>(symbol_table_);
    } else {
      code_stats_ = std::make_unique<Http::CodeStatsImpl>(symbol_table_);
    }
    cluster_scope_ = store_.createScopeWithTaggedName(
        "cluster", {Stats::TagStringView{"envoy.cluster_name", "test-cluster"}},
        "cluster.test-cluster.");
  }

  void addResponse(uint64_t code, bool canary, bool internal_request,
                   Stats::StatName request_vhost_name = Stats::StatName(),
                   Stats::StatName request_vcluster_name = Stats::StatName(),
                   Stats::StatName from_az = Stats::StatName(),
                   Stats::StatName to_az = Stats::StatName()) {
    Http::CodeStats::ResponseStatInfo info{*store_.rootScope(),
                                           *cluster_scope_,
                                           Stats::StatName(),
                                           code,
                                           internal_request,
                                           request_vhost_name,
                                           Stats::StatName(),
                                           request_vcluster_name,
                                           from_az,
                                           to_az,
                                           canary};

    code_stats_->chargeResponseStat(info, false);
  }

  void addResponses() {
    addResponse(201, false, false);
    addResponse(301, false, true);
    addResponse(401, false, false);
    addResponse(501, false, true);
    addResponse(200, true, true);
    addResponse(300, false, false);
    addResponse(500, true, false);
    addResponse(200, false, false, test_vhost_, test_cluster_);
    addResponse(200, false, false, Stats::StatName(), Stats::StatName(), from_az_, to_az_);
  }

  void responseTiming() {
    Http::CodeStats::ResponseTimingInfo info{*store_.rootScope(),
                                             *cluster_scope_,
                                             Stats::StatName(),
                                             std::chrono::milliseconds(5),
                                             true,
                                             true,
                                             vhost_name_,
                                             Stats::StatName(),
                                             req_vcluster_name_,
                                             from_az_,
                                             to_az_};
    code_stats_->chargeResponseTiming(info);
  }

  Stats::SymbolTableImpl symbol_table_;
  Stats::Allocator alloc_;
  Stats::ThreadLocalStoreImpl store_;
  Stats::ScopeSharedPtr cluster_scope_;
  std::unique_ptr<Http::CodeStats> code_stats_;
  Stats::StatNamePool pool_;
  const Stats::StatName from_az_;
  const Stats::StatName req_vcluster_name_;
  const Stats::StatName test_cluster_;
  const Stats::StatName test_vhost_;
  const Stats::StatName to_az_;
  const Stats::StatName vhost_name_;
};

// The virtual cluster and the route a benchmarked request goes through, if any.
enum class VhostChildren { None, Route, RouteAndVirtualCluster };

// Charges the response stats to a ThreadLocalStoreImpl as the router does, in either the
// explicit-tags or the tag-extraction mode, for a request with no virtual cluster or route, with a
// route, or with a route and a virtual cluster. The caches of the virtual cluster and the route
// are passed as the router passes them; only the explicit-tags mode (TaggedCodeStatsImpl) uses
// them.
class VhostChildrenSpeedTest {
public:
  VhostChildrenSpeedTest(bool explicit_tags, VhostChildren children)
      : alloc_(symbol_table_), store_(alloc_), pool_(symbol_table_),
        vhost_(pool_.add("test-vhost")),
        vcluster_(children == VhostChildren::RouteAndVirtualCluster ? pool_.add("test-vcluster")
                                                                    : Stats::StatName()),
        route_(children != VhostChildren::None ? pool_.add("test-route") : Stats::StatName()),
        vcluster_cache_(store_.rootScope()), route_cache_(store_.rootScope()) {
    store_.setTagProducer(Stats::TagProducerImpl::createTagProducer(
                              envoy::config::metrics::v3::StatsConfig(), Stats::TagVector())
                              .value());
    store_.setUseExplicitTags(explicit_tags);
    if (explicit_tags) {
      code_stats_ = std::make_unique<Http::TaggedCodeStatsImpl>(symbol_table_);
    } else {
      code_stats_ = std::make_unique<Http::CodeStatsImpl>(symbol_table_);
    }
    cluster_scope_ = store_.createScopeWithTaggedName(
        "cluster", {Stats::TagStringView{"envoy.cluster_name", "test-cluster"}},
        "cluster.test-cluster.");
  }

  // Mostly response codes with a slot in the caches, and one without.
  void addResponses() {
    for (const uint64_t code : {200, 200, 200, 404, 503, 301}) {
      Http::CodeStats::ResponseStatInfo info{*store_.rootScope(),
                                             *cluster_scope_,
                                             Stats::StatName(),
                                             code,
                                             false,
                                             vhost_,
                                             vcluster_,
                                             route_,
                                             Stats::StatName(),
                                             Stats::StatName(),
                                             false};
      setCaches(info);
      code_stats_->chargeResponseStat(info, false);
    }
  }

  void responseTiming() {
    Http::CodeStats::ResponseTimingInfo info{*store_.rootScope(),
                                             *cluster_scope_,
                                             Stats::StatName(),
                                             std::chrono::milliseconds(5),
                                             false,
                                             false,
                                             vhost_,
                                             vcluster_,
                                             route_,
                                             Stats::StatName(),
                                             Stats::StatName()};
    setCaches(info);
    code_stats_->chargeResponseTiming(info);
  }

  template <class Info> void setCaches(Info& info) {
    info.request_vcluster_stats_cache_ = vcluster_.empty() ? nullptr : &vcluster_cache_;
    info.request_route_stats_cache_ = route_.empty() ? nullptr : &route_cache_;
  }

  Stats::SymbolTableImpl symbol_table_;
  Stats::Allocator alloc_;
  Stats::ThreadLocalStoreImpl store_;
  Stats::ScopeSharedPtr cluster_scope_;
  std::unique_ptr<Http::CodeStats> code_stats_;
  Stats::StatNamePool pool_;
  const Stats::StatName vhost_;
  const Stats::StatName vcluster_;
  const Stats::StatName route_;
  Http::CodeStatsCache vcluster_cache_;
  Http::CodeStatsCache route_cache_;
};

} // namespace Http
} // namespace Envoy

// Mirrors the router, ext_authz and ratelimit call shape: an empty ResponseStatInfo prefix.
// NOLINTNEXTLINE(readability-identifier-naming)
static void BM_AddResponsesRealSymtab(benchmark::State& state) {
  Envoy::Http::CodeUtilitySpeedTest<Envoy::Stats::SymbolTableImpl> context(true);

  for (auto _ : state) {
    UNREFERENCED_PARAMETER(_);
    context.addResponses();
  }
}
BENCHMARK(BM_AddResponsesRealSymtab);

// Mirrors the router's alt-stat-prefix call shape: a non-empty ResponseStatInfo prefix.
// NOLINTNEXTLINE(readability-identifier-naming)
static void BM_AddResponsesRealSymtabWithPrefix(benchmark::State& state) {
  Envoy::Http::CodeUtilitySpeedTest<Envoy::Stats::SymbolTableImpl> context(false);

  for (auto _ : state) {
    UNREFERENCED_PARAMETER(_);
    context.addResponses();
  }
}
BENCHMARK(BM_AddResponsesRealSymtabWithPrefix);

// NOLINTNEXTLINE(readability-identifier-naming)
static void BM_ResponseTimingRealSymtab(benchmark::State& state) {
  Envoy::Http::CodeUtilitySpeedTest<Envoy::Stats::SymbolTableImpl> context(true);

  for (auto _ : state) {
    UNREFERENCED_PARAMETER(_);
    context.responseTiming();
  }
}
BENCHMARK(BM_ResponseTimingRealSymtab);

// NOLINTNEXTLINE(readability-identifier-naming)
static void BM_ResponseTimingRealSymtabWithPrefix(benchmark::State& state) {
  Envoy::Http::CodeUtilitySpeedTest<Envoy::Stats::SymbolTableImpl> context(false);

  for (auto _ : state) {
    UNREFERENCED_PARAMETER(_);
    context.responseTiming();
  }
}
BENCHMARK(BM_ResponseTimingRealSymtabWithPrefix);

// NOLINTNEXTLINE(readability-identifier-naming)
static void BM_AddResponsesStoreTagExtraction(benchmark::State& state) {
  Envoy::Http::StoreCodeStatsSpeedTest context(false);

  for (auto _ : state) {
    UNREFERENCED_PARAMETER(_);
    context.addResponses();
  }
}
BENCHMARK(BM_AddResponsesStoreTagExtraction);

// NOLINTNEXTLINE(readability-identifier-naming)
static void BM_AddResponsesStoreExplicitTags(benchmark::State& state) {
  Envoy::Http::StoreCodeStatsSpeedTest context(true);

  for (auto _ : state) {
    UNREFERENCED_PARAMETER(_);
    context.addResponses();
  }
}
BENCHMARK(BM_AddResponsesStoreExplicitTags);

// NOLINTNEXTLINE(readability-identifier-naming)
static void BM_ResponseTimingStoreTagExtraction(benchmark::State& state) {
  Envoy::Http::StoreCodeStatsSpeedTest context(false);

  for (auto _ : state) {
    UNREFERENCED_PARAMETER(_);
    context.responseTiming();
  }
}
BENCHMARK(BM_ResponseTimingStoreTagExtraction);

// NOLINTNEXTLINE(readability-identifier-naming)
static void BM_ResponseTimingStoreExplicitTags(benchmark::State& state) {
  Envoy::Http::StoreCodeStatsSpeedTest context(true);

  for (auto _ : state) {
    UNREFERENCED_PARAMETER(_);
    context.responseTiming();
  }
}
BENCHMARK(BM_ResponseTimingStoreExplicitTags);

// Arguments: explicit tags (0 or 1), VhostChildren (0: none, 1: route, 2: route and virtual
// cluster).
static void vhostChildrenArgs(benchmark::internal::Benchmark* benchmark) {
  benchmark->ArgNames({"explicit_tags", "children"});
  for (const int64_t explicit_tags : {0, 1}) {
    for (const int64_t children : {0, 1, 2}) {
      benchmark->Args({explicit_tags, children});
    }
  }
}

// NOLINTNEXTLINE(readability-identifier-naming)
static void BM_VhostChildrenResponses(benchmark::State& state) {
  Envoy::Http::VhostChildrenSpeedTest context(
      state.range(0) != 0, static_cast<Envoy::Http::VhostChildren>(state.range(1)));

  for (auto _ : state) {
    UNREFERENCED_PARAMETER(_);
    context.addResponses();
  }
}
BENCHMARK(BM_VhostChildrenResponses)->Apply(vhostChildrenArgs);

// NOLINTNEXTLINE(readability-identifier-naming)
static void BM_VhostChildrenResponseTiming(benchmark::State& state) {
  Envoy::Http::VhostChildrenSpeedTest context(
      state.range(0) != 0, static_cast<Envoy::Http::VhostChildren>(state.range(1)));

  for (auto _ : state) {
    UNREFERENCED_PARAMETER(_);
    context.responseTiming();
  }
}
BENCHMARK(BM_VhostChildrenResponseTiming)->Apply(vhostChildrenArgs);
