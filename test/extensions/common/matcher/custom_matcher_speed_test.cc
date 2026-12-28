#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "source/common/common/assert.h"
#include "source/common/network/cidr_range.h"
#include "source/common/network/lc_trie.h"
#include "source/extensions/common/matcher/domain_matcher.h"
#include "source/extensions/common/matcher/ip_range_matcher.h"

#include "test/common/matcher/test_utility.h"

#include "absl/strings/str_cat.h"
#include "benchmark/benchmark.h"

namespace Envoy {
namespace Extensions {
namespace Common {
namespace Matcher {
namespace {

using ::Envoy::Matcher::stringOnMatch;
using ::Envoy::Matcher::TestData;
using ::Envoy::Matcher::TestInput;

DataInputPtr<TestData> makeInput(std::string value) {
  return std::make_unique<TestInput>(std::move(value));
}

std::shared_ptr<OnMatch<TestData>> makeOnMatch(absl::string_view value) {
  return std::make_shared<OnMatch<TestData>>(stringOnMatch<TestData>(value));
}

void runMatch(benchmark::State& state, MatchTree<TestData>& matcher, bool expect_match) {
  const TestData data{};
  RELEASE_ASSERT(matcher.match(data).isMatch() == expect_match, "unexpected match result");
  for (auto _ : state) { // NOLINT
    const auto result = matcher.match(data);
    benchmark::DoNotOptimize(result.isMatch());
  }
}

// `entries` exact domains plus the same number of wildcard suffixes.
std::shared_ptr<DomainMatcherConfig<TestData>> makeDomainConfig(int64_t entries) {
  auto config = std::make_shared<DomainMatcherConfig<TestData>>();
  for (int64_t i = 0; i < entries; ++i) {
    config->exact_matches_.emplace(absl::StrCat("host-", i, ".example.com"), makeOnMatch("exact"));
    config->wildcard_matches_.emplace(absl::StrCat("zone-", i, ".example.net"),
                                      makeOnMatch("wildcard"));
  }
  return config;
}

static void bmDomainMatcherExact(benchmark::State& state) {
  const int64_t entries = state.range(0);
  DomainTrieMatcher<TestData> matcher(makeInput(absl::StrCat("host-", entries / 2, ".example.com")),
                                      std::nullopt, makeDomainConfig(entries));
  runMatch(state, matcher, true);
}
BENCHMARK(bmDomainMatcherExact)->Arg(16)->Arg(256)->ArgName("entries");

// The input has `levels` labels in front of the matching wildcard suffix, so the matcher probes
// one suffix per label before finding the wildcard.
static void bmDomainMatcherWildcard(benchmark::State& state) {
  const int64_t levels = state.range(0);
  std::string domain;
  for (int64_t i = 0; i < levels; ++i) {
    absl::StrAppend(&domain, "l", i, ".");
  }
  absl::StrAppend(&domain, "zone-0.example.net");
  DomainTrieMatcher<TestData> matcher(makeInput(std::move(domain)), std::nullopt,
                                      makeDomainConfig(256));
  runMatch(state, matcher, true);
}
BENCHMARK(bmDomainMatcherWildcard)->Arg(1)->Arg(4)->Arg(8)->ArgName("levels");

static void bmDomainMatcherMiss(benchmark::State& state) {
  const bool with_on_no_match = state.range(0) != 0;
  DomainTrieMatcher<TestData> matcher(
      makeInput("www.unknown.example.org"),
      with_on_no_match ? std::make_optional(stringOnMatch<TestData>("no_match")) : std::nullopt,
      makeDomainConfig(256));
  runMatch(state, matcher, with_on_no_match);
}
BENCHMARK(bmDomainMatcherMiss)->Arg(0)->Arg(1)->ArgName("on_no_match");

using IpTrie = Network::LcTrie::LcTrie<IpRangeNode<TestData>>;

// `entries` IPv4 /16 ranges under 10.0.0.0/8 and IPv6 /48 ranges under 2001:db8::/32.
std::shared_ptr<IpTrie> makeIpTrie(int64_t entries) {
  std::vector<std::pair<IpRangeNode<TestData>, std::vector<Network::Address::CidrRange>>> data;
  data.reserve(2 * entries);
  for (int64_t i = 0; i < entries; ++i) {
    data.push_back(
        {{static_cast<size_t>(2 * i), 16, false, makeOnMatch("v4")},
         {Network::Address::CidrRange::create(absl::StrCat("10.", i, ".0.0"), 16).value()}});
    data.push_back(
        {{static_cast<size_t>(2 * i + 1), 48, false, makeOnMatch("v6")},
         {Network::Address::CidrRange::create(absl::StrCat("2001:db8:", absl::Hex(i), "::"), 48)
              .value()}});
  }
  return std::make_shared<IpTrie>(data);
}

static void bmIpRangeMatcherV4(benchmark::State& state) {
  const int64_t entries = state.range(0);
  IpRangeMatcher<TestData> matcher(makeInput(absl::StrCat("10.", entries / 2, ".1.1")),
                                   std::nullopt, makeIpTrie(entries));
  runMatch(state, matcher, true);
}
BENCHMARK(bmIpRangeMatcherV4)->Arg(16)->Arg(256)->ArgName("entries");

static void bmIpRangeMatcherV6(benchmark::State& state) {
  const int64_t entries = state.range(0);
  IpRangeMatcher<TestData> matcher(
      makeInput(absl::StrCat("2001:db8:", absl::Hex(entries / 2), ":1234:5678:9abc:def0:1234")),
      std::nullopt, makeIpTrie(entries));
  runMatch(state, matcher, true);
}
BENCHMARK(bmIpRangeMatcherV6)->Arg(16)->Arg(256)->ArgName("entries");

static void bmIpRangeMatcherMiss(benchmark::State& state) {
  const bool with_on_no_match = state.range(0) != 0;
  IpRangeMatcher<TestData> matcher(
      makeInput("192.168.1.1"),
      with_on_no_match ? std::make_optional(stringOnMatch<TestData>("no_match")) : std::nullopt,
      makeIpTrie(256));
  runMatch(state, matcher, with_on_no_match);
}
BENCHMARK(bmIpRangeMatcherMiss)->Arg(0)->Arg(1)->ArgName("on_no_match");

} // namespace
} // namespace Matcher
} // namespace Common
} // namespace Extensions
} // namespace Envoy
