#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "source/common/common/radix_tree.h"

#include "absl/container/flat_hash_map.h"
#include "absl/container/inlined_vector.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"

namespace Envoy {
namespace Router {

// Finds which routes could match a path, without checking every route. A position is the place of
// a route in the config. Routes must be added in config order.
class RouteIndex {
public:
  // The routes that could match a path, in config order.
  class Candidates {
  public:
    // Returns the next position, or nullopt when there are no more.
    std::optional<uint32_t> next();
    // Returns how many positions are left.
    size_t size() const;

  private:
    friend class RouteIndex;

    void add(absl::Span<const uint32_t> positions);

    // Each list is sorted and is never empty.
    absl::InlinedVector<absl::Span<const uint32_t>, 6> lists_;
  };

  void addExact(absl::string_view path, uint32_t position);
  void addPrefix(absl::string_view prefix, uint32_t position);
  // For routes that the index cannot rule out, such as regex routes.
  void addAlwaysCheck(uint32_t position);

  // The result points into the index, so it must not outlive it.
  Candidates candidates(absl::string_view path) const;

private:
  using Positions = std::vector<uint32_t>;

  absl::flat_hash_map<std::string, Positions> exact_;
  // The tree points into prefix_positions_, so that a lookup does not copy shared pointers.
  RadixTree<Positions*> prefixes_;
  std::vector<std::unique_ptr<Positions>> prefix_positions_;
  Positions always_check_;
};

} // namespace Router
} // namespace Envoy
