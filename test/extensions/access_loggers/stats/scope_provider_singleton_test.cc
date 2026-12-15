#include "source/common/common/lock_guard.h"
#include "source/common/singleton/manager_impl.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/common/stats/symbol_table.h"
#include "source/extensions/access_loggers/stats/scope_provider_singleton.h"

#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stats/mocks.h"
#include "test/test_common/thread_factory_for_test.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Stats {

// Test peer giving access to the private scope cache of `ScopeProviderSingleton`.
class ScopeProviderSingletonPeer {
public:
  // Returns the number of cache entries, including entries whose scope has expired but has not
  // been erased yet.
  static size_t cachedScopeCount(const ScopeProviderSingleton& provider) {
    Thread::LockGuard lock(provider.mutex_);
    return provider.scopes_.size();
  }
};

} // namespace Stats

namespace Extensions {
namespace AccessLoggers {
namespace StatsAccessLog {
namespace {

using testing::_;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;

class ScopeProviderSingletonTest : public testing::Test {
public:
  ScopeProviderSingletonTest() {
    ON_CALL(factory_context_.server_context_, singletonManager())
        .WillByDefault(ReturnRef(singleton_manager_));
    ON_CALL(factory_context_, serverFactoryContext())
        .WillByDefault(ReturnRef(factory_context_.server_context_));
  }

  // Returns the provider singleton created by `getScope`.
  Stats::ScopeProviderSingletonSharedPtr getProvider() {
    return singleton_manager_.getTyped<Stats::ScopeProviderSingleton>(
        "stats_access_logger_scope_provider_singleton");
  }

  NiceMock<Stats::MockStore> mock_store_;
  NiceMock<Server::Configuration::MockGenericFactoryContext> factory_context_;
  Singleton::ManagerImpl singleton_manager_;
  std::vector<std::unique_ptr<Stats::StatNameDynamicStorage>> name_storages_;
};

TEST_F(ScopeProviderSingletonTest, GetScopeCachesAndReturnsSameScope) {
  // First request
  envoy::type::v3::Scope scope_config1;
  scope_config1.set_sharing_name("shared_name");
  scope_config1.mutable_max_counters()->set_value(10);
  scope_config1.mutable_max_gauges()->set_value(20);
  scope_config1.mutable_max_histograms()->set_value(30);

  EXPECT_CALL(factory_context_.server_context_, serverScope())
      .WillRepeatedly(ReturnRef(mock_store_.mockScope()));
  EXPECT_CALL(factory_context_, scope()).WillRepeatedly(ReturnRef(mock_store_.mockScope()));
  EXPECT_CALL(factory_context_, statsScope()).WillRepeatedly(ReturnRef(mock_store_.mockScope()));

  std::shared_ptr<Stats::MockScope> newly_created_scope;

  EXPECT_CALL(mock_store_.mockScope(), createScope_(_, _))
      .WillOnce([&](const std::string& name, const std::string&) {
        auto scope_name_storage =
            std::make_unique<Stats::StatNameDynamicStorage>(name, mock_store_.symbolTable());
        newly_created_scope = std::shared_ptr<Stats::MockScope>(
            new NiceMock<Stats::MockScope>(scope_name_storage->statName(), mock_store_));
        return newly_created_scope;
      });

  auto returned_scope1 = Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config1);
  EXPECT_EQ(returned_scope1, newly_created_scope);
  EXPECT_NE(returned_scope1, nullptr);

  envoy::type::v3::Scope scope_config2;
  scope_config2.set_sharing_name("shared_name");
  scope_config2.mutable_max_counters()->set_value(10);
  scope_config2.mutable_max_gauges()->set_value(20);
  scope_config2.mutable_max_histograms()->set_value(30);

  // Expect no new createScope_ calls here
  auto returned_scope2 = Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config2);
  EXPECT_EQ(returned_scope2, returned_scope1);
  EXPECT_EQ(returned_scope2, newly_created_scope);

  // Third request with different config should create new scope
  envoy::type::v3::Scope scope_config3;
  scope_config3.set_sharing_name("different_limits");
  scope_config3.mutable_max_counters()->set_value(15);
  scope_config3.mutable_max_gauges()->set_value(20);
  scope_config3.mutable_max_histograms()->set_value(30);

  std::shared_ptr<Stats::MockScope> newly_created_scope3;
  EXPECT_CALL(mock_store_.mockScope(), createScope_(_, _))
      .WillOnce([&](const std::string& name, const std::string&) {
        auto scope_name_storage =
            std::make_unique<Stats::StatNameDynamicStorage>(name, mock_store_.symbolTable());
        newly_created_scope3 = std::shared_ptr<Stats::MockScope>(
            new NiceMock<Stats::MockScope>(scope_name_storage->statName(), mock_store_));
        return newly_created_scope3;
      });

  auto returned_scope3 = Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config3);
  EXPECT_EQ(returned_scope3, newly_created_scope3);
  EXPECT_NE(returned_scope3, returned_scope1);
}

TEST_F(ScopeProviderSingletonTest, CleansUpExpiredScopesOnNextGetScope) {
  envoy::type::v3::Scope scope_config;
  scope_config.set_sharing_name("cleanup_test_name");
  scope_config.mutable_max_counters()->set_value(10);
  scope_config.mutable_max_gauges()->set_value(20);
  scope_config.mutable_max_histograms()->set_value(30);

  EXPECT_CALL(factory_context_.server_context_, serverScope())
      .WillRepeatedly(ReturnRef(mock_store_.mockScope()));
  EXPECT_CALL(factory_context_, scope()).WillRepeatedly(ReturnRef(mock_store_.mockScope()));
  EXPECT_CALL(factory_context_, statsScope()).WillRepeatedly(ReturnRef(mock_store_.mockScope()));

  // First request should trigger createScope_
  EXPECT_CALL(mock_store_.mockScope(), createScope_(_, _))
      .Times(1)
      .WillOnce([&](const std::string& name, const std::string&) {
        auto scope_name_storage =
            std::make_unique<Stats::StatNameDynamicStorage>(name, mock_store_.symbolTable());
        return std::shared_ptr<Stats::Scope>(
            new NiceMock<Stats::MockScope>(scope_name_storage->statName(), mock_store_));
      });

  auto returned_scope = Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config);
  EXPECT_NE(returned_scope, nullptr);

  // While returned_scope is alive, requesting again should not trigger createScope_
  EXPECT_CALL(mock_store_.mockScope(), createScope_(_, _)).Times(0);
  auto returned_scope2 = Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config);
  EXPECT_EQ(returned_scope, returned_scope2);

  testing::Mock::VerifyAndClearExpectations(&mock_store_.mockScope());

  // Destroy the scope holders. The weak reference will expire, and next getScope should clean it
  // up.
  returned_scope.reset();
  returned_scope2.reset();

  // Next request should trigger a new createScope_ because it was deleted
  EXPECT_CALL(mock_store_.mockScope(), createScope_(_, _))
      .Times(1)
      .WillOnce([&](const std::string& name, const std::string&) {
        auto scope_name_storage =
            std::make_unique<Stats::StatNameDynamicStorage>(name, mock_store_.symbolTable());
        return std::shared_ptr<Stats::Scope>(
            new NiceMock<Stats::MockScope>(scope_name_storage->statName(), mock_store_));
      });

  auto returned_scope3 = Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config);
  EXPECT_NE(returned_scope3, nullptr);
}

TEST_F(ScopeProviderSingletonTest, GetScopeWithSharingDisabledDoesNotCache) {
  envoy::type::v3::Scope scope_config;
  // sharing_name is empty by default, which means sharing is disabled.
  scope_config.mutable_max_counters()->set_value(10);

  EXPECT_CALL(factory_context_.server_context_, serverScope())
      .WillRepeatedly(ReturnRef(mock_store_.mockScope()));
  EXPECT_CALL(factory_context_, statsScope()).WillRepeatedly(ReturnRef(mock_store_.mockScope()));

  // First request should create scope
  EXPECT_CALL(mock_store_.mockScope(), createScope_(_, _))
      .Times(1)
      .WillOnce([&](const std::string& name, const std::string&) {
        auto scope_name_storage =
            std::make_unique<Stats::StatNameDynamicStorage>(name, mock_store_.symbolTable());
        return std::shared_ptr<Stats::Scope>(
            new NiceMock<Stats::MockScope>(scope_name_storage->statName(), mock_store_));
      });

  auto returned_scope1 = Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config);
  EXPECT_NE(returned_scope1, nullptr);

  // Second request should also create scope since sharing is disabled
  EXPECT_CALL(mock_store_.mockScope(), createScope_(_, _))
      .Times(1)
      .WillOnce([&](const std::string& name, const std::string&) {
        auto scope_name_storage =
            std::make_unique<Stats::StatNameDynamicStorage>(name, mock_store_.symbolTable());
        return std::shared_ptr<Stats::Scope>(
            new NiceMock<Stats::MockScope>(scope_name_storage->statName(), mock_store_));
      });

  auto returned_scope2 = Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config);
  EXPECT_NE(returned_scope2, nullptr);
  EXPECT_NE(returned_scope1, returned_scope2);
}

TEST_F(ScopeProviderSingletonTest, SupportsGetSharedAndCopying) {
  envoy::type::v3::Scope scope_config;
  scope_config.set_sharing_name("copy_test_name");

  EXPECT_CALL(factory_context_.server_context_, serverScope())
      .WillRepeatedly(ReturnRef(mock_store_.mockScope()));
  EXPECT_CALL(factory_context_, scope()).WillRepeatedly(ReturnRef(mock_store_.mockScope()));
  EXPECT_CALL(factory_context_, statsScope()).WillRepeatedly(ReturnRef(mock_store_.mockScope()));

  EXPECT_CALL(mock_store_.mockScope(), createScope_(_, _))
      .WillOnce([&](const std::string& name, const std::string&) {
        auto scope_name_storage =
            std::make_unique<Stats::StatNameDynamicStorage>(name, mock_store_.symbolTable());
        return std::shared_ptr<Stats::Scope>(
            new NiceMock<Stats::MockScope>(scope_name_storage->statName(), mock_store_));
      });

  auto wrapped_scope = Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config);
  EXPECT_NE(wrapped_scope, nullptr);

  // Users can get a shared reference via the interface's `getShared()` (which uses
  // enable_shared_from_this).
  Stats::ScopeSharedPtr shared_copy = wrapped_scope->getShared();
  EXPECT_EQ(wrapped_scope.get(), shared_copy.get());

  // Neither releasing a reference nor destroying the scope may touch the main thread dispatcher.
  EXPECT_CALL(factory_context_.server_context_.dispatcher_, post(_)).Times(0);

  // Resetting wrapped_scope should NOT release the cached scope because shared_copy still holds it.
  wrapped_scope.reset();
  EXPECT_CALL(mock_store_.mockScope(), createScope_(_, _)).Times(0);
  EXPECT_EQ(shared_copy, Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config));
  testing::Mock::VerifyAndClearExpectations(&mock_store_.mockScope());

  // Resetting shared_copy releases the last reference and the cached entry; the next request
  // creates a new scope.
  shared_copy.reset();
  EXPECT_CALL(mock_store_.mockScope(), createScope_(_, _))
      .WillOnce([&](const std::string& name, const std::string&) {
        auto scope_name_storage =
            std::make_unique<Stats::StatNameDynamicStorage>(name, mock_store_.symbolTable());
        return std::shared_ptr<Stats::Scope>(
            new NiceMock<Stats::MockScope>(scope_name_storage->statName(), mock_store_));
      });
  EXPECT_NE(nullptr, Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config));
}

// Regression test: a shared scope may be destroyed after the main thread dispatcher. This is what
// happens in config validation mode, where the Stats::IsolatedStoreImpl retains every scope it
// creates and outlives the ValidationInstance (and therefore its dispatcher). Destroying the scope
// must not touch the (already destroyed) dispatcher.
TEST_F(ScopeProviderSingletonTest, SharedScopeOutlivesMainThreadDispatcher) {
  auto store = std::make_unique<Stats::IsolatedStoreImpl>();
  Stats::Scope& root_scope = *store->rootScope();
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("test_main_thread");

  ON_CALL(factory_context_.server_context_, serverScope()).WillByDefault(ReturnRef(root_scope));
  ON_CALL(factory_context_.server_context_, mainThreadDispatcher())
      .WillByDefault(ReturnRef(*dispatcher));

  envoy::type::v3::Scope scope_config;
  scope_config.set_prefix("shared");
  scope_config.set_sharing_name("outlives_dispatcher");

  Stats::ScopeSharedPtr scope =
      Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config);
  ASSERT_NE(scope, nullptr);
  scope->counterFromString("counter").inc();
  EXPECT_EQ(1, TestUtility::findCounter(*store, "shared.counter")->value());

  // The isolated store still holds a reference to the scope after the caller drops it.
  scope.reset();
  dispatcher->shutdown();
  dispatcher.reset();

  // Destroying the store destroys the scope, running its cleanup callback after the dispatcher is
  // gone.
  store.reset();
}

// The last reference to a shared scope may be released on a non-main thread (e.g. by an access
// logger torn down on a worker). The scope's cleanup callback then runs on that thread and must
// update the cache without going through the main thread dispatcher.
TEST_F(ScopeProviderSingletonTest, SharedScopeReleasedOnAnotherThread) {
  envoy::type::v3::Scope scope_config;
  scope_config.set_sharing_name("released_on_other_thread");

  EXPECT_CALL(factory_context_.server_context_, serverScope())
      .WillRepeatedly(ReturnRef(mock_store_.mockScope()));
  EXPECT_CALL(factory_context_.server_context_.dispatcher_, post(_)).Times(0);
  EXPECT_CALL(mock_store_.mockScope(), createScope_(_, _))
      .Times(2)
      .WillRepeatedly([&](const std::string& name, const std::string&) {
        auto scope_name_storage =
            std::make_unique<Stats::StatNameDynamicStorage>(name, mock_store_.symbolTable());
        return std::shared_ptr<Stats::Scope>(
            new NiceMock<Stats::MockScope>(scope_name_storage->statName(), mock_store_));
      });

  Stats::ScopeSharedPtr scope =
      Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config);
  ASSERT_NE(scope, nullptr);

  // Hand the only reference over to another thread and drop it there, which destroys the scope
  // and runs its cleanup callback on that thread.
  Thread::ThreadPtr thread =
      Thread::threadFactoryForTest().createThread([&scope]() { scope.reset(); });
  thread->join();

  // The cached scope is gone, so the next request creates a new one.
  EXPECT_NE(nullptr, Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config));
}

// Test scope that hands its cleanup callback to the test instead of running it on destruction, so
// the test decides when (and whether) the callback runs.
class DeferredCleanupScope : public NiceMock<Stats::MockScope> {
public:
  DeferredCleanupScope(Stats::StatName prefix, Stats::MockStore& store,
                       std::function<void()>& callback_out)
      : NiceMock<Stats::MockScope>(prefix, store), callback_out_(callback_out) {}

  void setCleanupCallback(std::function<void()> callback) override {
    callback_out_ = std::move(callback);
  }

private:
  std::function<void()>& callback_out_;
};

// The cleanup callback must erase the cache entry of an expired scope; otherwise expired entries
// accumulate (getScope would still rebuild them, so only the cache size reveals the leak).
TEST_F(ScopeProviderSingletonTest, CleanupCallbackErasesExpiredEntry) {
  envoy::type::v3::Scope scope_config;
  scope_config.set_sharing_name("erased_on_cleanup");

  EXPECT_CALL(factory_context_.server_context_, serverScope())
      .WillRepeatedly(ReturnRef(mock_store_.mockScope()));
  EXPECT_CALL(mock_store_.mockScope(), createScope_(_, _))
      .WillOnce([&](const std::string& name, const std::string&) {
        auto scope_name_storage =
            std::make_unique<Stats::StatNameDynamicStorage>(name, mock_store_.symbolTable());
        return std::shared_ptr<Stats::Scope>(
            new NiceMock<Stats::MockScope>(scope_name_storage->statName(), mock_store_));
      });

  Stats::ScopeSharedPtr scope =
      Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config);
  ASSERT_NE(scope, nullptr);
  Stats::ScopeProviderSingletonSharedPtr provider = getProvider();
  EXPECT_EQ(1, Stats::ScopeProviderSingletonPeer::cachedScopeCount(*provider));

  scope.reset();
  EXPECT_EQ(0, Stats::ScopeProviderSingletonPeer::cachedScopeCount(*provider));
}

// A cleanup callback that runs after a newer scope took over the same cache key must not erase the
// newer scope's entry, otherwise the live scope is no longer shared and a duplicate gets created.
TEST_F(ScopeProviderSingletonTest, StaleCleanupCallbackKeepsNewerScopeEntry) {
  envoy::type::v3::Scope scope_config;
  scope_config.set_sharing_name("stale_cleanup");

  EXPECT_CALL(factory_context_.server_context_, serverScope())
      .WillRepeatedly(ReturnRef(mock_store_.mockScope()));
  std::function<void()> first_callback;
  std::function<void()> second_callback;
  int created = 0;
  EXPECT_CALL(mock_store_.mockScope(), createScope_(_, _))
      .Times(2)
      .WillRepeatedly([&](const std::string& name, const std::string&) {
        auto scope_name_storage =
            std::make_unique<Stats::StatNameDynamicStorage>(name, mock_store_.symbolTable());
        std::function<void()>& callback_out = created++ == 0 ? first_callback : second_callback;
        return std::shared_ptr<Stats::Scope>(
            new DeferredCleanupScope(scope_name_storage->statName(), mock_store_, callback_out));
      });

  Stats::ScopeSharedPtr first =
      Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config);
  ASSERT_NE(first, nullptr);
  // The first scope expires, but its cleanup callback has not run yet.
  first.reset();

  // A newer scope takes over the cache key.
  Stats::ScopeSharedPtr second =
      Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config);
  ASSERT_NE(second, nullptr);
  Stats::ScopeProviderSingletonSharedPtr provider = getProvider();
  EXPECT_EQ(1, Stats::ScopeProviderSingletonPeer::cachedScopeCount(*provider));

  // The stale callback of the first scope runs late and must leave the live entry alone.
  first_callback();
  EXPECT_EQ(1, Stats::ScopeProviderSingletonPeer::cachedScopeCount(*provider));
  EXPECT_EQ(second, Stats::ScopeProviderSingleton::getScope(factory_context_, scope_config));

  // The callback of the live scope does erase its entry once it has expired.
  second.reset();
  second_callback();
  EXPECT_EQ(0, Stats::ScopeProviderSingletonPeer::cachedScopeCount(*provider));
}

} // namespace
} // namespace StatsAccessLog
} // namespace AccessLoggers
} // namespace Extensions
} // namespace Envoy
