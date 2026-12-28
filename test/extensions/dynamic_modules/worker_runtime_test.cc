#include <memory>
#include <thread>

#include "source/extensions/dynamic_modules/worker_runtime.h"

#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace {

TEST(WorkerRuntimeTest, NothingIsRegisteredWithoutAServerContext) {
  registerWorkerRuntime();
  EXPECT_EQ(nullptr, workerRuntime());
}

TEST(WorkerRuntimeTest, RegistersTheServerRuntimeForItsThreadsAndForgetsItWithTheServer) {
  auto context =
      std::make_unique<testing::NiceMock<Server::Configuration::MockServerFactoryContext>>();
  {
    ScopedThreadLocalServerContextSetter setter(*context);
    // One slot for the server, however many modules it loads.
    EXPECT_CALL(context->thread_local_, allocateSlot());
    registerWorkerRuntime();
    EXPECT_EQ(&context->runtime_loader_, workerRuntime());

    registerWorkerRuntime();
    EXPECT_EQ(&context->runtime_loader_, workerRuntime());
    testing::Mock::VerifyAndClearExpectations(&context->thread_local_);
  }

  // A thread the server's thread local instance does not run on has no runtime.
  const Runtime::Loader* on_other_thread = &context->runtime_loader_;
  std::thread([&on_other_thread] { on_other_thread = workerRuntime(); }).join();
  EXPECT_EQ(nullptr, on_other_thread);

  // The registration lasts as long as the server, and the thread forgets the runtime when the
  // server's thread local data goes with it.
  context.reset();
  EXPECT_EQ(nullptr, workerRuntime());
}

TEST(WorkerRuntimeTest, AServerThatOnlyValidatesRegistersNothing) {
  // A validating server can load a module before its runtime exists, and it has no worker.
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ON_CALL(context.options_, mode()).WillByDefault(testing::Return(Server::Mode::Validate));
  ScopedThreadLocalServerContextSetter setter(context);
  EXPECT_CALL(context.thread_local_, allocateSlot()).Times(0);
  registerWorkerRuntime();
  EXPECT_EQ(nullptr, workerRuntime());
}

TEST(WorkerRuntimeTest, ASecondServerOnTheSameThreadKeepsItsOwnRuntime) {
  auto first =
      std::make_unique<testing::NiceMock<Server::Configuration::MockServerFactoryContext>>();
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> second;
  {
    ScopedThreadLocalServerContextSetter setter(*first);
    registerWorkerRuntime();
  }
  {
    ScopedThreadLocalServerContextSetter setter(second);
    registerWorkerRuntime();
  }
  EXPECT_EQ(&second.runtime_loader_, workerRuntime());

  // Tearing down the first server leaves the second server's runtime in place.
  first.reset();
  EXPECT_EQ(&second.runtime_loader_, workerRuntime());
}

} // namespace
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
