#include "source/common/router/route_index.h"

namespace Envoy {
namespace Router {

void RouteIndex::Candidates::add(absl::Span<const uint32_t> positions) {
  if (!positions.empty()) {
    lists_.push_back(positions);
  }
}

size_t RouteIndex::Candidates::size() const {
  size_t size = 0;
  for (const auto& list : lists_) {
    size += list.size();
  }
  return size;
}

std::optional<uint32_t> RouteIndex::Candidates::next() {
  if (lists_.empty()) {
    return std::nullopt;
  }

  // Every list is sorted, so the lowest position left is at the front of one of them.
  size_t lowest = 0;
  for (size_t i = 1; i < lists_.size(); ++i) {
    if (lists_[i].front() < lists_[lowest].front()) {
      lowest = i;
    }
  }

  const uint32_t position = lists_[lowest].front();
  lists_[lowest].remove_prefix(1);
  if (lists_[lowest].empty()) {
    lists_.erase(lists_.begin() + lowest);
  }
  return position;
}

void RouteIndex::addExact(absl::string_view path, uint32_t position) {
  exact_[path].push_back(position);
}

void RouteIndex::addPrefix(absl::string_view prefix, uint32_t position) {
  Positions* positions = prefixes_.find(prefix);
  if (positions == nullptr) {
    prefix_positions_.push_back(std::make_unique<Positions>());
    positions = prefix_positions_.back().get();
    prefixes_.add(prefix, positions);
  }
  positions->push_back(position);
}

void RouteIndex::addAlwaysCheck(uint32_t position) { always_check_.push_back(position); }

RouteIndex::Candidates RouteIndex::candidates(absl::string_view path) const {
  Candidates result;
  result.add(always_check_);

  const auto it = exact_.find(path);
  if (it != exact_.end()) {
    result.add(it->second);
  }

  for (const Positions* positions : prefixes_.findMatchingPrefixes(path)) {
    result.add(*positions);
  }
  return result;
}

} // namespace Router
} // namespace Envoy
