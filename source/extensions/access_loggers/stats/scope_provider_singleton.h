#pragma once

#include <memory>

#include "envoy/server/factory_context.h"
#include "envoy/singleton/instance.h"
#include "envoy/stats/scope.h"
#include "envoy/type/v3/scope.pb.h"

#include "source/common/common/thread.h"

#include "absl/container/flat_hash_map.h"

namespace Envoy {
namespace Stats {

// ScopeProviderSingleton is a process-wide singleton responsible for managing
// and vending Scopes with limits configuration inline.
class ScopeProviderSingleton;
class ScopeProviderSingletonPeer;
using ScopeProviderSingletonSharedPtr = std::shared_ptr<ScopeProviderSingleton>;

class ScopeProviderSingleton : public Singleton::Instance {
public:
  static Stats::ScopeSharedPtr
  getScope(Server::Configuration::GenericFactoryContext& factory_context,
           const envoy::type::v3::Scope& config);

  ScopeProviderSingleton() = default;

private:
  friend class ScopeProviderSingletonPeer;

  // Removes the cache entry for `hash` if the scope it refers to has expired. Called from the
  // cleanup callback of the vended scope, which may run on any thread and at any point during
  // teardown (e.g. after the main thread dispatcher has been destroyed), so it must not depend on
  // anything but the provider itself.
  void eraseIfExpired(size_t hash);

  mutable Thread::MutexBasicLockable mutex_;
  absl::flat_hash_map<size_t, std::weak_ptr<Stats::Scope>> scopes_ ABSL_GUARDED_BY(mutex_);
};

} // namespace Stats
} // namespace Envoy
