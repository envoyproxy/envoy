#include "source/extensions/filters/common/fault/fault_evaluation_state.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace Fault {
namespace {

TEST(FaultAbortEvaluationStateTest, EnforcedMatched) {
  FaultAbortEvaluationState state(/*dry_run=*/false, /*matched=*/true);
  EXPECT_FALSE(state.isDryRun());
  EXPECT_TRUE(state.isMatched());
  EXPECT_EQ("enforced", state.mode());
  EXPECT_EQ("matched", state.outcome());
  EXPECT_EQ("mode=enforced,outcome=matched", state.serializeAsString());
  EXPECT_TRUE(state.hasFieldSupport());
  EXPECT_EQ(absl::string_view("enforced"), absl::get<absl::string_view>(state.getField("mode")));
  EXPECT_EQ(absl::string_view("matched"), absl::get<absl::string_view>(state.getField("outcome")));
  EXPECT_TRUE(absl::holds_alternative<absl::monostate>(state.getField("unknown")));
}

TEST(FaultAbortEvaluationStateTest, EnforcedNotMatched) {
  FaultAbortEvaluationState state(/*dry_run=*/false, /*matched=*/false);
  EXPECT_FALSE(state.isDryRun());
  EXPECT_FALSE(state.isMatched());
  EXPECT_EQ("enforced", state.mode());
  EXPECT_EQ("not_matched", state.outcome());
  EXPECT_EQ("mode=enforced,outcome=not_matched", state.serializeAsString());
  EXPECT_EQ(absl::string_view("enforced"), absl::get<absl::string_view>(state.getField("mode")));
  EXPECT_EQ(absl::string_view("not_matched"),
            absl::get<absl::string_view>(state.getField("outcome")));
}

TEST(FaultAbortEvaluationStateTest, DryRunMatched) {
  FaultAbortEvaluationState state(/*dry_run=*/true, /*matched=*/true);
  EXPECT_TRUE(state.isDryRun());
  EXPECT_TRUE(state.isMatched());
  EXPECT_EQ("dry_run", state.mode());
  EXPECT_EQ("matched", state.outcome());
  EXPECT_EQ("mode=dry_run,outcome=matched", state.serializeAsString());
  EXPECT_EQ(absl::string_view("dry_run"), absl::get<absl::string_view>(state.getField("mode")));
  EXPECT_EQ(absl::string_view("matched"), absl::get<absl::string_view>(state.getField("outcome")));
}

TEST(FaultAbortEvaluationStateTest, DryRunNotMatched) {
  FaultAbortEvaluationState state(/*dry_run=*/true, /*matched=*/false);
  EXPECT_TRUE(state.isDryRun());
  EXPECT_FALSE(state.isMatched());
  EXPECT_EQ("dry_run", state.mode());
  EXPECT_EQ("not_matched", state.outcome());
  EXPECT_EQ("mode=dry_run,outcome=not_matched", state.serializeAsString());
  EXPECT_EQ(absl::string_view("dry_run"), absl::get<absl::string_view>(state.getField("mode")));
  EXPECT_EQ(absl::string_view("not_matched"),
            absl::get<absl::string_view>(state.getField("outcome")));
}

} // namespace
} // namespace Fault
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
