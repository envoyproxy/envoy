#pragma once

#include "envoy/ratelimit/ratelimit.h"
#include "envoy/registry/registry.h"

namespace Envoy {
namespace Extensions {
namespace RateLimitResponseConsumers {
namespace AiRoutes {

/**
 * Config registration for the AI routes rate limit response consumer.
 * @see ResponseConsumerFactory.
 */
class AiRoutesConsumerFactory : public RateLimit::ResponseConsumerFactory {
public:
  std::string name() const override;
  ProtobufTypes::MessagePtr createEmptyConfigProto() override;
  absl::StatusOr<RateLimit::ResponseConsumerPtr>
  createResponseConsumerFromProto(const Protobuf::Message& message,
                                  Server::Configuration::CommonFactoryContext& context) override;
};

} // namespace AiRoutes
} // namespace RateLimitResponseConsumers
} // namespace Extensions
} // namespace Envoy
