#include "source/server/admin/stats_request.h"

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

  // Populate the top-level scopes and the stats underneath any scopes with an empty name.
  // We will have to de-dup, but we can do that after sorting.
  //
  // First capture all the scopes and hold onto them with a SharedPtr so they
  // can't be deleted after the initial iteration.
  stats_.forEachScope(
      [this](size_t s) { scopes_.reserve(s); },
      [this](const Stats::Scope& scope) { scopes_.emplace_back(scope.getConstShared()); });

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
        ASSERT(pending_stats_ == 0);
        held_stats_.clear();
        scopes_.clear();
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
        ASSERT(pending_stats_ == 0);
        held_stats_.clear();
        scopes_.clear();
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
      populateStatsForCurrentPhase(absl::get<ScopeVec>(variant));
      break;
    case StatOrScopesIndex::TextReadout:
      renderStat<Stats::TextReadout>(iter->first, response, variant);
      stat_map_.erase(iter);
      ++phase_stat_count_;
      break;
    case StatOrScopesIndex::Counter:
      renderStat<Stats::Counter>(iter->first, response, variant);
      stat_map_.erase(iter);
      ++phase_stat_count_;
      break;
    case StatOrScopesIndex::Gauge:
      renderStat<Stats::Gauge>(iter->first, response, variant);
      stat_map_.erase(iter);
      ++phase_stat_count_;
      break;
    case StatOrScopesIndex::Histogram: {
      auto histogram = absl::get<Stats::Histogram*>(variant);
      auto parent_histogram = dynamic_cast<Stats::ParentHistogram*>(histogram);
      if (parent_histogram != nullptr) {
        render_->generate(response, iter->first, *parent_histogram);
        ++phase_stat_count_;
      }
      stat_map_.erase(iter);
      break;
    }
    }
    if (index != StatOrScopesIndex::Scopes) {
      ASSERT(pending_stats_ > 0);
      if (--pending_stats_ == 0) {
        held_stats_.clear();
      }
    }
  }
  return true;
}

void StatsRequest::startPhase() {
  ASSERT(stat_map_.empty());
  ASSERT(pending_stats_ == 0);

  // The stats of the previous phase have all been rendered, so stop holding them.
  held_stats_.clear();

  // Insert all the scopes in the alphabetically ordered map. As we iterate
  // through the map we'll erase the scopes and replace them with the stats held
  // in the scopes.
  for (const Stats::ConstScopeSharedPtr& scope : scopes_) {
    StatOrScopes& variant = stat_map_[stats_.symbolTable().toString(scope->prefix())];
    if (variant.index() == absl::variant_npos) {
      variant = ScopeVec();
    }
    absl::get<ScopeVec>(variant).emplace_back(scope);
  }
}

void StatsRequest::populateStatsForCurrentPhase(const ScopeVec& scope_vec) {
  switch (phase_) {
  case Phase::TextReadouts:
    populateStatsFromScopes<Stats::TextReadout>(scope_vec);
    break;
  case Phase::CountersAndGauges:
    if (params_.type_ != StatsType::Gauges) {
      populateStatsFromScopes<Stats::Counter>(scope_vec);
    }
    if (params_.type_ != StatsType::Counters) {
      populateStatsFromScopes<Stats::Gauge>(scope_vec);
    }
    break;
  case Phase::Histograms:
    populateStatsFromScopes<Stats::Histogram>(scope_vec);
    break;
  }
}

template <class StatType> void StatsRequest::populateStatsFromScopes(const ScopeVec& scope_vec) {
  Stats::ScopeSnapshot::AcceptFn<StatType> accept_stat = [this](StatType& stat) -> bool {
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
    // Scopes with the same prefix share their stats, so a stat can be visited once per scope. Hold
    // it only once, but still replace a different entry of the same name, as before.
    auto [iter, inserted] = stat_map_.try_emplace(name, &stat);
    if (inserted) {
      ++pending_stats_;
      return true;
    }
    StatType** existing = absl::get_if<StatType*>(&iter->second);
    if (existing != nullptr && *existing == &stat) {
      return false;
    }
    if (absl::holds_alternative<ScopeVec>(iter->second)) {
      ++pending_stats_;
    }
    iter->second = &stat;
    return true;
  };
  // `stat_map_` keeps only pointers to the stats, so hold references to them until all pending
  // stats in `stat_map_` have been rendered. Otherwise eviction between chunks could free them
  // before they are rendered; see `held_stats_`.
  for (const Stats::ConstScopeSharedPtr& scope : scope_vec) {
    held_stats_.add<StatType>(*scope, accept_stat);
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
                              StatOrScopes& variant) {
  auto stat = absl::get<StatType*>(variant);
  render_->generate(response, name, stat->value());
}

} // namespace Server
} // namespace Envoy
