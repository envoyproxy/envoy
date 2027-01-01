#include "source/extensions/filters/udp/udp_proxy/session_filters/rbac/rbac_filter.h"

#include "envoy/extensions/matching/common_inputs/network/v3/network_inputs.pb.h"

#include "source/common/config/resource_name.h"
#include "source/common/protobuf/protobuf.h"

#include "absl/container/flat_hash_set.h"

namespace Envoy {
namespace Extensions {
namespace UdpFilters {
namespace UdpProxy {
namespace SessionFilters {
namespace RBACFilter {

absl::Status ActionValidationVisitor::performDataInputValidation(
    const Envoy::Matcher::DataInputFactory<Http::HttpMatchingData>&, absl::string_view type_url) {
  namespace inputs = envoy::extensions::matching::common_inputs::network::v3;
  static const absl::flat_hash_set<std::string> allowed_inputs_set{
      Config::getTypeUrl<inputs::DestinationIPInput>(),
      Config::getTypeUrl<inputs::DestinationPortInput>(),
      Config::getTypeUrl<inputs::SourceIPInput>(),
      Config::getTypeUrl<inputs::SourcePortInput>(),
      Config::getTypeUrl<inputs::DirectSourceIPInput>(),
      Config::getTypeUrl<inputs::NetworkNamespaceInput>(),
      Config::getTypeUrl<inputs::FilterStateInput>(),
  };
  if (allowed_inputs_set.contains(type_url)) {
    return absl::OkStatus();
  }
  return absl::InvalidArgumentError(
      fmt::format("UDP session RBAC filter cannot match '{}'", type_url));
}

RoleBasedAccessControlFilterConfig::RoleBasedAccessControlFilterConfig(
    const RbacConfig& proto_config, Stats::Scope& scope,
    Server::Configuration::ServerFactoryContext& context,
    ProtobufMessage::ValidationVisitor& validation_visitor)
    : stats_(Filters::Common::RBAC::generateStats(proto_config.stat_prefix(), "",
                                                  proto_config.shadow_rules_stat_prefix(),
                                                  /*http_filter=*/false, scope)),
      shadow_effective_policy_id_field_(
          proto_config.shadow_rules_stat_prefix() +
          Filters::Common::RBAC::DynamicMetadataKeysSingleton::get().ShadowEffectivePolicyIdField),
      shadow_engine_result_field_(
          proto_config.shadow_rules_stat_prefix() +
          Filters::Common::RBAC::DynamicMetadataKeysSingleton::get().ShadowEngineResultField) {
  THROW_IF_NOT_OK(Filters::Common::RBAC::validateConnectionlessRbacRules(proto_config.rules()));
  THROW_IF_NOT_OK(
      Filters::Common::RBAC::validateConnectionlessRbacRules(proto_config.shadow_rules()));
  engine_ = Filters::Common::RBAC::createEngine(proto_config, context, validation_visitor,
                                                action_validation_visitor_);
  shadow_engine_ = Filters::Common::RBAC::createShadowEngine(
      proto_config, context, validation_visitor, action_validation_visitor_);
}

ReadFilterStatus RoleBasedAccessControlFilter::onNewSession() {
  const auto& addresses = read_callbacks_->streamInfo().downstreamAddressProvider();
  ENVOY_LOG(debug, "checking session {}: remoteIP: {}, localAddress: {}",
            read_callbacks_->sessionId(), addresses.remoteAddress()->asStringView(),
            addresses.localAddress()->asStringView());

  std::string shadow_policy_id;
  checkEngine(Filters::Common::RBAC::EnforcementMode::Shadow, shadow_policy_id);

  std::string policy_id;
  if (checkEngine(Filters::Common::RBAC::EnforcementMode::Enforced, policy_id)) {
    return ReadFilterStatus::Continue;
  }

  denied_ = true;
  read_callbacks_->streamInfo().setConnectionTerminationDetails(
      Filters::Common::RBAC::responseDetail(policy_id.empty() ? "none" : policy_id));
  return ReadFilterStatus::StopIteration;
}

ReadFilterStatus RoleBasedAccessControlFilter::onData(Network::UdpRecvData&) {
  return denied_ ? ReadFilterStatus::StopIteration : ReadFilterStatus::Continue;
}

bool RoleBasedAccessControlFilter::checkEngine(Filters::Common::RBAC::EnforcementMode mode,
                                               std::string& effective_policy_id) {
  const auto* engine = config_->engine(mode);
  if (engine == nullptr) {
    return true;
  }

  const bool allowed =
      engine->handleAction(/*connection=*/{}, read_callbacks_->streamInfo(), &effective_policy_id);
  const absl::string_view log_policy_id =
      effective_policy_id.empty() ? "none" : absl::string_view(effective_policy_id);
  const auto& keys = Filters::Common::RBAC::DynamicMetadataKeysSingleton::get();

  if (mode == Filters::Common::RBAC::EnforcementMode::Shadow) {
    ENVOY_LOG(debug, "shadow {}, matched policy {}", allowed ? "allowed" : "denied", log_policy_id);
    (allowed ? config_->stats().shadow_allowed_ : config_->stats().shadow_denied_).inc();
    setShadowDynamicMetadata(allowed ? keys.EngineResultAllowed : keys.EngineResultDenied,
                             effective_policy_id);
  } else {
    ENVOY_LOG(debug, "enforced {}, matched policy {}", allowed ? "allowed" : "denied",
              log_policy_id);
    (allowed ? config_->stats().allowed_ : config_->stats().denied_).inc();
  }
  return allowed;
}

void RoleBasedAccessControlFilter::setShadowDynamicMetadata(
    const std::string& engine_result, const std::string& effective_policy_id) {
  Protobuf::Struct metrics;
  auto& fields = *metrics.mutable_fields();
  if (!effective_policy_id.empty()) {
    fields[config_->shadowEffectivePolicyIdField()].set_string_value(effective_policy_id);
  }
  fields[config_->shadowEngineResultField()].set_string_value(engine_result);
  read_callbacks_->streamInfo().setDynamicMetadata(std::string(FilterName), metrics);
}

} // namespace RBACFilter
} // namespace SessionFilters
} // namespace UdpProxy
} // namespace UdpFilters
} // namespace Extensions
} // namespace Envoy
