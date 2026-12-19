#pragma once

#include "envoy/router/context.h"
#include "envoy/router/router.h"
#include "envoy/stats/stats_macros.h"

#include "source/common/common/assert.h"
#include "source/common/http/codes.h"

namespace Envoy {
namespace Router {

/**
 * All router filter stats. @see stats_macros.h
 */
#define ALL_ROUTER_STATS(COUNTER, GAUGE, HISTOGRAM, TEXT_READOUT, STATNAME)                        \
  COUNTER(no_cluster)                                                                              \
  COUNTER(no_route)                                                                                \
  COUNTER(passthrough_internal_redirect_bad_location)                                              \
  COUNTER(passthrough_internal_redirect_no_route)                                                  \
  COUNTER(passthrough_internal_redirect_predicate)                                                 \
  COUNTER(passthrough_internal_redirect_too_many_redirects)                                        \
  COUNTER(passthrough_internal_redirect_unsafe_scheme)                                             \
  COUNTER(rq_direct_response)                                                                      \
  COUNTER(rq_overload_local_reply)                                                                 \
  COUNTER(rq_redirect)                                                                             \
  COUNTER(rq_reset_after_downstream_response_started)                                              \
  COUNTER(rq_total)                                                                                \
  STATNAME(retry)

MAKE_STAT_NAMES_STRUCT(StatNames, ALL_ROUTER_STATS);

/**
 * Captures router-related structures with cardinality of one per server.
 */
class ContextImpl : public Context {
public:
  explicit ContextImpl(Stats::SymbolTable& symbol_table);
  ~ContextImpl() override = default;

  const StatNames& statNames() const override { return stat_names_; }
  const VirtualClusterStatNames& virtualClusterStatNames() const override {
    return virtual_cluster_stat_names_;
  }
  const RouteStatNames& routeStatNames() const override { return route_stat_names_; }
  GenericConnPoolFactory& genericConnPoolFactory() override {
    ASSERT(generic_conn_pool_factory_ != nullptr);
    return *generic_conn_pool_factory_;
  }

private:
  const StatNames stat_names_;
  const RouteStatNames route_stat_names_;
  const VirtualClusterStatNames virtual_cluster_stat_names_;
  GenericConnPoolFactory* generic_conn_pool_factory_;
};

class RouteStatsContextImpl : public RouteStatsContext {
public:
  RouteStatsContextImpl(Stats::ScopeSharedPtr scope, const RouteStatNames& route_stat_names,
                        const Stats::StatName& vhost_stat_name, const std::string& stat_prefix);

  ~RouteStatsContextImpl() override = default;

  Stats::StatName statName() const override { return route_stat_name_; }
  const RouteStats& stats() const override { return route_stats_; }
  Http::CodeStatsCache& codeStatsCache() const override { return code_stats_cache_; }

private:
  const Stats::StatNameManagedStorage route_stat_name_storage_;
  // The shared scope that owns the stats, retained because a route can outlive the route
  // configuration across a config swap.
  Stats::ScopeSharedPtr scope_;
  Stats::StatName route_stat_name_;
  RouteStats route_stats_;
  mutable Http::CodeStatsCache code_stats_cache_{scope_};
};

} // namespace Router
} // namespace Envoy
