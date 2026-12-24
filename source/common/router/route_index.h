#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "source/common/common/radix_tree.h"

#include "absl/container/flat_hash_map.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Router {

// Finds which routes could match a path, without checking every route.
class RouteIndex {
public:
  // Used at config load. The position is the route's place in the config.
  void addExact(absl::string_view path, uint32_t position);
  void addPrefix(absl::string_view prefix, uint32_t position);
  void addAlwaysCheck(uint32_t position);

  // Used per request. Returns the positions that could match, lowest first.
  std::vector<uint32_t> candidates(absl::string_view path) const;

private:
  using Positions = std::vector<uint32_t>;

  absl::flat_hash_map<std::string, Positions> exact_;
  RadixTree<std::shared_ptr<Positions>> prefixes_;
  Positions always_check_;
};

} // namespace Router
} // namespace Envoy