#pragma once

#include <string>

#include "envoy/extensions/http/ext_authz/cache/local/v3/local_cache.pb.h"

#include "source/extensions/filters/http/ext_authz/auth_cache.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace ExtAuthz {
namespace LocalCache {

class LocalAuthCacheFactory : public HttpFilters::ExtAuthz::AuthCacheFactory {
public:
  // HttpFilters::ExtAuthz::AuthCacheFactory
  absl::StatusOr<HttpFilters::ExtAuthz::AuthCacheSharedPtr>
  createAuthCache(const Protobuf::Message& config, const std::string& stats_prefix,
                  Stats::Scope& scope,
                  Server::Configuration::ServerFactoryContext& context) override;

  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<envoy::extensions::http::ext_authz::cache::local::v3::LocalCache>();
  }

  std::string name() const override { return "envoy.http.ext_authz.cache.local"; }
};

} // namespace LocalCache
} // namespace ExtAuthz
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
