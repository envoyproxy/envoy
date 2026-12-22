#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace Envoy {
namespace DynamicModules {

/**
 * A borrowed runtime loader retained from configuration creation for live reads on the owning
 * server's main or worker threads. Do not use it from module-created threads or after shutdown.
 * Values follow RTDS/admin updates when Envoy delivers a new snapshot to the calling thread.
 */
class Runtime {
public:
  virtual ~Runtime() = default;
  virtual bool getBool(std::string_view key, bool default_value) const = 0;
  virtual uint64_t getInt(std::string_view key, uint64_t default_value) const = 0;
  virtual double getNumber(std::string_view key, double default_value) const = 0;
  // Returns an owned copy of the value's text, or std::nullopt when the key is absent.
  virtual std::optional<std::string> getString(std::string_view key) const = 0;
};

/**
 * CommonHandle exposes the host callbacks that are process-wide rather than tied to any single
 * Envoy object. It is inherited by the per-extension config handles instead of being reached
 * through a global, so that these methods are only in scope where the host can actually service
 * them, and so that a test can supply them by overriding the same handle it already fakes.
 *
 * All of the methods read from the Envoy runtime: the layered key/value configuration described by
 * the `layered_runtime` bootstrap option, including RTDS layers and values set through the admin
 * `/runtime_modify` endpoint.
 *
 * Acquire getRuntime() during configuration creation and retain the returned handle for live
 * reads on Envoy workers. The legacy getRuntimeBool/Int/Number methods use a main-thread-only
 * server context and return their defaults on workers.
 */
class CommonHandle {
public:
  virtual ~CommonHandle();

  // Acquire on the main thread after runtime initialization and retain in the module config.
  // Returns nullptr when no server context is available. Legacy getters below remain main-only.
  virtual std::shared_ptr<Runtime> getRuntime() { return nullptr; }

  /**
   * Reads a runtime value as a boolean.
   * @param key The runtime key to look up.
   * @param default_value Returned when the key does not exist or the stored value is not a boolean.
   * @return The runtime value as a boolean, or default_value.
   */
  [[deprecated("Use getRuntime() and Runtime::getBool; retained until at least Envoy 1.45.0")]]
  virtual bool getRuntimeBool(std::string_view key, bool default_value) = 0;

  /**
   * Reads a runtime value as an unsigned integer.
   *
   * Envoy stores every numeric runtime value as a double, so this conversion is lossy at both
   * ends: a value above 2^53 is rounded to the nearest representable value and a fractional value
   * is truncated toward zero, and in both cases the converted value is returned rather than
   * default_value. Only a negative value, or one beyond the range of a uint64_t, yields
   * default_value. Use getRuntimeNumber to read the value without either conversion.
   *
   * @param key The runtime key to look up.
   * @param default_value Returned when the key does not exist or the stored value is not an
   * integer.
   * @return The runtime value as an unsigned integer, or default_value.
   */
  [[deprecated("Use getRuntime() and Runtime::getInt; retained until at least Envoy 1.45.0")]]
  virtual uint64_t getRuntimeInt(std::string_view key, uint64_t default_value) = 0;

  /**
   * Reads a runtime value as a double.
   *
   * This is the lossless counterpart to getRuntimeInt: it returns the value exactly as Envoy
   * stores it, so it neither rounds nor truncates, and it reads negative values, which
   * getRuntimeInt answers with its default.
   *
   * @param key The runtime key to look up.
   * @param default_value Returned when the key does not exist or the stored value is not a number.
   * @return The runtime value as a double, or default_value.
   */
  [[deprecated("Use getRuntime() and Runtime::getNumber; retained until at least Envoy 1.45.0")]]
  virtual double getRuntimeNumber(std::string_view key, double default_value) = 0;
};

} // namespace DynamicModules
} // namespace Envoy
