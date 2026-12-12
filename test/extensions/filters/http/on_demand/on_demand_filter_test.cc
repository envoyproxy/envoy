#include <memory>

#include "source/common/http/header_map_impl.h"
#include "source/extensions/filters/http/on_demand/on_demand_update.h"

#include "test/common/stats/stat_test_utility.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/router/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/upstream/mocks.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::An;
using testing::DoDefault;
using testing::ElementsAre;
using testing::Return;
using testing::ReturnRef;
using testing::SaveArg;

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace OnDemand {

using StatusHelpers::HasStatus;
using StatusHelpers::IsOk;

class OnDemandFilterTest : public testing::Test {
public:
  void SetUp() override {
    auto config = std::make_shared<OnDemandFilterConfig>(DecodeHeadersBehavior::rds());
    odcds_ = nullptr;
    setupWithConfig(std::move(config));
  }

  void setupWithCds() {
    auto mock_odcds = Upstream::MockOdCdsApiHandle::create();
    odcds_ = mock_odcds.get();
    auto config = std::make_shared<OnDemandFilterConfig>(
        DecodeHeadersBehavior::cdsRds(std::move(mock_odcds), std::chrono::milliseconds(5000)));
    setupWithConfig(std::move(config));
  }

  void setupWithConfig(OnDemandFilterConfigSharedPtr config) {
    filter_ = std::make_unique<OnDemandRouteUpdate>(std::move(config));
    filter_->setDecoderFilterCallbacks(decoder_callbacks_);
  }

  Upstream::MockOdCdsApiHandle* odcds_;
  std::unique_ptr<OnDemandRouteUpdate> filter_;
  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
};

TEST_F(OnDemandFilterTest, TestDecodeHeadersWhenRouteAvailableButHasNoEntry) {
  setupWithCds();
  Http::TestRequestHeaderMapImpl headers;
  EXPECT_CALL(decoder_callbacks_, clusterInfo())
      .WillOnce(Return(OptRef<const Upstream::ClusterInfo>{}));
  EXPECT_CALL(*decoder_callbacks_.route_, routeEntry()).WillOnce(Return(nullptr));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
}

TEST_F(OnDemandFilterTest, TestDecodeHeadersWhenRouteAvailableAndConfigIsNull) {
  setupWithConfig(nullptr);
  Http::TestRequestHeaderMapImpl headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
}

TEST_F(OnDemandFilterTest, TestDecodeHeadersWhenRouteAvailableButOdCdsIsDisabled) {
  Http::TestRequestHeaderMapImpl headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
}

TEST_F(OnDemandFilterTest, TestDecodeHeadersWhenRouteAvailableAndClusterIsAvailable) {
  setupWithCds();
  Http::TestRequestHeaderMapImpl headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
}

TEST_F(OnDemandFilterTest, TestDecodeHeadersWhenRouteAvailableButClusterIsNotAvailable) {
  setupWithCds();
  Http::TestRequestHeaderMapImpl headers;
  EXPECT_CALL(decoder_callbacks_, clusterInfo())
      .WillOnce(Return(OptRef<const Upstream::ClusterInfo>{}));
  EXPECT_CALL(*odcds_, requestOnDemandClusterDiscovery(_, _, _));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, true));
}

TEST_F(OnDemandFilterTest, TestDecodeHeadersWhenRouteAvailableButClusterNameIsEmpty) {
  setupWithCds();
  Http::TestRequestHeaderMapImpl headers;
  std::string empty_cluster_name;
  EXPECT_CALL(decoder_callbacks_, clusterInfo())
      .WillOnce(Return(OptRef<const Upstream::ClusterInfo>{}));
  EXPECT_CALL(decoder_callbacks_.route_->route_entry_, clusterName())
      .WillOnce(ReturnRef(empty_cluster_name));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
}

TEST_F(OnDemandFilterTest, TestDecodeHeadersWhenRouteIsNotAvailableAndOdCdsIsEnabled) {
  setupWithCds();
  Http::TestRequestHeaderMapImpl headers;
  EXPECT_CALL(decoder_callbacks_, route()).WillRepeatedly(Return(OptRef<const Router::Route>{}));
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, requestRouteConfigUpdate(_));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, true));
}

TEST_F(OnDemandFilterTest, TestDecodeHeadersWhenRouteIsNotAvailable) {
  Http::TestRequestHeaderMapImpl headers;
  EXPECT_CALL(decoder_callbacks_, route()).WillRepeatedly(Return(OptRef<const Router::Route>{}));
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, requestRouteConfigUpdate(_));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, true));
}

// tests onRouteConfigUpdateCompletion() invoked synchronously while decodeHeaders() is still
// active: the callback must not continue decoding (decode_headers_active_ == true).
TEST_F(OnDemandFilterTest, TestDecodeHeadersRouteConfigUpdateCompletesSynchronously) {
  Http::TestRequestHeaderMapImpl headers;
  EXPECT_CALL(decoder_callbacks_, route()).WillRepeatedly(Return(OptRef<const Router::Route>{}));
  // Invoke the route config update callback synchronously, before requestRouteConfigUpdate()
  // returns, i.e. while decode_headers_active_ is still true.
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, requestRouteConfigUpdate(_))
      .WillOnce(
          [](Http::RouteConfigUpdatedCallbackSharedPtr callback) -> void { (*callback)(true); });
  // continueDecoding() must not be called from within decodeHeaders().
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  filter_->decodeHeaders(headers, true);
}

TEST_F(OnDemandFilterTest, TestDecodeTrailers) {
  Http::TestRequestTrailerMapImpl headers;
  EXPECT_EQ(Http::FilterTrailersStatus::Continue, filter_->decodeTrailers(headers));
}

TEST_F(OnDemandFilterTest, DecodeTrailersReturnsStopIterationWhilePaused) {
  Http::TestRequestHeaderMapImpl headers;
  Http::TestRequestTrailerMapImpl trailers;
  Buffer::OwnedImpl buffer;
  EXPECT_CALL(decoder_callbacks_, route()).WillRepeatedly(Return(OptRef<const Router::Route>{}));
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, requestRouteConfigUpdate(_));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, false));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(buffer, false));
  EXPECT_EQ(Http::FilterTrailersStatus::StopIteration, filter_->decodeTrailers(trailers));
}

// tests onRouteConfigUpdateCompletion() when redirect contains a body with trailers (fully read)
TEST_F(OnDemandFilterTest, OnRouteConfigUpdateCompletionRestartsActiveStreamWithTrailers) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.on_demand_vhds_no_recreate_stream", "false"}});
  Http::TestRequestHeaderMapImpl headers;
  Http::TestRequestTrailerMapImpl trailers;
  Buffer::OwnedImpl buffer;
  // Simulate request with body and trailers (end_stream = true)
  filter_->decodeHeaders(headers, false);
  filter_->decodeData(buffer, false);
  filter_->decodeTrailers(trailers);
  EXPECT_CALL(decoder_callbacks_, recreateStream(_)).WillOnce(Return(true));
  filter_->onRouteConfigUpdateCompletion(true);
}

// tests onClusterDiscoveryCompletion() when redirect contains a body with trailers (fully read)
TEST_F(OnDemandFilterTest, OnClusterDiscoveryCompletionClusterFoundWithTrailersNoRecreateStream) {
  Http::TestRequestHeaderMapImpl headers;
  Http::TestRequestTrailerMapImpl trailers;
  Buffer::OwnedImpl buffer;
  // Simulate request with body and trailers (end_stream = true)
  filter_->decodeHeaders(headers, false);
  filter_->decodeData(buffer, false);
  filter_->decodeTrailers(trailers);
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
  EXPECT_CALL(decoder_callbacks_, recreateStream(_)).Times(0);
  filter_->onClusterDiscoveryCompletion(Upstream::ClusterDiscoveryStatus::Available);
}

// tests decodeData() when filter state is Http::FilterHeadersStatus::Continue
TEST_F(OnDemandFilterTest, TestDecodeDataReturnsContinue) {
  Buffer::OwnedImpl buffer;
  filter_->setFilterIterationState(Http::FilterHeadersStatus::Continue);
  EXPECT_EQ(Http::FilterDataStatus::Continue, filter_->decodeData(buffer, false));
}

// tests decodeData() when filter state is Http::FilterHeadersStatus::StopIteration
TEST_F(OnDemandFilterTest, TestDecodeDataReturnsStopIteration) {
  Buffer::OwnedImpl buffer;
  filter_->setFilterIterationState(Http::FilterHeadersStatus::StopIteration);
  EXPECT_EQ(Http::FilterDataStatus::StopIterationAndWatermark, filter_->decodeData(buffer, false));
}

// tests onRouteConfigUpdateCompletion() route hasn't been resolved
TEST_F(OnDemandFilterTest,
       TestOnRouteConfigUpdateCompletionContinuesDecodingWhenRouteDoesNotExist) {
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  filter_->onRouteConfigUpdateCompletion(false);
}

// tests onRouteConfigUpdateCompletion() when redirect contains a body but not fully read
TEST_F(OnDemandFilterTest,
       TestOnRouteConfigUpdateCompletionContinuesDecodingWithRedirectWithIncompleteBody) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.on_demand_vhds_no_recreate_stream", "false"}});
  Http::TestRequestHeaderMapImpl headers;
  Buffer::OwnedImpl buffer;
  // Simulate request with body that hasn't ended yet
  filter_->decodeHeaders(headers, false);
  filter_->decodeData(buffer, false);
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  filter_->onRouteConfigUpdateCompletion(true);
}

// tests onRouteConfigUpdateCompletion() when redirect contains a fully read body
TEST_F(OnDemandFilterTest, OnRouteConfigUpdateCompletionRestartsActiveStreamWithFullyReadBody) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.on_demand_vhds_no_recreate_stream", "false"}});
  Http::TestRequestHeaderMapImpl headers;
  Buffer::OwnedImpl buffer;
  // Simulate request with body that has been fully read (end_stream = true)
  filter_->decodeHeaders(headers, false);
  filter_->decodeData(buffer, true);
  EXPECT_CALL(decoder_callbacks_, recreateStream(_)).WillOnce(Return(true));
  filter_->onRouteConfigUpdateCompletion(true);
}

// tests onRouteConfigUpdateCompletion() when ActiveStream recreation fails
TEST_F(OnDemandFilterTest, OnRouteConfigUpdateCompletionContinuesDecodingIfRedirectFails) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.on_demand_vhds_no_recreate_stream", "false"}});
  Http::TestRequestHeaderMapImpl headers;
  filter_->decodeHeaders(headers, true);
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  EXPECT_CALL(decoder_callbacks_, recreateStream(_)).WillOnce(Return(false));
  filter_->onRouteConfigUpdateCompletion(true);
}

// tests onRouteConfigUpdateCompletion() when route was resolved
TEST_F(OnDemandFilterTest, OnRouteConfigUpdateCompletionRestartsActiveStream) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.on_demand_vhds_no_recreate_stream", "false"}});
  Http::TestRequestHeaderMapImpl headers;
  filter_->decodeHeaders(headers, true);
  EXPECT_CALL(decoder_callbacks_, recreateStream(_)).WillOnce(Return(true));
  filter_->onRouteConfigUpdateCompletion(true);
}

// tests onRouteConfigUpdateCompletion() with the no_recreate_stream guard ON (default).
// Verifies that continueDecoding is called instead of recreateStream.
TEST_F(OnDemandFilterTest, OnRouteConfigUpdateCompletionNoRecreateStream) {
  Http::TestRequestHeaderMapImpl headers;
  filter_->decodeHeaders(headers, true);
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, refreshRouteConfigSnapshot());
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  EXPECT_CALL(decoder_callbacks_, recreateStream(_)).Times(0);
  filter_->onRouteConfigUpdateCompletion(true);
}

// Pin the route-cache refresh policy on the guard-on path. When VHDS resolves
// the host (``route_exists == true``), the filter must call
// refreshRouteConfigSnapshot() then clearRouteCache() before continueDecoding()
// so the next route() lookup uses the post-VHDS ConfigImpl. Without this, the
// engaged-null cached_route_ short-circuits the router and the request 404s
// even though the vhost is now known.
TEST_F(OnDemandFilterTest,
       OnRouteConfigUpdateCompletionNoRecreateStreamClearsRouteCacheWhenRouteExists) {
  Http::TestRequestHeaderMapImpl headers;
  filter_->decodeHeaders(headers, true);
  EXPECT_CALL(decoder_callbacks_, recreateStream(_)).Times(0);
  {
    testing::InSequence s;
    EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, refreshRouteConfigSnapshot());
    EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());
    EXPECT_CALL(decoder_callbacks_, continueDecoding());
  }
  filter_->onRouteConfigUpdateCompletion(true);
}

// Counterpart of the above for the legitimate-miss case. When VHDS reports
// the vhost as unresolvable (``route_exists == false``), the filter must NOT
// refresh or clear the route cache: the engaged-null route is what makes the
// router emit a 404 immediately without a redundant lookup.
TEST_F(OnDemandFilterTest,
       OnRouteConfigUpdateCompletionNoRecreateStreamDoesNotClearRouteCacheWhenRouteDoesNotExist) {
  Http::TestRequestHeaderMapImpl headers;
  filter_->decodeHeaders(headers, true);
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, refreshRouteConfigSnapshot()).Times(0);
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  EXPECT_CALL(decoder_callbacks_, recreateStream(_)).Times(0);
  filter_->onRouteConfigUpdateCompletion(false);
}

// Regression for the combined on-demand VHDS + on-demand CDS scenario. With the
// no-recreate VHDS guard on (default) and OnDemandCds configured, a VHDS route
// resolution whose target cluster is absent must start on-demand CDS (returning
// StopIteration) instead of continuing straight to the router. This mirrors the
// legacy recreateStream() path, which re-entered decodeHeaders() and thereby
// reached the cluster-discovery step. Without the fix the guard-on path calls
// continueDecoding() directly and the cluster is never fetched.
TEST_F(OnDemandFilterTest, NoRecreateStreamVhdsResolutionTriggersOnDemandCds) {
  setupWithCds();
  Http::TestRequestHeaderMapImpl headers;

  // The route is unknown until VHDS resolves the virtual host, and resolved
  // thereafter.
  bool vhds_resolved = false;
  ON_CALL(decoder_callbacks_, route()).WillByDefault([&]() -> OptRef<const Router::Route> {
    return makeOptRefFromPtr<const Router::Route>(vhds_resolved ? decoder_callbacks_.route_.get()
                                                                : nullptr);
  });

  // Initial decodeHeaders: route missing -> VHDS requested, StopIteration. CDS is
  // not reached yet because the route is still unknown.
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, requestRouteConfigUpdate(_));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, true));

  // VHDS resolves the host to a route whose target cluster is absent. The filter
  // must refresh the snapshot, clear the route cache, then start on-demand CDS and
  // hold the stream -- no continueDecoding() and no recreateStream().
  vhds_resolved = true;
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, refreshRouteConfigSnapshot());
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());
  EXPECT_CALL(decoder_callbacks_, clusterInfo())
      .WillOnce(Return(OptRef<const Upstream::ClusterInfo>{}));
  EXPECT_CALL(*odcds_, requestOnDemandClusterDiscovery(_, _, _));
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  EXPECT_CALL(decoder_callbacks_, recreateStream(_)).Times(0);
  filter_->onRouteConfigUpdateCompletion(true);
}

// VHDS resolves the virtual host, but none of its routes match the request. With the
// no-recreate VHDS guard on (default), the filter must let the router reply instead of
// requesting the same virtual host again.
TEST_F(OnDemandFilterTest, OnRouteConfigUpdateCompletionNoMatchingRouteContinuesDecoding) {
  Http::TestRequestHeaderMapImpl headers;
  EXPECT_CALL(decoder_callbacks_, route()).WillRepeatedly(Return(OptRef<const Router::Route>{}));
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, requestRouteConfigUpdate(_));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, true));

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, refreshRouteConfigSnapshot());
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  EXPECT_CALL(decoder_callbacks_, recreateStream(_)).Times(0);
  filter_->onRouteConfigUpdateCompletion(true);
}

// Same as above with the legacy recreateStream() path: the recreated stream would request the
// same virtual host again, so the stream must be continued instead of recreated.
TEST_F(OnDemandFilterTest, OnRouteConfigUpdateCompletionNoMatchingRouteDoesNotRecreateStream) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.on_demand_vhds_no_recreate_stream", "false"}});
  Http::TestRequestHeaderMapImpl headers;
  EXPECT_CALL(decoder_callbacks_, route()).WillRepeatedly(Return(OptRef<const Router::Route>{}));
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, requestRouteConfigUpdate(_));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, true));

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, refreshRouteConfigSnapshot());
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  EXPECT_CALL(decoder_callbacks_, recreateStream(_)).Times(0);
  filter_->onRouteConfigUpdateCompletion(true);
}

// With envoy.reloadable_features.on_demand_vhds_require_route_match disabled, a resolved virtual
// host without a matching route re-runs decodeHeaders(), which requests the same virtual host
// again.
TEST_F(OnDemandFilterTest, OnRouteConfigUpdateCompletionNoMatchingRouteRouteMatchNotRequired) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.on_demand_vhds_require_route_match", "false"}});
  Http::TestRequestHeaderMapImpl headers;
  EXPECT_CALL(decoder_callbacks_, route()).WillRepeatedly(Return(OptRef<const Router::Route>{}));
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, requestRouteConfigUpdate(_)).Times(2);
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, true));

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, refreshRouteConfigSnapshot());
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache());
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  EXPECT_CALL(decoder_callbacks_, recreateStream(_)).Times(0);
  filter_->onRouteConfigUpdateCompletion(true);
}

// Same as above with the legacy recreateStream() path: the stream is recreated.
TEST_F(OnDemandFilterTest,
       OnRouteConfigUpdateCompletionNoMatchingRouteRouteMatchNotRequiredRecreatesStream) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.on_demand_vhds_no_recreate_stream", "false"},
       {"envoy.reloadable_features.on_demand_vhds_require_route_match", "false"}});
  Http::TestRequestHeaderMapImpl headers;
  EXPECT_CALL(decoder_callbacks_, route()).WillRepeatedly(Return(OptRef<const Router::Route>{}));
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, requestRouteConfigUpdate(_));
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, true));

  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, refreshRouteConfigSnapshot()).Times(0);
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
  EXPECT_CALL(decoder_callbacks_, recreateStream(_)).WillOnce(Return(true));
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  filter_->onRouteConfigUpdateCompletion(true);
}

// tests onClusterDiscoveryCompletion when a cluster is missing
TEST_F(OnDemandFilterTest, OnClusterDiscoveryCompletionClusterNotFound) {
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  filter_->onClusterDiscoveryCompletion(Upstream::ClusterDiscoveryStatus::Missing);
}

// tests onClusterDiscoveryCompletion when discovering a cluster timed out
TEST_F(OnDemandFilterTest, OnClusterDiscoveryCompletionClusterTimedOut) {
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  filter_->onClusterDiscoveryCompletion(Upstream::ClusterDiscoveryStatus::Timeout);
}

// tests onClusterDiscoveryCompletion when a cluster is available
TEST_F(OnDemandFilterTest, OnClusterDiscoveryCompletionClusterFoundNoRecreateStream) {
  Http::TestRequestHeaderMapImpl headers;
  filter_->decodeHeaders(headers, true);
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
  EXPECT_CALL(decoder_callbacks_, recreateStream(_)).Times(0);
  filter_->onClusterDiscoveryCompletion(Upstream::ClusterDiscoveryStatus::Available);
}

// tests onClusterDiscoveryCompletion when a cluster is available with a fully read body
TEST_F(OnDemandFilterTest,
       OnClusterDiscoveryCompletionClusterFoundWithFullyReadBodyNoRecreateStream) {
  Http::TestRequestHeaderMapImpl headers;
  Buffer::OwnedImpl buffer;
  // Simulate request with body that has been fully read (end_stream = true)
  filter_->decodeHeaders(headers, false);
  filter_->decodeData(buffer, true);
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
  EXPECT_CALL(decoder_callbacks_, recreateStream(_)).Times(0);
  filter_->onClusterDiscoveryCompletion(Upstream::ClusterDiscoveryStatus::Available);
}

// tests onClusterDiscoveryCompletion when a cluster is available, but redirect contains an
// incomplete body
TEST_F(OnDemandFilterTest, OnClusterDiscoveryCompletionClusterFoundRedirectWithIncompleteBody) {
  Http::TestRequestHeaderMapImpl headers;
  Buffer::OwnedImpl buffer;
  // Simulate request with body that hasn't ended yet
  filter_->decodeHeaders(headers, false);
  filter_->decodeData(buffer, false);
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
  filter_->onClusterDiscoveryCompletion(Upstream::ClusterDiscoveryStatus::Available);
}

// Tests for the discovery stats and filter state.
class OnDemandFilterStatsTest : public OnDemandFilterTest {
public:
  static constexpr absl::string_view Prefix = "http.test.on_demand.";

  void setupWithStats(bool with_cds) {
    OnDemandFilterConfigSharedPtr config;
    if (with_cds) {
      auto mock_odcds = Upstream::MockOdCdsApiHandle::create();
      odcds_ = mock_odcds.get();
      config = std::make_shared<OnDemandFilterConfig>(
          DecodeHeadersBehavior::cdsRds(std::move(mock_odcds), std::chrono::milliseconds(5000)),
          *store_.rootScope(), "http.test.");
    } else {
      config = std::make_shared<OnDemandFilterConfig>(DecodeHeadersBehavior::rds(),
                                                      *store_.rootScope(), "http.test.");
    }
    setupWithConfig(std::move(config));
  }

  uint64_t counter(absl::string_view name) {
    return store_.counter(absl::StrCat(Prefix, name)).value();
  }
  uint64_t pending(absl::string_view name) {
    return store_.gauge(absl::StrCat(Prefix, name), Stats::Gauge::ImportMode::Accumulate).value();
  }
  // Recorded histogram values, or empty if none (histogramValues() asserts there is at least one).
  std::vector<uint64_t> durations(absl::string_view name) {
    const std::string full_name = absl::StrCat(Prefix, name);
    if (!store_.histogramRecordedValues(full_name)) {
      return {};
    }
    return store_.histogramValues(full_name, true);
  }

  // A DiscoveryState field read through the generic interface; monostate if unset.
  StreamInfo::FilterState::Object::FieldType field(absl::string_view name) {
    const auto* state = decoder_callbacks_.streamInfo().filterState()->getDataReadOnlyGeneric(
        DiscoveryState::key());
    return state == nullptr ? StreamInfo::FilterState::Object::FieldType{absl::monostate{}}
                            : state->getField(name);
  }
  void expectField(absl::string_view name, absl::string_view value) {
    EXPECT_EQ(StreamInfo::FilterState::Object::FieldType{value}, field(name));
  }
  bool hasField(absl::string_view name) {
    return !absl::holds_alternative<absl::monostate>(field(name));
  }

  // Starts a route discovery and returns the filter's callback.
  Http::RouteConfigUpdatedCallbackSharedPtr startRouteDiscovery() {
    Http::RouteConfigUpdatedCallbackSharedPtr callback;
    Http::TestRequestHeaderMapImpl headers{{":authority", "foo.example.com"}};
    EXPECT_CALL(decoder_callbacks_, route()).WillRepeatedly(Return(OptRef<const Router::Route>{}));
    EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, requestRouteConfigUpdate(_))
        .WillOnce(SaveArg<0>(&callback));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, true));
    EXPECT_EQ(1UL, counter("route_discovery_requested"));
    EXPECT_EQ(1UL, pending("route_discovery_pending"));
    expectField("route_status", "pending");
    expectField("host", "foo.example.com");
    EXPECT_FALSE(hasField("route_discovery_duration_us"));
    return callback;
  }

  void startClusterDiscovery() {
    Http::TestRequestHeaderMapImpl headers;
    EXPECT_CALL(decoder_callbacks_, clusterInfo())
        .WillOnce(Return(OptRef<const Upstream::ClusterInfo>{}));
    EXPECT_CALL(*odcds_, requestOnDemandClusterDiscovery(_, _, _));
    EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers, true));
    EXPECT_EQ(1UL, counter("cluster_discovery_requested"));
    EXPECT_EQ(1UL, pending("cluster_discovery_pending"));
    expectField("cluster_status", "pending");
    expectField("cluster", decoder_callbacks_.route_->route_entry_.cluster_name_);
    EXPECT_FALSE(hasField("cluster_discovery_duration_us"));
  }

  void expectClusterDiscoveryFinished(absl::string_view status, bool expect_duration) {
    EXPECT_EQ(0UL, pending("cluster_discovery_pending"));
    EXPECT_EQ(0UL, counter("cluster_discovery_cancelled"));
    EXPECT_EQ(expect_duration ? 1UL : 0UL, durations("cluster_discovery_duration").size());
    // The filter state records every outcome and its duration, unlike the histogram.
    expectField("cluster_status", status);
    EXPECT_TRUE(hasField("cluster_discovery_duration_us"));
  }

  Stats::TestUtil::TestStore store_;
};

TEST_F(OnDemandFilterStatsTest, RouteDiscoveryFound) {
  setupWithStats(false);
  auto callback = startRouteDiscovery();
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  (*callback)(true);
  EXPECT_EQ(1UL, counter("route_discovery_found"));
  EXPECT_EQ(0UL, counter("route_discovery_not_found"));
  EXPECT_EQ(0UL, counter("route_discovery_cancelled"));
  EXPECT_EQ(0UL, pending("route_discovery_pending"));
  EXPECT_EQ(1UL, durations("route_discovery_duration").size());
  expectField("route_status", "found");
  EXPECT_TRUE(hasField("route_discovery_duration_us"));
  EXPECT_FALSE(hasField("cluster_status"));
  // Cluster discovery was never involved.
  EXPECT_EQ(0UL, counter("cluster_discovery_requested"));
}

TEST_F(OnDemandFilterStatsTest, RouteDiscoveryNotFound) {
  setupWithStats(false);
  auto callback = startRouteDiscovery();
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  (*callback)(false);
  EXPECT_EQ(0UL, counter("route_discovery_found"));
  EXPECT_EQ(1UL, counter("route_discovery_not_found"));
  EXPECT_EQ(0UL, pending("route_discovery_pending"));
  // Only found discoveries are timed.
  EXPECT_TRUE(durations("route_discovery_duration").empty());
  // The filter state still records the outcome and how long the request waited.
  expectField("route_status", "not_found");
  EXPECT_TRUE(hasField("route_discovery_duration_us"));
}

// A callback that ran inside decodeHeaders() means nothing to discover: it is not counted.
TEST_F(OnDemandFilterStatsTest, SynchronousRouteUpdateCompletionIsNotADiscovery) {
  setupWithStats(false);
  Http::TestRequestHeaderMapImpl headers;
  EXPECT_CALL(decoder_callbacks_, route()).WillRepeatedly(Return(OptRef<const Router::Route>{}));
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, requestRouteConfigUpdate(_))
      .WillOnce(Invoke(
          [](Http::RouteConfigUpdatedCallbackSharedPtr callback) -> void { (*callback)(false); }));
  filter_->decodeHeaders(headers, true);
  EXPECT_EQ(0UL, counter("route_discovery_requested"));
  EXPECT_EQ(0UL, counter("route_discovery_found"));
  EXPECT_EQ(0UL, counter("route_discovery_not_found"));
  EXPECT_EQ(0UL, pending("route_discovery_pending"));
  EXPECT_TRUE(durations("route_discovery_duration").empty());
  EXPECT_FALSE(hasField("route_status"));
  EXPECT_FALSE(hasField("host"));
  // Ending the stream is not a cancellation either.
  filter_->onStreamComplete();
  EXPECT_EQ(0UL, counter("route_discovery_cancelled"));
  filter_->onDestroy();
  EXPECT_EQ(0UL, counter("route_discovery_cancelled"));
}

TEST_F(OnDemandFilterStatsTest, RouteDiscoveryCancelledWhenStreamIsDestroyed) {
  setupWithStats(false);
  startRouteDiscovery();
  // A real stream runs onStreamComplete(), the access logs, then onDestroy(): the logs must
  // already see the cancellation.
  filter_->onStreamComplete();
  EXPECT_EQ(1UL, counter("route_discovery_cancelled"));
  EXPECT_EQ(0UL, counter("route_discovery_found"));
  EXPECT_EQ(0UL, counter("route_discovery_not_found"));
  EXPECT_EQ(0UL, pending("route_discovery_pending"));
  EXPECT_TRUE(durations("route_discovery_duration").empty());
  expectField("route_status", "cancelled");
  EXPECT_FALSE(hasField("route_discovery_duration_us"));

  // onDestroy() changes nothing and does not count it again.
  filter_->onDestroy();
  EXPECT_EQ(1UL, counter("route_discovery_cancelled"));
  EXPECT_EQ(0UL, pending("route_discovery_pending"));
  expectField("route_status", "cancelled");
}

// Once the discovery completed, destroying the (recreated) stream is not a cancellation.
TEST_F(OnDemandFilterStatsTest, RouteDiscoveryNotCancelledAfterCompletion) {
  setupWithStats(false);
  auto callback = startRouteDiscovery();
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  (*callback)(true);
  // The logs run in between and see the outcome.
  filter_->onStreamComplete();
  EXPECT_EQ(0UL, counter("route_discovery_cancelled"));
  EXPECT_EQ(0UL, pending("route_discovery_pending"));
  expectField("route_status", "found");
  filter_->onDestroy();
  EXPECT_EQ(0UL, counter("route_discovery_cancelled"));
  expectField("route_status", "found");
}

// The virtual host that handled the request is recorded once a route resolves.
TEST_F(OnDemandFilterStatsTest, RouteDiscoveryRecordsVirtualHost) {
  setupWithStats(false);
  auto callback = startRouteDiscovery();
  EXPECT_FALSE(hasField("vhost"));

  NiceMock<Router::MockVirtualHost> vhost;
  const std::string vhost_name = "foo_routes/foo.example.com";
  ON_CALL(vhost, name()).WillByDefault(ReturnRef(vhost_name));
  EXPECT_CALL(*decoder_callbacks_.route_, virtualHost()).WillRepeatedly(ReturnRef(vhost));
  const Router::Route& route = *decoder_callbacks_.route_;
  EXPECT_CALL(decoder_callbacks_, route()).WillRepeatedly(Return(makeOptRef(route)));

  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  (*callback)(true);
  expectField("vhost", "foo_routes/foo.example.com");
  expectField("host", "foo.example.com");
}

TEST_F(OnDemandFilterStatsTest, ClusterDiscoveryAvailable) {
  setupWithStats(true);
  startClusterDiscovery();
  filter_->onClusterDiscoveryCompletion(Upstream::ClusterDiscoveryStatus::Available);
  EXPECT_EQ(1UL, counter("cluster_discovery_available"));
  EXPECT_EQ(0UL, counter("cluster_discovery_missing"));
  EXPECT_EQ(0UL, counter("cluster_discovery_timeout"));
  expectClusterDiscoveryFinished("available", true);
}

TEST_F(OnDemandFilterStatsTest, ClusterDiscoveryMissing) {
  setupWithStats(true);
  startClusterDiscovery();
  filter_->onClusterDiscoveryCompletion(Upstream::ClusterDiscoveryStatus::Missing);
  EXPECT_EQ(0UL, counter("cluster_discovery_available"));
  EXPECT_EQ(1UL, counter("cluster_discovery_missing"));
  EXPECT_EQ(0UL, counter("cluster_discovery_timeout"));
  expectClusterDiscoveryFinished("missing", false);
}

TEST_F(OnDemandFilterStatsTest, ClusterDiscoveryTimeout) {
  setupWithStats(true);
  startClusterDiscovery();
  filter_->onClusterDiscoveryCompletion(Upstream::ClusterDiscoveryStatus::Timeout);
  EXPECT_EQ(0UL, counter("cluster_discovery_available"));
  EXPECT_EQ(0UL, counter("cluster_discovery_missing"));
  EXPECT_EQ(1UL, counter("cluster_discovery_timeout"));
  expectClusterDiscoveryFinished("timeout", false);
}

TEST_F(OnDemandFilterStatsTest, ClusterDiscoveryCancelledWhenStreamIsDestroyed) {
  setupWithStats(true);
  startClusterDiscovery();
  // As above, the logs read the state before onDestroy().
  filter_->onStreamComplete();
  EXPECT_EQ(1UL, counter("cluster_discovery_cancelled"));
  EXPECT_EQ(0UL, counter("cluster_discovery_available"));
  EXPECT_EQ(0UL, counter("cluster_discovery_missing"));
  EXPECT_EQ(0UL, counter("cluster_discovery_timeout"));
  EXPECT_EQ(0UL, pending("cluster_discovery_pending"));
  EXPECT_TRUE(durations("cluster_discovery_duration").empty());
  expectField("cluster_status", "cancelled");
  EXPECT_FALSE(hasField("cluster_discovery_duration_us"));

  filter_->onDestroy();
  EXPECT_EQ(1UL, counter("cluster_discovery_cancelled"));
  EXPECT_EQ(0UL, pending("cluster_discovery_pending"));
  expectField("cluster_status", "cancelled");
}

// A route that is already known and a cluster that already exists trigger no discovery at all.
TEST_F(OnDemandFilterStatsTest, NoDiscoveryNoStats) {
  setupWithStats(true);
  Http::TestRequestHeaderMapImpl headers;
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers, true));
  EXPECT_EQ(0UL, counter("route_discovery_requested"));
  EXPECT_EQ(0UL, counter("cluster_discovery_requested"));
  // No discovery, no filter state.
  EXPECT_EQ(nullptr, decoder_callbacks_.streamInfo().filterState()->getDataReadOnlyGeneric(
                         DiscoveryState::key()));
}

// Mirror policy for tests: a static cluster, or a header.
class TestShadowPolicy : public Router::ShadowPolicy {
public:
  explicit TestShadowPolicy(std::string cluster, std::string cluster_header = "")
      : cluster_(std::move(cluster)), cluster_header_(cluster_header), runtime_key_("shadow_key") {}

  const std::string& cluster() const override { return cluster_; }
  const Http::LowerCaseString& clusterHeader() const override { return cluster_header_; }
  const std::string& runtimeKey() const override { return runtime_key_; }
  const envoy::type::v3::FractionalPercent& defaultValue() const override { return default_value_; }
  std::optional<bool> traceSampled() const override { return std::nullopt; }
  bool disableShadowHostSuffixAppend() const override { return false; }
  const Http::HeaderEvaluator& headerEvaluator() const override { return evaluator_; }
  absl::string_view hostRewriteLiteral() const override { return ""; }
  const Router::ShadowPolicyStatsSharedPtr& stats() const override { return stats_; }

private:
  class NoopEvaluator : public Http::HeaderEvaluator {
  public:
    void evaluateHeaders(Http::HeaderMap&, const Formatter::Context&,
                         const StreamInfo::StreamInfo&) const override {}
  };

  const std::string cluster_;
  const Http::LowerCaseString cluster_header_;
  const std::string runtime_key_;
  envoy::type::v3::FractionalPercent default_value_;
  Router::ShadowPolicyStatsSharedPtr stats_;
  NoopEvaluator evaluator_;
};

// Mirror cluster discovery must never delay the request.
class OnDemandFilterShadowDiscoveryTest : public OnDemandFilterTest {
public:
  static constexpr absl::string_view Prefix = "http.test.on_demand.";

  void SetUp() override {
    OnDemandFilterTest::SetUp();
    // All clusters are missing by default.
    ON_CALL(cm_, getThreadLocalCluster(_)).WillByDefault(Return(nullptr));
    ON_CALL(decoder_callbacks_, requestHeaders())
        .WillByDefault(Return(makeOptRef<Http::RequestHeaderMap>(headers_)));
    ON_CALL(decoder_callbacks_, streamId()).WillByDefault(Return(7));
    // Sampled in.
    ON_CALL(runtime_.snapshot_,
            featureEnabled(_, An<const envoy::type::v3::FractionalPercent&>(), _))
        .WillByDefault(Return(true));
    setupWithShadowDiscovery(std::chrono::milliseconds(5000));
  }

  void setupWithShadowDiscovery(std::chrono::milliseconds timeout) {
    auto mock_odcds = Upstream::MockOdCdsApiHandle::create();
    odcds_ = mock_odcds.get();
    captureRequests(*odcds_);
    setupWithConfig(std::make_shared<OnDemandFilterConfig>(
        DecodeHeadersBehavior::cdsRds(std::move(mock_odcds), timeout,
                                      ShadowDiscoveryOptions{cm_, runtime_}),
        *store_.rootScope(), "http.test."));
  }

  // Records requests and keeps their callbacks.
  void captureRequests(Upstream::MockOdCdsApiHandle& odcds) {
    EXPECT_CALL(odcds, requestOnDemandClusterDiscovery(_, _, _))
        .WillRepeatedly([this](absl::string_view name, Upstream::ClusterDiscoveryCallbackPtr cb,
                               std::chrono::milliseconds timeout)
                            -> Upstream::ClusterDiscoveryCallbackHandlePtr {
          requested_.emplace_back(name);
          timeouts_.push_back(timeout);
          callbacks_.push_back(std::move(cb));
          return nullptr;
        });
  }

  void addRoutePolicy(const std::string& cluster, const std::string& cluster_header = "") {
    decoder_callbacks_.route_->route_entry_.shadow_policies_.push_back(
        std::make_shared<TestShadowPolicy>(cluster, cluster_header));
  }
  void addClusterPolicy(const std::string& cluster) {
    decoder_callbacks_.cluster_info_->shadow_policies_.push_back(
        std::make_shared<TestShadowPolicy>(cluster));
  }

  uint64_t counter(absl::string_view name) {
    return store_.counter(absl::StrCat(Prefix, name)).value();
  }
  uint64_t pending(absl::string_view name) {
    return store_.gauge(absl::StrCat(Prefix, name), Stats::Gauge::ImportMode::Accumulate).value();
  }

  NiceMock<Upstream::MockClusterManager> cm_;
  NiceMock<Runtime::MockLoader> runtime_;
  Stats::TestUtil::TestStore store_;
  Http::TestRequestHeaderMapImpl headers_{{":method", "GET"}};
  std::vector<std::string> requested_;
  std::vector<std::chrono::milliseconds> timeouts_;
  std::vector<Upstream::ClusterDiscoveryCallbackPtr> callbacks_;
};

TEST_F(OnDemandFilterShadowDiscoveryTest, DiscoversMissingMirrorClusterWithoutPausingTheRequest) {
  addRoutePolicy("shadow");
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers_, true));
  EXPECT_THAT(requested_, ElementsAre("shadow"));
  EXPECT_EQ(std::chrono::milliseconds(5000), timeouts_[0]);
  EXPECT_EQ(1UL, counter("shadow_cluster_discovery_requested"));
  EXPECT_EQ(1UL, pending("shadow_cluster_discovery_pending"));
  // Own cluster discovery and filter state are untouched.
  EXPECT_EQ(0UL, counter("cluster_discovery_requested"));
  EXPECT_EQ(0UL, pending("cluster_discovery_pending"));
  EXPECT_EQ(nullptr, decoder_callbacks_.streamInfo().filterState()->getDataReadOnlyGeneric(
                         DiscoveryState::key()));
}

TEST_F(OnDemandFilterShadowDiscoveryTest, CompletionOnlyRecordsStats) {
  addRoutePolicy("available");
  addRoutePolicy("missing");
  addRoutePolicy("timeout");
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers_, true));
  ASSERT_THAT(requested_, ElementsAre("available", "missing", "timeout"));
  EXPECT_EQ(3UL, pending("shadow_cluster_discovery_pending"));

  // Nothing is resumed.
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  EXPECT_CALL(decoder_callbacks_.downstream_callbacks_, recreateClusterInfo()).Times(0);
  (*callbacks_[0])(Upstream::ClusterDiscoveryStatus::Available);
  (*callbacks_[1])(Upstream::ClusterDiscoveryStatus::Missing);
  (*callbacks_[2])(Upstream::ClusterDiscoveryStatus::Timeout);
  EXPECT_EQ(1UL, counter("shadow_cluster_discovery_available"));
  EXPECT_EQ(1UL, counter("shadow_cluster_discovery_missing"));
  EXPECT_EQ(1UL, counter("shadow_cluster_discovery_timeout"));
  EXPECT_EQ(0UL, pending("shadow_cluster_discovery_pending"));
  EXPECT_EQ(0UL, counter("shadow_cluster_discovery_cancelled"));
}

TEST_F(OnDemandFilterShadowDiscoveryTest, CancelledWhenTheStreamEndsFirst) {
  addRoutePolicy("shadow");
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers_, true));
  filter_->onStreamComplete();
  EXPECT_EQ(1UL, counter("shadow_cluster_discovery_cancelled"));
  EXPECT_EQ(0UL, pending("shadow_cluster_discovery_pending"));

  // A late completion is not counted again.
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).Times(0);
  (*callbacks_[0])(Upstream::ClusterDiscoveryStatus::Available);
  EXPECT_EQ(0UL, counter("shadow_cluster_discovery_available"));
  EXPECT_EQ(0UL, pending("shadow_cluster_discovery_pending"));
  EXPECT_EQ(1UL, counter("shadow_cluster_discovery_cancelled"));
  filter_->onDestroy();
}

TEST_F(OnDemandFilterShadowDiscoveryTest, ExistingMirrorClusterIsNotRequested) {
  addRoutePolicy("shadow");
  NiceMock<Upstream::MockThreadLocalCluster> cluster;
  EXPECT_CALL(cm_, getThreadLocalCluster(absl::string_view("shadow"))).WillOnce(Return(&cluster));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers_, true));
  EXPECT_TRUE(requested_.empty());
  EXPECT_EQ(0UL, counter("shadow_cluster_discovery_requested"));
}

TEST_F(OnDemandFilterShadowDiscoveryTest, ClusterLevelPoliciesTakePrecedenceOverRouteLevelOnes) {
  addRoutePolicy("route-shadow");
  addClusterPolicy("cluster-shadow");
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers_, true));
  EXPECT_THAT(requested_, ElementsAre("cluster-shadow"));
}

TEST_F(OnDemandFilterShadowDiscoveryTest, PoliciesThatAreSampledOutAreNotDiscovered) {
  addRoutePolicy("sampled-in");
  addRoutePolicy("sampled-out");
  // The second is sampled out.
  EXPECT_CALL(runtime_.snapshot_,
              featureEnabled(_, An<const envoy::type::v3::FractionalPercent&>(), 7))
      .WillOnce(Return(true))
      .WillOnce(Return(false));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers_, true));
  EXPECT_THAT(requested_, ElementsAre("sampled-in"));
}

TEST_F(OnDemandFilterShadowDiscoveryTest, ClusterSelectedWithAHeaderIsDiscovered) {
  addRoutePolicy("", "x-shadow-cluster");
  headers_.addCopy("x-shadow-cluster", "header-shadow");
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers_, true));
  EXPECT_THAT(requested_, ElementsAre("header-shadow"));
}

TEST_F(OnDemandFilterShadowDiscoveryTest, MissingOrEmptyClusterHeaderIsSkipped) {
  addRoutePolicy("", "x-missing");
  addRoutePolicy("", "x-empty");
  // A policy with neither a cluster nor a header selects nothing.
  addRoutePolicy("", "");
  headers_.addCopy("x-empty", "");
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers_, true));
  EXPECT_TRUE(requested_.empty());
}

TEST_F(OnDemandFilterShadowDiscoveryTest, StaticAndHeaderPoliciesNamingTheSameClusterRequestOnce) {
  addRoutePolicy("shadow");
  addRoutePolicy("", "x-shadow-cluster");
  headers_.addCopy("x-shadow-cluster", "shadow");
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers_, true));
  EXPECT_THAT(requested_, ElementsAre("shadow"));
}

TEST_F(OnDemandFilterShadowDiscoveryTest, ConnectRequestsAreNotDiscovered) {
  // CONNECT is never mirrored.
  addRoutePolicy("shadow");
  headers_.setMethod("CONNECT");
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers_, true));
  EXPECT_TRUE(requested_.empty());
}

TEST_F(OnDemandFilterShadowDiscoveryTest, ClusterSharedByPoliciesIsRequestedOnce) {
  addRoutePolicy("shadow");
  addRoutePolicy("shadow");
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers_, true));
  EXPECT_THAT(requested_, ElementsAre("shadow"));
}

TEST_F(OnDemandFilterShadowDiscoveryTest, NoMirrorPoliciesNoDiscovery) {
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers_, true));
  EXPECT_TRUE(requested_.empty());
}

TEST_F(OnDemandFilterShadowDiscoveryTest, DisabledWithoutShadowClusterDiscoveryConfig) {
  addRoutePolicy("shadow");
  auto mock_odcds = Upstream::MockOdCdsApiHandle::create();
  odcds_ = mock_odcds.get();
  captureRequests(*odcds_);
  setupWithConfig(std::make_shared<OnDemandFilterConfig>(
      DecodeHeadersBehavior::cdsRds(std::move(mock_odcds), std::chrono::milliseconds(5000)),
      *store_.rootScope(), "http.test."));
  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers_, true));
  EXPECT_TRUE(requested_.empty());
}

// Own cluster first (pauses as usual), then mirror clusters.
TEST_F(OnDemandFilterShadowDiscoveryTest, MirrorClustersAreDiscoveredAfterTheRequestsOwnCluster) {
  addRoutePolicy("shadow");
  EXPECT_CALL(decoder_callbacks_, clusterInfo())
      .WillOnce(Return(OptRef<const Upstream::ClusterInfo>{}))
      .WillRepeatedly(DoDefault());
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers_, true));
  ASSERT_THAT(requested_, ElementsAre(decoder_callbacks_.route_->route_entry_.cluster_name_));
  EXPECT_EQ(1UL, counter("cluster_discovery_requested"));
  EXPECT_EQ(0UL, counter("shadow_cluster_discovery_requested"));

  // Requested before the request resumes.
  size_t requested_when_resumed = 0;
  EXPECT_CALL(decoder_callbacks_, continueDecoding()).WillOnce([&]() {
    requested_when_resumed = requested_.size();
  });
  (*callbacks_[0])(Upstream::ClusterDiscoveryStatus::Available);
  EXPECT_EQ(2UL, requested_when_resumed);
  EXPECT_EQ("shadow", requested_[1]);
  EXPECT_EQ(1UL, counter("shadow_cluster_discovery_requested"));
  // Own stats are separate.
  EXPECT_EQ(1UL, counter("cluster_discovery_available"));
  EXPECT_EQ(0UL, pending("cluster_discovery_pending"));
}

TEST_F(OnDemandFilterShadowDiscoveryTest, NoMirrorDiscoveryWhenTheRequestsClusterIsNotFound) {
  addRoutePolicy("shadow");
  EXPECT_CALL(decoder_callbacks_, clusterInfo())
      .WillOnce(Return(OptRef<const Upstream::ClusterInfo>{}))
      .WillRepeatedly(DoDefault());
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, filter_->decodeHeaders(headers_, true));
  EXPECT_CALL(decoder_callbacks_, continueDecoding());
  (*callbacks_[0])(Upstream::ClusterDiscoveryStatus::Missing);
  // Nothing to mirror from.
  EXPECT_THAT(requested_, ElementsAre(decoder_callbacks_.route_->route_entry_.cluster_name_));
  EXPECT_EQ(0UL, counter("shadow_cluster_discovery_requested"));
}

// The route's odcds source and timeout are used.
TEST_F(OnDemandFilterShadowDiscoveryTest, PerRouteConfigProvidesTheDiscoverySettings) {
  addRoutePolicy("shadow");
  auto per_route_odcds = Upstream::MockOdCdsApiHandle::create();
  auto* per_route_odcds_ptr = per_route_odcds.get();
  captureRequests(*per_route_odcds_ptr);
  OnDemandFilterConfig per_route(
      DecodeHeadersBehavior::cdsRds(std::move(per_route_odcds), std::chrono::milliseconds(1234),
                                    ShadowDiscoveryOptions{cm_, runtime_}));
  ON_CALL(decoder_callbacks_, mostSpecificPerFilterConfig()).WillByDefault(Return(&per_route));
  // The filter-level odcds is not used.
  EXPECT_CALL(*odcds_, requestOnDemandClusterDiscovery(_, _, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers_, true));
  EXPECT_THAT(requested_, ElementsAre("shadow"));
  EXPECT_EQ(std::chrono::milliseconds(1234), timeouts_[0]);
}

// A per-route config replaces the filter's, so it must enable it itself.
TEST_F(OnDemandFilterShadowDiscoveryTest, PerRouteConfigWithoutShadowDiscoveryDisablesIt) {
  addRoutePolicy("shadow");
  auto per_route_odcds = Upstream::MockOdCdsApiHandle::create();
  captureRequests(*per_route_odcds);
  OnDemandFilterConfig per_route(
      DecodeHeadersBehavior::cdsRds(std::move(per_route_odcds), std::chrono::milliseconds(1234)));
  ON_CALL(decoder_callbacks_, mostSpecificPerFilterConfig()).WillByDefault(Return(&per_route));
  EXPECT_CALL(*odcds_, requestOnDemandClusterDiscovery(_, _, _)).Times(0);

  EXPECT_EQ(Http::FilterHeadersStatus::Continue, filter_->decodeHeaders(headers_, true));
  EXPECT_TRUE(requested_.empty());
}

TEST(OnDemandConfigTest, Basic) {
  NiceMock<Upstream::MockClusterManager> cm;
  NiceMock<Runtime::MockLoader> runtime;
  ProtobufMessage::StrictValidationVisitorImpl visitor;
  envoy::extensions::filters::http::on_demand::v3::OnDemand config;

  absl::Status status1 = absl::OkStatus();
  OnDemandFilterConfig config1(config, cm, runtime, visitor, status1);
  EXPECT_THAT(status1, IsOk());

  config.mutable_odcds();
  absl::Status status2 = absl::OkStatus();
  OnDemandFilterConfig config2(config, cm, runtime, visitor, status2);
  EXPECT_THAT(status2, IsOk());

  config.mutable_odcds()->set_resources_locator("foo");
  absl::Status status3 = absl::OkStatus();
  OnDemandFilterConfig config3(config, cm, runtime, visitor, status3);
  EXPECT_THAT(status3, HasStatus(absl::StatusCode::kInvalidArgument,
                                 "foo does not have a xdstp:, http: or file: scheme"));

  // A valid xdstp resources_locator is decoded and an OdCds API is allocated with it.
  config.mutable_odcds()->set_resources_locator("xdstp://foo/envoy.config.cluster.v3.Cluster/bar");
  absl::Status status4 = absl::OkStatus();
  OnDemandFilterConfig config4(config, cm, runtime, visitor, status4);
  EXPECT_THAT(status4, IsOk());

  // Mirror cluster discovery is accepted.
  config.mutable_odcds()->clear_resources_locator();
  config.mutable_odcds()->mutable_shadow_cluster_discovery();
  absl::Status status5 = absl::OkStatus();
  OnDemandFilterConfig config5(config, cm, runtime, visitor, status5);
  EXPECT_THAT(status5, IsOk());

  envoy::extensions::filters::http::on_demand::v3::PerRouteConfig per_route_config;
  per_route_config.mutable_odcds()->mutable_shadow_cluster_discovery();
  absl::Status status6 = absl::OkStatus();
  OnDemandFilterConfig config6(per_route_config, cm, runtime, visitor, status6);
  EXPECT_THAT(status6, IsOk());
}

} // namespace OnDemand
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
