#include "source/common/router/route_index.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Router {
namespace {

using testing::ElementsAre;
using testing::IsEmpty;

std::vector<uint32_t> candidates(const RouteIndex& index, absl::string_view path) {
  std::vector<uint32_t> positions;
  RouteIndex::Candidates remaining = index.candidates(path);
  while (const std::optional<uint32_t> position = remaining.next()) {
    positions.push_back(*position);
  }
  return positions;
}

TEST(RouteIndexTest, Empty) {
  RouteIndex index;
  EXPECT_THAT(candidates(index, "/users"), IsEmpty());
}

TEST(RouteIndexTest, ExactMatchesWholePathOnly) {
  RouteIndex index;
  index.addExact("/users", 0);
  EXPECT_THAT(candidates(index, "/users"), ElementsAre(0));
  EXPECT_THAT(candidates(index, "/users/42"), IsEmpty());
  EXPECT_THAT(candidates(index, "/user"), IsEmpty());
}

TEST(RouteIndexTest, PrefixMatchesStartOfPath) {
  RouteIndex index;
  index.addPrefix("/users", 0);
  index.addPrefix("/user-settings", 1);
  EXPECT_THAT(candidates(index, "/users/42"), ElementsAre(0));
  EXPECT_THAT(candidates(index, "/users2"), ElementsAre(0));
  EXPECT_THAT(candidates(index, "/user"), IsEmpty());
}

TEST(RouteIndexTest, SamePathKeepsEveryPosition) {
  RouteIndex index;
  index.addPrefix("/users", 0);
  index.addExact("/users", 1);
  index.addPrefix("/users", 2);
  index.addExact("/users", 3);
  EXPECT_THAT(candidates(index, "/users"), ElementsAre(0, 1, 2, 3));
}

TEST(RouteIndexTest, CandidatesAreInConfigOrder) {
  RouteIndex index;
  index.addPrefix("/orders", 0);
  index.addAlwaysCheck(1);
  index.addPrefix("/", 2);
  index.addExact("/users/42", 3);
  index.addPrefix("/users", 4);
  EXPECT_THAT(candidates(index, "/users/42"), ElementsAre(1, 2, 3, 4));
  EXPECT_THAT(candidates(index, "/orders/7"), ElementsAre(0, 1, 2));
  EXPECT_THAT(candidates(index, "*"), ElementsAre(1));
}

} // namespace
} // namespace Router
} // namespace Envoy
