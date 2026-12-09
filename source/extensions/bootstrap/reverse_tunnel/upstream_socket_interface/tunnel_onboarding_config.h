#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "envoy/common/time.h"
#include "envoy/init/manager.h"

#include "source/common/init/target_impl.h"
#include "source/common/runtime/runtime_protos.h"
#include "source/extensions/bootstrap/reverse_tunnel/common/reverse_connection_utility.h"

#include "absl/container/flat_hash_map.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

/**
 * One listener's onboarding config, built on the main thread and carried with each tunnel the
 * listener accepts. Every value is fixed at construction except the validity flag, which the
 * registry sets on the one config elected for the cluster and clears on the others: the newest
 * live config that has accepted a tunnel. This config's filter config going away clears it for
 * good.
 */
class TunnelOnboardingConfig {
public:
  // The RPING interval's upward jitter, which UpstreamSocketManager applies to every send timer.
  static constexpr uint64_t kPingJitterPercent = 15;
  // The redial delay a back-off entry covers, the initiator's default maintain interval.
  static constexpr std::chrono::milliseconds kRedialDelay{
      ReverseConnectionUtility::kDefaultMaintainIntervalMs};

  /**
   * @param responder_cluster the reverse connection cluster whose pool takes the tunnels.
   * @param min_idle_per_worker the parked tunnels each node keeps on each worker.
   * @param ping_interval the listener's RPING interval.
   * @param failure_window an onboarded tunnel that closes within this time of its onboarding
   *        failed: the cluster keepalive's interval, its jitter, its timeout and one second.
   * @param backoff_by_tenant true when the listener binds only the tenant, so back-off holds the
   *        whole tenant rather than one of the node identifiers the tenant may claim.
   * @param enabled the runtime flag, which the filter factory always sets, or nullptr in tests.
   */
  TunnelOnboardingConfig(std::string responder_cluster, uint32_t min_idle_per_worker,
                         std::chrono::milliseconds ping_interval,
                         std::chrono::milliseconds failure_window, bool backoff_by_tenant,
                         std::unique_ptr<Runtime::FeatureFlag> enabled);

  const std::string& responderCluster() const { return responder_cluster_; }
  uint32_t minIdlePerWorker() const { return min_idle_per_worker_; }
  std::chrono::milliseconds pingInterval() const { return ping_interval_; }
  std::chrono::milliseconds failureWindow() const { return failure_window_; }
  bool backoffByTenant() const { return backoff_by_tenant_; }

  /**
   * @return how long back-off holds a key after an onboarded tunnel fails: one RPING interval with
   *         its full jitter, the redial delay and the failure window, so a node's replacement
   *         tunnel still finds the key at its first answered echo.
   */
  std::chrono::milliseconds backoffDuration() const;

  /**
   * @return true unless the runtime flag turns onboarding off.
   */
  bool enabledByRuntime() const;

  bool valid() const { return valid_.load(std::memory_order_acquire); }
  void invalidate() const { valid_.store(false, std::memory_order_release); }
  // Called only by the registry, under its mutex, for a config whose filter config is alive.
  void restore() const { valid_.store(true, std::memory_order_release); }

private:
  const std::string responder_cluster_;
  const uint32_t min_idle_per_worker_;
  const std::chrono::milliseconds ping_interval_;
  const std::chrono::milliseconds failure_window_;
  const bool backoff_by_tenant_;
  const std::unique_ptr<Runtime::FeatureFlag> enabled_;
  mutable std::atomic<bool> valid_{true};
};

using TunnelOnboardingConfigConstSharedPtr = std::shared_ptr<const TunnelOnboardingConfig>;

class TunnelOnboardingRegistry;

/**
 * Ties a live onboarding config to the registry of its cluster. Owned by the filter config that
 * built the onboarding config, and clears that config's validity flag when it goes.
 */
class TunnelOnboardingRegistration {
public:
  ~TunnelOnboardingRegistration();

  /**
   * @return the target to add to the listener's init manager. It ends the window in which a second
   *         filter chain of the same listener build onboarding into the same cluster is refused.
   */
  const Init::Target& initTarget() const { return init_target_; }

  /**
   * Called for each tunnel the filter config accepts. Marks this config as having accepted one and
   * elects the cluster's config again: the newest live config that has accepted a tunnel onboards
   * and every other config for the cluster stops.
   * @return 1 if this call replaced the cluster's elected config, 0 otherwise.
   */
  uint32_t onTunnelAccepted();

private:
  friend class TunnelOnboardingRegistry;

  TunnelOnboardingRegistration(std::shared_ptr<TunnelOnboardingRegistry> registry,
                               TunnelOnboardingConfigConstSharedPtr config,
                               const Init::Manager& init_manager);

  const std::shared_ptr<TunnelOnboardingRegistry> registry_;
  const TunnelOnboardingConfigConstSharedPtr config_;
  // The init manager of the listener build, compared only and only while that build has not
  // started to initialize, when it is alive. Cleared under the registry's mutex once the build
  // initializes.
  const Init::Manager* building_init_manager_;
  // Set once under the registry's mutex: a newer registration has a higher sequence.
  uint64_t sequence_{0};
  // Set under the registry's mutex when the filter config accepts its first tunnel.
  bool accepted_{false};
  Init::TargetImpl init_target_;
};

using TunnelOnboardingRegistrationPtr = std::unique_ptr<TunnelOnboardingRegistration>;

/**
 * The live onboarding configs, by responder cluster. Registrations are made and initialized on the
 * main thread and accept tunnels and are destroyed on any thread, so the registry locks.
 */
class TunnelOnboardingRegistry : public std::enable_shared_from_this<TunnelOnboardingRegistry> {
public:
  /**
   * Registers an onboarding config of a filter chain of a listener build whose init manager is
   * passed, which has not started to initialize.
   * @return the registration, or an error if another filter chain of the same build onboards into
   *         the same cluster.
   */
  absl::StatusOr<TunnelOnboardingRegistrationPtr> add(TunnelOnboardingConfigConstSharedPtr config,
                                                      const Init::Manager& init_manager);

private:
  friend class TunnelOnboardingRegistration;

  void onInitialized(TunnelOnboardingRegistration& registration);
  uint32_t onTunnelAccepted(TunnelOnboardingRegistration& registration);
  // Clears the registration's config and elects among the survivors.
  void remove(TunnelOnboardingRegistration& registration);
  // Sets the validity flag on the newest registration for the cluster that has accepted a tunnel
  // and clears it on the others. Changes nothing while none has accepted one.
  // @return the elected registration, or nullptr.
  const TunnelOnboardingRegistration* elect(const std::string& cluster)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  absl::Mutex mutex_;
  std::vector<TunnelOnboardingRegistration*> registrations_ ABSL_GUARDED_BY(mutex_);
  uint64_t next_sequence_ ABSL_GUARDED_BY(mutex_){1};
};

/**
 * One bounded table, shared by every worker, of the keys whose onboarded tunnels failed and that
 * must not onboard again before their entry expires. A full table refuses every key it does not
 * hold.
 */
class TunnelOnboardingBackoff {
public:
  static constexpr size_t kMaxEntries = 4096;

  enum class Decision {
    // The key may onboard.
    Clear,
    // The key backs off.
    Held,
    // The table is full of live entries and does not hold the key.
    Full,
  };

  Decision check(const std::string& key, MonotonicTime now);

  /**
   * Holds key until the later of until and the time it is held to already.
   * @return false if the table is full of live entries and could not take the key.
   */
  bool hold(const std::string& key, MonotonicTime until, MonotonicTime now);

  size_t sizeForTest();

private:
  // Drops expired entries once the earliest one can have expired.
  void purgeExpired(MonotonicTime now) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_);

  absl::Mutex mutex_;
  absl::flat_hash_map<std::string, MonotonicTime> held_until_ ABSL_GUARDED_BY(mutex_);
  MonotonicTime earliest_expiry_ ABSL_GUARDED_BY(mutex_){MonotonicTime::max()};
};

} // namespace ReverseConnection
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
