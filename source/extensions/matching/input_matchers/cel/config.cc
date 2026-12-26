#include "source/extensions/matching/input_matchers/cel/config.h"

#include "envoy/registry/registry.h"

#include "source/common/protobuf/utility.h"
#include "source/extensions/filters/common/expr/evaluator.h"
#include "source/extensions/matching/input_matchers/cel_matcher/matcher.h"

#include "xds/type/v3/cel.pb.h"

namespace Envoy {
namespace Extensions {
namespace Matching {
namespace InputMatchers {
namespace Cel {

::Envoy::Matcher::InputMatcherFactoryCb CelInputMatcherFactory::createInputMatcherFactoryCb(
    const Protobuf::Message& config, Server::Configuration::ServerFactoryContext& context) {
  const auto& cel_matcher_config = Envoy::Protobuf::DynamicCastMessage<
      envoy::extensions::matching::input_matchers::cel::v3::CelMatcher>(config);
  auto expr =
      std::make_shared<const ::xds::type::v3::CelExpression>(cel_matcher_config.expr_match());
  // Builders are cached per configuration, so matchers with the same options share one.
  auto builder = cel_matcher_config.has_cel_config()
                     ? Filters::Common::Expr::getBuilder(context, cel_matcher_config.cel_config())
                     : Filters::Common::Expr::getBuilder(context);

  return [expr = std::move(expr), builder = std::move(builder)] {
    return std::make_unique<CelMatcher::CelInputMatcher>(*expr, builder);
  };
}

REGISTER_FACTORY(CelInputMatcherFactory, ::Envoy::Matcher::InputMatcherFactory);

} // namespace Cel
} // namespace InputMatchers
} // namespace Matching
} // namespace Extensions
} // namespace Envoy
