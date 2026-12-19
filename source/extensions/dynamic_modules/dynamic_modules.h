#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <string>

#include "envoy/common/optref.h"
#include "envoy/extensions/dynamic_modules/v3/dynamic_modules.pb.h"
#include "envoy/init/manager.h"
#include "envoy/server/factory_context.h"
#include "envoy/stats/scope.h"

#include "source/extensions/common/wasm/remote_async_datasource.h"
#include "source/extensions/dynamic_modules/dynamic_module_stats.h"
#include "source/extensions/dynamic_modules/module_registry.h"

#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

using ProtoDynamicModuleConfig = envoy::extensions::dynamic_modules::v3::DynamicModuleConfig;

/**
 * A class for loading and managing dynamic modules. This corresponds to a single dlopen handle
 * (for dynamically loaded modules) or a statically-linked symbol namespace (for static modules).
 * When the DynamicModule object is destroyed, the dlopen handle is closed (if applicable).
 *
 * This class is supposed to be initialized once in the main thread and can be shared with other
 * threads.
 */
class DynamicModule {
public:
  // Constructor for a dynamically loaded module (via dlopen).
  explicit DynamicModule(void* handle)
      : handle_(handle), on_program_get_memory_usage_(resolveOnProgramGetMemoryUsage()) {}
  // Constructor for a statically linked module. Symbols are resolved via dlsym(RTLD_DEFAULT)
  // with the module name used as a prefix: "<static_module_name>_<symbol>".
  explicit DynamicModule(absl::string_view static_module_name)
      : handle_(nullptr), static_module_name_(static_module_name),
        on_program_get_memory_usage_(resolveOnProgramGetMemoryUsage()) {}
  ~DynamicModule();

  /**
   * Records this object in the process-wide registry of loaded modules until it is destroyed. The
   * loader calls it once the program init of the module succeeded. A later call does nothing.
   * @param name the name that the registry records, if this is the first record of the loaded
   * object.
   */
  void registerLoaded(absl::string_view name);

  /**
   * Requests a memory limit for the loaded object on behalf of this holder until it is destroyed.
   * The object enforces the strictest limit that its live holders request, which Envoy passes to
   * the module through envoy_dynamic_module_on_program_set_memory_limit when it changes. Called on
   * the thread that loads the module, at most once per holder.
   * @param limit_bytes the requested memory limit in bytes.
   * @return FailedPrecondition if the program init of the module did not succeed, and
   * InvalidArgument if the limit is 0 or above MaxMemoryLimitBytes, the module does not export the
   * hook or it rejects a limit stricter than the one it enforces.
   */
  absl::Status setMemoryLimit(uint64_t limit_bytes);

  /**
   * Reads the memory that the module reports through
   * envoy_dynamic_module_on_program_get_memory_usage, without taking the lock of the registry of
   * loaded modules, since this object keeps the module loaded. Can be called from any thread,
   * concurrently.
   * @return the memory usage, or nullopt if the program init of the module did not succeed, or the
   * module does not export the hook or does not report its memory.
   */
  std::optional<MemoryUsage> memoryUsage() const;

  /**
   * @return whether the module exports envoy_dynamic_module_on_program_get_memory_usage.
   */
  bool hasMemoryUsageHook() const { return on_program_get_memory_usage_ != nullptr; }

  /**
   * Get a function pointer from the dynamic module with a specific type.
   * @param T the function pointer type to cast the symbol to.
   * @param symbol_ref the symbol to look up.
   * @return the symbol if found, otherwise nullptr.
   */
  template <typename T>
  absl::StatusOr<T> getFunctionPointer(const absl::string_view symbol_ref) const {
    static_assert(std::is_pointer<T>::value &&
                      std::is_function<typename std::remove_pointer<T>::type>::value,
                  "T must be a function pointer type");
    auto symbol = getSymbol(symbol_ref);
    if (symbol == nullptr) {
      return absl::InvalidArgumentError(absl::StrCat("Failed to resolve symbol ", symbol_ref));
    }
    return reinterpret_cast<T>(symbol);
  }

private:
  /**
   * Get a symbol from the dynamic module.
   * @param symbol_ref the symbol to look up.
   * @return the symbol if found, otherwise nullptr.
   */
  void* getSymbol(const absl::string_view symbol_ref) const;

  OnProgramGetMemoryUsageType resolveOnProgramGetMemoryUsage() const;

  // Drops the memory limit request of this object and removes it from the registry of loaded
  // modules if it registered. The destructor calls it before it closes the handle.
  void unregisterLoaded();

  // The raw dlopen handle that can be used to look up symbols. nullptr for static modules.
  void* handle_;
  // Non-empty for statically linked modules. When set, getSymbol() looks up
  // "<static_module_name>_<symbol>" via dlsym(RTLD_DEFAULT) instead of using handle_.
  const std::string static_module_name_;
  // nullptr when the module does not export envoy_dynamic_module_on_program_get_memory_usage.
  const OnProgramGetMemoryUsageType on_program_get_memory_usage_;
  bool registered_{false};
  // The memory limit that this holder requested, or 0 if it requested none.
  uint64_t requested_memory_limit_bytes_{0};
};

using DynamicModulePtr = std::unique_ptr<DynamicModule>;

/**
 * Creates a new DynamicModule. This is mainly exposed for testing purposes. Use
 * newDynamicModuleByName in wiring up dynamic modules.
 * @param object_file_absolute_path the absolute path to the object file to load.
 * @param do_not_close if true, the dlopen will be called with RTLD_NODELETE, so the loaded object
 * will not be destroyed. This is useful when an object has some global state that should not be
 * terminated. For example, c-shared objects compiled by Go doesn't support dlclose
 * https://github.com/golang/go/issues/11100.
 * @param load_globally if true, the dlopen will be called with RTLD_GLOBAL, so the loaded object
 * can share symbols with other dynamically loaded modules. This is useful for modules that need to
 * share symbols with other modules.
 *
 * The binding mode is not a parameter: the loader binds now (RTLD_NOW) by default and falls back to
 * lazy binding (RTLD_LAZY) when the ``envoy.reloadable_features.dynamic_modules_rtld_now`` runtime
 * guard is disabled.
 *
 * A call that finds the module already loaded runs its envoy_dynamic_module_on_program_init again
 * only if it failed, and never when the
 * ``envoy.reloadable_features.dynamic_modules_rerun_failed_program_init`` runtime guard is
 * disabled.
 *
 * @param name the configured name of the module, which the registry of loaded modules records for
 * an object that it does not hold yet. Defaults to moduleNameFromPath() of the object file.
 */
absl::StatusOr<DynamicModulePtr>
newDynamicModule(const std::filesystem::path& object_file_absolute_path, const bool do_not_close,
                 const bool load_globally = false, absl::string_view name = {});

/**
 * @return the name that the registry of loaded modules gives a module loaded from the given file
 * without a configured name, which is the file name without a ``lib`` prefix and without its
 * extension, such as ``foo`` for ``/path/libfoo.so``, or the whole file name when that leaves
 * nothing, such as ``lib.so``.
 * @param object_file_path the path of the object file.
 */
std::string moduleNameFromPath(const std::filesystem::path& object_file_path);

/**
 * Creates a new DynamicModule by name under the search path specified by the environment variable
 * `DYNAMIC_MODULES_SEARCH_PATH`. The file name is assumed to be `lib<module_name>.so`.
 * This is mostly a wrapper around newDynamicModule.
 * @param module_name the name of the module to load. If the symbol
 * ``<module_name>_envoy_dynamic_module_on_program_init`` is found in the process binary, the
 * module is treated as statically linked and newStaticModule is called instead of loading a
 * shared object. In that case, do_not_close and load_globally are ignored.
 * @param do_not_close if true, the dlopen will be called with RTLD_NODELETE, so the loaded object
 * will not be destroyed. This is useful when an object has some global state that should not be
 * terminated.
 * @param load_globally if true, the dlopen will be called with RTLD_GLOBAL, so the loaded object
 * can share symbols with other dynamically loaded modules. This is useful for modules that need to
 * share symbols with other modules.
 * @param context optional server-wide factory context. When provided and the module fails to load,
 * the shared ``dynamic_modules.module_load_error`` counter (tagged with ``config_name``) is
 * incremented, so every dynamic-module extension that loads by name reports load failures
 * consistently without repeating the bookkeeping at each call site. Pass the server context
 * (``ServerFactoryContext``), NOT a listener context — see incrementLoadFailure(). It also starts
 * the dynamic_modules.memory statistics, see MemoryStatsReporter::startIfNeeded().
 * @param stat_name the configured name of the extension instance using the module (e.g.
 * ``filter_name``, ``transport_socket_name``); used as the ``config_name`` tag. Falls back to
 * ``default`` if empty. Only used when ``context`` is provided.
 */
absl::StatusOr<DynamicModulePtr>
newDynamicModuleByName(const absl::string_view module_name, const bool do_not_close,
                       const bool load_globally = false,
                       OptRef<Server::Configuration::ServerFactoryContext> context = {},
                       absl::string_view stat_name = {});

/**
 * Creates a new DynamicModule backed by symbols already present in the process binary (i.e.,
 * statically linked). No shared object file is loaded. Instead, symbols are resolved via
 * dlsym(RTLD_DEFAULT, ...) with the module name used as a prefix:
 * "<module_name>_<symbol_name>".
 * @param module_name the module name used to build the symbol prefix.
 */
absl::StatusOr<DynamicModulePtr> newStaticModule(const absl::string_view module_name);

/**
 * Creates a new DynamicModule from the given module bytes. The module is expected to be in ELF
 * format and the bytes should be exactly the same as the content of the shared object file. The
 * bytes are written to a temporary file and loaded via dlopen.
 * @param module_bytes the content of the shared object file.
 * @param sha256 the sha256 hash of the module bytes, used for temp file naming. The caller is
 * responsible for verifying the hash before calling this function.
 * @param do_not_close if true, the dlopen will be called with RTLD_NODELETE, so the loaded object
 * will not be destroyed. This is useful when an object has some global state that should not be
 * terminated.
 * @param load_globally if true, the dlopen will be called with RTLD_GLOBAL, so the loaded object
 * can share symbols with other dynamically loaded modules. This is useful for modules that need to
 * share symbols with other modules.
 * @param name the configured name of the module, which the registry of loaded modules records.
 * Defaults to moduleNameFromPath() of the temporary file, which holds the SHA-256.
 */
absl::StatusOr<DynamicModulePtr> newDynamicModuleFromBytes(const absl::string_view module_bytes,
                                                           const absl::string_view sha256,
                                                           const bool do_not_close,
                                                           const bool load_globally = false,
                                                           absl::string_view name = {});

/**
 * Writes module bytes to disk at the canonical cache path for the given SHA256.
 * Uses a staging file with atomic rename for crash safety.
 * The caller is responsible for verifying the hash before calling this function.
 * @param module_bytes the content of the shared object file.
 * @param sha256 the hex-encoded SHA256 hash of the module bytes.
 */
absl::Status writeDynamicModuleBytesToDisk(absl::string_view module_bytes,
                                           absl::string_view sha256);

/**
 * Returns the canonical temporary file path for a remote module identified by its SHA256 hash.
 * This is the path where newDynamicModuleFromBytes writes the module and where the cache looks
 * it up.
 * @param sha256 the hex-encoded SHA256 hash of the module bytes.
 */
std::filesystem::path moduleTempPath(absl::string_view sha256);

/**
 * Verifies that the file at ``path`` has SHA256 digest equal to ``expected_sha256_hex``.
 *
 * This is used to defend the cache-hit fast path in remote-module loading: ``moduleTempPath``
 * is a deterministic location under ``/tmp`` derived from the expected hash. Without this
 * check, an attacker who can write to ``/tmp`` (a co-tenant container or shared host) can
 * pre-populate the path with a malicious shared object that Envoy will then dlopen, yielding
 * attacker-controlled code execution.
 *
 * @param path absolute path to the file to verify.
 * @param expected_sha256_hex the hex-encoded expected SHA256 digest (64 chars). The
 *        comparison is case-insensitive.
 * @return OkStatus when the on-disk SHA256 matches; FailedPreconditionError on mismatch;
 *         InternalError on any I/O failure.
 */
absl::Status verifyFileSha256(const std::filesystem::path& path,
                              absl::string_view expected_sha256_hex);

/**
 * Holds the state required to keep an in-flight asynchronous remote module fetch alive. This is
 * returned (inside DynamicModuleLoadResult) when newDynamicModuleByConfig() needs to fetch the
 * module from a remote source. The caller must keep this object alive until the fetch completes.
 */
struct AsyncLoadingState {
  // Keeps the remote data provider alive for the duration of the fetch (including retries).
  RemoteAsyncDataProviderPtr remote_provider;
  // Invoked on the main thread with the loaded module once the remote fetch succeeds. This is the
  // on_loaded callback that was passed to newDynamicModuleByConfig().
  std::function<void(DynamicModulePtr)> on_loaded;
};
using AsyncLoadingStateSharedPtr = std::shared_ptr<AsyncLoadingState>;

/**
 * The result of newDynamicModuleByConfig(). Exactly one of the two members is populated:
 *  - loaded is set when the module was loaded synchronously (local file, by name, or remote
 *    cache hit). The caller takes ownership of the module and can use it immediately.
 *  - async is set when the module is being fetched asynchronously from a remote source. The
 *    on_loaded callback supplied to newDynamicModuleByConfig() is invoked once the fetch
 *    completes; the caller must keep async alive until then.
 */
struct DynamicModuleLoadResult {
  DynamicModulePtr loaded;
  AsyncLoadingStateSharedPtr async;
};

/**
 * Loads a dynamic module described by the given configuration. This consolidates all the module
 * sourcing strategies (local file, statically linked by name, and remote HTTP source with on-disk
 * caching and optional asynchronous fetch) behind a single entry point.
 *
 * The local-file and by-name paths are fully synchronous and require neither a factory context nor
 * an init manager, so extension points that have no access to a factory context (such as the
 * upstream HTTP conn-pool factory) can call this with only the config. The remote HTTP source path
 * requires a context, and the asynchronous fetch additionally requires an init manager and an
 * on_loaded callback; if any of those is missing, a remote source is rejected with an error.
 *
 * @param config the dynamic module configuration describing where to source the module from.
 * @param stat_name the configured name of the extension instance using the module (e.g.
 * ``filter_name``, ``transport_socket_name``, ``lb_policy_name``). Falls back to ``default`` if
 * empty.
 * @param context the server factory context, used to access the singleton, cluster, dispatcher and
 * random generator needed for remote fetches and background caching, to count load failures and to
 * start the dynamic_modules.memory statistics. May be absent; in that case a remote source is
 * rejected with an error while local-file and by-name sources still load.
 * @param init_manager the init manager used to register the asynchronous remote fetch target. May
 * be absent; in that case a remote source that is not already cached is rejected with an error.
 * @param on_loaded invoked on the main thread with the loaded module once an asynchronous remote
 * fetch completes successfully. Only used for the asynchronous remote path; ignored for the
 * synchronous paths (where the module is returned directly via DynamicModuleLoadResult::loaded).
 * May be empty if the caller does not support asynchronous loading.
 * @return the load result on success, or an error status if the configuration is invalid or the
 * module failed to load.
 */
absl::StatusOr<DynamicModuleLoadResult>
newDynamicModuleByConfig(const ProtoDynamicModuleConfig& config, absl::string_view stat_name,
                         OptRef<Server::Configuration::ServerFactoryContext> context = {},
                         OptRef<Init::Manager> init_manager = {},
                         std::function<void(DynamicModulePtr)> on_loaded = nullptr);

// The largest memory limit that a configuration can request, which ``memory_limit_bytes`` also
// bounds.
constexpr uint64_t MaxMemoryLimitBytes = uint64_t{1} << 62;

/**
 * Applies the ``memory_limit_bytes`` of the configuration to a module that it loaded, if it sets
 * one, and increments ``dynamic_modules.memory_limit_error`` when the module does not accept it.
 * newDynamicModuleByConfig() calls it before it returns a module. An extension that loads a module
 * from a DynamicModuleConfig in another way calls it before it uses the module.
 * @param config the configuration that loaded the module.
 * @param module the loaded module.
 * @param context the factory context whose scope the error counter is created on. May be absent.
 * @param stat_name the configured name of the extension instance using the module.
 * @param load_failure_stat the leaf that counts a module whose program init did not succeed, which
 * is a load failure rather than a refused limit, or empty to count nothing for it.
 * @return an error if the configuration sets a limit that the module does not accept.
 */
absl::Status applyConfiguredMemoryLimit(const ProtoDynamicModuleConfig& config,
                                        DynamicModule& module,
                                        OptRef<Server::Configuration::CommonFactoryContext> context,
                                        absl::string_view stat_name,
                                        absl::string_view load_failure_stat = ModuleLoadErrorStat);

/**
 * @return a copy of the configuration without ``memory_limit_bytes``. An extension that loads its
 * module through newDynamicModuleByConfig() without a server factory context loads this copy, and
 * then applies the limit of the original with applyConfiguredMemoryLimit() on a context of its own,
 * so that a refused limit counts as ``dynamic_modules.memory_limit_error`` rather than as the load
 * failure that the extension counts itself.
 * @param config the configuration of the extension.
 */
ProtoDynamicModuleConfig configWithoutMemoryLimit(const ProtoDynamicModuleConfig& config);

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
