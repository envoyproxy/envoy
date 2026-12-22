#pragma once

#include <string>

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Tracing {

/**
 * The desired value type for a typed span tag. Tracers that support typed span
 * attributes (e.g. OpenTelemetry) may emit the tag as a native attribute of this
 * type; tracers without such support keep treating the value as a string.
 */
enum class TagValueType { String, Int, Double, Bool };

/**
 * A tracing tag name and its OpenTelemetry semantic convention name.
 */
class Tag {
public:
  /**
   * @param name the legacy Envoy name of the tag.
   * @param sem_conv_name the semantic convention name, or empty if the tag has none.
   * @param sem_conv_type the value type of the semantic convention attribute.
   */
  explicit Tag(absl::string_view name, absl::string_view sem_conv_name = "",
               TagValueType sem_conv_type = TagValueType::String)
      : name_(name), sem_conv_name_(sem_conv_name.empty() ? name : sem_conv_name),
        sem_conv_type_(sem_conv_type) {}

  absl::string_view name() const { return name_; }

  /**
   * @return the semantic convention name, or name() if the tag has none.
   */
  absl::string_view semConvName() const { return sem_conv_name_; }

  TagValueType semConvType() const { return sem_conv_type_; }

  operator absl::string_view() const { return name_; }

  bool operator==(const Tag& other) const {
    return name_ == other.name_ && sem_conv_name_ == other.sem_conv_name_;
  }

private:
  const std::string name_;
  const std::string sem_conv_name_;
  const TagValueType sem_conv_type_;
};

} // namespace Tracing
} // namespace Envoy
