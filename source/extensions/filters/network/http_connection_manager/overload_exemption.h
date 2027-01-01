#pragma once

#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/http/filter.h"
#include "envoy/http/header_map.h"
#include "envoy/matcher/matcher.h"
#include "envoy/registry/registry.h"
#include "envoy/server/factory_context.h"
#include "envoy/stream_info/stream_info.h"

#include "source/common/matcher/matcher.h"

#include "absl/status/statusor.h"
#include "xds/type/matcher/v3/matcher.pb.h"

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace HttpConnectionManager {

class BypassOverloadAction
    : public Matcher::ActionBase<envoy::extensions::filters::network::http_connection_manager::v3::
                                     HttpConnectionManager::BypassOverload> {};

struct BypassOverloadActionFactoryContext {};

class BypassOverloadActionFactory
    : public Matcher::ActionFactory<BypassOverloadActionFactoryContext> {
public:
  std::string name() const override { return "bypass_overload"; }

  Matcher::ActionConstSharedPtr createAction(const Protobuf::Message&,
                                             BypassOverloadActionFactoryContext&,
                                             ProtobufMessage::ValidationVisitor&) override {
    return std::make_shared<BypassOverloadAction>();
  }

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<envoy::extensions::filters::network::http_connection_manager::v3::
                                HttpConnectionManager::BypassOverload>();
  }

  std::string category() const override { return "envoy.http.overload_exemption"; }
};

DECLARE_FACTORY(BypassOverloadActionFactory);

/**
 * Creates the overload exemption matcher, rejecting HTTP inputs other than the direct source IP
 * and request headers.
 */
absl::StatusOr<Matcher::MatchTreePtr<Http::HttpMatchingData>>
createOverloadExemptionMatcher(const xds::type::matcher::v3::Matcher& matcher_config,
                               Server::Configuration::ServerFactoryContext& factory_context);

/**
 * @return whether the matcher results in a BypassOverload action for the request.
 */
bool matchesOverloadExemption(Matcher::MatchTree<Http::HttpMatchingData>& matcher,
                              const Http::RequestHeaderMap& headers,
                              const StreamInfo::StreamInfo& stream_info);

} // namespace HttpConnectionManager
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
