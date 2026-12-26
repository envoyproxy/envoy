#pragma once

#include <optional>
#include <string>

#include "envoy/stream_info/filter_state.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace Fault {

/**
 * FilterState object recording the outcome of evaluating an abort fault rule (both matched and
 * not_matched) in either enforced or dry_run mode.
 */
class FaultAbortEvaluationState : public StreamInfo::FilterState::Object {
public:
  FaultAbortEvaluationState(bool dry_run, bool matched) : dry_run_(dry_run), matched_(matched) {}

  bool isDryRun() const { return dry_run_; }
  bool isMatched() const { return matched_; }

  absl::string_view mode() const { return dry_run_ ? "dry_run" : "enforced"; }
  absl::string_view outcome() const { return matched_ ? "matched" : "not_matched"; }

  std::optional<std::string> serializeAsString() const override {
    return absl::StrCat("mode=", mode(), ",outcome=", outcome());
  }

  bool hasFieldSupport() const override { return true; }

  FieldType getField(absl::string_view field_name) const override {
    if (field_name == "mode") {
      return mode();
    }
    if (field_name == "outcome") {
      return outcome();
    }
    return {};
  }

private:
  const bool dry_run_;
  const bool matched_;
};

} // namespace Fault
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
