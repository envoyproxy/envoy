#pragma once

namespace Envoy {
namespace DynamicModules {

// The points where a test build of the memory tracking library calls memoryTrackingTestHook, so
// that a test can order the threads of a race.
enum class MemoryTrackingTestHookPoint {
  // In the setter, after the probe of the global scope and before the lock of the setter.
  AfterProbe,
  // In the setter, after a stricter limit is stored and before the reserved bytes are checked.
  LimitStored,
  // In a reservation, after the room under the limit is computed and before it is claimed.
  BeforeReservation,
  // In a reservation, after it is claimed and before the limit is checked again.
  AfterReservation,
  // Before a refused reservation retries under the lock of the setter.
  BeforeLockedRetry,
};

// Defined by the test. It runs inside operator new, so it must not allocate.
void memoryTrackingTestHook(MemoryTrackingTestHookPoint point);

} // namespace DynamicModules
} // namespace Envoy
