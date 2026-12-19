#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <utility>

#include "envoy/singleton/instance.h"

namespace Envoy {
namespace Singleton {
class Manager;
} // namespace Singleton

namespace Network {

// Counts work that must finish before a hot restart parent may exit early. Connections, UDP
// sessions and forwarding can outlive their listener configurations, so the count is shared by
// a server's listeners and independent of stats filtering.
class HotRestartDrainTracker : public Singleton::Instance {
public:
  class Scope {
  public:
    explicit Scope(std::shared_ptr<HotRestartDrainTracker> tracker) : tracker_(std::move(tracker)) {
      ++tracker_->pending_work_;
    }
    ~Scope() { --tracker_->pending_work_; }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

  private:
    const std::shared_ptr<HotRestartDrainTracker> tracker_;
  };

  // Look up once on the main thread; workers only retain the tracker and create scopes.
  static std::shared_ptr<HotRestartDrainTracker> get(Singleton::Manager& manager);
  bool hasPendingWork() const { return pending_work_.load() != 0; }

private:
  std::atomic<uint64_t> pending_work_{0};
};

} // namespace Network
} // namespace Envoy
