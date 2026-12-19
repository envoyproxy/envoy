#include "source/common/router/matcher_visitor.h"

#include "envoy/extensions/matching/common_inputs/network/v3/network_inputs.pb.h"
#include "envoy/extensions/matching/common_inputs/network/v3/network_inputs.pb.validate.h"
#include "envoy/extensions/matching/http/dynamic_modules/v3/dynamic_modules.pb.h"

namespace Envoy {
namespace Router {

absl::Status RouteActionValidationVisitor::performDataInputValidation(
    const Matcher::DataInputFactory<Http::HttpMatchingData>& data_input,
    absl::string_view type_url) {
  if (data_input.availableAt() <= Matcher::DataInputStage::RequestHeaders) {
    return absl::OkStatus();
  }

  // Inputs with no fixed stage that the route table accepts.
  static const std::string filter_state_input_name = TypeUtil::descriptorFullNameToTypeUrl(
      createReflectableMessage(envoy::extensions::matching::common_inputs::network::v3::
                                   FilterStateInput::default_instance())
          ->GetDescriptor()
          ->full_name());
  static const std::string dynamic_module_input_name = TypeUtil::descriptorFullNameToTypeUrl(
      createReflectableMessage(envoy::extensions::matching::http::dynamic_modules::v3::
                                   HttpDynamicModuleMatchInput::default_instance())
          ->GetDescriptor()
          ->full_name());
  static const std::string dynamic_module_data_input_name = TypeUtil::descriptorFullNameToTypeUrl(
      createReflectableMessage(envoy::extensions::matching::http::dynamic_modules::v3::
                                   DynamicModuleDataInput::default_instance())
          ->GetDescriptor()
          ->full_name());
  if (type_url == filter_state_input_name || type_url == dynamic_module_input_name ||
      type_url == dynamic_module_data_input_name) {
    return absl::OkStatus();
  }

  return absl::InvalidArgumentError(fmt::format(
      "Route table can only match on data available by the request headers, saw {}", type_url));
}

} // namespace Router
} // namespace Envoy
