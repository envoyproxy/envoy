#pragma once

#include <chrono>
#include <cstdint>
#include <string>

#include "envoy/common/optref.h"
#include "envoy/event/dispatcher.h"
#include "envoy/event/timer.h"
#include "envoy/server/factory_context.h"
#include "envoy/singleton/instance.h"
#include "envoy/stats/scope.h"

#include "absl/container/flat_hash_set.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

// Stat leaf names for dynamic-module config-load failures. They live in the shared package so that
// every dynamic-module extension type (HTTP/UDP/network/listener filters, transport sockets, load
// balancers, ...) reports failures under a single consistent ``dynamic_modules.`` namespace.
constexpr absl::string_view DynamicModulesStatRoot = "dynamic_modules";
// The module itself could not be loaded (missing/invalid source, dlopen failure, by-name miss).
constexpr absl::string_view ModuleLoadErrorStat = "module_load_error";
// A remote module source could not be fetched or loaded (incl. NACK-mode cache misses).
constexpr absl::string_view RemoteFetchErrorStat = "remote_fetch_error";
// The module loaded but initializing the in-module configuration failed.
constexpr absl::string_view ConfigInitErrorStat = "config_init_error";
// A per-route configuration failed to load or initialize.
constexpr absl::string_view PerRouteConfigErrorStat = "per_route_config_error";
// The module did not accept the memory limit that its configuration sets.
constexpr absl::string_view MemoryLimitErrorStat = "memory_limit_error";

/**
 * Increments the ``dynamic_modules.<leaf>`` counter, tagged with ``config_name``.
 *
 * The counter is created on the context's server-wide scope (``CommonFactoryContext::scope()``),
 * NOT a listener scope. A load failure makes the extension factory return a non-ok status, which
 * rejects the whole config update; the draft listener and its stats scope are then destroyed before
 * being merged into the live store, so a counter created on the listener scope would silently
 * disappear. The server scope outlives config add/remove/reject.
 *
 * @param context the factory context whose scope the counter is created on. If absent (a caller
 * without any factory context, e.g. the upstream HTTP conn-pool factory), this is a no-op.
 * @param config_name the configured name of the extension instance using the module (e.g.
 * ``filter_name``, ``transport_socket_name``, ``lb_policy_name``). Falls back to ``default`` if
 * empty.
 * @param leaf one of the ``*Stat`` leaf-name constants above.
 */
void incrementLoadFailure(OptRef<Server::Configuration::CommonFactoryContext> context,
                          absl::string_view config_name, absl::string_view leaf);

// Stat names for the memory that loaded modules report, under ``dynamic_modules.memory.``.
constexpr absl::string_view MemoryStatPrefix = "memory";
// The bytes that the modules of a name have reserved for their allocations.
constexpr absl::string_view MemoryReservedBytesStat = "reserved_bytes";
// The allocations that the modules of a name refused under their memory limits.
constexpr absl::string_view MemoryRefusedAllocationsStat = "refused_allocations";
// The memory limits of the modules of a name, or 0 if any of them has none.
constexpr absl::string_view MemoryLimitBytesStat = "limit_bytes";

// The admin endpoint that lists the loaded modules.
constexpr absl::string_view LoadedModulesAdminPath = "/dynamic_modules";

/**
 * Sets the ``dynamic_modules.memory.`` statistics from the memory that each loaded module reports
 * through envoy_dynamic_module_on_program_get_memory_usage, and the memory limit that the registry
 * of loaded modules records for it, on a main thread timer of its own. Each statistic is tagged
 * with ``module_name``, the sanitized name in the registry of loaded modules, and sums the objects
 * whose names sanitize alike. A server has one reporter, which polls every loaded module of the
 * process.
 */
class MemoryStatsReporter : public Singleton::Instance {
public:
  MemoryStatsReporter(Event::Dispatcher& main_thread_dispatcher, Stats::Scope& scope,
                      std::chrono::milliseconds interval);
  ~MemoryStatsReporter() override;

  /**
   * Creates the reporter of the server on the first call with a server factory context, which is
   * the context of the load or else the ServerFactoryContextInstance of the process, and does
   * nothing without one. The reporter reports at the ``stats_flush_interval`` of the bootstrap
   * configuration, read from the proto, since a load can run before the server creates its stats
   * configuration. The first call also registers the ``/dynamic_modules`` admin endpoint when the
   * server has an admin interface, which a serving server creates before any extension that loads
   * a module. A call with a context must be on the main thread.
   * @param context the server factory context of the load, if it has one.
   */
  static void startIfNeeded(OptRef<Server::Configuration::ServerFactoryContext> context);

private:
  void report();

  Stats::Scope& scope_;
  const std::chrono::milliseconds interval_;
  // The sanitized names whose reserved bytes gauge the last report set.
  absl::flat_hash_set<std::string> reported_names_;
  // The sanitized names whose limit gauge the last report set.
  absl::flat_hash_set<std::string> limited_names_;
  const Event::TimerPtr timer_;
};

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
