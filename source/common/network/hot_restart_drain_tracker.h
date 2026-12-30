#pragma once

#include <atomic>
#include <cstdint>

#include "envoy/network/hot_restart_drain_tracker.h"

namespace Envoy {
namespace Network {

// Counts work that must finish before a hot restart parent may exit early. Connections, UDP
// sessions and forwarding can outlive their listener configurations, so the count is shared by
// a server's listeners and independent of stats filtering.
class HotRestartDrainTrackerImpl : public HotRestartDrainTracker {
public:
  bool hasPendingWork() const override { return pending_work_.load() != 0; }

private:
  void incPendingWork() override { ++pending_work_; }
  void decPendingWork() override { --pending_work_; }
  std::atomic<uint64_t> pending_work_{0};
};

} // namespace Network
} // namespace Envoy
