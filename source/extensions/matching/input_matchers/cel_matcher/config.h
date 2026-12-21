#pragma once

#include <memory>
#include <set>
#include <string>

#include "envoy/extensions/matching/input_matchers/cel/v3/cel.pb.h"
#include "envoy/extensions/matching/input_matchers/cel/v3/cel.pb.validate.h"
#include "envoy/matcher/matcher.h"

#include "source/common/protobuf/utility.h"
#include "source/extensions/matching/input_matchers/cel_matcher/matcher.h"

#include "xds/type/matcher/v3/cel.pb.h"
#include "xds/type/v3/cel.pb.h"

namespace Envoy {
namespace Extensions {
namespace Matching {
namespace InputMatchers {
namespace CelMatcher {

using CelExpressionSharedPtr = std::shared_ptr<const ::xds::type::v3::CelExpression>;
using EnvoyCelMatcher = envoy::extensions::matching::input_matchers::cel::v3::CelMatcher;
using XdsCelMatcher = ::xds::type::matcher::v3::CelMatcher;

// Factory for the CEL input matcher. It accepts two config types:
// * ``xds.type.matcher.v3.CelMatcher``: the expression is compiled with the default CEL runtime
//   options.
// * ``envoy.extensions.matching.input_matchers.cel.v3.CelMatcher``: the expression is compiled with
//   the CEL runtime options from ``cel_config``, or with the default options if it is not set.
class CelInputMatcherFactory : public ::Envoy::Matcher::InputMatcherFactory {
public:
  InputMatcherFactoryCb
  createInputMatcherFactoryCb(const Protobuf::Message& config,
                              Server::Configuration::ServerFactoryContext& context) override {
    CelExpressionSharedPtr expr;
    // Builders are cached per configuration, so matchers with the same options share one.
    Filters::Common::Expr::BuilderInstanceSharedConstPtr builder;
    if (config.GetTypeName() == XdsCelMatcher::default_instance().GetTypeName()) {
      const auto& cel_matcher_config = Envoy::Protobuf::DynamicCastMessage<XdsCelMatcher>(config);
      expr =
          std::make_shared<const ::xds::type::v3::CelExpression>(cel_matcher_config.expr_match());
      builder = Filters::Common::Expr::getBuilder(context);
    } else {
      const auto& cel_matcher_config = Envoy::Protobuf::DynamicCastMessage<EnvoyCelMatcher>(config);
      expr =
          std::make_shared<const ::xds::type::v3::CelExpression>(cel_matcher_config.expr_match());
      builder = cel_matcher_config.has_cel_config()
                    ? Filters::Common::Expr::getBuilder(context, cel_matcher_config.cel_config())
                    : Filters::Common::Expr::getBuilder(context);
    }

    return [expr = std::move(expr), builder = std::move(builder)] {
      return std::make_unique<CelInputMatcher>(*expr, builder);
    };
  }

  ProtobufTypes::MessagePtr createEmptyConfigProtoForType(absl::string_view type) override {
    if (type == XdsCelMatcher::default_instance().GetTypeName()) {
      return std::make_unique<XdsCelMatcher>();
    }
    return createEmptyConfigProto();
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<EnvoyCelMatcher>();
  }

  std::set<std::string> configTypes() override {
    return {std::string(EnvoyCelMatcher::default_instance().GetTypeName()),
            std::string(XdsCelMatcher::default_instance().GetTypeName())};
  }

  std::string name() const override { return "envoy.matching.matchers.cel_matcher"; }
};

} // namespace CelMatcher
} // namespace InputMatchers
} // namespace Matching
} // namespace Extensions
} // namespace Envoy
