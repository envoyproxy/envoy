#pragma once

#include "envoy/runtime/runtime.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

/**
 * Makes the runtime of the server whose context the calling thread has installed reachable from
 * every thread of that server's thread local instance, so that the module runtime getters read the
 * configured values on Envoy's worker threads as well as on the main thread. It does nothing on a
 * thread with no server context, and calling it again for the same server has no further effect.
 * The registration lasts as long as the server's singleton manager, and each thread forgets the
 * runtime when its thread local data is torn down.
 */
void registerWorkerRuntime();

/**
 * @return the runtime registered for the calling thread, or nullptr when none is, such as on a
 * thread Envoy does not manage.
 */
const Runtime::Loader* workerRuntime();

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
