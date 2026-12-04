#include "source/common/listener_manager/fcds_api.h"

#include "envoy/stats/scope.h"

#include "source/common/common/assert.h"
#include "source/common/common/cleanup.h"
#include "source/common/common/thread.h"
#include "source/common/config/utility.h"
#include "source/common/grpc/common.h"
#include "source/common/protobuf/utility.h"

namespace Envoy {
namespace Server {

namespace {

absl::string_view failureReasonDetails(Envoy::Config::ConfigUpdateFailureReason reason) {
  switch (reason) {
  case Envoy::Config::ConfigUpdateFailureReason::ConnectionFailure:
    return "connection failure";
  case Envoy::Config::ConfigUpdateFailureReason::FetchTimedout:
    return "fetch timed out";
  case Envoy::Config::ConfigUpdateFailureReason::UpdateRejected:
    return "update rejected";
  }
  return "unknown failure";
}

} // namespace

FcdsApiImpl::FcdsApiImpl(const envoy::config::core::v3::ConfigSource& fcds_config,
                         const std::string& filter_chain_name,
                         FilterChainUpdateCallbacks& callbacks, Upstream::ClusterManager& cm,
                         Stats::Scope& scope,
                         const Config::ResourceTypeHelper<FilterChainProto>& resource_type_helper,
                         TimeSource& time_source, absl::Status& creation_status)
    : filter_chain_name_(filter_chain_name), callbacks_(callbacks), time_source_(time_source),
      scope_(scope.createScope(absl::StrCat(filter_chain_name, "."))),
      init_target_(absl::StrCat("FCDS init ", filter_chain_name_), [this]() { start(); }) {
  const auto resource_name = resource_type_helper.getResourceName();
  auto subscription_or_error = cm.subscriptionFactory().subscriptionFromConfigSource(
      fcds_config, Grpc::Common::typeUrl(resource_name), *scope_, *this,
      resource_type_helper.resourceDecoder(), {});
  SET_AND_RETURN_IF_NOT_OK(subscription_or_error.status(), creation_status);
  subscription_ = std::move(subscription_or_error).value();
}

FcdsApiImpl::FcdsApiImpl(const std::string& filter_chain_name,
                         FilterChainUpdateCallbacks& callbacks, TimeSource& time_source)
    : filter_chain_name_(filter_chain_name), callbacks_(callbacks), time_source_(time_source),
      init_target_(absl::StrCat("FCDS init ", filter_chain_name_), [] {}) {}

FcdsApiImpl::~FcdsApiImpl() {
  // If we get destroyed during initialization, make sure we signal that we "initialized".
  init_target_.ready();
}

void FcdsApiImpl::start() {
  if (!started_) {
    ENVOY_LOG(debug, "starting FCDS subscription for resource: {}", filter_chain_name_);
    started_ = true;
    subscription_->start({filter_chain_name_});
  }
}

void FcdsApiImpl::setFilterChain(Network::DrainableFilterChainSharedPtr&& filter_chain) {
  filter_chain_ = std::move(filter_chain);
  if (warming_config_.has_value()) {
    active_config_ = std::move(warming_config_);
    warming_config_.reset();
  }
  init_target_.ready();
}

void FcdsApiImpl::recordUpdateFailure(absl::string_view details, absl::string_view version_info) {
  // Intentionally omit failed_configuration: besides saving memory, a rejected FilterChain may
  // contain an unknown @type URL that would break /config_dump JSON serialization.
  error_state_ = std::make_unique<envoy::admin::v3::UpdateFailureState>();
  TimestampUtil::systemClockToTimestamp(time_source_.systemTime(),
                                        *error_state_->mutable_last_update_attempt());
  error_state_->set_details(std::string(details));
  if (!version_info.empty()) {
    error_state_->set_version_info(std::string(version_info));
  }
}

absl::Status
FcdsApiImpl::onConfigUpdate(const std::vector<Config::DecodedResourceRef>& added_resources,
                            const Protobuf::RepeatedPtrField<std::string>& removed_resources,
                            const std::string& system_version_info) {
  recorded_update_failure_ = false;
  const size_t added = added_resources.size();
  const size_t removed = removed_resources.size();
  ENVOY_LOG(info, "fcds: config update received for name {}: added/updated: {}, removed: {}",
            filter_chain_name_, added, removed);
  OptRef<const FilterChainProto> updated_or_removed;
  std::string resource_version = system_version_info;
  if (added == 0 && removed == 0) {
    // Heart-beat message.
    system_version_info_ = system_version_info;
    return absl::OkStatus();
  } else if (added == 1 && removed == 0) {
    // Updated or added.
    if (!added_resources[0].get().version().empty()) {
      resource_version = added_resources[0].get().version();
    }
    updated_or_removed = makeOptRef(
        Protobuf::DynamicCastMessage<FilterChainProto>(added_resources[0].get().resource()));
    if (updated_or_removed->name() != filter_chain_name_) {
      constexpr absl::string_view error_msg = "Invalid FCDS update: invalid filter chain name";
      recordUpdateFailure(error_msg, resource_version);
      recorded_update_failure_ = true;
      return absl::InvalidArgumentError(error_msg);
    }
  } else if (added == 0 && removed == 1) {
    // Removed: updated_or_removed is set to nil.
    if (removed_resources[0] != filter_chain_name_) {
      constexpr absl::string_view error_msg =
          "Invalid FCDS update: invalid removed filter chain name";
      recordUpdateFailure(error_msg, system_version_info);
      recorded_update_failure_ = true;
      return absl::InvalidArgumentError(error_msg);
    }
  } else {
    // Invalid: both added and removed.
    constexpr absl::string_view error_msg =
        "Invalid FCDS update: cannot add and remove in the same update";
    recordUpdateFailure(error_msg, system_version_info);
    recorded_update_failure_ = true;
    return absl::InvalidArgumentError(error_msg);
  }
  if (updated_or_removed) {
    absl::StatusOr<bool> updated = update(*updated_or_removed, resource_version);
    if (!updated.ok()) {
      recorded_update_failure_ = true;
      return updated.status();
    }
    if (!*updated) {
      return absl::OkStatus();
    }
  } else {
    remove();
  }
  // Record the version only after an update or removal is actually applied, matching the CDS
  // behavior of advancing the version on applied changes rather than skipped or rejected ones.
  system_version_info_ = system_version_info;
  return absl::OkStatus();
}

absl::StatusOr<bool> FcdsApiImpl::update(const FilterChainProto& filter_chain,
                                         absl::string_view version_info) {
  const uint64_t new_hash = MessageUtil::hash(filter_chain);
  if (config_hash_ == new_hash) {
    ENVOY_LOG(debug, "fcds: skip update for name {}", filter_chain_name_);
    error_state_.reset();
    return false;
  }
  // Store compact serialized bytes before invoking callbacks because onFilterChainUpdated() may
  // warm and commit synchronously via setFilterChain().
  std::optional<ConfigInfo> previous_warming = std::move(warming_config_);
  warming_config_.emplace(ConfigInfo{filter_chain.SerializeAsString(), std::string(version_info),
                                     time_source_.systemTime()});
  bool applied = false;
  Cleanup restore_warming([this, &applied, &previous_warming]() {
    if (!applied) {
      warming_config_ = std::move(previous_warming);
    }
  });
  absl::Status status;
  // Building a filter chain can throw.
  TRY_ASSERT_MAIN_THREAD { status = callbacks_.onFilterChainUpdated(filter_chain); }
  END_TRY
  CATCH(const EnvoyException& e, { status = absl::InvalidArgumentError(e.what()); });
  if (!status.ok()) {
    recordUpdateFailure(status.message(), version_info);
    return status;
  }
  applied = true;
  // Delay readiness until the filter chain runtime instance is constructed.
  config_hash_ = new_hash;
  error_state_.reset();
  return true;
}

void FcdsApiImpl::remove() {
  if (filter_chain_) {
    Network::DrainableFilterChainSharedPtr draining = std::move(filter_chain_);
    callbacks_.onFilterChainRemoved(std::move(draining));
  }
  config_hash_.reset();
  active_config_.reset();
  warming_config_.reset();
  error_state_.reset();
  init_target_.ready();
}

absl::Status FcdsApiImpl::onConfigUpdate(const std::vector<Config::DecodedResourceRef>& resources,
                                         const std::string& version_info) {
  for (const auto& resource : resources) {
    if (resource.get().name() == filter_chain_name_) {
      return onConfigUpdate({resource}, {}, version_info);
    }
  }
  Protobuf::RepeatedPtrField<std::string> removed;
  removed.Add(std::string(filter_chain_name_));
  return onConfigUpdate({}, removed, version_info);
}

void FcdsApiImpl::onConfigUpdateFailed(Envoy::Config::ConfigUpdateFailureReason reason,
                                       const EnvoyException* e) {
  ENVOY_LOG(warn, "fcds: update failed due to reason: {}", static_cast<int>(reason));
  if (e != nullptr) {
    ENVOY_LOG(warn, "fcds: failure details: {}", e->what());
  }
  const bool already_recorded =
      reason == Envoy::Config::ConfigUpdateFailureReason::UpdateRejected &&
      recorded_update_failure_;
  recorded_update_failure_ = false;
  if (!already_recorded) {
    recordUpdateFailure(e != nullptr ? e->what() : failureReasonDetails(reason), "");
  }
  init_target_.ready();
}

FcdsFilterChainFactoryContextImpl::FcdsFilterChainFactoryContextImpl(
    Server::Configuration::ServerFactoryContext& server_context,
    const FilterChainProto& filter_chain)
    : server_context_(server_context), scope_(server_context_.scope().createScope("")),
      prefixed_scope_(server_context_.scope().createScope(
          absl::StrCat("filter_chain.", filter_chain.name(), "."))),
      init_manager_(absl::StrCat("fcds_filter_chain ", filter_chain.name())),
      transport_socket_factory_context_(
          server_context_, server_context_.serverScope(),
          server_context_.messageValidationContext().dynamicValidationVisitor(), init_manager_) {}

void FcdsFilterChainFactoryContextImpl::initialize(std::function<void()> completion) {
  ASSERT(init_watcher_ == nullptr);
  init_watcher_ = std::make_unique<Init::WatcherImpl>("fcds warming", std::move(completion));
  init_manager_.initialize(*init_watcher_);
}

Common::CallbackHandlePtr
FcdsFilterChainFactoryContextImpl::addOnDrainCloseCb(Network::DrainDirection, DrainCloseCb) const {
  IS_ENVOY_BUG("Unexpected function call");
  return nullptr;
}

bool FcdsFilterChainFactoryContextImpl::drainClose(Network::DrainDirection scope) const {
  return is_draining_.load() || server_context_.drainManager().drainClose(scope);
}

Network::DrainDecision& FcdsFilterChainFactoryContextImpl::drainDecision() { return *this; }

Init::Manager& FcdsFilterChainFactoryContextImpl::initManager() { return init_manager_; }

ProtobufMessage::ValidationVisitor& FcdsFilterChainFactoryContextImpl::messageValidationVisitor() {
  return server_context_.messageValidationVisitor();
}

Stats::Scope& FcdsFilterChainFactoryContextImpl::scope() { return *scope_; }
Stats::Scope& FcdsFilterChainFactoryContextImpl::prefixedScope() { return *prefixed_scope_; }

Configuration::ServerFactoryContext& FcdsFilterChainFactoryContextImpl::serverFactoryContext() {
  return server_context_;
}

envoy::config::core::v3::TrafficDirection FcdsFilterChainFactoryContextImpl::direction() const {
  return envoy::config::core::v3::TrafficDirection::UNSPECIFIED;
}
bool FcdsFilterChainFactoryContextImpl::isQuic() const { return false; }
bool FcdsFilterChainFactoryContextImpl::shouldBypassOverloadManager() const { return false; }

} // namespace Server
} // namespace Envoy
