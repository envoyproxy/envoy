#include <memory>
#include <optional>
#include <string>

#include "source/common/common/assert.h"
#include "source/common/matcher/exact_map_matcher.h"
#include "source/common/matcher/field_matcher.h"
#include "source/common/matcher/list_matcher.h"
#include "source/common/matcher/prefix_map_matcher.h"

#include "test/common/matcher/test_utility.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "benchmark/benchmark.h"

namespace Envoy {
namespace Matcher {
namespace {

DataInputPtr<TestData> makeInput(std::string value) {
  return std::make_unique<TestInput>(std::move(value));
}

std::unique_ptr<ExactMapMatcher<TestData>>
makeExactMap(std::string input, int64_t entries, std::optional<OnMatch<TestData>> on_no_match) {
  auto matcher =
      ExactMapMatcher<TestData>::create(makeInput(std::move(input)), std::move(on_no_match))
          .value();
  for (int64_t i = 0; i < entries; ++i) {
    matcher->addChild(absl::StrCat("key-", i), stringOnMatch<TestData>("hit"));
  }
  return matcher;
}

void runMatch(benchmark::State& state, MatchTree<TestData>& matcher,
              std::optional<absl::string_view> expected_action) {
  const TestData data{};
  const auto expected = matcher.match(data);
  RELEASE_ASSERT(expected.isMatch() == expected_action.has_value(), "unexpected match result");
  if (expected_action.has_value()) {
    RELEASE_ASSERT(expected.action()->getTyped<StringAction>().string_ == *expected_action,
                   "unexpected action");
  }
  for (auto _ : state) { // NOLINT
    const auto result = matcher.match(data);
    benchmark::DoNotOptimize(result.isMatch());
  }
}

static void bmExactMapMatcherHit(benchmark::State& state) {
  const int64_t entries = state.range(0);
  auto matcher = makeExactMap(absl::StrCat("key-", entries / 2), entries, std::nullopt);
  runMatch(state, *matcher, "hit");
}
BENCHMARK(bmExactMapMatcherHit)->Arg(16)->Arg(256)->ArgName("entries");

static void bmExactMapMatcherMiss(benchmark::State& state) {
  const int64_t entries = state.range(0);
  const bool with_on_no_match = state.range(1) != 0;
  auto matcher = makeExactMap(
      "unknown", entries,
      with_on_no_match ? std::make_optional(stringOnMatch<TestData>("no_match")) : std::nullopt);
  runMatch(state, *matcher,
           with_on_no_match ? std::make_optional<absl::string_view>("no_match") : std::nullopt);
}
BENCHMARK(bmExactMapMatcherMiss)
    ->ArgsProduct({{16, 256}, {0, 1}})
    ->ArgNames({"entries", "on_no_match"});

// The input has `prefixes` nested matching prefixes. With `fallback`, every prefix except the
// shortest uses keep_matching so the walk visits all of them before matching the shortest prefix.
static void bmPrefixMapMatcherOverlapping(benchmark::State& state) {
  const int64_t prefixes = state.range(0);
  const bool fallback = state.range(1) != 0;
  auto matcher =
      PrefixMapMatcher<TestData>::create(makeInput("/s0/s1/s2/s3/s4/s5/s6/s7/leaf"), std::nullopt)
          .value();
  std::string prefix;
  for (int64_t i = 0; i < prefixes; ++i) {
    absl::StrAppend(&prefix, "/s", i);
    matcher->addChild(prefix,
                      stringOnMatch<TestData>(i == 0 ? "shortest" : "hit", fallback && i > 0));
  }
  // Unrelated prefixes so the radix tree is not trivially small.
  for (int i = 0; i < 64; ++i) {
    matcher->addChild(absl::StrCat("/other-", i), stringOnMatch<TestData>("other"));
  }
  runMatch(state, *matcher, (fallback || prefixes == 1) ? "shortest" : "hit");
}
BENCHMARK(bmPrefixMapMatcherOverlapping)
    ->Args({1, 0})
    ->Args({4, 0})
    ->Args({8, 0})
    ->Args({4, 1})
    ->Args({8, 1})
    ->ArgNames({"prefixes", "fallback"});

static void bmPrefixMapMatcherMiss(benchmark::State& state) {
  const bool with_on_no_match = state.range(0) != 0;
  auto matcher =
      PrefixMapMatcher<TestData>::create(
          makeInput("/unknown/path"),
          with_on_no_match ? std::make_optional(stringOnMatch<TestData>("no_match")) : std::nullopt)
          .value();
  std::string prefix;
  for (int i = 0; i < 8; ++i) {
    absl::StrAppend(&prefix, "/s", i);
    matcher->addChild(prefix, stringOnMatch<TestData>("hit"));
  }
  for (int i = 0; i < 64; ++i) {
    matcher->addChild(absl::StrCat("/other-", i), stringOnMatch<TestData>("other"));
  }
  runMatch(state, *matcher,
           with_on_no_match ? std::make_optional<absl::string_view>("no_match") : std::nullopt);
}
BENCHMARK(bmPrefixMapMatcherMiss)->Arg(0)->Arg(1)->ArgName("on_no_match");

// 50 exact string rules; `position` is the index of the matching rule, 50 means a miss.
static void bmListMatcher(benchmark::State& state) {
  constexpr int Rules = 50;
  const int64_t position = state.range(0);
  const std::string value = absl::StrCat("rule-", position);
  ListMatcher<TestData> matcher(std::nullopt);
  for (int i = 0; i < Rules; ++i) {
    matcher.addMatcher(
        SingleFieldMatcher<TestData>::create(
            makeInput(value), std::make_unique<CustomStringMatcher>(absl::StrCat("rule-", i)))
            .value(),
        stringOnMatch<TestData>("hit"));
  }
  runMatch(state, matcher,
           position < Rules ? std::make_optional<absl::string_view>("hit") : std::nullopt);
}
BENCHMARK(bmListMatcher)->Arg(0)->Arg(25)->Arg(49)->Arg(50)->ArgName("position");

// ExactMap(host) -> PrefixMap(path) -> action. With `keep_matching` on the outer entry the nested
// match is skipped (invoking a skip callback) and the outer on_no_match is used instead.
static void bmNestedMatchTree(benchmark::State& state) {
  const bool keep_matching = state.range(0) != 0;
  auto inner =
      PrefixMapMatcher<TestData>::create(makeInput("/api/v1/users/123"), std::nullopt).value();
  inner->addChild("/api", stringOnMatch<TestData>("api"));
  inner->addChild("/api/v1", stringOnMatch<TestData>("api_v1"));
  inner->addChild("/api/v1/users", stringOnMatch<TestData>("users"));
  for (int i = 0; i < 16; ++i) {
    inner->addChild(absl::StrCat("/static-", i), stringOnMatch<TestData>("static"));
  }

  auto outer = makeExactMap("host-target", 16, stringOnMatch<TestData>("default"));
  outer->addChild(
      "host-target",
      OnMatch<TestData>{nullptr, MatchTreeSharedPtr<TestData>(std::move(inner)), keep_matching});

  if (!keep_matching) {
    runMatch(state, *outer, "users");
    return;
  }

  const TestData data{};
  int64_t skipped = 0;
  const SkippedMatchCb skipped_cb = [&skipped](const ActionConstSharedPtr&) { ++skipped; };
  const auto expected = outer->match(data, skipped_cb);
  RELEASE_ASSERT(expected.isMatch(), "unexpected match result");
  RELEASE_ASSERT(expected.action()->getTyped<StringAction>().string_ == "default",
                 "unexpected action");
  RELEASE_ASSERT(skipped == 1, "unexpected skipped count");
  for (auto _ : state) { // NOLINT
    const auto result = outer->match(data, skipped_cb);
    benchmark::DoNotOptimize(result.isMatch());
  }
  benchmark::DoNotOptimize(skipped);
}
BENCHMARK(bmNestedMatchTree)->Arg(0)->Arg(1)->ArgName("keep_matching");

} // namespace
} // namespace Matcher
} // namespace Envoy
