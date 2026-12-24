#include <memory>
#include <vector>

#include "source/common/singleton/manager_impl.h"
#include "source/extensions/common/dynamic_forward_proxy/cluster_store.h"

#include "test/extensions/common/dynamic_forward_proxy/mocks.h"
#include "test/test_common/thread_factory_for_test.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::NiceMock;

namespace Envoy {
namespace Extensions {
namespace Common {
namespace DynamicForwardProxy {
namespace {

TEST(DFPClusterStoreTest, SaveLoadAndRemove) {
  Singleton::ManagerImpl singleton_manager;
  DFPClusterStoreFactory factory(singleton_manager);
  auto store = factory.get();

  EXPECT_EQ(nullptr, store->load("base"));

  auto cluster = std::make_shared<NiceMock<MockDfpCluster>>();
  store->save("base", cluster);
  EXPECT_EQ(cluster, store->load("base"));

  store->remove("base");
  EXPECT_EQ(nullptr, store->load("base"));
}

// DFP clusters call factory.get()->save(...) during cluster initialization (before HTTP filters
// are constructed) without keeping a shared_ptr to the store. Verify the store stays pinned to the
// Singleton::Manager across temporary handles.
TEST(DFPClusterStoreTest, PinnedAcrossTemporaryFactoryHandles) {
  Singleton::ManagerImpl singleton_manager;
  auto cluster = std::make_shared<NiceMock<MockDfpCluster>>();

  std::weak_ptr<DFPClusterStore> weak_store;
  {
    auto store = DFPClusterStoreFactory(singleton_manager).get();
    weak_store = store;
    store->save("base", cluster);
  }

  EXPECT_FALSE(weak_store.expired());
  auto store_later = DFPClusterStoreFactory(singleton_manager).get();
  EXPECT_EQ(weak_store.lock(), store_later);
  EXPECT_EQ(cluster, store_later->load("base"));
}

TEST(DFPClusterStoreTest, ExpiredClusterReturnsNullptr) {
  Singleton::ManagerImpl singleton_manager;
  auto cluster = std::make_shared<NiceMock<MockDfpCluster>>();
  DFPClusterStoreFactory(singleton_manager).get()->save("base", cluster);
  EXPECT_EQ(cluster, DFPClusterStoreFactory(singleton_manager).get()->load("base"));

  cluster.reset();
  EXPECT_EQ(nullptr, DFPClusterStoreFactory(singleton_manager).get()->load("base"));
}

// Verify separate Singleton::Manager instances (e.g. multiple Envoy engines in the same process)
// maintain independent DFP cluster maps.
TEST(DFPClusterStoreTest, IsolatedAcrossSingletonManagers) {
  Singleton::ManagerImpl manager1;
  auto manager2 = std::make_unique<Singleton::ManagerImpl>();

  auto cluster1 = std::make_shared<NiceMock<MockDfpCluster>>();
  auto cluster2 = std::make_shared<NiceMock<MockDfpCluster>>();

  DFPClusterStoreFactory(manager1).get()->save("base", cluster1);
  DFPClusterStoreFactory(*manager2).get()->save("base", cluster2);

  EXPECT_NE(DFPClusterStoreFactory(manager1).get(), DFPClusterStoreFactory(*manager2).get());
  EXPECT_EQ(cluster1, DFPClusterStoreFactory(manager1).get()->load("base"));
  EXPECT_EQ(cluster2, DFPClusterStoreFactory(*manager2).get()->load("base"));

  // Destroying the most recently saved cluster only expires that manager's entry.
  cluster2.reset();
  EXPECT_EQ(nullptr, DFPClusterStoreFactory(*manager2).get()->load("base"));
  EXPECT_EQ(cluster1, DFPClusterStoreFactory(manager1).get()->load("base"));

  // Removing the key in manager2 also does not affect manager1.
  DFPClusterStoreFactory(*manager2).get()->remove("base");
  EXPECT_EQ(cluster1, DFPClusterStoreFactory(manager1).get()->load("base"));

  // Destroying manager2 entirely leaves manager1's entry intact.
  manager2.reset();
  EXPECT_EQ(cluster1, DFPClusterStoreFactory(manager1).get()->load("base"));
}

TEST(DFPClusterStoreTest, ReleasedWhenSingletonManagerDestroyed) {
  auto manager = std::make_unique<Singleton::ManagerImpl>();
  auto cluster = std::make_shared<NiceMock<MockDfpCluster>>();

  std::weak_ptr<DFPClusterStore> weak_store;
  {
    auto store = DFPClusterStoreFactory(*manager).get();
    weak_store = store;
    store->save("base", cluster);
  }

  EXPECT_FALSE(weak_store.expired());
  manager.reset();
  EXPECT_TRUE(weak_store.expired());
}

TEST(DFPClusterStoreTest, RetainedSharedPtrOutlivesSingletonManager) {
  auto manager = std::make_unique<Singleton::ManagerImpl>();
  auto cluster = std::make_shared<NiceMock<MockDfpCluster>>();

  auto retained_store = DFPClusterStoreFactory(*manager).get();
  std::weak_ptr<DFPClusterStore> weak_store = retained_store;
  retained_store->save("base", cluster);

  manager.reset();
  EXPECT_FALSE(weak_store.expired());
  EXPECT_EQ(cluster, retained_store->load("base"));

  retained_store.reset();
  EXPECT_TRUE(weak_store.expired());
}

TEST(DFPClusterStoreTest, ConcurrentAccessAcrossStores) {
  Singleton::ManagerImpl manager1;
  Singleton::ManagerImpl manager2;
  auto store1 = DFPClusterStoreFactory(manager1).get();
  auto store2 = DFPClusterStoreFactory(manager2).get();

  auto cluster1 = std::make_shared<NiceMock<MockDfpCluster>>();
  auto other_cluster = std::make_shared<NiceMock<MockDfpCluster>>();
  store1->save("base", cluster1);

  constexpr int kIterations = 200;
  auto& thread_factory = Thread::threadFactoryForTest();
  std::vector<Thread::ThreadPtr> threads;

  // Readers on store1 always observe cluster1 for "base".
  for (int t = 0; t < 2; ++t) {
    threads.push_back(thread_factory.createThread([&]() {
      for (int i = 0; i < kIterations; ++i) {
        EXPECT_EQ(cluster1, store1->load("base"));
        store1->load("other");
      }
    }));
  }

  // Concurrent writer on store1 mutating a separate key exercises store1's mutex.
  threads.push_back(thread_factory.createThread([&]() {
    for (int i = 0; i < kIterations; ++i) {
      store1->save("other", other_cluster);
      store1->remove("other");
    }
  }));

  // Concurrent writer on store2 repeatedly overwriting, expiring, and removing "base".
  threads.push_back(thread_factory.createThread([&]() {
    for (int i = 0; i < kIterations; ++i) {
      auto ephemeral = std::make_shared<NiceMock<MockDfpCluster>>();
      store2->save("base", ephemeral);
      EXPECT_EQ(ephemeral, store2->load("base"));
      ephemeral.reset();
      EXPECT_EQ(nullptr, store2->load("base"));
      store2->remove("base");
    }
  }));

  for (auto& thread : threads) {
    thread->join();
  }
  EXPECT_EQ(cluster1, store1->load("base"));
}

} // namespace
} // namespace DynamicForwardProxy
} // namespace Common
} // namespace Extensions
} // namespace Envoy
