#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "envoy/extensions/filters/http/router/v3/router.pb.h"
#include "envoy/extensions/filters/http/upstream_codec/v3/upstream_codec.pb.h"
#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/http/filter.h"
#include "envoy/http/header_map.h"
#include "envoy/http/metadata_interface.h"
#include "envoy/router/retry.h"
#include "envoy/router/string_accessor.h"
#include "envoy/stream_info/filter_state.h"
#include "envoy/stream_info/stream_info.h"
#include "envoy/tracing/trace_reason.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/http/filter_manager.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/router/router.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/router/upstream_codec_filter.h"
#include "source/common/stream_info/filter_state_impl.h"
#include "source/extensions/filters/http/common/pass_through_filter.h"

#include "test/common/http/common.h"
#include "test/integration/filters/test_filters.pb.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/router/mocks.h"
#include "test/mocks/server/factory_context.h"
#include "test/test_common/registry.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;
namespace Envoy {
namespace Router {
namespace {

using envoy::extensions::filters::network::http_connection_manager::v3::HttpFilter;

class TestFilter : public Filter {
public:
  using Filter::Filter;

  // Filter
  RetryStatePtr createRetryState(const RetryPolicy&, Http::RequestHeaderMap&,
                                 const Upstream::ClusterInfo&,
                                 Server::Configuration::CommonFactoryContext&, Event::Dispatcher&,
                                 Upstream::ResourcePriority) override {
    EXPECT_EQ(nullptr, retry_state_);
    retry_state_ = new NiceMock<MockRetryState>();
    return RetryStatePtr{retry_state_};
  }

  const Network::Connection* downstreamConnection() const override {
    return &downstream_connection_;
  }

  NiceMock<Network::MockConnection> downstream_connection_;
  MockRetryState* retry_state_{};
};

// An upstream HTTP filter that tracks its own lifecycle. It is used to detect the router
// driving decode callbacks on a filter that has already been destroyed.
class LifecycleTrackingFilter : public Http::StreamDecoderFilter {
public:
  // Http::StreamDecoderFilter
  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap&, bool) override {
    ++decode_headers_;
    EXPECT_FALSE(destroyed_);
    return Http::FilterHeadersStatus::Continue;
  }
  Http::FilterDataStatus decodeData(Buffer::Instance&, bool) override {
    ++decode_data_;
    EXPECT_FALSE(destroyed_);
    return Http::FilterDataStatus::Continue;
  }
  Http::FilterTrailersStatus decodeTrailers(Http::RequestTrailerMap&) override {
    ++decode_trailers_;
    EXPECT_FALSE(destroyed_);
    return Http::FilterTrailersStatus::Continue;
  }
  void setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) override {
    callbacks_ = &callbacks;
  }
  void onDestroy() override { destroyed_ = true; }

  Http::StreamDecoderFilterCallbacks* callbacks_{};
  bool destroyed_{false};
  int decode_headers_{0};
  int decode_data_{0};
  int decode_trailers_{0};
};

// Records what the router hands to the factory of an upstream HTTP filter.
class StatsRecordingFilterFactory : public Server::Configuration::UpstreamHttpFilterConfigFactory {
public:
  absl::StatusOr<Http::FilterFactoryCb> createHttpFilterFactoryFromProto(
      const Protobuf::Message&, Server::Configuration::ServerFactoryContext& context,
      Server::Configuration::ExtraFactoryContext& extra_context) override {
    stats_prefix_ = extra_context.stats_prefix;
    scope_ = &extra_context.scopeOr(context);
    stats_prefix_scope_ = &extra_context.statsPrefixScopeOr(context);
    stats_prefix_or_ = extra_context.statsPrefixOr();
    return [](Http::FilterChainFactoryCallbacks&) {};
  }
  bool isUnifiedFilter() override { return true; }
  ProtobufTypes::MessagePtr createEmptyConfigProto() override {
    return std::make_unique<test::integration::filters::PassthroughFilterConfig>();
  }
  std::string name() const override { return "stats-recording-filter"; }

  std::string stats_prefix_;
  Stats::Scope* scope_{};
  Stats::Scope* stats_prefix_scope_{};
  std::string stats_prefix_or_;
};

class RouterUpstreamFilterTest : public testing::Test {
public:
  void init(std::vector<HttpFilter> upstream_filters, const std::string& stats_prefix = "prefix.",
            OptRef<Stats::Scope> stats_prefix_scope = {}) {
    envoy::extensions::filters::http::router::v3::Router router_proto;
    static const std::string cluster_name = "cluster_0";

    cluster_info_ = std::make_shared<NiceMock<Upstream::MockClusterInfo>>();
    ON_CALL(*cluster_info_, name()).WillByDefault(ReturnRef(cluster_name));
    ON_CALL(*cluster_info_, observabilityName()).WillByDefault(ReturnRef(cluster_name));
    callbacks_.stream_info_.upstream_cluster_info_ = cluster_info_;
    EXPECT_CALL(callbacks_.dispatcher_, deferredDelete_).Times(testing::AnyNumber());
    for (const auto& filter : upstream_filters) {
      *router_proto.add_upstream_http_filters() = filter;
    }

    auto extra_context = Server::Configuration::ExtraFactoryContext::create(context_, stats_prefix);
    extra_context.stats_prefix_scope = stats_prefix_scope;
    config_ = *FilterConfig::create(context_.server_factory_context_, extra_context,
                                    ShadowWriterPtr(new MockShadowWriter()), router_proto);
    router_ = std::make_shared<TestFilter>(config_, config_->default_stats_);
    router_->setDecoderFilterCallbacks(callbacks_);
    EXPECT_CALL(callbacks_.dispatcher_, pushTrackedObject(_)).Times(testing::AnyNumber());
    EXPECT_CALL(callbacks_.dispatcher_, popTrackedObject(_)).Times(testing::AnyNumber());

    upstream_locality_.set_zone("to_az");
    context_.server_factory_context_.cluster_manager_.initializeThreadLocalClusters(
        {"fake_cluster"});
    ON_CALL(
        *context_.server_factory_context_.cluster_manager_.thread_local_cluster_.conn_pool_.host_,
        address())
        .WillByDefault(Return(host_address_));
    ON_CALL(
        *context_.server_factory_context_.cluster_manager_.thread_local_cluster_.conn_pool_.host_,
        locality())
        .WillByDefault(ReturnRef(upstream_locality_));
    ON_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_, chooseHost(_))
        .WillByDefault([this] {
          return Upstream::HostSelectionResponse{
              context_.server_factory_context_.cluster_manager_.thread_local_cluster_.lb_.host_};
        });
    router_->downstream_connection_.stream_info_.downstream_connection_info_provider_
        ->setLocalAddress(host_address_);
    router_->downstream_connection_.stream_info_.downstream_connection_info_provider_
        ->setRemoteAddress(Network::Utility::parseInternetAddressAndPortNoThrow("1.2.3.4:80"));
  }

  Http::TestRequestHeaderMapImpl run() {
    NiceMock<Http::MockRequestEncoder> encoder;
    Http::ResponseDecoder* response_decoder = nullptr;

    EXPECT_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_.conn_pool_,
                newStream(_, _, _))
        .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                      const Http::ConnectionPool::Instance::StreamOptions&)
                      -> Http::ConnectionPool::Cancellable* {
          response_decoder = &decoder;
          EXPECT_CALL(encoder.stream_, connectionInfoProvider())
              .WillRepeatedly(ReturnRef(connection_info1_));
          callbacks.onPoolReady(encoder,
                                context_.server_factory_context_.cluster_manager_
                                    .thread_local_cluster_.conn_pool_.host_,
                                stream_info_, Http::Protocol::Http10);
          return nullptr;
        });

    Http::TestRequestHeaderMapImpl headers;
    HttpTestUtility::addDefaultHeaders(headers);
    router_->decodeHeaders(headers, true);

    EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
        .WillOnce(Return(RetryStatus::No));

    Http::ResponseHeaderMapPtr response_headers(new Http::TestResponseHeaderMapImpl());
    response_headers->setStatus(200);

    EXPECT_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_.conn_pool_
                    .host_->outlier_detector_,
                putResult(_, std::optional<uint64_t>(200)));
    // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage)
    response_decoder->decodeHeaders(std::move(response_headers), true);
    return headers;
  }

  NiceMock<Server::Configuration::MockFactoryContext> context_;

  envoy::config::core::v3::Locality upstream_locality_;
  Network::Address::InstanceConstSharedPtr host_address_{
      *Network::Utility::resolveUrl("tcp://10.0.0.5:9211")};
  Network::Address::InstanceConstSharedPtr upstream_local_address1_{
      *Network::Utility::resolveUrl("tcp://10.0.0.5:10211")};
  Network::ConnectionInfoSetterImpl connection_info1_{upstream_local_address1_,
                                                      upstream_local_address1_};

  NiceMock<Http::MockStreamDecoderFilterCallbacks> callbacks_;
  std::shared_ptr<FilterConfig> config_;
  std::shared_ptr<TestFilter> router_;
  std::shared_ptr<NiceMock<Upstream::MockClusterInfo>> cluster_info_;
  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
};

TEST_F(RouterUpstreamFilterTest, UpstreamFilter) {
  HttpFilter add_header_filter;
  add_header_filter.set_name("add-header-filter");
  test::integration::filters::AddHeaderEmptyFilterConfig add_header_config;
  std::ignore = add_header_filter.mutable_typed_config()->PackFrom(add_header_config);

  HttpFilter codec_filter;
  codec_filter.set_name("envoy.filters.http.upstream_codec");
  envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec upstream_codec_config;
  std::ignore = codec_filter.mutable_typed_config()->PackFrom(upstream_codec_config);

  init({add_header_filter, codec_filter});
  auto headers = run();
  EXPECT_FALSE(headers.get(Http::LowerCaseString("x-header-to-add")).empty());
}

// Regression test for decode-after-destroy of the upstream HTTP filter chain.
//
// A circuit breaker overflow surfacing synchronously inside
// ConnPoolImplBase::newStream() (pending requests overflow, connection limit
// load shedding, or max requests overflow when a ready client exists) resets
// the upstream request and deferred-deletes it before newStream() returns.
// Deferred deletion runs UpstreamRequest::deleteIsPending() -> cleanUp() ->
// destroyFilters() synchronously, so every upstream HTTP filter has already
// seen onDestroy() when UpstreamRequest::acceptHeadersFromRouter() resumes and
// drives decodeHeaders() on the destroyed filter chain. Native C++ filters
// tolerate decode-after-destroy; the dynamic modules HTTP filter does not: it
// releases its in-module filter in onDestroy() and dereferences stale state
// when decode headers run afterwards. acceptHeadersFromRouter() must not
// continue filter chain processing when the request was reset inside
// newStream().
TEST_F(RouterUpstreamFilterTest, SyncPoolFailureDoesNotDecodeAfterDestroy) {
  auto filter = std::make_shared<LifecycleTrackingFilter>();

  HttpFilter codec_filter;
  codec_filter.set_name("envoy.filters.http.upstream_codec");
  envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec upstream_codec_config;
  std::ignore = codec_filter.mutable_typed_config()->PackFrom(upstream_codec_config);

  init({codec_filter});

  // The upstream request resolves the cluster through the thread-local cluster, so point its
  // cluster info at our instrumented mock.
  ON_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_, info())
      .WillByDefault(Return(cluster_info_));

  // Install the tracking filter ahead of the codec filter via the cluster's filter chain
  // factory, which takes precedence over the router-specified chain.
  EXPECT_CALL(*cluster_info_, createFilterChain(_))
      .WillOnce([&](Http::FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.addStreamDecoderFilter(filter);
        // Fall through to the router-specified chain, which provides the codec filter.
        return false;
      });

  // Fail the pool synchronously inside newStream(), the way pending requests circuit
  // breaker overflow does in ConnPoolImplBase::newStreamImpl().
  EXPECT_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_.conn_pool_,
              newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder&, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        callbacks.onPoolFailure(Http::ConnectionPool::PoolFailureReason::Overflow,
                                "max pending streams overflow",
                                context_.server_factory_context_.cluster_manager_
                                    .thread_local_cluster_.conn_pool_.host_);
        return nullptr;
      });

  // The request should shed cleanly with a 503.
  EXPECT_CALL(callbacks_, sendLocalReply(Http::Code::ServiceUnavailable, _, _, _, _));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // The synchronous overflow reset the upstream request, which ran cleanUp() and
  // onDestroy() on the upstream HTTP filters before newStream() returned.
  EXPECT_TRUE(filter->destroyed_);
  // The destroyed filter chain must not be driven any further.
  EXPECT_EQ(0, filter->decode_headers_);
  EXPECT_EQ(0, filter->decode_data_);
  EXPECT_EQ(0, filter->decode_trailers_);
}

// Regression test for a use-after-free at teardown. A dynamic (ECDS) upstream HTTP filter causes
// FilterConfig to create a Filter::FilterConfigSubscription, which holds a raw reference to the
// filter config provider manager and dereferences it from its destructor. That manager is an
// *unpinned* singleton, so it survives only as long as something holds a strong reference to it:
// FilterConfig must be that holder for the providers it owns.
TEST_F(RouterUpstreamFilterTest, DynamicFilterKeepsConfigProviderManagerAlive) {
  HttpFilter dynamic_filter;
  dynamic_filter.set_name("dynamic-filter");
  auto* config_discovery = dynamic_filter.mutable_config_discovery();
  config_discovery->mutable_config_source()->mutable_ads();
  config_discovery->add_type_urls(
      "type.googleapis.com/test.integration.filters.AddHeaderEmptyFilterConfig");

  HttpFilter codec_filter;
  codec_filter.set_name("envoy.filters.http.upstream_codec");
  envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec upstream_codec_config;
  std::ignore = codec_filter.mutable_typed_config()->PackFrom(upstream_codec_config);

  init({dynamic_filter, codec_filter});
  ASSERT_NE(nullptr, config_);

  // Looking the singleton up again returns the live instance if one exists and creates a fresh one
  // otherwise. Binding it to a weak_ptr and letting the returned strong reference expire at the end
  // of the statement therefore reports whether `config_` is keeping the manager alive: without that
  // reference, the manager created during init() is already gone and every subscription it owns is
  // left holding a dangling reference.
  std::weak_ptr<Http::UpstreamFilterConfigProviderManager> manager =
      Http::FilterChainUtility::createSingletonUpstreamFilterConfigProviderManager(
          context_.server_factory_context_);
  EXPECT_FALSE(manager.expired());

  // Destroying the router config destroys the providers and their subscription, which writes
  // through that reference. The manager must still be alive at that point (this is where ASAN
  // reports the use-after-free without the fix) and may be released only afterwards.
  router_.reset();
  config_.reset();
  EXPECT_TRUE(manager.expired());
}

class RouterUpstreamFilterStatsTest : public RouterUpstreamFilterTest {
public:
  void initWithRecordingFilter(const std::string& stats_prefix,
                               OptRef<Stats::Scope> stats_prefix_scope = {}) {
    HttpFilter recording_filter;
    recording_filter.set_name("stats-recording-filter");
    std::ignore = recording_filter.mutable_typed_config()->PackFrom(
        test::integration::filters::PassthroughFilterConfig());

    HttpFilter codec_filter;
    codec_filter.set_name("envoy.filters.http.upstream_codec");
    envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec upstream_codec_config;
    std::ignore = codec_filter.mutable_typed_config()->PackFrom(upstream_codec_config);

    init({recording_filter, codec_filter}, stats_prefix, stats_prefix_scope);
  }

  StatsRecordingFilterFactory factory_;
  Registry::InjectFactory<Server::Configuration::UpstreamHttpFilterConfigFactory> registration_{
      factory_};
};

TEST_F(RouterUpstreamFilterStatsTest, NoStatsPrefixScope) {
  initWithRecordingFilter("http.ingress.");

  EXPECT_EQ("http.ingress.rq_total", config_->default_stats_.rq_total_.name());
  // The prefix is passed as is rather than re-decoded from a stat name, which drops the trailing
  // dot.
  EXPECT_EQ("http.ingress.", factory_.stats_prefix_);
  EXPECT_EQ(&context_.scope(), factory_.scope_);
  EXPECT_EQ(&context_.scope(), factory_.stats_prefix_scope_);
  EXPECT_EQ("http.ingress.", factory_.stats_prefix_or_);
}

TEST_F(RouterUpstreamFilterStatsTest, StatsPrefixScope) {
  // Named differently from the prefix to tell which one the stats got their name from.
  Stats::ScopeSharedPtr prefixed_scope = context_.scope().createScope("prefixed.");
  initWithRecordingFilter("http.ingress.", *prefixed_scope);

  EXPECT_EQ("prefixed.rq_total", config_->default_stats_.rq_total_.name());
  // The vhost, vcluster and route level stats stay in the root scope.
  EXPECT_EQ(&context_.scope(), &config_->scope_);

  EXPECT_EQ("http.ingress.", factory_.stats_prefix_);
  EXPECT_EQ(&context_.scope(), factory_.scope_);
  EXPECT_EQ(prefixed_scope.get(), factory_.stats_prefix_scope_);
  EXPECT_EQ("", factory_.stats_prefix_or_);
}

// TODO(wbpcode): remove this test once the
// envoy.reloadable_features.ecds_filter_use_parent_stats_prefix runtime flag is removed.
TEST_F(RouterUpstreamFilterStatsTest, StatsPrefixScopeNotGivenToOtherPrefix) {
  Stats::ScopeSharedPtr prefixed_scope = context_.scope().createScope("prefixed.");
  initWithRecordingFilter("http.ingress.", *prefixed_scope);

  // E.g. an ECDS filter that is created with the prefix of its subscription.
  const std::string other_prefix = "extension_config_discovery.upstream_http_filter.foo.";
  auto extra_context =
      Server::Configuration::ExtraFactoryContext::create(*config_->upstream_ctx_, other_prefix);
  EXPECT_FALSE(extra_context.stats_prefix_scope.has_value());
  EXPECT_EQ(other_prefix, extra_context.statsPrefixOr());
}

TEST_F(RouterUpstreamFilterStatsTest, StatsPrefixScopeWithLegacyEmptyPrefix) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.upstream_http_filters_correct_stats_prefix", "false"}});
  Stats::ScopeSharedPtr prefixed_scope = context_.scope().createScope("prefixed.");
  initWithRecordingFilter("http.ingress.", *prefixed_scope);

  EXPECT_EQ("", factory_.stats_prefix_);
  EXPECT_EQ(&context_.scope(), factory_.stats_prefix_scope_);
  EXPECT_EQ("", factory_.stats_prefix_or_);
}

TEST_F(RouterUpstreamFilterTest, DownstreamStreamInfoAccessor) {
  auto filter = std::make_shared<LifecycleTrackingFilter>();

  HttpFilter codec_filter;
  codec_filter.set_name("envoy.filters.http.upstream_codec");
  envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec upstream_codec_config;
  std::ignore = codec_filter.mutable_typed_config()->PackFrom(upstream_codec_config);

  init({codec_filter});

  ON_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_, info())
      .WillByDefault(Return(cluster_info_));

  EXPECT_CALL(*cluster_info_, createFilterChain(_))
      .WillOnce([&](Http::FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.addStreamDecoderFilter(filter);
        return false;
      });

  run();

  ASSERT_NE(nullptr, filter->callbacks_);
  ASSERT_TRUE(filter->callbacks_->upstreamCallbacks().has_value());
  EXPECT_EQ(&callbacks_.streamInfo(),
            &filter->callbacks_->upstreamCallbacks()->downstreamStreamInfo());
  EXPECT_NE(&callbacks_.streamInfo(),
            &filter->callbacks_->upstreamCallbacks()->upstreamStreamInfo());

  NiceMock<Http::MockUpstreamStreamFilterCallbacks> mock_upstream_callbacks;
  EXPECT_EQ(&mock_upstream_callbacks.downstream_stream_info_,
            &mock_upstream_callbacks.downstreamStreamInfo());
  EXPECT_EQ(&mock_upstream_callbacks.upstream_stream_info_,
            &mock_upstream_callbacks.upstreamStreamInfo());
}

class StateRecordingUpstreamFilter : public Http::StreamFilter {
public:
  struct AttemptState {
    uint32_t attempt_num{0};
    Http::StreamDecoderFilterCallbacks* decoder_callbacks{nullptr};
    Http::StreamEncoderFilterCallbacks* encoder_callbacks{nullptr};
    bool stream_info_matches_upstream_in_setup{false};
    bool dynamic_metadata_matches_downstream_in_setup{false};
    bool route_present_in_setup{false};
    bool parent_stream_info_matches_downstream{false};
    std::string observed_downstream_fc_key_on_decode;
    std::string observed_downstream_req_key_on_decode;
    bool observed_attempt1_fc_on_decode{false};
    bool observed_attempt1_req_on_decode{false};
    bool observed_cross_retry_on_decode{false};
    std::string observed_ds_meta_on_decode;
    std::string observed_override_meta_on_decode;
    bool observed_attempt1_meta_on_decode{false};
  };

  explicit StateRecordingUpstreamFilter(std::shared_ptr<AttemptState> state,
                                        StreamInfo::StreamInfo* expected_downstream_info)
      : state_(std::move(state)), expected_downstream_info_(expected_downstream_info) {}

  void onDestroy() override {}

  void setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) override {
    state_->decoder_callbacks = &callbacks;
    state_->stream_info_matches_upstream_in_setup =
        (&callbacks.streamInfo() == &callbacks.upstreamCallbacks()->upstreamStreamInfo()) &&
        (&callbacks.streamInfo() != expected_downstream_info_);
    state_->dynamic_metadata_matches_downstream_in_setup =
        (&callbacks.streamInfo().dynamicMetadata() ==
         &expected_downstream_info_->dynamicMetadata());
    state_->route_present_in_setup = callbacks.streamInfo().route().has_value();
    state_->parent_stream_info_matches_downstream =
        callbacks.streamInfo().parentStreamInfo().ptr() == expected_downstream_info_;

    // Client Connection, FilterChain, and Request writes on streamInfo().filterState() during
    // createFilterChain (before onPoolReady binds backend L4 connection FilterState).
    callbacks.streamInfo().filterState()->setData(
        absl::StrCat("ds_conn_setup_attempt_", state_->attempt_num),
        std::make_unique<StringAccessorImpl>(absl::StrCat("ds_conn_", state_->attempt_num)),
        StreamInfo::FilterState::LifeSpan::Connection);
    callbacks.streamInfo().filterState()->setData(
        absl::StrCat("fc_setup_attempt_", state_->attempt_num),
        std::make_unique<StringAccessorImpl>(absl::StrCat("fc_setup_", state_->attempt_num)),
        StreamInfo::FilterState::LifeSpan::FilterChain);
    callbacks.streamInfo().filterState()->setData(
        absl::StrCat("req_setup_attempt_", state_->attempt_num),
        std::make_unique<StringAccessorImpl>(absl::StrCat("req_setup_", state_->attempt_num)),
        StreamInfo::FilterState::LifeSpan::Request);
  }

  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap&, bool) override {
    auto& si = state_->decoder_callbacks->streamInfo();
    if (const auto* obj = si.filterState()->getDataReadOnly<StringAccessor>("downstream_fc_key");
        obj != nullptr) {
      state_->observed_downstream_fc_key_on_decode = std::string(obj->asString());
    }
    if (const auto* obj = si.filterState()->getDataReadOnly<StringAccessor>("downstream_req_key");
        obj != nullptr) {
      state_->observed_downstream_req_key_on_decode = std::string(obj->asString());
    }
    state_->observed_attempt1_fc_on_decode = si.filterState()->hasDataWithName("attempt1_only_fc");
    state_->observed_attempt1_req_on_decode =
        si.filterState()->hasDataWithName("attempt1_only_req");
    state_->observed_cross_retry_on_decode =
        si.filterState()->hasDataWithName("attempt1_cross_retry");

    const auto& fm = si.dynamicMetadata().filter_metadata();
    if (auto it = fm.find("test_ns"); it != fm.end()) {
      const auto& fields = it->second.fields();
      if (auto fit = fields.find("ds_key"); fit != fields.end()) {
        state_->observed_ds_meta_on_decode = fit->second.string_value();
      }
      if (auto fit = fields.find("override_key"); fit != fields.end()) {
        state_->observed_override_meta_on_decode = fit->second.string_value();
      }
      state_->observed_attempt1_meta_on_decode = fields.contains("attempt1_meta");
    }

    // Write backend L4 connection state post-onPoolReady via upstreamInfo()->upstreamFilterState().
    if (si.upstreamInfo() != nullptr && si.upstreamInfo()->upstreamFilterState() != nullptr) {
      si.upstreamInfo()->upstreamFilterState()->setData(
          absl::StrCat("backend_conn_attempt_", state_->attempt_num),
          std::make_unique<StringAccessorImpl>("backend_conn_val"),
          StreamInfo::FilterState::LifeSpan::Connection);
    }

    if (state_->attempt_num == 1) {
      si.filterState()->setData("attempt1_only_fc", std::make_unique<StringAccessorImpl>("val1_fc"),
                                StreamInfo::FilterState::LifeSpan::FilterChain);
      si.filterState()->setData("attempt1_only_req",
                                std::make_unique<StringAccessorImpl>("val1_req"),
                                StreamInfo::FilterState::LifeSpan::Request);
      si.filterState()->setData("downstream_fc_key",
                                std::make_unique<StringAccessorImpl>("attempt1_fc_override"),
                                StreamInfo::FilterState::LifeSpan::FilterChain);
      si.filterState()->setData("downstream_req_key",
                                std::make_unique<StringAccessorImpl>("attempt1_req_override"),
                                StreamInfo::FilterState::LifeSpan::Request);
      si.filterState()->setData("attempt1_cross_retry",
                                std::make_unique<StringAccessorImpl>("shared_from_attempt1"),
                                StreamInfo::FilterState::LifeSpan::Request);
      Protobuf::Struct meta;
      (*meta.mutable_fields())["attempt1_meta"].set_string_value("m1");
      (*meta.mutable_fields())["override_key"].set_string_value("attempt1");
      si.setDynamicMetadata("test_ns", meta);
    } else {
      si.filterState()->setData("attempt2_fc", std::make_unique<StringAccessorImpl>("val2_fc"),
                                StreamInfo::FilterState::LifeSpan::FilterChain);
      si.filterState()->setData("attempt2_req", std::make_unique<StringAccessorImpl>("val2_req"),
                                StreamInfo::FilterState::LifeSpan::Request);
      si.filterState()->setData("downstream_fc_key",
                                std::make_unique<StringAccessorImpl>("attempt2_fc_override"),
                                StreamInfo::FilterState::LifeSpan::FilterChain);
      si.filterState()->setData("downstream_req_key",
                                std::make_unique<StringAccessorImpl>("attempt2_req_override"),
                                StreamInfo::FilterState::LifeSpan::Request);
      Protobuf::Struct meta;
      (*meta.mutable_fields())["attempt2_meta"].set_string_value("m2");
      (*meta.mutable_fields())["override_key"].set_string_value("attempt2");
      si.setDynamicMetadata("test_ns", meta);
    }
    return Http::FilterHeadersStatus::Continue;
  }

  Http::FilterDataStatus decodeData(Buffer::Instance&, bool) override {
    return Http::FilterDataStatus::Continue;
  }
  Http::FilterTrailersStatus decodeTrailers(Http::RequestTrailerMap&) override {
    return Http::FilterTrailersStatus::Continue;
  }
  void setEncoderFilterCallbacks(Http::StreamEncoderFilterCallbacks& callbacks) override {
    state_->encoder_callbacks = &callbacks;
  }
  Http::Filter1xxHeadersStatus encode1xxHeaders(Http::ResponseHeaderMap&) override {
    return Http::Filter1xxHeadersStatus::Continue;
  }
  Http::FilterHeadersStatus encodeHeaders(Http::ResponseHeaderMap&, bool) override {
    return Http::FilterHeadersStatus::Continue;
  }
  Http::FilterDataStatus encodeData(Buffer::Instance&, bool) override {
    auto& si = state_->encoder_callbacks->streamInfo();
    // Post-commit FilterState write-through.
    si.filterState()->setData("post_commit_fs", std::make_unique<StringAccessorImpl>("post_val"),
                              StreamInfo::FilterState::LifeSpan::FilterChain);
    // Post-commit response flag, custom flag, details, and trace reason sync before onUpstreamData.
    si.setResponseFlag(StreamInfo::CoreResponseFlag::FaultInjected);
    si.addCustomFlag("UPSTREAM_DATA_FLAG");
    si.setResponseCodeDetails("upstream_encode_data_details");
    si.setTraceReason(Tracing::Reason::ServiceForced);
    // Direct non-const dynamicMetadata() mutation (e.g. Lua / DynamicModules pattern).
    (*(*si.dynamicMetadata().mutable_filter_metadata())["test_ns"].mutable_fields())["data_meta"]
        .set_string_value("from_encode_data");
    return Http::FilterDataStatus::Continue;
  }
  Http::FilterTrailersStatus encodeTrailers(Http::ResponseTrailerMap&) override {
    auto& si = state_->encoder_callbacks->streamInfo();
    si.addCustomFlag("UPSTREAM_TRAILER_FLAG");
    si.setResponseCodeDetails("upstream_encode_trailers_details");
    Protobuf::Struct meta;
    (*meta.mutable_fields())["trailer_meta"].set_string_value("from_encode_trailers");
    si.setDynamicMetadata("test_ns", meta);
    return Http::FilterTrailersStatus::Continue;
  }
  Http::FilterMetadataStatus encodeMetadata(Http::MetadataMap&) override {
    return Http::FilterMetadataStatus::Continue;
  }

private:
  std::shared_ptr<AttemptState> state_;
  StreamInfo::StreamInfo* expected_downstream_info_;
};

TEST_F(RouterUpstreamFilterTest,
       UpstreamFilterStateRetryIsolationCommitAndLiveDynamicMetadataDelegation) {
  HttpFilter codec_filter;
  codec_filter.set_name("envoy.filters.http.upstream_codec");
  envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec upstream_codec_config;
  std::ignore = codec_filter.mutable_typed_config()->PackFrom(upstream_codec_config);

  init({codec_filter});
  ON_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_, info())
      .WillByDefault(Return(cluster_info_));

  // Seed initial downstream FilterState and DynamicMetadata.
  callbacks_.stream_info_.filterState()->setData(
      "downstream_fc_key", std::make_unique<StringAccessorImpl>("initial_fc_val"),
      StreamInfo::FilterState::LifeSpan::FilterChain);
  callbacks_.stream_info_.filterState()->setData(
      "downstream_req_key", std::make_unique<StringAccessorImpl>("initial_req_val"),
      StreamInfo::FilterState::LifeSpan::Request);
  callbacks_.stream_info_.filterState()->setData(
      "ds_untouched", std::make_unique<StringAccessorImpl>("ds_only_val"),
      StreamInfo::FilterState::LifeSpan::Request);
  {
    Protobuf::Struct ds_meta;
    (*ds_meta.mutable_fields())["ds_key"].set_string_value("ds_val");
    (*ds_meta.mutable_fields())["override_key"].set_string_value("ds_orig");
    callbacks_.stream_info_.setDynamicMetadata("test_ns", ds_meta);
  }

  std::vector<std::shared_ptr<StateRecordingUpstreamFilter::AttemptState>> attempts;
  EXPECT_CALL(*cluster_info_, createFilterChain(_))
      .WillRepeatedly(Invoke([&](Http::FilterChainFactoryCallbacks& cb) -> bool {
        auto state = std::make_shared<StateRecordingUpstreamFilter::AttemptState>();
        state->attempt_num = attempts.size() + 1;
        attempts.push_back(state);
        cb.addStreamFilter(
            std::make_shared<StateRecordingUpstreamFilter>(state, &callbacks_.streamInfo()));
        return false;
      }));

  NiceMock<Http::MockRequestEncoder> encoder1;
  NiceMock<Http::MockRequestEncoder> encoder2;
  Http::ResponseDecoder* response_decoder1 = nullptr;
  Http::ResponseDecoder* response_decoder2 = nullptr;
  NiceMock<StreamInfo::MockStreamInfo> conn_stream_info1;
  NiceMock<StreamInfo::MockStreamInfo> conn_stream_info2;

  EXPECT_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_.conn_pool_,
              newStream(_, _, _))
      .WillOnce(Invoke([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& cb,
                           const Http::ConnectionPool::Instance::StreamOptions&)
                           -> Http::ConnectionPool::Cancellable* {
        response_decoder1 = &decoder;
        EXPECT_CALL(encoder1.stream_, connectionInfoProvider())
            .WillRepeatedly(ReturnRef(connection_info1_));
        cb.onPoolReady(encoder1,
                       context_.server_factory_context_.cluster_manager_.thread_local_cluster_
                           .conn_pool_.host_,
                       conn_stream_info1, Http::Protocol::Http11);
        return nullptr;
      }))
      .WillOnce(Invoke([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& cb,
                           const Http::ConnectionPool::Instance::StreamOptions&)
                           -> Http::ConnectionPool::Cancellable* {
        response_decoder2 = &decoder;
        EXPECT_CALL(encoder2.stream_, connectionInfoProvider())
            .WillRepeatedly(ReturnRef(connection_info1_));
        cb.onPoolReady(encoder2,
                       context_.server_factory_context_.cluster_manager_.thread_local_cluster_
                           .conn_pool_.host_,
                       conn_stream_info2, Http::Protocol::Http11);
        return nullptr;
      }));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  ASSERT_EQ(1u, attempts.size());
  EXPECT_TRUE(attempts[0]->stream_info_matches_upstream_in_setup);
  EXPECT_TRUE(attempts[0]->dynamic_metadata_matches_downstream_in_setup);
  EXPECT_TRUE(attempts[0]->route_present_in_setup);
  EXPECT_TRUE(attempts[0]->parent_stream_info_matches_downstream);
  EXPECT_EQ("initial_fc_val", attempts[0]->observed_downstream_fc_key_on_decode);
  EXPECT_EQ("initial_req_val", attempts[0]->observed_downstream_req_key_on_decode);
  EXPECT_FALSE(attempts[0]->observed_attempt1_fc_on_decode);
  EXPECT_FALSE(attempts[0]->observed_attempt1_req_on_decode);
  EXPECT_FALSE(attempts[0]->observed_cross_retry_on_decode);
  EXPECT_EQ("ds_val", attempts[0]->observed_ds_meta_on_decode);
  EXPECT_EQ("ds_orig", attempts[0]->observed_override_meta_on_decode);
  EXPECT_TRUE(conn_stream_info1.filterState()->hasDataWithName("backend_conn_attempt_1"));
  EXPECT_FALSE(conn_stream_info1.filterState()->hasDataWithName("ds_conn_setup_attempt_1"));
  EXPECT_TRUE(callbacks_.stream_info_.filterState()->hasDataWithName("ds_conn_setup_attempt_1"));
  EXPECT_FALSE(callbacks_.stream_info_.filterState()->hasDataWithName("backend_conn_attempt_1"));

  // Attempt 1 fails with 503 and triggers retry.
  RetryState::DoRetryHeaderCallback retry_callback;
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Invoke([&](const Http::ResponseHeaderMap&, const Http::RequestHeaderMap&,
                           RetryState::DoRetryHeaderCallback cb) {
        retry_callback = std::move(cb);
        return RetryStatus::Yes;
      }));

  auto response_headers1 = std::make_unique<Http::TestResponseHeaderMapImpl>(
      Http::TestResponseHeaderMapImpl{{":status", "503"}});
  response_decoder1->decodeHeaders(std::move(response_headers1), true);

  // Downstream FilterState was NOT polluted by failed Attempt 1's FilterChain writes, while
  // Attempt 1's Request writes and DynamicMetadata remain shared across upstream attempts.
  EXPECT_FALSE(callbacks_.stream_info_.filterState()->hasDataWithName("attempt1_only_fc"));
  EXPECT_FALSE(callbacks_.stream_info_.filterState()->hasDataWithName("fc_setup_attempt_1"));
  EXPECT_EQ("val1_req", callbacks_.stream_info_.filterState()
                            ->getDataReadOnly<StringAccessor>("attempt1_only_req")
                            ->asString());
  EXPECT_EQ("req_setup_1", callbacks_.stream_info_.filterState()
                               ->getDataReadOnly<StringAccessor>("req_setup_attempt_1")
                               ->asString());
  EXPECT_EQ("initial_fc_val", callbacks_.stream_info_.filterState()
                                  ->getDataReadOnly<StringAccessor>("downstream_fc_key")
                                  ->asString());
  EXPECT_EQ("attempt1_req_override", callbacks_.stream_info_.filterState()
                                         ->getDataReadOnly<StringAccessor>("downstream_req_key")
                                         ->asString());
  EXPECT_EQ("shared_from_attempt1", callbacks_.stream_info_.filterState()
                                        ->getDataReadOnly<StringAccessor>("attempt1_cross_retry")
                                        ->asString());
  EXPECT_TRUE(
      callbacks_.stream_info_.dynamicMetadata().filter_metadata().at("test_ns").fields().contains(
          "attempt1_meta"));
  EXPECT_EQ("attempt1", callbacks_.stream_info_.dynamicMetadata()
                            .filter_metadata()
                            .at("test_ns")
                            .fields()
                            .at("override_key")
                            .string_value());

  // Simulate a live downstream DynamicMetadata update before Attempt 2 runs; Attempt 2 sees it
  // immediately without copying.
  {
    Protobuf::Struct live_ds_meta;
    (*live_ds_meta.mutable_fields())["ds_key"].set_string_value("ds_live_updated");
    callbacks_.stream_info_.setDynamicMetadata("test_ns", live_ds_meta);
  }

  // Trigger Attempt 2.
  retry_callback(false);
  ASSERT_EQ(2u, attempts.size());
  EXPECT_TRUE(attempts[1]->stream_info_matches_upstream_in_setup);
  EXPECT_TRUE(attempts[1]->dynamic_metadata_matches_downstream_in_setup);
  EXPECT_EQ("initial_fc_val", attempts[1]->observed_downstream_fc_key_on_decode);
  EXPECT_EQ("attempt1_req_override", attempts[1]->observed_downstream_req_key_on_decode);
  EXPECT_FALSE(attempts[1]->observed_attempt1_fc_on_decode);
  EXPECT_TRUE(attempts[1]->observed_attempt1_req_on_decode);
  EXPECT_TRUE(attempts[1]->observed_cross_retry_on_decode);
  EXPECT_EQ("ds_live_updated", attempts[1]->observed_ds_meta_on_decode);
  EXPECT_EQ("attempt1", attempts[1]->observed_override_meta_on_decode);
  EXPECT_TRUE(attempts[1]->observed_attempt1_meta_on_decode);
  EXPECT_TRUE(conn_stream_info2.filterState()->hasDataWithName("backend_conn_attempt_2"));
  EXPECT_FALSE(conn_stream_info2.filterState()->hasDataWithName("ds_conn_setup_attempt_2"));
  EXPECT_TRUE(callbacks_.stream_info_.filterState()->hasDataWithName("ds_conn_setup_attempt_2"));

  // Attempt 2 succeeds with 200 headers (end_stream = false), followed by data and trailers.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  auto response_headers2 = std::make_unique<Http::TestResponseHeaderMapImpl>(
      Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder2->decodeHeaders(std::move(response_headers2), false);

  // Winning Attempt 2's FilterChain entries merge into downstream alongside its immediate Request
  // writes, while backend Connection state stays exclusively on upstreamFilterState().
  EXPECT_EQ("val2_fc", callbacks_.stream_info_.filterState()
                           ->getDataReadOnly<StringAccessor>("attempt2_fc")
                           ->asString());
  EXPECT_EQ("val2_req", callbacks_.stream_info_.filterState()
                            ->getDataReadOnly<StringAccessor>("attempt2_req")
                            ->asString());
  EXPECT_EQ("req_setup_2", callbacks_.stream_info_.filterState()
                               ->getDataReadOnly<StringAccessor>("req_setup_attempt_2")
                               ->asString());
  EXPECT_EQ("attempt2_fc_override", callbacks_.stream_info_.filterState()
                                        ->getDataReadOnly<StringAccessor>("downstream_fc_key")
                                        ->asString());
  EXPECT_EQ("attempt2_req_override", callbacks_.stream_info_.filterState()
                                         ->getDataReadOnly<StringAccessor>("downstream_req_key")
                                         ->asString());
  EXPECT_FALSE(callbacks_.stream_info_.filterState()->hasDataWithName("backend_conn_attempt_2"));
  EXPECT_TRUE(callbacks_.stream_info_.upstreamInfo()->upstreamFilterState()->hasDataWithName(
      "backend_conn_attempt_2"));
  EXPECT_FALSE(callbacks_.stream_info_.upstreamInfo()->upstreamFilterState()->hasDataWithName(
      "ds_conn_setup_attempt_2"));
  // upstreamFilterState() (%UPSTREAM_FILTER_STATE%) remains the backend L4 connection FilterState
  // and does not include downstream keys or upstream HTTP filter FilterChain/Request keys.
  EXPECT_FALSE(callbacks_.stream_info_.upstreamInfo()->upstreamFilterState()->hasDataWithName(
      "ds_untouched"));
  EXPECT_FALSE(callbacks_.stream_info_.upstreamInfo()->upstreamFilterState()->hasDataWithName(
      "attempt1_only_fc"));
  EXPECT_FALSE(callbacks_.stream_info_.upstreamInfo()->upstreamFilterState()->hasDataWithName(
      "attempt2_fc"));
  EXPECT_FALSE(callbacks_.stream_info_.upstreamInfo()->upstreamFilterState()->hasDataWithName(
      "attempt1_only_req"));
  EXPECT_FALSE(callbacks_.stream_info_.upstreamInfo()->upstreamFilterState()->hasDataWithName(
      "attempt2_req"));
  EXPECT_FALSE(callbacks_.stream_info_.upstreamInfo()->upstreamFilterState()->hasDataWithName(
      "attempt1_cross_retry"));

  const auto& committed_fields =
      callbacks_.stream_info_.dynamicMetadata().filter_metadata().at("test_ns").fields();
  EXPECT_EQ("ds_live_updated", committed_fields.at("ds_key").string_value());
  EXPECT_EQ("m2", committed_fields.at("attempt2_meta").string_value());
  EXPECT_EQ("attempt2", committed_fields.at("override_key").string_value());

  // Simulate a downstream response filter updating an existing dynamic metadata key in
  // encodeHeaders. Subsequent decodeData/decodeTrailers/cleanUp must NOT overwrite it back to
  // "ds_val".
  {
    Protobuf::Struct ds_resp_meta;
    (*ds_resp_meta.mutable_fields())["ds_key"].set_string_value("ds_updated_in_encode_headers");
    callbacks_.stream_info_.setDynamicMetadata("test_ns", ds_resp_meta);
  }

  // Send body data and trailers; verify post-commit write-through for FilterState and
  // syncStreamInfoFieldsToDownstream() before onUpstreamData / onUpstreamTrailers.
  EXPECT_CALL(callbacks_.stream_info_, setTraceReason(Tracing::Reason::ServiceForced));
  Buffer::OwnedImpl body("hello");
  response_decoder2->decodeData(body, false);
  EXPECT_EQ("post_val", callbacks_.stream_info_.filterState()
                            ->getDataReadOnly<StringAccessor>("post_commit_fs")
                            ->asString());
  EXPECT_TRUE(callbacks_.stream_info_.hasResponseFlag(StreamInfo::CoreResponseFlag::FaultInjected));
  EXPECT_EQ("UPSTREAM_DATA_FLAG", callbacks_.stream_info_.customFlags());
  EXPECT_EQ("upstream_encode_data_details",
            callbacks_.stream_info_.responseCodeDetails().value_or(""));
  EXPECT_EQ("from_encode_data", callbacks_.stream_info_.dynamicMetadata()
                                    .filter_metadata()
                                    .at("test_ns")
                                    .fields()
                                    .at("data_meta")
                                    .string_value());
  EXPECT_EQ("ds_updated_in_encode_headers", callbacks_.stream_info_.dynamicMetadata()
                                                .filter_metadata()
                                                .at("test_ns")
                                                .fields()
                                                .at("ds_key")
                                                .string_value());

  auto trailers = std::make_unique<Http::TestResponseTrailerMapImpl>(
      Http::TestResponseTrailerMapImpl{{"x-trailer", "1"}});
  response_decoder2->decodeTrailers(std::move(trailers));
  EXPECT_EQ("UPSTREAM_DATA_FLAG,UPSTREAM_TRAILER_FLAG", callbacks_.stream_info_.customFlags());
  EXPECT_EQ("upstream_encode_trailers_details",
            callbacks_.stream_info_.responseCodeDetails().value_or(""));
  EXPECT_EQ("from_encode_trailers", callbacks_.stream_info_.dynamicMetadata()
                                        .filter_metadata()
                                        .at("test_ns")
                                        .fields()
                                        .at("trailer_meta")
                                        .string_value());
  EXPECT_EQ("ds_updated_in_encode_headers", callbacks_.stream_info_.dynamicMetadata()
                                                .filter_metadata()
                                                .at("test_ns")
                                                .fields()
                                                .at("ds_key")
                                                .string_value());
}

class LocalReplyUpstreamFilter : public Http::PassThroughDecoderFilter {
public:
  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap&, bool) override {
    decoder_callbacks_->streamInfo().filterState()->setData(
        "local_reply_fs", std::make_unique<StringAccessorImpl>("from_local_reply_filter"),
        StreamInfo::FilterState::LifeSpan::FilterChain);
    Protobuf::Struct meta;
    (*meta.mutable_fields())["local_reply_meta"].set_string_value("meta_from_local_reply");
    decoder_callbacks_->streamInfo().setDynamicMetadata("test_ns", meta);
    decoder_callbacks_->sendLocalReply(Http::Code::Forbidden, "denied_by_upstream", nullptr,
                                       std::nullopt, "upstream_filter_denied");
    return Http::FilterHeadersStatus::StopIteration;
  }
};

TEST_F(RouterUpstreamFilterTest, UpstreamFilterSendLocalReplyCommitsStateAndPreservesOwner) {
  HttpFilter codec_filter;
  codec_filter.set_name("envoy.filters.http.upstream_codec");
  envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec upstream_codec_config;
  std::ignore = codec_filter.mutable_typed_config()->PackFrom(upstream_codec_config);

  init({codec_filter});
  ON_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_, info())
      .WillByDefault(Return(cluster_info_));

  EXPECT_CALL(*cluster_info_, createFilterChain(_))
      .WillOnce(Invoke([&](Http::FilterChainFactoryCallbacks& cb) -> bool {
        cb.setFilterConfigName("test-upstream-local-reply-filter");
        cb.addStreamDecoderFilter(std::make_shared<LocalReplyUpstreamFilter>());
        return false;
      }));

  EXPECT_CALL(callbacks_, sendLocalReply(Http::Code::Forbidden, _, _, _, "upstream_filter_denied"));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  ASSERT_TRUE(callbacks_.stream_info_.filterState()->hasDataWithName("local_reply_fs"));
  EXPECT_EQ("from_local_reply_filter", callbacks_.stream_info_.filterState()
                                           ->getDataReadOnly<StringAccessor>("local_reply_fs")
                                           ->asString());
  EXPECT_EQ("meta_from_local_reply", callbacks_.stream_info_.dynamicMetadata()
                                         .filter_metadata()
                                         .at("test_ns")
                                         .fields()
                                         .at("local_reply_meta")
                                         .string_value());
  ASSERT_TRUE(
      callbacks_.stream_info_.filterState()->hasDataWithName(Http::LocalReplyFilterStateKey));
  EXPECT_EQ("test-upstream-local-reply-filter",
            callbacks_.stream_info_.filterState()
                ->getDataReadOnly<Http::LocalReplyOwnerObject>(Http::LocalReplyFilterStateKey)
                ->serializeAsString());
  router_->onDestroy();
}

class ResetStreamUpstreamFilter : public Http::PassThroughDecoderFilter {
public:
  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap&, bool) override {
    decoder_callbacks_->streamInfo().filterState()->setData(
        "reset_stream_fs", std::make_unique<StringAccessorImpl>("from_reset_stream_filter"),
        StreamInfo::FilterState::LifeSpan::FilterChain);
    Protobuf::Struct meta;
    (*meta.mutable_fields())["reset_stream_meta"].set_string_value("meta_from_reset_stream");
    decoder_callbacks_->streamInfo().setDynamicMetadata("test_ns", meta);
    decoder_callbacks_->resetStream();
    return Http::FilterHeadersStatus::StopIteration;
  }
};

TEST_F(RouterUpstreamFilterTest, UpstreamFilterResetStreamCommitsStateOnTerminalReset) {
  HttpFilter codec_filter;
  codec_filter.set_name("envoy.filters.http.upstream_codec");
  envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec upstream_codec_config;
  std::ignore = codec_filter.mutable_typed_config()->PackFrom(upstream_codec_config);

  init({codec_filter});
  ON_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_, info())
      .WillByDefault(Return(cluster_info_));

  EXPECT_CALL(*cluster_info_, createFilterChain(_))
      .WillOnce(Invoke([&](Http::FilterChainFactoryCallbacks& cb) -> bool {
        cb.addStreamDecoderFilter(std::make_shared<ResetStreamUpstreamFilter>());
        return false;
      }));

  EXPECT_CALL(callbacks_, resetStream(_, _));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  ASSERT_TRUE(callbacks_.stream_info_.filterState()->hasDataWithName("reset_stream_fs"));
  EXPECT_EQ("from_reset_stream_filter", callbacks_.stream_info_.filterState()
                                            ->getDataReadOnly<StringAccessor>("reset_stream_fs")
                                            ->asString());
  EXPECT_EQ("meta_from_reset_stream", callbacks_.stream_info_.dynamicMetadata()
                                          .filter_metadata()
                                          .at("test_ns")
                                          .fields()
                                          .at("reset_stream_meta")
                                          .string_value());
  router_->onDestroy();
}

TEST_F(RouterUpstreamFilterTest, TerminalResetCommitsFinalAttemptState) {
  HttpFilter codec_filter;
  codec_filter.set_name("envoy.filters.http.upstream_codec");
  envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec upstream_codec_config;
  std::ignore = codec_filter.mutable_typed_config()->PackFrom(upstream_codec_config);

  init({codec_filter});
  ON_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_, info())
      .WillByDefault(Return(cluster_info_));

  std::vector<std::shared_ptr<StateRecordingUpstreamFilter::AttemptState>> attempts;
  EXPECT_CALL(*cluster_info_, createFilterChain(_))
      .WillRepeatedly(Invoke([&](Http::FilterChainFactoryCallbacks& cb) -> bool {
        auto state = std::make_shared<StateRecordingUpstreamFilter::AttemptState>();
        state->attempt_num = attempts.size() + 1;
        attempts.push_back(state);
        cb.addStreamFilter(
            std::make_shared<StateRecordingUpstreamFilter>(state, &callbacks_.streamInfo()));
        return false;
      }));

  EXPECT_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_.conn_pool_,
              newStream(_, _, _))
      .WillOnce(Invoke([&](Http::ResponseDecoder&, Http::ConnectionPool::Callbacks& cb,
                           const Http::ConnectionPool::Instance::StreamOptions&)
                           -> Http::ConnectionPool::Cancellable* {
        EXPECT_CALL(*router_->retry_state_, shouldRetryReset(_, _, _, _))
            .WillOnce(Return(RetryStatus::NoRetryLimitExceeded));
        cb.onPoolFailure(Http::ConnectionPool::PoolFailureReason::RemoteConnectionFailure,
                         "connect_fail",
                         context_.server_factory_context_.cluster_manager_.thread_local_cluster_
                             .conn_pool_.host_);
        return nullptr;
      }));

  EXPECT_CALL(callbacks_, sendLocalReply(Http::Code::ServiceUnavailable, _, _, _, _));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // The pre-pool FilterState written during createFilterChain on the terminal failed attempt
  // is committed when the reset terminates the downstream stream.
  ASSERT_EQ(1u, attempts.size());
  EXPECT_EQ("fc_setup_1", callbacks_.stream_info_.filterState()
                              ->getDataReadOnly<StringAccessor>("fc_setup_attempt_1")
                              ->asString());
  EXPECT_EQ("req_setup_1", callbacks_.stream_info_.filterState()
                               ->getDataReadOnly<StringAccessor>("req_setup_attempt_1")
                               ->asString());
}

TEST_F(RouterUpstreamFilterTest, LegacyBehaviorWhenRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.upstream_http_filters_use_upstream_stream_info", "false"}});

  auto filter = std::make_shared<LifecycleTrackingFilter>();

  HttpFilter codec_filter;
  codec_filter.set_name("envoy.filters.http.upstream_codec");
  envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec upstream_codec_config;
  std::ignore = codec_filter.mutable_typed_config()->PackFrom(upstream_codec_config);

  init({codec_filter});
  ON_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_, info())
      .WillByDefault(Return(cluster_info_));

  bool upstream_protocol_unset_pre_pool = false;
  EXPECT_CALL(*cluster_info_, createFilterChain(_))
      .WillOnce(Invoke([&](Http::FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.addStreamDecoderFilter(filter);
        upstream_protocol_unset_pre_pool =
            !filter->callbacks_->upstreamCallbacks()->upstreamStreamInfo().protocol().has_value();
        return false;
      }));

  run();

  ASSERT_NE(nullptr, filter->callbacks_);
  EXPECT_EQ(&callbacks_.streamInfo(), &filter->callbacks_->streamInfo());
  EXPECT_TRUE(upstream_protocol_unset_pre_pool);
}

TEST_F(RouterUpstreamFilterTest, InternalRedirectCommitsAttemptStateAndPreservesRequestLifeSpan) {
  HttpFilter codec_filter;
  codec_filter.set_name("envoy.filters.http.upstream_codec");
  envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec upstream_codec_config;
  std::ignore = codec_filter.mutable_typed_config()->PackFrom(upstream_codec_config);

  init({codec_filter});
  ON_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_, info())
      .WillByDefault(Return(cluster_info_));

  // Enable internal redirects on 302.
  ON_CALL(callbacks_.route_->route_entry_.internal_redirect_policy_, enabled())
      .WillByDefault(Return(true));
  ON_CALL(callbacks_.route_->route_entry_.internal_redirect_policy_,
          shouldRedirectForResponseCode(Http::Code::Found))
      .WillByDefault(Return(true));
  ON_CALL(callbacks_.route_->route_entry_.internal_redirect_policy_, maxInternalRedirects())
      .WillByDefault(Return(1));
  ON_CALL(callbacks_.route_->route_entry_.internal_redirect_policy_, isCrossSchemeRedirectAllowed())
      .WillByDefault(Return(true));

  // Seed downstream FilterChain and Request keys that will be overwritten at their respective
  // lifespans by the upstream filter.
  callbacks_.stream_info_.filterState()->setData(
      "downstream_fc_key", std::make_unique<StringAccessorImpl>("initial_fc_val"),
      StreamInfo::FilterState::LifeSpan::FilterChain);
  callbacks_.stream_info_.filterState()->setData(
      "downstream_req_key", std::make_unique<StringAccessorImpl>("initial_req_val"),
      StreamInfo::FilterState::LifeSpan::Request);

  auto state = std::make_shared<StateRecordingUpstreamFilter::AttemptState>();
  state->attempt_num = 2;
  EXPECT_CALL(*cluster_info_, createFilterChain(_))
      .WillOnce(Invoke([&](Http::FilterChainFactoryCallbacks& cb) -> bool {
        cb.addStreamFilter(
            std::make_shared<StateRecordingUpstreamFilter>(state, &callbacks_.streamInfo()));
        return false;
      }));

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  EXPECT_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_.conn_pool_,
              newStream(_, _, _))
      .WillOnce(Invoke([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& cb,
                           const Http::ConnectionPool::Instance::StreamOptions&)
                           -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        EXPECT_CALL(encoder.stream_, connectionInfoProvider())
            .WillRepeatedly(ReturnRef(connection_info1_));
        cb.onPoolReady(encoder,
                       context_.server_factory_context_.cluster_manager_.thread_local_cluster_
                           .conn_pool_.host_,
                       stream_info_, Http::Protocol::Http11);
        return nullptr;
      }));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  EXPECT_CALL(callbacks_, recreateStream(_)).WillOnce(Return(true));

  auto redirect_headers =
      std::make_unique<Http::TestResponseHeaderMapImpl>(Http::TestResponseHeaderMapImpl{
          {":status", "302"}, {"location", "http://www.winterland.com/redirected"}});
  response_decoder->decodeHeaders(std::move(redirect_headers), true);

  // Redirecting attempt's FilterChain FilterState is committed alongside its immediate Request
  // writes and delegated DynamicMetadata.
  EXPECT_EQ("val2_fc", callbacks_.stream_info_.filterState()
                           ->getDataReadOnly<StringAccessor>("attempt2_fc")
                           ->asString());
  EXPECT_EQ("val2_req", callbacks_.stream_info_.filterState()
                            ->getDataReadOnly<StringAccessor>("attempt2_req")
                            ->asString());
  EXPECT_EQ("attempt2_fc_override", callbacks_.stream_info_.filterState()
                                        ->getDataReadOnly<StringAccessor>("downstream_fc_key")
                                        ->asString());
  EXPECT_EQ("attempt2_req_override", callbacks_.stream_info_.filterState()
                                         ->getDataReadOnly<StringAccessor>("downstream_req_key")
                                         ->asString());
  EXPECT_EQ("m2", callbacks_.stream_info_.dynamicMetadata()
                      .filter_metadata()
                      .at("test_ns")
                      .fields()
                      .at("attempt2_meta")
                      .string_value());

  // Recreating the stream from parent() (LifeSpan::Request) preserves Request-scoped keys while
  // dropping FilterChain-scoped keys.
  StreamInfo::FilterStateImpl redirected_fs(callbacks_.stream_info_.filterState()->parent(),
                                            StreamInfo::FilterState::LifeSpan::FilterChain);
  EXPECT_EQ("val2_req", redirected_fs.getDataReadOnly<StringAccessor>("attempt2_req")->asString());
  EXPECT_EQ("attempt2_req_override",
            redirected_fs.getDataReadOnly<StringAccessor>("downstream_req_key")->asString());
  EXPECT_FALSE(redirected_fs.hasDataWithName("attempt2_fc"));
  EXPECT_FALSE(redirected_fs.hasDataWithName("downstream_fc_key"));
  router_->onDestroy();
}

TEST_F(RouterUpstreamFilterTest, PerTryTimeoutCommitsTerminalAttemptState) {
  HttpFilter codec_filter;
  codec_filter.set_name("envoy.filters.http.upstream_codec");
  envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec upstream_codec_config;
  std::ignore = codec_filter.mutable_typed_config()->PackFrom(upstream_codec_config);

  init({codec_filter});
  ON_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_, info())
      .WillByDefault(Return(cluster_info_));

  auto state = std::make_shared<StateRecordingUpstreamFilter::AttemptState>();
  state->attempt_num = 1;
  EXPECT_CALL(*cluster_info_, createFilterChain(_))
      .WillOnce(Invoke([&](Http::FilterChainFactoryCallbacks& cb) -> bool {
        cb.addStreamFilter(
            std::make_shared<StateRecordingUpstreamFilter>(state, &callbacks_.streamInfo()));
        return false;
      }));

  NiceMock<Http::MockRequestEncoder> encoder;
  EXPECT_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_.conn_pool_,
              newStream(_, _, _))
      .WillOnce(Invoke([&](Http::ResponseDecoder&, Http::ConnectionPool::Callbacks& cb,
                           const Http::ConnectionPool::Instance::StreamOptions&)
                           -> Http::ConnectionPool::Cancellable* {
        EXPECT_CALL(encoder.stream_, connectionInfoProvider())
            .WillRepeatedly(ReturnRef(connection_info1_));
        cb.onPoolReady(encoder,
                       context_.server_factory_context_.cluster_manager_.thread_local_cluster_
                           .conn_pool_.host_,
                       stream_info_, Http::Protocol::Http11);
        return nullptr;
      }));

  ON_CALL(callbacks_.route_->route_entry_, timeout())
      .WillByDefault(Return(std::chrono::milliseconds(0)));
  auto* per_try_timer = new NiceMock<Event::MockTimer>(&callbacks_.dispatcher_);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"},
                                         {"x-envoy-upstream-rq-per-try-timeout-ms", "100"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  EXPECT_CALL(*router_->retry_state_, shouldRetryReset(_, _, _, _))
      .WillOnce(Return(RetryStatus::NoRetryLimitExceeded));
  EXPECT_CALL(callbacks_, sendLocalReply(Http::Code::GatewayTimeout, _, _, _, _));

  per_try_timer->invokeCallback();

  EXPECT_EQ("val1_fc", callbacks_.stream_info_.filterState()
                           ->getDataReadOnly<StringAccessor>("attempt1_only_fc")
                           ->asString());
  EXPECT_EQ("val1_req", callbacks_.stream_info_.filterState()
                            ->getDataReadOnly<StringAccessor>("attempt1_only_req")
                            ->asString());
  EXPECT_EQ("m1", callbacks_.stream_info_.dynamicMetadata()
                      .filter_metadata()
                      .at("test_ns")
                      .fields()
                      .at("attempt1_meta")
                      .string_value());
  router_->onDestroy();
}

TEST_F(RouterUpstreamFilterTest, HedgingOnPerTryTimeoutCommitsWinnerAndDiscardsLoser) {
  HttpFilter codec_filter;
  codec_filter.set_name("envoy.filters.http.upstream_codec");
  envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec upstream_codec_config;
  std::ignore = codec_filter.mutable_typed_config()->PackFrom(upstream_codec_config);

  init({codec_filter});
  ON_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_, info())
      .WillByDefault(Return(cluster_info_));

  std::vector<std::shared_ptr<StateRecordingUpstreamFilter::AttemptState>> attempts;
  EXPECT_CALL(*cluster_info_, createFilterChain(_))
      .WillRepeatedly(Invoke([&](Http::FilterChainFactoryCallbacks& cb) -> bool {
        auto state = std::make_shared<StateRecordingUpstreamFilter::AttemptState>();
        state->attempt_num = attempts.size() + 1;
        attempts.push_back(state);
        cb.addStreamFilter(
            std::make_shared<StateRecordingUpstreamFilter>(state, &callbacks_.streamInfo()));
        return false;
      }));

  NiceMock<Http::MockRequestEncoder> encoder1;
  NiceMock<Http::MockRequestEncoder> encoder2;
  Http::ResponseDecoder* response_decoder1 = nullptr;
  Http::ResponseDecoder* response_decoder2 = nullptr;

  callbacks_.route_->route_entry_.hedge_policy_.hedge_on_per_try_timeout_ = true;

  EXPECT_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_.conn_pool_,
              newStream(_, _, _))
      .WillOnce(Invoke([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& cb,
                           const Http::ConnectionPool::Instance::StreamOptions&)
                           -> Http::ConnectionPool::Cancellable* {
        response_decoder1 = &decoder;
        EXPECT_CALL(encoder1.stream_, connectionInfoProvider())
            .WillRepeatedly(ReturnRef(connection_info1_));
        cb.onPoolReady(encoder1,
                       context_.server_factory_context_.cluster_manager_.thread_local_cluster_
                           .conn_pool_.host_,
                       stream_info_, Http::Protocol::Http11);
        return nullptr;
      }))
      .WillOnce(Invoke([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& cb,
                           const Http::ConnectionPool::Instance::StreamOptions&)
                           -> Http::ConnectionPool::Cancellable* {
        response_decoder2 = &decoder;
        EXPECT_CALL(encoder2.stream_, connectionInfoProvider())
            .WillRepeatedly(ReturnRef(connection_info1_));
        cb.onPoolReady(encoder2,
                       context_.server_factory_context_.cluster_manager_.thread_local_cluster_
                           .conn_pool_.host_,
                       stream_info_, Http::Protocol::Http11);
        return nullptr;
      }));

  ON_CALL(callbacks_.route_->route_entry_, timeout())
      .WillByDefault(Return(std::chrono::milliseconds(0)));
  auto* per_try_timer1 = new NiceMock<Event::MockTimer>(&callbacks_.dispatcher_);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"},
                                         {"x-envoy-upstream-rq-per-try-timeout-ms", "100"},
                                         {"x-envoy-hedge-on-per-try-timeout", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  RetryState::DoRetryCallback hedge_callback;
  EXPECT_CALL(*router_->retry_state_, shouldHedgeRetryPerTryTimeout(_))
      .WillOnce(Invoke([&](RetryState::DoRetryCallback cb) {
        hedge_callback = std::move(cb);
        return RetryStatus::Yes;
      }));

  // Soft per-try timeout fires on Attempt 1 and launches hedged Attempt 2.
  per_try_timer1->invokeCallback();
  auto* per_try_timer2 = new NiceMock<Event::MockTimer>(&callbacks_.dispatcher_);
  (void)per_try_timer2;
  hedge_callback();
  ASSERT_EQ(2u, attempts.size());
  ASSERT_NE(nullptr, response_decoder1);
  ASSERT_NE(nullptr, response_decoder2);

  // Attempt 1 returns 503 while Attempt 2 is still in flight; Attempt 1 is abandoned without
  // committing its FilterChain state to downstream, while Request state is shared across attempts.
  EXPECT_CALL(*router_->retry_state_, wouldRetryFromHeaders(_, _, _))
      .WillOnce(Return(RetryState::RetryDecision::RetryWithBackoff));
  auto response_headers1 = std::make_unique<Http::TestResponseHeaderMapImpl>(
      Http::TestResponseHeaderMapImpl{{":status", "503"}});
  response_decoder1->decodeHeaders(std::move(response_headers1), true);
  EXPECT_FALSE(callbacks_.stream_info_.filterState()->hasDataWithName("attempt1_only_fc"));
  EXPECT_EQ("val1_req", callbacks_.stream_info_.filterState()
                            ->getDataReadOnly<StringAccessor>("attempt1_only_req")
                            ->asString());

  // Hedged Attempt 2 wins with 200 OK and commits its state.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  auto response_headers2 = std::make_unique<Http::TestResponseHeaderMapImpl>(
      Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder2->decodeHeaders(std::move(response_headers2), true);

  EXPECT_FALSE(callbacks_.stream_info_.filterState()->hasDataWithName("attempt1_only_fc"));
  EXPECT_EQ("val1_req", callbacks_.stream_info_.filterState()
                            ->getDataReadOnly<StringAccessor>("attempt1_only_req")
                            ->asString());
  EXPECT_EQ("val2_fc", callbacks_.stream_info_.filterState()
                           ->getDataReadOnly<StringAccessor>("attempt2_fc")
                           ->asString());
  EXPECT_EQ("val2_req", callbacks_.stream_info_.filterState()
                            ->getDataReadOnly<StringAccessor>("attempt2_req")
                            ->asString());
  EXPECT_EQ("m2", callbacks_.stream_info_.dynamicMetadata()
                      .filter_metadata()
                      .at("test_ns")
                      .fields()
                      .at("attempt2_meta")
                      .string_value());
  EXPECT_TRUE(
      callbacks_.stream_info_.dynamicMetadata().filter_metadata().at("test_ns").fields().contains(
          "attempt1_meta"));
  router_->onDestroy();
}

TEST_F(RouterUpstreamFilterTest, DownstreamResetCommitsSingleInFlightAttemptState) {
  HttpFilter codec_filter;
  codec_filter.set_name("envoy.filters.http.upstream_codec");
  envoy::extensions::filters::http::upstream_codec::v3::UpstreamCodec upstream_codec_config;
  std::ignore = codec_filter.mutable_typed_config()->PackFrom(upstream_codec_config);

  init({codec_filter});
  ON_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_, info())
      .WillByDefault(Return(cluster_info_));

  auto state = std::make_shared<StateRecordingUpstreamFilter::AttemptState>();
  state->attempt_num = 1;
  EXPECT_CALL(*cluster_info_, createFilterChain(_))
      .WillOnce(Invoke([&](Http::FilterChainFactoryCallbacks& cb) -> bool {
        cb.addStreamFilter(
            std::make_shared<StateRecordingUpstreamFilter>(state, &callbacks_.streamInfo()));
        return false;
      }));

  NiceMock<Http::MockRequestEncoder> encoder;
  EXPECT_CALL(context_.server_factory_context_.cluster_manager_.thread_local_cluster_.conn_pool_,
              newStream(_, _, _))
      .WillOnce(Invoke([&](Http::ResponseDecoder&, Http::ConnectionPool::Callbacks& cb,
                           const Http::ConnectionPool::Instance::StreamOptions&)
                           -> Http::ConnectionPool::Cancellable* {
        EXPECT_CALL(encoder.stream_, connectionInfoProvider())
            .WillRepeatedly(ReturnRef(connection_info1_));
        cb.onPoolReady(encoder,
                       context_.server_factory_context_.cluster_manager_.thread_local_cluster_
                           .conn_pool_.host_,
                       stream_info_, Http::Protocol::Http11);
        return nullptr;
      }));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  // Before upstream responds, downstream aborts (onDestroy -> resetAll).
  router_->onDestroy();

  EXPECT_EQ("val1_fc", callbacks_.stream_info_.filterState()
                           ->getDataReadOnly<StringAccessor>("attempt1_only_fc")
                           ->asString());
  EXPECT_EQ("val1_req", callbacks_.stream_info_.filterState()
                            ->getDataReadOnly<StringAccessor>("attempt1_only_req")
                            ->asString());
  EXPECT_EQ("m1", callbacks_.stream_info_.dynamicMetadata()
                      .filter_metadata()
                      .at("test_ns")
                      .fields()
                      .at("attempt1_meta")
                      .string_value());
}
} // namespace
} // namespace Router
} // namespace Envoy
