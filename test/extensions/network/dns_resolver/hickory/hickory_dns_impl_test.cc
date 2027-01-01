#include "envoy/extensions/network/dns_resolver/hickory/v3/hickory_dns_resolver.pb.h"

#include "source/common/network/dns_resolver/dns_factory_util.h"
#include "source/common/network/utility.h"
#include "source/extensions/network/dns_resolver/hickory/hickory_dns_impl.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/extensions/dynamic_modules/util.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Network {

using ::Envoy::StatusHelpers::HasStatus;

// Test peer that provides access to ``HickoryDnsResolverConfig::createForModule`` so failure
// paths through the dynamic-module loader can be exercised with stub modules.
class HickoryDnsResolverConfigTestPeer {
public:
  static absl::StatusOr<std::shared_ptr<HickoryDnsResolverConfig>> createForModule(
      const envoy::extensions::network::dns_resolver::hickory::v3::HickoryDnsResolverConfig&
          proto_config,
      absl::string_view module_name) {
    return HickoryDnsResolverConfig::createForModule(proto_config, module_name);
  }
};

// Test peer that exposes the resolver token so tests can drive the completion callback the way the
// module would.
class HickoryDnsResolverTestPeer {
public:
  static const void* completionToken(HickoryDnsResolver& resolver) {
    return reinterpret_cast<const void*>(static_cast<uintptr_t>(resolver.token_));
  }
};

namespace {

// These tests exercise the C++ shell of the Hickory DNS resolver extension by directly
// testing the factory, resolver, pending resolution, and ABI callback logic using the
// statically linked Rust module.

class HickoryDnsImplTest : public testing::Test {
public:
  HickoryDnsImplTest()
      : api_(Api::createApiForTest(stats_store_)),
        dispatcher_(api_->allocateDispatcher("test_thread")) {}

  void
  initialize(const envoy::extensions::network::dns_resolver::hickory::v3::HickoryDnsResolverConfig&
                 config = {}) {
    envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
    std::ignore = typed_dns_resolver_config.mutable_typed_config()->PackFrom(config);
    typed_dns_resolver_config.set_name(std::string("envoy.network.dns_resolver.hickory"));

    Network::DnsResolverFactory& dns_resolver_factory =
        createDnsResolverFactoryFromTypedConfig(typed_dns_resolver_config);
    auto resolver_or =
        dns_resolver_factory.createDnsResolver(*dispatcher_, *api_, typed_dns_resolver_config);
    ASSERT_OK(resolver_or);
    resolver_ = std::move(*resolver_or);
  }

  void checkStats(uint64_t resolve_total, uint64_t pending_resolutions, uint64_t not_found,
                  uint64_t get_addr_failure, uint64_t timeouts) {
    EXPECT_EQ(resolve_total, stats_store_.counter("dns.hickory.resolve_total").value());
    EXPECT_EQ(
        pending_resolutions,
        stats_store_.gauge("dns.hickory.pending_resolutions", Stats::Gauge::ImportMode::NeverImport)
            .value());
    EXPECT_EQ(not_found, stats_store_.counter("dns.hickory.not_found").value());
    EXPECT_EQ(get_addr_failure, stats_store_.counter("dns.hickory.get_addr_failure").value());
    EXPECT_EQ(timeouts, stats_store_.counter("dns.hickory.timeouts").value());
  }

  // Resolves localhost for the family and counts the IPv4 and IPv6 addresses returned.
  std::pair<size_t, size_t> resolveLocalhostFamilies(DnsLookupFamily family) {
    size_t v4 = 0;
    size_t v6 = 0;
    bool callback_called = false;
    auto* query = resolver_->resolve(
        "localhost", family,
        [this, &v4, &v6, &callback_called](DnsResolver::ResolutionStatus status, absl::string_view,
                                           std::list<DnsResponse>&& response) {
          callback_called = true;
          EXPECT_EQ(status, DnsResolver::ResolutionStatus::Completed);
          for (const auto& resp : response) {
            if (resp.addrInfo().address_->ip()->ipv6() != nullptr) {
              v6++;
            } else {
              v4++;
            }
          }
          dispatcher_->exit();
        });
    EXPECT_NE(query, nullptr);
    dispatcher_->run(Event::Dispatcher::RunType::RunUntilExit);
    EXPECT_TRUE(callback_called);
    return {v4, v6};
  }

  // The resolver assigns query IDs starting at 1 and increments monotonically.
  static constexpr uint64_t kFirstQueryId = 1;

  Stats::TestUtil::TestStore stats_store_;
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  DnsResolverSharedPtr resolver_;
  TestScopedRuntime scoped_runtime_;
};

TEST_F(HickoryDnsImplTest, FactoryRegistration) {
  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  envoy::extensions::network::dns_resolver::hickory::v3::HickoryDnsResolverConfig config;
  std::ignore = typed_dns_resolver_config.mutable_typed_config()->PackFrom(config);
  typed_dns_resolver_config.set_name(std::string("envoy.network.dns_resolver.hickory"));

  Network::DnsResolverFactory& factory =
      createDnsResolverFactoryFromTypedConfig(typed_dns_resolver_config);
  EXPECT_EQ(factory.name(), "envoy.network.dns_resolver.hickory");
  EXPECT_NE(factory.createEmptyConfigProto(), nullptr);
}

TEST_F(HickoryDnsImplTest, CreateResolverDefaultConfig) {
  initialize();
  EXPECT_NE(resolver_, nullptr);
}

TEST_F(HickoryDnsImplTest, CreateResolverWithExplicitNameservers) {
  envoy::extensions::network::dns_resolver::hickory::v3::HickoryDnsResolverConfig config;
  auto* resolver_addr = config.add_resolvers();
  auto* sa = resolver_addr->mutable_socket_address();
  sa->set_address("8.8.8.8");
  sa->set_port_value(53);

  initialize(config);
  EXPECT_NE(resolver_, nullptr);
}

TEST_F(HickoryDnsImplTest, CreateResolverWithCustomOptions) {
  envoy::extensions::network::dns_resolver::hickory::v3::HickoryDnsResolverConfig config;
  config.mutable_cache_size()->set_value(2048);
  config.mutable_num_resolver_threads()->set_value(4);
  config.mutable_query_timeout()->set_seconds(10);
  config.mutable_query_tries()->set_value(5);
  config.set_enable_dnssec(true);

  initialize(config);
  EXPECT_NE(resolver_, nullptr);
}

TEST_F(HickoryDnsImplTest, ResolveLocalhost) {
  initialize();
  checkStats(0, 0, 0, 0, 0);

  bool callback_called = false;
  auto* query =
      resolver_->resolve("localhost", DnsLookupFamily::All,
                         [this, &callback_called](DnsResolver::ResolutionStatus status,
                                                  absl::string_view, std::list<DnsResponse>&&) {
                           callback_called = true;
                           EXPECT_EQ(status, DnsResolver::ResolutionStatus::Completed);
                           dispatcher_->exit();
                         });

  EXPECT_NE(query, nullptr);
  dispatcher_->run(Event::Dispatcher::RunType::RunUntilExit);
  EXPECT_TRUE(callback_called);
  checkStats(1 /*resolve_total*/, 0 /*pending_resolutions*/, 0 /*not_found*/,
             0 /*get_addr_failure*/, 0 /*timeouts*/);
}

TEST_F(HickoryDnsImplTest, ResolveLocalhostV4Only) {
  initialize();

  bool callback_called = false;
  auto* query = resolver_->resolve("localhost", DnsLookupFamily::V4Only,
                                   [this, &callback_called](DnsResolver::ResolutionStatus status,
                                                            absl::string_view,
                                                            std::list<DnsResponse>&& response) {
                                     callback_called = true;
                                     EXPECT_EQ(status, DnsResolver::ResolutionStatus::Completed);
                                     EXPECT_FALSE(response.empty());
                                     for (const auto& resp : response) {
                                       EXPECT_NE(resp.addrInfo().address_->ip()->ipv4(), nullptr);
                                     }
                                     dispatcher_->exit();
                                   });

  EXPECT_NE(query, nullptr);
  dispatcher_->run(Event::Dispatcher::RunType::RunUntilExit);
  EXPECT_TRUE(callback_called);
}

TEST_F(HickoryDnsImplTest, ResolveLocalhostV6Only) {
  initialize();

  bool callback_called = false;
  auto* query = resolver_->resolve("localhost", DnsLookupFamily::V6Only,
                                   [this, &callback_called](DnsResolver::ResolutionStatus status,
                                                            absl::string_view,
                                                            std::list<DnsResponse>&& response) {
                                     callback_called = true;
                                     EXPECT_EQ(status, DnsResolver::ResolutionStatus::Completed);
                                     EXPECT_FALSE(response.empty());
                                     for (const auto& resp : response) {
                                       EXPECT_NE(resp.addrInfo().address_->ip()->ipv6(), nullptr);
                                     }
                                     dispatcher_->exit();
                                   });

  EXPECT_NE(query, nullptr);
  dispatcher_->run(Event::Dispatcher::RunType::RunUntilExit);
  EXPECT_TRUE(callback_called);
}

// Hickory answers localhost with an address of each family, from the hosts file or per RFC 6761,
// so ALL returns both families. AUTO must then return only the IPv6 one.
TEST_F(HickoryDnsImplTest, ResolveLocalhostAuto) {
  initialize();

  const auto [all_v4, all_v6] = resolveLocalhostFamilies(DnsLookupFamily::All);
  ASSERT_GT(all_v4, 0u);
  ASSERT_GT(all_v6, 0u);
  const auto [v4, v6] = resolveLocalhostFamilies(DnsLookupFamily::Auto);
  EXPECT_EQ(v6, all_v6);
  EXPECT_EQ(v4, 0u);
}

// As above, ALL returns both loopback families for localhost, and V4_PREFERRED must return only
// the IPv4 one.
TEST_F(HickoryDnsImplTest, ResolveLocalhostV4Preferred) {
  initialize();

  const auto [all_v4, all_v6] = resolveLocalhostFamilies(DnsLookupFamily::All);
  ASSERT_GT(all_v4, 0u);
  ASSERT_GT(all_v6, 0u);
  const auto [v4, v6] = resolveLocalhostFamilies(DnsLookupFamily::V4Preferred);
  EXPECT_EQ(v4, all_v4);
  EXPECT_EQ(v6, 0u);
}

TEST_F(HickoryDnsImplTest, ResolveNonExistentDomain) {
  initialize();

  bool callback_called = false;
  DnsResolver::ResolutionStatus result_status;
  auto* query =
      resolver_->resolve("this-domain-does-not-exist-at-all.invalid", DnsLookupFamily::All,
                         [this, &callback_called,
                          &result_status](DnsResolver::ResolutionStatus status, absl::string_view,
                                          std::list<DnsResponse>&& response) {
                           callback_called = true;
                           result_status = status;
                           if (status == DnsResolver::ResolutionStatus::Failure) {
                             EXPECT_TRUE(response.empty());
                           }
                           dispatcher_->exit();
                         });

  EXPECT_NE(query, nullptr);
  dispatcher_->run(Event::Dispatcher::RunType::RunUntilExit);
  EXPECT_TRUE(callback_called);
  // The query completed, so resolve_total should be incremented and pending_resolutions
  // should be back to zero.
  EXPECT_EQ(1, stats_store_.counter("dns.hickory.resolve_total").value());
  EXPECT_EQ(0, stats_store_
                   .gauge("dns.hickory.pending_resolutions", Stats::Gauge::ImportMode::NeverImport)
                   .value());
  // On failure, exactly one error category stat should be incremented.
  if (result_status == DnsResolver::ResolutionStatus::Failure) {
    const uint64_t total_errors = stats_store_.counter("dns.hickory.not_found").value() +
                                  stats_store_.counter("dns.hickory.get_addr_failure").value() +
                                  stats_store_.counter("dns.hickory.timeouts").value();
    EXPECT_EQ(1, total_errors);
  }
}

TEST_F(HickoryDnsImplTest, CancelQuery) {
  initialize();

  auto* query = resolver_->resolve(
      "localhost", DnsLookupFamily::All,
      [](DnsResolver::ResolutionStatus, absl::string_view, std::list<DnsResponse>&&) {
        // Should not be called after cancel.
      });

  EXPECT_NE(query, nullptr);
  // The pending_resolutions gauge tracks the live query.
  EXPECT_EQ(1, stats_store_
                   .gauge("dns.hickory.pending_resolutions", Stats::Gauge::ImportMode::NeverImport)
                   .value());

  query->cancel(ActiveDnsQuery::CancelReason::QueryAbandoned);

  // cancel() must reconcile the gauge synchronously and free the pending object. This is
  // the regression test for https://github.com/envoyproxy/envoy/issues/45058.
  EXPECT_EQ(0, stats_store_
                   .gauge("dns.hickory.pending_resolutions", Stats::Gauge::ImportMode::NeverImport)
                   .value());

  // Resolve a second query to verify the resolver is still functional after cancel.
  bool second_callback_called = false;
  auto* query2 = resolver_->resolve(
      "localhost", DnsLookupFamily::All,
      [this, &second_callback_called](DnsResolver::ResolutionStatus status, absl::string_view,
                                      std::list<DnsResponse>&&) {
        second_callback_called = true;
        EXPECT_EQ(status, DnsResolver::ResolutionStatus::Completed);
        dispatcher_->exit();
      });

  EXPECT_NE(query2, nullptr);
  dispatcher_->run(Event::Dispatcher::RunType::RunUntilExit);
  EXPECT_TRUE(second_callback_called);
}

TEST_F(HickoryDnsImplTest, ResetNetworking) {
  initialize();

  // resetNetworking should not crash. It clears the resolver cache.
  resolver_->resetNetworking();

  // Verify the resolver still works after reset.
  bool callback_called = false;
  resolver_->resolve("localhost", DnsLookupFamily::All,
                     [this, &callback_called](DnsResolver::ResolutionStatus status,
                                              absl::string_view, std::list<DnsResponse>&&) {
                       callback_called = true;
                       EXPECT_EQ(status, DnsResolver::ResolutionStatus::Completed);
                       dispatcher_->exit();
                     });

  dispatcher_->run(Event::Dispatcher::RunType::RunUntilExit);
  EXPECT_TRUE(callback_called);
}

TEST_F(HickoryDnsImplTest, MultipleSimultaneousQueries) {
  initialize();

  int callbacks_received = 0;
  constexpr int num_queries = 5;

  for (int i = 0; i < num_queries; i++) {
    resolver_->resolve("localhost", DnsLookupFamily::All,
                       [this, &callbacks_received](DnsResolver::ResolutionStatus status,
                                                   absl::string_view, std::list<DnsResponse>&&) {
                         EXPECT_EQ(status, DnsResolver::ResolutionStatus::Completed);
                         callbacks_received++;
                         if (callbacks_received == num_queries) {
                           dispatcher_->exit();
                         }
                       });
  }

  dispatcher_->run(Event::Dispatcher::RunType::RunUntilExit);
  EXPECT_EQ(callbacks_received, num_queries);
  checkStats(num_queries /*resolve_total*/, 0 /*pending_resolutions*/, 0 /*not_found*/,
             0 /*get_addr_failure*/, 0 /*timeouts*/);
}

TEST_F(HickoryDnsImplTest, ActiveDnsQueryTracing) {
  initialize();

  auto* query = resolver_->resolve("localhost", DnsLookupFamily::All,
                                   [this](DnsResolver::ResolutionStatus, absl::string_view,
                                          std::list<DnsResponse>&&) { dispatcher_->exit(); });

  // The Hickory resolver does not support tracing, so these should be no-ops.
  EXPECT_NE(query, nullptr);
  query->addTrace(0);
  EXPECT_TRUE(query->getTraces().empty());

  dispatcher_->run(Event::Dispatcher::RunType::RunUntilExit);
}

// -- Tests for the ABI callback and internal error paths --

TEST_F(HickoryDnsImplTest, OnResolveCompleteWithUnknownQueryId) {
  initialize();
  checkStats(0, 0, 0, 0, 0);

  // Call onResolveComplete with a query ID that does not exist in pending_queries_.
  // This exercises the early return in onResolveComplete.
  auto* hickory_resolver = dynamic_cast<HickoryDnsResolver*>(resolver_.get());
  ASSERT_NE(hickory_resolver, nullptr);

  // This should silently return without crashing or affecting stats.
  hickory_resolver->onResolveComplete(
      999999, envoy_dynamic_module_type_dns_resolution_status_Completed, "should_be_ignored", {});
  checkStats(0, 0, 0, 0, 0);
}

TEST_F(HickoryDnsImplTest, AbiCallbackWithNullAddress) {
  initialize();

  auto* hickory_resolver = dynamic_cast<HickoryDnsResolver*>(resolver_.get());
  ASSERT_NE(hickory_resolver, nullptr);

  envoy_dynamic_module_type_dns_address null_addr;
  null_addr.address_ptr = nullptr;
  null_addr.address_length = 0;
  null_addr.ttl_seconds = 60;

  envoy_dynamic_module_type_module_buffer details_buf;
  details_buf.ptr = nullptr;
  details_buf.length = 0;

  // Call the ABI callback directly with a null address entry. The query ID does not match
  // any pending query, so onResolveComplete will early-return after the post.
  envoy_dynamic_module_callback_dns_resolve_complete(
      HickoryDnsResolverTestPeer::completionToken(*hickory_resolver), 0,
      envoy_dynamic_module_type_dns_resolution_status_Completed, details_buf, &null_addr, 1);

  // Run the dispatcher to process the posted lambda.
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
}

// A completion that arrives after the resolver is destroyed resolves to no target and is dropped
// without touching freed memory. A new resolver receives a distinct token, so the stale token
// stays unresolved.
TEST_F(HickoryDnsImplTest, LateCompletionAfterDestroyIsDropped) {
  initialize();
  auto* hickory_resolver = dynamic_cast<HickoryDnsResolver*>(resolver_.get());
  ASSERT_NE(hickory_resolver, nullptr);
  const void* stale_token = HickoryDnsResolverTestPeer::completionToken(*hickory_resolver);

  // Destroy the resolver, which unregisters its token.
  resolver_.reset();

  envoy_dynamic_module_type_module_buffer details_buf;
  details_buf.ptr = nullptr;
  details_buf.length = 0;

  // The stale token no longer resolves, so the completion is dropped.
  envoy_dynamic_module_callback_dns_resolve_complete(
      stale_token, 0, envoy_dynamic_module_type_dns_resolution_status_Completed, details_buf,
      nullptr, 0);

  // A new resolver gets a distinct token, so the stale token still resolves to nothing.
  initialize();
  envoy_dynamic_module_callback_dns_resolve_complete(
      stale_token, 0, envoy_dynamic_module_type_dns_resolution_status_Completed, details_buf,
      nullptr, 0);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
}

TEST_F(HickoryDnsImplTest, AbiCallbackWithEmptyAddress) {
  initialize();
  auto* hickory_resolver = dynamic_cast<HickoryDnsResolver*>(resolver_.get());
  ASSERT_NE(hickory_resolver, nullptr);

  // Address with valid pointer but zero length should also be skipped.
  const char* dummy = "1.2.3.4:0";
  envoy_dynamic_module_type_dns_address empty_addr;
  empty_addr.address_ptr = dummy;
  empty_addr.address_length = 0;
  empty_addr.ttl_seconds = 60;

  envoy_dynamic_module_type_module_buffer details_buf;
  details_buf.ptr = nullptr;
  details_buf.length = 0;

  envoy_dynamic_module_callback_dns_resolve_complete(
      HickoryDnsResolverTestPeer::completionToken(*hickory_resolver), 0,
      envoy_dynamic_module_type_dns_resolution_status_Completed, details_buf, &empty_addr, 1);

  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
}

TEST_F(HickoryDnsImplTest, AbiCallbackWithInvalidAddress) {
  initialize();
  auto* hickory_resolver = dynamic_cast<HickoryDnsResolver*>(resolver_.get());
  ASSERT_NE(hickory_resolver, nullptr);

  // An address string that cannot be parsed should be silently skipped.
  const std::string bad_addr = "not-an-address";
  envoy_dynamic_module_type_dns_address invalid_addr;
  invalid_addr.address_ptr = bad_addr.c_str();
  invalid_addr.address_length = bad_addr.size();
  invalid_addr.ttl_seconds = 60;

  envoy_dynamic_module_type_module_buffer details_buf;
  details_buf.ptr = nullptr;
  details_buf.length = 0;

  envoy_dynamic_module_callback_dns_resolve_complete(
      HickoryDnsResolverTestPeer::completionToken(*hickory_resolver), 0,
      envoy_dynamic_module_type_dns_resolution_status_Completed, details_buf, &invalid_addr, 1);

  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
}

TEST_F(HickoryDnsImplTest, CancelledQueryResultIsDropped) {
  initialize();

  // Issue a resolve to a domain that takes some time, then cancel it.
  bool callback_called = false;
  auto* query =
      resolver_->resolve("localhost", DnsLookupFamily::All,
                         [&callback_called](DnsResolver::ResolutionStatus, absl::string_view,
                                            std::list<DnsResponse>&&) { callback_called = true; });

  EXPECT_NE(query, nullptr);
  query->cancel(ActiveDnsQuery::CancelReason::QueryAbandoned);

  // Issue a second query and wait for it to complete. By the time it finishes, the
  // first query's async result has also arrived and been dropped because cancel()
  // removed the entry from pending_queries_.
  bool second_callback_called = false;
  resolver_->resolve("localhost", DnsLookupFamily::All,
                     [this, &second_callback_called](DnsResolver::ResolutionStatus,
                                                     absl::string_view, std::list<DnsResponse>&&) {
                       second_callback_called = true;
                       dispatcher_->exit();
                     });

  dispatcher_->run(Event::Dispatcher::RunType::RunUntilExit);
  EXPECT_TRUE(second_callback_called);
  EXPECT_FALSE(callback_called);
  // Only the second query produces a resolve_total bump; the cancelled query does not.
  EXPECT_EQ(1, stats_store_.counter("dns.hickory.resolve_total").value());
  EXPECT_EQ(0, stats_store_
                   .gauge("dns.hickory.pending_resolutions", Stats::Gauge::ImportMode::NeverImport)
                   .value());
}

TEST_F(HickoryDnsImplTest, OnResolveCompleteForCancelledQuery) {
  initialize();
  auto* hickory_resolver = dynamic_cast<HickoryDnsResolver*>(resolver_.get());
  ASSERT_NE(hickory_resolver, nullptr);

  // Issue a query and immediately cancel it. cancel() removes the entry from
  // `pending_queries_` synchronously, so a late `onResolveComplete` for the same
  // query ID must safely no-op without invoking the user callback.
  bool callback_called = false;
  auto* query =
      resolver_->resolve("localhost", DnsLookupFamily::All,
                         [&callback_called](DnsResolver::ResolutionStatus, absl::string_view,
                                            std::list<DnsResponse>&&) { callback_called = true; });
  EXPECT_NE(query, nullptr);
  query->cancel(ActiveDnsQuery::CancelReason::QueryAbandoned);

  // Simulate the Tokio task delivering a late result for the cancelled query. The
  // lookup must hit the unknown-id early return because cancel() removed the entry.
  hickory_resolver->onResolveComplete(
      kFirstQueryId, envoy_dynamic_module_type_dns_resolution_status_Completed, "resolved", {});

  EXPECT_FALSE(callback_called);
  // resolve_total is not incremented for cancelled queries.
  EXPECT_EQ(0, stats_store_.counter("dns.hickory.resolve_total").value());
}

TEST_F(HickoryDnsImplTest, DestroyWithPendingQueries) {
  initialize();

  // Issue multiple queries and then destroy the resolver without waiting for results.
  // This exercises the destructor cleanup path.
  for (int i = 0; i < 3; i++) {
    resolver_->resolve(
        "localhost", DnsLookupFamily::All,
        [](DnsResolver::ResolutionStatus, absl::string_view, std::list<DnsResponse>&&) {});
  }

  // Destroy the resolver immediately. The destructor cancels remaining queries, shuts
  // down the Tokio runtime, and decrements the gauge for each abandoned query.
  resolver_.reset();
  EXPECT_EQ(0, stats_store_
                   .gauge("dns.hickory.pending_resolutions", Stats::Gauge::ImportMode::NeverImport)
                   .value());
}

// Regression test for https://github.com/envoyproxy/envoy/issues/45058 with high
// cancel volume. The DFP scenario in the issue cancels a query for every timeout, and
// previously each cancel leaked one pending_resolutions gauge tick and one heap object.
TEST_F(HickoryDnsImplTest, RepeatedCancelDoesNotLeakGauge) {
  initialize();

  constexpr int kIterations = 50;
  for (int i = 0; i < kIterations; ++i) {
    auto* query = resolver_->resolve(
        "localhost", DnsLookupFamily::All,
        [](DnsResolver::ResolutionStatus, absl::string_view, std::list<DnsResponse>&&) {
          FAIL() << "callback must not fire for a cancelled query";
        });
    ASSERT_NE(query, nullptr);
    query->cancel(ActiveDnsQuery::CancelReason::Timeout);
  }

  EXPECT_EQ(0, stats_store_
                   .gauge("dns.hickory.pending_resolutions", Stats::Gauge::ImportMode::NeverImport)
                   .value());
  EXPECT_EQ(0, stats_store_.counter("dns.hickory.resolve_total").value());
}

// Test-only stub that simulates a Rust panic propagating across the FFI boundary
// by returning a null query pointer from `on_dns_resolve`.
envoy_dynamic_module_type_dns_query_module_ptr
stubOnDnsResolveReturningNull(envoy_dynamic_module_type_dns_resolver_module_ptr,
                              envoy_dynamic_module_type_envoy_buffer,
                              envoy_dynamic_module_type_dns_lookup_family, uint64_t) {
  return nullptr;
}

// Regression test for null returns from the Rust resolve FFI. If the Rust module
// panics or `DnsResolverInstance::resolve` returns `None`, the SDK returns null.
// The C++ shell must invoke the user callback synchronously with `Failure` rather
// than asserting or leaking the `pending_resolutions` gauge tick.
TEST_F(HickoryDnsImplTest, ResolveFailsSynchronouslyWhenFfiReturnsNull) {
  envoy::extensions::network::dns_resolver::hickory::v3::HickoryDnsResolverConfig proto_config;
  auto config_or = HickoryDnsResolverConfig::create(proto_config);
  ASSERT_OK(config_or);
  auto config = std::move(*config_or);

  config->on_dns_resolve_ = stubOnDnsResolveReturningNull;

  absl::Status creation_status = absl::OkStatus();
  auto resolver = std::make_shared<HickoryDnsResolver>(config, *dispatcher_, api_->rootScope(),
                                                       creation_status);
  ASSERT_OK(creation_status);

  bool callback_called = false;
  auto* query = resolver->resolve("example.com", DnsLookupFamily::All,
                                  [&callback_called](DnsResolver::ResolutionStatus status,
                                                     absl::string_view details,
                                                     std::list<DnsResponse>&& responses) {
                                    callback_called = true;
                                    EXPECT_EQ(status, DnsResolver::ResolutionStatus::Failure);
                                    EXPECT_EQ(details, "hickory_dns_dispatch_failure");
                                    EXPECT_TRUE(responses.empty());
                                  });

  EXPECT_EQ(query, nullptr);
  EXPECT_TRUE(callback_called);
  EXPECT_EQ(1, stats_store_.counter("dns.hickory.resolve_total").value());
  EXPECT_EQ(1, stats_store_.counter("dns.hickory.get_addr_failure").value());
  EXPECT_EQ(0, stats_store_
                   .gauge("dns.hickory.pending_resolutions", Stats::Gauge::ImportMode::NeverImport)
                   .value());
}

// Regression test for a UAF in the ABI callback. If the resolver is destroyed
// after the callback has copied response data and posted a lambda to the dispatcher but
// before the dispatcher runs that lambda, the lambda must not dereference a freed
// resolver.
TEST_F(HickoryDnsImplTest, ResolverDestroyedBeforePostedCallbackRuns) {
  initialize();
  auto* hickory_resolver = dynamic_cast<HickoryDnsResolver*>(resolver_.get());
  ASSERT_NE(hickory_resolver, nullptr);

  // Issue a query so the first query ID is registered in pending_queries_.
  bool callback_called = false;
  resolver_->resolve("localhost", DnsLookupFamily::All,
                     [&callback_called](DnsResolver::ResolutionStatus, absl::string_view,
                                        std::list<DnsResponse>&&) { callback_called = true; });

  // Invoke the ABI callback directly to deterministically reproduce the post sequence
  // without depending on Tokio timing. This posts a lambda capturing a weak_ptr.
  const std::string addr_str = "127.0.0.1:0";
  envoy_dynamic_module_type_dns_address addr;
  addr.address_ptr = addr_str.c_str();
  addr.address_length = addr_str.size();
  addr.ttl_seconds = 60;

  envoy_dynamic_module_type_module_buffer details_buf;
  details_buf.ptr = nullptr;
  details_buf.length = 0;

  envoy_dynamic_module_callback_dns_resolve_complete(
      HickoryDnsResolverTestPeer::completionToken(*hickory_resolver), kFirstQueryId,
      envoy_dynamic_module_type_dns_resolution_status_Completed, details_buf, &addr, 1);

  // Destroy the resolver before the dispatcher processes the queued lambda. Without
  // weak_ptr, the lambda's captured raw pointer would dangle and dereferencing it would
  // be undefined behavior (ASan would catch the use-after-free).
  resolver_.reset();

  // Drain the dispatcher. The lambda's weak_ptr.lock() returns nullptr, so the lambda
  // exits without touching the freed resolver and the user callback is not invoked.
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_FALSE(callback_called);
}

// A direct completion stands in for the module with two addresses of each family, interleaved. The
// choice keeps every address of the preferred family in the order it arrived and drops the other
// family wherever it sits.
TEST_F(HickoryDnsImplTest, LookupFamilyKeepsPreferredAddressesInOrder) {
  initialize();
  auto* hickory_resolver = dynamic_cast<HickoryDnsResolver*>(resolver_.get());
  ASSERT_NE(hickory_resolver, nullptr);

  std::vector<Address::InstanceConstSharedPtr> parsed;
  for (const char* address : {"192.0.2.1", "2001:db8::1", "192.0.2.2", "2001:db8::2"}) {
    parsed.push_back(Utility::parseInternetAddressNoThrow(address));
    ASSERT_NE(parsed.back(), nullptr) << address;
  }

  uint64_t query_id = kFirstQueryId;
  const auto resolve = [&](DnsLookupFamily family) {
    std::vector<std::string> addresses;
    bool callback_called = false;
    resolver_->resolve("example.invalid", family,
                       [&](DnsResolver::ResolutionStatus status, absl::string_view,
                           std::list<DnsResponse>&& response) {
                         callback_called = true;
                         EXPECT_EQ(status, DnsResolver::ResolutionStatus::Completed);
                         for (const auto& resp : response) {
                           addresses.push_back(resp.addrInfo().address_->ip()->addressAsString());
                         }
                       });
    std::list<DnsResponse> response;
    for (const auto& address : parsed) {
      response.emplace_back(address, std::chrono::seconds(30));
    }
    hickory_resolver->onResolveComplete(query_id++,
                                        envoy_dynamic_module_type_dns_resolution_status_Completed,
                                        "", std::move(response));
    EXPECT_TRUE(callback_called);
    return addresses;
  };

  EXPECT_THAT(resolve(DnsLookupFamily::Auto), testing::ElementsAre("2001:db8::1", "2001:db8::2"));
  EXPECT_THAT(resolve(DnsLookupFamily::V4Preferred),
              testing::ElementsAre("192.0.2.1", "192.0.2.2"));
}

TEST_F(HickoryDnsImplTest, StatsNotFoundOnDirectCallback) {
  initialize();
  auto* hickory_resolver = dynamic_cast<HickoryDnsResolver*>(resolver_.get());
  ASSERT_NE(hickory_resolver, nullptr);

  bool callback_called = false;
  resolver_->resolve("localhost", DnsLookupFamily::All,
                     [this, &callback_called](DnsResolver::ResolutionStatus, absl::string_view,
                                              std::list<DnsResponse>&&) {
                       callback_called = true;
                       dispatcher_->exit();
                     });
  dispatcher_->run(Event::Dispatcher::RunType::RunUntilExit);
  EXPECT_TRUE(callback_called);
  checkStats(1 /*resolve_total*/, 0 /*pending_resolutions*/, 0 /*not_found*/,
             0 /*get_addr_failure*/, 0 /*timeouts*/);

  // Simulate a not-found resolution by directly calling onResolveComplete with a "no record
  // found" detail string matching the pattern produced by the Hickory Rust module.
  callback_called = false;
  auto* query2 =
      resolver_->resolve("example.invalid", DnsLookupFamily::All,
                         [this, &callback_called](DnsResolver::ResolutionStatus status,
                                                  absl::string_view, std::list<DnsResponse>&&) {
                           callback_called = true;
                           EXPECT_EQ(status, DnsResolver::ResolutionStatus::Failure);
                           dispatcher_->exit();
                         });
  EXPECT_NE(query2, nullptr);
  // Override the async resolution by posting a direct onResolveComplete. Query ID is 2
  // (second query on this resolver).
  hickory_resolver->onResolveComplete(
      2, envoy_dynamic_module_type_dns_resolution_status_Failure,
      "A lookup failed: no record found for Query { name: Name(\"example.invalid.\"), "
      "query_type: A, query_class: IN }",
      {});
  EXPECT_TRUE(callback_called);
  checkStats(2 /*resolve_total*/, 0 /*pending_resolutions*/, 1 /*not_found*/,
             0 /*get_addr_failure*/, 0 /*timeouts*/);
}

TEST_F(HickoryDnsImplTest, StatsTimeoutOnDirectCallback) {
  initialize();
  auto* hickory_resolver = dynamic_cast<HickoryDnsResolver*>(resolver_.get());
  ASSERT_NE(hickory_resolver, nullptr);

  bool callback_called = false;
  auto* query =
      resolver_->resolve("timeout.example", DnsLookupFamily::All,
                         [this, &callback_called](DnsResolver::ResolutionStatus status,
                                                  absl::string_view, std::list<DnsResponse>&&) {
                           callback_called = true;
                           EXPECT_EQ(status, DnsResolver::ResolutionStatus::Failure);
                           dispatcher_->exit();
                         });
  EXPECT_NE(query, nullptr);
  hickory_resolver->onResolveComplete(
      1, envoy_dynamic_module_type_dns_resolution_status_Failure,
      "A lookup failed: DNS request timed out for Name(\"timeout.example.\")", {});
  EXPECT_TRUE(callback_called);
  checkStats(1 /*resolve_total*/, 0 /*pending_resolutions*/, 0 /*not_found*/,
             0 /*get_addr_failure*/, 1 /*timeouts*/);
}

TEST_F(HickoryDnsImplTest, StatsGetAddrFailureOnDirectCallback) {
  initialize();
  auto* hickory_resolver = dynamic_cast<HickoryDnsResolver*>(resolver_.get());
  ASSERT_NE(hickory_resolver, nullptr);

  bool callback_called = false;
  auto* query =
      resolver_->resolve("fail.example", DnsLookupFamily::All,
                         [this, &callback_called](DnsResolver::ResolutionStatus status,
                                                  absl::string_view, std::list<DnsResponse>&&) {
                           callback_called = true;
                           EXPECT_EQ(status, DnsResolver::ResolutionStatus::Failure);
                           dispatcher_->exit();
                         });
  EXPECT_NE(query, nullptr);
  hickory_resolver->onResolveComplete(1, envoy_dynamic_module_type_dns_resolution_status_Failure,
                                      "A lookup failed: connection refused", {});
  EXPECT_TRUE(callback_called);
  checkStats(1 /*resolve_total*/, 0 /*pending_resolutions*/, 0 /*not_found*/,
             1 /*get_addr_failure*/, 0 /*timeouts*/);
}

TEST_F(HickoryDnsImplTest, StatsPendingResolutionsGauge) {
  initialize();
  checkStats(0, 0, 0, 0, 0);

  // Issue a query. The pending_resolutions gauge is incremented synchronously in resolve().
  resolver_->resolve("localhost", DnsLookupFamily::All,
                     [this](DnsResolver::ResolutionStatus, absl::string_view,
                            std::list<DnsResponse>&&) { dispatcher_->exit(); });

  // After resolve() but before the async callback, the gauge should reflect at least 1
  // pending resolution. However, since the `Tokio` task may complete extremely quickly, we
  // verify the gauge is correct after the dispatcher runs.
  dispatcher_->run(Event::Dispatcher::RunType::RunUntilExit);
  checkStats(1 /*resolve_total*/, 0 /*pending_resolutions*/, 0 /*not_found*/,
             0 /*get_addr_failure*/, 0 /*timeouts*/);
}

TEST_F(HickoryDnsImplTest, StatsOnCancelledQuery) {
  initialize();

  auto* query = resolver_->resolve(
      "localhost", DnsLookupFamily::All,
      [](DnsResolver::ResolutionStatus, absl::string_view, std::list<DnsResponse>&&) {});
  EXPECT_NE(query, nullptr);
  query->cancel(ActiveDnsQuery::CancelReason::QueryAbandoned);

  // cancel() reconciles the gauge synchronously; no need to drive the dispatcher or
  // destroy the resolver to observe the decrement.
  EXPECT_EQ(0, stats_store_
                   .gauge("dns.hickory.pending_resolutions", Stats::Gauge::ImportMode::NeverImport)
                   .value());

  // Resolve a second query and wait for it to complete.
  bool second_callback_called = false;
  resolver_->resolve("localhost", DnsLookupFamily::All,
                     [this, &second_callback_called](DnsResolver::ResolutionStatus,
                                                     absl::string_view, std::list<DnsResponse>&&) {
                       second_callback_called = true;
                       dispatcher_->exit();
                     });
  dispatcher_->run(Event::Dispatcher::RunType::RunUntilExit);
  EXPECT_TRUE(second_callback_called);

  // Exactly one query completed (the second one). The cancelled query never produces a
  // resolve_total bump.
  EXPECT_EQ(1, stats_store_.counter("dns.hickory.resolve_total").value());
  EXPECT_EQ(0, stats_store_.counter("dns.hickory.not_found").value());
  EXPECT_EQ(0, stats_store_.counter("dns.hickory.get_addr_failure").value());
  EXPECT_EQ(0, stats_store_.counter("dns.hickory.timeouts").value());
  EXPECT_EQ(0, stats_store_
                   .gauge("dns.hickory.pending_resolutions", Stats::Gauge::ImportMode::NeverImport)
                   .value());
}

TEST_F(HickoryDnsImplTest, ResolveIpAddressV4) {
  initialize();

  bool callback_called = false;
  auto* query = resolver_->resolve(
      "127.0.0.1", DnsLookupFamily::All,
      [this, &callback_called](DnsResolver::ResolutionStatus status, absl::string_view,
                               std::list<DnsResponse>&& response) {
        callback_called = true;
        EXPECT_EQ(status, DnsResolver::ResolutionStatus::Completed);
        EXPECT_FALSE(response.empty());
        if (!response.empty()) {
          EXPECT_NE(response.front().addrInfo().address_->ip()->ipv4(), nullptr);
        }
        dispatcher_->exit();
      });

  EXPECT_NE(query, nullptr);
  dispatcher_->run(Event::Dispatcher::RunType::RunUntilExit);
  EXPECT_TRUE(callback_called);
}

TEST_F(HickoryDnsImplTest, ResolveIpAddressV6) {
  initialize();

  bool callback_called = false;
  auto* query = resolver_->resolve(
      "::1", DnsLookupFamily::All,
      [this, &callback_called](DnsResolver::ResolutionStatus status, absl::string_view,
                               std::list<DnsResponse>&& response) {
        callback_called = true;
        EXPECT_EQ(status, DnsResolver::ResolutionStatus::Completed);
        EXPECT_FALSE(response.empty());
        if (!response.empty()) {
          EXPECT_NE(response.front().addrInfo().address_->ip()->ipv6(), nullptr);
        }
        dispatcher_->exit();
      });

  EXPECT_NE(query, nullptr);
  dispatcher_->run(Event::Dispatcher::RunType::RunUntilExit);
  EXPECT_TRUE(callback_called);
}

TEST_F(HickoryDnsImplTest, ResolveSrvNotImplemented) {
  initialize();

  DnsResolver::ResolutionStatus result_status{};
  bool callback_called = false;
  auto* query = resolver_->resolveSrv("localhost",
                                      [this, &callback_called, &result_status](
                                          DnsResolver::ResolutionStatus status,
                                          absl::string_view ABSL_ATTRIBUTE_UNUSED,
                                          std::list<DnsResponse>&& response ABSL_ATTRIBUTE_UNUSED) {
                                        result_status = status;
                                        callback_called = true;
                                        dispatcher_->exit();
                                      });

  EXPECT_EQ(query, nullptr);
  dispatcher_->run(Event::Dispatcher::RunType::RunUntilExit);
  EXPECT_TRUE(callback_called);
  EXPECT_EQ(result_status, DnsResolver::ResolutionStatus::Failure);
}

// -- Failure-path tests for HickoryDnsResolverConfig::create() -----------------------------------
//
// The production path uses the statically linked ``hickory_dns_static`` module so the load,
// symbol-resolution, and module-rejection failure branches are unreachable. These tests use
// ``HickoryDnsResolverConfigTestPeer::createForModule`` to substitute test-only modules that
// trigger each branch deterministically.

// Fixture for failure-path tests that need ``ENVOY_DYNAMIC_MODULES_SEARCH_PATH`` pointing at
// the central dynamic-modules test_data directory so ``newDynamicModuleByName`` can locate
// the stub shared objects.
class HickoryDnsConfigFailureTest : public testing::Test {
public:
  HickoryDnsConfigFailureTest() {
    Extensions::DynamicModules::DynamicModulesTestEnvironment::setModulesSearchPath();
  }
};

// Verifies that a proto whose ``Duration`` field has out-of-range ``nanos`` causes
// ``MessageToJsonString`` to fail with ``InvalidArgumentError("duration out of range")``,
// which the shell wraps as ``InternalError``. ``nanos`` must be in ``[-999_999_999,
// 999_999_999]`` per the well-known ``Duration`` JSON serialization rules.
TEST_F(HickoryDnsConfigFailureTest, ConfigCreateFailsOnJsonSerializationError) {
  envoy::extensions::network::dns_resolver::hickory::v3::HickoryDnsResolverConfig proto_config;
  proto_config.mutable_query_timeout()->set_seconds(0);
  proto_config.mutable_query_timeout()->set_nanos(1'000'000'000);

  auto result = HickoryDnsResolverConfig::create(proto_config);
  ASSERT_THAT(result, HasStatus(absl::StatusCode::kInternal,
                                testing::HasSubstr(
                                    "Failed to serialize HickoryDnsResolverConfig to JSON")));
}

// Verifies that loading a module name with no static ``program_init`` symbol and no shared
// object on the search path fails, and the shell wraps the loader error as ``InternalError``.
TEST_F(HickoryDnsConfigFailureTest, ConfigCreateFailsWhenModuleMissing) {
  envoy::extensions::network::dns_resolver::hickory::v3::HickoryDnsResolverConfig proto_config;
  auto result =
      HickoryDnsResolverConfigTestPeer::createForModule(proto_config, "envoy_hickory_test_absent");
  ASSERT_THAT(result, HasStatus(absl::StatusCode::kInternal,
                                testing::HasSubstr("Failed to load Hickory DNS dynamic module")));
}

// Verifies that loading a module that exposes ``program_init`` but lacks the DNS resolver ABI
// symbols fails on the first ``RESOLVE_SYMBOL`` lookup, and the shell wraps the loader error
// as ``InternalError`` with the offending symbol name.
TEST_F(HickoryDnsConfigFailureTest, ConfigCreateFailsWhenDnsAbiSymbolsMissing) {
  envoy::extensions::network::dns_resolver::hickory::v3::HickoryDnsResolverConfig proto_config;
  auto result = HickoryDnsResolverConfigTestPeer::createForModule(proto_config, "matcher_no_op");
  ASSERT_THAT(result,
              HasStatus(absl::StatusCode::kInternal,
                        testing::HasSubstr("Failed to resolve Hickory DNS ABI symbol "
                                           "'envoy_dynamic_module_on_dns_resolver_config_new'")));
}

// Verifies that a module returning null from ``on_dns_resolver_config_new`` causes the shell
// to surface ``InvalidArgumentError`` so operators see a configuration failure rather than a
// crash.
TEST_F(HickoryDnsConfigFailureTest, ConfigCreateFailsWhenModuleRejectsConfig) {
  envoy::extensions::network::dns_resolver::hickory::v3::HickoryDnsResolverConfig proto_config;
  auto result = HickoryDnsResolverConfigTestPeer::createForModule(proto_config,
                                                                  "dns_resolver_config_new_fail");
  ASSERT_THAT(result,
              HasStatus(absl::StatusCode::kInvalidArgument,
                        testing::HasSubstr("Hickory DNS module rejected the configuration")));
}

// Verifies that a module whose configuration loads but which returns null from
// ``on_dns_resolver_new`` surfaces ``InvalidArgumentError`` so operators see a configuration
// failure rather than a process abort, for example under resource exhaustion.
TEST_F(HickoryDnsConfigFailureTest, ResolverCreateFailsWhenModuleReturnsNull) {
  envoy::extensions::network::dns_resolver::hickory::v3::HickoryDnsResolverConfig proto_config;
  auto config_or =
      HickoryDnsResolverConfigTestPeer::createForModule(proto_config, "dns_resolver_new_fail");
  ASSERT_OK(config_or);

  Stats::TestUtil::TestStore stats_store;
  Api::ApiPtr api = Api::createApiForTest(stats_store);
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("test_thread");

  absl::Status creation_status = absl::OkStatus();
  auto resolver = std::make_shared<HickoryDnsResolver>(std::move(*config_or), *dispatcher,
                                                       api->rootScope(), creation_status);
  EXPECT_THAT(creation_status, HasStatus(absl::StatusCode::kInvalidArgument,
                                         testing::HasSubstr("could not create the resolver")));
}

// Verifies that the factory propagates an ``unpackTo`` failure when ``typed_config`` contains
// an ``Any`` whose ``type_url`` does not match ``HickoryDnsResolverConfig``. The factory is
// looked up by name directly to bypass ``createDnsResolverFactoryFromTypedConfig``'s type-URL
// check so the failure surfaces inside ``createDnsResolver`` at the ``unpackTo`` call site.
TEST_F(HickoryDnsConfigFailureTest, FactoryReturnsErrorOnInvalidTypedConfig) {
  Stats::TestUtil::TestStore stats_store;
  Api::ApiPtr api = Api::createApiForTest(stats_store);
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("test_thread");

  auto* factory = Registry::FactoryRegistry<Network::DnsResolverFactory>::getFactory(
      "envoy.network.dns_resolver.hickory");
  ASSERT_NE(factory, nullptr);

  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  typed_dns_resolver_config.set_name("envoy.network.dns_resolver.hickory");
  // Pack a wholly different message type so ``MessageUtil::unpackTo`` reports a type mismatch.
  envoy::config::core::v3::Address unrelated_message;
  unrelated_message.mutable_socket_address()->set_address("0.0.0.0");
  std::ignore = typed_dns_resolver_config.mutable_typed_config()->PackFrom(unrelated_message);

  auto result = factory->createDnsResolver(*dispatcher, *api, typed_dns_resolver_config);
  ASSERT_THAT(result, HasStatus(absl::StatusCode::kInternal,
                                testing::HasSubstr(
                                    "Unable to unpack as envoy.extensions.network.dns_resolver."
                                    "hickory.v3.HickoryDnsResolverConfig")));
}

// Verifies that the factory surfaces ``HickoryDnsResolverConfig::create()`` failures through
// ``RETURN_IF_NOT_OK_REF`` rather than ``ASSERT``-ing or constructing a resolver from a null
// config. Uses an out-of-range ``Duration`` so ``MessageToJsonString`` fails inside
// ``serializeConfigToJson``; the factory must propagate the wrapped ``InternalError``.
TEST_F(HickoryDnsConfigFailureTest, FactoryReturnsErrorWhenConfigCreateFails) {
  Stats::TestUtil::TestStore stats_store;
  Api::ApiPtr api = Api::createApiForTest(stats_store);
  Event::DispatcherPtr dispatcher = api->allocateDispatcher("test_thread");

  auto* factory = Registry::FactoryRegistry<Network::DnsResolverFactory>::getFactory(
      "envoy.network.dns_resolver.hickory");
  ASSERT_NE(factory, nullptr);

  envoy::extensions::network::dns_resolver::hickory::v3::HickoryDnsResolverConfig proto_config;
  proto_config.mutable_query_timeout()->set_seconds(0);
  proto_config.mutable_query_timeout()->set_nanos(1'000'000'000);

  envoy::config::core::v3::TypedExtensionConfig typed_dns_resolver_config;
  typed_dns_resolver_config.set_name("envoy.network.dns_resolver.hickory");
  std::ignore = typed_dns_resolver_config.mutable_typed_config()->PackFrom(proto_config);

  auto result = factory->createDnsResolver(*dispatcher, *api, typed_dns_resolver_config);
  ASSERT_THAT(result, HasStatus(absl::StatusCode::kInternal,
                                testing::HasSubstr(
                                    "Failed to serialize HickoryDnsResolverConfig to JSON")));
}

} // namespace
} // namespace Network
} // namespace Envoy
