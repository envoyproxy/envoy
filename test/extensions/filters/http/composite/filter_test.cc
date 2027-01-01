#include <memory>

#include "envoy/http/metadata_interface.h"
#include "envoy/registry/registry.h"
#include "envoy/server/filter_config.h"

#include "source/common/common/cleanup.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/matching/data_impl.h"
#include "source/common/matcher/matcher.h"
#include "source/extensions/filters/http/common/factory_base.h"
#include "source/extensions/filters/http/composite/action.h"
#include "source/extensions/filters/http/composite/config.h"
#include "source/extensions/filters/http/composite/filter.h"

#include "test/mocks/access_log/mocks.h"
#include "test/mocks/buffer/mocks.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/server/factory_context.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/registry.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Composite {
namespace {

using Envoy::Protobuf::util::MessageDifferencer;
using ::Envoy::StatusHelpers::HasStatusMessage;

class CompositeFilterTest : public ::testing::Test {
public:
  CompositeFilterTest(bool is_upstream)
      : filter_(stats_, decoder_callbacks_.dispatcher(), is_upstream) {
    filter_.setDecoderFilterCallbacks(decoder_callbacks_);
    filter_.setEncoderFilterCallbacks(encoder_callbacks_);
  }

  // Templated since MockStreamFilter and MockStreamDecoder filter doesn't share a mock base class.
  template <class T> void expectDelegatedDecoding(T& filter_mock) {
    EXPECT_CALL(filter_mock, decodeHeaders(HeaderMapEqualRef(&default_request_headers_), false));
    EXPECT_CALL(filter_mock, decodeMetadata(_));
    EXPECT_CALL(filter_mock, decodeData(_, false));
    EXPECT_CALL(filter_mock, decodeTrailers(HeaderMapEqualRef(&default_request_trailers_)));
    EXPECT_CALL(filter_mock, decodeComplete());
  }

  // Templated since MockStreamFilter and MockStreamEncoder filter doesn't share a mock base class.
  template <class T> void expectDelegatedEncoding(T& filter_mock) {
    EXPECT_CALL(filter_mock, encode1xxHeaders(HeaderMapEqualRef(&default_response_headers_)));
    EXPECT_CALL(filter_mock, encodeHeaders(HeaderMapEqualRef(&default_response_headers_), false));
    EXPECT_CALL(filter_mock, encodeMetadata(_));
    EXPECT_CALL(filter_mock, encodeData(_, false));
    EXPECT_CALL(filter_mock, encodeTrailers(HeaderMapEqualRef(&default_response_trailers_)));
    EXPECT_CALL(filter_mock, encodeComplete());
  }

  void doAllDecodingCallbacks() {
    filter_.decodeHeaders(default_request_headers_, false);

    Http::MetadataMap metadata;
    filter_.decodeMetadata(metadata);

    Buffer::OwnedImpl buffer("data");
    filter_.decodeData(buffer, false);

    filter_.decodeTrailers(default_request_trailers_);

    filter_.decodeComplete();
  }

  void doAllEncodingCallbacks() {
    filter_.encode1xxHeaders(default_response_headers_);

    filter_.encodeHeaders(default_response_headers_, false);

    Http::MetadataMap metadata;
    filter_.encodeMetadata(metadata);

    Buffer::OwnedImpl buffer("data");
    filter_.encodeData(buffer, false);

    filter_.encodeTrailers(default_response_trailers_);

    filter_.encodeComplete();
  }

  void expectFilterStateInfo(std::shared_ptr<StreamInfo::FilterState> filter_state) {
    auto* info = filter_state->getDataMutable<MatchedActionInfo>(MatchedActionsFilterStateKey);
    EXPECT_NE(nullptr, info);
    Protobuf::Struct expected;
    auto& fields = *expected.mutable_fields();
    fields["rootFilterName"] = ValueUtil::stringValue("actionName");
    EXPECT_TRUE(MessageDifferencer::Equals(expected, *(info->serializeAsProto())));
  }

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context_;

  testing::NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  testing::NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  Stats::MockCounter error_counter_;
  Stats::MockCounter success_counter_;
  FilterStatsSharedPtr stats_{
      std::make_shared<FilterStats>(FilterStats{error_counter_, success_counter_})};
  Filter filter_;

  Http::TestRequestHeaderMapImpl default_request_headers_{
      {":method", "GET"}, {":path", "/test/long/url"}, {":scheme", "http"}, {":authority", "host"}};
  Http::TestRequestTrailerMapImpl default_request_trailers_{{"trailers", "something"}};
  Http::TestResponseHeaderMapImpl default_response_headers_{{":status", "200"}};
  Http::TestResponseTrailerMapImpl default_response_trailers_{
      {"response-trailer", "something-else"}};
};

class FilterTest : public CompositeFilterTest {
public:
  FilterTest() : CompositeFilterTest(false) {}
};

TEST_F(FilterTest, StreamEncoderFilterDelegation) {
  auto stream_filter = std::make_shared<Http::MockStreamEncoderFilter>();
  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(encoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(encoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  Http::FilterFactoryCb factory_callback = [&](Http::FilterChainFactoryCallbacks& cb) {
    cb.addStreamEncoderFilter(stream_filter);
  };

  EXPECT_CALL(*stream_filter, setEncoderFilterCallbacks(_));
  ExecuteFilterAction action([&]() -> OptRef<Http::FilterFactoryCb> { return factory_callback; },
                             "actionName", std::nullopt, context_.runtime_loader_);
  EXPECT_CALL(success_counter_, inc());
  filter_.onMatchCallback(action);

  expectFilterStateInfo(filter_state);

  doAllDecodingCallbacks();
  expectDelegatedEncoding(*stream_filter);
  doAllEncodingCallbacks();

  EXPECT_CALL(*stream_filter, onStreamComplete());
  EXPECT_CALL(*stream_filter, onDestroy());
  filter_.onStreamComplete();
  filter_.onDestroy();
}

TEST_F(FilterTest, StreamDecoderFilterDelegation) {
  auto stream_filter = std::make_shared<Http::MockStreamDecoderFilter>();
  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  Http::FilterFactoryCb factory_callback = [&](Http::FilterChainFactoryCallbacks& cb) {
    cb.addStreamDecoderFilter(stream_filter);
  };

  EXPECT_CALL(*stream_filter, setDecoderFilterCallbacks(_));
  ExecuteFilterAction action([&]() -> OptRef<Http::FilterFactoryCb> { return factory_callback; },
                             "actionName", std::nullopt, context_.runtime_loader_);
  EXPECT_CALL(success_counter_, inc());
  filter_.onMatchCallback(action);

  expectFilterStateInfo(filter_state);

  expectDelegatedDecoding(*stream_filter);
  doAllDecodingCallbacks();
  doAllEncodingCallbacks();
  EXPECT_CALL(*stream_filter, onStreamComplete());
  EXPECT_CALL(*stream_filter, onDestroy());
  filter_.onStreamComplete();
  filter_.onDestroy();
}

TEST_F(FilterTest, StreamFilterDelegation) {
  auto stream_filter = std::make_shared<Http::MockStreamFilter>();
  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  Http::FilterFactoryCb factory_callback = [&](Http::FilterChainFactoryCallbacks& cb) {
    cb.addStreamFilter(stream_filter);
  };

  EXPECT_CALL(*stream_filter, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*stream_filter, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());
  ExecuteFilterAction action([&]() -> OptRef<Http::FilterFactoryCb> { return factory_callback; },
                             "actionName", std::nullopt, context_.runtime_loader_);
  filter_.onMatchCallback(action);

  expectFilterStateInfo(filter_state);

  expectDelegatedDecoding(*stream_filter);
  doAllDecodingCallbacks();
  expectDelegatedEncoding(*stream_filter);
  doAllEncodingCallbacks();
  EXPECT_CALL(*stream_filter, onDestroy());
  filter_.onDestroy();
}

// Adding multiple stream filters should cause delegation to be skipped.
TEST_F(FilterTest, StreamFilterDelegationMultipleStreamFilters) {
  auto stream_filter = std::make_shared<Http::MockStreamFilter>();
  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  Http::FilterFactoryCb factory_callback = [&](Http::FilterChainFactoryCallbacks& cb) {
    cb.addStreamFilter(stream_filter);
    cb.addStreamFilter(stream_filter);
  };

  ExecuteFilterAction action([&]() -> OptRef<Http::FilterFactoryCb> { return factory_callback; },
                             "actionName", std::nullopt, context_.runtime_loader_);
  EXPECT_CALL(error_counter_, inc());
  filter_.onMatchCallback(action);

  EXPECT_EQ(nullptr, filter_state->getDataMutable<MatchedActionInfo>(MatchedActionsFilterStateKey));

  doAllDecodingCallbacks();
  doAllEncodingCallbacks();
  filter_.onDestroy();
}

// Adding multiple decoder filters should cause delegation to be skipped.
TEST_F(FilterTest, StreamFilterDelegationMultipleStreamDecoderFilters) {
  auto decoder_filter = std::make_shared<Http::MockStreamDecoderFilter>();
  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  Http::FilterFactoryCb factory_callback = [&](Http::FilterChainFactoryCallbacks& cb) {
    cb.addStreamDecoderFilter(decoder_filter);
    cb.addStreamDecoderFilter(decoder_filter);
  };

  ExecuteFilterAction action([&]() -> OptRef<Http::FilterFactoryCb> { return factory_callback; },
                             "actionName", std::nullopt, context_.runtime_loader_);
  EXPECT_CALL(error_counter_, inc());
  filter_.onMatchCallback(action);

  EXPECT_EQ(nullptr, filter_state->getDataMutable<MatchedActionInfo>(MatchedActionsFilterStateKey));

  doAllDecodingCallbacks();
  doAllEncodingCallbacks();
  filter_.onDestroy();
}

// Adding multiple encoder filters should cause delegation to be skipped.
TEST_F(FilterTest, StreamFilterDelegationMultipleStreamEncoderFilters) {
  auto encode_filter = std::make_shared<Http::MockStreamEncoderFilter>();
  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(encoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(encoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  Http::FilterFactoryCb factory_callback = [&](Http::FilterChainFactoryCallbacks& cb) {
    cb.addStreamEncoderFilter(encode_filter);
    cb.addStreamEncoderFilter(encode_filter);
  };

  ExecuteFilterAction action([&]() -> OptRef<Http::FilterFactoryCb> { return factory_callback; },
                             "actionName", std::nullopt, context_.runtime_loader_);
  EXPECT_CALL(error_counter_, inc());
  filter_.onMatchCallback(action);

  EXPECT_EQ(nullptr, filter_state->getDataMutable<MatchedActionInfo>(MatchedActionsFilterStateKey));

  doAllDecodingCallbacks();
  doAllEncodingCallbacks();
  filter_.onDestroy();
}

// Adding a encoder filter and an access loggers should be permitted and delegate to the access
// logger.
TEST_F(FilterTest, StreamFilterDelegationMultipleAccessLoggers) {
  auto encode_filter = std::make_shared<Http::MockStreamEncoderFilter>();
  auto access_log_1 = std::make_shared<AccessLog::MockInstance>();
  auto access_log_2 = std::make_shared<AccessLog::MockInstance>();
  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(encoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(encoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  Http::FilterFactoryCb factory_callback = [&](Http::FilterChainFactoryCallbacks& cb) {
    cb.addStreamEncoderFilter(encode_filter);
    cb.addAccessLogHandler(access_log_1);
    cb.addAccessLogHandler(access_log_2);
  };

  ExecuteFilterAction action([&]() -> OptRef<Http::FilterFactoryCb> { return factory_callback; },
                             "actionName", std::nullopt, context_.runtime_loader_);
  EXPECT_CALL(*encode_filter, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());
  filter_.onMatchCallback(action);

  expectFilterStateInfo(filter_state);

  doAllDecodingCallbacks();
  expectDelegatedEncoding(*encode_filter);
  doAllEncodingCallbacks();

  EXPECT_CALL(*encode_filter, onDestroy());
  filter_.onDestroy();

  EXPECT_CALL(*access_log_1, log(_, _));
  EXPECT_CALL(*access_log_2, log(_, _));
  filter_.log({}, StreamInfo::MockStreamInfo());
}

TEST(ConfigTest, TestDynamicConfigInDownstream) {
  const std::string yaml_string = R"EOF(
      dynamic_config:
        name: set-response-code
        config_discovery:
          config_source:
              path_config_source:
                path: "{{ test_tmpdir }}/set_response_code.yaml"
          type_urls:
          - type.googleapis.com/test.integration.filters.SetResponseCodeFilterConfig
  )EOF";

  envoy::extensions::filters::http::composite::v3::ExecuteFilterAction config;
  TestUtility::loadFromYaml(yaml_string, config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context;
  Envoy::Http::Matching::HttpFilterActionContext action_context{
      .is_downstream_ = true,
      .stat_prefix_ = "test",
      .factory_context_ = std::nullopt,
      .upstream_factory_context_ = std::nullopt,
      .server_factory_context_ = server_factory_context,
  };
  ExecuteFilterActionFactory factory;
  EXPECT_THROW_WITH_MESSAGE(
      factory.createAction(config, action_context, ProtobufMessage::getStrictValidationVisitor()),
      EnvoyException, "Failed to get downstream factory context or server factory context.");
}

TEST(ConfigTest, TestDynamicConfigInUpstream) {
  const std::string yaml_string = R"EOF(
      dynamic_config:
        name: set-response-code
        config_discovery:
          config_source:
              path_config_source:
                path: "{{ test_tmpdir }}/set_response_code.yaml"
          type_urls:
          - type.googleapis.com/test.integration.filters.SetResponseCodeFilterConfigDual
  )EOF";

  envoy::extensions::filters::http::composite::v3::ExecuteFilterAction config;
  TestUtility::loadFromYaml(yaml_string, config);

  testing::NiceMock<Server::Configuration::MockUpstreamFactoryContext> upstream_factory_context;
  Envoy::Http::Matching::HttpFilterActionContext action_context{
      .is_downstream_ = false,
      .stat_prefix_ = "test",
      .factory_context_ = std::nullopt,
      .upstream_factory_context_ = upstream_factory_context,
      .server_factory_context_ = std::nullopt,
  };
  ExecuteFilterActionFactory factory;
  EXPECT_THROW_WITH_MESSAGE(
      factory.createAction(config, action_context, ProtobufMessage::getStrictValidationVisitor()),
      EnvoyException, "Failed to get upstream factory context or server factory context.");
}

// For dual filter in downstream, if not overriding
// createHttpFilterFactoryFromProto(), Envoy exception will be thrown if only
// server_factory_context is provided in action_context.
TEST(ConfigTest, CreateFilterFromServerContextDual) {
  const std::string yaml_string = R"EOF(
      typed_config:
        name: composite-action
        typed_config:
          "@type": type.googleapis.com/test.integration.filters.SetResponseCodeFilterConfigDualNoServerContext
          code: 403
  )EOF";

  envoy::extensions::filters::http::composite::v3::ExecuteFilterAction config;
  TestUtility::loadFromYaml(yaml_string, config);
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  Envoy::Http::Matching::HttpFilterActionContext action_context{
      .is_downstream_ = true,
      .stat_prefix_ = "test",
      .factory_context_ = std::nullopt,
      .upstream_factory_context_ = std::nullopt,
      .server_factory_context_ = server_factory_context,
  };
  ExecuteFilterActionFactory factory;
  EXPECT_THROW_WITH_MESSAGE(
      factory.createAction(config, action_context, ProtobufMessage::getStrictValidationVisitor()),
      EnvoyException,
      "DualFactoryBase: creating filter factory from server factory context is not supported");
}

// For dual filter in upstream,  Envoy exception will be thrown if no
// upstream_factory_context provided in the action_context.
TEST(ConfigTest, DualFilterNoUpstreamFactoryContext) {
  const std::string yaml_string = R"EOF(
      typed_config:
        name: composite-action
        typed_config:
          "@type": type.googleapis.com/test.integration.filters.SetResponseCodeFilterConfigDualNoServerContext
          code: 403
  )EOF";

  envoy::extensions::filters::http::composite::v3::ExecuteFilterAction config;
  TestUtility::loadFromYaml(yaml_string, config);
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  Envoy::Http::Matching::HttpFilterActionContext action_context{
      .is_downstream_ = false,
      .stat_prefix_ = "test",
      .factory_context_ = std::nullopt,
      .upstream_factory_context_ = std::nullopt,
      .server_factory_context_ = server_factory_context,
  };
  ExecuteFilterActionFactory factory;
  EXPECT_THROW_WITH_MESSAGE(
      factory.createAction(config, action_context, ProtobufMessage::getStrictValidationVisitor()),
      EnvoyException, "Failed to get upstream filter factory creation function");
}

// For downstream filter, Envoy exception will be thrown if no factory_context
// or server_factory_context provided in the action_context.
TEST(ConfigTest, DownstreamFilterNoFactoryContext) {
  const std::string yaml_string = R"EOF(
      typed_config:
        name: composite-action
        typed_config:
          "@type": type.googleapis.com/test.integration.filters.SetResponseCodeFilterConfigNoServerContext
          code: 403
  )EOF";

  envoy::extensions::filters::http::composite::v3::ExecuteFilterAction config;
  TestUtility::loadFromYaml(yaml_string, config);
  Envoy::Http::Matching::HttpFilterActionContext action_context{
      .is_downstream_ = true,
      .stat_prefix_ = "test",
      .factory_context_ = std::nullopt,
      .upstream_factory_context_ = std::nullopt,
      .server_factory_context_ = std::nullopt,
  };
  ExecuteFilterActionFactory factory;
  EXPECT_THROW_WITH_MESSAGE(
      factory.createAction(config, action_context, ProtobufMessage::getStrictValidationVisitor()),
      EnvoyException, "Failed to get downstream filter factory creation function");
}

// For downstream filter, if not overriding
// createHttpFilterFactoryFromProto(), Envoy exception will be thrown if only
// server_factory_context is provided in the action_context.
TEST(ConfigTest, TestDownstreamFilterNoOverridingServerContext) {
  const std::string yaml_string = R"EOF(
      typed_config:
        name: composite-action
        typed_config:
          "@type": type.googleapis.com/test.integration.filters.SetResponseCodeFilterConfigNoServerContext
          code: 403
  )EOF";

  envoy::extensions::filters::http::composite::v3::ExecuteFilterAction config;
  TestUtility::loadFromYaml(yaml_string, config);
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  Envoy::Http::Matching::HttpFilterActionContext action_context{
      .is_downstream_ = true,
      .stat_prefix_ = "test",
      .factory_context_ = std::nullopt,
      .upstream_factory_context_ = std::nullopt,
      .server_factory_context_ = server_factory_context,
  };
  ExecuteFilterActionFactory factory;
  EXPECT_THROW_WITH_MESSAGE(
      factory.createAction(config, action_context, ProtobufMessage::getStrictValidationVisitor()),
      EnvoyException, "Creating filter factory from server factory context is not supported");
}

// Config test to check if sample_percent config is not specified.
TEST(ConfigTest, TestSamplePercentNotSpecifiedl) {
  const std::string yaml_string = R"EOF(
      typed_config:
        name: set-response-code
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.fault.v3.HTTPFault
          abort:
            http_status: 503
   )EOF";

  envoy::extensions::filters::http::composite::v3::ExecuteFilterAction config;
  TestUtility::loadFromYaml(yaml_string, config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context;
  testing::NiceMock<Server::Configuration::MockUpstreamFactoryContext> upstream_factory_context;
  Envoy::Http::Matching::HttpFilterActionContext action_context{
      .is_downstream_ = true,
      .stat_prefix_ = "test",
      .factory_context_ = std::nullopt,
      .upstream_factory_context_ = std::nullopt,
      .server_factory_context_ = server_factory_context,
  };
  ExecuteFilterActionFactory factory;
  auto action =
      factory.createAction(config, action_context, ProtobufMessage::getStrictValidationVisitor());

  EXPECT_FALSE(action->getTyped<ExecuteFilterAction>().actionSkip());
}

// Config test to check if sample_percent config is in place and feature enabled.
TEST(ConfigTest, TestSamplePercentInPlaceFeatureEnabled) {
  const std::string yaml_string = R"EOF(
      typed_config:
        name: set-response-code
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.fault.v3.HTTPFault
          abort:
            http_status: 503
      sample_percent:
        default_value:
          numerator: 30
          denominator: HUNDRED
   )EOF";

  envoy::extensions::filters::http::composite::v3::ExecuteFilterAction config;
  TestUtility::loadFromYaml(yaml_string, config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context;
  testing::NiceMock<Server::Configuration::MockUpstreamFactoryContext> upstream_factory_context;
  Envoy::Http::Matching::HttpFilterActionContext action_context{
      .is_downstream_ = true,
      .stat_prefix_ = "test",
      .factory_context_ = std::nullopt,
      .upstream_factory_context_ = std::nullopt,
      .server_factory_context_ = server_factory_context,
  };
  ExecuteFilterActionFactory factory;
  auto action =
      factory.createAction(config, action_context, ProtobufMessage::getStrictValidationVisitor());

  EXPECT_CALL(server_factory_context.runtime_loader_.snapshot_,
              featureEnabled(_, testing::A<const envoy::type::v3::FractionalPercent&>()))
      .WillOnce(testing::Return(true));

  EXPECT_FALSE(action->getTyped<ExecuteFilterAction>().actionSkip());
}

// Config test to check if sample_percent config is in place and feature not enabled.
TEST(ConfigTest, TestSamplePercentInPlaceFeatureNotEnabled) {
  const std::string yaml_string = R"EOF(
      typed_config:
        name: set-response-code
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.fault.v3.HTTPFault
          abort:
            http_status: 503
      sample_percent:
        default_value:
          numerator: 30
          denominator: HUNDRED
   )EOF";

  envoy::extensions::filters::http::composite::v3::ExecuteFilterAction config;
  TestUtility::loadFromYaml(yaml_string, config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context;
  testing::NiceMock<Server::Configuration::MockUpstreamFactoryContext> upstream_factory_context;
  Envoy::Http::Matching::HttpFilterActionContext action_context{
      .is_downstream_ = true,
      .stat_prefix_ = "test",
      .factory_context_ = std::nullopt,
      .upstream_factory_context_ = std::nullopt,
      .server_factory_context_ = server_factory_context,
  };
  ExecuteFilterActionFactory factory;
  auto action =
      factory.createAction(config, action_context, ProtobufMessage::getStrictValidationVisitor());

  EXPECT_CALL(server_factory_context.runtime_loader_.snapshot_,
              featureEnabled(_, testing::A<const envoy::type::v3::FractionalPercent&>()))
      .WillOnce(testing::Return(false));

  EXPECT_TRUE(action->getTyped<ExecuteFilterAction>().actionSkip());
}

TEST_F(FilterTest, FilterStateShouldBeUpdatedWithTheMatchingActionForDynamicConfig) {
  const std::string yaml_string = R"EOF(
      dynamic_config:
        name: actionName
        config_discovery:
          config_source:
              path_config_source:
                path: "{{ test_tmpdir }}/set_response_code.yaml"
          type_urls:
          - type.googleapis.com/test.integration.filters.SetResponseCodeFilterConfig
)EOF";

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context;
  testing::NiceMock<Server::Configuration::MockUpstreamFactoryContext> upstream_factory_context;
  envoy::extensions::filters::http::composite::v3::ExecuteFilterAction config;
  TestUtility::loadFromYaml(yaml_string, config);
  Envoy::Http::Matching::HttpFilterActionContext action_context{
      .is_downstream_ = true,
      .stat_prefix_ = "test",
      .factory_context_ = factory_context,
      .upstream_factory_context_ = upstream_factory_context,
      .server_factory_context_ = server_factory_context,
  };
  ExecuteFilterActionFactory factory;
  auto action =
      factory.createAction(config, action_context, ProtobufMessage::getStrictValidationVisitor());

  EXPECT_EQ("actionName", action->getTyped<ExecuteFilterAction>().actionName());
}

TEST_F(FilterTest, FilterStateShouldBeUpdatedWithTheMatchingActionForTypedConfig) {
  const std::string yaml_string = R"EOF(
      typed_config:
        name: actionName
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.http.fault.v3.HTTPFault
          abort:
            http_status: 503
            percentage:
              numerator: 0
              denominator: HUNDRED
)EOF";

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context;
  testing::NiceMock<Server::Configuration::MockUpstreamFactoryContext> upstream_factory_context;
  envoy::extensions::filters::http::composite::v3::ExecuteFilterAction config;
  TestUtility::loadFromYaml(yaml_string, config);
  Envoy::Http::Matching::HttpFilterActionContext action_context{
      .is_downstream_ = true,
      .stat_prefix_ = "test",
      .factory_context_ = factory_context,
      .upstream_factory_context_ = upstream_factory_context,
      .server_factory_context_ = server_factory_context,
  };
  ExecuteFilterActionFactory factory;
  auto action =
      factory.createAction(config, action_context, ProtobufMessage::getStrictValidationVisitor());

  EXPECT_EQ("actionName", action->getTyped<ExecuteFilterAction>().actionName());
}

TEST_F(FilterTest, FilterStateShouldBeUpdatedWithTheMatchingAction) {
  auto stream_filter = std::make_shared<Http::MockStreamEncoderFilter>();
  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(encoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(encoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  filter_state->setData(MatchedActionsFilterStateKey,
                        std::make_shared<MatchedActionInfo>("rootFilterName", "oldActionName"),
                        StreamInfo::FilterState::LifeSpan::FilterChain);

  Http::FilterFactoryCb factory_callback = [&](Http::FilterChainFactoryCallbacks& cb) {
    cb.addStreamEncoderFilter(stream_filter);
  };

  EXPECT_CALL(*stream_filter, setEncoderFilterCallbacks(_));
  ExecuteFilterAction action([&]() -> OptRef<Http::FilterFactoryCb> { return factory_callback; },
                             "actionName", std::nullopt, context_.runtime_loader_);
  EXPECT_CALL(success_counter_, inc());
  filter_.onMatchCallback(action);

  expectFilterStateInfo(filter_state);

  EXPECT_CALL(*stream_filter, onStreamComplete());
  EXPECT_CALL(*stream_filter, onDestroy());
  filter_.onStreamComplete();
  filter_.onDestroy();
}

TEST_F(FilterTest, MatchingActionShouldNotCollitionWithOtherRootFilter) {
  auto stream_filter = std::make_shared<Http::MockStreamEncoderFilter>();
  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(encoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(encoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  filter_state->setData(MatchedActionsFilterStateKey,
                        std::make_shared<MatchedActionInfo>("otherRootFilterName", "anyActionName"),
                        StreamInfo::FilterState::LifeSpan::FilterChain);

  Http::FilterFactoryCb factory_callback = [&](Http::FilterChainFactoryCallbacks& cb) {
    cb.addStreamEncoderFilter(stream_filter);
  };

  EXPECT_CALL(*stream_filter, setEncoderFilterCallbacks(_));
  ExecuteFilterAction action([&]() -> OptRef<Http::FilterFactoryCb> { return factory_callback; },
                             "actionName", std::nullopt, context_.runtime_loader_);
  EXPECT_CALL(success_counter_, inc());
  filter_.onMatchCallback(action);

  auto* info = filter_state->getDataMutable<MatchedActionInfo>(MatchedActionsFilterStateKey);
  EXPECT_NE(nullptr, info);
  Protobuf::Struct expected;
  auto& fields = *expected.mutable_fields();
  fields["otherRootFilterName"] = ValueUtil::stringValue("anyActionName");
  fields["rootFilterName"] = ValueUtil::stringValue("actionName");
  EXPECT_TRUE(MessageDifferencer::Equals(expected, *(info->serializeAsProto())));

  EXPECT_CALL(*stream_filter, onStreamComplete());
  EXPECT_CALL(*stream_filter, onDestroy());
  filter_.onStreamComplete();
  filter_.onDestroy();
}

class UpstreamFilterTest : public CompositeFilterTest {
public:
  UpstreamFilterTest() : CompositeFilterTest(true) {}
};

TEST_F(UpstreamFilterTest, StreamEncoderFilterDelegationUpstream) {
  auto stream_filter = std::make_shared<Http::MockStreamEncoderFilter>();
  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(encoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(encoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  Http::FilterFactoryCb factory_callback = [&](Http::FilterChainFactoryCallbacks& cb) {
    cb.addStreamEncoderFilter(stream_filter);
  };

  EXPECT_CALL(*stream_filter, setEncoderFilterCallbacks(_));
  ExecuteFilterAction action([&]() -> OptRef<Http::FilterFactoryCb> { return factory_callback; },
                             "actionName", std::nullopt, context_.runtime_loader_);
  EXPECT_CALL(success_counter_, inc());
  filter_.onMatchCallback(action);

  auto* info = filter_state->getDataMutable<MatchedActionInfo>(MatchedActionsFilterStateKey);
  EXPECT_EQ(nullptr, info);

  doAllDecodingCallbacks();
  expectDelegatedEncoding(*stream_filter);
  doAllEncodingCallbacks();

  EXPECT_CALL(*stream_filter, onStreamComplete());
  EXPECT_CALL(*stream_filter, onDestroy());
  filter_.onStreamComplete();
  filter_.onDestroy();
}

// Test that a filter chain with multiple filters executes decode operations in order.
TEST_F(FilterTest, FilterChainDecodeInOrder) {
  auto filter1 = std::make_shared<Http::MockStreamFilter>();
  auto filter2 = std::make_shared<Http::MockStreamFilter>();

  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  FilterFactoryCbList filter_factories;
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter1); });
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter2); });

  EXPECT_CALL(*filter1, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter1, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());

  ExecuteFilterAction action(std::move(filter_factories), "filter_chain", std::nullopt,
                             context_.runtime_loader_);
  filter_.onMatchCallback(action);

  // Verify filter state is set.
  auto* info = filter_state->getDataMutable<MatchedActionInfo>(MatchedActionsFilterStateKey);
  EXPECT_NE(nullptr, info);

  // Verify decode order where filter1 should be called before filter2.
  testing::InSequence seq;
  EXPECT_CALL(*filter1, decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter2, decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));

  filter_.decodeHeaders(default_request_headers_, false);

  EXPECT_CALL(*filter1, onDestroy());
  EXPECT_CALL(*filter2, onDestroy());
  filter_.onDestroy();
}

// Test that a filter chain with multiple filters executes encode operations in reverse order.
TEST_F(FilterTest, FilterChainEncodeInReverseOrder) {
  auto filter1 = std::make_shared<Http::MockStreamFilter>();
  auto filter2 = std::make_shared<Http::MockStreamFilter>();

  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  FilterFactoryCbList filter_factories;
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter1); });
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter2); });

  EXPECT_CALL(*filter1, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter1, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());

  ExecuteFilterAction action(std::move(filter_factories), "filter_chain", std::nullopt,
                             context_.runtime_loader_);
  filter_.onMatchCallback(action);

  // Verify encode order where filter2 should be called before filter1 i.e. in reverse order.
  testing::InSequence seq;
  EXPECT_CALL(*filter2, encodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter1, encodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));

  filter_.encodeHeaders(default_response_headers_, false);

  EXPECT_CALL(*filter1, onDestroy());
  EXPECT_CALL(*filter2, onDestroy());
  filter_.onDestroy();
}

// Test that filter chain stops iteration when a filter returns StopIteration during decode.
TEST_F(FilterTest, FilterChainStopsIterationOnDecode) {
  auto filter1 = std::make_shared<Http::MockStreamFilter>();
  auto filter2 = std::make_shared<Http::MockStreamFilter>();

  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  FilterFactoryCbList filter_factories;
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter1); });
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter2); });

  EXPECT_CALL(*filter1, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter1, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());

  ExecuteFilterAction action(std::move(filter_factories), "filter_chain", std::nullopt,
                             context_.runtime_loader_);
  filter_.onMatchCallback(action);

  // filter1 returns StopIteration, so filter2 won't be called.
  EXPECT_CALL(*filter1, decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*filter2, decodeHeaders(_, _)).Times(0);

  auto status = filter_.decodeHeaders(default_request_headers_, false);
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, status);

  EXPECT_CALL(*filter1, onDestroy());
  EXPECT_CALL(*filter2, onDestroy());
  filter_.onDestroy();
}

// Delegates the stream to a filter chain of mock filters and records the callbacks the composite
// filter hands to each of them, so that a test can resume iteration from a given filter.
class FilterChainResumeTest : public FilterTest {
public:
  void delegateToFilterChain(size_t size) {
    ON_CALL(decoder_callbacks_, filterConfigName())
        .WillByDefault(testing::Return("rootFilterName"));
    ON_CALL(decoder_callbacks_.stream_info_, filterState())
        .WillByDefault(testing::ReturnRef(filter_state_));
    ON_CALL(decoder_callbacks_, modifyDecodingBuffer(_))
        .WillByDefault([this](std::function<void(Buffer::Instance&)> callback) {
          callback(*decoder_callbacks_.buffer_);
        });
    ON_CALL(encoder_callbacks_, modifyEncodingBuffer(_))
        .WillByDefault([this](std::function<void(Buffer::Instance&)> callback) {
          callback(*encoder_callbacks_.buffer_);
        });

    FilterFactoryCbList filter_factories;
    filters_.resize(size);
    sub_decoder_callbacks_.resize(size);
    sub_encoder_callbacks_.resize(size);
    for (size_t i = 0; i < size; ++i) {
      filters_[i] = std::make_shared<Http::MockStreamFilter>();
      EXPECT_CALL(*filters_[i], setDecoderFilterCallbacks(_))
          .WillOnce(SaveArgAddress(&sub_decoder_callbacks_[i]));
      EXPECT_CALL(*filters_[i], setEncoderFilterCallbacks(_))
          .WillOnce(SaveArgAddress(&sub_encoder_callbacks_[i]));
      filter_factories.push_back([filter = filters_[i]](Http::FilterChainFactoryCallbacks& cb) {
        cb.addStreamFilter(filter);
      });
    }
    EXPECT_CALL(success_counter_, inc());

    ExecuteFilterAction action(std::move(filter_factories), "filter_chain", std::nullopt,
                               context_.runtime_loader_);
    filter_.onMatchCallback(action);
  }

  void TearDown() override {
    for (auto& filter : filters_) {
      EXPECT_CALL(*filter, onDestroy());
    }
    filter_.onDestroy();
  }

  StreamInfo::FilterStateSharedPtr filter_state_{
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection)};
  std::vector<std::shared_ptr<Http::MockStreamFilter>> filters_;
  std::vector<Http::StreamDecoderFilterCallbacks*> sub_decoder_callbacks_;
  std::vector<Http::StreamEncoderFilterCallbacks*> sub_encoder_callbacks_;
};

// A filter that stops iteration on the request headers and later calls continueDecoding() hands
// the headers to the next filter in the chain, and the filter manager only continues past the
// composite filter once the whole chain has let the headers through.
TEST_F(FilterChainResumeTest, ContinueDecodingResumesRemainingFilters) {
  delegateToFilterChain(2);

  EXPECT_CALL(*filters_[0], decodeHeaders(HeaderMapEqualRef(&default_request_headers_), true))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*filters_[1], decodeHeaders(_, _)).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_.decodeHeaders(default_request_headers_, true));

  testing::InSequence seq;
  EXPECT_CALL(*filters_[1], decodeHeaders(HeaderMapEqualRef(&default_request_headers_), true))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  sub_decoder_callbacks_[0]->continueDecoding();
}

// The filter manager is not resumed while a later filter in the chain still holds the stream, and
// a continueDecoding() from a filter that did not stop iteration does not bypass that filter.
TEST_F(FilterChainResumeTest, ContinueDecodingWaitsForEveryStoppedFilter) {
  delegateToFilterChain(3);

  EXPECT_CALL(*filters_[0], decodeHeaders(_, true))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::StopIteration));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_.decodeHeaders(default_request_headers_, true));

  EXPECT_CALL(*filters_[1], decodeHeaders(_, true))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*filters_[2], decodeHeaders(_, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  sub_decoder_callbacks_[0]->continueDecoding();
  sub_decoder_callbacks_[0]->continueDecoding();
  sub_decoder_callbacks_[2]->continueDecoding();
  testing::Mock::VerifyAndClearExpectations(&decoder_callbacks_);

  testing::InSequence seq;
  EXPECT_CALL(*filters_[2], decodeHeaders(_, true))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  sub_decoder_callbacks_[1]->continueDecoding();
}

// A resumed filter that sends a local reply keeps the filter manager stopped.
TEST_F(FilterChainResumeTest, LocalReplyFromResumedFilterKeepsChainStopped) {
  delegateToFilterChain(2);

  EXPECT_CALL(*filters_[0], decodeHeaders(_, true))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::StopIteration));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_.decodeHeaders(default_request_headers_, true));

  EXPECT_CALL(*filters_[1], decodeHeaders(_, true)).WillOnce([this](Http::RequestHeaderMap&, bool) {
    sub_decoder_callbacks_[1]->sendLocalReply(Http::Code::Forbidden, "", nullptr, std::nullopt, "");
    return Http::FilterHeadersStatus::StopIteration;
  });
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Forbidden, _, _, _, _));
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  sub_decoder_callbacks_[0]->continueDecoding();
}

// The body buffered while a filter held the request is handed to the rest of the chain, after the
// headers, when that filter resumes.
TEST_F(FilterChainResumeTest, ContinueDecodingResumesBufferedBody) {
  delegateToFilterChain(2);

  EXPECT_CALL(*filters_[0], decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::StopIteration));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_.decodeHeaders(default_request_headers_, false));

  EXPECT_CALL(*filters_[0], decodeData(BufferString("body"), true))
      .WillOnce(testing::Return(Http::FilterDataStatus::StopIterationAndBuffer));
  EXPECT_CALL(*filters_[1], decodeData(_, _)).Times(0);
  Buffer::OwnedImpl body("body");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, filter_.decodeData(body, true));
  // The filter manager buffers the body for the composite filter.
  decoder_callbacks_.buffer_ = std::make_unique<Buffer::OwnedImpl>();
  decoder_callbacks_.buffer_->move(body);

  testing::InSequence seq;
  EXPECT_CALL(*filters_[1], decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  EXPECT_CALL(*filters_[1], decodeData(BufferString("body"), true))
      .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  sub_decoder_callbacks_[0]->continueDecoding();
}

// A filter that stops all iteration on the headers does not see the body until it resumes, and the
// body is buffered by the filter manager in the meantime.
TEST_F(FilterChainResumeTest, StopAllIterationHoldsBodyUntilFilterResumes) {
  delegateToFilterChain(2);

  EXPECT_CALL(*filters_[0], decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::StopAllIterationAndWatermark));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_.decodeHeaders(default_request_headers_, false));

  EXPECT_CALL(*filters_[0], decodeData(_, _)).Times(0);
  EXPECT_CALL(*filters_[1], decodeData(_, _)).Times(0);
  Buffer::OwnedImpl body("body");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_.decodeData(body, true));
  decoder_callbacks_.buffer_ = std::make_unique<Buffer::OwnedImpl>();
  decoder_callbacks_.buffer_->move(body);

  testing::InSequence seq;
  EXPECT_CALL(*filters_[1], decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  EXPECT_CALL(*filters_[0], decodeData(BufferString("body"), true))
      .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
  EXPECT_CALL(*filters_[1], decodeData(BufferString("body"), true))
      .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  sub_decoder_callbacks_[0]->continueDecoding();
}

// Returning Continue from decodeData() resumes a filter that stopped on the headers, as it does in
// the filter manager, so the rest of the chain sees the headers before the body.
TEST_F(FilterChainResumeTest, ContinueFromDecodeDataResumesRemainingFilters) {
  delegateToFilterChain(2);

  EXPECT_CALL(*filters_[0], decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::StopIteration));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_.decodeHeaders(default_request_headers_, false));

  testing::InSequence seq;
  EXPECT_CALL(*filters_[0], decodeData(BufferString("body"), true))
      .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
  EXPECT_CALL(*filters_[1], decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  EXPECT_CALL(*filters_[1], decodeData(BufferString("body"), true))
      .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  Buffer::OwnedImpl body("body");
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_.decodeData(body, true));
}

TEST_F(FilterChainResumeTest, ContinueDecodingResumesTrailers) {
  delegateToFilterChain(2);

  EXPECT_CALL(*filters_[0], decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  EXPECT_CALL(*filters_[1], decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue,
            filter_.decodeHeaders(default_request_headers_, false));

  EXPECT_CALL(*filters_[0], decodeTrailers(HeaderMapEqualRef(&default_request_trailers_)))
      .WillOnce(testing::Return(Http::FilterTrailersStatus::StopIteration));
  EXPECT_CALL(*filters_[1], decodeTrailers(_)).Times(0);
  EXPECT_EQ(Http::FilterTrailersStatus::StopIteration,
            filter_.decodeTrailers(default_request_trailers_));

  testing::InSequence seq;
  EXPECT_CALL(*filters_[1], decodeTrailers(HeaderMapEqualRef(&default_request_trailers_)))
      .WillOnce(testing::Return(Http::FilterTrailersStatus::Continue));
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  sub_decoder_callbacks_[0]->continueDecoding();
}

// Encoding runs the chain in reverse, so the filter that resumes is the last one in the chain and
// the response headers go on to the filters before it.
TEST_F(FilterChainResumeTest, ContinueEncodingResumesRemainingFilters) {
  delegateToFilterChain(2);

  EXPECT_CALL(*filters_[1], encodeHeaders(HeaderMapEqualRef(&default_response_headers_), true))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*filters_[0], encodeHeaders(_, _)).Times(0);
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_.encodeHeaders(default_response_headers_, true));

  testing::InSequence seq;
  EXPECT_CALL(*filters_[0], encodeHeaders(HeaderMapEqualRef(&default_response_headers_), true))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  EXPECT_CALL(encoder_callbacks_, continueEncoding());
  sub_encoder_callbacks_[1]->continueEncoding();
}

TEST_F(FilterChainResumeTest, ContinueEncodingResumesBufferedBody) {
  delegateToFilterChain(2);

  EXPECT_CALL(*filters_[1], encodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::StopIteration));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_.encodeHeaders(default_response_headers_, false));

  EXPECT_CALL(*filters_[1], encodeData(BufferString("body"), true))
      .WillOnce(testing::Return(Http::FilterDataStatus::StopIterationAndBuffer));
  EXPECT_CALL(*filters_[0], encodeData(_, _)).Times(0);
  Buffer::OwnedImpl body("body");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, filter_.encodeData(body, true));
  encoder_callbacks_.buffer_ = std::make_unique<Buffer::OwnedImpl>();
  encoder_callbacks_.buffer_->move(body);

  testing::InSequence seq;
  EXPECT_CALL(*filters_[0], encodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  EXPECT_CALL(*filters_[0], encodeData(BufferString("body"), true))
      .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
  EXPECT_CALL(encoder_callbacks_, continueEncoding());
  sub_encoder_callbacks_[1]->continueEncoding();
}

// Calls every Http::StreamFilterCallbacks method on `callbacks` and expects each to reach `parent`.
template <class MockCallbacks>
void expectStreamFilterCallbacksForwarded(MockCallbacks& parent,
                                          Http::StreamFilterCallbacks& callbacks) {
  EXPECT_CALL(parent, connection());
  callbacks.connection();
  EXPECT_EQ(&parent.dispatcher_, &callbacks.dispatcher());
  EXPECT_CALL(parent, resetStream(Http::StreamResetReason::LocalReset, "reason"));
  callbacks.resetStream(Http::StreamResetReason::LocalReset, "reason");
  EXPECT_EQ(parent.route_.get(), callbacks.route().ptr());
  EXPECT_EQ(parent.route_, callbacks.routeSharedPtr());
  EXPECT_EQ(parent.cluster_info_.get(), callbacks.clusterInfo().ptr());
  EXPECT_EQ(parent.cluster_info_, callbacks.clusterInfoSharedPtr());
  EXPECT_CALL(parent, streamId()).WillOnce(testing::Return(42));
  EXPECT_EQ(42, callbacks.streamId());
  EXPECT_EQ(&parent.stream_info_, &callbacks.streamInfo());
  EXPECT_EQ(&parent.active_span_, &callbacks.activeSpan());
  EXPECT_EQ(&parent.tracing_config_, callbacks.tracingConfig().ptr());
  EXPECT_EQ(&parent.scope_, &callbacks.scope());
  ScopeTrackedObjectStack tracked_object_stack;
  EXPECT_CALL(parent, restoreContextOnContinue(testing::Ref(tracked_object_stack)));
  callbacks.restoreContextOnContinue(tracked_object_stack);
  EXPECT_CALL(parent, resetIdleTimer());
  callbacks.resetIdleTimer();
  EXPECT_CALL(parent, mostSpecificPerFilterConfig()).WillOnce(testing::Return(nullptr));
  EXPECT_EQ(nullptr, callbacks.mostSpecificPerFilterConfig());
  EXPECT_CALL(parent, perFilterConfigs());
  callbacks.perFilterConfigs();
  EXPECT_CALL(parent, http1StreamEncoderOptions());
  callbacks.http1StreamEncoderOptions();
  EXPECT_CALL(parent, upstreamCallbacks());
  callbacks.upstreamCallbacks();
  EXPECT_EQ(&parent.downstream_callbacks_, callbacks.downstreamCallbacks().ptr());
  EXPECT_CALL(parent, filterConfigName()).WillOnce(testing::Return("rootFilterName"));
  EXPECT_EQ("rootFilterName", callbacks.filterConfigName());
  EXPECT_CALL(parent, requestHeaders());
  callbacks.requestHeaders();
  EXPECT_CALL(parent, requestTrailers());
  callbacks.requestTrailers();
  EXPECT_CALL(parent, informationalHeaders());
  callbacks.informationalHeaders();
  EXPECT_CALL(parent, responseHeaders());
  callbacks.responseHeaders();
  EXPECT_CALL(parent, responseTrailers());
  callbacks.responseTrailers();
  EXPECT_CALL(parent, setBufferLimit(1024));
  callbacks.setBufferLimit(1024);
  EXPECT_CALL(parent, bufferLimit()).WillOnce(testing::Return(1024));
  EXPECT_EQ(1024, callbacks.bufferLimit());
}

// Every callback other than continueDecoding()/continueEncoding() reaches the composite filter's
// own callbacks.
TEST_F(FilterChainResumeTest, SubFilterCallbacksForwardToCompositeCallbacks) {
  delegateToFilterChain(1);
  Http::StreamDecoderFilterCallbacks& decoder = *sub_decoder_callbacks_[0];
  Http::StreamEncoderFilterCallbacks& encoder = *sub_encoder_callbacks_[0];

  expectStreamFilterCallbacksForwarded(decoder_callbacks_, decoder);
  expectStreamFilterCallbacksForwarded(encoder_callbacks_, encoder);

  Buffer::OwnedImpl data("data");
  EXPECT_FALSE(decoder.webTransportSession().has_value());
  EXPECT_CALL(decoder_callbacks_, decodingBuffer()).WillOnce(testing::Return(&data));
  EXPECT_EQ(&data, decoder.decodingBuffer());
  EXPECT_CALL(decoder_callbacks_, modifyDecodingBuffer(_)).WillOnce(testing::Return());
  decoder.modifyDecodingBuffer([](Buffer::Instance&) {});
  EXPECT_CALL(decoder_callbacks_, addDecodedData(testing::Ref(data), true));
  decoder.addDecodedData(data, true);
  EXPECT_CALL(decoder_callbacks_, injectDecodedDataToFilterChain(testing::Ref(data), true));
  decoder.injectDecodedDataToFilterChain(data, true);
  EXPECT_CALL(decoder_callbacks_, injectDecodedHeadersToFilterChain(true));
  decoder.injectDecodedHeadersToFilterChain(true);
  EXPECT_CALL(decoder_callbacks_, addDecodedTrailers())
      .WillOnce(testing::ReturnRef(default_request_trailers_));
  EXPECT_EQ(&default_request_trailers_, &decoder.addDecodedTrailers());
  EXPECT_CALL(decoder_callbacks_, sendLocalReply(Http::Code::Forbidden, "body", _, _, "details"))
      .WillOnce(testing::Return());
  decoder.sendLocalReply(Http::Code::Forbidden, "body", nullptr, std::nullopt, "details");
  EXPECT_CALL(decoder_callbacks_, sendGoAwayAndClose(true));
  decoder.sendGoAwayAndClose(true);
  Http::MetadataMapVector metadata_map_vector;
  EXPECT_CALL(decoder_callbacks_, addDecodedMetadata())
      .WillOnce(testing::ReturnRef(metadata_map_vector));
  EXPECT_EQ(&metadata_map_vector, &decoder.addDecodedMetadata());
  EXPECT_CALL(decoder_callbacks_, encode1xxHeaders_(_));
  decoder.encode1xxHeaders(Http::ResponseHeaderMapImpl::create());
  EXPECT_CALL(decoder_callbacks_, encodeHeaders_(_, true));
  decoder.encodeHeaders(Http::ResponseHeaderMapImpl::create(), true, "details");
  EXPECT_CALL(decoder_callbacks_, encodeData(testing::Ref(data), true));
  decoder.encodeData(data, true);
  EXPECT_CALL(decoder_callbacks_, encodeTrailers_(_));
  decoder.encodeTrailers(Http::ResponseTrailerMapImpl::create());
  EXPECT_CALL(decoder_callbacks_, encodeMetadata_(_));
  decoder.encodeMetadata(std::make_unique<Http::MetadataMap>());
  EXPECT_CALL(decoder_callbacks_, onDecoderFilterAboveWriteBufferHighWatermark());
  decoder.onDecoderFilterAboveWriteBufferHighWatermark();
  EXPECT_CALL(decoder_callbacks_, onDecoderFilterBelowWriteBufferLowWatermark());
  decoder.onDecoderFilterBelowWriteBufferLowWatermark();
  testing::NiceMock<Http::MockDownstreamWatermarkCallbacks> downstream_watermark_callbacks;
  EXPECT_CALL(decoder_callbacks_,
              addDownstreamWatermarkCallbacks(testing::Ref(downstream_watermark_callbacks)));
  decoder.addDownstreamWatermarkCallbacks(downstream_watermark_callbacks);
  EXPECT_CALL(decoder_callbacks_,
              removeDownstreamWatermarkCallbacks(testing::Ref(downstream_watermark_callbacks)));
  decoder.removeDownstreamWatermarkCallbacks(downstream_watermark_callbacks);
  testing::NiceMock<Http::MockUpstreamWatermarkCallbacks> upstream_watermark_callbacks;
  EXPECT_CALL(decoder_callbacks_,
              addUpstreamWatermarkCallbacks(testing::Ref(upstream_watermark_callbacks)));
  decoder.addUpstreamWatermarkCallbacks(upstream_watermark_callbacks);
  EXPECT_CALL(decoder_callbacks_,
              removeUpstreamWatermarkCallbacks(testing::Ref(upstream_watermark_callbacks)));
  decoder.removeUpstreamWatermarkCallbacks(upstream_watermark_callbacks);
  EXPECT_CALL(decoder_callbacks_, account());
  decoder.account();
  EXPECT_CALL(decoder_callbacks_, recreateStream(nullptr)).WillOnce(testing::Return(true));
  EXPECT_TRUE(decoder.recreateStream(nullptr));
  auto socket_options = std::make_shared<Network::Socket::Options>();
  EXPECT_CALL(decoder_callbacks_, addUpstreamSocketOptions(socket_options));
  decoder.addUpstreamSocketOptions(socket_options);
  EXPECT_CALL(decoder_callbacks_, getUpstreamSocketOptions())
      .WillOnce(testing::Return(socket_options));
  EXPECT_EQ(socket_options, decoder.getUpstreamSocketOptions());
  EXPECT_CALL(decoder_callbacks_, setUpstreamOverrideHost(_));
  decoder.setUpstreamOverrideHost({"10.0.0.1:80", true});
  EXPECT_CALL(decoder_callbacks_, upstreamOverrideHost());
  decoder.upstreamOverrideHost();
  EXPECT_CALL(decoder_callbacks_, shouldLoadShed()).WillOnce(testing::Return(true));
  EXPECT_TRUE(decoder.shouldLoadShed());

  EXPECT_CALL(encoder_callbacks_, encodingBuffer()).WillOnce(testing::Return(&data));
  EXPECT_EQ(&data, encoder.encodingBuffer());
  EXPECT_CALL(encoder_callbacks_, modifyEncodingBuffer(_)).WillOnce(testing::Return());
  encoder.modifyEncodingBuffer([](Buffer::Instance&) {});
  EXPECT_CALL(encoder_callbacks_, addEncodedData(testing::Ref(data), true));
  encoder.addEncodedData(data, true);
  EXPECT_CALL(encoder_callbacks_, injectEncodedDataToFilterChain(testing::Ref(data), true));
  encoder.injectEncodedDataToFilterChain(data, true);
  EXPECT_CALL(encoder_callbacks_, injectEncodedHeadersToFilterChain(true));
  encoder.injectEncodedHeadersToFilterChain(true);
  EXPECT_CALL(encoder_callbacks_, addEncodedTrailers())
      .WillOnce(testing::ReturnRef(default_response_trailers_));
  EXPECT_EQ(&default_response_trailers_, &encoder.addEncodedTrailers());
  EXPECT_CALL(encoder_callbacks_, addEncodedMetadata(_));
  encoder.addEncodedMetadata(std::make_unique<Http::MetadataMap>());
  EXPECT_CALL(encoder_callbacks_, sendLocalReply(Http::Code::Forbidden, "body", _, _, "details"));
  encoder.sendLocalReply(Http::Code::Forbidden, "body", nullptr, std::nullopt, "details");
  EXPECT_CALL(encoder_callbacks_, onEncoderFilterAboveWriteBufferHighWatermark());
  encoder.onEncoderFilterAboveWriteBufferHighWatermark();
  EXPECT_CALL(encoder_callbacks_, onEncoderFilterBelowWriteBufferLowWatermark());
  encoder.onEncoderFilterBelowWriteBufferLowWatermark();
}

// With the runtime guard disabled, every filter in the chain is handed the composite filter's own
// callbacks and the chain returns at the first filter that stops iteration.
TEST_F(FilterChainResumeTest, RuntimeGuardDisabledHandsCompositeCallbacksToChain) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.composite_filter_chain_resume_iteration", "false"}});
  delegateToFilterChain(2);

  EXPECT_EQ(&decoder_callbacks_, sub_decoder_callbacks_[0]);
  EXPECT_EQ(&decoder_callbacks_, sub_decoder_callbacks_[1]);
  EXPECT_EQ(&encoder_callbacks_, sub_encoder_callbacks_[0]);
  EXPECT_EQ(&encoder_callbacks_, sub_encoder_callbacks_[1]);

  Buffer::OwnedImpl data("data");
  {
    testing::InSequence seq;
    EXPECT_CALL(*filters_[0], decodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
    EXPECT_CALL(*filters_[1], decodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
    EXPECT_CALL(*filters_[0], decodeData(_, false))
        .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
    EXPECT_CALL(*filters_[1], decodeData(_, false))
        .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
    EXPECT_CALL(*filters_[0], decodeTrailers(_))
        .WillOnce(testing::Return(Http::FilterTrailersStatus::Continue));
    EXPECT_CALL(*filters_[1], decodeTrailers(_))
        .WillOnce(testing::Return(Http::FilterTrailersStatus::Continue));
    EXPECT_CALL(*filters_[1], encodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
    EXPECT_CALL(*filters_[0], encodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
    EXPECT_CALL(*filters_[1], encodeData(_, false))
        .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
    EXPECT_CALL(*filters_[0], encodeData(_, false))
        .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
    EXPECT_CALL(*filters_[1], encodeTrailers(_))
        .WillOnce(testing::Return(Http::FilterTrailersStatus::Continue));
    EXPECT_CALL(*filters_[0], encodeTrailers(_))
        .WillOnce(testing::Return(Http::FilterTrailersStatus::Continue));
  }
  EXPECT_EQ(Http::FilterHeadersStatus::Continue,
            filter_.decodeHeaders(default_request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_.decodeData(data, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue,
            filter_.decodeTrailers(default_request_trailers_));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue,
            filter_.encodeHeaders(default_response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_.encodeData(data, false));
  EXPECT_EQ(Http::FilterTrailersStatus::Continue,
            filter_.encodeTrailers(default_response_trailers_));

  EXPECT_CALL(*filters_[0], decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::StopAllIterationAndBuffer));
  EXPECT_CALL(*filters_[0], decodeData(_, false))
      .WillOnce(testing::Return(Http::FilterDataStatus::StopIterationAndBuffer));
  EXPECT_CALL(*filters_[0], decodeTrailers(_))
      .WillOnce(testing::Return(Http::FilterTrailersStatus::StopIteration));
  EXPECT_CALL(*filters_[1], encodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*filters_[1], encodeData(_, false))
      .WillOnce(testing::Return(Http::FilterDataStatus::StopIterationNoBuffer));
  EXPECT_CALL(*filters_[1], encodeTrailers(_))
      .WillOnce(testing::Return(Http::FilterTrailersStatus::StopIteration));
  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndBuffer,
            filter_.decodeHeaders(default_request_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, filter_.decodeData(data, false));
  EXPECT_EQ(Http::FilterTrailersStatus::StopIteration,
            filter_.decodeTrailers(default_request_trailers_));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_.encodeHeaders(default_response_headers_, false));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_.encodeData(data, false));
  EXPECT_EQ(Http::FilterTrailersStatus::StopIteration,
            filter_.encodeTrailers(default_response_trailers_));
}

// A filter that continues without ending the stream on header-only headers turns them into headers
// and body for the rest of the chain and for the filter manager.
TEST_F(FilterChainResumeTest, ContinueAndDontEndStreamIsPassedOn) {
  delegateToFilterChain(2);

  testing::InSequence seq;
  EXPECT_CALL(*filters_[0], decodeHeaders(_, true))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::ContinueAndDontEndStream));
  EXPECT_CALL(*filters_[1], decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  EXPECT_EQ(Http::FilterHeadersStatus::ContinueAndDontEndStream,
            filter_.decodeHeaders(default_request_headers_, true));
}

// A filter that stopped all iteration with StopAllIterationAndBuffer sees neither the body nor the
// trailers until it resumes, and then gets both before the filters after it do.
TEST_F(FilterChainResumeTest, StopAllIterationHoldsBodyAndTrailersUntilFilterResumes) {
  delegateToFilterChain(2);

  EXPECT_CALL(*filters_[0], decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::StopAllIterationAndBuffer));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_.decodeHeaders(default_request_headers_, false));

  EXPECT_CALL(*filters_[0], decodeData(_, _)).Times(0);
  EXPECT_CALL(*filters_[0], decodeTrailers(_)).Times(0);
  Buffer::OwnedImpl body("body");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, filter_.decodeData(body, false));
  decoder_callbacks_.buffer_ = std::make_unique<Buffer::OwnedImpl>();
  decoder_callbacks_.buffer_->move(body);
  EXPECT_EQ(Http::FilterTrailersStatus::StopIteration,
            filter_.decodeTrailers(default_request_trailers_));

  testing::InSequence seq;
  EXPECT_CALL(*filters_[1], decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  EXPECT_CALL(*filters_[0], decodeData(BufferString("body"), false))
      .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
  EXPECT_CALL(*filters_[1], decodeData(BufferString("body"), false))
      .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
  EXPECT_CALL(*filters_[0], decodeTrailers(HeaderMapEqualRef(&default_request_trailers_)))
      .WillOnce(testing::Return(Http::FilterTrailersStatus::Continue));
  EXPECT_CALL(*filters_[1], decodeTrailers(HeaderMapEqualRef(&default_request_trailers_)))
      .WillOnce(testing::Return(Http::FilterTrailersStatus::Continue));
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  sub_decoder_callbacks_[0]->continueDecoding();
}

// A filter that consumes the body it stopped on leaves nothing for the rest of the chain.
TEST_F(FilterChainResumeTest, ContinueDecodingAfterStopIterationNoBuffer) {
  delegateToFilterChain(2);

  EXPECT_CALL(*filters_[0], decodeData(_, true))
      .WillOnce(testing::Return(Http::FilterDataStatus::StopIterationNoBuffer));
  EXPECT_CALL(*filters_[1], decodeData(_, _)).Times(0);
  Buffer::OwnedImpl body("body");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, filter_.decodeData(body, true));

  EXPECT_CALL(decoder_callbacks_, modifyDecodingBuffer(_)).Times(0);
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  sub_decoder_callbacks_[0]->continueDecoding();
}

// When the filter manager has no buffered body for the chain, a resumed filter has none to hand on.
TEST_F(FilterChainResumeTest, ContinueDecodingWithoutBufferedBody) {
  delegateToFilterChain(2);

  EXPECT_CALL(*filters_[0], decodeData(_, true))
      .WillOnce(testing::Return(Http::FilterDataStatus::StopIterationAndBuffer));
  Buffer::OwnedImpl body("body");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, filter_.decodeData(body, true));

  EXPECT_CALL(*filters_[1], decodeData(_, _)).Times(0);
  EXPECT_CALL(decoder_callbacks_, modifyDecodingBuffer(_)).Times(0);
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  sub_decoder_callbacks_[0]->continueDecoding();
}

// When the filter manager hands its buffered body to the chain again from its start, the chain does
// not also hand it on as body held back by the filter that buffered it.
TEST_F(FilterChainResumeTest, BufferedBodyHandedToChainAgainIsNotRepeated) {
  delegateToFilterChain(2);

  EXPECT_CALL(*filters_[0], decodeData(BufferString("body"), true))
      .WillOnce(testing::Return(Http::FilterDataStatus::StopIterationAndBuffer))
      .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
  decoder_callbacks_.buffer_ = std::make_unique<Buffer::OwnedImpl>("body");
  Buffer::OwnedImpl body("body");
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, filter_.decodeData(body, true));

  EXPECT_CALL(decoder_callbacks_, modifyDecodingBuffer(_)).Times(0);
  EXPECT_CALL(*filters_[1], decodeData(BufferString("body"), true))
      .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
  EXPECT_EQ(Http::FilterDataStatus::Continue,
            filter_.decodeData(*decoder_callbacks_.buffer_, true));
}

// Returning Continue from decodeTrailers() resumes a filter that stopped on the headers.
TEST_F(FilterChainResumeTest, ContinueFromDecodeTrailersResumesRemainingFilters) {
  delegateToFilterChain(2);

  EXPECT_CALL(*filters_[0], decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::StopIteration));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration,
            filter_.decodeHeaders(default_request_headers_, false));

  testing::InSequence seq;
  EXPECT_CALL(*filters_[0], decodeTrailers(_))
      .WillOnce(testing::Return(Http::FilterTrailersStatus::Continue));
  EXPECT_CALL(*filters_[1], decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  EXPECT_CALL(*filters_[1], decodeTrailers(_))
      .WillOnce(testing::Return(Http::FilterTrailersStatus::Continue));
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  EXPECT_EQ(Http::FilterTrailersStatus::Continue,
            filter_.decodeTrailers(default_request_trailers_));
}

TEST_F(FilterChainResumeTest, ContinueEncodingResumesTrailers) {
  delegateToFilterChain(2);

  EXPECT_CALL(*filters_[1], encodeTrailers(HeaderMapEqualRef(&default_response_trailers_)))
      .WillOnce(testing::Return(Http::FilterTrailersStatus::StopIteration));
  EXPECT_CALL(*filters_[0], encodeTrailers(_)).Times(0);
  EXPECT_EQ(Http::FilterTrailersStatus::StopIteration,
            filter_.encodeTrailers(default_response_trailers_));

  testing::InSequence seq;
  EXPECT_CALL(*filters_[0], encodeTrailers(HeaderMapEqualRef(&default_response_trailers_)))
      .WillOnce(testing::Return(Http::FilterTrailersStatus::Continue));
  EXPECT_CALL(encoder_callbacks_, continueEncoding());
  sub_encoder_callbacks_[1]->continueEncoding();
}

// The chain does not hold back 1xx headers itself, so a filter that stopped them resumes the filter
// manager directly.
TEST_F(FilterChainResumeTest, ContinueEncodingAfterStopping1xxHeaders) {
  delegateToFilterChain(2);

  EXPECT_CALL(*filters_[1], encode1xxHeaders(_))
      .WillOnce(testing::Return(Http::Filter1xxHeadersStatus::StopIteration));
  EXPECT_EQ(Http::Filter1xxHeadersStatus::StopIteration,
            filter_.encode1xxHeaders(default_response_headers_));

  EXPECT_CALL(encoder_callbacks_, continueEncoding());
  sub_encoder_callbacks_[1]->continueEncoding();
}

// Test that filter chain properly handles mixed filter types i.e. decoder and encoder filters.
TEST_F(FilterTest, FilterChainWithMixedFilterTypes) {
  auto decoder_filter = std::make_shared<Http::MockStreamDecoderFilter>();
  auto encoder_filter = std::make_shared<Http::MockStreamEncoderFilter>();

  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  FilterFactoryCbList filter_factories;
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamDecoderFilter(decoder_filter); });
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamEncoderFilter(encoder_filter); });

  EXPECT_CALL(*decoder_filter, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*encoder_filter, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());

  ExecuteFilterAction action(std::move(filter_factories), "filter_chain", std::nullopt,
                             context_.runtime_loader_);
  filter_.onMatchCallback(action);

  // Decoder filter should receive decode calls and encoder filter should receive encode calls.
  EXPECT_CALL(*decoder_filter, decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));

  filter_.decodeHeaders(default_request_headers_, false);

  // Encoder filter should receive encode calls.
  EXPECT_CALL(*encoder_filter, encodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));

  filter_.encodeHeaders(default_response_headers_, false);

  EXPECT_CALL(*decoder_filter, onDestroy());
  EXPECT_CALL(*encoder_filter, onDestroy());
  filter_.onDestroy();
}

// Test that an empty filter chain succeeds but does nothing.
TEST_F(FilterTest, EmptyFilterChainSucceeds) {
  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  FilterFactoryCbList filter_factories; // Empty.

  // Empty filter chain should not call success counter since no filters were injected.
  EXPECT_CALL(success_counter_, inc()).Times(0);

  ExecuteFilterAction action(std::move(filter_factories), "filter_chain", std::nullopt,
                             context_.runtime_loader_);
  filter_.onMatchCallback(action);

  // No delegated filter, so all calls should return Continue.
  auto status = filter_.decodeHeaders(default_request_headers_, false);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, status);

  filter_.onDestroy();
}

// Test that filter chain with three filters executes in correct order.
TEST_F(FilterTest, FilterChainWithThreeFilters) {
  auto filter1 = std::make_shared<Http::MockStreamFilter>();
  auto filter2 = std::make_shared<Http::MockStreamFilter>();
  auto filter3 = std::make_shared<Http::MockStreamFilter>();

  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  FilterFactoryCbList filter_factories;
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter1); });
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter2); });
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter3); });

  EXPECT_CALL(*filter1, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter1, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter3, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter3, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());

  ExecuteFilterAction action(std::move(filter_factories), "filter_chain", std::nullopt,
                             context_.runtime_loader_);
  filter_.onMatchCallback(action);

  // Verify decode order where filter1 should be called before filter2 and filter3.
  {
    testing::InSequence seq;
    EXPECT_CALL(*filter1, decodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
    EXPECT_CALL(*filter2, decodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
    EXPECT_CALL(*filter3, decodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  }
  filter_.decodeHeaders(default_request_headers_, false);

  // Verify encode order where filter3 should be called before filter2 and filter1 i.e. in reverse
  // order.
  {
    testing::InSequence seq;
    EXPECT_CALL(*filter3, encodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
    EXPECT_CALL(*filter2, encodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
    EXPECT_CALL(*filter1, encodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  }
  filter_.encodeHeaders(default_response_headers_, false);

  EXPECT_CALL(*filter1, onDestroy());
  EXPECT_CALL(*filter2, onDestroy());
  EXPECT_CALL(*filter3, onDestroy());
  filter_.onDestroy();
}

// Test that filter chain with sampling respects the sample_percent configuration.
TEST_F(FilterTest, FilterChainWithSamplingSkipped) {
  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  FilterFactoryCbList filter_factories;
  filter_factories.push_back([](Http::FilterChainFactoryCallbacks& cb) {
    cb.addStreamFilter(std::make_shared<Http::MockStreamFilter>());
  });

  envoy::config::core::v3::RuntimeFractionalPercent sample_percent;
  sample_percent.mutable_default_value()->set_numerator(0);
  sample_percent.mutable_default_value()->set_denominator(
      envoy::type::v3::FractionalPercent::HUNDRED);

  // Sampling is disabled (0%), so filter chain should be skipped.
  EXPECT_CALL(context_.runtime_loader_.snapshot_,
              featureEnabled(_, testing::A<const envoy::type::v3::FractionalPercent&>()))
      .WillOnce(testing::Return(false));
  EXPECT_CALL(success_counter_, inc()).Times(0);

  ExecuteFilterAction action(std::move(filter_factories), "filter_chain", sample_percent,
                             context_.runtime_loader_);
  filter_.onMatchCallback(action);

  // No filter injected, so decode should return Continue i.e. filter chain should not be triggered.
  auto status = filter_.decodeHeaders(default_request_headers_, false);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, status);

  filter_.onDestroy();
}

// Test that isFilterChain() returns true for filter chain actions.
TEST(FilterChainActionTest, IsFilterChainReturnsTrue) {
  FilterFactoryCbList filter_factories;
  filter_factories.push_back([](Http::FilterChainFactoryCallbacks& cb) {
    cb.addStreamFilter(std::make_shared<Http::MockStreamFilter>());
  });

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  ExecuteFilterAction action(std::move(filter_factories), "filter_chain", std::nullopt,
                             context.runtime_loader_);

  EXPECT_TRUE(action.isFilterChain());
}

// Test that isFilterChain() returns false for single filter actions.
TEST(FilterChainActionTest, IsFilterChainReturnsFalse) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;
  Http::FilterFactoryCb callback = [](Http::FilterChainFactoryCallbacks&) {};

  ExecuteFilterAction action(
      [cb = std::move(callback)]() mutable -> OptRef<Http::FilterFactoryCb> { return cb; },
      "single_filter", std::nullopt, context.runtime_loader_);

  EXPECT_FALSE(action.isFilterChain());
}

// Test filter chain with all decode and encode operations.
TEST_F(FilterTest, FilterChainComprehensiveDecodeEncodeCoverage) {
  auto filter1 = std::make_shared<Http::MockStreamFilter>();
  auto filter2 = std::make_shared<Http::MockStreamFilter>();

  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  FilterFactoryCbList filter_factories;
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter1); });
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter2); });

  EXPECT_CALL(*filter1, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter1, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());

  ExecuteFilterAction action(std::move(filter_factories), "filter_chain", std::nullopt,
                             context_.runtime_loader_);
  filter_.onMatchCallback(action);

  // Test decodeHeaders.
  {
    testing::InSequence seq;
    EXPECT_CALL(*filter1, decodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
    EXPECT_CALL(*filter2, decodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  }
  filter_.decodeHeaders(default_request_headers_, false);

  // Test decodeData.
  {
    testing::InSequence seq;
    EXPECT_CALL(*filter1, decodeData(_, false))
        .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
    EXPECT_CALL(*filter2, decodeData(_, false))
        .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
  }
  Buffer::OwnedImpl decode_data("decode_data");
  filter_.decodeData(decode_data, false);

  // Test decodeTrailers. It covers DelegatedFilterChain::decodeTrailers.
  {
    testing::InSequence seq;
    EXPECT_CALL(*filter1, decodeTrailers(_))
        .WillOnce(testing::Return(Http::FilterTrailersStatus::Continue));
    EXPECT_CALL(*filter2, decodeTrailers(_))
        .WillOnce(testing::Return(Http::FilterTrailersStatus::Continue));
  }
  filter_.decodeTrailers(default_request_trailers_);

  // Test decodeMetadata. It covers DelegatedFilterChain::decodeMetadata.
  {
    testing::InSequence seq;
    EXPECT_CALL(*filter1, decodeMetadata(_))
        .WillOnce(testing::Return(Http::FilterMetadataStatus::Continue));
    EXPECT_CALL(*filter2, decodeMetadata(_))
        .WillOnce(testing::Return(Http::FilterMetadataStatus::Continue));
  }
  Http::MetadataMap metadata;
  filter_.decodeMetadata(metadata);

  // Test decodeComplete. It covers DelegatedFilterChain::decodeComplete.
  EXPECT_CALL(*filter1, decodeComplete());
  EXPECT_CALL(*filter2, decodeComplete());
  filter_.decodeComplete();

  // Test encode1xxHeaders. It covers DelegatedFilterChain::encode1xxHeaders (reverse order).
  {
    testing::InSequence seq;
    EXPECT_CALL(*filter2, encode1xxHeaders(_))
        .WillOnce(testing::Return(Http::Filter1xxHeadersStatus::Continue));
    EXPECT_CALL(*filter1, encode1xxHeaders(_))
        .WillOnce(testing::Return(Http::Filter1xxHeadersStatus::Continue));
  }
  filter_.encode1xxHeaders(default_response_headers_);

  // Test encodeHeaders in the reverse order.
  {
    testing::InSequence seq;
    EXPECT_CALL(*filter2, encodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
    EXPECT_CALL(*filter1, encodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  }
  filter_.encodeHeaders(default_response_headers_, false);

  // Test encodeData. It covers DelegatedFilterChain::encodeData in the reverse order.
  {
    testing::InSequence seq;
    EXPECT_CALL(*filter2, encodeData(_, false))
        .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
    EXPECT_CALL(*filter1, encodeData(_, false))
        .WillOnce(testing::Return(Http::FilterDataStatus::Continue));
  }
  Buffer::OwnedImpl encode_data("encode_data");
  filter_.encodeData(encode_data, false);

  // Test encodeTrailers. It covers DelegatedFilterChain::encodeTrailers in the reverse order.
  {
    testing::InSequence seq;
    EXPECT_CALL(*filter2, encodeTrailers(_))
        .WillOnce(testing::Return(Http::FilterTrailersStatus::Continue));
    EXPECT_CALL(*filter1, encodeTrailers(_))
        .WillOnce(testing::Return(Http::FilterTrailersStatus::Continue));
  }
  filter_.encodeTrailers(default_response_trailers_);

  // Test encodeMetadata. It covers DelegatedFilterChain::encodeMetadata in the reverse order.
  {
    testing::InSequence seq;
    EXPECT_CALL(*filter2, encodeMetadata(_))
        .WillOnce(testing::Return(Http::FilterMetadataStatus::Continue));
    EXPECT_CALL(*filter1, encodeMetadata(_))
        .WillOnce(testing::Return(Http::FilterMetadataStatus::Continue));
  }
  Http::MetadataMap encode_metadata;
  filter_.encodeMetadata(encode_metadata);

  // Test encodeComplete. It covers DelegatedFilterChain::encodeComplete in the reverse order.
  {
    testing::InSequence seq;
    EXPECT_CALL(*filter2, encodeComplete());
    EXPECT_CALL(*filter1, encodeComplete());
  }
  filter_.encodeComplete();

  // Test onStreamComplete. It covers DelegatedFilterChain::onStreamComplete.
  EXPECT_CALL(*filter1, onStreamComplete());
  EXPECT_CALL(*filter2, onStreamComplete());
  filter_.onStreamComplete();

  EXPECT_CALL(*filter1, onDestroy());
  EXPECT_CALL(*filter2, onDestroy());
  filter_.onDestroy();
}

// Test that DelegatedFilterChain stops iteration on non-Continue status for trailers.
TEST_F(FilterTest, FilterChainStopsIterationOnDecodeTrailers) {
  auto filter1 = std::make_shared<Http::MockStreamFilter>();
  auto filter2 = std::make_shared<Http::MockStreamFilter>();

  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  FilterFactoryCbList filter_factories;
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter1); });
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter2); });

  EXPECT_CALL(*filter1, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter1, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());

  ExecuteFilterAction action(std::move(filter_factories), "filter_chain", std::nullopt,
                             context_.runtime_loader_);
  filter_.onMatchCallback(action);

  // filter1 returns StopIteration on decodeTrailers, so filter2 should not be called.
  EXPECT_CALL(*filter1, decodeTrailers(_))
      .WillOnce(testing::Return(Http::FilterTrailersStatus::StopIteration));
  EXPECT_CALL(*filter2, decodeTrailers(_)).Times(0);

  auto status = filter_.decodeTrailers(default_request_trailers_);
  EXPECT_EQ(Http::FilterTrailersStatus::StopIteration, status);

  EXPECT_CALL(*filter1, onDestroy());
  EXPECT_CALL(*filter2, onDestroy());
  filter_.onDestroy();
}

// Test that DelegatedFilterChain stops iteration on non-Continue status for decodeMetadata.
TEST_F(FilterTest, FilterChainStopsIterationOnDecodeMetadata) {
  auto filter1 = std::make_shared<Http::MockStreamFilter>();
  auto filter2 = std::make_shared<Http::MockStreamFilter>();

  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  FilterFactoryCbList filter_factories;
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter1); });
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter2); });

  EXPECT_CALL(*filter1, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter1, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());

  ExecuteFilterAction action(std::move(filter_factories), "filter_chain", std::nullopt,
                             context_.runtime_loader_);
  filter_.onMatchCallback(action);

  // filter1 returns StopIterationNoBuffer on decodeMetadata, so filter2 should not be called.
  EXPECT_CALL(*filter1, decodeMetadata(_))
      .WillOnce(testing::Return(Http::FilterMetadataStatus::StopIterationForLocalReply));
  EXPECT_CALL(*filter2, decodeMetadata(_)).Times(0);

  Http::MetadataMap metadata;
  auto status = filter_.decodeMetadata(metadata);
  EXPECT_EQ(Http::FilterMetadataStatus::StopIterationForLocalReply, status);

  EXPECT_CALL(*filter1, onDestroy());
  EXPECT_CALL(*filter2, onDestroy());
  filter_.onDestroy();
}

// Test that DelegatedFilterChain stops iteration on non-Continue status for decodeData.
TEST_F(FilterTest, FilterChainStopsIterationOnDecodeData) {
  auto filter1 = std::make_shared<Http::MockStreamFilter>();
  auto filter2 = std::make_shared<Http::MockStreamFilter>();

  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  FilterFactoryCbList filter_factories;
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter1); });
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter2); });

  EXPECT_CALL(*filter1, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter1, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());

  ExecuteFilterAction action(std::move(filter_factories), "filter_chain", std::nullopt,
                             context_.runtime_loader_);
  filter_.onMatchCallback(action);

  // filter1 returns StopIterationAndBuffer on decodeData, so filter2 should not be called.
  EXPECT_CALL(*filter1, decodeData(_, false))
      .WillOnce(testing::Return(Http::FilterDataStatus::StopIterationAndBuffer));
  EXPECT_CALL(*filter2, decodeData(_, _)).Times(0);

  Buffer::OwnedImpl data("test_data");
  auto status = filter_.decodeData(data, false);
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, status);

  EXPECT_CALL(*filter1, onDestroy());
  EXPECT_CALL(*filter2, onDestroy());
  filter_.onDestroy();
}

// Test that DelegatedFilterChain stops iteration on non-Continue status for encode1xxHeaders.
TEST_F(FilterTest, FilterChainStopsIterationOnEncode1xxHeaders) {
  auto filter1 = std::make_shared<Http::MockStreamFilter>();
  auto filter2 = std::make_shared<Http::MockStreamFilter>();

  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  FilterFactoryCbList filter_factories;
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter1); });
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter2); });

  EXPECT_CALL(*filter1, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter1, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());

  ExecuteFilterAction action(std::move(filter_factories), "filter_chain", std::nullopt,
                             context_.runtime_loader_);
  filter_.onMatchCallback(action);

  // Encode operations are in reverse order. filter2 returns StopIteration, so filter1 should not
  // be called.
  EXPECT_CALL(*filter2, encode1xxHeaders(_))
      .WillOnce(testing::Return(Http::Filter1xxHeadersStatus::StopIteration));
  EXPECT_CALL(*filter1, encode1xxHeaders(_)).Times(0);

  auto status = filter_.encode1xxHeaders(default_response_headers_);
  EXPECT_EQ(Http::Filter1xxHeadersStatus::StopIteration, status);

  EXPECT_CALL(*filter1, onDestroy());
  EXPECT_CALL(*filter2, onDestroy());
  filter_.onDestroy();
}

// Test that DelegatedFilterChain stops iteration on non-Continue status for encodeData.
TEST_F(FilterTest, FilterChainStopsIterationOnEncodeData) {
  auto filter1 = std::make_shared<Http::MockStreamFilter>();
  auto filter2 = std::make_shared<Http::MockStreamFilter>();

  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  FilterFactoryCbList filter_factories;
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter1); });
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter2); });

  EXPECT_CALL(*filter1, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter1, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());

  ExecuteFilterAction action(std::move(filter_factories), "filter_chain", std::nullopt,
                             context_.runtime_loader_);
  filter_.onMatchCallback(action);

  // Encode operations are in reverse order. filter2 returns StopIterationAndBuffer, so filter1
  // should not be called.
  EXPECT_CALL(*filter2, encodeData(_, false))
      .WillOnce(testing::Return(Http::FilterDataStatus::StopIterationAndBuffer));
  EXPECT_CALL(*filter1, encodeData(_, _)).Times(0);

  Buffer::OwnedImpl data("test_data");
  auto status = filter_.encodeData(data, false);
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndBuffer, status);

  EXPECT_CALL(*filter1, onDestroy());
  EXPECT_CALL(*filter2, onDestroy());
  filter_.onDestroy();
}

// Test that DelegatedFilterChain stops iteration on non-Continue status for encodeTrailers.
TEST_F(FilterTest, FilterChainStopsIterationOnEncodeTrailers) {
  auto filter1 = std::make_shared<Http::MockStreamFilter>();
  auto filter2 = std::make_shared<Http::MockStreamFilter>();

  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  FilterFactoryCbList filter_factories;
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter1); });
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter2); });

  EXPECT_CALL(*filter1, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter1, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());

  ExecuteFilterAction action(std::move(filter_factories), "filter_chain", std::nullopt,
                             context_.runtime_loader_);
  filter_.onMatchCallback(action);

  // Encode operations are in reverse order. filter2 returns StopIteration, so filter1 should not
  // be called.
  EXPECT_CALL(*filter2, encodeTrailers(_))
      .WillOnce(testing::Return(Http::FilterTrailersStatus::StopIteration));
  EXPECT_CALL(*filter1, encodeTrailers(_)).Times(0);

  auto status = filter_.encodeTrailers(default_response_trailers_);
  EXPECT_EQ(Http::FilterTrailersStatus::StopIteration, status);

  EXPECT_CALL(*filter1, onDestroy());
  EXPECT_CALL(*filter2, onDestroy());
  filter_.onDestroy();
}

// Test that DelegatedFilterChain stops iteration on non-Continue status for encodeMetadata.
TEST_F(FilterTest, FilterChainStopsIterationOnEncodeMetadata) {
  auto filter1 = std::make_shared<Http::MockStreamFilter>();
  auto filter2 = std::make_shared<Http::MockStreamFilter>();

  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  FilterFactoryCbList filter_factories;
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter1); });
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter2); });

  EXPECT_CALL(*filter1, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter1, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());

  ExecuteFilterAction action(std::move(filter_factories), "filter_chain", std::nullopt,
                             context_.runtime_loader_);
  filter_.onMatchCallback(action);

  // Encode operations are in reverse order. filter2 returns StopIterationForLocalReply, so filter1
  // should not be called.
  EXPECT_CALL(*filter2, encodeMetadata(_))
      .WillOnce(testing::Return(Http::FilterMetadataStatus::StopIterationForLocalReply));
  EXPECT_CALL(*filter1, encodeMetadata(_)).Times(0);

  Http::MetadataMap metadata;
  auto status = filter_.encodeMetadata(metadata);
  EXPECT_EQ(Http::FilterMetadataStatus::StopIterationForLocalReply, status);

  EXPECT_CALL(*filter1, onDestroy());
  EXPECT_CALL(*filter2, onDestroy());
  filter_.onDestroy();
}

// Test empty filter chain configuration throws exception.
TEST(ConfigTest, TestEmptyFilterChainThrowsException) {
  const std::string yaml_string = R"EOF(
      filter_chain:
        typed_config: []
  )EOF";

  envoy::extensions::filters::http::composite::v3::ExecuteFilterAction config;
  TestUtility::loadFromYaml(yaml_string, config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context;
  Envoy::Http::Matching::HttpFilterActionContext action_context{
      .is_downstream_ = true,
      .stat_prefix_ = "test",
      .factory_context_ = factory_context,
      .upstream_factory_context_ = std::nullopt,
      .server_factory_context_ = server_factory_context,
  };
  ExecuteFilterActionFactory factory;
  EXPECT_THROW_WITH_MESSAGE(
      factory.createAction(config, action_context, ProtobufMessage::getStrictValidationVisitor()),
      EnvoyException, "filter_chain must contain at least one filter.");
}

// Test filter chain configuration for upstream filters.
TEST(ConfigTest, TestUpstreamFilterChainConfiguration) {
  const std::string yaml_string = R"EOF(
      filter_chain:
        typed_config:
          - name: set-response-code
            typed_config:
              "@type": type.googleapis.com/test.integration.filters.SetResponseCodeFilterConfigDual
              code: 403
  )EOF";

  envoy::extensions::filters::http::composite::v3::ExecuteFilterAction config;
  TestUtility::loadFromYaml(yaml_string, config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  testing::NiceMock<Server::Configuration::MockUpstreamFactoryContext> upstream_factory_context;
  Envoy::Http::Matching::HttpFilterActionContext action_context{
      .is_downstream_ = false,
      .stat_prefix_ = "test",
      .factory_context_ = std::nullopt,
      .upstream_factory_context_ = upstream_factory_context,
      .server_factory_context_ = server_factory_context,
  };
  ExecuteFilterActionFactory factory;
  auto action =
      factory.createAction(config, action_context, ProtobufMessage::getStrictValidationVisitor());

  EXPECT_TRUE(action->getTyped<ExecuteFilterAction>().isFilterChain());
  EXPECT_EQ("filter_chain", action->getTyped<ExecuteFilterAction>().actionName());
}

// Test filter chain configuration for upstream filters when upstream factory context is missing.
TEST(ConfigTest, TestUpstreamFilterChainNoUpstreamFactoryContext) {
  const std::string yaml_string = R"EOF(
      filter_chain:
        typed_config:
          - name: set-response-code
            typed_config:
              "@type": type.googleapis.com/test.integration.filters.SetResponseCodeFilterConfigDual
              code: 403
  )EOF";

  envoy::extensions::filters::http::composite::v3::ExecuteFilterAction config;
  TestUtility::loadFromYaml(yaml_string, config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  Envoy::Http::Matching::HttpFilterActionContext action_context{
      .is_downstream_ = false,
      .stat_prefix_ = "test",
      .factory_context_ = std::nullopt,
      .upstream_factory_context_ = std::nullopt,
      .server_factory_context_ = server_factory_context,
  };
  ExecuteFilterActionFactory factory;
  EXPECT_THROW_WITH_MESSAGE(
      factory.createAction(config, action_context, ProtobufMessage::getStrictValidationVisitor()),
      EnvoyException, "Failed to create upstream filter factory for filter 'set-response-code'");
}

// Test filter_chain_name creates a named filter chain lookup action.
TEST(ConfigTest, TestFilterChainNameCreatesLookupAction) {
  const std::string yaml_string = R"EOF(
      filter_chain_name: "my-chain"
  )EOF";

  envoy::extensions::filters::http::composite::v3::ExecuteFilterAction config;
  TestUtility::loadFromYaml(yaml_string, config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context;

  Envoy::Http::Matching::HttpFilterActionContext action_context{
      .is_downstream_ = true,
      .stat_prefix_ = "test",
      .factory_context_ = factory_context,
      .upstream_factory_context_ = std::nullopt,
      .server_factory_context_ = server_factory_context};
  ExecuteFilterActionFactory factory;
  auto action =
      factory.createAction(config, action_context, ProtobufMessage::getStrictValidationVisitor());

  // Action should be a named filter chain lookup, not a filter chain.
  EXPECT_TRUE(action->getTyped<ExecuteFilterAction>().isNamedFilterChainLookup());
  EXPECT_FALSE(action->getTyped<ExecuteFilterAction>().isFilterChain());
  EXPECT_EQ("my-chain", action->getTyped<ExecuteFilterAction>().filterChainName());
}

// Test filter_chain_name with sample_percent configuration.
TEST(ConfigTest, TestFilterChainNameWithSamplePercent) {
  const std::string yaml_string = R"EOF(
      filter_chain_name: "my-chain"
      sample_percent:
        default_value:
          numerator: 50
          denominator: HUNDRED
  )EOF";

  envoy::extensions::filters::http::composite::v3::ExecuteFilterAction config;
  TestUtility::loadFromYaml(yaml_string, config);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context;

  Envoy::Http::Matching::HttpFilterActionContext action_context{
      .is_downstream_ = true,
      .stat_prefix_ = "test",
      .factory_context_ = factory_context,
      .upstream_factory_context_ = std::nullopt,
      .server_factory_context_ = server_factory_context};
  ExecuteFilterActionFactory factory;
  auto action =
      factory.createAction(config, action_context, ProtobufMessage::getStrictValidationVisitor());

  EXPECT_TRUE(action->getTyped<ExecuteFilterAction>().isNamedFilterChainLookup());

  // Test sampling enabled.
  EXPECT_CALL(server_factory_context.runtime_loader_.snapshot_,
              featureEnabled(_, testing::A<const envoy::type::v3::FractionalPercent&>()))
      .WillOnce(testing::Return(false));
  EXPECT_TRUE(action->getTyped<ExecuteFilterAction>().actionSkip());
}

// Test filter chain (inline) with multiple filters is still working.
TEST_F(FilterTest, FilterChainWithMultipleFilters) {
  auto filter1 = std::make_shared<Http::MockStreamFilter>();
  auto filter2 = std::make_shared<Http::MockStreamFilter>();

  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  // Simulate filter factories from inline filter chain.
  FilterFactoryCbList filter_factories;
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter1); });
  filter_factories.push_back(
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter2); });

  EXPECT_CALL(*filter1, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter1, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());

  ExecuteFilterAction action(std::move(filter_factories), "filter_chain", std::nullopt,
                             context_.runtime_loader_);
  filter_.onMatchCallback(action);

  EXPECT_EQ("filter_chain", action.actionName());

  // Verify decode order where filter1 should be called before filter2.
  testing::InSequence seq;
  EXPECT_CALL(*filter1, decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter2, decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));

  filter_.decodeHeaders(default_request_headers_, false);

  EXPECT_CALL(*filter1, onDestroy());
  EXPECT_CALL(*filter2, onDestroy());
  filter_.onDestroy();
}

// A failing test filter factory used to exercise error paths in CompositeFilterFactory.
class FailingNamedFilterFactory : public Server::Configuration::NamedHttpFilterConfigFactory {
public:
  std::string name() const override { return "envoy.filters.http.test.fail_factory"; }
  std::string configType() { return "type.googleapis.com/google.protobuf.Struct"; }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }
  absl::StatusOr<Http::FilterFactoryCb>
  createFilterFactoryFromProto(const Protobuf::Message&, const std::string&,
                               Server::Configuration::FactoryContext&) override {
    return absl::InvalidArgumentError("boom");
  }
  absl::StatusOr<Http::FilterFactoryCb>
  createHttpFilterFactoryFromProto(const Protobuf::Message&,
                                   Server::Configuration::ServerFactoryContext&,
                                   Server::Configuration::ExtraFactoryContext&) override {
    return nullptr;
  }
};

TEST(ConfigTest, CompileNamedFilterChainsFailsOnEmptyChain) {
  envoy::extensions::filters::http::composite::v3::Composite composite_config;
  (*composite_config.mutable_named_filter_chains())["empty-chain"];
  // Leave typed_config empty to trigger the validation error.

  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context;
  CompositeFilterFactory factory;
  auto status_or_named =
      CompositeFilterFactory::compileNamedFilterChains(composite_config, "test.", factory_context);
  EXPECT_THAT(status_or_named,
              HasStatusMessage(testing::HasSubstr("must contain at least one filter")));
}

TEST(ConfigTest, CompileNamedFilterChainsFailsOnFactoryError) {
  envoy::extensions::filters::http::composite::v3::Composite composite_config;
  auto& chain = (*composite_config.mutable_named_filter_chains())["fail-chain"];
  auto* typed = chain.add_typed_config();
  typed->set_name("envoy.filters.http.test.fail_factory");
  Protobuf::Struct struct_config;
  std::ignore = typed->mutable_typed_config()->PackFrom(struct_config);

  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context;
  CompositeFilterFactory factory;
  FailingNamedFilterFactory failing_factory;
  Registry::InjectFactory<Server::Configuration::NamedHttpFilterConfigFactory> registration(
      failing_factory);
  auto status_or_named =
      CompositeFilterFactory::compileNamedFilterChains(composite_config, "test.", factory_context);
  EXPECT_THAT(status_or_named,
              HasStatusMessage(testing::HasSubstr("Failed to create filter factory")));
}

TEST(FilterCallbacksWrapperTest, SingleModeRejectsMultipleFiltersAndExposesDispatcher) {
  Stats::MockCounter error_counter;
  Stats::MockCounter success_counter;
  auto stats = std::make_shared<FilterStats>(FilterStats{error_counter, success_counter});
  testing::NiceMock<Event::MockDispatcher> dispatcher;
  testing::NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  testing::NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;

  Filter filter(stats, dispatcher, false);
  filter.setDecoderFilterCallbacks(decoder_callbacks);
  filter.setEncoderFilterCallbacks(encoder_callbacks);

  FactoryCallbacksWrapper wrapper(filter, dispatcher);
  auto filter1 = std::make_shared<Http::MockStreamFilter>();
  auto filter2 = std::make_shared<Http::MockStreamFilter>();

  wrapper.addStreamFilter(filter1);
  wrapper.addStreamFilter(filter2); // should record an error in single-filter mode

  EXPECT_EQ(&dispatcher, &wrapper.dispatcher());
  EXPECT_TRUE(wrapper.filter_to_inject_.has_value());
  EXPECT_EQ(1, wrapper.errors_.size());

  // No-op methods for code coverage.
  wrapper.filterConfigName();
  wrapper.setFilterConfigName("");
  wrapper.route();
  wrapper.filterDisabled("");
  wrapper.requestHeaders();
}

TEST(FilterCallbacksWrapperTest, ChainModeAcceptsMultipleFilters) {
  Stats::MockCounter error_counter;
  Stats::MockCounter success_counter;
  auto stats = std::make_shared<FilterStats>(FilterStats{error_counter, success_counter});
  testing::NiceMock<Event::MockDispatcher> dispatcher;
  testing::NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  testing::NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks;

  Filter filter(stats, dispatcher, false);
  filter.setDecoderFilterCallbacks(decoder_callbacks);
  filter.setEncoderFilterCallbacks(encoder_callbacks);

  FactoryCallbacksWrapper wrapper(filter, dispatcher, true);
  auto filter1 = std::make_shared<Http::MockStreamFilter>();
  auto filter2 = std::make_shared<Http::MockStreamFilter>();

  wrapper.addStreamFilter(filter1);
  wrapper.addStreamFilter(filter2);

  EXPECT_TRUE(wrapper.errors_.empty());
  EXPECT_EQ(2, wrapper.filters_to_inject_.size());
}

// Test named filter chain lookup with sampling that skips execution.
TEST_F(FilterTest, NamedFilterChainLookupWithSamplingSkipped) {
  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  // Create named filter chains for the filter.
  auto named_chains = std::make_shared<NamedFilterChainFactoryMap>();
  (*named_chains)["my-chain"] = {[](Http::FilterChainFactoryCallbacks& cb) {
    cb.addStreamFilter(std::make_shared<Http::MockStreamFilter>());
  }};

  // Create filter with named chains.
  Filter filter_with_chains(stats_, decoder_callbacks_.dispatcher(), false, nullptr, named_chains);
  filter_with_chains.setDecoderFilterCallbacks(decoder_callbacks_);
  filter_with_chains.setEncoderFilterCallbacks(encoder_callbacks_);

  // Configure sampling to return false and skip the action.
  envoy::config::core::v3::RuntimeFractionalPercent sample_percent;
  sample_percent.mutable_default_value()->set_numerator(0);
  sample_percent.mutable_default_value()->set_denominator(
      envoy::type::v3::FractionalPercent::HUNDRED);

  EXPECT_CALL(context_.runtime_loader_.snapshot_,
              featureEnabled(_, testing::A<const envoy::type::v3::FractionalPercent&>()))
      .WillOnce(testing::Return(false));

  // Success counter should not be incremented since action is skipped.
  EXPECT_CALL(success_counter_, inc()).Times(0);

  ExecuteFilterAction action("my-chain", sample_percent, context_.runtime_loader_);
  filter_with_chains.onMatchCallback(action);

  // No filter injected since sampling skipped.
  auto status = filter_with_chains.decodeHeaders(default_request_headers_, false);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, status);

  filter_with_chains.onDestroy();
}

// Test named filter chain lookup when no named filter chains are configured.
TEST_F(FilterTest, NamedFilterChainLookupNoNamedChainsConfigured) {
  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  // Create filter without the named chains.
  Filter filter_without_chains(stats_, decoder_callbacks_.dispatcher(), false, nullptr);
  filter_without_chains.setDecoderFilterCallbacks(decoder_callbacks_);
  filter_without_chains.setEncoderFilterCallbacks(encoder_callbacks_);

  // Success and error counters should not be incremented.
  EXPECT_CALL(success_counter_, inc()).Times(0);
  EXPECT_CALL(error_counter_, inc()).Times(0);

  ExecuteFilterAction action("non-existent-chain", std::nullopt, context_.runtime_loader_);
  EXPECT_LOG_CONTAINS("debug",
                      "filter_chain_name 'non-existent-chain' specified but no named filter chains",
                      filter_without_chains.onMatchCallback(action));

  // No filter injected due to failure.
  auto status = filter_without_chains.decodeHeaders(default_request_headers_, false);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, status);

  filter_without_chains.onDestroy();
}

// Test named filter chain lookup when the chain name is not found.
TEST_F(FilterTest, NamedFilterChainLookupChainNotFound) {
  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  // Create named filter chains but not the one we're looking for.
  auto named_chains = std::make_shared<NamedFilterChainFactoryMap>();
  (*named_chains)["existing-chain"] = {[](Http::FilterChainFactoryCallbacks& cb) {
    cb.addStreamFilter(std::make_shared<Http::MockStreamFilter>());
  }};

  Filter filter_with_chains(stats_, decoder_callbacks_.dispatcher(), false, nullptr, named_chains);
  filter_with_chains.setDecoderFilterCallbacks(decoder_callbacks_);
  filter_with_chains.setEncoderFilterCallbacks(encoder_callbacks_);

  // Success and error counters should not be incremented.
  EXPECT_CALL(success_counter_, inc()).Times(0);
  EXPECT_CALL(error_counter_, inc()).Times(0);

  ExecuteFilterAction action("missing-chain", std::nullopt, context_.runtime_loader_);
  EXPECT_LOG_CONTAINS("debug", "filter_chain_name 'missing-chain' not found in named filter chains",
                      filter_with_chains.onMatchCallback(action));

  // No filter injected due to failure.
  auto status = filter_with_chains.decodeHeaders(default_request_headers_, false);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, status);

  filter_with_chains.onDestroy();
}

// Test named filter chain lookup that succeeds and creates filters.
TEST_F(FilterTest, NamedFilterChainLookupSuccess) {
  auto filter1 = std::make_shared<Http::MockStreamFilter>();
  auto filter2 = std::make_shared<Http::MockStreamFilter>();

  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  // Create named filter chains with the target chain.
  auto named_chains = std::make_shared<NamedFilterChainFactoryMap>();
  (*named_chains)["my-chain"] = {
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter1); },
      [&](Http::FilterChainFactoryCallbacks& cb) { cb.addStreamFilter(filter2); }};

  Filter filter_with_chains(stats_, decoder_callbacks_.dispatcher(), false, nullptr, named_chains);
  filter_with_chains.setDecoderFilterCallbacks(decoder_callbacks_);
  filter_with_chains.setEncoderFilterCallbacks(encoder_callbacks_);

  EXPECT_CALL(*filter1, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter1, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter2, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());

  ExecuteFilterAction action("my-chain", std::nullopt, context_.runtime_loader_);
  filter_with_chains.onMatchCallback(action);

  // Verify filter state is updated with the chain name.
  auto* info = filter_state->getDataMutable<MatchedActionInfo>(MatchedActionsFilterStateKey);
  EXPECT_NE(nullptr, info);

  // Verify filters execute in order during decode.
  {
    testing::InSequence seq;
    EXPECT_CALL(*filter1, decodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
    EXPECT_CALL(*filter2, decodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  }
  filter_with_chains.decodeHeaders(default_request_headers_, false);

  // Verify filters execute in reverse order during encode.
  {
    testing::InSequence seq;
    EXPECT_CALL(*filter2, encodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
    EXPECT_CALL(*filter1, encodeHeaders(_, false))
        .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));
  }
  filter_with_chains.encodeHeaders(default_response_headers_, false);

  EXPECT_CALL(*filter1, onDestroy());
  EXPECT_CALL(*filter2, onDestroy());
  filter_with_chains.onDestroy();
}

// Test that createFilters() returns early for named filter chain lookup actions.
TEST(ExecuteFilterActionTest, CreateFiltersReturnsEarlyForNamedFilterChainLookup) {
  testing::NiceMock<Server::Configuration::MockServerFactoryContext> context;

  // Create a named filter chain lookup action.
  ExecuteFilterAction action("my-chain", std::nullopt, context.runtime_loader_);

  EXPECT_TRUE(action.isNamedFilterChainLookup());
  EXPECT_FALSE(action.isFilterChain());

  // createFilters should return early for named filter chain lookup.
  testing::NiceMock<Http::MockFilterChainFactoryCallbacks> callbacks;
  EXPECT_CALL(callbacks, addStreamFilter(_)).Times(0);
  EXPECT_CALL(callbacks, addStreamDecoderFilter(_)).Times(0);
  EXPECT_CALL(callbacks, addStreamEncoderFilter(_)).Times(0);

  action.createFilters(callbacks);
}

// Test named filter chain lookup with access loggers.
TEST_F(FilterTest, NamedFilterChainLookupWithAccessLoggers) {
  auto filter1 = std::make_shared<Http::MockStreamFilter>();
  auto access_log = std::make_shared<AccessLog::MockInstance>();

  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  // Create named filter chains with a filter and access logger.
  auto named_chains = std::make_shared<NamedFilterChainFactoryMap>();
  (*named_chains)["chain-with-logger"] = {
      [&](Http::FilterChainFactoryCallbacks& cb) {
        cb.addStreamFilter(filter1);
        cb.addAccessLogHandler(access_log);
      },
  };

  Filter filter_with_chains(stats_, decoder_callbacks_.dispatcher(), false, nullptr, named_chains);
  filter_with_chains.setDecoderFilterCallbacks(decoder_callbacks_);
  filter_with_chains.setEncoderFilterCallbacks(encoder_callbacks_);

  EXPECT_CALL(*filter1, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*filter1, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());

  ExecuteFilterAction action("chain-with-logger", std::nullopt, context_.runtime_loader_);
  filter_with_chains.onMatchCallback(action);

  // Verify access loggers are called.
  EXPECT_CALL(*access_log, log(_, _));
  filter_with_chains.log({}, StreamInfo::MockStreamInfo());

  EXPECT_CALL(*filter1, onDestroy());
  filter_with_chains.onDestroy();
}

// Helper to build a simple AnyMatcher that always resolves to the given action.
static Matcher::MatchTreeSharedPtr<Envoy::Http::HttpMatchingData>
makeAlwaysMatchTree(Matcher::ActionConstSharedPtr action) {
  Matcher::OnMatch<Envoy::Http::HttpMatchingData> on_match{action, nullptr, false};
  return std::make_shared<Matcher::AnyMatcher<Envoy::Http::HttpMatchingData>>(on_match);
}

// Helper to build an AnyMatcher with no on_no_match, i.e. never matches.
static Matcher::MatchTreeSharedPtr<Envoy::Http::HttpMatchingData> makeNeverMatchTree() {
  return std::make_shared<Matcher::AnyMatcher<Envoy::Http::HttpMatchingData>>(std::nullopt);
}

// Test that onMatchCallback logs an error and is a no-op when an inline match_tree is provided.
// The inline tree is evaluated in decodeHeaders instead.
TEST_F(FilterTest, OnMatchCallbackIgnoredWhenInlineMatchTreeIsSet) {
  auto stream_filter = std::make_shared<Http::MockStreamFilter>();
  Http::FilterFactoryCb factory_callback = [&](Http::FilterChainFactoryCallbacks& cb) {
    cb.addStreamFilter(stream_filter);
  };
  auto action = std::make_shared<ExecuteFilterAction>(
      [&]() -> OptRef<Http::FilterFactoryCb> { return factory_callback; }, "actionName",
      std::nullopt, context_.runtime_loader_);

  // Create a filter with a never-match inline tree; we only want to test onMatchCallback.
  Filter filter_with_tree(stats_, decoder_callbacks_.dispatcher(), false, makeNeverMatchTree());
  filter_with_tree.setDecoderFilterCallbacks(decoder_callbacks_);
  filter_with_tree.setEncoderFilterCallbacks(encoder_callbacks_);

  // onMatchCallback should log an error and skip the action when match_tree_ is set.
  EXPECT_CALL(success_counter_, inc()).Times(0);
  EXPECT_LOG_CONTAINS("error",
                      "Inline match tree is provided and the onMatchCallback should never be "
                      "called from the ExtensionWithMatcher",
                      filter_with_tree.onMatchCallback(*action));

  filter_with_tree.onDestroy();
}

// Test that decodeHeaders executes the match tree action when the tree produces a match.
TEST_F(FilterTest, DecodeHeadersExecutesInlineMatchTreeAction) {
  auto stream_filter = std::make_shared<Http::MockStreamFilter>();
  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  Http::FilterFactoryCb factory_callback = [&](Http::FilterChainFactoryCallbacks& cb) {
    cb.addStreamFilter(stream_filter);
  };
  auto action = std::make_shared<ExecuteFilterAction>(
      [&]() -> OptRef<Http::FilterFactoryCb> { return factory_callback; }, "actionName",
      std::nullopt, context_.runtime_loader_);

  Filter filter_with_tree(stats_, decoder_callbacks_.dispatcher(), false,
                          makeAlwaysMatchTree(action));
  filter_with_tree.setDecoderFilterCallbacks(decoder_callbacks_);
  filter_with_tree.setEncoderFilterCallbacks(encoder_callbacks_);

  // The match tree always matches, so the filter should be delegated.
  EXPECT_CALL(*stream_filter, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*stream_filter, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());
  EXPECT_CALL(*stream_filter, decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));

  auto status = filter_with_tree.decodeHeaders(default_request_headers_, false);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, status);

  EXPECT_CALL(*stream_filter, onDestroy());
  filter_with_tree.onDestroy();
}

// Test that decodeHeaders is a no-op (continues) when the match tree produces no match.
TEST_F(FilterTest, DecodeHeadersNoActionWhenMatchTreeDoesNotMatch) {
  Filter filter_with_tree(stats_, decoder_callbacks_.dispatcher(), false, makeNeverMatchTree());
  filter_with_tree.setDecoderFilterCallbacks(decoder_callbacks_);
  filter_with_tree.setEncoderFilterCallbacks(encoder_callbacks_);

  EXPECT_CALL(success_counter_, inc()).Times(0);
  auto status = filter_with_tree.decodeHeaders(default_request_headers_, false);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, status);

  filter_with_tree.onDestroy();
}

// Test that decodeHeaders picks up the per-route match tree and overrides the filter-level one.
TEST_F(FilterTest, DecodeHeadersUsesPerRouteMatchTree) {
  auto stream_filter = std::make_shared<Http::MockStreamFilter>();
  StreamInfo::FilterStateSharedPtr filter_state =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  ON_CALL(decoder_callbacks_, filterConfigName()).WillByDefault(testing::Return("rootFilterName"));
  ON_CALL(decoder_callbacks_.stream_info_, filterState())
      .WillByDefault(testing::ReturnRef(filter_state));

  Http::FilterFactoryCb factory_callback = [&](Http::FilterChainFactoryCallbacks& cb) {
    cb.addStreamFilter(stream_filter);
  };
  auto action = std::make_shared<ExecuteFilterAction>(
      [&]() -> OptRef<Http::FilterFactoryCb> { return factory_callback; }, "actionName",
      std::nullopt, context_.runtime_loader_);

  // The filter-level match tree never matches.
  Filter filter_with_tree(stats_, decoder_callbacks_.dispatcher(), false, makeNeverMatchTree());
  filter_with_tree.setDecoderFilterCallbacks(decoder_callbacks_);
  filter_with_tree.setEncoderFilterCallbacks(encoder_callbacks_);

  // Set up per-route config that always matches.
  auto per_route_match_tree = makeAlwaysMatchTree(action);
  auto per_route_config = std::make_shared<CompositePerRouteConfig>(
      per_route_match_tree, decoder_callbacks_.dispatcher());

  ON_CALL(decoder_callbacks_, mostSpecificPerFilterConfig())
      .WillByDefault(testing::Return(per_route_config.get()));

  // The per-route match tree always matches, so the filter should be delegated.
  EXPECT_CALL(*stream_filter, setDecoderFilterCallbacks(_));
  EXPECT_CALL(*stream_filter, setEncoderFilterCallbacks(_));
  EXPECT_CALL(success_counter_, inc());
  EXPECT_CALL(*stream_filter, decodeHeaders(_, false))
      .WillOnce(testing::Return(Http::FilterHeadersStatus::Continue));

  auto status = filter_with_tree.decodeHeaders(default_request_headers_, false);
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, status);

  EXPECT_CALL(*stream_filter, onDestroy());
  filter_with_tree.onDestroy();
}

// Test handleAction with an unsupported action type URL logs an error and does nothing.
TEST_F(FilterTest, HandleActionWithUnsupportedActionTypeLogsError) {
  // Create a custom action with a different type URL.
  class WrongTypeAction : public Matcher::ActionBase<
                              envoy::extensions::filters::http::composite::v3::CompositePerRoute> {
  };

  auto wrong_action = std::make_shared<WrongTypeAction>();
  Filter filter_with_tree(stats_, decoder_callbacks_.dispatcher(), false,
                          makeAlwaysMatchTree(wrong_action));
  filter_with_tree.setDecoderFilterCallbacks(decoder_callbacks_);
  filter_with_tree.setEncoderFilterCallbacks(encoder_callbacks_);

  EXPECT_CALL(success_counter_, inc()).Times(0);
  EXPECT_LOG_CONTAINS("error", "Received unsupported action type",
                      filter_with_tree.decodeHeaders(default_request_headers_, false));

  filter_with_tree.onDestroy();
}

// Test CompositePerRouteConfig stores and returns the match tree.
TEST(CompositePerRouteConfigTest, StoresAndReturnsMatchTree) {
  auto match_tree = makeNeverMatchTree();
  testing::NiceMock<Event::MockDispatcher> dispatcher;
  CompositePerRouteConfig config(match_tree, dispatcher);
  EXPECT_EQ(match_tree, config.matchTree());
}

// A per-route configuration released off the main thread hands its match tree to the main
// dispatcher rather than destroying it in place, because the delegated filter configurations the
// tree's actions own are not safe to tear down on a worker thread.
TEST(CompositePerRouteConfigTest, ReleasedOffMainThreadIsPostedToMainDispatcher) {
  testing::NiceMock<Event::MockDispatcher> dispatcher;
  ON_CALL(dispatcher, isThreadSafe()).WillByDefault(testing::Return(false));

  auto config = std::make_unique<CompositePerRouteConfig>(makeNeverMatchTree(), dispatcher);

  Event::PostCb posted;
  EXPECT_CALL(dispatcher, post(_)).WillOnce([&posted](Event::PostCb callback) {
    posted = std::move(callback);
  });
  config.reset();
  ASSERT_TRUE(posted != nullptr);

  // Running the posted callback releases the match tree on the main thread.
  posted();
}

// A per-route configuration released on the main thread is destroyed in place, with nothing
// posted to the dispatcher.
TEST(CompositePerRouteConfigTest, ReleasedOnMainThreadIsDestroyedInPlace) {
  testing::NiceMock<Event::MockDispatcher> dispatcher;
  ON_CALL(dispatcher, isThreadSafe()).WillByDefault(testing::Return(true));

  auto config = std::make_unique<CompositePerRouteConfig>(makeNeverMatchTree(), dispatcher);

  EXPECT_CALL(dispatcher, post(_)).Times(0);
  config.reset();
}

// A filter factory used to observe how a composite filter configuration uses, and releases, the
// delegated filter factories it owns. Every callback it creates adds `filter_count` (default 1)
// pass-through filters, and `live_callbacks_` counts the callbacks that are still alive.
class TrackingFilterFactory : public Server::Configuration::NamedHttpFilterConfigFactory {
public:
  std::string name() const override { return "envoy.filters.http.test.tracking"; }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<Protobuf::Struct>();
  }
  bool isUnifiedFilter() override { return true; }
  absl::StatusOr<Http::FilterFactoryCb>
  createHttpFilterFactoryFromProto(const Protobuf::Message& config,
                                   Server::Configuration::ServerFactoryContext&,
                                   Server::Configuration::ExtraFactoryContext&) override {
    const auto& fields = Protobuf::DynamicCastMessage<Protobuf::Struct>(config).fields();
    const auto it = fields.find("filter_count");
    const int filter_count = it == fields.end() ? 1 : static_cast<int>(it->second.number_value());
    ++live_callbacks_;
    auto cleanup = std::make_shared<Cleanup>([this]() { --live_callbacks_; });
    return [cleanup, filter_count](Http::FilterChainFactoryCallbacks& callbacks) {
      for (int i = 0; i < filter_count; ++i) {
        callbacks.addStreamFilter(std::make_shared<Http::PassThroughFilter>());
      }
    };
  }

  int live_callbacks_{};
};

// When the composite filter is delivered through ECDS, its factory callback is owned by the
// dynamic filter config provider only. The filter manager creates the composite filter together
// with the rest of the stream's filter chain, but the composite filter evaluates its match tree
// only once decodeHeaders() runs. An ECDS update can destroy the factory callback in between, for
// instance while an earlier filter has paused the stream, so the filter must not depend on state
// that the callback owns.
class CompositeFilterFactoryLifetimeTest : public ::testing::Test {
public:
  CompositeFilterFactoryLifetimeTest() {
    ON_CALL(filter_chain_callbacks_, dispatcher())
        .WillByDefault(testing::ReturnRef(worker_dispatcher_));
  }

  // Creates a composite filter factory callback whose inline matcher always delegates to
  // `filter_count` tracking filters, and which also has a named filter chain of a tracking filter.
  Http::FilterFactoryCb createFactoryCallback(int filter_count) {
    const std::string yaml = fmt::format(R"EOF(
      named_filter_chains:
        tracking-chain:
          typed_config:
          - name: envoy.filters.http.test.tracking
            typed_config:
              "@type": type.googleapis.com/google.protobuf.Struct
      matcher:
        on_no_match:
          action:
            name: composite-action
            typed_config:
              "@type": type.googleapis.com/envoy.extensions.filters.http.composite.v3.ExecuteFilterAction
              typed_config:
                name: envoy.filters.http.test.tracking
                typed_config:
                  "@type": type.googleapis.com/google.protobuf.Struct
                  value:
                    filter_count: {}
    )EOF",
                                         filter_count);
    envoy::extensions::filters::http::composite::v3::Composite config;
    TestUtility::loadFromYaml(yaml, config);

    CompositeFilterFactory factory;
    auto callback_or_error = factory.createFilterFactoryFromProto(config, "", factory_context_);
    EXPECT_TRUE(callback_or_error.ok());
    return std::move(callback_or_error.value());
  }

  // Runs the factory callback the way the filter manager does when it creates the filter chain of
  // a new stream.
  Http::StreamFilterSharedPtr createFilter(const Http::FilterFactoryCb& callback) {
    Http::StreamFilterSharedPtr filter;
    EXPECT_CALL(filter_chain_callbacks_, addStreamFilter(_)).WillOnce(testing::SaveArg<0>(&filter));
    EXPECT_CALL(filter_chain_callbacks_, addAccessLogHandler(_));
    callback(filter_chain_callbacks_);
    filter->setDecoderFilterCallbacks(decoder_callbacks_);
    filter->setEncoderFilterCallbacks(encoder_callbacks_);
    return filter;
  }

  uint64_t counterValue(const std::string& name) {
    return factory_context_.store_.counter(name).value();
  }

  TrackingFilterFactory tracking_factory_;
  Registry::InjectFactory<Server::Configuration::NamedHttpFilterConfigFactory> registration_{
      tracking_factory_};
  testing::NiceMock<Server::Configuration::MockFactoryContext> factory_context_;
  Event::MockDispatcher& main_dispatcher_{factory_context_.server_factory_context_.dispatcher_};
  testing::NiceMock<Event::MockDispatcher> worker_dispatcher_;
  testing::NiceMock<Http::MockFilterChainFactoryCallbacks> filter_chain_callbacks_;
  testing::NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  testing::NiceMock<Http::MockStreamEncoderFilterCallbacks> encoder_callbacks_;
  Http::TestRequestHeaderMapImpl request_headers_{
      {":method", "GET"}, {":path", "/"}, {":scheme", "http"}, {":authority", "host"}};
};

// A filter whose factory callback has been destroyed still matches, delegates and records the
// delegation in its stats.
TEST_F(CompositeFilterFactoryLifetimeTest, DelegationSucceedsAfterFactoryCallbackIsDestroyed) {
  Http::FilterFactoryCb callback = createFactoryCallback(1);
  Http::StreamFilterSharedPtr filter = createFilter(callback);
  callback = nullptr;

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers_, true));
  EXPECT_EQ(1, counterValue("composite.filter_delegation_success"));
  EXPECT_EQ(0, counterValue("composite.filter_delegation_error"));
  filter->onDestroy();
}

// A filter whose factory callback has been destroyed still records a failed delegation in its
// stats.
TEST_F(CompositeFilterFactoryLifetimeTest, DelegationFailsAfterFactoryCallbackIsDestroyed) {
  // Delegating to more than one filter is an error unless the action is a filter chain.
  Http::FilterFactoryCb callback = createFactoryCallback(2);
  Http::StreamFilterSharedPtr filter = createFilter(callback);
  callback = nullptr;

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter->decodeHeaders(request_headers_, true));
  EXPECT_EQ(0, counterValue("composite.filter_delegation_success"));
  EXPECT_EQ(1, counterValue("composite.filter_delegation_error"));
  filter->onDestroy();
}

// A filter that outlives its factory callback and is then released on a worker thread hands the
// match tree and the named filter chains to the main dispatcher, because the delegated filter
// factories they own are not safe to destroy on a worker thread.
TEST_F(CompositeFilterFactoryLifetimeTest, FilterReleasedOffMainThreadIsPostedToMainDispatcher) {
  Http::FilterFactoryCb callback = createFactoryCallback(1);
  Http::StreamFilterSharedPtr filter = createFilter(callback);
  callback = nullptr;
  // The match tree action and the named filter chain each own a tracking factory callback.
  EXPECT_EQ(2, tracking_factory_.live_callbacks_);

  ON_CALL(main_dispatcher_, isThreadSafe()).WillByDefault(testing::Return(false));
  std::vector<Event::PostCb> posted;
  EXPECT_CALL(main_dispatcher_, post(_)).WillRepeatedly([&posted](Event::PostCb callback) {
    posted.push_back(std::move(callback));
  });
  filter->onDestroy();
  filter.reset();
  EXPECT_FALSE(posted.empty());
  EXPECT_EQ(2, tracking_factory_.live_callbacks_);

  // Running the posted callbacks releases the delegated filter factories on the main thread.
  ON_CALL(main_dispatcher_, isThreadSafe()).WillByDefault(testing::Return(true));
  for (auto& posted_callback : posted) {
    posted_callback();
  }
  EXPECT_EQ(0, tracking_factory_.live_callbacks_);
}

// When the last reference to the configuration is released on the main thread, it is destroyed in
// place, with nothing posted to the dispatcher.
TEST_F(CompositeFilterFactoryLifetimeTest, ReleasedOnMainThreadIsDestroyedInPlace) {
  Http::FilterFactoryCb callback = createFactoryCallback(1);
  Http::StreamFilterSharedPtr filter = createFilter(callback);
  filter->onDestroy();
  filter.reset();
  EXPECT_EQ(2, tracking_factory_.live_callbacks_);

  ON_CALL(main_dispatcher_, isThreadSafe()).WillByDefault(testing::Return(true));
  EXPECT_CALL(main_dispatcher_, post(_)).Times(0);
  callback = nullptr;
  EXPECT_EQ(0, tracking_factory_.live_callbacks_);
}

} // namespace
} // namespace Composite
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
