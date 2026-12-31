#include "source/server/admin/stats_request.h"

#include <type_traits>
#include <utility>
#include <vector>

#include "source/common/upstream/host_utility.h"

#ifdef ENVOY_ADMIN_HTML
#include "source/server/admin/stats_html_render.h"
#endif

namespace Envoy {
namespace Server {

StatsRequest::StatsRequest(Stats::Store& stats, const StatsParams& params,
                           const Upstream::ClusterManager& cluster_manager,
                           UrlHandlerFn url_handler_fn)
    : params_(params), stats_(stats), cluster_manager_(cluster_manager),
      url_handler_fn_(url_handler_fn) {
  switch (params_.type_) {
  case StatsType::TextReadouts:
  case StatsType::All:
    phase_ = Phase::TextReadouts;
    break;
  case StatsType::Counters:
  case StatsType::Gauges:
    phase_ = Phase::CountersAndGauges;
    break;
  case StatsType::Histograms:
    phase_ = Phase::Histograms;
    break;
  }
}

Http::Code StatsRequest::start(Http::ResponseHeaderMap& response_headers) {
  switch (params_.format_) {
  case StatsFormat::Json:
    render_ = std::make_unique<StatsJsonRender>(response_headers, response_, params_);
    break;
  case StatsFormat::Text:
    render_ = std::make_unique<StatsTextRender>(params_);
    break;
#ifdef ENVOY_ADMIN_HTML
  case StatsFormat::ActiveHtml:
  case StatsFormat::Html: {
    auto html_render = std::make_unique<StatsHtmlRender>(response_headers, response_, params_);
    html_render->setupStatsPage(url_handler_fn_(), params_, response_);
    render_ = std::move(html_render);
    if (params_.format_ == StatsFormat::ActiveHtml) {
      return Http::Code::OK;
    }
    break;
  }
#endif
  case StatsFormat::Prometheus:
    // TODO(#16139): once Prometheus shares this algorithm here, this becomes a legitimate choice.
    IS_ENVOY_BUG("reached Prometheus case in switch unexpectedly");
    return Http::Code::BadRequest;
  }

  startPhase();
  return Http::Code::OK;
}

bool StatsRequest::nextChunk(Buffer::Instance& response) {
  if (response_.length() > 0) {
    ASSERT(response.length() == 0);
    response.move(response_);
    ASSERT(response_.length() == 0);
  }

  // nextChunk's contract is to add up to chunk_size_ additional bytes. The
  // caller is not required to drain the bytes after each call to nextChunk.
  const uint64_t starting_response_length = response.length();
  while (response.length() - starting_response_length < chunk_size_) {
    while (stat_map_.empty()) {
      if (params_.type_ != StatsType::All) {
        if (phase_ == Phase::CountersAndGauges) {
          // In the case of filtering by type, we need to call this before checking for
          // no stats in the phase, and then after that this function returns without the normal
          // advancing to the next phase.
          renderPerHostMetrics(response);
        }

        if (phase_stat_count_ == 0) {
          render_->noStats(response, phase_string_);
        }

        render_->finalize(response);
        return false;
      }

      if (phase_stat_count_ == 0) {
        render_->noStats(response, phase_string_);
      }

      phase_stat_count_ = 0;
      switch (phase_) {
      case Phase::TextReadouts:
        phase_ = Phase::CountersAndGauges;
        phase_string_ = "Counters and Gauges";
        startPhase();
        break;
      case Phase::CountersAndGauges:
        renderPerHostMetrics(response);

        phase_ = Phase::Histograms;
        phase_string_ = "Histograms";
        startPhase();
        break;
      case Phase::Histograms:
        render_->finalize(response);
        return false;
      }
    }

    auto iter = stat_map_.begin();
    StatOrScopes variant = std::move(iter->second);
    StatOrScopesIndex index = static_cast<StatOrScopesIndex>(variant.index());
    switch (index) {
    case StatOrScopesIndex::Scopes:
      // Erase the current element before adding new ones, as absl::btree_map
      // does not have stable iterators. When we hit leaf stats we will erase
      // second, so that we can use the name held as a map key, and don't need
      // to re-serialize the name from the symbol table.
      stat_map_.erase(iter);
      populateStatsForCurrentPhase(std::move(absl::get<ScopeVec>(variant)));
      break;
    case StatOrScopesIndex::TextReadout:
      renderStat(iter->first, response, absl::get<StatEntry<Stats::TextReadout>>(variant));
      stat_map_.erase(iter);
      releaseStat(absl::get<StatEntry<Stats::TextReadout>>(variant).scopes_);
      ++phase_stat_count_;
      break;
    case StatOrScopesIndex::Counter:
      renderStat(iter->first, response, absl::get<StatEntry<Stats::Counter>>(variant));
      stat_map_.erase(iter);
      releaseStat(absl::get<StatEntry<Stats::Counter>>(variant).scopes_);
      ++phase_stat_count_;
      break;
    case StatOrScopesIndex::Gauge:
      renderStat(iter->first, response, absl::get<StatEntry<Stats::Gauge>>(variant));
      stat_map_.erase(iter);
      releaseStat(absl::get<StatEntry<Stats::Gauge>>(variant).scopes_);
      ++phase_stat_count_;
      break;
    case StatOrScopesIndex::Histogram: {
      const auto& entry = absl::get<StatEntry<Stats::Histogram>>(variant);
      auto parent_histogram = dynamic_cast<Stats::ParentHistogram*>(entry.stat_);
      if (parent_histogram != nullptr) {
        render_->generate(response, iter->first, *parent_histogram);
        ++phase_stat_count_;
      }
      stat_map_.erase(iter);
      releaseStat(entry.scopes_);
      break;
    }
    }
  }
  return true;
}

void StatsRequest::startPhase() {
  ASSERT(stat_map_.empty());

  // The stats of the previous phase have all been rendered, so none are held.
  ASSERT(expanded_scopes_.empty());

#ifdef ENVOY_ADMIN_HTML
  // In this format the browser fetches the stats itself, so the page does not include them.
  if (params_.format_ == StatsFormat::ActiveHtml) {
    return;
  }
#endif

  // Insert all the scopes in the alphabetically ordered map. As we iterate
  // through the map we'll erase the scopes and replace them with the stats held
  // in the scopes.
  //
  // The scopes are listed again for each phase, so that a scope is held only
  // until its stats for the current phase are rendered. A scope that is deleted
  // or created during the request can thus appear in only some of the phases.
  stats_.forEachScope(nullptr, [this](const Stats::Scope& scope) {
    StatOrScopes& variant = stat_map_[stats_.symbolTable().toString(scope.prefix())];
    if (variant.index() == absl::variant_npos) {
      variant = ScopeVec();
    }
    absl::get<ScopeVec>(variant).emplace_back(scope.getConstShared());
  });
}

void StatsRequest::populateStatsForCurrentPhase(ScopeVec&& scope_vec) {
  const auto scopes = expanded_scopes_.emplace(expanded_scopes_.end());
  scopes->scopes_ = std::move(scope_vec);
  // Count this function as a pending stat, so that the scopes are not dropped while it adds stats.
  ++scopes->pending_stats_;
  switch (phase_) {
  case Phase::TextReadouts:
    populateStatsFromScopes<Stats::TextReadout>(scopes);
    break;
  case Phase::CountersAndGauges:
    if (params_.type_ != StatsType::Gauges) {
      populateStatsFromScopes<Stats::Counter>(scopes);
    }
    if (params_.type_ != StatsType::Counters) {
      populateStatsFromScopes<Stats::Gauge>(scopes);
    }
    break;
  case Phase::Histograms:
    populateStatsFromScopes<Stats::Histogram>(scopes);
    break;
  }
  releaseStat(scopes);
}

void StatsRequest::releaseStat(ExpandedScopesList::iterator scopes) {
  ASSERT(scopes->pending_stats_ > 0);
  if (--scopes->pending_stats_ == 0) {
    expanded_scopes_.erase(scopes);
  }
}

template <class StatType>
void StatsRequest::populateStatsFromScopes(ExpandedScopesList::iterator scopes) {
  // Entries of `stat_map_` replaced below. `Scope::iterate()` can hold the store's lock, and
  // destroying a scope takes it, so any scopes they hold are dropped only after iterating.
  std::vector<StatOrScopes> replaced;

  // Adds a stat to `stat_map_`, returning whether it is newly pointed to.
  auto add_stat = [this, scopes, &replaced](StatType& stat) -> bool {
    if (!params_.shouldShowMetricWithoutFilter(stat)) {
      return false;
    }

    // Capture the name if we did not early-exit due to used_only -- we'll use
    // the name for both filtering and for capturing the stat in the map.
    // stat->name() takes a symbol table lock and builds a string, so we only
    // want to call it once.
    //
    // Differs in that Prometheus only uses stat->name() for filtering, not
    // rendering, so it only grabs the name if there's a filter.
    std::string name = stat.name();
    if (params_.re2_filter_ && !params_.shouldShowMetricName(name)) {
      return false;
    }
    // Scopes with the same prefix share their stats, so a stat can be visited once per scope. A
    // different entry of the same name is replaced.
    const StatEntry<StatType> entry{&stat, scopes};
    auto [iter, inserted] = stat_map_.try_emplace(name, entry);
    if (!inserted) {
      const auto* existing = absl::get_if<StatEntry<StatType>>(&iter->second);
      if (existing != nullptr && existing->stat_ == &stat) {
        return false;
      }
      replaced.push_back(std::move(iter->second));
      iter->second = entry;
    }
    ++scopes->pending_stats_;
    return true;
  };
  // `stat_map_` keeps only pointers to the stats. Their scopes keep them alive, unless the scope is
  // evictable, in which case eviction between chunks could free them before they are rendered.
  for (const Stats::ConstScopeSharedPtr& scope : scopes->scopes_) {
    if (scope->evictable()) {
      scopes->held_stats_.add<StatType>(*scope, add_stat);
    } else {
      scope->iterate(Stats::IterateFn<StatType>([&add_stat](StatType& stat) -> bool {
        add_stat(stat);
        return true;
      }));
    }
  }

  for (const StatOrScopes& variant : replaced) {
    absl::visit(
        [this](const auto& entry) {
          if constexpr (!std::is_same_v<std::decay_t<decltype(entry)>, ScopeVec>) {
            releaseStat(entry.scopes_);
          }
        },
        variant);
  }
}

void StatsRequest::renderPerHostMetrics(Buffer::Instance& response) {
  // This code does not adhere to the streaming contract, but there isn't a good way to stream
  // these. There isn't a shared pointer to hold, so there's no way to safely pause iteration here
  // without copying all of the data somewhere. But copying all of the data would be more expensive
  // than generating it all in one batch here.
  Upstream::HostUtility::forEachHostMetric(
      cluster_manager_,
      [&](Stats::PrimitiveCounterSnapshot&& metric) {
        if ((params_.type_ == StatsType::All || params_.type_ == StatsType::Counters) &&
            params_.shouldShowMetric(metric)) {
          ++phase_stat_count_;
          render_->generate(response, metric.name(), metric.value());
        }
      },
      [&](Stats::PrimitiveGaugeSnapshot&& metric) {
        if ((params_.type_ == StatsType::All || params_.type_ == StatsType::Gauges) &&
            params_.shouldShowMetric(metric)) {
          ++phase_stat_count_;
          render_->generate(response, metric.name(), metric.value());
        }
      });
}

template <class StatType>
void StatsRequest::renderStat(const std::string& name, Buffer::Instance& response,
                              const StatEntry<StatType>& entry) {
  render_->generate(response, name, entry.stat_->value());
}

} // namespace Server
} // namespace Envoy
