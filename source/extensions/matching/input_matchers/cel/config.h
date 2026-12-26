#pragma once

#include <memory>
#include <string>

#include "envoy/extensions/matching/input_matchers/cel/v3/cel.pb.h"
#include "envoy/matcher/matcher.h"
#include "envoy/server/factory_context.h"

namespace Envoy {
namespace Extensions {
namespace Matching {
namespace InputMatchers {
namespace Cel {

// Factory for ``envoy.extensions.matching.input_matchers.cel.v3.CelMatcher``. It creates the same
// matcher as ``envoy.matching.matchers.cel_matcher``, and also supports CEL runtime options.
class CelInputMatcherFactory : public ::Envoy::Matcher::InputMatcherFactory {
public:
  ::Envoy::Matcher::InputMatcherFactoryCb
  createInputMatcherFactoryCb(const Protobuf::Message& config,
                              Server::Configuration::ServerFactoryContext& context) override;

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<envoy::extensions::matching::input_matchers::cel::v3::CelMatcher>();
  }

  std::string name() const override { return "envoy.matching.matchers.cel"; }
};

} // namespace Cel
} // namespace InputMatchers
} // namespace Matching
} // namespace Extensions
} // namespace Envoy
