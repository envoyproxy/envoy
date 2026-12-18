#include "source/extensions/filters/http/ai_protocol_manager/json_readers.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include "nlohmann/json.hpp"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace AiProtocolManager {

std::optional<uint64_t> readCountValue(const nlohmann::json& value, bool& malformed,
                                       uint64_t max_value) {
  const uint64_t bound = std::min(max_value, MaxSafeCount);
  // JsonWithExtBufParser stores any literal that fits int64 as a *signed*
  // integer (is_number_unsigned() is true only above INT64_MAX), so probe the
  // signed representation first.
  if (value.is_number_integer()) {
    if (value.is_number_unsigned()) {
      const uint64_t count = value.get<uint64_t>();
      if (count > bound) {
        malformed = true;
        return std::nullopt;
      }
      return count;
    }
    const int64_t count = value.get<int64_t>();
    if (count < 0 || static_cast<uint64_t>(count) > bound) {
      malformed = true;
      return std::nullopt;
    }
    return static_cast<uint64_t>(count);
  }
  if (value.is_number_float()) {
    const double as_double = value.get<double>();
    // Range-check before the float-to-integer cast: converting an
    // out-of-range double to uint64_t is undefined behavior.
    if (!std::isfinite(as_double) || as_double < 0 || as_double > static_cast<double>(bound) ||
        std::trunc(as_double) != as_double) {
      malformed = true;
      return std::nullopt;
    }
    return static_cast<uint64_t>(as_double);
  }
  malformed = true; // Present with a non-numeric value (string, bool, null, container).
  return std::nullopt;
}

std::optional<uint64_t> readCount(const nlohmann::json& json, absl::string_view key,
                                  bool& malformed, NullPolicy null_policy) {
  const auto it = json.find(key);
  if (it == json.end()) {
    return std::nullopt;
  }
  const nlohmann::json& value = *it;
  if (value.is_null() && null_policy == NullPolicy::AllowNullAsAbsent) {
    return std::nullopt;
  }
  return readCountValue(value, malformed);
}

std::optional<std::string> readString(const nlohmann::json& json, absl::string_view key) {
  bool ignored = false;
  return readString(json, key, ignored);
}

std::optional<std::string> readString(const nlohmann::json& json, absl::string_view key,
                                      bool& malformed) {
  const auto it = json.find(key);
  if (it == json.end() || it->is_null()) {
    return std::nullopt;
  }
  // An offloaded string rides the DOM as a binary node, so it lands here too.
  if (!it->is_string()) {
    malformed = true;
    return std::nullopt;
  }
  const auto& value = it->get_ref<const std::string&>();
  if (value.size() > MaxStringValueSize) {
    malformed = true;
    return std::nullopt;
  }
  return value.empty() ? std::nullopt : std::optional<std::string>(value);
}

std::optional<bool> readBool(const nlohmann::json& json, absl::string_view key, bool& malformed) {
  const auto it = json.find(key);
  if (it == json.end() || it->is_null()) {
    return std::nullopt;
  }
  if (!it->is_boolean()) {
    malformed = true;
    return std::nullopt;
  }
  return it->get<bool>();
}

std::optional<uint32_t> readArrayLength(const nlohmann::json& json, absl::string_view key,
                                        bool& malformed) {
  const auto it = json.find(key);
  if (it == json.end() || it->is_null()) {
    return std::nullopt;
  }
  if (!it->is_array() || it->size() > std::numeric_limits<uint32_t>::max()) {
    malformed = true;
    return std::nullopt;
  }
  return static_cast<uint32_t>(it->size());
}

const nlohmann::json* readObject(const nlohmann::json& json, absl::string_view key, bool& malformed,
                                 NullPolicy null_policy) {
  const auto it = json.find(key);
  if (it == json.end()) {
    return nullptr;
  }
  if (it->is_object()) {
    return &*it;
  }
  if (!it->is_null() || null_policy == NullPolicy::NullIsMalformed) {
    malformed = true;
  }
  return nullptr;
}

std::optional<uint64_t> addCounts(std::optional<uint64_t> base,
                                  const std::optional<uint64_t>& extra, bool& overflow) {
  if (!extra.has_value()) {
    return base;
  }
  // Both operands are bounded by MaxSafeCount at read time, so the sum cannot
  // wrap.
  const uint64_t sum = base.value_or(0) + extra.value();
  if (sum > MaxSafeCount) {
    overflow = true;
    return std::nullopt;
  }
  return sum;
}

} // namespace AiProtocolManager
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
