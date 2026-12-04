#include <memory>

#include "source/common/init/manager_impl.h"

#include "test/mocks/init/mocks.h"

#include "gtest/gtest.h"

using ::testing::InSequence;

namespace Envoy {
namespace Init {
namespace {

void expectUninitialized(const Manager& m) { EXPECT_EQ(Manager::State::Uninitialized, m.state()); }
void expectInitializing(const Manager& m) { EXPECT_EQ(Manager::State::Initializing, m.state()); }
void expectInitialized(const Manager& m) { EXPECT_EQ(Manager::State::Initialized, m.state()); }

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
