#pragma once

#include "envoy/config/rbac/v3/rbac.pb.h"
#include "envoy/stats/stats_macros.h"

#include "source/common/common/fmt.h"
#include "source/common/singleton/const_singleton.h"
#include "source/common/stats/utility.h"
#include "source/extensions/filters/common/rbac/engine_impl.h"
#include "source/extensions/filters/common/rbac/matcher_extension.h"
#include "source/extensions/filters/common/rbac/principal_extension.h"

#include "absl/status/status.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace RBAC {

/**
 * All stats for the enforced rules in RBAC filter. @see stats_macros.h
 */
#define ENFORCE_RBAC_FILTER_STATS(COUNTER)                                                         \
  COUNTER(allowed)                                                                                 \
  COUNTER(denied)

/**
 * All stats for the shadow rules in RBAC filter. @see stats_macros.h
 */
#define SHADOW_RBAC_FILTER_STATS(COUNTER)                                                          \
  COUNTER(shadow_allowed)                                                                          \
  COUNTER(shadow_denied)

// Pre-encoded constant pieces of the per-policy stat names.
struct PerPolicyStatNames {
  explicit PerPolicyStatNames(Stats::SymbolTable& symbol_table);

  Stats::StatNamePool pool_;
  const Stats::StatName policy_tag_;
  const Stats::StatName allowed_;
  const Stats::StatName denied_;
  const Stats::StatName shadow_allowed_;
  const Stats::StatName shadow_denied_;
};

/**
 * Wrapper struct for shadow rules in RBAC filter stats. @see stats_macros.h
 */
struct RoleBasedAccessControlFilterStats {
  ENFORCE_RBAC_FILTER_STATS(GENERATE_COUNTER_STRUCT)
  SHADOW_RBAC_FILTER_STATS(GENERATE_COUNTER_STRUCT)

  Stats::Scope& scope_;

  // Tagged per-policy prefixes "<prefix>.rbac.<rules_prefix>.policy" of the enforced and shadow
  // rules.
  Stats::TaggedStatName per_policy_final_prefix_;
  Stats::TaggedStatName per_policy_final_shadow_prefix_;

  PerPolicyStatNames names_;

  void incPolicyAllowed(absl::string_view name) {
    incCounter(per_policy_final_prefix_, name, names_.allowed_);
  }

  void incPolicyDenied(absl::string_view name) {
    incCounter(per_policy_final_prefix_, name, names_.denied_);
  }

  void incPolicyShadowAllowed(absl::string_view name) {
    incCounter(per_policy_final_shadow_prefix_, name, names_.shadow_allowed_);
  }

  void incPolicyShadowDenied(absl::string_view name) {
    incCounter(per_policy_final_shadow_prefix_, name, names_.shadow_denied_);
  }

  void incCounter(const Stats::TaggedStatName& prefix, absl::string_view policy,
                  Stats::StatName leaf);
};

RoleBasedAccessControlFilterStats generateStats(const std::string& prefix,
                                                const std::string& rules_prefix,
                                                const std::string& shadow_rules_prefix,
                                                bool http_filter, Stats::Scope& scope);

template <class ConfigType>
std::unique_ptr<RoleBasedAccessControlEngine>
createEngine(const ConfigType& config, Server::Configuration::ServerFactoryContext& context,
             ProtobufMessage::ValidationVisitor& validation_visitor,
             ActionValidationVisitor& action_validation_visitor) {
  if (config.has_matcher()) {
    if (config.has_rules()) {
      ENVOY_LOG_MISC(warn, "RBAC rules are ignored when matcher is configured");
    }
    return std::make_unique<RoleBasedAccessControlMatcherEngineImpl>(
        config.matcher(), context, action_validation_visitor, EnforcementMode::Enforced);
  }
  if (config.has_rules()) {
    return std::make_unique<RoleBasedAccessControlEngineImpl>(config.rules(), validation_visitor,
                                                              context, EnforcementMode::Enforced);
  }

  return nullptr;
}

template <class ConfigType>
std::unique_ptr<RoleBasedAccessControlEngine>
createShadowEngine(const ConfigType& config, Server::Configuration::ServerFactoryContext& context,
                   ProtobufMessage::ValidationVisitor& validation_visitor,
                   ActionValidationVisitor& action_validation_visitor) {
  if (config.has_shadow_matcher()) {
    if (config.has_shadow_rules()) {
      ENVOY_LOG_MISC(warn, "RBAC shadow rules are ignored when shadow matcher is configured");
    }
    return std::make_unique<RoleBasedAccessControlMatcherEngineImpl>(
        config.shadow_matcher(), context, action_validation_visitor, EnforcementMode::Shadow);
  }
  if (config.has_shadow_rules()) {
    return std::make_unique<RoleBasedAccessControlEngineImpl>(
        config.shadow_rules(), validation_visitor, context, EnforcementMode::Shadow);
  }

  return nullptr;
}

std::string responseDetail(absl::string_view policy_id);

/**
 * Validate that the RBAC rules do not use HTTP header matchers.
 */
absl::Status validateRbacRules(const envoy::config::rbac::v3::RBAC& rules);

/**
 * Validate that every check in the RBAC rules reads only the stream info, for filters that have
 * no connection, request headers or upstream host. Unknown checks are rejected.
 */
absl::Status validateConnectionlessRbacRules(const envoy::config::rbac::v3::RBAC& rules);

} // namespace RBAC
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
