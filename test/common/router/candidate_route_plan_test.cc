#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "source/common/router/candidate_route_plan.h"
#include "source/common/stream_info/filter_state_impl.h"

#include "absl/types/variant.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Router {
namespace {

TEST(CandidateRoutePlanTest, EmptyPlan) {
  CandidateRoutePlan plan({});

  EXPECT_FALSE(plan.activeCandidate().has_value());
  EXPECT_EQ(0u, plan.currentIndex());
  EXPECT_FALSE(plan.hasNextEligible());
  EXPECT_EQ(0u, plan.remainingEligibleCount());
  EXPECT_FALSE(plan.advanceToNextEligible().has_value());
  EXPECT_FALSE(plan.exclude("missing"));
  EXPECT_FALSE(plan.isExcluded("missing"));
  EXPECT_EQ(std::nullopt, plan.serializeAsString());
  EXPECT_TRUE(plan.hasFieldSupport());
  EXPECT_TRUE(
      absl::holds_alternative<absl::monostate>(plan.getField(CandidateRoutePlanFieldClusterKey)));
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(plan.getField(CandidateRoutePlanFieldId)));
  EXPECT_TRUE(
      absl::holds_alternative<absl::monostate>(plan.getField(CandidateRoutePlanFieldAuthority)));
  EXPECT_EQ(0, absl::get<int64_t>(plan.getField(CandidateRoutePlanFieldRemainingCandidates)));
  EXPECT_EQ(0, absl::get<int64_t>(plan.getField(CandidateRoutePlanFieldAttemptCount)));
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(
      plan.getField(CandidateRoutePlanFieldLastAttemptedId)));
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(
      plan.getField(CandidateRoutePlanFieldLastStatusCode)));
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(plan.getField("unknown")));
  EXPECT_TRUE(plan.candidates().empty());
  EXPECT_TRUE(plan.outcomes().empty());
}

TEST(CandidateRoutePlanTest, ActiveCandidateAndAdvanceToExhaustion) {
  CandidateRoutePlan plan({
      CandidateRoute{"primary", "cluster_a", "primary.example.com"},
      CandidateRoute{"secondary", "cluster_b", ""},
      CandidateRoute{"fallback", "cluster_c", "fallback.example.com"},
  });

  ASSERT_TRUE(plan.activeCandidate().has_value());
  EXPECT_EQ(0u, plan.currentIndex());
  EXPECT_EQ("primary", plan.activeCandidate()->id);
  EXPECT_EQ("cluster_a", plan.activeCandidate()->cluster_key);
  EXPECT_EQ("primary.example.com", plan.activeCandidate()->authority);
  EXPECT_TRUE(plan.hasNextEligible());
  EXPECT_EQ(2u, plan.remainingEligibleCount());
  EXPECT_EQ("primary", plan.serializeAsString());
  EXPECT_EQ("cluster_a",
            absl::get<absl::string_view>(plan.getField(CandidateRoutePlanFieldClusterKey)));
  EXPECT_EQ("primary", absl::get<absl::string_view>(plan.getField(CandidateRoutePlanFieldId)));
  EXPECT_EQ("primary.example.com",
            absl::get<absl::string_view>(plan.getField(CandidateRoutePlanFieldAuthority)));
  EXPECT_EQ(2, absl::get<int64_t>(plan.getField(CandidateRoutePlanFieldRemainingCandidates)));

  // Advance to secondary (empty authority returns monostate).
  OptRef<const CandidateRoute> second = plan.advanceToNextEligible();
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(1u, plan.currentIndex());
  EXPECT_EQ("secondary", second->id);
  EXPECT_TRUE(plan.hasNextEligible());
  EXPECT_EQ(1u, plan.remainingEligibleCount());
  EXPECT_EQ("secondary", plan.serializeAsString());
  EXPECT_EQ("cluster_b",
            absl::get<absl::string_view>(plan.getField(CandidateRoutePlanFieldClusterKey)));
  EXPECT_TRUE(
      absl::holds_alternative<absl::monostate>(plan.getField(CandidateRoutePlanFieldAuthority)));
  EXPECT_EQ(1, absl::get<int64_t>(plan.getField(CandidateRoutePlanFieldRemainingCandidates)));

  // Advance to fallback (last eligible candidate).
  OptRef<const CandidateRoute> third = plan.advanceToNextEligible();
  ASSERT_TRUE(third.has_value());
  EXPECT_EQ(2u, plan.currentIndex());
  EXPECT_EQ("fallback", third->id);
  EXPECT_FALSE(plan.hasNextEligible());
  EXPECT_EQ(0u, plan.remainingEligibleCount());
  EXPECT_EQ(0, absl::get<int64_t>(plan.getField(CandidateRoutePlanFieldRemainingCandidates)));

  // Advance past end -> exhausted, and subsequent advances stay exhausted cleanly.
  EXPECT_FALSE(plan.advanceToNextEligible().has_value());
  EXPECT_EQ(3u, plan.currentIndex());
  EXPECT_FALSE(plan.activeCandidate().has_value());
  EXPECT_FALSE(plan.hasNextEligible());
  EXPECT_EQ(0u, plan.remainingEligibleCount());
  EXPECT_EQ(std::nullopt, plan.serializeAsString());
  EXPECT_TRUE(
      absl::holds_alternative<absl::monostate>(plan.getField(CandidateRoutePlanFieldClusterKey)));
  EXPECT_FALSE(plan.advanceToNextEligible().has_value());
  EXPECT_EQ(3u, plan.currentIndex());
}

TEST(CandidateRoutePlanTest, ExcludeFutureAndActiveCandidates) {
  CandidateRoutePlan plan({
      CandidateRoute{"c0", "k0", "a0.example.com"},
      CandidateRoute{"c1", "k1", "a1.example.com"},
      CandidateRoute{"c2", "k2", "a2.example.com"},
      CandidateRoute{"c3", "k3", "a3.example.com"},
  });

  // Excluding a future candidate does not change active candidate, but reduces remaining count.
  EXPECT_FALSE(plan.exclude("c1"));
  EXPECT_TRUE(plan.isExcluded("c1"));
  EXPECT_FALSE(plan.isExcluded("c0"));
  ASSERT_TRUE(plan.activeCandidate().has_value());
  EXPECT_EQ(0u, plan.currentIndex());
  EXPECT_EQ("c0", plan.activeCandidate()->id);
  EXPECT_EQ(2u, plan.remainingEligibleCount());

  // Excluding the active candidate immediately advances past both c0 and already-excluded c1 to c2.
  EXPECT_TRUE(plan.exclude("c0"));
  ASSERT_TRUE(plan.activeCandidate().has_value());
  EXPECT_EQ(2u, plan.currentIndex());
  EXPECT_EQ("c2", plan.activeCandidate()->id);
  EXPECT_EQ(1u, plan.remainingEligibleCount());

  // Re-excluding an already-excluded candidate does not change active candidate.
  EXPECT_FALSE(plan.exclude("c0"));
  EXPECT_EQ(2u, plan.currentIndex());
  EXPECT_EQ("c2", plan.activeCandidate()->id);

  // Excluding an unknown ID is ignored and does not grow excluded_ids_.
  EXPECT_FALSE(plan.exclude("nonexistent"));
  EXPECT_FALSE(plan.isExcluded("nonexistent"));
  EXPECT_EQ("c2", plan.activeCandidate()->id);

  // Exclude remaining future candidate c3, then active c2 -> plan becomes exhausted.
  EXPECT_FALSE(plan.exclude("c3"));
  EXPECT_FALSE(plan.hasNextEligible());
  EXPECT_EQ(0u, plan.remainingEligibleCount());

  EXPECT_TRUE(plan.exclude("c2"));
  EXPECT_EQ(4u, plan.currentIndex());
  EXPECT_FALSE(plan.activeCandidate().has_value());
  EXPECT_FALSE(plan.hasNextEligible());
  EXPECT_EQ(0u, plan.remainingEligibleCount());
  EXPECT_EQ(std::nullopt, plan.serializeAsString());
}

TEST(CandidateRoutePlanTest, AdvanceSkipsExcludedCandidates) {
  CandidateRoutePlan plan({
      CandidateRoute{"c0", "k0", ""},
      CandidateRoute{"c1", "k1", ""},
      CandidateRoute{"c2", "k2", ""},
  });

  EXPECT_FALSE(plan.exclude("c1"));
  EXPECT_EQ(1u, plan.remainingEligibleCount());
  EXPECT_TRUE(plan.hasNextEligible());

  OptRef<const CandidateRoute> next = plan.advanceToNextEligible();
  ASSERT_TRUE(next.has_value());
  EXPECT_EQ(2u, plan.currentIndex());
  EXPECT_EQ("c2", next->id);
  EXPECT_FALSE(plan.hasNextEligible());
  EXPECT_EQ(0u, plan.remainingEligibleCount());
}

TEST(CandidateRoutePlanTest, RepeatedCandidateIdsSupportSameCandidateRetryAndGroupExclude) {
  // Normal advance visits each slot (A -> A -> B).
  CandidateRoutePlan retry_plan({
      CandidateRoute{"A", "cluster_a", "a.example.com"},
      CandidateRoute{"A", "cluster_a", "a.example.com"},
      CandidateRoute{"B", "cluster_b", "b.example.com"},
  });
  EXPECT_EQ(0u, retry_plan.currentIndex());
  EXPECT_EQ("A", retry_plan.activeCandidate()->id);
  EXPECT_EQ(2u, retry_plan.remainingEligibleCount());

  ASSERT_TRUE(retry_plan.advanceToNextEligible().has_value());
  EXPECT_EQ(1u, retry_plan.currentIndex());
  EXPECT_EQ("A", retry_plan.activeCandidate()->id);
  EXPECT_EQ(1u, retry_plan.remainingEligibleCount());

  ASSERT_TRUE(retry_plan.advanceToNextEligible().has_value());
  EXPECT_EQ(2u, retry_plan.currentIndex());
  EXPECT_EQ("B", retry_plan.activeCandidate()->id);
  EXPECT_EQ(0u, retry_plan.remainingEligibleCount());

  // Excluding "A" skips all entries sharing id "A" together and lands directly on "B".
  CandidateRoutePlan exclude_plan({
      CandidateRoute{"A", "cluster_a", "a.example.com"},
      CandidateRoute{"A", "cluster_a", "a.example.com"},
      CandidateRoute{"B", "cluster_b", "b.example.com"},
  });
  EXPECT_TRUE(exclude_plan.exclude("A"));
  ASSERT_TRUE(exclude_plan.activeCandidate().has_value());
  EXPECT_EQ(2u, exclude_plan.currentIndex());
  EXPECT_EQ("B", exclude_plan.activeCandidate()->id);
  EXPECT_EQ("cluster_b", exclude_plan.activeCandidate()->cluster_key);
}

TEST(CandidateRoutePlanTest, EmptyIdExcludeIsNoOpAndEmptyFieldsReturnMonostate) {
  CandidateRoutePlan plan({
      CandidateRoute{"", "k0", ""},
      CandidateRoute{"", "k1", ""},
      CandidateRoute{"c2", "k2", ""},
  });

  ASSERT_TRUE(plan.activeCandidate().has_value());
  EXPECT_EQ(std::nullopt, plan.serializeAsString());
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(plan.getField(CandidateRoutePlanFieldId)));
  EXPECT_EQ("k0", absl::get<absl::string_view>(plan.getField(CandidateRoutePlanFieldClusterKey)));
  EXPECT_TRUE(
      absl::holds_alternative<absl::monostate>(plan.getField(CandidateRoutePlanFieldAuthority)));

  // Empty ID exclude is a no-op even when candidates have empty IDs.
  EXPECT_FALSE(plan.exclude(""));
  EXPECT_FALSE(plan.isExcluded(""));
  EXPECT_EQ(0u, plan.currentIndex());
  EXPECT_EQ("k0", plan.activeCandidate()->cluster_key);
}

TEST(CandidateRoutePlanTest, ExhaustedPlanExposesAttemptSummaryFields) {
  CandidateRoutePlan plan({
      CandidateRoute{"c0", "k0", ""},
      CandidateRoute{"c1", "k1", ""},
  });

  plan.recordOutcome(CandidateAttemptOutcome{"c0", 503, std::nullopt});
  EXPECT_EQ(1, absl::get<int64_t>(plan.getField(CandidateRoutePlanFieldAttemptCount)));
  EXPECT_EQ("c0",
            absl::get<absl::string_view>(plan.getField(CandidateRoutePlanFieldLastAttemptedId)));
  EXPECT_EQ(503, absl::get<int64_t>(plan.getField(CandidateRoutePlanFieldLastStatusCode)));

  ASSERT_TRUE(plan.advanceToNextEligible().has_value());
  plan.recordOutcome(CandidateAttemptOutcome{"c1", 429, std::nullopt});
  EXPECT_FALSE(plan.advanceToNextEligible().has_value());

  // Even after exhaustion, summary fields remain readable by access logs and CEL.
  EXPECT_EQ(std::nullopt, plan.serializeAsString());
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(plan.getField(CandidateRoutePlanFieldId)));
  EXPECT_EQ(2, absl::get<int64_t>(plan.getField(CandidateRoutePlanFieldAttemptCount)));
  EXPECT_EQ("c1",
            absl::get<absl::string_view>(plan.getField(CandidateRoutePlanFieldLastAttemptedId)));
  EXPECT_EQ(429, absl::get<int64_t>(plan.getField(CandidateRoutePlanFieldLastStatusCode)));

  // Reset outcome has no status_code -> last_status_code returns monostate.
  plan.recordOutcome(CandidateAttemptOutcome{"c1", std::nullopt,
                                             Http::StreamResetReason::RemoteConnectionFailure});
  EXPECT_EQ(3, absl::get<int64_t>(plan.getField(CandidateRoutePlanFieldAttemptCount)));
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(
      plan.getField(CandidateRoutePlanFieldLastStatusCode)));

  // Status codes exceeding INT64_MAX return monostate rather than wrapping negative.
  plan.recordOutcome(
      CandidateAttemptOutcome{"c1", std::numeric_limits<uint64_t>::max(), std::nullopt});
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(
      plan.getField(CandidateRoutePlanFieldLastStatusCode)));

  // Outcomes with unknown IDs are still stored in outcomes() / attempt_count, while
  // last_attempted_id returns monostate rather than a reallocatable view into outcomes_.
  plan.recordOutcome(CandidateAttemptOutcome{"external-id", 502, std::nullopt});
  EXPECT_EQ(5, absl::get<int64_t>(plan.getField(CandidateRoutePlanFieldAttemptCount)));
  EXPECT_EQ("external-id", plan.outcomes().back().candidate_id);
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(
      plan.getField(CandidateRoutePlanFieldLastAttemptedId)));
}

TEST(CandidateRoutePlanTest, LastAttemptedIdViewStaysValidAcrossOutcomesReallocation) {
  CandidateRoutePlan plan({
      CandidateRoute{"c0", "k0", ""},
      CandidateRoute{"c1", "k1", ""},
  });
  plan.recordOutcome(CandidateAttemptOutcome{"c0", 503, std::nullopt});
  const auto field = plan.getField(CandidateRoutePlanFieldLastAttemptedId);
  ASSERT_TRUE(absl::holds_alternative<absl::string_view>(field));
  const absl::string_view view = absl::get<absl::string_view>(field);

  for (int i = 0; i < 64; ++i) {
    plan.recordOutcome(CandidateAttemptOutcome{"c1", 503, std::nullopt});
  }
  EXPECT_EQ("c0", std::string(view));
}

TEST(CandidateRoutePlanTest, FilterChainLifeSpanIntegrationAndInternalRedirectReset) {
  auto plan = std::make_shared<CandidateRoutePlan>(std::vector<CandidateRoute>{
      CandidateRoute{"c0", "k0", "h0.example.com"},
      CandidateRoute{"c1", "k1", "h1.example.com"},
  });

  auto first_chain =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::FilterChain);
  first_chain->setData(CandidateRoutePlanFilterStateKey, plan,
                       StreamInfo::FilterState::LifeSpan::FilterChain);
  // Add a Request-lifespan sibling so first_chain->parent() is non-null, matching
  // ConnectionManagerImpl::ActiveStream::recreateStream().
  auto request_sibling = std::make_shared<CandidateRoutePlan>(
      std::vector<CandidateRoute>{CandidateRoute{"r0", "k0", ""}});
  EXPECT_FALSE(request_sibling->advanceToNextEligible().has_value());
  first_chain->setData("test.request_scoped_sibling", request_sibling,
                       StreamInfo::FilterState::LifeSpan::Request);

  auto* mutable_plan =
      first_chain->getDataMutable<CandidateRoutePlan>(CandidateRoutePlanFilterStateKey);
  ASSERT_NE(mutable_plan, nullptr);
  mutable_plan->recordOutcome(CandidateAttemptOutcome{"c0", 503, std::nullopt});
  ASSERT_TRUE(mutable_plan->advanceToNextEligible().has_value());
  mutable_plan->recordOutcome(CandidateAttemptOutcome{
      "c1", std::nullopt, Http::StreamResetReason::RemoteConnectionFailure});

  const auto* read_only =
      first_chain->getDataReadOnly<CandidateRoutePlan>(CandidateRoutePlanFilterStateKey);
  ASSERT_NE(read_only, nullptr);
  ASSERT_EQ(2u, read_only->outcomes().size());
  EXPECT_EQ("c0", read_only->outcomes()[0].candidate_id);
  EXPECT_EQ(503u, read_only->outcomes()[0].status_code);
  EXPECT_EQ(std::nullopt, read_only->outcomes()[0].reset_reason);
  EXPECT_EQ("c1", read_only->outcomes()[1].candidate_id);
  EXPECT_EQ(std::nullopt, read_only->outcomes()[1].status_code);
  EXPECT_EQ(Http::StreamResetReason::RemoteConnectionFailure,
            read_only->outcomes()[1].reset_reason);

  // Mirrors ConnectionManagerImpl::ActiveStream::recreateStream(): with a non-null Request-scoped
  // parent, the FilterChain-lifespan plan drops on redirect while the Request sibling survives.
  ASSERT_TRUE(first_chain->hasDataAtOrAboveLifeSpan(StreamInfo::FilterState::LifeSpan::Request));
  ASSERT_NE(nullptr, first_chain->parent());
  StreamInfo::FilterStateImpl redirected_chain(first_chain->parent(),
                                               StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ(nullptr,
            redirected_chain.getDataReadOnly<CandidateRoutePlan>(CandidateRoutePlanFilterStateKey));
  const auto* surviving_sibling =
      redirected_chain.getDataReadOnly<CandidateRoutePlan>("test.request_scoped_sibling");
  ASSERT_NE(nullptr, surviving_sibling);
  EXPECT_FALSE(surviving_sibling->activeCandidate().has_value());
}

} // namespace
} // namespace Router
} // namespace Envoy
