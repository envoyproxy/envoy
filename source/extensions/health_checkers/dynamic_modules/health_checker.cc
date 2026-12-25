#include "source/extensions/health_checkers/dynamic_modules/health_checker.h"

#include "source/common/common/assert.h"

namespace Envoy {
namespace Extensions {
namespace HealthCheckers {
namespace DynamicModules {

DynamicModuleHealthChecker::DynamicModuleHealthChecker(
    const Upstream::Cluster& cluster, const envoy::config::core::v3::HealthCheck& config,
    DynamicModuleHealthCheckerConfigSharedPtr module_config, Event::Dispatcher& dispatcher,
    Runtime::Loader& runtime, Random::RandomGenerator& random,
    Upstream::HealthCheckEventLoggerPtr&& event_logger,
    Upstream::HealthFlagCallbacks& health_flag_callbacks)
    : HealthCheckerImplBase(cluster, config, dispatcher, runtime, random, std::move(event_logger),
                            health_flag_callbacks),
      module_config_(std::move(module_config)) {}

DynamicModuleHealthChecker::DynamicModuleActiveHealthCheckSession::
    DynamicModuleActiveHealthCheckSession(DynamicModuleHealthChecker& parent,
                                          const Upstream::HostSharedPtr& host)
    : ActiveHealthCheckSession(parent, host), config_(parent.module_config_),
      scheduler_target_(std::make_shared<DynamicModuleHealthCheckerSchedulerTarget>()),
      result_forwarder_(std::make_shared<HealthCheckResultForwarder>(*this)) {
  scheduler_target_->initialize(parent.dispatcher_, result_forwarder_);
  session_module_ptr_ = config_->on_session_new_(config_->in_module_config_, this);
}

DynamicModuleHealthChecker::DynamicModuleActiveHealthCheckSession::
    ~DynamicModuleActiveHealthCheckSession() {
  // onDeferredDelete() performs teardown before destruction (the base guarantees it runs and
  // asserts the same in its own destructor).
  ASSERT(session_module_ptr_ == nullptr);
}

void DynamicModuleHealthChecker::DynamicModuleActiveHealthCheckSession::onInterval() {
  if (session_module_ptr_ == nullptr) {
    return;
  }
  awaiting_result_ = true;
  staged_metadata_.clear();
  config_->on_session_on_interval_(session_module_ptr_, this);
}

void DynamicModuleHealthChecker::DynamicModuleActiveHealthCheckSession::onTimeout() {
  awaiting_result_ = false;
  if (session_module_ptr_ != nullptr && config_->on_session_on_timeout_ != nullptr) {
    config_->on_session_on_timeout_(session_module_ptr_);
  }
  host_->setHealthCheckMetadata(std::move(staged_metadata_));
  staged_metadata_.clear();
}

void DynamicModuleHealthChecker::DynamicModuleActiveHealthCheckSession::onDeferredDelete() {
  awaiting_result_ = false;
  // A report made during or after the destroy hook is not posted, and releasing the forwarder drops
  // the reports that are already queued.
  scheduler_target_->clear();
  result_forwarder_.reset();
  if (session_module_ptr_ != nullptr) {
    config_->on_session_destroy_(session_module_ptr_);
    session_module_ptr_ = nullptr;
  }
}

void DynamicModuleHealthChecker::DynamicModuleActiveHealthCheckSession::reportResult(
    envoy_dynamic_module_type_host_health health) {
  // Ignore a result that arrives after the check already resolved (e.g. after a timeout) or after
  // the session was torn down.
  if (!awaiting_result_) {
    return;
  }
  awaiting_result_ = false;
  host_->setHealthCheckMetadata(std::move(staged_metadata_));
  staged_metadata_.clear();
  switch (health) {
  case envoy_dynamic_module_type_host_health_Healthy:
    handleSuccess(false);
    break;
  case envoy_dynamic_module_type_host_health_Degraded:
    handleSuccess(true);
    break;
  case envoy_dynamic_module_type_host_health_Unhealthy:
    handleFailure(envoy::data::core::v3::ACTIVE);
    break;
  }
}

} // namespace DynamicModules
} // namespace HealthCheckers
} // namespace Extensions
} // namespace Envoy
