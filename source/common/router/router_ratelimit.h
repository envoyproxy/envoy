#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "envoy/config/core/v3/base.pb.h"
#include "envoy/config/route/v3/route_components.pb.h"
#include "envoy/ratelimit/ratelimit.h"
#include "envoy/router/router.h"
#include "envoy/router/router_ratelimit.h"

#include "source/common/config/metadata.h"
#include "source/common/formatter/substitution_formatter.h"
#include "source/common/http/header_utility.h"
#include "source/common/http/matching/data_impl.h"
#include "source/common/matcher/matcher.h"
#include "source/common/network/cidr_range.h"
#include "source/common/protobuf/utility.h"
#include "source/common/router/config_utility.h"

namespace Envoy {
namespace Router {

/**
 * Populate rate limit override from dynamic metadata.
 */
class DynamicMetadataRateLimitOverride : public RateLimitOverrideAction {
public:
  DynamicMetadataRateLimitOverride(
      const envoy::config::route::v3::RateLimit::Override::DynamicMetadata& config)
      : metadata_key_(config.metadata_key()) {}

  // Router::RateLimitOverrideAction
  bool populateOverride(RateLimit::Descriptor& descriptor,
                        const envoy::config::core::v3::Metadata* metadata) const override;

private:
  const Envoy::Config::MetadataKey metadata_key_;
};

/**
 * Populate rate limit override from a static configuration value.
 */
class StaticRateLimitOverride : public RateLimitOverrideAction {
public:
  StaticRateLimitOverride(
      const envoy::config::route::v3::RateLimit::Override::RateLimitOverride& config)
      : requests_per_unit_(config.requests_per_unit()), unit_(config.unit()) {}

  // Router::RateLimitOverrideAction
  bool populateOverride(RateLimit::Descriptor& descriptor,
                        const envoy::config::core::v3::Metadata* metadata) const override;

private:
  const uint32_t requests_per_unit_;
  const envoy::type::v3::RateLimitUnit unit_;
};

/**
 * Action for source cluster rate limiting.
 */
class SourceClusterAction : public RateLimit::DescriptorProducer {
public:
  // Ratelimit::DescriptorProducer
  bool populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                          const std::string& local_service_cluster,
                          const Http::RequestHeaderMap& headers,
                          const StreamInfo::StreamInfo& info) const override;
};

/**
 * Action for destination cluster rate limiting.
 */
class DestinationClusterAction : public RateLimit::DescriptorProducer {
public:
  // Ratelimit::DescriptorProducer
  bool populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                          const std::string& local_service_cluster,
                          const Http::RequestHeaderMap& headers,
                          const StreamInfo::StreamInfo& info) const override;
};

/**
 * Action for request headers rate limiting.
 */
class RequestHeadersAction : public RateLimit::DescriptorProducer {
public:
  RequestHeadersAction(const envoy::config::route::v3::RateLimit::Action::RequestHeaders& action)
      : header_name_(action.header_name()), descriptor_key_(action.descriptor_key()),
        skip_if_absent_(action.skip_if_absent()) {}

  // Ratelimit::DescriptorProducer
  bool populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                          const std::string& local_service_cluster,
                          const Http::RequestHeaderMap& headers,
                          const StreamInfo::StreamInfo& info) const override;

private:
  const Http::LowerCaseString header_name_;
  const std::string descriptor_key_;
  const bool skip_if_absent_;
};

/**
 * Action for remote address rate limiting.
 */
class RemoteAddressAction : public RateLimit::DescriptorProducer {
public:
  // Ratelimit::DescriptorProducer
  bool populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                          const std::string& local_service_cluster,
                          const Http::RequestHeaderMap& headers,
                          const StreamInfo::StreamInfo& info) const override;
};

/**
 * Action for masked remote address rate limiting.
 */
class MaskedRemoteAddressAction : public RateLimit::DescriptorProducer {
public:
  MaskedRemoteAddressAction(
      const envoy::config::route::v3::RateLimit::Action::MaskedRemoteAddress& action)
      : v4_prefix_mask_len_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(action, v4_prefix_mask_len, 32)),
        v6_prefix_mask_len_(PROTOBUF_GET_WRAPPED_OR_DEFAULT(action, v6_prefix_mask_len, 128)) {}

  // Ratelimit::DescriptorProducer
  bool populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                          const std::string& local_service_cluster,
                          const Http::RequestHeaderMap& headers,
                          const StreamInfo::StreamInfo& info) const override;

private:
  const uint32_t v4_prefix_mask_len_;
  const uint32_t v6_prefix_mask_len_;
};

/**
 * Action for generic key rate limiting.
 */
class GenericKeyAction : public RateLimit::DescriptorProducer {
public:
  GenericKeyAction(const envoy::config::route::v3::RateLimit::Action::GenericKey& action,
                   std::unique_ptr<Formatter::FormatterImpl> formatter = nullptr);

  // Ratelimit::DescriptorProducer
  bool populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                          const std::string& local_service_cluster,
                          const Http::RequestHeaderMap& headers,
                          const StreamInfo::StreamInfo& info) const override;

private:
  const std::string descriptor_value_;
  const std::string descriptor_key_;
  const std::string default_value_;
  const std::unique_ptr<Formatter::FormatterImpl> descriptor_formatter_;
};

/**
 * Action for metadata rate limiting.
 */
class MetaDataAction : public RateLimit::DescriptorProducer {
public:
  MetaDataAction(const envoy::config::route::v3::RateLimit::Action::MetaData& action);
  // for maintaining backward compatibility with the deprecated DynamicMetaData action
  MetaDataAction(const envoy::config::route::v3::RateLimit::Action::DynamicMetaData& action);

  // Ratelimit::DescriptorProducer
  bool populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                          const std::string& local_service_cluster,
                          const Http::RequestHeaderMap& headers,
                          const StreamInfo::StreamInfo& info) const override;

private:
  const Envoy::Config::MetadataKey metadata_key_;
  const std::string descriptor_key_;
  const std::string default_value_;
  const envoy::config::route::v3::RateLimit::Action::MetaData::Source source_;
  const bool skip_if_absent_;
};

/**
 * Action for query parameters rate limiting.
 */
class QueryParametersAction : public RateLimit::DescriptorProducer {
public:
  QueryParametersAction(const envoy::config::route::v3::RateLimit::Action::QueryParameters& action);

  // Ratelimit::DescriptorProducer
  bool populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                          const std::string& local_service_cluster,
                          const Http::RequestHeaderMap& headers,
                          const StreamInfo::StreamInfo& info) const override;

private:
  const std::string query_param_name_;
  const std::string descriptor_key_;
  const bool skip_if_absent_;
};

/**
 * Action for header value match rate limiting.
 */
class HeaderValueMatchAction : public RateLimit::DescriptorProducer {
public:
  HeaderValueMatchAction(
      const envoy::config::route::v3::RateLimit::Action::HeaderValueMatch& action,
      Server::Configuration::CommonFactoryContext& context,
      std::unique_ptr<Formatter::FormatterImpl> formatter = nullptr);

  // Ratelimit::DescriptorProducer
  bool populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                          const std::string& local_service_cluster,
                          const Http::RequestHeaderMap& headers,
                          const StreamInfo::StreamInfo& info) const override;

private:
  const std::string descriptor_value_;
  const std::string descriptor_key_;
  const std::string default_value_;
  const bool expect_match_;
  const std::vector<Http::HeaderUtility::HeaderDataPtr> action_headers_;
  const std::unique_ptr<Formatter::FormatterImpl> descriptor_formatter_;
};

/**
 * Action for query parameter value match rate limiting.
 */
class QueryParameterValueMatchAction : public RateLimit::DescriptorProducer {
public:
  QueryParameterValueMatchAction(
      const envoy::config::route::v3::RateLimit::Action::QueryParameterValueMatch& action,
      Server::Configuration::CommonFactoryContext& context,
      std::unique_ptr<Formatter::FormatterImpl> formatter = nullptr);

  // Ratelimit::DescriptorProducer
  bool populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                          const std::string& local_service_cluster,
                          const Http::RequestHeaderMap& headers,
                          const StreamInfo::StreamInfo& info) const override;

  std::vector<ConfigUtility::QueryParameterMatcherPtr> buildQueryParameterMatcherVector(
      const Protobuf::RepeatedPtrField<envoy::config::route::v3::QueryParameterMatcher>&
          query_parameters,
      Server::Configuration::CommonFactoryContext& context);

private:
  const std::string descriptor_value_;
  const std::string descriptor_key_;
  const std::string default_value_;
  const bool expect_match_;
  const std::vector<ConfigUtility::QueryParameterMatcherPtr> action_query_parameters_;
  const std::unique_ptr<Formatter::FormatterImpl> descriptor_formatter_;
};

/**
 * Action for remote address match rate limiting.
 */
class RemoteAddressMatchAction : public RateLimit::DescriptorProducer {
public:
  RemoteAddressMatchAction(
      const envoy::config::route::v3::RateLimit::Action::RemoteAddressMatch& action,
      Server::Configuration::CommonFactoryContext& context);

  // Ratelimit::DescriptorProducer
  bool populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry,
                          const std::string& local_service_cluster,
                          const Http::RequestHeaderMap& headers,
                          const StreamInfo::StreamInfo& info) const override;

private:
  const std::string descriptor_key_;
  const std::string default_value_;
  const std::unique_ptr<Network::Address::IpList> ip_list_;
  const bool invert_match_;
  const std::unique_ptr<Formatter::FormatterImpl> descriptor_formatter_;
};

class RateLimitDescriptorValidationVisitor
    : public Matcher::MatchTreeValidationVisitor<Http::HttpMatchingData> {
public:
  absl::Status performDataInputValidation(const Matcher::DataInputFactory<Http::HttpMatchingData>&,
                                          absl::string_view) override {
    return absl::OkStatus();
  }
};

class MatchInputRateLimitDescriptor : public RateLimit::DescriptorProducer {
public:
  MatchInputRateLimitDescriptor(const std::string& descriptor_key,
                                Matcher::DataInputPtr<Http::HttpMatchingData>&& data_input)
      : descriptor_key_(descriptor_key), data_input_(std::move(data_input)) {}

  // Ratelimit::DescriptorProducer
  bool populateDescriptor(RateLimit::DescriptorEntry& descriptor_entry, const std::string&,
                          const Http::RequestHeaderMap& headers,
                          const StreamInfo::StreamInfo& info) const override;

private:
  const std::string descriptor_key_;
  Matcher::DataInputPtr<Http::HttpMatchingData> data_input_;
};

/*
 * Maximum number of descriptors a single rate limit policy may expand into via fan-out actions.
 */
constexpr size_t MaxDescriptorsPerPolicy = 64;

/**
 * Evaluates a sequence of rate limit actions and expands any multi-tuple producers into
 * deduplicated descriptor-entry lists (capped at ``MaxDescriptorsPerPolicy``).
 *
 * @return true if descriptor generation succeeded, false if any action aborted or the fan-out cap
 *         was exceeded (in which case ``expanded_entries`` is cleared).
 */
bool populateDescriptorEntries(const std::vector<RateLimit::DescriptorProducerPtr>& actions,
                               std::vector<RateLimit::DescriptorEntries>& expanded_entries,
                               const std::string& local_service_cluster,
                               const Http::RequestHeaderMap& headers,
                               const StreamInfo::StreamInfo& info);

/*
 * Implementation of RateLimitPolicyEntry that holds the action for the configuration.
 */
class RateLimitPolicyEntryImpl : public RateLimitPolicyEntry {
public:
  RateLimitPolicyEntryImpl(const envoy::config::route::v3::RateLimit& config,
                           Server::Configuration::CommonFactoryContext& context,
                           absl::Status& creation_status);

  // Router::RateLimitPolicyEntry
  uint64_t stage() const override { return stage_; }
  const std::string& disableKey() const override { return disable_key_; }
  void populateDescriptors(std::vector<Envoy::RateLimit::Descriptor>& descriptors,
                           const std::string& local_service_cluster, const Http::RequestHeaderMap&,
                           const StreamInfo::StreamInfo& info) const override;
  void populateLocalDescriptors(std::vector<Envoy::RateLimit::LocalDescriptor>& descriptors,
                                const std::string& local_service_cluster,
                                const Http::RequestHeaderMap&,
                                const StreamInfo::StreamInfo& info) const override;
  bool applyOnStreamDone() const override { return apply_on_stream_done_; }

private:
  const std::string disable_key_;
  const uint64_t stage_;
  std::vector<RateLimit::DescriptorProducerPtr> actions_;
  std::optional<RateLimitOverrideActionPtr> limit_override_ = std::nullopt;
  const bool apply_on_stream_done_ = false;
  const RateLimit::XRateLimitOption x_ratelimit_option_{};
};

/**
 * Implementation of RateLimitPolicy that reads from the JSON route config.
 */
class RateLimitPolicyImpl : public RateLimitPolicy {
public:
  RateLimitPolicyImpl(
      const Protobuf::RepeatedPtrField<envoy::config::route::v3::RateLimit>& rate_limits,
      Server::Configuration::CommonFactoryContext& context, absl::Status& creation_status);

  // Router::RateLimitPolicy
  const std::vector<std::reference_wrapper<const RateLimitPolicyEntry>>&
  getApplicableRateLimit(uint64_t stage = 0) const override;
  bool empty() const override { return rate_limit_entries_.empty(); }

private:
  const std::vector<RateLimitPolicyEntryImpl> rate_limit_entries_;
  const std::vector<std::vector<std::reference_wrapper<const RateLimitPolicyEntry>>>
      rate_limit_entries_reference_;
};

/**
 * An implementation of a default rate limit policy that is empty.
 */
class DefaultRateLimitPolicyImpl : public RateLimitPolicy {
public:
  // Router::RateLimitPolicy
  const std::vector<std::reference_wrapper<const RateLimitPolicyEntry>>&
  getApplicableRateLimit(uint64_t) const override {
    return empty_vector_;
  }
  bool empty() const override { return true; }

private:
  // An empty vector that will be returned for any getApplicableRateLimit() invocation.
  const std::vector<std::reference_wrapper<const RateLimitPolicyEntry>> empty_vector_;
};
using DefaultRateLimitPolicy = ConstSingleton<DefaultRateLimitPolicyImpl>;

} // namespace Router
} // namespace Envoy
