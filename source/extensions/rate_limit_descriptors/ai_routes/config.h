#pragma once

#include "envoy/ratelimit/ratelimit.h"
#include "envoy/registry/registry.h"

namespace Envoy {
namespace Extensions {
namespace RateLimitDescriptors {
namespace AiRoutes {

/**
 * Config registration for the AI routes rate limit descriptor producer.
 * @see DescriptorProducerFactory.
 */
class AiRoutesDescriptorFactory : public RateLimit::DescriptorProducerFactory {
public:
  std::string name() const override;
  ProtobufTypes::MessagePtr createEmptyConfigProto() override;
  absl::StatusOr<RateLimit::DescriptorProducerPtr>
  createDescriptorProducerFromProto(const Protobuf::Message& message,
                                    Server::Configuration::CommonFactoryContext& context) override;
};

} // namespace AiRoutes
} // namespace RateLimitDescriptors
} // namespace Extensions
} // namespace Envoy
