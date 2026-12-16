#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "envoy/stream_info/filter_state.h"

#include "source/common/runtime/breaking_changes_flags.h"
#include "source/common/runtime/extensible_runtime.h"

#include "absl/flags/declare.h"
#include "absl/flags/flag.h"
#include "absl/strings/string_view.h"

ABSL_DECLARE_FLAG(bool, breaking_change_observability_enabled);

#define OBSERVED_REQUEST_BREAKING_CHANGE(name, filter_state)                                       \
  do {                                                                                             \
    if (::Envoy::Runtime::BreakingChangesTracker::IsEnabled()) {                                   \
      ::Envoy::Runtime::BreakingChangesTracker::fromFilterState(                                   \
          filter_state, StreamInfo::FilterState::LifeSpan::Request)                                \
          .name = 1;                                                                               \
    }                                                                                              \
  } while (false)

#define FEATURE_TRACKER(name) uint64_t name : 1 {0};

#define DECLARE_BREAKING_CHANGE(name) ABSL_DECLARE_FLAG(bool, envoy_reloadable_features_##name);

// Declare all breaking changes flags, so they can be accessed directly for efficiency.
ALL_BREAKING_CHANGES(DECLARE_BREAKING_CHANGE, DECLARE_BREAKING_CHANGE)

// The macros below call the ExtensibleRuntime functions to evaluate a breaking change.
#define BREAKING_CHANGE_ENABLED(name)                                                              \
  ::Envoy::ExtensibleRuntime::runtimeFeatureEnabled(FLAGS_envoy_reloadable_features_##name,        \
                                                    "envoy.reloadable_features." #name)

#define REQUEST_BREAKING_CHANGE_ENABLED(name, stream_info)                                         \
  ::Envoy::ExtensibleRuntime::requestRuntimeFeatureEnabled(                                        \
      FLAGS_envoy_reloadable_features_##name, "envoy.reloadable_features." #name, stream_info)

namespace Envoy {
namespace Runtime {

constexpr absl::string_view BreakingChangesTrackerDataName = "envoy.breaking_changes_tracker";

/**
 * Filter state object that tracks occurrences of breaking changes encountered during request or
 * stream processing.
 *
 * Each breaking change defined in ALL_BREAKING_CHANGES is tracked as a single-bit flag. When
 * breaking change observability is enabled, occurrences are recorded via the
 * OBSERVED_REQUEST_BREAKING_CHANGE macro and can be serialized into access logs via
 * %FILTER_STATE(envoy.breaking_changes_tracker:PLAIN)%.
 */
class BreakingChangesTracker : public StreamInfo::FilterState::Object {
public:
  BreakingChangesTracker() = default;

  static bool IsEnabled() { return absl::GetFlag(FLAGS_breaking_change_observability_enabled); }

  static BreakingChangesTracker&
  fromFilterState(const StreamInfo::FilterStateSharedPtr& filter_state,
                  StreamInfo::FilterState::LifeSpan life_span);

  std::optional<std::string> serializeAsString() const override;

  // Flags tracking breaking changes.
  ALL_BREAKING_CHANGES(FEATURE_TRACKER, FEATURE_TRACKER)
};

} // namespace Runtime
} // namespace Envoy
