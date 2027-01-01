#include "source/extensions/filters/common/rbac/utility.h"

#include <string>

#include "source/common/config/utility.h"
#include "source/common/config/well_known_names.h"

#include "absl/container/inlined_vector.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/strip.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace RBAC {

static absl::Status validateFail(const std::string& header) {
  return absl::InvalidArgumentError(fmt::format(
      "Found header({}) rule. HTTP header rules are unsupported in network filters.", header));
}

static absl::Status validatePermission(const envoy::config::rbac::v3::Permission& permission) {
  if (permission.has_header()) {
    return validateFail(permission.header().DebugString());
  }
  if (permission.has_and_rules()) {
    for (const auto& r : permission.and_rules().rules()) {
      RETURN_IF_NOT_OK(validatePermission(r));
    }
  }
  if (permission.has_or_rules()) {
    for (const auto& r : permission.or_rules().rules()) {
      RETURN_IF_NOT_OK(validatePermission(r));
    }
  }
  if (permission.has_not_rule()) {
    RETURN_IF_NOT_OK(validatePermission(permission.not_rule()));
  }
  return absl::OkStatus();
}

static absl::Status validatePrincipal(const envoy::config::rbac::v3::Principal& principal) {
  if (principal.has_header()) {
    return validateFail(principal.header().DebugString());
  }
  if (principal.has_and_ids()) {
    for (const auto& r : principal.and_ids().ids()) {
      RETURN_IF_NOT_OK(validatePrincipal(r));
    }
  }
  if (principal.has_or_ids()) {
    for (const auto& r : principal.or_ids().ids()) {
      RETURN_IF_NOT_OK(validatePrincipal(r));
    }
  }
  if (principal.has_not_id()) {
    RETURN_IF_NOT_OK(validatePrincipal(principal.not_id()));
  }
  return absl::OkStatus();
}

absl::Status validateRbacRules(const envoy::config::rbac::v3::RBAC& rules) {
  for (const auto& policy : rules.policies()) {
    for (const auto& permission : policy.second.permissions()) {
      RETURN_IF_NOT_OK(validatePermission(permission));
    }
    for (const auto& principal : policy.second.principals()) {
      RETURN_IF_NOT_OK(validatePrincipal(principal));
    }
  }
  return absl::OkStatus();
}

namespace {

absl::Status unsupportedCheck(absl::string_view check) {
  return absl::InvalidArgumentError(
      fmt::format("RBAC check '{}' is not supported without a connection", check));
}

// Rejects the set field of a oneof, or an unset oneof.
absl::Status unsupportedCheck(const Protobuf::Descriptor& descriptor, int field_number) {
  const Protobuf::FieldDescriptor* field = descriptor.FindFieldByNumber(field_number);
  return unsupportedCheck(field == nullptr ? "unset" : field->name());
}

// Returns an error unless the extension needs nothing beyond the stream info.
template <class Factory>
absl::Status validateExtension(const envoy::config::core::v3::TypedExtensionConfig& config) {
  const auto* factory = Config::Utility::getFactory<Factory>(config);
  // Engine creation reports an unknown extension.
  if (factory == nullptr) {
    return absl::OkStatus();
  }
  const CheckRequirements requirements = factory->requirements();
  if (requirements.connection || requirements.request_headers || requirements.upstream_host) {
    return absl::InvalidArgumentError(
        fmt::format("RBAC extension '{}' is not supported without a connection", config.name()));
  }
  return absl::OkStatus();
}

absl::Status validateSourcedMetadata(const envoy::config::rbac::v3::SourcedMetadata& metadata) {
  if (metadata.metadata_source() != envoy::config::rbac::v3::MetadataSource::DYNAMIC) {
    return unsupportedCheck("sourced_metadata with a non-dynamic metadata_source");
  }
  return absl::OkStatus();
}

absl::Status
validateConnectionlessPermission(const envoy::config::rbac::v3::Permission& permission) {
  using Permission = envoy::config::rbac::v3::Permission;
  switch (permission.rule_case()) {
  case Permission::RuleCase::kAndRules:
    for (const auto& rule : permission.and_rules().rules()) {
      RETURN_IF_NOT_OK(validateConnectionlessPermission(rule));
    }
    return absl::OkStatus();
  case Permission::RuleCase::kOrRules:
    for (const auto& rule : permission.or_rules().rules()) {
      RETURN_IF_NOT_OK(validateConnectionlessPermission(rule));
    }
    return absl::OkStatus();
  case Permission::RuleCase::kNotRule:
    return validateConnectionlessPermission(permission.not_rule());
  case Permission::RuleCase::kAny:
  case Permission::RuleCase::kDestinationIp:
  case Permission::RuleCase::kDestinationPort:
  case Permission::RuleCase::kDestinationPortRange:
  case Permission::RuleCase::kMetadata:
    return absl::OkStatus();
  case Permission::RuleCase::kSourcedMetadata:
    return validateSourcedMetadata(permission.sourced_metadata());
  case Permission::RuleCase::kMatcher:
    return validateExtension<MatcherExtensionFactory>(permission.matcher());
  default:
    return unsupportedCheck(*Permission::descriptor(), permission.rule_case());
  }
}

absl::Status validateConnectionlessPrincipal(const envoy::config::rbac::v3::Principal& principal) {
  using Principal = envoy::config::rbac::v3::Principal;
  switch (principal.identifier_case()) {
  case Principal::IdentifierCase::kAndIds:
    for (const auto& id : principal.and_ids().ids()) {
      RETURN_IF_NOT_OK(validateConnectionlessPrincipal(id));
    }
    return absl::OkStatus();
  case Principal::IdentifierCase::kOrIds:
    for (const auto& id : principal.or_ids().ids()) {
      RETURN_IF_NOT_OK(validateConnectionlessPrincipal(id));
    }
    return absl::OkStatus();
  case Principal::IdentifierCase::kNotId:
    return validateConnectionlessPrincipal(principal.not_id());
  case Principal::IdentifierCase::kAny:
  case Principal::IdentifierCase::kDirectRemoteIp:
  case Principal::IdentifierCase::kRemoteIp:
  case Principal::IdentifierCase::kMetadata:
  case Principal::IdentifierCase::kFilterState:
    return absl::OkStatus();
  case Principal::IdentifierCase::kSourcedMetadata:
    return validateSourcedMetadata(principal.sourced_metadata());
  case Principal::IdentifierCase::kCustom:
    return validateExtension<PrincipalExtensionFactory>(principal.custom());
  default:
    return unsupportedCheck(*Principal::descriptor(), principal.identifier_case());
  }
}

} // namespace

absl::Status validateConnectionlessRbacRules(const envoy::config::rbac::v3::RBAC& rules) {
  for (const auto& [name, policy] : rules.policies()) {
    if (policy.has_condition() || policy.has_checked_condition()) {
      return absl::InvalidArgumentError(
          fmt::format("RBAC policy '{}': conditions are not supported without a connection", name));
    }
    for (const auto& permission : policy.permissions()) {
      RETURN_IF_NOT_OK(validateConnectionlessPermission(permission));
    }
    for (const auto& principal : policy.principals()) {
      RETURN_IF_NOT_OK(validateConnectionlessPrincipal(principal));
    }
  }
  return absl::OkStatus();
}

namespace {

// Joins the non-empty pieces with dots.
std::string dotJoin(std::initializer_list<absl::string_view> pieces) {
  absl::InlinedVector<absl::string_view, 4> non_empty;
  for (const absl::string_view piece : pieces) {
    if (!piece.empty()) {
      non_empty.push_back(piece);
    }
  }
  return absl::StrJoin(non_empty, ".");
}

// Builds the tagged prefix "<prefix>.rbac.<group_prefix>[.policy]" of one stats group (enforced
// or shadow). The flat name is identical to the legacy one.
Stats::TaggedStatName makeTaggedPrefix(absl::string_view prefix, absl::string_view group_prefix,
                                       bool http_filter, bool per_policy,
                                       Stats::SymbolTable& symbol_table) {
  // Tolerate trailing dots in the configured prefixes.
  prefix = absl::StripSuffix(prefix, ".");
  group_prefix = absl::StripSuffix(group_prefix, ".");

  const bool non_tagged_prefix = http_filter || prefix.empty();

  const std::string flat = dotJoin({prefix, "rbac", group_prefix, per_policy ? "policy" : ""});
  const std::string base =
      dotJoin({non_tagged_prefix ? prefix : "", per_policy ? "rbac.policy" : "rbac"});

  // Only the network filter's own stat_prefix becomes a tag. The HTTP filter's parent prefix
  // normally lives in the prefixed scope; when it is a flat prefix instead it is left untagged.
  absl::InlinedVector<Stats::TagStringView, 2> tags;
  if (!non_tagged_prefix) {
    tags.push_back({Config::TagNames::get().RBAC_PREFIX, prefix});
  }
  if (!group_prefix.empty()) {
    // TODO(wbpcode): consider to unify the tag name for HTTP and network filters.
    const absl::string_view tag_name = http_filter ? Config::TagNames::get().RBAC_HTTP_PREFIX
                                                   : Config::TagNames::get().RBAC_RULES_PREFIX;
    tags.push_back({tag_name, group_prefix});
  }
  return {symbol_table, base, tags, flat, /*sanitize=*/false};
}

} // namespace

PerPolicyStatNames::PerPolicyStatNames(Stats::SymbolTable& symbol_table)
    : pool_(symbol_table), policy_tag_(pool_.add(Config::TagNames::get().RBAC_POLICY_NAME)),
      allowed_(pool_.add("allowed")), denied_(pool_.add("denied")),
      shadow_allowed_(pool_.add("shadow_allowed")), shadow_denied_(pool_.add("shadow_denied")) {}

RoleBasedAccessControlFilterStats generateStats(const std::string& prefix,
                                                const std::string& rules_prefix,
                                                const std::string& shadow_rules_prefix,
                                                bool http_filter, Stats::Scope& scope) {
  Stats::SymbolTable& symbol_table = scope.symbolTable();
  const auto rules = makeTaggedPrefix(prefix, rules_prefix, http_filter, false, symbol_table);
  const auto shadow =
      makeTaggedPrefix(prefix, shadow_rules_prefix, http_filter, false, symbol_table);
  Stats::LiteScopeHelper rules_helper(scope, rules.baseName(), rules.tags(), rules.name());
  Stats::LiteScopeHelper shadow_helper(scope, shadow.baseName(), shadow.tags(), shadow.name());
  return {
      ENFORCE_RBAC_FILTER_STATS(POOL_COUNTER(rules_helper))
          SHADOW_RBAC_FILTER_STATS(POOL_COUNTER(shadow_helper)) scope,
      makeTaggedPrefix(prefix, rules_prefix, http_filter, true, symbol_table),
      makeTaggedPrefix(prefix, shadow_rules_prefix, http_filter, true, symbol_table),
      PerPolicyStatNames(symbol_table),
  };
}

void RoleBasedAccessControlFilterStats::incCounter(const Stats::TaggedStatName& prefix,
                                                   absl::string_view policy, Stats::StatName leaf) {
  Stats::SymbolTable& symbol_table = scope_.symbolTable();
  const Stats::StatNameDynamicStorage policy_name(policy, symbol_table);

  // Flat name "<prefix>.<policy>.<leaf>", tag-extracted name "<base>.<leaf>", policy name tag.
  const Stats::StatNameJoiner flat_name({prefix.name(), policy_name.statName(), leaf},
                                        symbol_table);
  const Stats::StatNameJoiner base_name({prefix.baseName(), leaf}, symbol_table);

  Stats::StatNameTagVec tags(prefix.tags().begin(), prefix.tags().end());
  tags.emplace_back(names_.policy_tag_, policy_name.statName());
  scope_.counterFromTaggedName(base_name.statName(), tags, flat_name.statName()).inc();
}

std::string responseDetail(absl::string_view policy_id) {
  // Replace whitespaces in policy_id with '_' to avoid breaking the access log (inconsistent number
  // of segments between log entries when the separator is whitespace).
  const std::string sanitized = StringUtil::replaceAllEmptySpace(policy_id);
  return fmt::format("rbac_access_denied_matched_policy[{}]", sanitized);
}

} // namespace RBAC
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
