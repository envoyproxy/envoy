#pragma once

#include <cstddef>
#include <string>

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

// The most bytes of a module's rejection message that Envoy keeps. Several rejected configurations
// can share one xDS rejection message, which Envoy caps at 4096 bytes, so one module's message must
// leave room for the others.
constexpr size_t MaxConfigNewRejectionMessageLength = 512;

/**
 * Collects the rejection message a module sets, through
 * envoy_dynamic_module_callback_http_filter_config_new_set_rejection_message, for a configuration
 * it refuses.
 *
 * Envoy creates one on the stack around a call to a config_new event hook. While it exists, it is
 * the active scope of the thread that created it, and the callback records the message into it. On
 * destruction it makes the scope that was active before it the active one again, so scopes nest,
 * and a scope never outlives the hook call it was created for.
 */
class ConfigNewRejectionScope {
public:
  ConfigNewRejectionScope();
  ~ConfigNewRejectionScope();

  ConfigNewRejectionScope(const ConfigNewRejectionScope&) = delete;
  ConfigNewRejectionScope& operator=(const ConfigNewRejectionScope&) = delete;

  /**
   * Records message in the scope that is active on the calling thread, replacing any message
   * recorded before. The message is cleaned with cleanConfigNewRejectionMessage().
   * @param message the module's message. It is copied, so it only needs to be valid during the
   * call.
   * @return false, recording nothing, if no scope is active on the calling thread.
   */
  static bool setMessage(absl::string_view message);

  /**
   * @param error the error Envoy reports for the rejected configuration.
   * @return error unchanged if no message, or an empty one, was recorded, otherwise
   * "<error>: <message>".
   */
  std::string appendMessage(absl::string_view error) const;

private:
  ConfigNewRejectionScope* const previous_;
  std::string message_;
};

/**
 * Cleans a module's message before Envoy puts it in a log line and an xDS rejection message.
 * MessageUtil's UTF-8 sanitizer replaces each byte that is not part of a valid UTF-8 sequence with
 * '!' and cuts the message to at most MaxConfigNewRejectionMessageLength bytes at a character
 * boundary. Each ASCII control character, NUL, CR and LF included, then becomes a space, so the
 * message stays on one log line. Other characters, such as C1 controls and bidirectional overrides,
 * are kept.
 */
std::string cleanConfigNewRejectionMessage(absl::string_view message);

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
