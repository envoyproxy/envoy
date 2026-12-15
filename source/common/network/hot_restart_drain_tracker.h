#pragma once

#include <atomic>
#include <cstdint>

namespace Envoy {
namespace Network {

// Counts work that must finish before a hot restart parent may exit early. Connections, UDP
// sessions and forwarding can outlive their listener configurations, so the count is process-wide
// and independent of stats filtering.
class HotRestartDrainTracker {
public:
  HotRestartDrainTracker() { ++pending_work_; }
  ~HotRestartDrainTracker() { --pending_work_; }
  HotRestartDrainTracker(const HotRestartDrainTracker&) = delete;
  HotRestartDrainTracker& operator=(const HotRestartDrainTracker&) = delete;

  static bool hasPendingWork() { return pending_work_.load() != 0; }

private:
  inline static std::atomic<uint64_t> pending_work_{0};
};

} // namespace Network
} // namespace Envoy
