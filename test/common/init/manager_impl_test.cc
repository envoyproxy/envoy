#include <memory>
#include <utility>

#include "source/common/init/manager_impl.h"

#include "test/mocks/init/mocks.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using ::testing::InSequence;
using ::testing::UnorderedElementsAre;

namespace Envoy {
namespace Init {
namespace {

void expectUninitialized(const Manager& m) { EXPECT_EQ(Manager::State::Uninitialized, m.state()); }
void expectInitializing(const Manager& m) { EXPECT_EQ(Manager::State::Initializing, m.state()); }
void expectInitialized(const Manager& m) { EXPECT_EQ(Manager::State::Initialized, m.state()); }

// A target handle that is counted as live until it is destroyed.
class CountedTargetHandle : public TargetHandle {
public:
  CountedTargetHandle(TargetHandlePtr&& handle, uint32_t& live_handles)
      : handle_(std::move(handle)), live_handles_(live_handles) {
    ++live_handles_;
  }
  ~CountedTargetHandle() override { --live_handles_; }

  // Init::TargetHandle
  bool initialize(const Watcher& watcher) const override { return handle_->initialize(watcher); }
  absl::string_view name() const override { return handle_->name(); }

private:
  const TargetHandlePtr handle_;
  uint32_t& live_handles_;
};

// A real target whose handles are counted while they are live, to observe when a manager releases
// them.
class HandleCountingTargetImpl : public ExpectableTargetImpl {
public:
  HandleCountingTargetImpl(absl::string_view name, uint32_t& live_handles)
      : ExpectableTargetImpl(name), live_handles_(live_handles) {}

  // Init::Target
  TargetHandlePtr createHandle(absl::string_view handle_name) const override {
    return std::make_unique<CountedTargetHandle>(ExpectableTargetImpl::createHandle(handle_name),
                                                 live_handles_);
  }

private:
  uint32_t& live_handles_;
};

TEST(InitManagerImplTest, AddImmediateTargetsWhenUninitialized) {
  InSequence s;

  ManagerImpl m("test");
  expectUninitialized(m);

  ExpectableTargetImpl t1("t1");
  m.add(t1);

  ExpectableTargetImpl t2("t2");
  m.add(t2);

  ExpectableWatcherImpl w;

  // initialization should complete immediately
  t1.expectInitializeWillCallReady();
  t2.expectInitializeWillCallReady();
  w.expectReady();
  m.initialize(w);
  expectInitialized(m);
}

TEST(InitManagerImplTest, AddAsyncTargetsWhenUninitialized) {
  InSequence s;

  ManagerImpl m("test");
  expectUninitialized(m);

  ExpectableTargetImpl t1("t1");
  m.add(t1);

  ExpectableTargetImpl t2("t2");
  m.add(t2);

  ExpectableWatcherImpl w;

  // initialization should begin
  t1.expectInitialize();
  t2.expectInitialize();
  m.initialize(w);
  expectInitializing(m);

  // should still be initializing after first target initializes
  t1.ready();
  expectInitializing(m);

  // initialization should finish after second target initializes
  w.expectReady();
  t2.ready();
  expectInitialized(m);
}

TEST(InitManagerImplTest, AddMixedTargetsWhenUninitialized) {
  InSequence s;

  ManagerImpl m("test");
  expectUninitialized(m);

  ExpectableTargetImpl t1("t1");
  m.add(t1);

  ExpectableTargetImpl t2("t2");
  m.add(t2);

  ExpectableWatcherImpl w;

  // initialization should begin, and first target will initialize immediately
  t1.expectInitializeWillCallReady();
  t2.expectInitialize();
  m.initialize(w);
  expectInitializing(m);

  // initialization should finish after second target initializes
  w.expectReady();
  t2.ready();
  expectInitialized(m);
}

TEST(InitManagerImplTest, AddImmediateTargetWhenInitializing) {
  InSequence s;

  ManagerImpl m("test");
  expectUninitialized(m);

  ExpectableTargetImpl t1("t1");
  m.add(t1);

  ExpectableWatcherImpl w;

  // initialization should begin
  t1.expectInitialize();
  m.initialize(w);
  expectInitializing(m);

  // adding an immediate target shouldn't finish initialization
  ExpectableTargetImpl t2("t2");
  t2.expectInitializeWillCallReady();
  m.add(t2);
  expectInitializing(m);

  // initialization should finish after original target initializes
  w.expectReady();
  t1.ready();
  expectInitialized(m);
}

TEST(InitManagerImplTest, UnavailableTarget) {
  InSequence s;

  ManagerImpl m("test");
  expectUninitialized(m);

  // add a target and destroy it
  {
    ExpectableTargetImpl t("t");
    m.add(t);
    t.expectInitialize().Times(0);
  }

  ExpectableWatcherImpl w;

  // initialization should complete despite the destroyed target
  w.expectReady();
  m.initialize(w);
  expectInitialized(m);
}

TEST(InitManagerImplTest, UnavailableManager) {
  InSequence s;

  ExpectableTargetImpl t("t");
  ExpectableWatcherImpl w;

  {
    ManagerImpl m("test");
    expectUninitialized(m);

    m.add(t);

    // initialization should begin before destroying the manager
    t.expectInitialize();
    m.initialize(w);
    expectInitializing(m);
  }

  // the watcher should not be notified when the target is initialized
  w.expectReady().Times(0);
  t.ready();
}

TEST(InitManagerImplTest, UnavailableWatcher) {
  InSequence s;

  ManagerImpl m("test");
  expectUninitialized(m);

  ExpectableTargetImpl t("t");
  m.add(t);

  {
    ExpectableWatcherImpl w;

    // initialization should begin before destroying the watcher
    t.expectInitialize();
    m.initialize(w);
    expectInitializing(m);

    w.expectReady().Times(0);
  }

  // initialization should finish without notifying the watcher
  t.ready();
}

TEST(InitManagerImplTest, TargetReadyBeforeInitialization) {
  InSequence s;

  ManagerImpl m("test");
  expectUninitialized(m);

  ExpectableTargetImpl t("t");
  t.ready();
  m.add(t);

  ExpectableWatcherImpl w;
  w.expectReady();
  m.initialize(w);
  expectInitialized(m);
}

TEST(InitManagerImplTest, OneTargetReadyBeforeInitialization) {
  InSequence s;

  ManagerImpl m("test");
  expectUninitialized(m);

  ExpectableTargetImpl t1("t1");
  ExpectableTargetImpl t2("t2");
  t1.ready();
  m.add(t1);
  m.add(t2);

  ExpectableWatcherImpl w;
  t2.expectInitialize();
  w.expectReady();
  m.initialize(w);
  expectInitializing(m);
  t2.ready();
  expectInitialized(m);
}

TEST(InitManagerImplTest, UpdateWatcherWhenInitializing) {
  InSequence s;

  ManagerImpl m("test");
  expectUninitialized(m);

  ExpectableTargetImpl t1("t1");
  m.add(t1);

  ExpectableWatcherImpl w1;
  ExpectableWatcherImpl w2;

  // first watcher should not be called
  w1.expectReady().Times(0);

  // initialization should complete immediately
  t1.expectInitialize();
  w2.expectReady();
  m.initialize(w1);
  m.updateWatcher(w2);
  t1.ready();
  expectInitialized(m);
}

// The watcher may destroy the manager from its ready callback while initialize() is still running,
// e.g. when a warming listener is removed inside the callback of its own init manager.
TEST(InitManagerImplTest, DestroyManagerSynchronouslyInWatcherReady) {
  InSequence s;

  auto m = std::make_unique<ManagerImpl>("test");
  expectUninitialized(*m);

  ExpectableTargetImpl t1("t1");
  m->add(t1);

  ExpectableWatcherImpl w;

  // initialization should complete immediately, and the watcher destroys the manager
  t1.expectInitializeWillCallReady();
  w.expectReady().WillOnce([&m]() { m.reset(); });
  m->initialize(w);
  EXPECT_EQ(nullptr, m);
}

// The handles are only needed to ask the targets to initialize, so the manager releases them once
// initialize() has gone through every target, which can be well before initialization completes.
TEST(InitManagerImplTest, ReleaseTargetHandlesAfterInitialize) {
  InSequence s;

  // counts the handles that the manager holds, so it has to outlive the manager
  uint32_t live_handles = 0;

  ManagerImpl m("test");
  expectUninitialized(m);

  HandleCountingTargetImpl t1("t1", live_handles);
  m.add(t1);

  HandleCountingTargetImpl t2("t2", live_handles);
  m.add(t2);

  // the manager should hold a handle to each target until it initializes them
  EXPECT_EQ(2, live_handles);

  ExpectableWatcherImpl w;

  // initialization should begin, and both targets stay pending
  t1.expectInitialize();
  t2.expectInitialize();
  m.initialize(w);
  expectInitializing(m);

  // the handles should be released, while the pending targets are still dumped
  EXPECT_EQ(0, live_handles);
  envoy::admin::v3::UnreadyTargetsDumps dumps;
  m.dumpUnreadyTargets(dumps);
  ASSERT_EQ(1, dumps.unready_targets_dumps_size());
  EXPECT_THAT(dumps.unready_targets_dumps(0).target_names(),
              UnorderedElementsAre("target t1", "target t2"));

  // initialization should still finish after both targets initialize
  t1.ready();
  expectInitializing(m);
  w.expectReady();
  t2.ready();
  expectInitialized(m);
}

TEST(InitManagerImplTest, DumpUnreadyTargetsEmptyAfterReady) {
  InSequence s;

  ManagerImpl m("test");
  expectUninitialized(m);

  ExpectableTargetImpl t1("t1");
  m.add(t1);

  ExpectableWatcherImpl w;

  // initialization should complete immediately
  t1.expectInitializeWillCallReady();
  w.expectReady();
  m.initialize(w);
  expectInitialized(m);

  // an initialized manager is still dumped, without any target
  envoy::admin::v3::UnreadyTargetsDumps dumps;
  m.dumpUnreadyTargets(dumps);
  ASSERT_EQ(1, dumps.unready_targets_dumps_size());
  EXPECT_EQ(0, dumps.unready_targets_dumps(0).target_names_size());
}

} // namespace
} // namespace Init
} // namespace Envoy
