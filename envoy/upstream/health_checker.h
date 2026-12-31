#pragma once

#include <functional>
#include <memory>

#include "envoy/data/core/v3/health_check_event.pb.h"
#include "envoy/upstream/upstream.h"

namespace Envoy {
namespace Upstream {

enum class HealthState { Unhealthy, Healthy };

enum class HealthTransition {
  /**
   * Used when the health state of a host hasn't changed.
   */
  Unchanged,
  /**
   * Used when the health state of a host has changed.
   */
  Changed,
  /**
   * Used when the health check result differs from the health state of a host, but a change to the
   * latter is delayed due to healthy/unhealthy threshold settings.
   */
  ChangePending
};

/**
 * Callbacks for reading/writing health flags on a host. This allows indirection required
 * when multiple health checks are configured.
 */
class HealthFlagCallbacks {
public:
  virtual ~HealthFlagCallbacks() = default;
  virtual bool get(const Host& host, Host::HealthFlag flag) PURE;
  virtual void set(Host& host, Host::HealthFlag flag) PURE;
  virtual void clear(Host& host, Host::HealthFlag flag) PURE;
};

/**
 * Default implementation that delegates directly to the host's health flag methods.
 */
class DefaultHealthFlagCallbacks : public HealthFlagCallbacks {
public:
  bool get(const Host& host, Host::HealthFlag flag) override { return host.healthFlagGet(flag); }
  void set(Host& host, Host::HealthFlag flag) override { host.healthFlagSet(flag); }
  void clear(Host& host, Host::HealthFlag flag) override { host.healthFlagClear(flag); }

  static DefaultHealthFlagCallbacks& instance() {
    static DefaultHealthFlagCallbacks instance;
    return instance;
  }
};

/**
 * Wraps active health checking of an upstream cluster.
 */
class HealthChecker {
public:
  virtual ~HealthChecker() = default;

  /**
   * Called when a host has been health checked.
   * @param host supplies the host that was just health checked.
   * @param changed_state supplies whether the health check resulted in a host moving from healthy
   *                       to not healthy or vice versa.
   * @param state result of the current check.
   */
  using HostStatusCb = std::function<void(const HostSharedPtr& host, HealthTransition changed_state,
                                          HealthState current_check_result)>;

  /**
   * Install a callback that will be invoked every time a health check round is completed for
   * a host. The host's health check state may not have changed.
   * @param callback supplies the callback to invoke.
   */
  virtual void addHostCheckCompleteCb(HostStatusCb callback) PURE;

  /**
   * Start cyclic health checking based on the provided settings and the type of health checker.
   */
  virtual void start() PURE;

  /**
   * @return whether this health checker connects using the host's health check address list
   *         (Happy Eyeballs) rather than only the single healthCheckAddress().
   */
  virtual bool supportsHappyEyeballs() const { return true; }
};

using HealthCheckerSharedPtr = std::shared_ptr<HealthChecker>;

std::ostream& operator<<(std::ostream& out, HealthState state);
std::ostream& operator<<(std::ostream& out, HealthTransition changed_state);

/**
 * Sink for health check event logs.
 */
class HealthCheckEventLogger {
public:
  virtual ~HealthCheckEventLogger() = default;

  /**
   * Log an unhealthy host ejection event.
   * @param health_checker_type supplies the type of health checker that generated the event.
   * @param host supplies the host that generated the event.
   * @param failure_type supplies the type of health check failure.
   * @param http_status_code the HTTP status code of the response that triggered the ejection,
   *        or 0 if not applicable (e.g., non-HTTP checkers or network-level failures).
   */
  virtual void logEjectUnhealthy(envoy::data::core::v3::HealthCheckerType health_checker_type,
                                 const HostDescriptionConstSharedPtr& host,
                                 envoy::data::core::v3::HealthCheckFailureType failure_type,
                                 uint64_t http_status_code) PURE;

  /**
   * Log an unhealthy host event.
   * @param health_checker_type supplies the type of health checker that generated the event.
   * @param host supplies the host that generated the event.
   * @param failure_type supplies the type of health check failure.
   * @param first_check whether this is a failure on the first health check for this host.
   * @param http_status_code the HTTP status code of the response that caused this failure,
   *        or 0 if not applicable (e.g., non-HTTP checkers or network-level failures).
   */
  virtual void logUnhealthy(envoy::data::core::v3::HealthCheckerType health_checker_type,
                            const HostDescriptionConstSharedPtr& host,
                            envoy::data::core::v3::HealthCheckFailureType failure_type,
                            bool first_check, uint64_t http_status_code) PURE;

  /**
   * Log a healthy host addition event.
   * @param health_checker_type supplies the type of health checker that generated the event.
   * @param host supplies the host that generated the event.
   * @param first_check whether this is a fast path success on the first health check for this host.
   */
  virtual void logAddHealthy(envoy::data::core::v3::HealthCheckerType health_checker_type,
                             const HostDescriptionConstSharedPtr& host, bool first_check) PURE;

  /**
   * A health check was successful.
   * @param health_checker_type supplies the type of health checker that generated the event.
   * @param host supplies the host that generated the event.
   */
  virtual void
  logSuccessfulHealthCheck(envoy::data::core::v3::HealthCheckerType health_checker_type,
                           const HostDescriptionConstSharedPtr& host) PURE;

  /**
   * Log a degraded healthy host event.
   * @param health_checker_type supplies the type of health checker that generated the event.
   * @param host supplies the host that generated the event.
   */
  virtual void logDegraded(envoy::data::core::v3::HealthCheckerType health_checker_type,
                           const HostDescriptionConstSharedPtr& host) PURE;
  /**
   * Log a no degraded healthy host event.
   * @param health_checker_type supplies the type of health checker that generated the event.
   * @param host supplies the host that generated the event.
   */
  virtual void logNoLongerDegraded(envoy::data::core::v3::HealthCheckerType health_checker_type,
                                   const HostDescriptionConstSharedPtr& host) PURE;
};

using HealthCheckEventLoggerPtr = std::unique_ptr<HealthCheckEventLogger>;

} // namespace Upstream
} // namespace Envoy
