#include "source/common/router/candidate_route_plan.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "absl/types/variant.h"

namespace Envoy {
namespace Router {

CandidateRoutePlan::CandidateRoutePlan(std::vector<CandidateRoute> candidates)
    : candidates_(std::move(candidates)) {}

OptRef<const CandidateRoute> CandidateRoutePlan::activeCandidate() const {
  if (current_index_ >= candidates_.size()) {
    return makeOptRefFromPtr<const CandidateRoute>(nullptr);
  }
  return makeOptRef(candidates_[current_index_]);
}

bool CandidateRoutePlan::exclude(absl::string_view candidate_id) {
  if (candidate_id.empty()) {
    return false;
  }
  const bool known = std::any_of(
      candidates_.begin(), candidates_.end(),
      [candidate_id](const CandidateRoute& candidate) { return candidate.id == candidate_id; });
  if (!known) {
    return false;
  }

  excluded_ids_.emplace(candidate_id);
  if (current_index_ < candidates_.size() &&
      excluded_ids_.contains(candidates_[current_index_].id)) {
    skipExcludedFromCurrent();
    return true;
  }
  return false;
}

bool CandidateRoutePlan::isExcluded(absl::string_view candidate_id) const {
  return excluded_ids_.contains(candidate_id);
}

bool CandidateRoutePlan::hasNextEligible() const {
  for (size_t i = current_index_ + 1; i < candidates_.size(); ++i) {
    if (!excluded_ids_.contains(candidates_[i].id)) {
      return true;
    }
  }
  return false;
}

size_t CandidateRoutePlan::remainingEligibleCount() const {
  size_t count = 0;
  for (size_t i = current_index_ + 1; i < candidates_.size(); ++i) {
    if (!excluded_ids_.contains(candidates_[i].id)) {
      ++count;
    }
  }
  return count;
}

OptRef<const CandidateRoute> CandidateRoutePlan::advanceToNextEligible() {
  if (current_index_ >= candidates_.size()) {
    return makeOptRefFromPtr<const CandidateRoute>(nullptr);
  }
  ++current_index_;
  skipExcludedFromCurrent();
  return activeCandidate();
}

void CandidateRoutePlan::recordOutcome(CandidateAttemptOutcome outcome) {
  outcomes_.push_back(std::move(outcome));
}

std::optional<std::string> CandidateRoutePlan::serializeAsString() const {
  const OptRef<const CandidateRoute> active = activeCandidate();
  if (!active.has_value() || active->id.empty()) {
    return std::nullopt;
  }
  return active->id;
}

StreamInfo::FilterState::Object::FieldType
CandidateRoutePlan::getField(absl::string_view field_name) const {
  if (field_name == CandidateRoutePlanFieldRemainingCandidates) {
    return static_cast<int64_t>(remainingEligibleCount());
  }
  if (field_name == CandidateRoutePlanFieldAttemptCount) {
    return static_cast<int64_t>(outcomes_.size());
  }
  if (field_name == CandidateRoutePlanFieldLastAttemptedId) {
    if (!outcomes_.empty() && !outcomes_.back().candidate_id.empty()) {
      // Return a view into immutable candidates_ so callers never hold a string_view into
      // outcomes_, which can reallocate on subsequent recordOutcome() calls.
      const absl::string_view last_id = outcomes_.back().candidate_id;
      const auto it = std::find_if(
          candidates_.begin(), candidates_.end(),
          [last_id](const CandidateRoute& candidate) { return candidate.id == last_id; });
      if (it != candidates_.end()) {
        return FieldType(absl::string_view(it->id));
      }
    }
    return absl::monostate{};
  }
  if (field_name == CandidateRoutePlanFieldLastStatusCode) {
    if (!outcomes_.empty() && outcomes_.back().status_code.has_value() &&
        *outcomes_.back().status_code <=
            static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      return static_cast<int64_t>(*outcomes_.back().status_code);
    }
    return absl::monostate{};
  }

  const OptRef<const CandidateRoute> active = activeCandidate();
  if (!active.has_value()) {
    return absl::monostate{};
  }

  if (field_name == CandidateRoutePlanFieldClusterKey) {
    return !active->cluster_key.empty() ? FieldType(absl::string_view(active->cluster_key))
                                        : FieldType(absl::monostate{});
  }
  if (field_name == CandidateRoutePlanFieldId) {
    return !active->id.empty() ? FieldType(absl::string_view(active->id))
                               : FieldType(absl::monostate{});
  }
  if (field_name == CandidateRoutePlanFieldAuthority) {
    return !active->authority.empty() ? FieldType(absl::string_view(active->authority))
                                      : FieldType(absl::monostate{});
  }
  return absl::monostate{};
}

void CandidateRoutePlan::skipExcludedFromCurrent() {
  while (current_index_ < candidates_.size() &&
         excluded_ids_.contains(candidates_[current_index_].id)) {
    ++current_index_;
  }
}

} // namespace Router
} // namespace Envoy
