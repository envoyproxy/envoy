#pragma once

#include <string>

#include "absl/strings/string_view.h"

namespace Envoy {
namespace Tracing {

/**
 * A tracing tag name and its OpenTelemetry semantic convention name.
 */
class Tag {
public:
  /**
   * @param name the legacy Envoy name of the tag.
   * @param sem_conv_name the semantic convention name, or empty if the tag has none.
   */
  explicit Tag(absl::string_view name, absl::string_view sem_conv_name = "")
      : name_(name), sem_conv_name_(sem_conv_name.empty() ? name : sem_conv_name) {}

  absl::string_view name() const { return name_; }

  /**
   * @return the semantic convention name, or name() if the tag has none.
   */
  absl::string_view semConvName() const { return sem_conv_name_; }

  operator absl::string_view() const { return name_; }

  bool operator==(const Tag& other) const {
    return name_ == other.name_ && sem_conv_name_ == other.sem_conv_name_;
  }

private:
  const std::string name_;
  const std::string sem_conv_name_;
};

} // namespace Tracing
} // namespace Envoy
