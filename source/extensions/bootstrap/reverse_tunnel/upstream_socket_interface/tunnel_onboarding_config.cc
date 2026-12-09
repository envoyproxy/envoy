#include "source/extensions/bootstrap/reverse_tunnel/upstream_socket_interface/tunnel_onboarding_config.h"

#include <algorithm>

#include "source/common/common/assert.h"

#include "fmt/format.h"

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace ReverseConnection {

TunnelOnboardingConfig::TunnelOnboardingConfig(std::string responder_cluster,
                                               uint32_t min_idle_per_worker,
                                               std::chrono::milliseconds ping_interval,
                                               std::chrono::milliseconds failure_window,
                                               bool backoff_by_tenant,
                                               std::unique_ptr<Runtime::FeatureFlag> enabled)
    : responder_cluster_(std::move(responder_cluster)), min_idle_per_worker_(min_idle_per_worker),
      ping_interval_(ping_interval), failure_window_(failure_window),
      backoff_by_tenant_(backoff_by_tenant), enabled_(std::move(enabled)) {}

std::chrono::milliseconds TunnelOnboardingConfig::backoffDuration() const {
  const std::chrono::milliseconds jittered_interval{ping_interval_.count() *
                                                    (100 + kPingJitterPercent) / 100};
  return jittered_interval + kRedialDelay + failure_window_;
}

bool TunnelOnboardingConfig::enabledByRuntime() const {
  return enabled_ == nullptr || enabled_->enabled();
}

TunnelOnboardingRegistration::TunnelOnboardingRegistration(
    std::shared_ptr<TunnelOnboardingRegistry> registry, TunnelOnboardingConfigConstSharedPtr config,
    const Init::Manager& init_manager)
    : registry_(std::move(registry)), config_(std::move(config)),
      building_init_manager_(&init_manager),
      init_target_(fmt::format("reverse_tunnel onboarding into {}", config_->responderCluster()),
                   [this]() {
                     registry_->onInitialized(*this);
                     init_target_.ready();
                   }) {}

TunnelOnboardingRegistration::~TunnelOnboardingRegistration() { registry_->remove(*this); }

uint32_t TunnelOnboardingRegistration::onTunnelAccepted() {
  return registry_->onTunnelAccepted(*this);
}

absl::StatusOr<TunnelOnboardingRegistrationPtr>
TunnelOnboardingRegistry::add(TunnelOnboardingConfigConstSharedPtr config,
                              const Init::Manager& init_manager) {
  absl::MutexLock lock(mutex_);
  for (const TunnelOnboardingRegistration* other : registrations_) {
    // Only a build that has not started to initialize is compared, while it is alive.
    if (other->building_init_manager_ == &init_manager &&
        other->config_->responderCluster() == config->responderCluster()) {
      return absl::InvalidArgumentError(fmt::format(
          "reverse_tunnel: a second filter chain of this listener onboards into cluster '{}'",
          config->responderCluster()));
    }
  }
  TunnelOnboardingRegistrationPtr registration(
      new TunnelOnboardingRegistration(shared_from_this(), std::move(config), init_manager));
  registration->sequence_ = next_sequence_++;
  registrations_.push_back(registration.get());
  return registration;
}

void TunnelOnboardingRegistry::onInitialized(TunnelOnboardingRegistration& registration) {
  absl::MutexLock lock(mutex_);
  registration.building_init_manager_ = nullptr;
}

uint32_t TunnelOnboardingRegistry::onTunnelAccepted(TunnelOnboardingRegistration& registration) {
  absl::MutexLock lock(mutex_);
  const std::string& cluster = registration.config_->responderCluster();
  const TunnelOnboardingRegistration* before = elect(cluster);
  registration.accepted_ = true;
  const TunnelOnboardingRegistration* after = elect(cluster);
  return before != nullptr && before != after ? 1 : 0;
}

void TunnelOnboardingRegistry::remove(TunnelOnboardingRegistration& registration) {
  absl::MutexLock lock(mutex_);
  registrations_.erase(std::remove(registrations_.begin(), registrations_.end(), &registration),
                       registrations_.end());
  // Cleared under the mutex, so no election can set it again.
  registration.config_->invalidate();
  elect(registration.config_->responderCluster());
}

const TunnelOnboardingRegistration* TunnelOnboardingRegistry::elect(const std::string& cluster) {
  const TunnelOnboardingRegistration* winner = nullptr;
  for (const TunnelOnboardingRegistration* candidate : registrations_) {
    if (candidate->accepted_ && candidate->config_->responderCluster() == cluster &&
        (winner == nullptr || candidate->sequence_ > winner->sequence_)) {
      winner = candidate;
    }
  }
  if (winner == nullptr) {
    return nullptr;
  }
  for (const TunnelOnboardingRegistration* candidate : registrations_) {
    if (candidate->config_->responderCluster() != cluster) {
      continue;
    }
    if (candidate == winner) {
      candidate->config_->restore();
    } else {
      candidate->config_->invalidate();
    }
  }
  return winner;
}

TunnelOnboardingBackoff::Decision TunnelOnboardingBackoff::check(const std::string& key,
                                                                 MonotonicTime now) {
  absl::MutexLock lock(mutex_);
  if (const auto it = held_until_.find(key); it != held_until_.end()) {
    if (it->second > now) {
      return Decision::Held;
    }
    held_until_.erase(it);
    return Decision::Clear;
  }
  if (held_until_.size() >= kMaxEntries) {
    purgeExpired(now);
    if (held_until_.size() >= kMaxEntries) {
      return Decision::Full;
    }
  }
  return Decision::Clear;
}

bool TunnelOnboardingBackoff::hold(const std::string& key, MonotonicTime until, MonotonicTime now) {
  absl::MutexLock lock(mutex_);
  if (const auto it = held_until_.find(key); it != held_until_.end()) {
    it->second = std::max(it->second, until);
    return true;
  }
  if (held_until_.size() >= kMaxEntries) {
    purgeExpired(now);
    if (held_until_.size() >= kMaxEntries) {
      return false;
    }
  }
  held_until_.emplace(key, until);
  earliest_expiry_ = std::min(earliest_expiry_, until);
  return true;
}

size_t TunnelOnboardingBackoff::sizeForTest() {
  absl::MutexLock lock(mutex_);
  return held_until_.size();
}

void TunnelOnboardingBackoff::purgeExpired(MonotonicTime now) {
  if (earliest_expiry_ > now) {
    return;
  }
  earliest_expiry_ = MonotonicTime::max();
  for (auto it = held_until_.begin(); it != held_until_.end();) {
    if (it->second <= now) {
      held_until_.erase(it++);
    } else {
      earliest_expiry_ = std::min(earliest_expiry_, it->second);
      ++it;
    }
  }
}

} // namespace ReverseConnection
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
