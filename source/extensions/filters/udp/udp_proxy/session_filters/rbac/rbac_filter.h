#pragma once

#include <memory>
#include <string>

#include "envoy/extensions/filters/udp/udp_proxy/session/rbac/v3/rbac.pb.h"
#include "envoy/network/filter.h"
#include "envoy/server/factory_context.h"

#include "source/common/common/logger.h"
#include "source/extensions/filters/common/rbac/engine_impl.h"
#include "source/extensions/filters/common/rbac/utility.h"

namespace Envoy {
namespace Extensions {
namespace UdpFilters {
namespace UdpProxy {
namespace SessionFilters {
namespace RBACFilter {

using RbacConfig = envoy::extensions::filters::udp::udp_proxy::session::rbac::v3::RBAC;
using ReadFilter = Network::UdpSessionReadFilter;
using ReadFilterStatus = Network::UdpSessionReadFilterStatus;
using ReadFilterCallbacks = Network::UdpSessionReadFilterCallbacks;

inline constexpr absl::string_view FilterName = "envoy.filters.udp.session.rbac";

// Accepts only matcher inputs that a UDP session has: addresses and filter state.
class ActionValidationVisitor : public Filters::Common::RBAC::ActionValidationVisitor {
public:
  absl::Status performDataInputValidation(
      const Envoy::Matcher::DataInputFactory<Http::HttpMatchingData>& data_input,
      absl::string_view type_url) override;
};

/**
 * Configuration for the UDP session RBAC filter, shared across all sessions and workers.
 */
class RoleBasedAccessControlFilterConfig {
public:
  RoleBasedAccessControlFilterConfig(const RbacConfig& proto_config, Stats::Scope& scope,
                                     Server::Configuration::ServerFactoryContext& context,
                                     ProtobufMessage::ValidationVisitor& validation_visitor);

  Filters::Common::RBAC::RoleBasedAccessControlFilterStats& stats() { return stats_; }
  const std::string& shadowEffectivePolicyIdField() const {
    return shadow_effective_policy_id_field_;
  }
  const std::string& shadowEngineResultField() const { return shadow_engine_result_field_; }

  const Filters::Common::RBAC::RoleBasedAccessControlEngine*
  engine(Filters::Common::RBAC::EnforcementMode mode) const {
    return mode == Filters::Common::RBAC::EnforcementMode::Enforced ? engine_.get()
                                                                    : shadow_engine_.get();
  }

private:
  Filters::Common::RBAC::RoleBasedAccessControlFilterStats stats_;
  const std::string shadow_effective_policy_id_field_;
  const std::string shadow_engine_result_field_;

  ActionValidationVisitor action_validation_visitor_;
  std::unique_ptr<const Filters::Common::RBAC::RoleBasedAccessControlEngine> engine_;
  std::unique_ptr<const Filters::Common::RBAC::RoleBasedAccessControlEngine> shadow_engine_;
};

using RoleBasedAccessControlFilterConfigSharedPtr =
    std::shared_ptr<RoleBasedAccessControlFilterConfig>;

/**
 * Evaluates the RBAC policy once, when a UDP session starts. A denied session gets no upstream and
 * its later datagrams are dropped.
 */
class RoleBasedAccessControlFilter : public ReadFilter, Logger::Loggable<Logger::Id::rbac> {
public:
  explicit RoleBasedAccessControlFilter(RoleBasedAccessControlFilterConfigSharedPtr config)
      : config_(std::move(config)) {}

  // Network::UdpSessionReadFilter
  ReadFilterStatus onNewSession() override;
  ReadFilterStatus onData(Network::UdpRecvData& data) override;
  void initializeReadFilterCallbacks(ReadFilterCallbacks& callbacks) override {
    read_callbacks_ = &callbacks;
  }

private:
  // Returns whether the engine for the mode allows the session, or true if it isn't configured.
  bool checkEngine(Filters::Common::RBAC::EnforcementMode mode, std::string& effective_policy_id);
  void setShadowDynamicMetadata(const std::string& engine_result,
                                const std::string& effective_policy_id);

  const RoleBasedAccessControlFilterConfigSharedPtr config_;
  ReadFilterCallbacks* read_callbacks_{};
  bool denied_{false};
};

} // namespace RBACFilter
} // namespace SessionFilters
} // namespace UdpProxy
} // namespace UdpFilters
} // namespace Extensions
} // namespace Envoy
