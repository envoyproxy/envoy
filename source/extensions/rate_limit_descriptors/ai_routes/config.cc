#include "source/extensions/rate_limit_descriptors/ai_routes/config.h"

#include "envoy/extensions/rate_limit_descriptors/ai_routes/v3/ai_routes.pb.h"
#include "envoy/extensions/rate_limit_descriptors/ai_routes/v3/ai_routes.pb.validate.h"

#include "source/common/protobuf/utility.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter_state.h"

#include "absl/container/flat_hash_set.h"
#include "absl/strings/string_view.h"

namespace Envoy {
namespace Extensions {
namespace RateLimitDescriptors {
namespace AiRoutes {

namespace {

constexpr absl::string_view DefaultTargetKey{"ai_target"};

namespace FilterStateKeys = HttpFilters::AiProtocolManager::FilterStateKeys;
using HttpFilters::AiProtocolManager::LlmRoute;
using HttpFilters::AiProtocolManager::LlmRoutesFilterStateObject;

/**
 * Descriptor producer that fans out one descriptor tuple per candidate AI target
 * in the ``envoy.ai.routes`` filter state object.
 */
class AiRoutesDescriptor : public RateLimit::DescriptorProducer {
public:
  explicit AiRoutesDescriptor(
      const envoy::extensions::rate_limit_descriptors::ai_routes::v3::AiRoutesDescriptor& config)
      : target_key_(config.target_key().empty() ? std::string(DefaultTargetKey)
                                                : config.target_key()) {}

  // RateLimit::DescriptorProducer
  bool populateDescriptor(RateLimit::DescriptorEntry&, const std::string&,
                          const Http::RequestHeaderMap&,
                          const StreamInfo::StreamInfo&) const override {
    // Callers invoke populateDescriptors() to receive all candidate target tuples.
    return false;
  }

  bool populateDescriptors(std::vector<RateLimit::DescriptorEntries>& entry_tuples,
                           const std::string&, const Http::RequestHeaderMap&,
                           const StreamInfo::StreamInfo& info) const override {
    const auto* routes = info.filterState().getDataReadOnly<LlmRoutesFilterStateObject>(
        FilterStateKeys::ResolvedRoutes);
    if (routes == nullptr || routes->routes().empty()) {
      return false;
    }

    absl::flat_hash_set<absl::string_view> seen;
    seen.reserve(routes->routes().size());
    entry_tuples.reserve(entry_tuples.size() + routes->routes().size());

    bool added = false;
    for (const LlmRoute& route : routes->routes()) {
      if (route.target_name.empty() || !seen.insert(route.target_name).second) {
        continue;
      }
      entry_tuples.push_back(RateLimit::DescriptorEntries{{target_key_, route.target_name}});
      added = true;
    }
    return added;
  }

private:
  const std::string target_key_;
};

} // namespace

std::string AiRoutesDescriptorFactory::name() const {
  return "envoy.rate_limit_descriptors.ai_routes";
}

ProtobufTypes::MessagePtr AiRoutesDescriptorFactory::createEmptyConfigProto() {
  return std::make_unique<
      envoy::extensions::rate_limit_descriptors::ai_routes::v3::AiRoutesDescriptor>();
}

absl::StatusOr<RateLimit::DescriptorProducerPtr>
AiRoutesDescriptorFactory::createDescriptorProducerFromProto(
    const Protobuf::Message& message, Server::Configuration::CommonFactoryContext& context) {
  const auto& config = MessageUtil::downcastAndValidate<
      const envoy::extensions::rate_limit_descriptors::ai_routes::v3::AiRoutesDescriptor&>(
      message, context.messageValidationVisitor());
  return std::make_unique<AiRoutesDescriptor>(config);
}

REGISTER_FACTORY(AiRoutesDescriptorFactory, RateLimit::DescriptorProducerFactory);

} // namespace AiRoutes
} // namespace RateLimitDescriptors
} // namespace Extensions
} // namespace Envoy
