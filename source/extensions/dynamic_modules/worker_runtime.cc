#include "source/extensions/dynamic_modules/worker_runtime.h"

#include <memory>

#include "envoy/server/factory_context.h"
#include "envoy/server/options.h"
#include "envoy/singleton/manager.h"
#include "envoy/thread_local/thread_local.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

SINGLETON_MANAGER_REGISTRATION(dynamic_module_worker_runtime);

namespace {

// The runtime of the server whose thread local data was most recently set up on this thread.
thread_local const Runtime::Loader* thread_runtime = nullptr;

// Publishes a server's runtime to the thread it is created on for as long as it lives, which is
// as long as that thread's thread local data for the slot below.
class ThreadRuntime : public ThreadLocal::ThreadLocalObject {
public:
  explicit ThreadRuntime(const Runtime::Loader& runtime) : runtime_(runtime) {
    thread_runtime = &runtime_;
  }
  ~ThreadRuntime() override {
    // Leave the pointer alone when another server has published its own runtime here since, so
    // whichever order the servers of one process tear down in, no thread keeps a freed runtime.
    if (thread_runtime == &runtime_) {
      thread_runtime = nullptr;
    }
  }

private:
  const Runtime::Loader& runtime_;
};

class WorkerRuntime : public Singleton::Instance {
public:
  WorkerRuntime(ThreadLocal::SlotAllocator& thread_local_allocator, const Runtime::Loader& runtime)
      : slot_(thread_local_allocator) {
    // The slot replays this for every thread registered later, so workers that start after the
    // first module loads, such as when a bootstrap extension loads one, are covered too.
    slot_.set([runtime = &runtime](Event::Dispatcher&) {
      return std::make_shared<ThreadRuntime>(*runtime);
    });
  }

private:
  ThreadLocal::TypedSlot<ThreadRuntime> slot_;
};

} // namespace

void registerWorkerRuntime() {
  // Only the main thread has a server context, and its thread local instance and singleton manager
  // belong to that server, so the slot never outlives the thread local instance it came from.
  auto context = Server::Configuration::ServerFactoryContextInstance::getExisting();
  // A server that validates or only initializes its configuration runs no worker. A validating
  // server can also load a module, such as for an admin access log formatter, before its runtime
  // and its main thread's thread local registration exist, so only a serving server registers.
  if (context == nullptr || context->options().mode() != Server::Mode::Serve) {
    return;
  }
  context->singletonManager().getTyped<WorkerRuntime>(
      SINGLETON_MANAGER_REGISTERED_NAME(dynamic_module_worker_runtime),
      [context] {
        return std::make_shared<WorkerRuntime>(context->threadLocal(), context->runtime());
      },
      /*pin=*/true);
}

const Runtime::Loader* workerRuntime() { return thread_runtime; }

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
