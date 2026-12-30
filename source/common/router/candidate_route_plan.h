#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "envoy/common/optref.h"
#include "envoy/http/stream_reset_handler.h"
#include "envoy/stream_info/filter_state.h"

#include "absl/container/flat_hash_set.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Router {

// Default FilterState key storing a request's CandidateRoutePlan.
//
// LifeSpan::FilterChain is recommended so the plan survives all router retry attempts and is
// visible to upstream HTTP filters (via downstream StreamInfo), while resetting cleanly across
// internal redirects.
inline constexpr absl::string_view CandidateRoutePlanFilterStateKey =
    "envoy.router.candidate_route_plan";

// Field names exposed via CandidateRoutePlan::getField().
//
// Cluster specifiers using FilterStateInput (for example MatcherClusterSpecifier) must set
// `field: cluster_key`; omitting `field` falls back to serializeAsString(), which returns `id`.
inline constexpr absl::string_view CandidateRoutePlanFieldClusterKey = "cluster_key";
inline constexpr absl::string_view CandidateRoutePlanFieldId = "id";
inline constexpr absl::string_view CandidateRoutePlanFieldAuthority = "authority";
inline constexpr absl::string_view CandidateRoutePlanFieldRemainingCandidates =
    "remaining_candidates";
inline constexpr absl::string_view CandidateRoutePlanFieldAttemptCount = "attempt_count";
inline constexpr absl::string_view CandidateRoutePlanFieldLastAttemptedId = "last_attempted_id";
inline constexpr absl::string_view CandidateRoutePlanFieldLastStatusCode = "last_status_code";

// Minimal routing fields for a single candidate upstream backend. Stack-specific per-candidate
// details (credentials, model bindings, transcoding config) stay in filter-owned FilterState
// objects keyed by `id`.
struct CandidateRoute {
  // Logical candidate identifier used by exclude(), outcome logging, and filter-owned state
  // lookups. Repeating the same `id` in the plan intentionally retries that logical candidate on
  // transient failures (for example `A -> A -> B`), while exclude(id) skips all entries sharing
  // that `id`.
  std::string id;
  // Logical key mapped to an upstream CDS cluster name (for example, by MatcherClusterSpecifier).
  std::string cluster_key;
  // Optional upstream :authority value applied for this candidate. Empty leaves :authority as is.
  std::string authority;
};

// Outcome recorded for a single candidate attempt.
struct CandidateAttemptOutcome {
  std::string candidate_id;
  std::optional<uint64_t> status_code;
  std::optional<Http::StreamResetReason> reset_reason;
};

// Request-scoped ordered list of candidate upstream backends shared between downstream routing
// filters, the router's candidate retry policy, cluster specifiers, and upstream HTTP filters
// (which read downstream FilterState via UpstreamFilterManager::streamInfo()).
//
// Assumes sequential (non-hedged) attempts: a single cursor tracks the active candidate.
// Downstream access logs read this object via `%FILTER_STATE(...)%`; per-attempt router
// `upstream_log` uses `UpstreamRequest`'s separate `StreamInfo` and does not inherit it.
class CandidateRoutePlan : public StreamInfo::FilterState::Object {
public:
  explicit CandidateRoutePlan(std::vector<CandidateRoute> candidates);

  // Returns the currently active candidate, or nullopt if the plan is empty or exhausted.
  OptRef<const CandidateRoute> activeCandidate() const;

  // Returns the index of the currently active candidate, or candidates().size() when exhausted.
  size_t currentIndex() const { return current_index_; }

  // Marks `candidate_id` excluded if it is non-empty and matches at least one entry in
  // candidates(). Empty or unknown IDs are ignored and return false.
  //
  // If `candidate_id` matches the currently active candidate, advances the active cursor to the
  // next non-excluded candidate (or past the end if exhausted) and returns true. Callers must
  // check activeCandidate().has_value() before dereferencing after a true return.
  bool exclude(absl::string_view candidate_id);

  // Returns whether `candidate_id` has been excluded.
  bool isExcluded(absl::string_view candidate_id) const;

  // Returns true if at least one non-excluded candidate exists strictly after the active cursor.
  bool hasNextEligible() const;

  // Returns the number of non-excluded candidates strictly after the active cursor.
  size_t remainingEligibleCount() const;

  // Advances the active cursor to the next non-excluded candidate strictly after it.
  // Returns the newly active candidate, or nullopt if exhausted.
  OptRef<const CandidateRoute> advanceToNextEligible();

  // Records an attempt outcome for telemetry and access logging.
  void recordOutcome(CandidateAttemptOutcome outcome);

  const std::vector<CandidateAttemptOutcome>& outcomes() const { return outcomes_; }
  const std::vector<CandidateRoute>& candidates() const { return candidates_; }

  // StreamInfo::FilterState::Object
  // `getField("last_attempted_id")` returns a stable string_view into immutable `candidates_` when
  // the latest outcome matches a plan candidate (or monostate otherwise, even if `attempt_count`
  // and `last_status_code` reflect that outcome). `getField("last_status_code")` returns monostate
  // if no status code was recorded or if it exceeds INT64_MAX.
  std::optional<std::string> serializeAsString() const override;
  bool hasFieldSupport() const override { return true; }
  FieldType getField(absl::string_view field_name) const override;

private:
  void skipExcludedFromCurrent();

  // Immutable after construction so string_views returned by getField() stay valid for the
  // lifetime of this object.
  const std::vector<CandidateRoute> candidates_;
  size_t current_index_{0};
  absl::flat_hash_set<std::string> excluded_ids_;
  std::vector<CandidateAttemptOutcome> outcomes_;
};

} // namespace Router
} // namespace Envoy
