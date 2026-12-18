#include <memory>
#include <string>
#include <vector>

#include "envoy/data/ai/v3/routing.pb.h"
#include "envoy/extensions/http/ai_filters/route_selector/v3/route_selector.pb.h"
#include "envoy/extensions/rate_limit_response_consumers/ai_routes/v3/ai_routes.pb.h"
#include "envoy/extensions/rate_limit_response_consumers/ai_routes/v3/ai_routes.pb.validate.h"

#include "source/common/protobuf/utility.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter.h"
#include "source/extensions/filters/http/ai_protocol_manager/ai_filter_state.h"
#include "source/extensions/filters/http/ai_protocol_manager/json_with_ext_buf.h"
#include "source/extensions/http/ai_filters/route_selector/filter.h"
#include "source/extensions/rate_limit_response_consumers/ai_routes/config.h"

#include "test/mocks/http/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stats/mocks.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::ElementsAre;
using testing::NiceMock;

namespace Envoy {
namespace Extensions {
namespace RateLimitResponseConsumers {
namespace AiRoutes {
namespace {

namespace FilterStateKeys = HttpFilters::AiProtocolManager::FilterStateKeys;
using HttpFilters::AiProtocolManager::LlmRoute;
using HttpFilters::AiProtocolManager::LlmRoutesFilterStateObject;

class AiRoutesConsumerTest : public testing::Test {
public:
  RateLimit::ResponseConsumerPtr createConsumer(const std::string& yaml = "{}") {
    auto* factory = Registry::FactoryRegistry<RateLimit::ResponseConsumerFactory>::getFactory(
        "envoy.rate_limit_response_consumers.ai_routes");
    EXPECT_NE(factory, nullptr);
    envoy::extensions::rate_limit_response_consumers::ai_routes::v3::AiRoutesConsumer config;
    TestUtility::loadFromYaml(yaml, config);
    auto consumer_or = factory->createResponseConsumerFromProto(config, context_);
    EXPECT_TRUE(consumer_or.ok()) << consumer_or.status().message();
    return std::move(consumer_or.value());
  }

  void setRoutes(std::vector<std::string> target_names) {
    std::vector<LlmRoute> routes;
    routes.reserve(target_names.size());
    for (std::string& name : target_names) {
      LlmRoute route;
      route.target_name = std::move(name);
      routes.push_back(std::move(route));
    }
    stream_info_.filterState()->setData(
        FilterStateKeys::ResolvedRoutes,
        std::make_shared<LlmRoutesFilterStateObject>(std::move(routes)),
        StreamInfo::FilterState::LifeSpan::Request);
  }

  envoy::data::ai::v3::RouteQuotaStatus
  readQuotaStatus(const std::string& ns = "envoy.ai.route_quota") {
    const auto& typed = stream_info_.dynamicMetadata().typed_filter_metadata();
    const auto it = typed.find(ns);
    EXPECT_NE(it, typed.end());
    envoy::data::ai::v3::RouteQuotaStatus quota;
    EXPECT_TRUE(MessageUtil::unpackTo(it->second, quota).ok());
    return quota;
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
};

TEST_F(AiRoutesConsumerTest, FactoryRegistration) {
  auto* factory = Registry::FactoryRegistry<RateLimit::ResponseConsumerFactory>::getFactory(
      "envoy.rate_limit_response_consumers.ai_routes");
  ASSERT_NE(factory, nullptr);
  EXPECT_EQ(factory->category(), "envoy.rate_limit_response_consumers");
  EXPECT_NE(factory->createEmptyConfigProto(), nullptr);
}

TEST_F(AiRoutesConsumerTest, PartialOverLimitWritesQuotaMetadataAndLowersRetries) {
  auto consumer = createConsumer();
  setRoutes({"m1", "m2", "m3"});

  std::vector<RateLimit::Descriptor> descriptors{
      {{{"ai_target", "m3"}}},
      {{{"ai_target", "m2"}}},
      {{{"ai_target", "m1"}}},
  };
  std::vector<RateLimit::DescriptorStatus> statuses{
      {RateLimit::DescriptorStatus::Code::OverLimit},
      {RateLimit::DescriptorStatus::Code::Ok},
      {RateLimit::DescriptorStatus::Code::OverLimit},
  };

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-max-retries", "2"}};
  const auto res = consumer->consume(RateLimit::OverallStatus::OverLimit, descriptors, statuses,
                                     headers, stream_info_);
  EXPECT_EQ(res.decision, RateLimit::ResponseDecision::Allow);
  EXPECT_FALSE(res.clear_route_cache);

  // Emitted in deterministic candidate order regardless of descriptor order.
  const auto quota = readQuotaStatus();
  EXPECT_THAT(quota.over_quota_targets(), ElementsAre("m1", "m3"));
  EXPECT_EQ(headers.getEnvoyMaxRetriesValue(), "0");
}

TEST_F(AiRoutesConsumerTest, CustomConfigCompoundDescriptorsAndUpdateMaxRetriesFalse) {
  auto consumer = createConsumer(R"EOF(
target_key: model_target
metadata_namespace: custom.quota
update_max_retries: false
)EOF");
  setRoutes({"m1", "m2", "m1"});

  // Two compound descriptors (RPM ok, TPM over-limit) for m1 and one Ok descriptor for m2.
  std::vector<RateLimit::Descriptor> descriptors{
      {{{"tenant", "acme"}, {"limit", "rpm"}, {"model_target", "m1"}}},
      {{{"tenant", "acme"}, {"limit", "tpm"}, {"model_target", "m1"}}},
      {{{"tenant", "acme"}, {"limit", "rpm"}, {"model_target", "m2"}}},
  };
  std::vector<RateLimit::DescriptorStatus> statuses{
      {RateLimit::DescriptorStatus::Code::Ok},
      {RateLimit::DescriptorStatus::Code::OverLimit},
      {RateLimit::DescriptorStatus::Code::Ok},
  };

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-max-retries", "2"}};
  const auto res = consumer->consume(RateLimit::OverallStatus::OverLimit, descriptors, statuses,
                                     headers, stream_info_);
  EXPECT_EQ(res.decision, RateLimit::ResponseDecision::Allow);

  const auto quota = readQuotaStatus("custom.quota");
  EXPECT_THAT(quota.over_quota_targets(), ElementsAre("m1"));
  // update_max_retries: false leaves the header untouched.
  EXPECT_EQ(headers.getEnvoyMaxRetriesValue(), "2");
}

TEST_F(AiRoutesConsumerTest, MergesPreExistingQuotaMetadataAcrossStackedConsumers) {
  auto consumer = createConsumer();

  // 1) Pre-existing ["m1", "ext-other"] merged with new "m2" on ["m1", "m2", "m3"] -> Allow with
  // candidate-ordered union plus non-candidate existing entries, and x-envoy-max-retries: 0.
  {
    setRoutes({"m1", "m2", "m3"});
    envoy::data::ai::v3::RouteQuotaStatus prior;
    prior.add_over_quota_targets("m1");
    prior.add_over_quota_targets("ext-other");
    Protobuf::Any prior_any;
    MessageUtil::packFrom(prior_any, prior);
    (*stream_info_.dynamicMetadata().mutable_typed_filter_metadata())["envoy.ai.route_quota"] =
        prior_any;

    std::vector<RateLimit::Descriptor> descriptors{
        {{{"ai_target", "m1"}}},
        {{{"ai_target", "m2"}}},
        {{{"ai_target", "m3"}}},
    };
    std::vector<RateLimit::DescriptorStatus> statuses{
        {RateLimit::DescriptorStatus::Code::Ok},
        {RateLimit::DescriptorStatus::Code::OverLimit},
        {RateLimit::DescriptorStatus::Code::Ok},
    };
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-max-retries", "2"}};
    EXPECT_EQ(consumer
                  ->consume(RateLimit::OverallStatus::OverLimit, descriptors, statuses, headers,
                            stream_info_)
                  .decision,
              RateLimit::ResponseDecision::Allow);
    EXPECT_THAT(readQuotaStatus().over_quota_targets(), ElementsAre("m1", "m2", "ext-other"));
    EXPECT_EQ(headers.getEnvoyMaxRetriesValue(), "0");
  }

  // 2) Stacked exhaustion: pre-existing ["m1"] + new "m2" on ["m1", "m2"] -> Reject.
  {
    stream_info_.dynamicMetadata().clear_typed_filter_metadata();
    setRoutes({"m1", "m2"});
    envoy::data::ai::v3::RouteQuotaStatus prior;
    prior.add_over_quota_targets("m1");
    Protobuf::Any prior_any;
    MessageUtil::packFrom(prior_any, prior);
    (*stream_info_.dynamicMetadata().mutable_typed_filter_metadata())["envoy.ai.route_quota"] =
        prior_any;

    std::vector<RateLimit::Descriptor> descriptors{
        {{{"ai_target", "m1"}}},
        {{{"ai_target", "m2"}}},
    };
    std::vector<RateLimit::DescriptorStatus> statuses{
        {RateLimit::DescriptorStatus::Code::Ok},
        {RateLimit::DescriptorStatus::Code::OverLimit},
    };
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-max-retries", "1"}};
    EXPECT_EQ(consumer
                  ->consume(RateLimit::OverallStatus::OverLimit, descriptors, statuses, headers,
                            stream_info_)
                  .decision,
              RateLimit::ResponseDecision::Reject);
    // Existing metadata and header are untouched on Reject.
    EXPECT_THAT(readQuotaStatus().over_quota_targets(), ElementsAre("m1"));
    EXPECT_EQ(headers.getEnvoyMaxRetriesValue(), "1");
  }

  // 3) Malformed / wrong-type Any in metadata_namespace is safely ignored.
  {
    stream_info_.dynamicMetadata().clear_typed_filter_metadata();
    setRoutes({"m1", "m2"});
    Protobuf::Struct wrong_type;
    (*wrong_type.mutable_fields())["foo"].set_string_value("bar");
    Protobuf::Any wrong_any;
    MessageUtil::packFrom(wrong_any, wrong_type);
    (*stream_info_.dynamicMetadata().mutable_typed_filter_metadata())["envoy.ai.route_quota"] =
        wrong_any;

    std::vector<RateLimit::Descriptor> descriptors{
        {{{"ai_target", "m1"}}},
        {{{"ai_target", "m2"}}},
    };
    std::vector<RateLimit::DescriptorStatus> statuses{
        {RateLimit::DescriptorStatus::Code::OverLimit},
        {RateLimit::DescriptorStatus::Code::Ok},
    };
    Http::TestRequestHeaderMapImpl headers;
    EXPECT_EQ(consumer
                  ->consume(RateLimit::OverallStatus::OverLimit, descriptors, statuses, headers,
                            stream_info_)
                  .decision,
              RateLimit::ResponseDecision::Allow);
    EXPECT_THAT(readQuotaStatus().over_quota_targets(), ElementsAre("m1"));
    EXPECT_EQ(headers.getEnvoyMaxRetriesValue(), "0");
  }

  // 4) Malformed matching-type Any with a valid prefix is discarded completely so partially
  // decoded targets do not leak into the published RouteQuotaStatus.
  {
    stream_info_.dynamicMetadata().clear_typed_filter_metadata();
    setRoutes({"m1", "m2"});

    envoy::data::ai::v3::RouteQuotaStatus partial_quota;
    partial_quota.add_over_quota_targets("m2");
    Protobuf::Any malformed_any;
    MessageUtil::packFrom(malformed_any, partial_quota);
    // Append a truncated length-delimited field 1 header claiming 5 bytes with only 2 present.
    malformed_any.mutable_value()->append("\x0a\x05"
                                          "ab",
                                          4);
    envoy::data::ai::v3::RouteQuotaStatus probe;
    ASSERT_FALSE(MessageUtil::unpackTo(malformed_any, probe).ok());
    (*stream_info_.dynamicMetadata().mutable_typed_filter_metadata())["envoy.ai.route_quota"] =
        malformed_any;

    std::vector<RateLimit::Descriptor> descriptors{
        {{{"ai_target", "m1"}}},
        {{{"ai_target", "m2"}}},
    };
    std::vector<RateLimit::DescriptorStatus> statuses{
        {RateLimit::DescriptorStatus::Code::OverLimit},
        {RateLimit::DescriptorStatus::Code::Ok},
    };
    Http::TestRequestHeaderMapImpl headers;
    EXPECT_EQ(consumer
                  ->consume(RateLimit::OverallStatus::OverLimit, descriptors, statuses, headers,
                            stream_info_)
                  .decision,
              RateLimit::ResponseDecision::Allow);
    EXPECT_THAT(readQuotaStatus().over_quota_targets(), ElementsAre("m1"));
    EXPECT_EQ(headers.getEnvoyMaxRetriesValue(), "0");
  }
}

TEST_F(AiRoutesConsumerTest, MaxRetriesHeaderHandling) {
  auto consumer = createConsumer();
  setRoutes({"m1", "m2", "m3", "m4"});

  std::vector<RateLimit::Descriptor> descriptors{
      {{{"ai_target", "m1"}}},
      {{{"ai_target", "m2"}}},
  };
  std::vector<RateLimit::DescriptorStatus> statuses{
      {RateLimit::DescriptorStatus::Code::OverLimit},
      {RateLimit::DescriptorStatus::Code::Ok},
  };

  // Absent header -> sets to eligible_count - 1 = 2.
  {
    Http::TestRequestHeaderMapImpl headers;
    EXPECT_EQ(consumer
                  ->consume(RateLimit::OverallStatus::OverLimit, descriptors, statuses, headers,
                            stream_info_)
                  .decision,
              RateLimit::ResponseDecision::Allow);
    EXPECT_EQ(headers.getEnvoyMaxRetriesValue(), "2");
  }

  // Unparseable header -> replaces with 2.
  {
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-max-retries", "not-a-number"}};
    EXPECT_EQ(consumer
                  ->consume(RateLimit::OverallStatus::OverLimit, descriptors, statuses, headers,
                            stream_info_)
                  .decision,
              RateLimit::ResponseDecision::Allow);
    EXPECT_EQ(headers.getEnvoyMaxRetriesValue(), "2");
  }

  // Stricter existing cap (1 < 2) -> preserved rather than increased.
  {
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-max-retries", "1"}};
    EXPECT_EQ(consumer
                  ->consume(RateLimit::OverallStatus::OverLimit, descriptors, statuses, headers,
                            stream_info_)
                  .decision,
              RateLimit::ResponseDecision::Allow);
    EXPECT_EQ(headers.getEnvoyMaxRetriesValue(), "1");
  }

  // Equal existing cap (2 == 2) -> preserved unchanged.
  {
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-max-retries", "2"}};
    EXPECT_EQ(consumer
                  ->consume(RateLimit::OverallStatus::OverLimit, descriptors, statuses, headers,
                            stream_info_)
                  .decision,
              RateLimit::ResponseDecision::Allow);
    EXPECT_EQ(headers.getEnvoyMaxRetriesValue(), "2");
  }

  // Duplicate candidate routes: ["m1", "m2", "m1"] with m1 over limit leaves 1 eligible route (m2),
  // so x-envoy-max-retries is lowered to 0.
  {
    stream_info_.dynamicMetadata().clear_typed_filter_metadata();
    setRoutes({"m1", "m2", "m1"});
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-max-retries", "2"}};
    EXPECT_EQ(consumer
                  ->consume(RateLimit::OverallStatus::OverLimit, descriptors, statuses, headers,
                            stream_info_)
                  .decision,
              RateLimit::ResponseDecision::Allow);
    EXPECT_THAT(readQuotaStatus().over_quota_targets(), ElementsAre("m1"));
    EXPECT_EQ(headers.getEnvoyMaxRetriesValue(), "0");
  }
}

TEST_F(AiRoutesConsumerTest, RejectsWhenAllCandidatesOverQuotaOrGlobalLimitExceeded) {
  auto consumer = createConsumer();
  setRoutes({"m1", "m2"});

  // 1) All candidates over quota -> Reject without writing metadata or modifying retries.
  {
    std::vector<RateLimit::Descriptor> descriptors{
        {{{"ai_target", "m1"}}},
        {{{"ai_target", "m2"}}},
    };
    std::vector<RateLimit::DescriptorStatus> statuses{
        {RateLimit::DescriptorStatus::Code::OverLimit},
        {RateLimit::DescriptorStatus::Code::OverLimit},
    };
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-max-retries", "1"}};
    EXPECT_EQ(consumer
                  ->consume(RateLimit::OverallStatus::OverLimit, descriptors, statuses, headers,
                            stream_info_)
                  .decision,
              RateLimit::ResponseDecision::Reject);
    EXPECT_TRUE(stream_info_.dynamicMetadata().typed_filter_metadata().empty());
    EXPECT_EQ(headers.getEnvoyMaxRetriesValue(), "1");
  }

  // 2) Global (no target_key) descriptor OverLimit -> Reject even when all candidates are Ok.
  {
    std::vector<RateLimit::Descriptor> descriptors{
        {{{"tenant", "acme"}}},
        {{{"ai_target", "m1"}}},
        {{{"ai_target", "m2"}}},
    };
    std::vector<RateLimit::DescriptorStatus> statuses{
        {RateLimit::DescriptorStatus::Code::OverLimit},
        {RateLimit::DescriptorStatus::Code::Ok},
        {RateLimit::DescriptorStatus::Code::Ok},
    };
    Http::TestRequestHeaderMapImpl headers;
    EXPECT_EQ(consumer
                  ->consume(RateLimit::OverallStatus::OverLimit, descriptors, statuses, headers,
                            stream_info_)
                  .decision,
              RateLimit::ResponseDecision::Reject);
  }

  // 3) Unrelated target_key value OverLimit (not in candidate routes) -> Reject.
  {
    std::vector<RateLimit::Descriptor> descriptors{
        {{{"ai_target", "unrelated"}}},
        {{{"ai_target", "m1"}}},
    };
    std::vector<RateLimit::DescriptorStatus> statuses{
        {RateLimit::DescriptorStatus::Code::OverLimit},
        {RateLimit::DescriptorStatus::Code::Ok},
    };
    Http::TestRequestHeaderMapImpl headers;
    EXPECT_EQ(consumer
                  ->consume(RateLimit::OverallStatus::OverLimit, descriptors, statuses, headers,
                            stream_info_)
                  .decision,
              RateLimit::ResponseDecision::Reject);
  }

  // 4) Duplicate target_key entries in one descriptor -> treated as non-candidate -> Reject.
  {
    std::vector<RateLimit::Descriptor> descriptors{
        {{{"ai_target", "m1"}, {"ai_target", "m2"}}},
        {{{"ai_target", "m2"}}},
    };
    std::vector<RateLimit::DescriptorStatus> statuses{
        {RateLimit::DescriptorStatus::Code::OverLimit},
        {RateLimit::DescriptorStatus::Code::Ok},
    };
    Http::TestRequestHeaderMapImpl headers;
    EXPECT_EQ(consumer
                  ->consume(RateLimit::OverallStatus::OverLimit, descriptors, statuses, headers,
                            stream_info_)
                  .decision,
              RateLimit::ResponseDecision::Reject);
  }
}

TEST_F(AiRoutesConsumerTest, UnknownCandidateStatusTreatedAsEligible) {
  auto consumer = createConsumer();
  setRoutes({"m1", "m2"});

  std::vector<RateLimit::Descriptor> descriptors{
      {{{"ai_target", "m1"}}},
      {{{"ai_target", "m2"}}},
  };
  std::vector<RateLimit::DescriptorStatus> statuses{
      {RateLimit::DescriptorStatus::Code::OverLimit},
      {RateLimit::DescriptorStatus::Code::Unknown},
  };
  Http::TestRequestHeaderMapImpl headers{{"x-envoy-max-retries", "1"}};
  EXPECT_EQ(consumer
                ->consume(RateLimit::OverallStatus::OverLimit, descriptors, statuses, headers,
                          stream_info_)
                .decision,
            RateLimit::ResponseDecision::Allow);
  EXPECT_THAT(readQuotaStatus().over_quota_targets(), ElementsAre("m1"));
  EXPECT_EQ(headers.getEnvoyMaxRetriesValue(), "0");
}

TEST_F(AiRoutesConsumerTest, UnnamedCandidateRemainsEligible) {
  auto consumer = createConsumer();
  setRoutes({"m1", ""});

  std::vector<RateLimit::Descriptor> descriptors{{{{"ai_target", "m1"}}}};
  std::vector<RateLimit::DescriptorStatus> statuses{{RateLimit::DescriptorStatus::Code::OverLimit}};
  Http::TestRequestHeaderMapImpl headers{{"x-envoy-max-retries", "1"}};
  EXPECT_EQ(consumer
                ->consume(RateLimit::OverallStatus::OverLimit, descriptors, statuses, headers,
                          stream_info_)
                .decision,
            RateLimit::ResponseDecision::Allow);
  EXPECT_THAT(readQuotaStatus().over_quota_targets(), ElementsAre("m1"));
  EXPECT_EQ(headers.getEnvoyMaxRetriesValue(), "0");
}

TEST_F(AiRoutesConsumerTest, DefaultPassthroughEdgeCases) {
  auto consumer = createConsumer();
  Http::TestRequestHeaderMapImpl headers;

  std::vector<RateLimit::Descriptor> descriptors{{{{"ai_target", "m1"}}}};
  std::vector<RateLimit::DescriptorStatus> ok_statuses{{RateLimit::DescriptorStatus::Code::Ok}};

  // Missing routes filter state -> Default.
  EXPECT_EQ(
      consumer
          ->consume(RateLimit::OverallStatus::Ok, descriptors, ok_statuses, headers, stream_info_)
          .decision,
      RateLimit::ResponseDecision::Default);

  // Empty routes -> Default.
  setRoutes({});
  EXPECT_EQ(
      consumer
          ->consume(RateLimit::OverallStatus::Ok, descriptors, ok_statuses, headers, stream_info_)
          .decision,
      RateLimit::ResponseDecision::Default);

  // Only unnamed routes -> Default.
  setRoutes({""});
  EXPECT_EQ(
      consumer
          ->consume(RateLimit::OverallStatus::Ok, descriptors, ok_statuses, headers, stream_info_)
          .decision,
      RateLimit::ResponseDecision::Default);

  setRoutes({"m1", "m2"});

  // OverallStatus::Error -> Default.
  EXPECT_EQ(consumer
                ->consume(RateLimit::OverallStatus::Error, descriptors, ok_statuses, headers,
                          stream_info_)
                .decision,
            RateLimit::ResponseDecision::Default);

  // Empty descriptors or mismatched statuses -> Default.
  EXPECT_EQ(consumer->consume(RateLimit::OverallStatus::Ok, {}, {}, headers, stream_info_).decision,
            RateLimit::ResponseDecision::Default);
  EXPECT_EQ(consumer->consume(RateLimit::OverallStatus::Ok, descriptors, {}, headers, stream_info_)
                .decision,
            RateLimit::ResponseDecision::Default);

  // No candidate descriptors in the evaluated list -> Default.
  std::vector<RateLimit::Descriptor> other_desc{{{{"tenant", "acme"}}}};
  EXPECT_EQ(
      consumer
          ->consume(RateLimit::OverallStatus::Ok, other_desc, ok_statuses, headers, stream_info_)
          .decision,
      RateLimit::ResponseDecision::Default);

  // All candidates Ok (including shadow_over_limit) -> Default (no metadata written).
  std::vector<RateLimit::DescriptorStatus> shadow_statuses{
      {RateLimit::DescriptorStatus::Code::Ok, /*shadow_over_limit=*/true}};
  EXPECT_EQ(consumer
                ->consume(RateLimit::OverallStatus::Ok, descriptors, shadow_statuses, headers,
                          stream_info_)
                .decision,
            RateLimit::ResponseDecision::Default);
  EXPECT_TRUE(stream_info_.dynamicMetadata().typed_filter_metadata().empty());

  // Default token bucket OverLimit (OverallStatus::OverLimit with all descriptor statuses Ok) ->
  // Default so the default-bucket limit is not bypassed.
  EXPECT_EQ(consumer
                ->consume(RateLimit::OverallStatus::OverLimit, descriptors, ok_statuses, headers,
                          stream_info_)
                .decision,
            RateLimit::ResponseDecision::Default);
  EXPECT_TRUE(stream_info_.dynamicMetadata().typed_filter_metadata().empty());

  // OverallStatus::Ok or OverallStatus::Error with OverLimit descriptor statuses -> Default
  // without writing metadata or modifying retries.
  std::vector<RateLimit::DescriptorStatus> over_limit_statuses{
      {RateLimit::DescriptorStatus::Code::OverLimit}};
  Http::TestRequestHeaderMapImpl retry_headers{{"x-envoy-max-retries", "1"}};
  EXPECT_EQ(consumer
                ->consume(RateLimit::OverallStatus::Ok, descriptors, over_limit_statuses,
                          retry_headers, stream_info_)
                .decision,
            RateLimit::ResponseDecision::Default);
  EXPECT_EQ(consumer
                ->consume(RateLimit::OverallStatus::Error, descriptors, over_limit_statuses,
                          retry_headers, stream_info_)
                .decision,
            RateLimit::ResponseDecision::Default);
  EXPECT_TRUE(stream_info_.dynamicMetadata().typed_filter_metadata().empty());
  EXPECT_EQ(retry_headers.getEnvoyMaxRetriesValue(), "1");
}

TEST_F(AiRoutesConsumerTest, CrossContractWithRouteSelector) {
  auto api = Api::createApiForTest();
  StreamInfo::StreamInfoImpl stream_info(api->timeSource(), nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain);
  NiceMock<Stats::MockIsolatedStatsStore> stats_store;
  auto rs_config_or = AiFilters::RouteSelector::RouteSelectorFilterConfig::create(
      envoy::extensions::http::ai_filters::route_selector::v3::RouteSelector{},
      *stats_store.rootScope());
  ASSERT_TRUE(rs_config_or.ok()) << rs_config_or.status();
  auto rs_config = std::move(*rs_config_or);

  std::vector<LlmRoute> routes = {
      LlmRoute{HttpFilters::AiProtocolManager::LLMProtocol::OpenAiChatCompletions, "gpt-4o",
               "primary.example.com", nullptr, "", "primary"},
      LlmRoute{HttpFilters::AiProtocolManager::LLMProtocol::OpenAiChatCompletions, "gpt-4o-mini",
               "fallback-1.example.com", nullptr, "", "fallback-1"},
      LlmRoute{HttpFilters::AiProtocolManager::LLMProtocol::OpenAiChatCompletions, "gpt-4.1-mini",
               "fallback-2.example.com", nullptr, "", "fallback-2"},
  };
  stream_info.filterState()->setData(
      FilterStateKeys::ResolvedRoutes,
      std::make_shared<LlmRoutesFilterStateObject>(std::move(routes)),
      StreamInfo::FilterState::LifeSpan::Request);

  auto consumer = createConsumer();
  Http::TestRequestHeaderMapImpl headers{{":method", "POST"},
                                         {":path", "/v1/chat/completions"},
                                         {":authority", "original.host"},
                                         {"x-envoy-max-retries", "2"}};

  // Stacked filter 1 (e.g. RPM) marks "primary" over quota -> Allow, lowers retries to 1.
  std::vector<RateLimit::Descriptor> descriptors{
      {{{"ai_target", "primary"}}},
      {{{"ai_target", "fallback-1"}}},
      {{{"ai_target", "fallback-2"}}},
  };
  std::vector<RateLimit::DescriptorStatus> filter1_statuses{
      {RateLimit::DescriptorStatus::Code::OverLimit},
      {RateLimit::DescriptorStatus::Code::Ok},
      {RateLimit::DescriptorStatus::Code::Ok},
  };
  EXPECT_EQ(consumer
                ->consume(RateLimit::OverallStatus::OverLimit, descriptors, filter1_statuses,
                          headers, stream_info)
                .decision,
            RateLimit::ResponseDecision::Allow);
  EXPECT_EQ(headers.getEnvoyMaxRetriesValue(), "1");

  // Stacked filter 2 (e.g. TPM) marks "fallback-1" over quota -> merges with "primary", lowers
  // retries to 0, leaving only "fallback-2".
  std::vector<RateLimit::DescriptorStatus> filter2_statuses{
      {RateLimit::DescriptorStatus::Code::Ok},
      {RateLimit::DescriptorStatus::Code::OverLimit},
      {RateLimit::DescriptorStatus::Code::Ok},
  };
  EXPECT_EQ(consumer
                ->consume(RateLimit::OverallStatus::OverLimit, descriptors, filter2_statuses,
                          headers, stream_info)
                .decision,
            RateLimit::ResponseDecision::Allow);
  EXPECT_EQ(headers.getEnvoyMaxRetriesValue(), "0");

  // Attempt 1 in RouteSelectorFilter skips both over-quota targets and selects "fallback-2".
  stream_info.setAttemptCount(1);
  const HttpFilters::AiProtocolManager::AiFilterContext ctx1{
      stream_info, headers, HttpFilters::AiProtocolManager::LLMProtocol::OpenAiChatCompletions};
  AiFilters::RouteSelector::RouteSelectorFilter rs_filter1(rs_config, ctx1);
  HttpFilters::AiProtocolManager::AiRequest request1{
      HttpFilters::AiProtocolManager::JsonWithExtBuf{}};
  std::optional<Http::Code> reply_code;
  ASSERT_TRUE(
      rs_filter1
          .decodeSync(request1, [&reply_code](Http::Code code, std::string) { reply_code = code; })
          .ok());
  EXPECT_FALSE(reply_code.has_value());
  EXPECT_EQ(headers.getHostValue(), "fallback-2.example.com");

  const auto& typed = stream_info.dynamicMetadata().typed_filter_metadata();
  const auto selected_it = typed.find("envoy.ai.selected_route");
  ASSERT_NE(selected_it, typed.end());
  envoy::data::ai::v3::SelectedRoute selected;
  ASSERT_TRUE(MessageUtil::unpackTo(selected_it->second, selected).ok());
  EXPECT_EQ(selected.target_name(), "fallback-2");
  EXPECT_EQ(rs_config->stats().success_.value(), 1);

  // Attempt 2 (overshooting eligible candidates) returns 503 eligible_exhausted.
  stream_info.setAttemptCount(2);
  const HttpFilters::AiProtocolManager::AiFilterContext ctx2{
      stream_info, headers, HttpFilters::AiProtocolManager::LLMProtocol::OpenAiChatCompletions};
  AiFilters::RouteSelector::RouteSelectorFilter rs_filter2(rs_config, ctx2);
  HttpFilters::AiProtocolManager::AiRequest request2{
      HttpFilters::AiProtocolManager::JsonWithExtBuf{}};
  ASSERT_TRUE(
      rs_filter2
          .decodeSync(request2, [&reply_code](Http::Code code, std::string) { reply_code = code; })
          .ok());
  EXPECT_EQ(reply_code, Http::Code::ServiceUnavailable);
  EXPECT_EQ(rs_config->stats().eligible_exhausted_.value(), 1);
}

} // namespace
} // namespace AiRoutes
} // namespace RateLimitResponseConsumers
} // namespace Extensions
} // namespace Envoy
