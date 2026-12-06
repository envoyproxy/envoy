#include "source/common/router/router_ratelimit.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"

#include "source/common/common/assert.h"
#include "source/common/common/empty_string.h"
#include "source/common/common/logger.h"
#include "source/common/config/metadata.h"
#include "source/common/config/utility.h"
#include "source/common/protobuf/utility.h"
#include "source/common/runtime/runtime_features.h"

#include "absl/container/flat_hash_set.h"
#include "absl/hash/hash.h"

namespace Envoy {
namespace Router {

namespace {

struct DescriptorEntriesPtrHash {
  size_t operator()(const RateLimit::DescriptorEntries* entries) const {
    return absl::HashOf(*entries);
  }
};

struct DescriptorEntriesPtrEq {
  bool operator()(const RateLimit::DescriptorEntries* lhs,
                  const RateLimit::DescriptorEntries* rhs) const {
    return *lhs == *rhs;
  }
};

void appendNonEmptyEntries(RateLimit::DescriptorEntries& dst,
                           const RateLimit::DescriptorEntries& src) {
  for (const RateLimit::DescriptorEntry& entry : src) {
    if (!entry.key_.empty()) {
      dst.push_back(entry);
    }
  }
}

void moveNonEmptyEntries(RateLimit::DescriptorEntries& dst, RateLimit::DescriptorEntries& src) {
  for (RateLimit::DescriptorEntry& entry : src) {
    if (!entry.key_.empty()) {
      dst.push_back(std::move(entry));
    }
  }
}

} // namespace

bool populateDescriptorEntries(const std::vector<RateLimit::DescriptorProducerPtr>& actions,
                               std::vector<RateLimit::DescriptorEntries>& expanded_entries,
                               const std::string& local_service_cluster,
                               const Http::RequestHeaderMap& headers,
                               const StreamInfo::StreamInfo& info) {
  expanded_entries.clear();
  expanded_entries.emplace_back();
  std::vector<RateLimit::DescriptorEntries> action_tuples;

  for (const RateLimit::DescriptorProducerPtr& action : actions) {
    action_tuples.clear();
    if (!action->populateDescriptors(action_tuples, local_service_cluster, headers, info) ||
        action_tuples.empty()) {
      expanded_entries.clear();
      return false;
    }

    if (action_tuples.size() == 1) {
      RateLimit::DescriptorEntries& tuple = action_tuples.front();
      if (!tuple.empty()) {
        if (expanded_entries.size() == 1) {
          moveNonEmptyEntries(expanded_entries.front(), tuple);
        } else {
          for (RateLimit::DescriptorEntries& entries : expanded_entries) {
            appendNonEmptyEntries(entries, tuple);
          }
        }
      }
      continue;
    }

    if (action_tuples.size() > MaxDescriptorsPerPolicy / expanded_entries.size()) {
      ENVOY_LOG_EVERY_POW_2_TO_LOGGER(
          Logger::Registry::getLog(Logger::Id::router), warn,
          "Rate limit policy descriptor fan-out exceeded maximum of {} descriptors; skipping "
          "policy",
          MaxDescriptorsPerPolicy);
      expanded_entries.clear();
      return false;
    }

    std::vector<RateLimit::DescriptorEntries> next_expanded;
    next_expanded.reserve(expanded_entries.size() * action_tuples.size());
    for (const RateLimit::DescriptorEntries& prefix : expanded_entries) {
      for (const RateLimit::DescriptorEntries& tuple : action_tuples) {
        RateLimit::DescriptorEntries combined;
        combined.reserve(prefix.size() + tuple.size());
        combined.insert(combined.end(), prefix.begin(), prefix.end());
        appendNonEmptyEntries(combined, tuple);
        next_expanded.emplace_back(std::move(combined));
      }
    }
    expanded_entries = std::move(next_expanded);
  }

  // Deduplicate resulting descriptors (preserving order) when fan-out produced multiple entries
  // so duplicate or empty-key-collapsed tuples do not charge quota multiple times.
  if (expanded_entries.size() > 1) {
    absl::flat_hash_set<const RateLimit::DescriptorEntries*, DescriptorEntriesPtrHash,
                        DescriptorEntriesPtrEq>
        seen;
    seen.reserve(expanded_entries.size());
    size_t write_idx = 0;
    for (size_t read_idx = 0; read_idx < expanded_entries.size(); ++read_idx) {
      if (!seen.contains(&expanded_entries[read_idx])) {
        if (write_idx != read_idx) {
          expanded_entries[write_idx] = std::move(expanded_entries[read_idx]);
        }
        seen.insert(&expanded_entries[write_idx]);
        ++write_idx;
      }
    }
    expanded_entries.resize(write_idx);
  }

  return true;
}

// Ratelimit::DescriptorProducer
bool MatchInputRateLimitDescriptor::populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                                                       const std::string&,
                                                       const Http::RequestHeaderMap& headers,
                                                       const StreamInfo::StreamInfo& info) const {
  Http::Matching::HttpMatchingDataImpl data(info);
  data.onRequestHeaders(headers);
  auto result = data_input_->get(data);
  auto string_data = result.stringData();
  if (!string_data) {
    return false;
  }
  if (!string_data->empty()) {
    descriptor_entry = {descriptor_key_, std::string(*string_data)};
  }
  return true;
}

bool DynamicMetadataRateLimitOverride::populateOverride(
    RateLimit::Descriptor& descriptor, const envoy::config::core::v3::Metadata* metadata) const {
  const Protobuf::Value& metadata_value =
      Envoy::Config::Metadata::metadataValue(metadata, metadata_key_);
  if (metadata_value.kind_case() != Protobuf::Value::kStructValue) {
    return false;
  }

  const auto& override_value = metadata_value.struct_value().fields();
  const auto& limit_it = override_value.find("requests_per_unit");
  const auto& unit_it = override_value.find("unit");
  if (limit_it != override_value.end() &&
      limit_it->second.kind_case() == Protobuf::Value::kNumberValue &&
      unit_it != override_value.end() &&
      unit_it->second.kind_case() == Protobuf::Value::kStringValue) {
    envoy::type::v3::RateLimitUnit unit;
    if (envoy::type::v3::RateLimitUnit_Parse(unit_it->second.string_value(), &unit)) {
      descriptor.limit_.emplace(RateLimit::RateLimitOverride{
          static_cast<uint32_t>(limit_it->second.number_value()), unit});
      return true;
    }
  }
  return false;
}

bool StaticRateLimitOverride::populateOverride(RateLimit::Descriptor& descriptor,
                                               const envoy::config::core::v3::Metadata*) const {
  descriptor.limit_.emplace(RateLimit::RateLimitOverride{requests_per_unit_, unit_});
  return true;
}

bool SourceClusterAction::populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                                             const std::string& local_service_cluster,
                                             const Http::RequestHeaderMap&,
                                             const StreamInfo::StreamInfo&) const {
  descriptor_entry = {"source_cluster", local_service_cluster};
  return true;
}

bool DestinationClusterAction::populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                                                  const std::string&, const Http::RequestHeaderMap&,
                                                  const StreamInfo::StreamInfo& info) const {
  const auto route = info.route();
  if (!route || route->routeEntry() == nullptr) {
    return false;
  }
  descriptor_entry = {"destination_cluster", route->routeEntry()->clusterName()};
  return true;
}

bool RequestHeadersAction::populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                                              const std::string&,
                                              const Http::RequestHeaderMap& headers,
                                              const StreamInfo::StreamInfo&) const {
  const auto header_value = headers.get(header_name_);

  // If header is not present in the request and if skip_if_absent is true skip this descriptor,
  // while calling rate limiting service. If skip_if_absent is false, do not call rate limiting
  // service.
  if (header_value.empty()) {
    return skip_if_absent_;
  }
  // TODO(https://github.com/envoyproxy/envoy/issues/13454): Potentially populate all header values.
  descriptor_entry = {descriptor_key_, std::string(header_value[0]->value().getStringView())};
  return true;
}

bool RemoteAddressAction::populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                                             const std::string&, const Http::RequestHeaderMap&,
                                             const StreamInfo::StreamInfo& info) const {
  const Network::Address::InstanceConstSharedPtr& remote_address =
      info.downstreamAddressProvider().remoteAddress();
  if (remote_address->type() != Network::Address::Type::Ip) {
    return false;
  }

  descriptor_entry = {"remote_address", remote_address->ip()->addressAsString()};

  return true;
}

bool MaskedRemoteAddressAction::populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                                                   const std::string&,
                                                   const Http::RequestHeaderMap&,
                                                   const StreamInfo::StreamInfo& info) const {
  const Network::Address::InstanceConstSharedPtr& remote_address =
      info.downstreamAddressProvider().remoteAddress();
  if (remote_address->type() != Network::Address::Type::Ip) {
    return false;
  }

  uint32_t mask_len = v4_prefix_mask_len_;
  if (remote_address->ip()->version() == Network::Address::IpVersion::v6) {
    mask_len = v6_prefix_mask_len_;
  }

  // TODO: increase the efficiency, avoid string transform back and forth
  // Note: we don't do validity checking for CIDR range here because we know
  // from addressAsString this is a valid address.
  Network::Address::CidrRange cidr_entry =
      *Network::Address::CidrRange::create(remote_address->ip()->addressAsString(), mask_len);
  descriptor_entry = {"masked_remote_address", cidr_entry.asString()};

  return true;
}

GenericKeyAction::GenericKeyAction(
    const envoy::config::route::v3::RateLimit::Action::GenericKey& action,
    std::unique_ptr<Formatter::FormatterImpl> formatter)
    : descriptor_value_(action.descriptor_value()),
      descriptor_key_(!action.descriptor_key().empty() ? action.descriptor_key() : "generic_key"),
      default_value_(action.default_value()), descriptor_formatter_(std::move(formatter)) {}

bool GenericKeyAction::populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                                          const std::string&, const Http::RequestHeaderMap& headers,
                                          const StreamInfo::StreamInfo& info) const {
  if (descriptor_formatter_ == nullptr) {
    descriptor_entry = {descriptor_key_, descriptor_value_};
    return true;
  }

  const std::string formatted_value = descriptor_formatter_->format({&headers}, info);
  if (!formatted_value.empty()) {
    descriptor_entry = {descriptor_key_, formatted_value};
  } else if (!default_value_.empty()) {
    descriptor_entry = {descriptor_key_, default_value_};
  } else {
    // If formatting resulted in empty string and no default_value, skip this descriptor
    return false;
  }
  return true;
}

MetaDataAction::MetaDataAction(const envoy::config::route::v3::RateLimit::Action::MetaData& action)
    : metadata_key_(action.metadata_key()), descriptor_key_(action.descriptor_key()),
      default_value_(action.default_value()), source_(action.source()),
      skip_if_absent_(action.skip_if_absent()) {}

MetaDataAction::MetaDataAction(
    const envoy::config::route::v3::RateLimit::Action::DynamicMetaData& action)
    : metadata_key_(action.metadata_key()), descriptor_key_(action.descriptor_key()),
      default_value_(action.default_value()),
      source_(envoy::config::route::v3::RateLimit::Action::MetaData::DYNAMIC),
      skip_if_absent_(false) {}

bool MetaDataAction::populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                                        const std::string&, const Http::RequestHeaderMap&,
                                        const StreamInfo::StreamInfo& info) const {
  const envoy::config::core::v3::Metadata* metadata_source;

  switch (source_) {
    PANIC_ON_PROTO_ENUM_SENTINEL_VALUES;
  case envoy::config::route::v3::RateLimit::Action::MetaData::DYNAMIC:
    metadata_source = &info.dynamicMetadata();
    break;
  case envoy::config::route::v3::RateLimit::Action::MetaData::ROUTE_ENTRY: {
    const auto route = info.route();
    metadata_source = route ? &route->metadata() : nullptr;
    break;
  }
  case envoy::config::route::v3::RateLimit::Action::MetaData::CLUSTER_ENTRY: {
    OptRef<const Upstream::ClusterInfo> cluster_info = info.upstreamClusterInfo();
    metadata_source = cluster_info.has_value() ? &cluster_info.ref().metadata() : nullptr;
    break;
  }
  case envoy::config::route::v3::RateLimit::Action::MetaData::CLUSTER_LOCALITY_ENTRY: {
    const auto upstream_info = info.upstreamInfo();
    // Upstream host is only available after upstream host selection.
    // This means that the cluster locality metadata can only be used on the
    // response path (apply_on_stream_done is set to true) or in a scenario where host selection is
    // done before the rate limit action is executed.
    if (upstream_info.has_value() && upstream_info->upstreamHost()) {
      metadata_source = upstream_info->upstreamHost()->localityMetadata().get();
    } else {
      metadata_source = nullptr;
    }
    break;
  }
  }

  const std::string metadata_string_value =
      Envoy::Config::Metadata::metadataValue(metadata_source, metadata_key_).string_value();

  if (!metadata_string_value.empty()) {
    descriptor_entry = {descriptor_key_, metadata_string_value};
    return true;
  } else if (metadata_string_value.empty() && !default_value_.empty()) {
    descriptor_entry = {descriptor_key_, default_value_};
    return true;
  }

  // If the metadata key is not present and no default value is set, skip this
  // descriptor if skip_if_absent is true. If skip_if_absent is false, do not
  // call rate limiting service.
  return skip_if_absent_;
}

QueryParametersAction::QueryParametersAction(
    const envoy::config::route::v3::RateLimit::Action::QueryParameters& action)
    : query_param_name_(action.query_parameter_name()),
      descriptor_key_(!action.descriptor_key().empty() ? action.descriptor_key() : "query_param"),
      skip_if_absent_(action.skip_if_absent()) {}

bool QueryParametersAction::populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                                               const std::string&,
                                               const Http::RequestHeaderMap& headers,
                                               const StreamInfo::StreamInfo&) const {
  Http::Utility::QueryParamsMulti query_parameters =
      Http::Utility::QueryParamsMulti::parseAndDecodeQueryString(headers.getPathValue());

  const std::optional<std::string> query_param_value =
      query_parameters.getFirstValue(query_param_name_);

  // If query parameter is not present and ``skip_if_absent`` is ``true``, skip this descriptor.
  // If ``skip_if_absent`` is ``false``, do not call rate limiting service.
  if (!query_param_value.has_value()) {
    return skip_if_absent_;
  }

  descriptor_entry = {descriptor_key_, query_param_value.value()};
  return true;
}

HeaderValueMatchAction::HeaderValueMatchAction(
    const envoy::config::route::v3::RateLimit::Action::HeaderValueMatch& action,
    Server::Configuration::CommonFactoryContext& context,
    std::unique_ptr<Formatter::FormatterImpl> formatter)
    : descriptor_value_(action.descriptor_value()),
      descriptor_key_(!action.descriptor_key().empty() ? action.descriptor_key() : "header_match"),
      default_value_(action.default_value()),
      expect_match_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(action, expect_match, true)),
      action_headers_(Http::HeaderUtility::buildHeaderDataVector(action.headers(), context)),
      descriptor_formatter_(std::move(formatter)) {}

bool HeaderValueMatchAction::populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                                                const std::string&,
                                                const Http::RequestHeaderMap& headers,
                                                const StreamInfo::StreamInfo& info) const {
  if (expect_match_ != Http::HeaderUtility::matchHeaders(headers, action_headers_)) {
    return false;
  }

  if (descriptor_formatter_ == nullptr) {
    descriptor_entry = {descriptor_key_, descriptor_value_};
    return true;
  }

  const std::string formatted_value = descriptor_formatter_->format({&headers}, info);
  if (!formatted_value.empty()) {
    descriptor_entry = {descriptor_key_, formatted_value};
  } else if (!default_value_.empty()) {
    descriptor_entry = {descriptor_key_, default_value_};
  } else {
    // If formatting resulted in empty string and no default_value, skip this descriptor
    return false;
  }
  return true;
}

QueryParameterValueMatchAction::QueryParameterValueMatchAction(
    const envoy::config::route::v3::RateLimit::Action::QueryParameterValueMatch& action,
    Server::Configuration::CommonFactoryContext& context,
    std::unique_ptr<Formatter::FormatterImpl> formatter)
    : descriptor_value_(action.descriptor_value()),
      descriptor_key_(!action.descriptor_key().empty() ? action.descriptor_key() : "query_match"),
      default_value_(action.default_value()),
      expect_match_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(action, expect_match, true)),
      action_query_parameters_(
          buildQueryParameterMatcherVector(action.query_parameters(), context)),
      descriptor_formatter_(std::move(formatter)) {}

bool QueryParameterValueMatchAction::populateDescriptor(
    RateLimit::DescriptorEntry& descriptor_entry, const std::string&,
    const Http::RequestHeaderMap& headers, const StreamInfo::StreamInfo& info) const {
  Http::Utility::QueryParamsMulti query_parameters =
      Http::Utility::QueryParamsMulti::parseAndDecodeQueryString(headers.getPathValue());
  if (expect_match_ !=
      ConfigUtility::matchQueryParams(query_parameters, action_query_parameters_)) {
    return false;
  }

  if (descriptor_formatter_ == nullptr) {
    descriptor_entry = {descriptor_key_, descriptor_value_};
    return true;
  }

  const std::string formatted_value = descriptor_formatter_->format({&headers}, info);
  if (!formatted_value.empty()) {
    descriptor_entry = {descriptor_key_, formatted_value};
  } else if (!default_value_.empty()) {
    descriptor_entry = {descriptor_key_, default_value_};
  } else {
    // If formatting resulted in empty string and no default_value, skip this descriptor
    return false;
  }
  return true;
}

std::vector<ConfigUtility::QueryParameterMatcherPtr>
QueryParameterValueMatchAction::buildQueryParameterMatcherVector(
    const Protobuf::RepeatedPtrField<envoy::config::route::v3::QueryParameterMatcher>&
        query_parameters,
    Server::Configuration::CommonFactoryContext& context) {
  std::vector<ConfigUtility::QueryParameterMatcherPtr> ret;
  ret.reserve(query_parameters.size());
  for (const auto& query_parameter : query_parameters) {
    ret.emplace_back(
        std::make_unique<ConfigUtility::QueryParameterMatcher>(query_parameter, context));
  }
  return ret;
}

RemoteAddressMatchAction::RemoteAddressMatchAction(
    const envoy::config::route::v3::RateLimit::Action::RemoteAddressMatch& action,
    Server::Configuration::CommonFactoryContext&)
    : descriptor_key_(!action.descriptor_key().empty() ? action.descriptor_key()
                                                       : "remote_address_match"),
      default_value_(action.default_value()),
      ip_list_(Network::Address::IpList::create(action.address_matcher().ranges()).value()),
      invert_match_(action.address_matcher().invert_match()),
      descriptor_formatter_(
          Formatter::FormatterImpl::create(action.descriptor_value(), true).value()) {}

bool RemoteAddressMatchAction::populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                                                  const std::string&,
                                                  const Http::RequestHeaderMap& headers,
                                                  const StreamInfo::StreamInfo& info) const {
  // Check if remote address matches the address matcher
  const Network::Address::InstanceConstSharedPtr& remote_address =
      info.downstreamAddressProvider().remoteAddress();
  if (remote_address->type() != Network::Address::Type::Ip) {
    return false;
  }

  const bool matches = ip_list_->contains(*remote_address);
  const bool should_apply = invert_match_ ? !matches : matches;
  if (!should_apply) {
    return false;
  }

  // Format the descriptor value
  const std::string formatted_value = descriptor_formatter_->format({&headers}, info);
  if (!formatted_value.empty()) {
    descriptor_entry = {descriptor_key_, formatted_value};
  } else if (!default_value_.empty()) {
    descriptor_entry = {descriptor_key_, default_value_};
  } else {
    // If formatting resulted in empty string and no default_value, skip this descriptor
    return false;
  }
  return true;
}

RateLimitPolicyEntryImpl::RateLimitPolicyEntryImpl(
    const envoy::config::route::v3::RateLimit& config,
    Server::Configuration::CommonFactoryContext& context, absl::Status& creation_status)
    : disable_key_(config.disable_key()),
      stage_(static_cast<uint64_t>(PROTOBUF_GET_WRAPPED_OR_DEFAULT(config, stage, 0))),
      apply_on_stream_done_(config.apply_on_stream_done()),
      x_ratelimit_option_(config.x_ratelimit_option()) {
  actions_.reserve(config.actions().size());
  for (const auto& action : config.actions()) {
    switch (action.action_specifier_case()) {
    case envoy::config::route::v3::RateLimit::Action::ActionSpecifierCase::kSourceCluster:
      actions_.emplace_back(new SourceClusterAction());
      break;
    case envoy::config::route::v3::RateLimit::Action::ActionSpecifierCase::kDestinationCluster:
      actions_.emplace_back(new DestinationClusterAction());
      break;
    case envoy::config::route::v3::RateLimit::Action::ActionSpecifierCase::kQueryParameters:
      actions_.emplace_back(new QueryParametersAction(action.query_parameters()));
      break;
    case envoy::config::route::v3::RateLimit::Action::ActionSpecifierCase::kRequestHeaders:
      actions_.emplace_back(new RequestHeadersAction(action.request_headers()));
      break;
    case envoy::config::route::v3::RateLimit::Action::ActionSpecifierCase::kRemoteAddress:
      actions_.emplace_back(new RemoteAddressAction());
      break;
    case envoy::config::route::v3::RateLimit::Action::ActionSpecifierCase::kGenericKey: {
      const auto& generic_key = action.generic_key();
      // Legacy behavior: use the descriptor_value as a literal string without any formatter
      // parsing or substitution.
      if (!Runtime::runtimeFeatureEnabled(
              "envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value")) {
        actions_.emplace_back(new GenericKeyAction(action.generic_key()));
        break;
      }
      auto formatter_or_error =
          Formatter::FormatterImpl::create(generic_key.descriptor_value(), true);
      SET_AND_RETURN_IF_NOT_OK(formatter_or_error.status(), creation_status);
      actions_.emplace_back(
          new GenericKeyAction(action.generic_key(), std::move(formatter_or_error.value())));
      break;
    }
    case envoy::config::route::v3::RateLimit::Action::ActionSpecifierCase::kDynamicMetadata:
      actions_.emplace_back(new MetaDataAction(action.dynamic_metadata()));
      break;
    case envoy::config::route::v3::RateLimit::Action::ActionSpecifierCase::kMetadata:
      actions_.emplace_back(new MetaDataAction(action.metadata()));
      break;
    case envoy::config::route::v3::RateLimit::Action::ActionSpecifierCase::kHeaderValueMatch: {
      const auto& header_value_match = action.header_value_match();
      // Legacy behavior: use the descriptor_value as a literal string without any formatter
      // parsing or substitution.
      if (!Runtime::runtimeFeatureEnabled(
              "envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value")) {
        actions_.emplace_back(new HeaderValueMatchAction(action.header_value_match(), context));
        break;
      }
      auto formatter_or_error =
          Formatter::FormatterImpl::create(header_value_match.descriptor_value(), true);
      SET_AND_RETURN_IF_NOT_OK(formatter_or_error.status(), creation_status);
      actions_.emplace_back(new HeaderValueMatchAction(action.header_value_match(), context,
                                                       std::move(formatter_or_error.value())));
      break;
    }
    case envoy::config::route::v3::RateLimit::Action::ActionSpecifierCase::kExtension: {
      ProtobufMessage::ValidationVisitor& validator = context.messageValidationVisitor();
      auto* factory = Envoy::Config::Utility::getFactory<RateLimit::DescriptorProducerFactory>(
          action.extension());
      if (!factory) {
        // If no descriptor extension is found, fallback to using HTTP matcher
        // input functions. Note that if the same extension name or type was
        // dual registered as an extension descriptor and an HTTP matcher input
        // function, the descriptor extension takes priority.
        RateLimitDescriptorValidationVisitor validation_visitor;
        Matcher::MatchInputFactory<Http::HttpMatchingData> input_factory(validator,
                                                                         validation_visitor);
        Matcher::DataInputFactoryCb<Http::HttpMatchingData> data_input_cb =
            input_factory.createDataInput(action.extension());
        actions_.emplace_back(std::make_unique<MatchInputRateLimitDescriptor>(
            action.extension().name(), data_input_cb()));
        break;
      }
      auto message = Envoy::Config::Utility::translateAnyToFactoryConfig(
          action.extension().typed_config(), validator, *factory);
      absl::StatusOr<RateLimit::DescriptorProducerPtr> producer_or =
          factory->createDescriptorProducerFromProto(*message, context);
      SET_AND_RETURN_IF_NOT_OK(producer_or.status(), creation_status);
      actions_.emplace_back(std::move(producer_or.value()));
      break;
    }
    case envoy::config::route::v3::RateLimit::Action::ActionSpecifierCase::kMaskedRemoteAddress:
      actions_.emplace_back(new MaskedRemoteAddressAction(action.masked_remote_address()));
      break;
    case envoy::config::route::v3::RateLimit::Action::ActionSpecifierCase::
        kQueryParameterValueMatch: {
      const auto& query_parameter_value_match = action.query_parameter_value_match();
      // Legacy behavior: use the descriptor_value as a literal string without any formatter
      // parsing or substitution.
      if (!Runtime::runtimeFeatureEnabled(
              "envoy.reloadable_features.enable_formatter_for_ratelimit_action_descriptor_value")) {
        actions_.emplace_back(
            new QueryParameterValueMatchAction(action.query_parameter_value_match(), context));
        break;
      }
      auto formatter_or_error =
          Formatter::FormatterImpl::create(query_parameter_value_match.descriptor_value(), true);
      SET_AND_RETURN_IF_NOT_OK(formatter_or_error.status(), creation_status);
      actions_.emplace_back(new QueryParameterValueMatchAction(
          action.query_parameter_value_match(), context, std::move(formatter_or_error.value())));
      break;
    }
    case envoy::config::route::v3::RateLimit::Action::ActionSpecifierCase::kRemoteAddressMatch:
      actions_.emplace_back(new RemoteAddressMatchAction(action.remote_address_match(), context));
      break;
    case envoy::config::route::v3::RateLimit::Action::ActionSpecifierCase::ACTION_SPECIFIER_NOT_SET:
      PANIC_DUE_TO_CORRUPT_ENUM;
    }
  }
  if (config.has_limit()) {
    switch (config.limit().override_specifier_case()) {
    case envoy::config::route::v3::RateLimit_Override::OverrideSpecifierCase::kDynamicMetadata:
      limit_override_.emplace(
          new DynamicMetadataRateLimitOverride(config.limit().dynamic_metadata()));
      break;
    case envoy::config::route::v3::RateLimit_Override::OverrideSpecifierCase::kRateLimit:
      limit_override_.emplace(new StaticRateLimitOverride(config.limit().rate_limit()));
      break;
    case envoy::config::route::v3::RateLimit_Override::OverrideSpecifierCase::
        OVERRIDE_SPECIFIER_NOT_SET:
      PANIC_DUE_TO_CORRUPT_ENUM;
    }
  }
}

void RateLimitPolicyEntryImpl::populateDescriptors(std::vector<RateLimit::Descriptor>& descriptors,
                                                   const std::string& local_service_cluster,
                                                   const Http::RequestHeaderMap& headers,
                                                   const StreamInfo::StreamInfo& info) const {
  std::vector<RateLimit::DescriptorEntries> expanded_entries;
  if (!populateDescriptorEntries(actions_, expanded_entries, local_service_cluster, headers,
                                 info)) {
    return;
  }

  RateLimit::Descriptor base_descriptor;
  if (limit_override_) {
    limit_override_.value()->populateOverride(base_descriptor, &info.dynamicMetadata());
  }
  base_descriptor.x_ratelimit_option_ = x_ratelimit_option_;

  if (expanded_entries.size() == 1) {
    base_descriptor.entries_ = std::move(expanded_entries.front());
    descriptors.emplace_back(std::move(base_descriptor));
    return;
  }

  for (RateLimit::DescriptorEntries& entries : expanded_entries) {
    RateLimit::Descriptor descriptor = base_descriptor;
    descriptor.entries_ = std::move(entries);
    descriptors.emplace_back(std::move(descriptor));
  }
}

void RateLimitPolicyEntryImpl::populateLocalDescriptors(
    std::vector<Envoy::RateLimit::LocalDescriptor>& descriptors,
    const std::string& local_service_cluster, const Http::RequestHeaderMap& headers,
    const StreamInfo::StreamInfo& info) const {
  std::vector<RateLimit::DescriptorEntries> expanded_entries;
  if (!populateDescriptorEntries(actions_, expanded_entries, local_service_cluster, headers,
                                 info)) {
    return;
  }
  for (RateLimit::DescriptorEntries& entries : expanded_entries) {
    descriptors.emplace_back(Envoy::RateLimit::LocalDescriptor{std::move(entries)});
  }
}

namespace {
// Initializes the ``RateLimitPolicyImpl::rate_limit_entries_`` vector.
std::vector<RateLimitPolicyEntryImpl> initRateLimitEntries(
    const Protobuf::RepeatedPtrField<envoy::config::route::v3::RateLimit>& rate_limits,
    Server::Configuration::CommonFactoryContext& context, absl::Status& creation_status) {
  std::vector<RateLimitPolicyEntryImpl> entries;
  entries.reserve(rate_limits.size());
  for (const auto& rate_limit : rate_limits) {
    entries.emplace_back(rate_limit, context, creation_status);
    // If the entry is invalid, the function returns no policy entries, and
    // changes the creation_status to the error.
    if (!creation_status.ok()) {
      return {};
    }
  }
  return entries;
}

// The maximum stage number supported. This value should match the maximum stage number in
// Json::Schema::HTTP_RATE_LIMITS_CONFIGURATION_SCHEMA and
// Json::Schema::RATE_LIMIT_HTTP_FILTER_SCHEMA from common/json/config_schemas.cc.
static constexpr uint64_t MAX_STAGE_NUMBER = 10UL;

// Initializes the ``RateLimitPolicyImpl::rate_limit_entries_reference_`` vector.
std::vector<std::vector<std::reference_wrapper<const RateLimitPolicyEntry>>>
initRateLimitEntriesReference(const std::vector<RateLimitPolicyEntryImpl>& rate_limit_entries) {
  std::vector<std::vector<std::reference_wrapper<const RateLimitPolicyEntry>>> references(
      MAX_STAGE_NUMBER + 1);
  for (const auto& entry : rate_limit_entries) {
    const uint64_t stage = entry.stage();
    // The stage value is validated by PGV.
    ASSERT(stage < references.size());
    references[stage].emplace_back(std::ref(entry));
  }
  return references;
}
} // namespace

RateLimitPolicyImpl::RateLimitPolicyImpl(
    const Protobuf::RepeatedPtrField<envoy::config::route::v3::RateLimit>& rate_limits,
    Server::Configuration::CommonFactoryContext& context, absl::Status& creation_status)
    : rate_limit_entries_(initRateLimitEntries(rate_limits, context, creation_status)),
      rate_limit_entries_reference_(initRateLimitEntriesReference(rate_limit_entries_)) {}

const std::vector<std::reference_wrapper<const Router::RateLimitPolicyEntry>>&
RateLimitPolicyImpl::getApplicableRateLimit(uint64_t stage) const {
  ASSERT(stage < rate_limit_entries_reference_.size());
  return rate_limit_entries_reference_[stage];
}

} // namespace Router
} // namespace Envoy
