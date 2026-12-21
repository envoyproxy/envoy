#include "source/extensions/filters/network/http_connection_manager/overload_exemption.h"

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace HttpConnectionManager {

namespace {

class OverloadExemptionValidationVisitor
    : public Matcher::MatchTreeValidationVisitor<Http::HttpMatchingData> {
protected:
  absl::Status
  performDataInputValidation(const Matcher::DataInputFactory<Http::HttpMatchingData>& input,
                             absl::string_view) override {
    if (input.name() == "envoy.matching.inputs.direct_source_ip" ||
        input.name() == "envoy.matching.inputs.request_headers") {
      return absl::OkStatus();
    }
    return absl::InvalidArgumentError(fmt::format(
        "Unsupported HTTP overload exemption input: {}. Only direct_source_ip and request_headers "
        "are supported",
        input.name()));
  }
};

} // namespace

REGISTER_FACTORY(BypassOverloadActionFactory,
                 Matcher::ActionFactory<BypassOverloadActionFactoryContext>);

absl::StatusOr<Matcher::MatchTreePtr<Http::HttpMatchingData>>
createOverloadExemptionMatcher(const xds::type::matcher::v3::Matcher& matcher_config,
                               Server::Configuration::ServerFactoryContext& factory_context) {
  OverloadExemptionValidationVisitor validation_visitor;
  BypassOverloadActionFactoryContext action_factory_context;
  Matcher::MatchTreeFactory<Http::HttpMatchingData, BypassOverloadActionFactoryContext> factory(
      action_factory_context, factory_context, validation_visitor);
  auto matcher_factory = factory.create(matcher_config);
  if (!validation_visitor.errors().empty()) {
    return validation_visitor.errors()[0];
  }
  return matcher_factory();
}

bool matchesOverloadExemption(Matcher::MatchTree<Http::HttpMatchingData>& matcher,
                              const Http::RequestHeaderMap& headers,
                              const StreamInfo::StreamInfo& stream_info) {
  Http::HttpMatchingData data(stream_info);
  data.onRequestHeaders(headers);
  return Matcher::evaluateMatch<Http::HttpMatchingData>(matcher, data).isMatch();
}

} // namespace HttpConnectionManager
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
