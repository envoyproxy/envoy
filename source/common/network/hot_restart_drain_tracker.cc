#include "source/common/network/hot_restart_drain_tracker.h"

#include "envoy/singleton/manager.h"

namespace Envoy {
namespace Network {

SINGLETON_MANAGER_REGISTRATION(hot_restart_drain_tracker);

std::shared_ptr<HotRestartDrainTracker> HotRestartDrainTracker::get(Singleton::Manager& manager) {
  return manager.getTyped<HotRestartDrainTracker>(
      SINGLETON_MANAGER_REGISTERED_NAME(hot_restart_drain_tracker),
      [] { return std::make_shared<HotRestartDrainTrackerImpl>(); });
}

} // namespace Network
} // namespace Envoy
