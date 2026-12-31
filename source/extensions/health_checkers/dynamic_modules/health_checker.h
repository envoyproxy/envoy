#pragma once

#include "envoy/config/core/v3/health_check.pb.h"
#include "envoy/data/core/v3/health_check_event.pb.h"
#include "envoy/event/dispatcher.h"

#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/scheduler.h"
#include "source/extensions/health_checkers/common/health_checker_base_impl.h"
#include "source/extensions/health_checkers/dynamic_modules/health_checker_config.h"

#include "absl/container/flat_hash_map.h"

namespace Envoy {
namespace Extensions {
namespace HealthCheckers {
namespace DynamicModules {

/**
 * Interface implemented by a session to receive a health check result on the main thread. This
 * decouples the forwarder from the session's concrete type.
 */
class HealthCheckResultReceiver {
public:
  virtual ~HealthCheckResultReceiver() = default;

  /**
   * Apply a reported health status to the host. Always called on the main thread.
   */
  virtual void reportResult(envoy_dynamic_module_type_host_health health) PURE;
};

/**
 * Passes a report that reached the main thread to its session. The session owns its forwarder and
 * releases it in its teardown, while a scheduler and a queued report refer to it only weakly. So a
 * report never extends the lifetime of the session or of the checker, which must not outlive the
 * cluster, and a report that runs after the teardown is dropped.
 */
class HealthCheckResultForwarder {
public:
  explicit HealthCheckResultForwarder(HealthCheckResultReceiver& receiver) : receiver_(receiver) {}

  /**
   * Called on the main thread by the scheduler target, whose event ID is the reported status.
   */
  void onScheduled(uint64_t health) {
    receiver_.reportResult(static_cast<envoy_dynamic_module_type_host_health>(health));
  }

private:
  HealthCheckResultReceiver& receiver_;
};

using DynamicModuleHealthCheckerSchedulerTarget =
    Extensions::DynamicModules::DynamicModuleSchedulerTarget<HealthCheckResultForwarder>;
using DynamicModuleHealthCheckerSchedulerTargetSharedPtr =
    Extensions::DynamicModules::DynamicModuleSchedulerTargetSharedPtr<HealthCheckResultForwarder>;

/**
 * Thread-safe handle the module uses to report a health check result from any thread. Created via
 * envoy_dynamic_module_callback_health_checker_scheduler_new and destroyed via
 * envoy_dynamic_module_callback_health_checker_scheduler_delete.
 */
using DynamicModuleHealthCheckerScheduler =
    Extensions::DynamicModules::DynamicModuleScheduler<HealthCheckResultForwarder>;

/**
 * Custom health checker that delegates the actual check to a dynamic module. Envoy drives the
 * standard per-host interval/timeout timers, thresholds and event logging via the base class; the
 * module performs the check (optionally on its own thread) and reports each host's health status
 * back through a scheduler.
 */
class DynamicModuleHealthChecker : public Upstream::HealthCheckerImplBase {
public:
  DynamicModuleHealthChecker(const Upstream::Cluster& cluster,
                             const envoy::config::core::v3::HealthCheck& config,
                             DynamicModuleHealthCheckerConfigSharedPtr module_config,
                             Event::Dispatcher& dispatcher, Runtime::Loader& runtime,
                             Random::RandomGenerator& random,
                             Upstream::HealthCheckEventLoggerPtr&& event_logger,
                             Upstream::HealthFlagCallbacks& health_flag_callbacks);

  // Upstream::HealthChecker
  bool supportsHappyEyeballs() const override { return false; }

  /**
   * Per-host health check session. Created on the main thread, one per host.
   */
  class DynamicModuleActiveHealthCheckSession : public ActiveHealthCheckSession,
                                                public HealthCheckResultReceiver {
  public:
    DynamicModuleActiveHealthCheckSession(DynamicModuleHealthChecker& parent,
                                          const Upstream::HostSharedPtr& host);
    ~DynamicModuleActiveHealthCheckSession() override;

    // ActiveHealthCheckSession
    void onInterval() override;
    void onTimeout() override;
    void onDeferredDelete() final;

    // HealthCheckResultReceiver
    void reportResult(envoy_dynamic_module_type_host_health health) override;

    // Accessors used by the ABI callbacks.
    const Upstream::HostSharedPtr& host() const { return host_; }
    void setHealthMetadata(absl::string_view key, absl::string_view value) {
      staged_metadata_.insert_or_assign(std::string(key), std::string(value));
    }
    const DynamicModuleHealthCheckerSchedulerTargetSharedPtr& schedulerTarget() const {
      return scheduler_target_;
    }

  private:
    // Hold our own reference to the config (and therefore the loaded module) so it outlives this
    // session. The owning checker drops its reference before the base class tears down the
    // sessions, so relying on the checker's reference here would be a use-after-free.
    const DynamicModuleHealthCheckerConfigSharedPtr config_;
    envoy_dynamic_module_type_health_checker_session_module_ptr session_module_ptr_{nullptr};
    // Shared with the schedulers of this session. Initialized before the module can create a
    // scheduler and cleared in the teardown.
    const DynamicModuleHealthCheckerSchedulerTargetSharedPtr scheduler_target_;
    // The only lasting strong reference to the forwarder.
    std::shared_ptr<HealthCheckResultForwarder> result_forwarder_;
    // True between onInterval() and a result/timeout. Guards against a late report being applied
    // after the check already resolved (e.g. a result arriving after a timeout).
    bool awaiting_result_{false};
    // Metadata set by the module during the in-flight check. It is moved to the host once the check
    // resolves so that HDS never reports a partially populated set.
    absl::flat_hash_map<std::string, std::string> staged_metadata_;
  };

protected:
  envoy::data::core::v3::HealthCheckerType healthCheckerType() const override {
    return envoy::data::core::v3::DYNAMIC_MODULE;
  }

private:
  // HealthCheckerImplBase
  ActiveHealthCheckSessionPtr makeSession(Upstream::HostSharedPtr host) override {
    return std::make_unique<DynamicModuleActiveHealthCheckSession>(*this, host);
  }

  const DynamicModuleHealthCheckerConfigSharedPtr module_config_;
};

} // namespace DynamicModules
} // namespace HealthCheckers
} // namespace Extensions
} // namespace Envoy
