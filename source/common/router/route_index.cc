#include "source/common/router/route_index.h"

#include <algorithm>

namespace Envoy {
namespace Router {

void RouteIndex::addExact(absl::string_view path, uint32_t position) {
  exact_[path].push_back(position);
}

void RouteIndex::addPrefix(absl::string_view prefix, uint32_t position) {
  std::shared_ptr<Positions> positions = prefixes_.find(prefix);
  if (positions == nullptr) {
    positions = std::make_shared<Positions>();
    prefixes_.add(prefix, positions);
  }
  positions->push_back(position);
}

void RouteIndex::addAlwaysCheck(uint32_t position) { always_check_.push_back(position); }

std::vector<uint32_t> RouteIndex::candidates(absl::string_view path) const {
  Positions result = always_check_;

  const auto it = exact_.find(path);
  if (it != exact_.end()) {
    result.insert(result.end(), it->second.begin(), it->second.end());
  }

  for (const auto& positions : prefixes_.findMatchingPrefixes(path)) {
    result.insert(result.end(), positions->begin(), positions->end());
  }

  // The first route in the config wins, so the lowest position goes first.
  std::sort(result.begin(), result.end());
  return result;
}

} // namespace Router
} // namespace Envoy