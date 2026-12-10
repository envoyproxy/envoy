#include "source/extensions/dynamic_modules/config_new_rejection.h"

#include <algorithm>

#include "source/common/protobuf/utility.h"

#include "absl/strings/str_cat.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {

namespace {

thread_local ConfigNewRejectionScope* active_scope = nullptr;

} // namespace

ConfigNewRejectionScope::ConfigNewRejectionScope() : previous_(active_scope) {
  active_scope = this;
}

ConfigNewRejectionScope::~ConfigNewRejectionScope() { active_scope = previous_; }

bool ConfigNewRejectionScope::setMessage(absl::string_view message) {
  if (active_scope == nullptr) {
    return false;
  }
  active_scope->message_ = cleanConfigNewRejectionMessage(message);
  return true;
}

std::string ConfigNewRejectionScope::appendMessage(absl::string_view error) const {
  if (message_.empty()) {
    return std::string(error);
  }
  return absl::StrCat(error, ": ", message_);
}

std::string cleanConfigNewRejectionMessage(absl::string_view message) {
  std::string result(message);
  MessageUtil::sanitizeAndTruncateUtf8String(result, MaxConfigNewRejectionMessageLength);
  std::replace_if(
      result.begin(), result.end(),
      [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; }, ' ');
  return result;
}

} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
