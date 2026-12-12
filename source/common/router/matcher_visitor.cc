#include "source/common/router/matcher_visitor.h"

#include "envoy/extensions/matching/common_inputs/network/v3/network_inputs.pb.h"
#include "envoy/extensions/matching/common_inputs/network/v3/network_inputs.pb.validate.h"
#include "envoy/extensions/matching/http/dynamic_modules/v3/dynamic_modules.pb.h"
#include "envoy/type/matcher/v3/http_inputs.pb.h"
#include "envoy/type/matcher/v3/http_inputs.pb.validate.h"

#include "fmt/format.h"

namespace Envoy {
namespace Router {

absl::Status RouteActionValidationVisitor::performDataInputValidation(
    const Matcher::DataInputFactory<Http::HttpMatchingData>&, absl::string_view type_url) {
  static const std::string request_header_input_name = TypeUtil::descriptorFullNameToTypeUrl(
      createReflectableMessage(
          envoy::type::matcher::v3::HttpRequestHeaderMatchInput::default_instance())
          ->GetDescriptor()
          ->full_name());
  static const std::string request_query_param_input_name = TypeUtil::descriptorFullNameToTypeUrl(
      createReflectableMessage(
          envoy::type::matcher::v3::HttpRequestQueryParamMatchInput::default_instance())
          ->GetDescriptor()
          ->full_name());
  static const std::string request_path_input_name = TypeUtil::descriptorFullNameToTypeUrl(
      createReflectableMessage(
          envoy::type::matcher::v3::HttpRequestPathMatchInput::default_instance())
          ->GetDescriptor()
          ->full_name());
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
  if (type_url == request_header_input_name || type_url == request_query_param_input_name ||
      type_url == request_path_input_name || type_url == filter_state_input_name ||
      type_url == dynamic_module_input_name || type_url == dynamic_module_data_input_name) {
    return absl::OkStatus();
  }

  return absl::InvalidArgumentError(
      fmt::format("Route table cannot match on unsupported data input, saw {}", type_url));
}

} // namespace Router
} // namespace Envoy
