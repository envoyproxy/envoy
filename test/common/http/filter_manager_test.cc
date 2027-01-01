#include <algorithm>
#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "envoy/common/optref.h"
#include "envoy/http/filter.h"
#include "envoy/http/header_map.h"
#include "envoy/matcher/matcher.h"
#include "envoy/stream_info/filter_state.h"

#include "source/common/filter/config_discovery_impl.h"
#include "source/common/http/filter_chain_helper.h"
#include "source/common/http/filter_manager.h"
#include "source/common/http/matching/inputs.h"
#include "source/common/matcher/exact_map_matcher.h"
#include "source/common/matcher/matcher.h"
#include "source/common/stream_info/filter_state_impl.h"
#include "source/common/stream_info/stream_info_impl.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/local_reply/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/server/overload_manager.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "gtest/gtest.h"

using testing::_;
using testing::InSequence;
using testing::Return;
using testing::StrictMock;

namespace Envoy {
namespace Http {

// Reads the sizes and capacities of the filter vectors that a filter chain creation fills, in the
// order filters_, the decoder vector and the encoder vector. The tests assert exact capacities,
// which are those of libc++ and libstdc++, the standard libraries CI builds.
class FilterManagerTestPeer {
public:
  static std::array<size_t, 3> sizes(const FilterManager& manager) {
    return {manager.filters_.size(), manager.decoder_filters_.entries_.size(),
            manager.encoder_filters_.entries_.size()};
  }
  static std::array<size_t, 3> capacities(const FilterManager& manager) {
    return {manager.filters_.capacity(), manager.decoder_filters_.entries_.capacity(),
            manager.encoder_filters_.entries_.capacity()};
  }
};

namespace {
using Protobuf::util::MessageDifferencer;

class FilterManagerTest : public testing::Test {
public:
  void initialize() {
    filter_manager_ = std::make_unique<DownstreamFilterManager>(
        filter_manager_callbacks_, dispatcher_, connection_, 0, nullptr, true, 10000,
        filter_factory_, local_reply_, protocol_, time_source_, filter_state_, overload_manager_);
  }

  // Simple helper to wrapper filter to the factory function.
  FilterFactoryCb createDecoderFilterFactoryCb(StreamDecoderFilterSharedPtr filter) {
    return [filter](FilterChainFactoryCallbacks& callbacks) {
      callbacks.addStreamDecoderFilter(filter);
    };
  }
  FilterFactoryCb createEncoderFilterFactoryCb(StreamEncoderFilterSharedPtr filter) {
    return [filter](FilterChainFactoryCallbacks& callbacks) {
      callbacks.addStreamEncoderFilter(filter);
    };
  }
  FilterFactoryCb createStreamFilterFactoryCb(StreamFilterSharedPtr filter) {
    return [filter](FilterChainFactoryCallbacks& callbacks) { callbacks.addStreamFilter(filter); };
  }
  FilterFactoryCb createLogHandlerFactoryCb(AccessLog::InstanceSharedPtr handler) {
    return [handler](FilterChainFactoryCallbacks& callbacks) {
      callbacks.addAccessLogHandler(handler);
    };
  }
  // Creates the stream's chain through the helper the HTTP connection manager uses.
  void createChainFromFactories(const FilterChainUtility::FilterFactoriesList& filter_factories) {
    EXPECT_CALL(filter_factory_, createFilterChain(_))
        .WillOnce([&filter_factories](FilterChainFactoryCallbacks& callbacks) -> bool {
          FilterChainUtility::createFilterChainForFactories(callbacks, filter_factories);
          return true;
        });
    EXPECT_TRUE(filter_manager_->createDownstreamFilterChain().created());
  }
  // Expects the sizes and capacities of filters_, the decoder vector and the encoder vector.
  void expectFilterVectors(std::array<size_t, 3> sizes, std::array<size_t, 3> capacities) {
    EXPECT_EQ(sizes, FilterManagerTestPeer::sizes(*filter_manager_));
    EXPECT_EQ(capacities, FilterManagerTestPeer::capacities(*filter_manager_));
  }

  void validateFilterStateData(const std::string& expected_name) {
    ASSERT_TRUE(filter_manager_->streamInfo().filterState()->hasData<LocalReplyOwnerObject>(
        LocalReplyFilterStateKey));
    auto fs_value =
        filter_manager_->streamInfo().filterState()->getDataReadOnly<LocalReplyOwnerObject>(
            LocalReplyFilterStateKey);
    EXPECT_EQ(fs_value->filterConfigName(), expected_name);
    EXPECT_EQ(fs_value->serializeAsString(), expected_name);

    auto expected = std::make_unique<Protobuf::StringValue>();
    expected->set_value(expected_name);
    EXPECT_TRUE(MessageDifferencer::Equals(*(fs_value->serializeAsProto()), *expected));
  }

  // Sends a local reply to a request that carries a gRPC content type but uses the given method,
  // and checks whether the reply is gRPC-style (trailers-only 200 with grpc-status) or plain HTTP.
  void runGrpcContentTypeLocalReplyTest(const std::string& method,
                                        bool grpc_local_reply_requires_post,
                                        bool expect_grpc_reply) {
    TestScopedRuntime scoped_runtime;
    scoped_runtime.mergeValues({{"envoy.reloadable_features.grpc_local_reply_requires_post",
                                 grpc_local_reply_requires_post ? "true" : "false"}});
    initialize();

    std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());
    EXPECT_CALL(*filter, decodeHeaders(_, true))
        .WillRepeatedly([&](RequestHeaderMap&, bool) -> FilterHeadersStatus {
          filter->callbacks_->sendLocalReply(Code::ServiceUnavailable, "no healthy upstream",
                                             nullptr, std::nullopt, "details");
          return FilterHeadersStatus::StopIteration;
        });

    EXPECT_CALL(filter_factory_, createFilterChain(_))
        .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
          auto factory = createDecoderFilterFactoryCb(filter);
          callbacks.setFilterConfigName("configName1");
          factory(callbacks);
          return true;
        });

    RequestHeaderMapPtr request_headers{
        new TestRequestHeaderMapImpl{{":authority", "host"},
                                     {":path", "/"},
                                     {":method", method},
                                     {"content-type", "application/grpc"}}};
    ON_CALL(filter_manager_callbacks_, requestHeaders())
        .WillByDefault(Return(makeOptRef(*request_headers)));

    filter_manager_->createDownstreamFilterChain();
    filter_manager_->requestHeadersInitialized();

    EXPECT_CALL(local_reply_, rewrite(_, _, _, _, _, _));
    EXPECT_CALL(filter_manager_callbacks_, setResponseHeaders_(_))
        .WillOnce([expect_grpc_reply](auto& response_headers) {
          if (expect_grpc_reply) {
            EXPECT_EQ("200", response_headers.getStatusValue());
            EXPECT_THAT(response_headers,
                        ContainsHeader(Http::Headers::get().ContentType, "application/grpc"));
            EXPECT_THAT(response_headers, ContainsHeader(Http::Headers::get().GrpcStatus, "14"));
          } else {
            EXPECT_EQ("503", response_headers.getStatusValue());
            EXPECT_THAT(response_headers,
                        ContainsHeader(Http::Headers::get().ContentType, "text/plain"));
            EXPECT_EQ(nullptr, response_headers.GrpcStatus());
          }
        });
    EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _));
    EXPECT_CALL(filter_manager_callbacks_, endStream());

    filter_manager_->decodeHeaders(*request_headers, true);

    filter_manager_->destroyFilters();
  }

  void runSendDirectLocalReplySavedResponseMetadataTest(bool flush_saved_response_metadata) {
    initialize();

    std::shared_ptr<MockStreamFilter> filter_1(new NiceMock<MockStreamFilter>());
    std::shared_ptr<MockStreamFilter> filter_2(new NiceMock<MockStreamFilter>());

    EXPECT_CALL(filter_factory_, createFilterChain(_))
        .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
          auto factory = createStreamFilterFactoryCb(filter_1);
          callbacks.setFilterConfigName("configName1");
          factory(callbacks);
          factory = createStreamFilterFactoryCb(filter_2);
          callbacks.setFilterConfigName("configName2");
          factory(callbacks);
          return true;
        });

    RequestHeaderMapPtr request_headers{
        new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
    ON_CALL(filter_manager_callbacks_, requestHeaders())
        .WillByDefault(Return(makeOptRef(*request_headers)));
    ON_CALL(filter_manager_callbacks_, responseHeaders())
        .WillByDefault([this]() -> ResponseHeaderMapOptRef {
          return makeOptRefFromPtr(filter_manager_callbacks_.response_headers_.get());
        });

    filter_manager_->createDownstreamFilterChain();
    filter_manager_->requestHeadersInitialized();

    EXPECT_CALL(*filter_1, decodeHeaders(_, _)).WillOnce(Return(FilterHeadersStatus::Continue));
    EXPECT_CALL(*filter_2, decodeHeaders(_, _)).WillOnce(Return(FilterHeadersStatus::Continue));
    filter_manager_->decodeHeaders(*request_headers, false);

    MetadataMap metadata_map = {{"local-reply", "metadata"}};
    EXPECT_CALL(filter_manager_callbacks_, setResponseHeaders_(_)).Times(2);
    EXPECT_CALL(local_reply_, rewrite(_, _, _, _, _, _));
    if (!flush_saved_response_metadata) {
      EXPECT_CALL(filter_manager_callbacks_, encodeMetadata(_)).Times(0);
    }

    {
      InSequence s;
      EXPECT_CALL(*filter_2, encodeHeaders(_, false))
          .WillOnce([&](ResponseHeaderMap&, bool) -> FilterHeadersStatus {
            filter_2->encoder_callbacks_->addEncodedMetadata(
                std::make_unique<MetadataMap>(metadata_map));
            return FilterHeadersStatus::Continue;
          });
      EXPECT_CALL(*filter_1, encodeHeaders(_, false))
          .WillOnce([&](ResponseHeaderMap&, bool) -> FilterHeadersStatus {
            filter_1->encoder_callbacks_->sendLocalReply(Code::InternalServerError, "body", nullptr,
                                                         std::nullopt, "direct_local_reply");
            return FilterHeadersStatus::StopIteration;
          });
      EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false));
      EXPECT_CALL(filter_manager_callbacks_, encodeData(_, !flush_saved_response_metadata))
          .WillOnce([&](Buffer::Instance& data, bool end_stream) -> void {
            EXPECT_EQ("body", data.toString());
            EXPECT_EQ(!flush_saved_response_metadata, end_stream);
          });
      if (flush_saved_response_metadata) {
        EXPECT_CALL(filter_manager_callbacks_, encodeMetadata(_))
            .WillOnce([&](MetadataMapPtr&& metadata_map_ptr) -> void {
              EXPECT_EQ(metadata_map, *metadata_map_ptr);
            });
        EXPECT_CALL(filter_manager_callbacks_, encodeData(_, true))
            .WillOnce([](Buffer::Instance& data, bool) -> void { EXPECT_EQ(0, data.length()); });
      }
      EXPECT_CALL(filter_manager_callbacks_, endStream());
    }

    filter_2->decoder_callbacks_->encodeHeaders(
        std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
        false, "upstream_response");

    validateFilterStateData("configName1");

    filter_manager_->destroyFilters();
  }

  void runAddDecodedDataOnContinueTest(bool forward_data);
  void runSidestreamWatermarkResponseBufferTest(bool per_filter_buffer);

  // Encoder chain used by the added-trailer tests. Encode order is first_filter,
  // [middle_filter,] last_filter, codec; router_filter is the terminal decoder filter.
  struct EncoderTrailerChain {
    std::shared_ptr<NiceMock<MockStreamEncoderFilter>> last_filter{
        std::make_shared<NiceMock<MockStreamEncoderFilter>>()};
    std::shared_ptr<NiceMock<MockStreamEncoderFilter>> middle_filter;
    std::shared_ptr<NiceMock<MockStreamEncoderFilter>> first_filter{
        std::make_shared<NiceMock<MockStreamEncoderFilter>>()};
    std::shared_ptr<NiceMock<MockStreamDecoderFilter>> router_filter{
        std::make_shared<NiceMock<MockStreamDecoderFilter>>()};
    RequestHeaderMapPtr request_headers;
  };

  // Builds the chain, sends request headers through the router filter, and sends 200 response
  // headers with every encoder filter returning Continue except last_filter, which returns
  // `last_headers_status`, and first_filter, which returns `first_headers_status`.
  EncoderTrailerChain
  setupEncoderTrailerChain(bool with_middle_filter,
                           FilterHeadersStatus last_headers_status = FilterHeadersStatus::Continue,
                           FilterHeadersStatus first_headers_status = FilterHeadersStatus::Continue,
                           bool request_end_stream = true);
  void runEncodeDataAddTrailersOnStopIterationNoBufferTest(bool forward_held_trailers);

  std::unique_ptr<DownstreamFilterManager> filter_manager_;
  NiceMock<MockFilterManagerCallbacks> filter_manager_callbacks_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  NiceMock<Network::MockConnection> connection_;
  Envoy::Http::MockFilterChainFactory filter_factory_;
  NiceMock<LocalReply::MockLocalReply> local_reply_;
  Protocol protocol_{Protocol::Http2};
  NiceMock<MockTimeSystem> time_source_;
  StreamInfo::FilterStateSharedPtr filter_state_ =
      std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::LifeSpan::Connection);
  NiceMock<Server::MockOverloadManager> overload_manager_;
};

TEST_F(FilterManagerTest, LowWatermarkWithoutHighWatermark) {
  initialize();

  EXPECT_ENVOY_BUG(
      filter_manager_->callLowWatermarkCallbacks(),
      "HTTP filter manager low watermark callback without a preceding high watermark callback");
  EXPECT_FALSE(filter_manager_->aboveHighWatermark());
  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, AddWatermarkCallbacksDuringWatermarkCallbackCatchesUpOnce) {
  initialize();
  auto decoder_filter = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.setFilterConfigName("");
        createDecoderFilterFactoryCb(decoder_filter)(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  // Start with two subscribers to match inline capacity so the reentrant add forces reallocation.
  StrictMock<MockDownstreamWatermarkCallbacks> downstream_cb1;
  StrictMock<MockDownstreamWatermarkCallbacks> downstream_cb2;
  StrictMock<MockDownstreamWatermarkCallbacks> downstream_cb3;
  decoder_filter->callbacks_->addDownstreamWatermarkCallbacks(downstream_cb1);
  decoder_filter->callbacks_->addDownstreamWatermarkCallbacks(downstream_cb2);

  EXPECT_CALL(downstream_cb1, onAboveWriteBufferHighWatermark()).WillOnce([&]() {
    decoder_filter->callbacks_->addDownstreamWatermarkCallbacks(downstream_cb3);
  });
  EXPECT_CALL(downstream_cb2, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(downstream_cb3, onAboveWriteBufferHighWatermark());
  filter_manager_->callHighWatermarkCallbacks();
  EXPECT_CALL(downstream_cb1, onBelowWriteBufferLowWatermark());
  EXPECT_CALL(downstream_cb2, onBelowWriteBufferLowWatermark());
  EXPECT_CALL(downstream_cb3, onBelowWriteBufferLowWatermark());
  filter_manager_->callLowWatermarkCallbacks();
  decoder_filter->callbacks_->removeDownstreamWatermarkCallbacks(downstream_cb1);
  decoder_filter->callbacks_->removeDownstreamWatermarkCallbacks(downstream_cb2);
  decoder_filter->callbacks_->removeDownstreamWatermarkCallbacks(downstream_cb3);

  StrictMock<MockUpstreamWatermarkCallbacks> upstream_cb1;
  StrictMock<MockUpstreamWatermarkCallbacks> upstream_cb2;
  StrictMock<MockUpstreamWatermarkCallbacks> upstream_cb3;
  decoder_filter->callbacks_->addUpstreamWatermarkCallbacks(upstream_cb1);
  decoder_filter->callbacks_->addUpstreamWatermarkCallbacks(upstream_cb2);

  EXPECT_CALL(upstream_cb1, onAboveWriteBufferHighWatermark()).WillOnce([&]() {
    decoder_filter->callbacks_->addUpstreamWatermarkCallbacks(upstream_cb3);
  });
  EXPECT_CALL(upstream_cb2, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(upstream_cb3, onAboveWriteBufferHighWatermark());
  filter_manager_->callUpstreamHighWatermarkCallbacks();
  EXPECT_CALL(upstream_cb1, onBelowWriteBufferLowWatermark());
  EXPECT_CALL(upstream_cb2, onBelowWriteBufferLowWatermark());
  EXPECT_CALL(upstream_cb3, onBelowWriteBufferLowWatermark());
  filter_manager_->callUpstreamLowWatermarkCallbacks();
  decoder_filter->callbacks_->removeUpstreamWatermarkCallbacks(upstream_cb1);
  decoder_filter->callbacks_->removeUpstreamWatermarkCallbacks(upstream_cb2);
  decoder_filter->callbacks_->removeUpstreamWatermarkCallbacks(upstream_cb3);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, UpstreamLowWatermarkWithoutHighWatermark) {
  initialize();

  EXPECT_ENVOY_BUG(filter_manager_->callUpstreamLowWatermarkCallbacks(),
                   "HTTP filter manager watermark callback underflow");
  EXPECT_EQ(0U, filter_manager_->upstreamHighWatermarkCount());
  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, EncoderFilterLowWatermarkWithoutHighWatermark) {
  initialize();

  EXPECT_ENVOY_BUG(filter_manager_->callEncoderFilterLowWatermarkCallbacks(),
                   "HTTP filter manager encoder filter low watermark callback without a preceding "
                   "high watermark callback");
  EXPECT_FALSE(filter_manager_->aboveHighWatermark());
  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, SidestreamWatermarksSeparatedFromEncoderFilterWatermarks) {
  initialize();

  auto decoder_filter = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto decoder_factory = createDecoderFilterFactoryCb(decoder_filter);
        callbacks.setFilterConfigName("");
        decoder_factory(callbacks);
        return true;
      });

  filter_manager_->createDownstreamFilterChain();

  MockDownstreamWatermarkCallbacks downstream_callbacks;
  MockDownstreamWatermarkCallbacks sidestream_callbacks;

  decoder_filter->callbacks_->addDownstreamWatermarkCallbacks(downstream_callbacks);
  decoder_filter->callbacks_->addSidestreamWatermarkCallbacks(sidestream_callbacks);

  EXPECT_FALSE(filter_manager_->aboveHighWatermark());
  EXPECT_FALSE(decoder_filter->callbacks_->downstreamAboveHighWatermark());

  // Encoder filter high watermark: only downstream_callbacks should be notified;
  // sidestream_callbacks must NOT be notified.
  EXPECT_CALL(downstream_callbacks, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(sidestream_callbacks, onAboveWriteBufferHighWatermark()).Times(0);
  filter_manager_->callEncoderFilterHighWatermarkCallbacks();
  EXPECT_TRUE(filter_manager_->aboveHighWatermark());
  EXPECT_FALSE(decoder_filter->callbacks_->downstreamAboveHighWatermark());

  // True downstream high watermark: both downstream_callbacks and sidestream_callbacks should be
  // notified.
  EXPECT_CALL(downstream_callbacks, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(sidestream_callbacks, onAboveWriteBufferHighWatermark());
  filter_manager_->callHighWatermarkCallbacks();
  EXPECT_TRUE(filter_manager_->aboveHighWatermark());
  EXPECT_TRUE(decoder_filter->callbacks_->downstreamAboveHighWatermark());

  // True downstream low watermark: both downstream_callbacks and sidestream_callbacks should be
  // notified.
  EXPECT_CALL(downstream_callbacks, onBelowWriteBufferLowWatermark());
  EXPECT_CALL(sidestream_callbacks, onBelowWriteBufferLowWatermark());
  filter_manager_->callLowWatermarkCallbacks();
  EXPECT_TRUE(filter_manager_->aboveHighWatermark());
  EXPECT_FALSE(decoder_filter->callbacks_->downstreamAboveHighWatermark());

  // Encoder filter low watermark: only downstream_callbacks should be notified;
  // sidestream_callbacks must NOT be notified.
  EXPECT_CALL(downstream_callbacks, onBelowWriteBufferLowWatermark());
  EXPECT_CALL(sidestream_callbacks, onBelowWriteBufferLowWatermark()).Times(0);
  filter_manager_->callEncoderFilterLowWatermarkCallbacks();
  EXPECT_FALSE(filter_manager_->aboveHighWatermark());
  EXPECT_FALSE(decoder_filter->callbacks_->downstreamAboveHighWatermark());

  // Clean up
  decoder_filter->callbacks_->removeDownstreamWatermarkCallbacks(downstream_callbacks);
  decoder_filter->callbacks_->removeSidestreamWatermarkCallbacks(sidestream_callbacks);
  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, SidestreamWatermarkReplayOnRegistration) {
  initialize();

  auto decoder_filter = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto decoder_factory = createDecoderFilterFactoryCb(decoder_filter);
        callbacks.setFilterConfigName("");
        decoder_factory(callbacks);
        return true;
      });

  filter_manager_->createDownstreamFilterChain();

  // Raise encoder filter high watermark before registration.
  filter_manager_->callEncoderFilterHighWatermarkCallbacks();
  EXPECT_TRUE(filter_manager_->aboveHighWatermark());

  // New downstream watermark callback should receive replayed encoder filter high watermark.
  MockDownstreamWatermarkCallbacks downstream_callbacks;
  EXPECT_CALL(downstream_callbacks, onAboveWriteBufferHighWatermark());
  decoder_filter->callbacks_->addDownstreamWatermarkCallbacks(downstream_callbacks);

  // New sidestream watermark callback should NOT receive replayed encoder filter high watermark.
  MockDownstreamWatermarkCallbacks sidestream_callbacks;
  EXPECT_CALL(sidestream_callbacks, onAboveWriteBufferHighWatermark()).Times(0);
  decoder_filter->callbacks_->addSidestreamWatermarkCallbacks(sidestream_callbacks);

  // Now raise true downstream high watermark and verify a newly registered sidestream callback
  // receives the replayed downstream high watermark.
  EXPECT_CALL(downstream_callbacks, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(sidestream_callbacks, onAboveWriteBufferHighWatermark());
  filter_manager_->callHighWatermarkCallbacks();

  MockDownstreamWatermarkCallbacks late_sidestream_callbacks;
  EXPECT_CALL(late_sidestream_callbacks, onAboveWriteBufferHighWatermark());
  decoder_filter->callbacks_->addSidestreamWatermarkCallbacks(late_sidestream_callbacks);

  // Removing a sidestream callback while downstream high watermark is active should not unwind it;
  // unwinding is owned by StreamFilterSidestreamWatermarkCallbacks.
  EXPECT_CALL(late_sidestream_callbacks, onBelowWriteBufferLowWatermark()).Times(0);
  decoder_filter->callbacks_->removeSidestreamWatermarkCallbacks(late_sidestream_callbacks);

  // Clear downstream watermark.
  EXPECT_CALL(downstream_callbacks, onBelowWriteBufferLowWatermark());
  EXPECT_CALL(sidestream_callbacks, onBelowWriteBufferLowWatermark());
  EXPECT_CALL(late_sidestream_callbacks, onBelowWriteBufferLowWatermark()).Times(0);
  filter_manager_->callLowWatermarkCallbacks();
  EXPECT_TRUE(filter_manager_->aboveHighWatermark());

  // Clear encoder filter watermark.
  EXPECT_CALL(downstream_callbacks, onBelowWriteBufferLowWatermark());
  EXPECT_CALL(sidestream_callbacks, onBelowWriteBufferLowWatermark()).Times(0);
  EXPECT_CALL(late_sidestream_callbacks, onBelowWriteBufferLowWatermark()).Times(0);
  filter_manager_->callEncoderFilterLowWatermarkCallbacks();
  EXPECT_FALSE(filter_manager_->aboveHighWatermark());

  decoder_filter->callbacks_->removeDownstreamWatermarkCallbacks(downstream_callbacks);
  decoder_filter->callbacks_->removeSidestreamWatermarkCallbacks(sidestream_callbacks);
  filter_manager_->destroyFilters();
}

void FilterManagerTest::runSidestreamWatermarkResponseBufferTest(bool per_filter_buffer) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.filter_manager_per_filter_buffer",
                               per_filter_buffer ? "true" : "false"}});
  initialize();

  auto decoder_filter = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
  auto encoder_filter = std::make_shared<NiceMock<MockStreamEncoderFilter>>();
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto decoder_factory = createDecoderFilterFactoryCb(decoder_filter);
        callbacks.setFilterConfigName("");
        decoder_factory(callbacks);
        auto encoder_factory = createEncoderFilterFactoryCb(encoder_filter);
        callbacks.setFilterConfigName("");
        encoder_factory(callbacks);
        return true;
      });

  ON_CALL(filter_manager_callbacks_, responseHeaders())
      .WillByDefault([this]() -> ResponseHeaderMapOptRef {
        return makeOptRefFromPtr(filter_manager_callbacks_.response_headers_.get());
      });

  filter_manager_->createDownstreamFilterChain();
  filter_manager_->setBufferLimit(8);

  StrictMock<MockDownstreamWatermarkCallbacks> downstream_callbacks;
  StrictMock<MockDownstreamWatermarkCallbacks> sidestream_callbacks;
  decoder_filter->callbacks_->addDownstreamWatermarkCallbacks(downstream_callbacks);
  decoder_filter->callbacks_->addSidestreamWatermarkCallbacks(sidestream_callbacks);

  EXPECT_CALL(*encoder_filter, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false));
  decoder_filter->callbacks_->encodeHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
      false, "upstream_response");

  // Buffer response data past buffer_limit_ with StopIterationAndWatermark.
  // responseDataTooLarge() should notify downstream_callbacks (via encoder filter watermark)
  // without notifying sidestream_callbacks.
  EXPECT_CALL(*encoder_filter, encodeData(_, false))
      .WillOnce(Return(FilterDataStatus::StopIterationAndWatermark));
  EXPECT_CALL(downstream_callbacks, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(sidestream_callbacks, onAboveWriteBufferHighWatermark()).Times(0);
  Buffer::OwnedImpl response_data(std::string(16, 'a'));
  decoder_filter->callbacks_->encodeData(response_data, false);
  EXPECT_TRUE(filter_manager_->aboveHighWatermark());

  // A sidestream callback registered while the response buffer watermark is active must NOT
  // receive a replayed high watermark.
  StrictMock<MockDownstreamWatermarkCallbacks> late_sidestream_callbacks;
  EXPECT_CALL(late_sidestream_callbacks, onAboveWriteBufferHighWatermark()).Times(0);
  decoder_filter->callbacks_->addSidestreamWatermarkCallbacks(late_sidestream_callbacks);

  // Continuing encoding drains the response buffer and triggers responseDataDrained().
  // Only downstream_callbacks should receive the low watermark.
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
      .WillOnce([](Buffer::Instance& data, bool) { data.drain(data.length()); });
  EXPECT_CALL(downstream_callbacks, onBelowWriteBufferLowWatermark());
  EXPECT_CALL(sidestream_callbacks, onBelowWriteBufferLowWatermark()).Times(0);
  EXPECT_CALL(late_sidestream_callbacks, onBelowWriteBufferLowWatermark()).Times(0);
  encoder_filter->callbacks_->continueEncoding();
  EXPECT_FALSE(filter_manager_->aboveHighWatermark());

  decoder_filter->callbacks_->removeDownstreamWatermarkCallbacks(downstream_callbacks);
  decoder_filter->callbacks_->removeSidestreamWatermarkCallbacks(sidestream_callbacks);
  decoder_filter->callbacks_->removeSidestreamWatermarkCallbacks(late_sidestream_callbacks);
  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, SidestreamWatermarkExcludesResponseBufferWatermark) {
  runSidestreamWatermarkResponseBufferTest(false);
}

TEST_F(FilterManagerTest, SidestreamWatermarkExcludesResponseBufferWatermarkPerFilterBuffer) {
  runSidestreamWatermarkResponseBufferTest(true);
}

TEST_F(FilterManagerTest, SidestreamWatermarkReentrantLowDoesNotInvertOrder) {
  initialize();
  auto decoder_filter = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.setFilterConfigName("");
        createDecoderFilterFactoryCb(decoder_filter)(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  StrictMock<MockDownstreamWatermarkCallbacks> downstream_cb;
  StrictMock<MockDownstreamWatermarkCallbacks> sidestream_cb1;
  StrictMock<MockDownstreamWatermarkCallbacks> sidestream_cb2;
  decoder_filter->callbacks_->addDownstreamWatermarkCallbacks(downstream_cb);
  decoder_filter->callbacks_->addSidestreamWatermarkCallbacks(sidestream_cb1);
  decoder_filter->callbacks_->addSidestreamWatermarkCallbacks(sidestream_cb2);

  // Case 1: Reentrant callLowWatermarkCallbacks() inside a main watermark callback cancels the
  // high before sidestream fanout runs, so sidestream subscribers never see low before high.
  {
    InSequence s;
    EXPECT_CALL(downstream_cb, onAboveWriteBufferHighWatermark()).WillOnce([&]() {
      filter_manager_->callLowWatermarkCallbacks();
    });
    EXPECT_CALL(downstream_cb, onBelowWriteBufferLowWatermark());
  }
  filter_manager_->callHighWatermarkCallbacks();
  EXPECT_FALSE(filter_manager_->aboveHighWatermark());
  EXPECT_FALSE(filter_manager_->downstreamAboveHighWatermark());

  // Case 2: Reentrant callLowWatermarkCallbacks() inside the first sidestream subscriber unwinds
  // the main subscriber and the first sidestream subscriber without notifying the second.
  {
    InSequence s;
    EXPECT_CALL(downstream_cb, onAboveWriteBufferHighWatermark());
    EXPECT_CALL(sidestream_cb1, onAboveWriteBufferHighWatermark()).WillOnce([&]() {
      filter_manager_->callLowWatermarkCallbacks();
    });
    EXPECT_CALL(downstream_cb, onBelowWriteBufferLowWatermark());
    EXPECT_CALL(sidestream_cb1, onBelowWriteBufferLowWatermark());
  }
  filter_manager_->callHighWatermarkCallbacks();
  EXPECT_FALSE(filter_manager_->aboveHighWatermark());
  EXPECT_FALSE(filter_manager_->downstreamAboveHighWatermark());

  // Subsequent high/low cycle delivers cleanly to all subscribers.
  EXPECT_CALL(downstream_cb, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(sidestream_cb1, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(sidestream_cb2, onAboveWriteBufferHighWatermark());
  filter_manager_->callHighWatermarkCallbacks();
  EXPECT_CALL(downstream_cb, onBelowWriteBufferLowWatermark());
  EXPECT_CALL(sidestream_cb1, onBelowWriteBufferLowWatermark());
  EXPECT_CALL(sidestream_cb2, onBelowWriteBufferLowWatermark());
  filter_manager_->callLowWatermarkCallbacks();

  decoder_filter->callbacks_->removeDownstreamWatermarkCallbacks(downstream_cb);
  decoder_filter->callbacks_->removeSidestreamWatermarkCallbacks(sidestream_cb1);
  decoder_filter->callbacks_->removeSidestreamWatermarkCallbacks(sidestream_cb2);
  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, RequestHeadersOrResponseHeadersAccess) {
  initialize();

  auto decoder_filter = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
  auto encoder_filter = std::make_shared<NiceMock<MockStreamEncoderFilter>>();

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto decoder_factory = createDecoderFilterFactoryCb(decoder_filter);
        callbacks.setFilterConfigName("");
        decoder_factory(callbacks);
        auto encoder_factory = createEncoderFilterFactoryCb(encoder_filter);
        callbacks.setFilterConfigName("");
        encoder_factory(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  RequestHeaderMapPtr request_headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  RequestTrailerMapPtr request_trailers{new TestRequestTrailerMapImpl{{"foo", "bar"}}};
  ResponseTrailerMapPtr response_trailers{new TestResponseTrailerMapImpl{{"foo", "bar"}}};
  ResponseHeaderMapPtr informational_headers{
      new TestResponseHeaderMapImpl{{":status", "100"}, {"foo", "bar"}}};

  EXPECT_CALL(filter_manager_callbacks_, requestHeaders())
      .Times(2)
      .WillRepeatedly(Return(makeOptRef(*request_headers)));
  EXPECT_CALL(filter_manager_callbacks_, responseHeaders())
      .Times(2)
      .WillRepeatedly(Return(makeOptRef(*response_headers)));
  EXPECT_CALL(filter_manager_callbacks_, requestTrailers())
      .Times(2)
      .WillRepeatedly(Return(makeOptRef(*request_trailers)));
  EXPECT_CALL(filter_manager_callbacks_, responseTrailers())
      .Times(2)
      .WillRepeatedly(Return(makeOptRef(*response_trailers)));
  EXPECT_CALL(filter_manager_callbacks_, informationalHeaders())
      .Times(2)
      .WillRepeatedly(Return(makeOptRef(*informational_headers)));

  EXPECT_EQ(decoder_filter->callbacks_->requestHeaders().ptr(), request_headers.get());
  EXPECT_EQ(decoder_filter->callbacks_->responseHeaders().ptr(), response_headers.get());
  EXPECT_EQ(decoder_filter->callbacks_->requestTrailers().ptr(), request_trailers.get());
  EXPECT_EQ(decoder_filter->callbacks_->responseTrailers().ptr(), response_trailers.get());
  EXPECT_EQ(decoder_filter->callbacks_->informationalHeaders().ptr(), informational_headers.get());

  EXPECT_EQ(encoder_filter->callbacks_->requestHeaders().ptr(), request_headers.get());
  EXPECT_EQ(encoder_filter->callbacks_->responseHeaders().ptr(), response_headers.get());
  EXPECT_EQ(encoder_filter->callbacks_->requestTrailers().ptr(), request_trailers.get());
  EXPECT_EQ(encoder_filter->callbacks_->responseTrailers().ptr(), response_trailers.get());
  EXPECT_EQ(encoder_filter->callbacks_->informationalHeaders().ptr(), informational_headers.get());

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, SendLocalReplyToPostWithGrpcContentTypeIsGrpc) {
  runGrpcContentTypeLocalReplyTest("POST", /*grpc_local_reply_requires_post=*/true,
                                   /*expect_grpc_reply=*/true);
}

// A request with a gRPC content type but a method other than POST is not a gRPC request
// (https://github.com/grpc/grpc/blob/master/doc/PROTOCOL-HTTP2.md), so it gets an ordinary HTTP
// local reply rather than a trailers-only 200 that an HTTP cache could store. See
// https://github.com/envoyproxy/envoy/issues/48070.
TEST_F(FilterManagerTest, SendLocalReplyToGetWithGrpcContentTypeIsNotGrpc) {
  runGrpcContentTypeLocalReplyTest("GET", /*grpc_local_reply_requires_post=*/true,
                                   /*expect_grpc_reply=*/false);
}

TEST_F(FilterManagerTest, SendLocalReplyToHeadWithGrpcContentTypeIsNotGrpc) {
  runGrpcContentTypeLocalReplyTest("HEAD", /*grpc_local_reply_requires_post=*/true,
                                   /*expect_grpc_reply=*/false);
}

// With the runtime guard disabled the legacy gRPC-style reply is produced for any method.
TEST_F(FilterManagerTest, SendLocalReplyToGetWithGrpcContentTypeIsGrpcWhenPostNotRequired) {
  runGrpcContentTypeLocalReplyTest("GET", /*grpc_local_reply_requires_post=*/false,
                                   /*expect_grpc_reply=*/true);
}

// Verifies that the local reply persists the gRPC classification even if the request headers are
// modified.
TEST_F(FilterManagerTest, SendLocalReplyDuringDecodingGrpcClassiciation) {
  initialize();

  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());

  EXPECT_CALL(*filter, decodeHeaders(_, true))
      .WillRepeatedly([&](RequestHeaderMap& headers, bool) -> FilterHeadersStatus {
        headers.setContentType("text/plain");

        filter->callbacks_->sendLocalReply(Code::InternalServerError, "", nullptr, std::nullopt,
                                           "details");

        return FilterHeadersStatus::StopIteration;
      });

  RequestHeaderMapPtr grpc_headers{
      new TestRequestHeaderMapImpl{{":authority", "host"},
                                   {":path", "/"},
                                   {":method", "POST"},
                                   {"content-type", "application/grpc"}}};

  ON_CALL(filter_manager_callbacks_, requestHeaders())
      .WillByDefault(Return(makeOptRef(*grpc_headers)));

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(filter);
        callbacks.setFilterConfigName("configName1");
        factory(callbacks);
        return true;
      });

  filter_manager_->createDownstreamFilterChain();

  filter_manager_->requestHeadersInitialized();

  EXPECT_CALL(local_reply_, rewrite(_, _, _, _, _, _));
  EXPECT_CALL(filter_manager_callbacks_, setResponseHeaders_(_))
      .WillOnce([](auto& response_headers) {
        EXPECT_THAT(response_headers,
                    ContainsHeader(Http::Headers::get().ContentType, "application/grpc"));
      });
  EXPECT_CALL(filter_manager_callbacks_, resetIdleTimer());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _));
  EXPECT_CALL(filter_manager_callbacks_, endStream());

  filter_manager_->decodeHeaders(*grpc_headers, true);

  validateFilterStateData("configName1");

  filter_manager_->destroyFilters();
}

// Verifies that the local reply persists the gRPC classification even if the request headers are
// modified when directly encoding a response.
TEST_F(FilterManagerTest, SendLocalReplyDuringEncodingGrpcClassiciation) {
  initialize();

  std::shared_ptr<MockStreamDecoderFilter> decoder_filter(new NiceMock<MockStreamDecoderFilter>());

  EXPECT_CALL(*decoder_filter, decodeHeaders(_, true))
      .WillRepeatedly([&](RequestHeaderMap& headers, bool) -> FilterHeadersStatus {
        headers.setContentType("text/plain");

        ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
        decoder_filter->callbacks_->encodeHeaders(std::move(response_headers), true, "test");

        return FilterHeadersStatus::StopIteration;
      });

  std::shared_ptr<MockStreamFilter> encoder_filter(new NiceMock<MockStreamFilter>());

  EXPECT_CALL(*encoder_filter, encodeHeaders(_, true))
      .WillRepeatedly([&](auto&, bool) -> FilterHeadersStatus {
        encoder_filter->encoder_callbacks_->sendLocalReply(Code::InternalServerError, "", nullptr,
                                                           std::nullopt, "details");
        return FilterHeadersStatus::StopIteration;
      });

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto decoder_factory = createDecoderFilterFactoryCb(decoder_filter);
        callbacks.setFilterConfigName("configName1");
        decoder_factory(callbacks);

        auto stream_factory = createStreamFilterFactoryCb(encoder_filter);
        callbacks.setFilterConfigName("configName2");
        stream_factory(callbacks);
        return true;
      });

  RequestHeaderMapPtr grpc_headers{
      new TestRequestHeaderMapImpl{{":authority", "host"},
                                   {":path", "/"},
                                   {":method", "POST"},
                                   {"content-type", "application/grpc"}}};

  ON_CALL(filter_manager_callbacks_, requestHeaders())
      .WillByDefault(Return(makeOptRef(*grpc_headers)));
  filter_manager_->createDownstreamFilterChain();

  filter_manager_->requestHeadersInitialized();
  EXPECT_CALL(local_reply_, rewrite(_, _, _, _, _, _));
  EXPECT_CALL(filter_manager_callbacks_, setResponseHeaders_(_))
      .WillOnce([](auto&) {})
      .WillOnce([](auto& response_headers) {
        EXPECT_THAT(response_headers,
                    ContainsHeader(Http::Headers::get().ContentType, "application/grpc"));
      });
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _));
  EXPECT_CALL(filter_manager_callbacks_, endStream());

  filter_manager_->decodeHeaders(*grpc_headers, true);

  validateFilterStateData("configName2");

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, SendDirectLocalReplyEncodesSavedResponseMetadata) {
  runSendDirectLocalReplySavedResponseMetadataTest(true);
}

TEST_F(FilterManagerTest, SendDirectLocalReplySkipsSavedResponseMetadataWhenRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.direct_local_reply_flush_saved_response_metadata", "false"}});
  runSendDirectLocalReplySavedResponseMetadataTest(false);
}

TEST_F(FilterManagerTest, OnLocalReply) {
  initialize();

  std::shared_ptr<MockStreamDecoderFilter> decoder_filter(new NiceMock<MockStreamDecoderFilter>());
  std::shared_ptr<MockStreamEncoderFilter> encoder_filter(new NiceMock<MockStreamEncoderFilter>());
  std::shared_ptr<MockStreamFilter> stream_filter(new NiceMock<MockStreamFilter>());

  RequestHeaderMapPtr headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};

  ON_CALL(filter_manager_callbacks_, requestHeaders()).WillByDefault(Return(makeOptRef(*headers)));

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto decoder_factory = createDecoderFilterFactoryCb(decoder_filter);
        callbacks.setFilterConfigName("configName1");
        decoder_factory(callbacks);
        auto stream_factory = createStreamFilterFactoryCb(stream_filter);
        callbacks.setFilterConfigName("configName2");
        stream_factory(callbacks);
        auto encoder_factory = createEncoderFilterFactoryCb(encoder_filter);
        callbacks.setFilterConfigName("configName3");
        encoder_factory(callbacks);
        return true;
      });

  filter_manager_->createDownstreamFilterChain();
  filter_manager_->requestHeadersInitialized();
  filter_manager_->decodeHeaders(*headers, true);

  // Make sure all 3 filters get onLocalReply, and that the reset is preserved
  // even if not the last return.
  EXPECT_CALL(*decoder_filter, onLocalReply(_))
      .WillOnce(
          [&](const StreamFilterBase::LocalReplyData& local_reply_data) -> Http::LocalErrorStatus {
            EXPECT_THAT(local_reply_data.grpc_status_, testing::Optional(Grpc::Status::Internal));
            EXPECT_EQ(local_reply_data.body_, "body");
            return Http::LocalErrorStatus::Continue;
          });
  EXPECT_CALL(*stream_filter, onLocalReply(_))
      .WillOnce(
          [&](const StreamFilterBase::LocalReplyData& local_reply_data) -> Http::LocalErrorStatus {
            EXPECT_THAT(local_reply_data.grpc_status_, testing::Optional(Grpc::Status::Internal));
            EXPECT_EQ(local_reply_data.body_, "body");
            return LocalErrorStatus::ContinueAndResetStream;
          });
  EXPECT_CALL(*encoder_filter, onLocalReply(_))
      .WillOnce(
          [&](const StreamFilterBase::LocalReplyData& local_reply_data) -> Http::LocalErrorStatus {
            EXPECT_THAT(local_reply_data.grpc_status_, testing::Optional(Grpc::Status::Internal));
            EXPECT_EQ(local_reply_data.body_, "body");
            return Http::LocalErrorStatus::Continue;
          });
  EXPECT_CALL(filter_manager_callbacks_, resetStream(_, _));
  decoder_filter->callbacks_->sendLocalReply(Code::InternalServerError, "body", nullptr,
                                             Grpc::Status::Internal, "details");

  // The reason for the response (in this case the reset) will still be tracked
  // but as no response is sent the response code will remain absent.

  ASSERT_TRUE(filter_manager_->streamInfo().responseCodeDetails().has_value());
  EXPECT_EQ(filter_manager_->streamInfo().responseCodeDetails().value(), "details");
  EXPECT_FALSE(filter_manager_->streamInfo().responseCode().has_value());

  validateFilterStateData("configName1");

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, OnLocalReplyWithDetailsAliasingStreamInfoDetails) {
  initialize();

  std::shared_ptr<MockStreamDecoderFilter> decoder_filter(new NiceMock<MockStreamDecoderFilter>());

  RequestHeaderMapPtr headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};

  ON_CALL(filter_manager_callbacks_, requestHeaders()).WillByDefault(Return(makeOptRef(*headers)));

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        createDecoderFilterFactoryCb(decoder_filter)(callbacks);
        return true;
      });

  filter_manager_->createDownstreamFilterChain();
  filter_manager_->requestHeadersInitialized();
  filter_manager_->decodeHeaders(*headers, true);

  // Longer than small-string optimization so the stored details live in a heap buffer.
  const std::string long_details(128, 'd');
  filter_manager_->streamInfo().setResponseCodeDetails(long_details);
  const absl::string_view aliased_details =
      filter_manager_->streamInfo().responseCodeDetails().value();

  EXPECT_CALL(*decoder_filter, onLocalReply(_))
      .WillOnce(
          [&](const StreamFilterBase::LocalReplyData& local_reply_data) -> Http::LocalErrorStatus {
            EXPECT_EQ(local_reply_data.details_, long_details);
            return LocalErrorStatus::ContinueAndResetStream;
          });
  EXPECT_CALL(filter_manager_callbacks_, resetStream(_, _));
  decoder_filter->callbacks_->sendLocalReply(Code::InternalServerError, "body", nullptr,
                                             std::nullopt, aliased_details);

  ASSERT_TRUE(filter_manager_->streamInfo().responseCodeDetails().has_value());
  EXPECT_EQ(filter_manager_->streamInfo().responseCodeDetails().value(), long_details);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, MultipleOnLocalReply) {
  initialize();

  std::shared_ptr<MockStreamDecoderFilter> decoder_filter(new NiceMock<MockStreamDecoderFilter>());
  std::shared_ptr<MockStreamEncoderFilter> encoder_filter(new NiceMock<MockStreamEncoderFilter>());
  std::shared_ptr<MockStreamFilter> stream_filter(new NiceMock<MockStreamFilter>());

  RequestHeaderMapPtr headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};

  ON_CALL(filter_manager_callbacks_, requestHeaders()).WillByDefault(Return(makeOptRef(*headers)));

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto decoder_factory = createDecoderFilterFactoryCb(decoder_filter);
        callbacks.setFilterConfigName("configName1");
        decoder_factory(callbacks);
        auto stream_factory = createStreamFilterFactoryCb(stream_filter);
        callbacks.setFilterConfigName("configName2");
        stream_factory(callbacks);
        auto encoder_factory = createEncoderFilterFactoryCb(encoder_filter);
        callbacks.setFilterConfigName("configName3");
        encoder_factory(callbacks);
        return true;
      });

  filter_manager_->createDownstreamFilterChain();
  filter_manager_->requestHeadersInitialized();
  filter_manager_->decodeHeaders(*headers, true);

  {
    // Set up expectations to be triggered by sendLocalReply at the bottom of
    // this block.
    InSequence s;

    // Make sure all 3 filters get onLocalReply
    EXPECT_CALL(*decoder_filter, onLocalReply(_));
    EXPECT_CALL(*stream_filter, onLocalReply(_));
    EXPECT_CALL(*encoder_filter, onLocalReply(_));

    // Now response encoding begins. Assume a filter co-opts the original reply
    // with a new local reply.
    EXPECT_CALL(*encoder_filter, encodeHeaders(_, _))
        .WillOnce([&](ResponseHeaderMap&, bool) -> FilterHeadersStatus {
          decoder_filter->callbacks_->sendLocalReply(Code::InternalServerError, "body2", nullptr,
                                                     std::nullopt, "details2");
          return FilterHeadersStatus::StopIteration;
        });

    // All 3 filters should get the second onLocalReply.
    EXPECT_CALL(*decoder_filter, onLocalReply(_));
    EXPECT_CALL(*stream_filter, onLocalReply(_));
    EXPECT_CALL(*encoder_filter, onLocalReply(_));
    // trackedObjectStackIsEmpty() is never called since sendLocalReply will abort encoder filter
    // iteration.
    EXPECT_CALL(dispatcher_, trackedObjectStackIsEmpty()).Times(0);

    decoder_filter->callbacks_->sendLocalReply(Code::InternalServerError, "body", nullptr,
                                               std::nullopt, "details");
  }

  // The final details should be details2.
  ASSERT_TRUE(filter_manager_->streamInfo().responseCodeDetails().has_value());
  EXPECT_EQ(filter_manager_->streamInfo().responseCodeDetails().value(), "details2");
  EXPECT_FALSE(filter_manager_->streamInfo().responseCode().has_value());

  validateFilterStateData("configName1");

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, ResetIdleTimer) {
  initialize();

  std::shared_ptr<MockStreamDecoderFilter> decoder_filter(new NiceMock<MockStreamDecoderFilter>());

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto decoder_factory = createDecoderFilterFactoryCb(decoder_filter);
        callbacks.setFilterConfigName("");
        decoder_factory(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  EXPECT_CALL(filter_manager_callbacks_, resetIdleTimer());
  decoder_filter->callbacks_->resetIdleTimer();

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, SetAndGetUpstreamOverrideHost) {
  initialize();

  std::shared_ptr<MockStreamDecoderFilter> decoder_filter(new NiceMock<MockStreamDecoderFilter>());

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto decoder_factory = createDecoderFilterFactoryCb(decoder_filter);
        callbacks.setFilterConfigName("");
        decoder_factory(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  decoder_filter->callbacks_->setUpstreamOverrideHost(
      Upstream::LoadBalancerContext::OverrideHost{"1.2.3.4", true});

  OptRef<const Upstream::LoadBalancerContext::OverrideHost> override_host =
      decoder_filter->callbacks_->upstreamOverrideHost();
  EXPECT_TRUE(override_host.has_value());
  EXPECT_EQ(override_host->host, "1.2.3.4");
  EXPECT_TRUE(override_host->strict);

  filter_manager_->destroyFilters();
};

// Builds the factory list that the HTTP connection manager builds from its filter config, with
// one static provider per factory.
FilterChainUtility::FilterFactoriesList
makeFilterFactories(std::vector<std::pair<std::string, FilterFactoryCb>> factories,
                    bool disabled = false) {
  FilterChainUtility::FilterFactoriesList filter_factories;
  for (auto& [name, factory] : factories) {
    filter_factories.push_back(
        {std::make_unique<Filter::StaticFilterConfigProviderImpl<Filter::HttpFilterFactoryCb>>(
             std::move(factory), name),
         disabled});
  }
  return filter_factories;
}

RequestHeaderMapPtr makeRequestHeaders() {
  return RequestHeaderMapPtr{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
}

TEST_F(FilterManagerTest, CreateFilterChainReservesFactoryCount) {
  initialize();

  auto decoder_filter_0 = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
  auto encoder_filter_1 = std::make_shared<NiceMock<MockStreamEncoderFilter>>();
  auto stream_filter_2 = std::make_shared<NiceMock<MockStreamFilter>>();
  auto stream_filter_3 = std::make_shared<NiceMock<MockStreamFilter>>();
  auto decoder_filter_4 = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
  const auto filter_factories = makeFilterFactories({
      {"decoder_filter_0", createDecoderFilterFactoryCb(decoder_filter_0)},
      {"encoder_filter_1", createEncoderFilterFactoryCb(encoder_filter_1)},
      {"stream_filter_2", createStreamFilterFactoryCb(stream_filter_2)},
      {"stream_filter_3", createStreamFilterFactoryCb(stream_filter_3)},
      {"decoder_filter_4", createDecoderFilterFactoryCb(decoder_filter_4)},
  });
  createChainFromFactories(filter_factories);

  // Five factories add five filters, four of them decoders and three encoders. Each vector takes
  // five slots on its first filter, where growing one filter at a time would leave capacities of
  // 8, 4 and 4.
  expectFilterVectors({5, 4, 3}, {5, 5, 5});

  auto request_headers = makeRequestHeaders();
  {
    InSequence s;
    EXPECT_CALL(*decoder_filter_0, decodeHeaders(_, true))
        .WillOnce(Return(FilterHeadersStatus::Continue));
    EXPECT_CALL(*stream_filter_2, decodeHeaders(_, true))
        .WillOnce(Return(FilterHeadersStatus::Continue));
    EXPECT_CALL(*stream_filter_3, decodeHeaders(_, true))
        .WillOnce(Return(FilterHeadersStatus::Continue));
    EXPECT_CALL(*decoder_filter_4, decodeHeaders(_, true))
        .WillOnce(Return(FilterHeadersStatus::StopIteration));
  }
  filter_manager_->decodeHeaders(*request_headers, true);

  {
    InSequence s;
    EXPECT_CALL(*stream_filter_3, encodeHeaders(_, true))
        .WillOnce(Return(FilterHeadersStatus::Continue));
    EXPECT_CALL(*stream_filter_2, encodeHeaders(_, true))
        .WillOnce(Return(FilterHeadersStatus::Continue));
    EXPECT_CALL(*encoder_filter_1, encodeHeaders(_, true))
        .WillOnce(Return(FilterHeadersStatus::Continue));
    EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, true));
  }
  decoder_filter_4->callbacks_->encodeHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
      true, "details");

  filter_manager_->destroyFilters();
  // The providers own the filter config names the filter wrappers view.
  filter_manager_.reset();
}

// An encoder filter that comes first reserves filters_ and the encoder vector, and the stream
// filter after it reserves the decoder vector.
TEST_F(FilterManagerTest, CreateFilterChainEncoderFirstReservesFactoryCount) {
  initialize();

  auto encoder_filter = std::make_shared<NiceMock<MockStreamEncoderFilter>>();
  auto stream_filter = std::make_shared<NiceMock<MockStreamFilter>>();
  auto decoder_filter = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
  const auto filter_factories = makeFilterFactories({
      {"encoder_filter", createEncoderFilterFactoryCb(encoder_filter)},
      {"stream_filter", createStreamFilterFactoryCb(stream_filter)},
      {"decoder_filter", createDecoderFilterFactoryCb(decoder_filter)},
  });
  createChainFromFactories(filter_factories);

  // Growing one filter at a time would leave capacities of 4, 2 and 2.
  expectFilterVectors({3, 2, 2}, {3, 3, 3});

  filter_manager_->destroyFilters();
  // The providers own the filter config names the filter wrappers view.
  filter_manager_.reset();
}

// The factory count is a hint, so a chain whose factories each add two filters outgrows it and
// still runs every filter in configured order.
TEST_F(FilterManagerTest, CreateFilterChainWithTwoFiltersPerFactory) {
  initialize();

  std::vector<std::shared_ptr<NiceMock<MockStreamFilter>>> stream_filters;
  for (int i = 0; i < 6; ++i) {
    stream_filters.push_back(std::make_shared<NiceMock<MockStreamFilter>>());
  }
  auto add_two_filters = [&stream_filters](size_t first) -> FilterFactoryCb {
    return [&stream_filters, first](FilterChainFactoryCallbacks& callbacks) {
      callbacks.addStreamFilter(stream_filters[first]);
      callbacks.addStreamFilter(stream_filters[first + 1]);
    };
  };
  const auto filter_factories = makeFilterFactories({
      {"filters_0_1", add_two_filters(0)},
      {"filters_2_3", add_two_filters(2)},
      {"filters_4_5", add_two_filters(4)},
  });
  createChainFromFactories(filter_factories);

  // Each vector takes the three hinted slots on its first filter and doubles them on the fourth.
  expectFilterVectors({6, 6, 6}, {6, 6, 6});

  auto request_headers = makeRequestHeaders();
  {
    InSequence s;
    for (size_t i = 0; i < 5; ++i) {
      EXPECT_CALL(*stream_filters[i], decodeHeaders(_, true))
          .WillOnce(Return(FilterHeadersStatus::Continue));
    }
    EXPECT_CALL(*stream_filters[5], decodeHeaders(_, true))
        .WillOnce(Return(FilterHeadersStatus::StopIteration));
  }
  filter_manager_->decodeHeaders(*request_headers, true);

  {
    InSequence s;
    for (size_t i = 6; i > 0; --i) {
      EXPECT_CALL(*stream_filters[i - 1], encodeHeaders(_, true))
          .WillOnce(Return(FilterHeadersStatus::Continue));
    }
    EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, true));
  }
  stream_filters[5]->decoder_callbacks_->encodeHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
      true, "details");

  filter_manager_->destroyFilters();
  // The providers own the filter config names the filter wrappers view.
  filter_manager_.reset();
}

// A router-only chain adds one decoder filter, so the encoder vector stays unallocated.
TEST_F(FilterManagerTest, CreateFilterChainRouterOnlyLeavesEncoderVectorUnallocated) {
  initialize();

  auto router_filter = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
  const auto filter_factories =
      makeFilterFactories({{"router", createDecoderFilterFactoryCb(router_filter)}});
  createChainFromFactories(filter_factories);

  expectFilterVectors({1, 1, 0}, {1, 1, 0});

  auto request_headers = makeRequestHeaders();
  EXPECT_CALL(*router_filter, decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  filter_manager_->decodeHeaders(*request_headers, true);

  filter_manager_->destroyFilters();
  // The providers own the filter config names the filter wrappers view.
  filter_manager_.reset();
}

// A dynamic filter config provider before its first config arrives, which the helper replaces with
// a filter that answers every request with a local reply.
class MissingConfigProvider : public Filter::FilterConfigProvider<Filter::HttpFilterFactoryCb> {
public:
  const std::string& name() override { return name_; }
  OptRef<Filter::HttpFilterFactoryCb> config() override { return {}; }

private:
  const std::string name_{"missing_config"};
};

// The hint counts only the factories enabled by default, a missing config included, so a factory
// disabled by default adds no slot.
TEST_F(FilterManagerTest, CreateFilterChainHintSkipsDefaultDisabledFactories) {
  initialize();

  std::vector<std::shared_ptr<NiceMock<MockStreamFilter>>> stream_filters;
  FilterChainUtility::FilterFactoriesList filter_factories;
  for (size_t i = 0; i < 36; ++i) {
    // Factories 0, 11, 22 and 33 are enabled, and the other 32 are disabled by default.
    const bool enabled = i % 11 == 0;
    stream_filters.push_back(std::make_shared<NiceMock<MockStreamFilter>>());
    auto factory = makeFilterFactories(
        {{"filter_" + std::to_string(i), createStreamFilterFactoryCb(stream_filters.back())}},
        /*disabled=*/!enabled);
    filter_factories.push_back(std::move(factory.front()));
  }
  filter_factories.push_back({std::make_unique<MissingConfigProvider>(), false});
  createChainFromFactories(filter_factories);

  // The 32 factories disabled by default add no slot, so four stream filters and the decoder
  // filter for the missing config take five, where counting them would take 37. Leaving the missing
  // config out of the count would grow filters_ and the decoder vector from 4 to 8.
  expectFilterVectors({5, 5, 4}, {5, 5, 5});

  filter_manager_->destroyFilters();
  // The providers own the filter config names the filter wrappers view.
  filter_manager_.reset();
}

// A route that enables factories disabled by default can add more filters than the hint, and a
// vector that takes more filters than the hint grows from it. A route that disables a factory
// enabled by default leaves its slot unused.
TEST_F(FilterManagerTest, CreateFilterChainRouteOverridesGrowFromHint) {
  initialize();

  auto route = std::make_shared<NiceMock<Router::MockRoute>>();
  ON_CALL(*route, filterDisabled(_)).WillByDefault(Return(std::nullopt));
  ON_CALL(*route, filterDisabled(testing::Eq("disabled_by_route")))
      .WillByDefault(Return(std::make_optional(true)));
  ON_CALL(*route, filterDisabled(testing::Eq("enabled_by_route_0")))
      .WillByDefault(Return(std::make_optional(false)));
  ON_CALL(*route, filterDisabled(testing::Eq("enabled_by_route_1")))
      .WillByDefault(Return(std::make_optional(false)));
  filter_manager_->streamInfo().route_ = route;

  std::vector<std::shared_ptr<NiceMock<MockStreamFilter>>> stream_filters;
  for (int i = 0; i < 5; ++i) {
    stream_filters.push_back(std::make_shared<NiceMock<MockStreamFilter>>());
  }
  auto filter_factories = makeFilterFactories({
      {"enabled_0", createStreamFilterFactoryCb(stream_filters[0])},
      {"enabled_1", createStreamFilterFactoryCb(stream_filters[1])},
      {"disabled_by_route", createStreamFilterFactoryCb(stream_filters[2])},
  });
  auto disabled_by_default = makeFilterFactories(
      {
          {"enabled_by_route_0", createStreamFilterFactoryCb(stream_filters[3])},
          {"enabled_by_route_1", createStreamFilterFactoryCb(stream_filters[4])},
      },
      /*disabled=*/true);
  for (auto& filter_factory : disabled_by_default) {
    filter_factories.push_back(std::move(filter_factory));
  }
  createChainFromFactories(filter_factories);

  // Three factories enabled by default give a hint of 3, and the route runs four, so each vector
  // takes three slots on its first filter and doubles them on the fourth, where growing one filter
  // at a time would take 4.
  expectFilterVectors({4, 4, 4}, {6, 6, 6});

  filter_manager_->destroyFilters();
  // The providers own the filter config names the filter wrappers view.
  filter_manager_.reset();
}

// A factory enabled by default may add no filter, so the hint is 1 while no vector takes a filter.
// Each vector reserves only when it takes its first filter, so none is allocated.
TEST_F(FilterManagerTest, CreateFilterChainFactoryAddingNoFilterAllocatesNoVector) {
  initialize();

  const auto filter_factories =
      makeFilterFactories({{"adds_no_filter", [](FilterChainFactoryCallbacks&) {}}});
  createChainFromFactories(filter_factories);

  expectFilterVectors({0, 0, 0}, {0, 0, 0});

  filter_manager_->destroyFilters();
  filter_manager_.reset();
}

TEST_F(FilterManagerTest, CreateFilterChainWithNoFactories) {
  initialize();

  const FilterChainUtility::FilterFactoriesList filter_factories;
  createChainFromFactories(filter_factories);

  expectFilterVectors({0, 0, 0}, {0, 0, 0});

  // A header-only request walks the empty chain to its end.
  auto request_headers = makeRequestHeaders();
  EXPECT_CALL(filter_manager_callbacks_, disarmRequestTimeout());
  filter_manager_->decodeHeaders(*request_headers, true);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, GetRouteLevelFilterConfig) {
  initialize();

  std::shared_ptr<MockStreamDecoderFilter> decoder_filter(new NiceMock<MockStreamDecoderFilter>());

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto decoder_factory = createDecoderFilterFactoryCb(decoder_filter);
        callbacks.setFilterConfigName("custom-name");
        decoder_factory(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  std::shared_ptr<Router::MockRoute> route(new NiceMock<Router::MockRoute>());
  auto route_config = std::make_shared<Router::RouteSpecificFilterConfig>();

  NiceMock<MockDownstreamStreamFilterCallbacks> downstream_callbacks;
  ON_CALL(filter_manager_callbacks_, downstreamCallbacks)
      .WillByDefault(Return(OptRef<DownstreamStreamFilterCallbacks>{downstream_callbacks}));
  ON_CALL(downstream_callbacks, route(_))
      .WillByDefault(Return(makeOptRefFromPtr<const Router::Route>(route.get())));

  // Get a valid config by the custom filter name.
  EXPECT_CALL(*route, mostSpecificPerFilterConfig(testing::Eq("custom-name")))
      .WillOnce(Return(route_config.get()));
  EXPECT_EQ(route_config.get(), decoder_filter->callbacks_->mostSpecificPerFilterConfig());

  // Get nothing by the custom filter name.
  EXPECT_CALL(*route, mostSpecificPerFilterConfig(testing::Eq("custom-name")))
      .WillOnce(Return(nullptr));
  EXPECT_EQ(nullptr, decoder_filter->callbacks_->mostSpecificPerFilterConfig());

  // Get a valid config by the custom filter name.
  EXPECT_CALL(*route, perFilterConfigs(testing::Eq("custom-name")))
      .WillOnce([&](absl::string_view) -> Router::RouteSpecificFilterConfigs {
        return {route_config.get()};
      });
  auto route_config_result = decoder_filter->callbacks_->perFilterConfigs();
  EXPECT_EQ(route_config.get(), route_config_result[0]);

  // Get nothing by the custom filter name.
  EXPECT_CALL(*route, perFilterConfigs(testing::Eq("custom-name")))
      .WillOnce([](absl::string_view) -> Router::RouteSpecificFilterConfigs { return {}; });
  route_config_result = decoder_filter->callbacks_->perFilterConfigs();
  EXPECT_TRUE(route_config_result.empty());

  filter_manager_->destroyFilters();
};

TEST_F(FilterManagerTest, GetRouteLevelFilterConfigForNullRoute) {
  initialize();

  std::shared_ptr<MockStreamDecoderFilter> decoder_filter(new NiceMock<MockStreamDecoderFilter>());

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto decoder_factory = createDecoderFilterFactoryCb(decoder_filter);
        callbacks.setFilterConfigName("custom-name");
        decoder_factory(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  std::shared_ptr<Router::MockRoute> route(new NiceMock<Router::MockRoute>());
  auto route_config = std::make_shared<Router::RouteSpecificFilterConfig>();

  // Do nothing for no route.
  NiceMock<MockDownstreamStreamFilterCallbacks> downstream_callbacks;
  ON_CALL(filter_manager_callbacks_, downstreamCallbacks)
      .WillByDefault(Return(OptRef<DownstreamStreamFilterCallbacks>{downstream_callbacks}));
  EXPECT_CALL(downstream_callbacks, route(_)).WillOnce(Return(OptRef<const Router::Route>{}));
  decoder_filter->callbacks_->mostSpecificPerFilterConfig();

  EXPECT_CALL(downstream_callbacks, route(_)).WillOnce(Return(OptRef<const Router::Route>{}));
  decoder_filter->callbacks_->perFilterConfigs();

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, MetadataContinueAll) {
  initialize();

  std::shared_ptr<MockStreamFilter> filter_1(new NiceMock<MockStreamFilter>());

  std::shared_ptr<MockStreamFilter> filter_2(new NiceMock<MockStreamFilter>());

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto decoder_factory = createStreamFilterFactoryCb(filter_1);
        callbacks.setFilterConfigName("configName1");
        decoder_factory(callbacks);
        decoder_factory = createStreamFilterFactoryCb(filter_2);
        callbacks.setFilterConfigName("configName2");
        decoder_factory(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  // Decode path:
  EXPECT_CALL(*filter_1, decodeHeaders(_, _)).WillOnce(Return(FilterHeadersStatus::StopIteration));
  RequestHeaderMapPtr basic_headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
  ON_CALL(filter_manager_callbacks_, requestHeaders())
      .WillByDefault(Return(makeOptRef(*basic_headers)));

  filter_manager_->requestHeadersInitialized();
  filter_manager_->decodeHeaders(*basic_headers, false);

  EXPECT_CALL(*filter_1, decodeMetadata(_)).WillOnce(Return(FilterMetadataStatus::ContinueAll));
  MetadataMap map1 = {{"a", "b"}};
  MetadataMap map2 = {{"c", "d"}};
  EXPECT_CALL(*filter_2, decodeHeaders(_, _)).WillOnce([&]() {
    filter_2->decoder_callbacks_->addDecodedMetadata().push_back(
        std::make_unique<MetadataMap>(map2));
    return FilterHeadersStatus::Continue;
  });
  {
    InSequence s;
    // Metadata added by filter_2.decodeHeaders(..) appears second, and goes through all filters.
    EXPECT_CALL(*filter_2, decodeMetadata(testing::Eq(map1)));
    EXPECT_CALL(*filter_1, decodeMetadata(testing::Eq(map2)));
    EXPECT_CALL(*filter_2, decodeMetadata(testing::Eq(map2)));
  }
  filter_manager_->decodeMetadata(map1);

  // Encode Path:
  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  ON_CALL(filter_manager_callbacks_, responseHeaders())
      .WillByDefault(Return(makeOptRef(*response_headers)));

  EXPECT_CALL(*filter_2, encodeHeaders(_, _)).WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*filter_1, encodeHeaders(_, _)).WillOnce([&]() {
    filter_2->encoder_callbacks_->addEncodedMetadata(std::make_unique<MetadataMap>(map2));
    return FilterHeadersStatus::Continue;
  });
  EXPECT_CALL(*filter_2, encodeMetadata(_)).WillOnce(Return(FilterMetadataStatus::ContinueAll));
  {
    InSequence s;
    // Metadata added by filter_1.decodeHeaders(..) appears second.
    EXPECT_CALL(*filter_1, encodeMetadata(testing::Eq(map1)));
    // The encode path for metadata is different (by design or coincidence) than the decode path.
    // On the encode path, calling addEncodedMetadata will only pass through this and later filters,
    // while on the decode path, calling addDecodedMetadata will pass metadata through all filters.
    EXPECT_CALL(*filter_2, encodeMetadata(testing::Eq(map2))).Times(0);
    EXPECT_CALL(*filter_1, encodeMetadata(testing::Eq(map2)));
  }

  filter_2->decoder_callbacks_->encodeHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(*response_headers), false, "none");
  filter_2->decoder_callbacks_->encodeMetadata(std::make_unique<MetadataMap>(map1));

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, DecodeMetadataSendsLocalReply) {
  initialize();

  std::shared_ptr<MockStreamFilter> filter_1(new NiceMock<MockStreamFilter>());

  std::shared_ptr<MockStreamFilter> filter_2(new NiceMock<MockStreamFilter>());
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createStreamFilterFactoryCb(filter_1);
        callbacks.setFilterConfigName("configName1");
        factory(callbacks);
        factory = createStreamFilterFactoryCb(filter_2);
        callbacks.setFilterConfigName("configName2");
        factory(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  RequestHeaderMapPtr basic_headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
  ON_CALL(filter_manager_callbacks_, requestHeaders())
      .WillByDefault(Return(makeOptRef(*basic_headers)));

  EXPECT_CALL(*filter_1, decodeHeaders(_, _));
  EXPECT_CALL(*filter_2, decodeHeaders(_, _));
  filter_manager_->decodeHeaders(*basic_headers, false);

  EXPECT_CALL(*filter_1, decodeMetadata(_)).WillOnce([&]() {
    filter_1->decoder_callbacks_->sendLocalReply(Code::InternalServerError, "bad_metadata", nullptr,
                                                 std::nullopt, "bad_metadata");
    return FilterMetadataStatus::StopIterationForLocalReply;
  });

  // Metadata does not pass to the next filter due to local reply.
  EXPECT_CALL(*filter_2, decodeMetadata(_)).Times(0);
  // Triggered local reply should pass through encode headers for both filters.
  EXPECT_CALL(*filter_2, encodeHeaders(_, _));
  EXPECT_CALL(*filter_1, encodeHeaders(_, _));
  MetadataMap map = {{"a", "b"}};
  filter_manager_->decodeMetadata(map);

  EXPECT_THAT(*filter_manager_->streamInfo().responseCodeDetails(), "bad_metadata");

  validateFilterStateData("configName1");

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, MetadataContinueAllFollowedByHeadersLocalReply) {
  initialize();

  std::shared_ptr<MockStreamFilter> filter_1(new NiceMock<MockStreamFilter>());

  std::shared_ptr<MockStreamFilter> filter_2(new NiceMock<MockStreamFilter>());

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto decoder_factory = createStreamFilterFactoryCb(filter_1);
        callbacks.setFilterConfigName("configName1");
        decoder_factory(callbacks);
        decoder_factory = createStreamFilterFactoryCb(filter_2);
        callbacks.setFilterConfigName("configName2");
        decoder_factory(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  // Decode path:
  EXPECT_CALL(*filter_1, decodeHeaders(_, _)).WillOnce(Return(FilterHeadersStatus::StopIteration));
  RequestHeaderMapPtr basic_headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
  ON_CALL(filter_manager_callbacks_, requestHeaders())
      .WillByDefault(Return(makeOptRef(*basic_headers)));

  filter_manager_->requestHeadersInitialized();
  filter_manager_->decodeHeaders(*basic_headers, false);

  EXPECT_CALL(*filter_1, decodeMetadata(_)).WillOnce(Return(FilterMetadataStatus::ContinueAll));
  MetadataMap map1 = {{"a", "b"}};
  MetadataMap map2 = {{"c", "d"}};
  EXPECT_CALL(*filter_2, decodeHeaders(_, _)).WillOnce([&]() {
    filter_2->decoder_callbacks_->sendLocalReply(Code::InternalServerError, "bad_headers", nullptr,
                                                 std::nullopt, "bad_headers");
    return FilterHeadersStatus::StopIteration;
  });
  // filter_2 should never decode metadata.
  EXPECT_CALL(*filter_2, decodeMetadata(_)).Times(0);
  filter_manager_->decodeMetadata(map1);
  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, EncodeMetadataSendsLocalReply) {
  initialize();

  std::shared_ptr<MockStreamFilter> filter_1(new NiceMock<MockStreamFilter>());

  std::shared_ptr<MockStreamFilter> filter_2(new NiceMock<MockStreamFilter>());
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createStreamFilterFactoryCb(filter_1);
        callbacks.setFilterConfigName("configName1");
        factory(callbacks);
        factory = createStreamFilterFactoryCb(filter_2);
        callbacks.setFilterConfigName("configName2");
        factory(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  // Encode headers first, as metadata can't get ahead of headers.
  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  ON_CALL(filter_manager_callbacks_, responseHeaders())
      .WillByDefault(Return(makeOptRef(*response_headers)));

  EXPECT_CALL(*filter_2, encodeHeaders(_, _));
  EXPECT_CALL(*filter_1, encodeHeaders(_, _));
  filter_2->decoder_callbacks_->encodeHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(*response_headers), false, "");

  EXPECT_CALL(*filter_2, encodeMetadata(_)).WillOnce([&]() {
    filter_2->encoder_callbacks_->sendLocalReply(Code::InternalServerError, "", nullptr,
                                                 std::nullopt, "bad_metadata");
    return FilterMetadataStatus::StopIterationForLocalReply;
  });
  // Headers have already passed through; we will reset the stream.
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, ""));
  MetadataMap map1 = {{"a", "b"}};
  filter_2->decoder_callbacks_->encodeMetadata(std::make_unique<MetadataMap>(map1));

  validateFilterStateData("configName2");

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, RequestedApplicationProtocols) {
  initialize();

  const auto& protocols =
      filter_manager_->streamInfo().downstreamAddressProvider().requestedApplicationProtocols();
  EXPECT_TRUE(protocols.empty());

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, IdleTimerResets) {
  initialize();

  std::shared_ptr<MockStreamFilter> filter_1(new NiceMock<MockStreamFilter>());
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createStreamFilterFactoryCb(filter_1);
        callbacks.setFilterConfigName("configName1");
        factory(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  RequestHeaderMapPtr basic_headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
  ON_CALL(filter_manager_callbacks_, requestHeaders())
      .WillByDefault(Return(makeOptRef(*basic_headers)));
  filter_manager_->requestHeadersInitialized();

  filter_manager_->decodeHeaders(*basic_headers, false);

  Buffer::OwnedImpl data("absee");
  EXPECT_CALL(filter_manager_callbacks_, resetIdleTimer());
  filter_manager_->decodeData(data, false);

  MetadataMap map = {{"a", "b"}};
  EXPECT_CALL(filter_manager_callbacks_, resetIdleTimer());
  filter_manager_->decodeMetadata(map);

  RequestTrailerMapPtr basic_trailers{new TestRequestTrailerMapImpl{{"x", "y"}}};
  filter_manager_->decodeTrailers(*basic_trailers);

  ResponseHeaderMapPtr response_headers{new TestResponseHeaderMapImpl{{":status", "200"}}};
  ON_CALL(filter_manager_callbacks_, responseHeaders())
      .WillByDefault(Return(makeOptRef(*response_headers)));

  EXPECT_CALL(filter_manager_callbacks_, resetIdleTimer());
  filter_1->decoder_callbacks_->encodeHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(*response_headers), false, "");

  EXPECT_CALL(filter_manager_callbacks_, resetIdleTimer());
  filter_1->decoder_callbacks_->encodeData(data, false);

  EXPECT_CALL(filter_manager_callbacks_, resetIdleTimer());
  filter_1->decoder_callbacks_->encodeMetadata(std::make_unique<MetadataMap>(map));

  ResponseTrailerMapPtr basic_resp_trailers{new TestResponseTrailerMapImpl{{"x", "y"}}};
  EXPECT_CALL(filter_manager_callbacks_, resetIdleTimer());
  filter_1->decoder_callbacks_->encodeTrailers(std::move(basic_resp_trailers));
  filter_manager_->destroyFilters();
}

// Verify that decodeData is not called on filters after the stream has been reset.
TEST_F(FilterManagerTest, DecodeDataNotCalledAfterDownstreamReset) {
  initialize();

  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(filter);
        callbacks.setFilterConfigName("test_filter");
        factory(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  RequestHeaderMapPtr headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "POST"}}};
  ON_CALL(filter_manager_callbacks_, requestHeaders()).WillByDefault(Return(makeOptRef(*headers)));

  EXPECT_CALL(*filter, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  filter_manager_->requestHeadersInitialized();
  filter_manager_->decodeHeaders(*headers, false);

  // Simulate a downstream reset.
  filter_manager_->onDownstreamReset();

  // After reset, decodeData should not be called on the filter.
  EXPECT_CALL(*filter, decodeData(_, _)).Times(0);

  Buffer::OwnedImpl data("test_data");
  filter_manager_->decodeData(data, false);

  filter_manager_->destroyFilters();
}

// Verify that decodeHeaders is not called on filters after the stream has been reset.
TEST_F(FilterManagerTest, DecodeHeadersNotCalledAfterDownstreamReset) {
  initialize();

  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(filter);
        callbacks.setFilterConfigName("test_filter");
        factory(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  // Simulate a downstream reset before headers are processed.
  filter_manager_->onDownstreamReset();

  // After reset, decodeHeaders should not be called on the filter.
  EXPECT_CALL(*filter, decodeHeaders(_, _)).Times(0);

  RequestHeaderMapPtr headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
  ON_CALL(filter_manager_callbacks_, requestHeaders()).WillByDefault(Return(makeOptRef(*headers)));

  filter_manager_->decodeHeaders(*headers, true);

  filter_manager_->destroyFilters();
}

// Verify that decodeTrailers is not called on filters after the stream has been reset.
TEST_F(FilterManagerTest, DecodeTrailersNotCalledAfterDownstreamReset) {
  initialize();

  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(filter);
        callbacks.setFilterConfigName("test_filter");
        factory(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  RequestHeaderMapPtr headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "POST"}}};
  ON_CALL(filter_manager_callbacks_, requestHeaders()).WillByDefault(Return(makeOptRef(*headers)));

  EXPECT_CALL(*filter, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  filter_manager_->requestHeadersInitialized();
  filter_manager_->decodeHeaders(*headers, false);

  // Simulate a downstream reset.
  filter_manager_->onDownstreamReset();

  // After reset, decodeTrailers should not be called on the filter.
  EXPECT_CALL(*filter, decodeTrailers(_)).Times(0);

  RequestTrailerMapPtr trailers{new TestRequestTrailerMapImpl{{"foo", "bar"}}};
  ON_CALL(filter_manager_callbacks_, requestTrailers())
      .WillByDefault(Return(makeOptRef(*trailers)));

  filter_manager_->decodeTrailers(*trailers);

  filter_manager_->destroyFilters();
}

// Verify that decodeMetadata is not called on filters after the stream has been reset.
TEST_F(FilterManagerTest, DecodeMetadataNotCalledAfterDownstreamReset) {
  initialize();

  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(filter);
        callbacks.setFilterConfigName("test_filter");
        factory(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  RequestHeaderMapPtr headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "POST"}}};
  ON_CALL(filter_manager_callbacks_, requestHeaders()).WillByDefault(Return(makeOptRef(*headers)));

  EXPECT_CALL(*filter, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  filter_manager_->requestHeadersInitialized();
  filter_manager_->decodeHeaders(*headers, false);

  // Simulate a downstream reset.
  filter_manager_->onDownstreamReset();

  // After reset, decodeMetadata should not be called on the filter.
  EXPECT_CALL(*filter, decodeMetadata(_)).Times(0);

  MetadataMap metadata_map{{"key", "value"}};
  filter_manager_->decodeMetadata(metadata_map);

  filter_manager_->destroyFilters();
}

// Verify that multiple decode operations are all blocked after downstream reset.
TEST_F(FilterManagerTest, AllDecodeOperationsBlockedAfterDownstreamReset) {
  initialize();

  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(filter);
        callbacks.setFilterConfigName("test_filter");
        factory(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  RequestHeaderMapPtr headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "POST"}}};
  ON_CALL(filter_manager_callbacks_, requestHeaders()).WillByDefault(Return(makeOptRef(*headers)));

  EXPECT_CALL(*filter, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  filter_manager_->requestHeadersInitialized();
  filter_manager_->decodeHeaders(*headers, false);

  // Simulate a downstream reset.
  filter_manager_->onDownstreamReset();

  // After reset, none of the decode operations should call the filter.
  EXPECT_CALL(*filter, decodeData(_, _)).Times(0);
  EXPECT_CALL(*filter, decodeTrailers(_)).Times(0);
  EXPECT_CALL(*filter, decodeMetadata(_)).Times(0);

  // Try all decode operations. None of them should reach the filter.
  Buffer::OwnedImpl data("test_data");
  filter_manager_->decodeData(data, false);

  MetadataMap metadata_map{{"key", "value"}};
  filter_manager_->decodeMetadata(metadata_map);

  RequestTrailerMapPtr trailers{new TestRequestTrailerMapImpl{{"foo", "bar"}}};
  ON_CALL(filter_manager_callbacks_, requestTrailers())
      .WillByDefault(Return(makeOptRef(*trailers)));
  filter_manager_->decodeTrailers(*trailers);

  filter_manager_->destroyFilters();
}

// Reproduces the request-body frame loss reported in
// https://github.com/Kuadrant/wasm-shim/issues/388 (and Envoy #46841): a filter
// that returns StopIteration on headers (e.g. a wasm filter with
// allow_on_headers_stop_iteration, mapped to IterationState::StopSingleIteration)
// buffers a body chunk, continues asynchronously, and then on the next chunk
// drains the frame into the filter-manager buffer via addDecodedData() while
// returning Continue. Because the filter's IterationState is already Continue at
// that point, commonHandleAfterDataCallback() forwards the now-empty frame
// instead of the just-buffered data, so a downstream FULL_DUPLEX_STREAMED
// ext_proc filter never receives that chunk. Exactly one mid-stream frame is
// lost while the message count is unchanged.
//
// The `forward_data` parameter toggles the
// `filter_manager_forward_added_data_on_continue` runtime guard: when disabled
// this documents the pre-fix data loss; when enabled it verifies the fix.
void FilterManagerTest::runAddDecodedDataOnContinueTest(bool forward_data) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.filter_manager_forward_added_data_on_continue",
        forward_data ? "true" : "false"}});

  initialize();

  // filter_1 mimics the wasm filter (stops on headers, buffers, continues after
  // an async callout); filter_2 mimics a FULL_DUPLEX_STREAMED ext_proc filter
  // that streams (does not re-buffer) every request body byte it receives.
  std::shared_ptr<MockStreamDecoderFilter> filter_1(new NiceMock<MockStreamDecoderFilter>());
  std::shared_ptr<MockStreamDecoderFilter> filter_2(new NiceMock<MockStreamDecoderFilter>());

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        auto factory = createDecoderFilterFactoryCb(filter_1);
        callbacks.setFilterConfigName("filter_1");
        factory(callbacks);
        factory = createDecoderFilterFactoryCb(filter_2);
        callbacks.setFilterConfigName("filter_2");
        factory(callbacks);
        return true;
      });

  RequestHeaderMapPtr headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "POST"}}};
  ON_CALL(filter_manager_callbacks_, requestHeaders()).WillByDefault(Return(makeOptRef(*headers)));

  filter_manager_->createDownstreamFilterChain();
  filter_manager_->requestHeadersInitialized();

  // filter_2 accumulates and drains (streams) every request body byte it sees.
  std::string filter_2_received;
  ON_CALL(*filter_2, decodeData(_, _))
      .WillByDefault([&](Buffer::Instance& data, bool) -> FilterDataStatus {
        filter_2_received += data.toString();
        data.drain(data.length());
        return FilterDataStatus::StopIterationNoBuffer;
      });

  // filter_1 stops iteration on headers to await an async callout; filter_2 must
  // not see the headers yet.
  EXPECT_CALL(*filter_1, decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  filter_manager_->decodeHeaders(*headers, false);

  // Chunk A arrives while filter_1 is paused: buffer it in the filter manager.
  EXPECT_CALL(*filter_1, decodeData(_, false))
      .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
  Buffer::OwnedImpl chunk_a("AAAA");
  filter_manager_->decodeData(chunk_a, false);

  // The async callout completes: filter_1 continues, which delivers the buffered
  // chunk A (and the headers) down to filter_2.
  EXPECT_CALL(*filter_2, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  filter_1->callbacks_->continueDecoding();
  EXPECT_EQ("AAAA", filter_2_received);

  // Chunk B arrives right after the continue. filter_1, still in its buffering
  // mode, moves the frame into the filter-manager buffer via addDecodedData()
  // and then returns Continue. This frame must still reach filter_2.
  EXPECT_CALL(*filter_1, decodeData(_, false))
      .WillOnce([&](Buffer::Instance& data, bool) -> FilterDataStatus {
        filter_1->callbacks_->addDecodedData(data, false);
        return FilterDataStatus::Continue;
      });
  Buffer::OwnedImpl chunk_b("BBBB");
  filter_manager_->decodeData(chunk_b, false);

  // Chunk C (end of stream): filter_1 passes it straight through.
  EXPECT_CALL(*filter_1, decodeData(_, true)).WillOnce(Return(FilterDataStatus::Continue));
  Buffer::OwnedImpl chunk_c("CCCC");
  filter_manager_->decodeData(chunk_c, true);

  // With the fix (guard enabled) all three frames reach filter_2. Without it,
  // chunk B is dropped and filter_2 only sees "AAAACCCC".
  if (forward_data) {
    EXPECT_EQ("AAAABBBBCCCC", filter_2_received);
  } else {
    EXPECT_EQ("AAAACCCC", filter_2_received);
  }

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, DecodeDataFrameLostAfterContinueWithoutGuard) {
  runAddDecodedDataOnContinueTest(/*forward_data=*/false);
}

TEST_F(FilterManagerTest, DecodeDataFrameNotLostAfterContinueWithAddDecodedData) {
  runAddDecodedDataOnContinueTest(/*forward_data=*/true);
}

class FilterManagerPerFilterBufferTest : public FilterManagerTest {
public:
  using Chunks = std::vector<std::pair<std::string, bool>>;

  struct FilterRecord {
    std::function<FilterHeadersStatus(bool)> decode_headers = [](bool) {
      return FilterHeadersStatus::Continue;
    };
    std::function<FilterDataStatus(Buffer::Instance&, bool)> decode_data =
        [](Buffer::Instance&, bool) { return FilterDataStatus::Continue; };
    std::function<FilterTrailersStatus()> decode_trailers = [] {
      return FilterTrailersStatus::Continue;
    };
    std::function<FilterHeadersStatus(bool)> encode_headers = [](bool) {
      return FilterHeadersStatus::Continue;
    };
    std::function<FilterDataStatus(Buffer::Instance&, bool)> encode_data =
        [](Buffer::Instance&, bool) { return FilterDataStatus::Continue; };
    std::function<FilterTrailersStatus()> encode_trailers = [] {
      return FilterTrailersStatus::Continue;
    };
    std::vector<bool> decoded_headers;
    Chunks decoded_data;
    int decoded_trailers{};
    std::vector<bool> encoded_headers;
    Chunks encoded_data;
    int encoded_trailers{};
  };

  void initializeChain(bool per_filter_buffer) {
    scoped_runtime_.mergeValues({{"envoy.reloadable_features.filter_manager_per_filter_buffer",
                                  per_filter_buffer ? "true" : "false"}});
    initialize();

    // The last filter consumes the request body, as the router does.
    records_[2].decode_data = [](Buffer::Instance& data, bool) {
      data.drain(data.length());
      return FilterDataStatus::Continue;
    };
    for (size_t i = 0; i < filters_.size(); i++) {
      filters_[i] = std::make_shared<NiceMock<MockStreamFilter>>();
      FilterRecord& record = records_[i];
      ON_CALL(*filters_[i], decodeHeaders(_, _))
          .WillByDefault(Invoke([&record](RequestHeaderMap&, bool end_stream) {
            record.decoded_headers.push_back(end_stream);
            return record.decode_headers(end_stream);
          }));
      ON_CALL(*filters_[i], decodeData(_, _))
          .WillByDefault(Invoke([&record](Buffer::Instance& data, bool end_stream) {
            record.decoded_data.emplace_back(data.toString(), end_stream);
            return record.decode_data(data, end_stream);
          }));
      ON_CALL(*filters_[i], decodeTrailers(_)).WillByDefault(Invoke([&record](RequestTrailerMap&) {
        record.decoded_trailers++;
        return record.decode_trailers();
      }));
      ON_CALL(*filters_[i], encodeHeaders(_, _))
          .WillByDefault(Invoke([&record](ResponseHeaderMap&, bool end_stream) {
            record.encoded_headers.push_back(end_stream);
            return record.encode_headers(end_stream);
          }));
      ON_CALL(*filters_[i], encodeData(_, _))
          .WillByDefault(Invoke([&record](Buffer::Instance& data, bool end_stream) {
            record.encoded_data.emplace_back(data.toString(), end_stream);
            return record.encode_data(data, end_stream);
          }));
      ON_CALL(*filters_[i], encodeTrailers(_)).WillByDefault(Invoke([&record](ResponseTrailerMap&) {
        record.encoded_trailers++;
        return record.encode_trailers();
      }));
    }

    EXPECT_CALL(filter_factory_, createFilterChain(_))
        .WillRepeatedly(Invoke([this](FilterChainFactoryCallbacks& callbacks) -> bool {
          // The filter manager keeps a view of the name, so it must outlive the stream.
          constexpr std::array<absl::string_view, 3> names{"filter0", "filter1", "filter2"};
          for (size_t i = 0; i < filters_.size(); i++) {
            callbacks.setFilterConfigName(names[i]);
            createStreamFilterFactoryCb(filters_[i])(callbacks);
          }
          return true;
        }));

    ON_CALL(filter_manager_callbacks_, requestHeaders())
        .WillByDefault(Return(makeOptRef(*request_headers_)));
    ON_CALL(filter_manager_callbacks_, requestTrailers())
        .WillByDefault(Invoke([this]() -> RequestTrailerMapOptRef {
          return makeOptRefFromPtr(request_trailers_.get());
        }));
    ON_CALL(filter_manager_callbacks_, setRequestTrailers(_))
        .WillByDefault(Invoke(
            [this](RequestTrailerMapPtr&& trailers) { request_trailers_ = std::move(trailers); }));
    ON_CALL(filter_manager_callbacks_, encodeHeaders(_, _))
        .WillByDefault(Invoke(
            [this](ResponseHeaderMap&, bool end_stream) { sent_headers_.push_back(end_stream); }));
    ON_CALL(filter_manager_callbacks_, encodeData(_, _))
        .WillByDefault(Invoke([this](Buffer::Instance& data, bool end_stream) {
          sent_data_.emplace_back(data.toString(), end_stream);
          data.drain(data.length());
        }));
    ON_CALL(filter_manager_callbacks_, encodeTrailers(_))
        .WillByDefault(Invoke([this](ResponseTrailerMap&) { sent_trailers_++; }));

    filter_manager_->createDownstreamFilterChain();
    filter_manager_->requestHeadersInitialized();
  }

  void decodeData(absl::string_view body, bool end_stream) {
    Buffer::OwnedImpl data(body);
    filter_manager_->decodeData(data, end_stream);
  }

  void decodeTrailers() {
    request_trailers_ = std::make_unique<TestRequestTrailerMapImpl>(
        TestRequestTrailerMapImpl{{"trailer", "value"}});
    filter_manager_->decodeTrailers(*request_trailers_);
  }

  // The response is originated by the last decoder filter, i.e. the first encoder filter.
  void encodeHeaders(bool end_stream) {
    filters_[2]->decoder_callbacks_->encodeHeaders(
        std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
        end_stream, "details");
  }

  void encodeData(absl::string_view body, bool end_stream) {
    Buffer::OwnedImpl data(body);
    filters_[2]->decoder_callbacks_->encodeData(data, end_stream);
  }

  void encodeTrailers() {
    filters_[2]->decoder_callbacks_->encodeTrailers(std::make_unique<TestResponseTrailerMapImpl>(
        TestResponseTrailerMapImpl{{"trailer", "value"}}));
  }

  static std::string concat(const Chunks& chunks) {
    std::string result;
    for (const auto& chunk : chunks) {
      result += chunk.first;
    }
    return result;
  }

  // Request body "aaa" is buffered at filter 1 and the final "bbb" at filter 0.
  void bufferRequestBodyAtTwoFilters(FilterDataStatus buffer_status) {
    records_[0].decode_data = [buffer_status](Buffer::Instance&, bool end_stream) {
      return end_stream ? buffer_status : FilterDataStatus::Continue;
    };
    records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
    records_[1].decode_data = [buffer_status](Buffer::Instance&, bool end_stream) {
      return end_stream ? FilterDataStatus::Continue : buffer_status;
    };

    filter_manager_->decodeHeaders(*request_headers_, false);
    decodeData("aaa", false);
    decodeData("bbb", true);
  }

  // Response body "aaa" is buffered at filter 1 and the final "bbb" at filter 2, which is the
  // first encoder filter.
  void bufferResponseBodyAtTwoFilters() {
    filter_manager_->decodeHeaders(*request_headers_, true);
    records_[2].encode_data = [](Buffer::Instance&, bool end_stream) {
      return end_stream ? FilterDataStatus::StopIterationAndBuffer : FilterDataStatus::Continue;
    };
    records_[1].encode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
    records_[1].encode_data = [](Buffer::Instance&, bool end_stream) {
      return end_stream ? FilterDataStatus::Continue : FilterDataStatus::StopIterationAndBuffer;
    };

    encodeHeaders(false);
    encodeData("aaa", false);
    encodeData("bbb", true);
  }

  TestScopedRuntime scoped_runtime_;
  std::array<std::shared_ptr<MockStreamFilter>, 3> filters_;
  std::array<FilterRecord, 3> records_;
  RequestHeaderMapPtr request_headers_{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "POST"}}};
  RequestTrailerMapPtr request_trailers_;
  std::vector<bool> sent_headers_;
  Chunks sent_data_;
  int sent_trailers_{};
};

TEST_F(FilterManagerPerFilterBufferTest,
       RequestBodyBufferedAtDifferentFiltersKeepsOrderAndFilters) {
  initializeChain(true);
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndBuffer);

  // Each filter holds only the data stopped at it.
  EXPECT_EQ("bbb", filters_[0]->decoder_callbacks_->decodingBuffer()->toString());
  EXPECT_EQ("aaa", filters_[1]->decoder_callbacks_->decodingBuffer()->toString());

  // Filter 1 resumes first: the end of stream is still held by filter 0.
  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ(std::vector<bool>{false}, records_[2].decoded_headers);
  EXPECT_EQ((Chunks{{"aaa", false}}), records_[2].decoded_data);

  // Filter 0 resumes: "bbb" still goes through filter 1 before reaching filter 2.
  filters_[0]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"aaa", false}, {"bbb", true}}), records_[1].decoded_data);
  EXPECT_EQ((Chunks{{"aaa", false}, {"bbb", true}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, RequestBodyBufferedAtDifferentFiltersResumedInOrder) {
  initializeChain(true);
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndBuffer);
  records_[1].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };

  // Filter 0 resumes first: "bbb" joins the data buffered at filter 1.
  filters_[0]->decoder_callbacks_->continueDecoding();
  EXPECT_TRUE(records_[2].decoded_headers.empty());
  EXPECT_EQ("aaabbb", filters_[1]->decoder_callbacks_->decodingBuffer()->toString());

  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ(std::vector<bool>{false}, records_[2].decoded_headers);
  EXPECT_EQ((Chunks{{"aaabbb", true}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, RequestBodySharesStreamBufferWhenPerFilterBufferDisabled) {
  initializeChain(false);
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndBuffer);

  // Both filters see the single stream-level buffer.
  EXPECT_EQ("aaabbb", filters_[0]->decoder_callbacks_->decodingBuffer()->toString());
  EXPECT_EQ("aaabbb", filters_[1]->decoder_callbacks_->decodingBuffer()->toString());

  // Resuming filter 1 then filter 0 lets "bbb" bypass filter 1 and trips a debug assert.
  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest,
       ResponseBodyBufferedAtDifferentFiltersKeepsOrderAndFilters) {
  initializeChain(true);
  bufferResponseBodyAtTwoFilters();

  EXPECT_EQ("bbb", filters_[2]->encoder_callbacks_->encodingBuffer()->toString());
  EXPECT_EQ("aaa", filters_[1]->encoder_callbacks_->encodingBuffer()->toString());

  filters_[1]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ(std::vector<bool>{false}, sent_headers_);
  EXPECT_EQ((Chunks{{"aaa", false}}), sent_data_);

  filters_[2]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ((Chunks{{"aaa", false}, {"bbb", true}}), records_[1].encoded_data);
  EXPECT_EQ((Chunks{{"aaa", false}, {"bbb", true}}), sent_data_);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest,
       ResponseBodySharesStreamBufferWhenPerFilterBufferDisabled) {
  initializeChain(false);
  bufferResponseBodyAtTwoFilters();

  EXPECT_EQ("aaabbb", filters_[2]->encoder_callbacks_->encodingBuffer()->toString());
  EXPECT_EQ("aaabbb", filters_[1]->encoder_callbacks_->encodingBuffer()->toString());

  filters_[1]->encoder_callbacks_->continueEncoding();
  filters_[2]->encoder_callbacks_->continueEncoding();
  // "bbb" bypasses filter 1.
  EXPECT_EQ("aaa", concat(records_[1].encoded_data));
  EXPECT_EQ("aaabbb", concat(sent_data_));

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, BodyAddedByTwoFiltersToHeaderOnlyRequestIsCoalesced) {
  initializeChain(true);
  records_[0].decode_headers = [this](bool) {
    Buffer::OwnedImpl data("aa");
    filters_[0]->decoder_callbacks_->addDecodedData(data, false);
    return FilterHeadersStatus::Continue;
  };
  records_[1].decode_headers = [this](bool) {
    Buffer::OwnedImpl data("bb");
    filters_[1]->decoder_callbacks_->addDecodedData(data, false);
    return FilterHeadersStatus::Continue;
  };

  filter_manager_->decodeHeaders(*request_headers_, true);

  EXPECT_EQ((std::vector<bool>{true}), records_[0].decoded_headers);
  EXPECT_EQ((std::vector<bool>{false}), records_[1].decoded_headers);
  EXPECT_EQ((std::vector<bool>{false}), records_[2].decoded_headers);
  EXPECT_TRUE(records_[0].decoded_data.empty());
  EXPECT_EQ((Chunks{{"aabb", true}}), records_[1].decoded_data);
  EXPECT_EQ((Chunks{{"aabb", true}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, BodyAddedByTwoFiltersToHeaderOnlyResponseIsCoalesced) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  records_[2].encode_headers = [this](bool) {
    Buffer::OwnedImpl data("aa");
    filters_[2]->encoder_callbacks_->addEncodedData(data, false);
    return FilterHeadersStatus::Continue;
  };
  records_[1].encode_headers = [this](bool) {
    Buffer::OwnedImpl data("bb");
    filters_[1]->encoder_callbacks_->addEncodedData(data, false);
    return FilterHeadersStatus::Continue;
  };

  encodeHeaders(true);

  EXPECT_EQ((std::vector<bool>{false}), records_[0].encoded_headers);
  EXPECT_EQ((Chunks{{"aabb", true}}), records_[1].encoded_data);
  EXPECT_EQ((Chunks{{"aabb", true}}), records_[0].encoded_data);
  EXPECT_EQ((std::vector<bool>{false}), sent_headers_);
  EXPECT_EQ((Chunks{{"aabb", true}}), sent_data_);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, TakeBufferedRequestDataRestoresStreamOrder) {
  initializeChain(true);
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndBuffer);

  Buffer::InstancePtr data = filter_manager_->takeBufferedRequestData();
  ASSERT_NE(nullptr, data);
  EXPECT_EQ("aaabbb", data->toString());
  EXPECT_EQ(0, filters_[0]->decoder_callbacks_->decodingBuffer()->length());
  EXPECT_EQ(0, filters_[1]->decoder_callbacks_->decodingBuffer()->length());

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, TakeBufferedRequestDataFromStreamBuffer) {
  initializeChain(false);
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndBuffer);

  Buffer::InstancePtr data = filter_manager_->takeBufferedRequestData();
  ASSERT_NE(nullptr, data);
  EXPECT_EQ("aaabbb", data->toString());
  EXPECT_EQ(0, filters_[1]->decoder_callbacks_->decodingBuffer()->length());

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, TakeBufferedRequestDataWithoutBody) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);

  EXPECT_EQ(nullptr, filter_manager_->takeBufferedRequestData());

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, SetBufferLimitAppliesToTotalOfFilterBuffers) {
  initializeChain(true);
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndWatermark);

  // The two 3-byte buffers cross the new limit together, so the stream is paused once.
  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterAboveWriteBufferHighWatermark());
  filters_[0]->decoder_callbacks_->setBufferLimit(2);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, SetBufferLimitAppliesToStreamBuffer) {
  initializeChain(false);
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndWatermark);

  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterAboveWriteBufferHighWatermark());
  filters_[0]->decoder_callbacks_->setBufferLimit(2);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, NewFilterBufferUsesCurrentBufferLimit) {
  initializeChain(true);
  filters_[0]->decoder_callbacks_->setBufferLimit(2);

  // Filter 1's buffer is created after the limit change.
  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterAboveWriteBufferHighWatermark());
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  records_[1].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndWatermark;
  };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", false);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, ModifyDecodingBufferModifiesOnlyOwnBuffer) {
  initializeChain(true);
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndBuffer);

  filters_[1]->decoder_callbacks_->modifyDecodingBuffer(
      [](Buffer::Instance& buffer) { buffer.add("!"); });
  EXPECT_EQ("aaa!", filters_[1]->decoder_callbacks_->decodingBuffer()->toString());
  EXPECT_EQ("bbb", filters_[0]->decoder_callbacks_->decodingBuffer()->toString());

  filters_[1]->decoder_callbacks_->continueDecoding();
  filters_[0]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"aaa!", false}, {"bbb", true}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, ModifyEncodingBufferModifiesOnlyOwnBuffer) {
  initializeChain(true);
  bufferResponseBodyAtTwoFilters();

  filters_[1]->encoder_callbacks_->modifyEncodingBuffer(
      [](Buffer::Instance& buffer) { buffer.add("!"); });
  EXPECT_EQ("aaa!", filters_[1]->encoder_callbacks_->encodingBuffer()->toString());
  EXPECT_EQ("bbb", filters_[2]->encoder_callbacks_->encodingBuffer()->toString());

  filters_[1]->encoder_callbacks_->continueEncoding();
  filters_[2]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ((Chunks{{"aaa!", false}, {"bbb", true}}), sent_data_);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, StopAllBuffersRequestAtStoppedFilter) {
  initializeChain(true);
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopAllIterationAndBuffer; };

  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", false);
  decodeData("bbb", true);
  EXPECT_TRUE(records_[1].decoded_data.empty());
  // The data parked at the stopped filter is held in its own buffer.
  EXPECT_EQ("aaabbb", filters_[1]->decoder_callbacks_->decodingBuffer()->toString());
  EXPECT_EQ(nullptr, filters_[0]->decoder_callbacks_->decodingBuffer());

  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"aaabbb", true}}), records_[1].decoded_data);
  EXPECT_EQ((Chunks{{"aaabbb", true}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, RequestTotalAboveLimitRaisesWatermarkWhenStreaming) {
  initializeChain(true);
  filters_[0]->decoder_callbacks_->setBufferLimit(5);

  // Neither 3-byte buffer is above the limit, but their total is.
  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterAboveWriteBufferHighWatermark());
  EXPECT_CALL(filter_manager_callbacks_, onRequestDataTooLarge()).Times(0);
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndWatermark);

  // 3 bytes are still above half the limit.
  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterBelowWriteBufferLowWatermark()).Times(0);
  filters_[1]->decoder_callbacks_->continueDecoding();
  testing::Mock::VerifyAndClearExpectations(&filter_manager_callbacks_);

  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterBelowWriteBufferLowWatermark());
  filters_[0]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"aaa", false}, {"bbb", true}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, RequestTotalAboveLimitSendsPayloadTooLargeWhenBuffering) {
  initializeChain(true);
  filters_[0]->decoder_callbacks_->setBufferLimit(5);

  EXPECT_CALL(filter_manager_callbacks_, onRequestDataTooLarge());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "413"), _));
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndBuffer);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, MovingBytesBetweenFilterBuffersKeepsWatermarkState) {
  initializeChain(true);
  filters_[0]->decoder_callbacks_->setBufferLimit(4);
  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterAboveWriteBufferHighWatermark());
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndWatermark);
  records_[1].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndWatermark;
  };

  // "bbb" moves from filter 0's buffer into filter 1's without toggling the watermark.
  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterBelowWriteBufferLowWatermark()).Times(0);
  filters_[0]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ(0, filters_[0]->decoder_callbacks_->decodingBuffer()->length());
  EXPECT_EQ("aaabbb", filters_[1]->decoder_callbacks_->decodingBuffer()->toString());
  testing::Mock::VerifyAndClearExpectations(&filter_manager_callbacks_);

  // The last filter drains the bytes.
  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterBelowWriteBufferLowWatermark());
  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"aaabbb", true}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, RaisingLimitAboveRequestTotalReleasesWatermark) {
  initializeChain(true);
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndWatermark);

  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterAboveWriteBufferHighWatermark());
  filters_[0]->decoder_callbacks_->setBufferLimit(2);

  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterBelowWriteBufferLowWatermark());
  filters_[0]->decoder_callbacks_->setBufferLimit(100);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, ResponseTotalAboveLimitCallsDownstreamWatermarkCallbacks) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  MockDownstreamWatermarkCallbacks watermark_callbacks;
  filters_[2]->decoder_callbacks_->addDownstreamWatermarkCallbacks(watermark_callbacks);
  filters_[0]->decoder_callbacks_->setBufferLimit(5);
  records_[2].encode_data = [](Buffer::Instance&, bool end_stream) {
    return end_stream ? FilterDataStatus::StopIterationAndWatermark : FilterDataStatus::Continue;
  };
  records_[1].encode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  records_[1].encode_data = [](Buffer::Instance&, bool end_stream) {
    return end_stream ? FilterDataStatus::Continue : FilterDataStatus::StopIterationAndWatermark;
  };

  // Neither 3-byte buffer is above the limit, but their total is.
  EXPECT_CALL(watermark_callbacks, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(filter_manager_callbacks_, onResponseDataTooLarge()).Times(0);
  encodeHeaders(false);
  encodeData("aaa", false);
  encodeData("bbb", true);

  // 3 bytes are still above half the limit.
  EXPECT_CALL(watermark_callbacks, onBelowWriteBufferLowWatermark()).Times(0);
  filters_[1]->encoder_callbacks_->continueEncoding();
  testing::Mock::VerifyAndClearExpectations(&watermark_callbacks);

  EXPECT_CALL(watermark_callbacks, onBelowWriteBufferLowWatermark());
  filters_[2]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ((Chunks{{"aaa", false}, {"bbb", true}}), sent_data_);

  filters_[2]->decoder_callbacks_->removeDownstreamWatermarkCallbacks(watermark_callbacks);
  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, ResponseTotalAboveLimitReportsTooLargeWhenBuffering) {
  initializeChain(true);
  filters_[0]->decoder_callbacks_->setBufferLimit(5);

  EXPECT_CALL(filter_manager_callbacks_, onResponseDataTooLarge());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "500"), _));
  bufferResponseBodyAtTwoFilters();

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, RequestTooLargeOwnedByFilterThatExceededLimit) {
  initializeChain(true);
  filters_[0]->decoder_callbacks_->setBufferLimit(5);

  // Filter 1 buffers first; filter 0 then takes the total over the limit.
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "413"), _));
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndBuffer);
  validateFilterStateData("filter0");

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, RequestTooLargeOwnedByBufferCreatorWithSharedBuffer) {
  initializeChain(false);
  filters_[0]->decoder_callbacks_->setBufferLimit(5);

  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "413"), _));
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndBuffer);
  validateFilterStateData("filter1");

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, RequestTooLargeFromAddedDataOwnedByAddingFilter) {
  initializeChain(true);
  filters_[0]->decoder_callbacks_->setBufferLimit(2);
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  filter_manager_->decodeHeaders(*request_headers_, false);

  // Data added outside of any filter callback, e.g. from an async completion.
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "413"), _));
  Buffer::OwnedImpl data("aaa");
  filters_[1]->decoder_callbacks_->addDecodedData(data, false);
  validateFilterStateData("filter1");

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, RequestTooLargeFromLoweredLimitHasNoOwner) {
  initializeChain(true);
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndBuffer);

  EXPECT_CALL(filter_manager_callbacks_, onRequestDataTooLarge());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "413"), _));
  filter_manager_->setBufferLimit(2);
  EXPECT_FALSE(filter_manager_->streamInfo().filterState()->hasData<LocalReplyOwnerObject>(
      LocalReplyFilterStateKey));

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, ResponseTooLargeOwnedByFilterThatExceededLimit) {
  initializeChain(true);
  filters_[0]->decoder_callbacks_->setBufferLimit(5);

  // Filter 1 buffers first; filter 2 then takes the total over the limit.
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "500"), _));
  bufferResponseBodyAtTwoFilters();
  validateFilterStateData("filter2");

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, PrependAndMoveIntoFilterBufferUpdateTotal) {
  initializeChain(true);
  filters_[0]->decoder_callbacks_->setBufferLimit(5);
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  records_[1].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndWatermark;
  };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", false);

  // The total only crosses the limit with the last of the three added bytes.
  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterAboveWriteBufferHighWatermark());
  filters_[1]->decoder_callbacks_->modifyDecodingBuffer([](Buffer::Instance& buffer) {
    Buffer::OwnedImpl prefix("p");
    buffer.prepend(prefix);
    Buffer::OwnedImpl suffix("ss");
    buffer.move(suffix, 1);
    buffer.move(suffix, 1, false);
  });
  EXPECT_EQ("paaass", filters_[1]->decoder_callbacks_->decodingBuffer()->toString());
  testing::Mock::VerifyAndClearExpectations(&filter_manager_callbacks_);

  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterBelowWriteBufferLowWatermark());
  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"paaass", false}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, ModifyAndResumeRequestBufferWithStreamLevelState) {
  initializeChain(false);
  records_[1].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);

  filters_[1]->decoder_callbacks_->modifyDecodingBuffer(
      [](Buffer::Instance& buffer) { buffer.add("!"); });
  // End of stream comes from the stream-level flag.
  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"aaa!", true}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, ModifyAndResumeResponseBufferWithStreamLevelState) {
  initializeChain(false);
  filter_manager_->decodeHeaders(*request_headers_, true);
  records_[1].encode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };
  encodeHeaders(false);
  encodeData("aaa", true);

  filters_[1]->encoder_callbacks_->modifyEncodingBuffer(
      [](Buffer::Instance& buffer) { buffer.add("!"); });
  // End of stream comes from the stream-level flag.
  filters_[1]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ((Chunks{{"aaa!", true}}), sent_data_);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, ResponseTooLargeFromLoweredLimitHasNoOwner) {
  initializeChain(true);
  bufferResponseBodyAtTwoFilters();

  EXPECT_CALL(filter_manager_callbacks_, onResponseDataTooLarge());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "500"), _));
  filter_manager_->setBufferLimit(2);
  EXPECT_FALSE(filter_manager_->streamInfo().filterState()->hasData<LocalReplyOwnerObject>(
      LocalReplyFilterStateKey));

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, RaisingLimitAboveStreamBufferReleasesWatermark) {
  initializeChain(false);
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndWatermark);

  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterAboveWriteBufferHighWatermark());
  filters_[0]->decoder_callbacks_->setBufferLimit(2);

  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterBelowWriteBufferLowWatermark());
  filters_[0]->decoder_callbacks_->setBufferLimit(100);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, ResponseStreamBufferAboveLimitCallsWatermarkCallbacks) {
  initializeChain(false);
  filter_manager_->decodeHeaders(*request_headers_, true);
  MockDownstreamWatermarkCallbacks watermark_callbacks;
  filters_[2]->decoder_callbacks_->addDownstreamWatermarkCallbacks(watermark_callbacks);
  filters_[0]->decoder_callbacks_->setBufferLimit(5);
  records_[1].encode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  records_[1].encode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndWatermark;
  };

  EXPECT_CALL(watermark_callbacks, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(filter_manager_callbacks_, onResponseDataTooLarge()).Times(0);
  encodeHeaders(false);
  encodeData("aaaaaa", false);

  // Raising the limit re-applies it to the existing stream buffer.
  EXPECT_CALL(watermark_callbacks, onBelowWriteBufferLowWatermark());
  filters_[0]->decoder_callbacks_->setBufferLimit(100);

  filters_[2]->decoder_callbacks_->removeDownstreamWatermarkCallbacks(watermark_callbacks);
  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest,
       ResponseStreamBufferAboveLimitReportsTooLargeWhenBuffering) {
  initializeChain(false);
  filters_[0]->decoder_callbacks_->setBufferLimit(5);

  EXPECT_CALL(filter_manager_callbacks_, onResponseDataTooLarge());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "500"), _));
  bufferResponseBodyAtTwoFilters();

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, RequestBytesLeftByLaterFilterAreNotReplayed) {
  initializeChain(true);
  records_[0].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };
  // Filter 1 neither drains nor buffers what it receives.
  records_[1].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationNoBuffer;
  };
  filter_manager_->decodeHeaders(*request_headers_, false);

  decodeData("raw", false);
  filters_[0]->decoder_callbacks_->continueDecoding();
  // Dropped from filter 0's buffer, and filter 1 holds nothing.
  EXPECT_EQ(0, filters_[0]->decoder_callbacks_->decodingBuffer()->length());
  EXPECT_EQ(nullptr, filters_[1]->decoder_callbacks_->decodingBuffer());

  decodeData("more", false);
  filters_[0]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"raw", false}, {"more", false}}), records_[1].decoded_data);
  EXPECT_TRUE(records_[2].decoded_data.empty());

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, ResponseBytesLeftByLaterFilterAreNotReplayed) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  records_[2].encode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };
  // Filter 1 neither drains nor buffers what it receives.
  records_[1].encode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationNoBuffer;
  };
  encodeHeaders(false);

  encodeData("raw", false);
  filters_[2]->encoder_callbacks_->continueEncoding();
  // Dropped from filter 2's buffer, and filter 1 holds nothing.
  EXPECT_EQ(0, filters_[2]->encoder_callbacks_->encodingBuffer()->length());
  EXPECT_EQ(nullptr, filters_[1]->encoder_callbacks_->encodingBuffer());

  encodeData("more", false);
  filters_[2]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ((Chunks{{"raw", false}, {"more", false}}), records_[1].encoded_data);
  EXPECT_TRUE(sent_data_.empty());

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, DroppingBytesLeftByLaterFilterReleasesWatermark) {
  initializeChain(true);
  filters_[0]->decoder_callbacks_->setBufferLimit(4);
  int calls = 0;
  // The first frame passes filter 0, so it buffers the second one into its own buffer.
  records_[0].decode_data = [&calls](Buffer::Instance&, bool) {
    return calls++ == 0 ? FilterDataStatus::Continue : FilterDataStatus::StopIterationAndWatermark;
  };
  records_[1].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationNoBuffer;
  };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("x", false);

  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterAboveWriteBufferHighWatermark());
  decodeData("aaaaa", false);
  testing::Mock::VerifyAndClearExpectations(&filter_manager_callbacks_);

  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterBelowWriteBufferLowWatermark());
  filters_[0]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"x", false}, {"aaaaa", false}}), records_[1].decoded_data);
  EXPECT_EQ(0, filters_[0]->decoder_callbacks_->decodingBuffer()->length());

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, FilterStoppingAgainOnOwnBufferKeepsIt) {
  initializeChain(true);
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopAllIterationAndBuffer; };
  int calls = 0;
  records_[1].decode_data = [&calls](Buffer::Instance&, bool) {
    return calls++ == 0 ? FilterDataStatus::StopIterationAndBuffer : FilterDataStatus::Continue;
  };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", false);

  // Filter 1 is replayed its own buffer and stops on it again.
  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ("aaa", filters_[1]->decoder_callbacks_->decodingBuffer()->toString());
  EXPECT_TRUE(records_[2].decoded_data.empty());

  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"aaa", false}}), records_[2].decoded_data);
  EXPECT_EQ(0, filters_[1]->decoder_callbacks_->decodingBuffer()->length());
  EXPECT_EQ(nullptr, filters_[2]->decoder_callbacks_->decodingBuffer());

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, RequestDrainedAfterPayloadTooLargeReleasesNothing) {
  initializeChain(true);
  filters_[0]->decoder_callbacks_->setBufferLimit(5);
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "413"), _));
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndBuffer);

  // No backpressure was applied for the 413, so there is none to release.
  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterBelowWriteBufferLowWatermark()).Times(0);
  filter_manager_->setBufferLimit(100);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest,
       RequestDrainedAfterPayloadTooLargeReleasesNothingWithStreamBuffer) {
  initializeChain(false);
  filters_[0]->decoder_callbacks_->setBufferLimit(5);
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "413"), _));
  bufferRequestBodyAtTwoFilters(FilterDataStatus::StopIterationAndBuffer);

  // No backpressure was applied for the 413, so there is none to release.
  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterBelowWriteBufferLowWatermark()).Times(0);
  filter_manager_->setBufferLimit(100);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, ResponseDrainedAfterTooLargeReleasesNothing) {
  initializeChain(true);
  filters_[0]->decoder_callbacks_->setBufferLimit(5);
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "500"), _));
  bufferResponseBodyAtTwoFilters();
  StrictMock<MockDownstreamWatermarkCallbacks> watermark_callbacks;
  filters_[2]->decoder_callbacks_->addDownstreamWatermarkCallbacks(watermark_callbacks);

  // Would hit the low-without-high ENVOY_BUG if the 500 had released backpressure.
  filter_manager_->setBufferLimit(100);
  EXPECT_FALSE(filter_manager_->aboveHighWatermark());

  filters_[2]->decoder_callbacks_->removeDownstreamWatermarkCallbacks(watermark_callbacks);
  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest,
       ResponseDrainedAfterTooLargeReleasesNothingWithStreamBuffer) {
  initializeChain(false);
  filters_[0]->decoder_callbacks_->setBufferLimit(5);
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "500"), _));
  bufferResponseBodyAtTwoFilters();
  StrictMock<MockDownstreamWatermarkCallbacks> watermark_callbacks;
  filters_[2]->decoder_callbacks_->addDownstreamWatermarkCallbacks(watermark_callbacks);

  // Would hit the low-without-high ENVOY_BUG if the 500 had released backpressure.
  filter_manager_->setBufferLimit(100);
  EXPECT_FALSE(filter_manager_->aboveHighWatermark());

  filters_[2]->decoder_callbacks_->removeDownstreamWatermarkCallbacks(watermark_callbacks);
  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, RequestBackpressureReleasedAfterStreamingFlagFlips) {
  initializeChain(true);
  filters_[0]->decoder_callbacks_->setBufferLimit(4);
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  records_[1].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndWatermark;
  };
  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterAboveWriteBufferHighWatermark());
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaaaa", false);

  // The stream-level flag now says buffering, but the backpressure applied above still must go.
  Buffer::OwnedImpl empty;
  filters_[1]->decoder_callbacks_->addDecodedData(empty, false);
  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterBelowWriteBufferLowWatermark());
  filters_[1]->decoder_callbacks_->continueDecoding();

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, InjectedDecodedHeadersWithEndStreamSetMarker) {
  initializeChain(true);
  records_[0].decode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  filter_manager_->decodeHeaders(*request_headers_, false);
  auto* filter = dynamic_cast<ActiveStreamDecoderFilter*>(filters_[0]->decoder_callbacks_);
  ASSERT_NE(nullptr, filter);
  EXPECT_FALSE(filter->observedEndStream());

  filters_[0]->decoder_callbacks_->injectDecodedHeadersToFilterChain(true);
  EXPECT_EQ(std::vector<bool>{true}, records_[1].decoded_headers);
  EXPECT_TRUE(filter->observedEndStream());

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, InjectedEncodedHeadersWithEndStreamSetMarker) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  records_[2].encode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  encodeHeaders(false);
  auto* filter = dynamic_cast<ActiveStreamEncoderFilter*>(filters_[2]->encoder_callbacks_);
  ASSERT_NE(nullptr, filter);
  EXPECT_FALSE(filter->observedEndStream());

  filters_[2]->encoder_callbacks_->injectEncodedHeadersToFilterChain(true);
  EXPECT_EQ(std::vector<bool>{true}, sent_headers_);
  EXPECT_TRUE(filter->observedEndStream());

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, TerminalFilterKeepsBodyAddedInHeadersAfterContinue) {
  initializeChain(true);
  records_[2].decode_headers = [this](bool) {
    Buffer::OwnedImpl data("aaa");
    filters_[2]->decoder_callbacks_->addDecodedData(data, true);
    return FilterHeadersStatus::StopIteration;
  };
  filter_manager_->decodeHeaders(*request_headers_, true);

  // Nothing after the terminal filter received the body, so it is still held.
  EXPECT_EQ("aaa", filters_[2]->decoder_callbacks_->decodingBuffer()->toString());
  Buffer::InstancePtr data = filter_manager_->takeBufferedRequestData();
  ASSERT_NE(nullptr, data);
  EXPECT_EQ("aaa", data->toString());

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, StopAllFilterReplayedOwnBufferKeepsItOnNoBuffer) {
  initializeChain(true);
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopAllIterationAndBuffer; };
  records_[1].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationNoBuffer;
  };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", false);

  // As the router does for retries, the filter keeps its own buffer.
  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"aaa", false}}), records_[1].decoded_data);
  EXPECT_EQ("aaa", filters_[1]->decoder_callbacks_->decodingBuffer()->toString());

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, RequestBufferDrainedAfterPayloadTooLargeReleasesNothing) {
  initialize();
  std::shared_ptr<MockStreamDecoderFilter> filter(new NiceMock<MockStreamDecoderFilter>());
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        createDecoderFilterFactoryCb(filter)(callbacks);
        return true;
      });
  RequestHeaderMapPtr headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "POST"}}};
  ON_CALL(filter_manager_callbacks_, requestHeaders()).WillByDefault(Return(makeOptRef(*headers)));
  filter_manager_->createDownstreamFilterChain();
  filter_manager_->requestHeadersInitialized();
  filter_manager_->setBufferLimit(5);

  ON_CALL(*filter, decodeData(_, _))
      .WillByDefault(Return(FilterDataStatus::StopIterationAndBuffer));
  filter_manager_->decodeHeaders(*headers, false);
  // The buffering filter goes over the limit: a 413 instead of backpressure.
  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterAboveWriteBufferHighWatermark()).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, onRequestDataTooLarge());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "413"), _));
  Buffer::OwnedImpl data("aaaaaa");
  filter_manager_->decodeData(data, false);

  // The buffer drops below the low watermark, but there is no backpressure to release.
  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterBelowWriteBufferLowWatermark()).Times(0);
  filter_manager_->setBufferLimit(100);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, ResponseBufferDrainedAfterTooLargeReleasesNothing) {
  initialize();
  std::shared_ptr<MockStreamFilter> filter(new NiceMock<MockStreamFilter>());
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        createStreamFilterFactoryCb(filter)(callbacks);
        return true;
      });
  RequestHeaderMapPtr headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
  ON_CALL(filter_manager_callbacks_, requestHeaders()).WillByDefault(Return(makeOptRef(*headers)));
  filter_manager_->createDownstreamFilterChain();
  filter_manager_->requestHeadersInitialized();
  filter_manager_->decodeHeaders(*headers, true);
  filter_manager_->setBufferLimit(5);
  StrictMock<MockDownstreamWatermarkCallbacks> watermark_callbacks;
  filter->decoder_callbacks_->addDownstreamWatermarkCallbacks(watermark_callbacks);

  ON_CALL(*filter, encodeHeaders(_, _)).WillByDefault(Return(FilterHeadersStatus::StopIteration));
  ON_CALL(*filter, encodeData(_, _))
      .WillByDefault(Return(FilterDataStatus::StopIterationAndBuffer));
  filter->decoder_callbacks_->encodeHeaders(
      ResponseHeaderMapPtr{new TestResponseHeaderMapImpl{{":status", "200"}}}, false, "details");
  // The buffering filter goes over the limit: a 500 instead of backpressure.
  EXPECT_CALL(filter_manager_callbacks_, onResponseDataTooLarge());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "500"), _));
  Buffer::OwnedImpl data("aaaaaa");
  filter->decoder_callbacks_->encodeData(data, false);

  // The buffer drops below the low watermark, but there is no backpressure to release: the
  // strict watermark callbacks would fail on a low watermark without a high one.
  filter_manager_->setBufferLimit(100);
  EXPECT_FALSE(filter_manager_->aboveHighWatermark());

  filter->decoder_callbacks_->removeDownstreamWatermarkCallbacks(watermark_callbacks);
  filter_manager_->destroyFilters();
}

class FilterManagerDecodeLifecycleTest : public FilterManagerTest {
public:
  enum class DecodePhase { Headers, Data, Trailers };

  using StrictDecoderFilterPtr = std::shared_ptr<StrictMock<MockStreamDecoderFilter>>;

  StrictDecoderFilterPtr setupSingleDecoderFilter() {
    initialize();
    auto filter = std::make_shared<StrictMock<MockStreamDecoderFilter>>();
    EXPECT_CALL(*filter, setDecoderFilterCallbacks(_));
    EXPECT_CALL(filter_factory_, createFilterChain(_))
        .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
          callbacks.setFilterConfigName("configName1");
          createDecoderFilterFactoryCb(filter)(callbacks);
          return true;
        });
    initHeaders();
    return filter;
  }

  std::pair<StrictDecoderFilterPtr, StrictDecoderFilterPtr> setupTwoDecoderFilters() {
    initialize();
    auto filter_1 = std::make_shared<StrictMock<MockStreamDecoderFilter>>();
    auto filter_2 = std::make_shared<StrictMock<MockStreamDecoderFilter>>();
    EXPECT_CALL(*filter_1, setDecoderFilterCallbacks(_));
    EXPECT_CALL(*filter_2, setDecoderFilterCallbacks(_));
    EXPECT_CALL(filter_factory_, createFilterChain(_))
        .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
          callbacks.setFilterConfigName("configName1");
          createDecoderFilterFactoryCb(filter_1)(callbacks);
          callbacks.setFilterConfigName("configName2");
          createDecoderFilterFactoryCb(filter_2)(callbacks);
          return true;
        });
    initHeaders();
    return {filter_1, filter_2};
  }

  void initHeaders() {
    filter_manager_->createDownstreamFilterChain();
    ON_CALL(filter_manager_callbacks_, requestHeaders())
        .WillByDefault(Return(makeOptRef(*headers_)));
    ON_CALL(filter_manager_callbacks_, requestTrailers())
        .WillByDefault(
            [this]() -> RequestTrailerMapOptRef { return makeOptRefFromPtr(trailers_.get()); });
    filter_manager_->requestHeadersInitialized();
  }

  void sendData(absl::string_view data, bool end_stream) {
    Buffer::OwnedImpl body(data);
    filter_manager_->decodeData(body, end_stream);
  }

  void sendTrailers() {
    trailers_ = std::make_unique<TestRequestTrailerMapImpl>(
        TestRequestTrailerMapImpl{{"trailer", "value"}});
    filter_manager_->decodeTrailers(*trailers_);
  }

  void applyStopIterationActionInPhase(StrictMock<MockStreamDecoderFilter>& filter,
                                       DecodePhase phase, bool end_stream,
                                       std::function<void()> abort_action) {
    switch (phase) {
    case DecodePhase::Headers:
      EXPECT_CALL(filter, decodeHeaders(_, end_stream))
          .WillOnce([abort_action](RequestHeaderMap&, bool) {
            abort_action();
            return FilterHeadersStatus::StopIteration;
          });
      return;
    case DecodePhase::Data:
      EXPECT_CALL(filter, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
      EXPECT_CALL(filter, decodeData(_, end_stream))
          .WillOnce([abort_action](Buffer::Instance&, bool) {
            abort_action();
            return FilterDataStatus::StopIterationNoBuffer;
          });
      return;
    case DecodePhase::Trailers:
      ASSERT(end_stream);
      EXPECT_CALL(filter, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
      EXPECT_CALL(filter, decodeTrailers(_)).WillOnce([abort_action](RequestTrailerMap&) {
        abort_action();
        return FilterTrailersStatus::StopIteration;
      });
      return;
    }
  }

  // Runs phases up to and including `phase`
  void driveThroughPhase(DecodePhase phase, bool end_stream) {
    switch (phase) {
    case DecodePhase::Headers:
      filter_manager_->decodeHeaders(*headers_, end_stream);
      return;
    case DecodePhase::Data:
      filter_manager_->decodeHeaders(*headers_, false);
      sendData("body", end_stream);
      return;
    case DecodePhase::Trailers:
      filter_manager_->decodeHeaders(*headers_, false);
      sendTrailers();
      return;
    }
  }

  void runLocalReplyOnEndStreamTest(DecodePhase end_stream_phase) {
    auto filter = setupSingleDecoderFilter();
    EXPECT_CALL(*filter, decodeMetadata(_)).Times(0);

    InSequence s;
    applyStopIterationActionInPhase(*filter, end_stream_phase, /*end_stream=*/true, [&]() {
      if (end_stream_phase == DecodePhase::Headers) {
        MetadataMap metadata_map = {{"a", "b"}};
        filter->callbacks_->addDecodedMetadata().emplace_back(
            std::make_unique<MetadataMap>(metadata_map));
      }
      filter->callbacks_->sendLocalReply(Code::InternalServerError, "err", nullptr, std::nullopt,
                                         "err");
    });
    EXPECT_CALL(*filter, onLocalReply(_)).WillOnce(Return(LocalErrorStatus::Continue));
    EXPECT_CALL(*filter, decodeComplete());
    EXPECT_CALL(filter_manager_callbacks_, disarmRequestTimeout());
    EXPECT_CALL(*filter, onDestroy());

    driveThroughPhase(end_stream_phase, /*end_stream=*/true);
    EXPECT_EQ(nullptr, filter->callbacks_->decodingBuffer());
    filter_manager_->destroyFilters();
  }

  void runGracefulGoAwayAbortTest(DecodePhase phase, bool end_stream) {
    auto filter = setupSingleDecoderFilter();
    if (!end_stream) {
      EXPECT_CALL(filter_manager_callbacks_, disarmRequestTimeout()).Times(0);
    }

    InSequence s;
    applyStopIterationActionInPhase(*filter, phase, end_stream, [&]() {
      filter->callbacks_->sendGoAwayAndClose(/*graceful=*/true);
    });
    EXPECT_CALL(filter_manager_callbacks_, sendGoAwayAndClose(true));
    if (end_stream) {
      EXPECT_CALL(*filter, decodeComplete());
      EXPECT_CALL(filter_manager_callbacks_, disarmRequestTimeout());
    }
    EXPECT_CALL(*filter, onDestroy());

    driveThroughPhase(phase, end_stream);
    filter_manager_->destroyFilters();
  }

  void runSynchronousDestroyInDecodeTest(DecodePhase phase) {
    auto filter = setupSingleDecoderFilter();
    EXPECT_CALL(*filter, decodeComplete()).Times(0);
    EXPECT_CALL(filter_manager_callbacks_, disarmRequestTimeout()).Times(0);

    InSequence s;
    applyStopIterationActionInPhase(*filter, phase, /*end_stream=*/true, [&]() {
      filter->callbacks_->resetStream(StreamResetReason::LocalReset, "");
    });
    EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, ""))
        .WillOnce(
            [this](StreamResetReason, absl::string_view) { filter_manager_->destroyFilters(); });
    EXPECT_CALL(*filter, onDestroy());

    driveThroughPhase(phase, /*end_stream=*/true);
  }

  RequestHeaderMapPtr headers_{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "POST"}}};
  RequestTrailerMapPtr trailers_;
};

TEST_F(FilterManagerDecodeLifecycleTest,
       LocalReplyOnEndStreamDisarmsOnceAndSkipsMetadataInHeaders) {
  runLocalReplyOnEndStreamTest(DecodePhase::Headers);
}

TEST_F(FilterManagerDecodeLifecycleTest, LocalReplyOnEndStreamDisarmsOnceInData) {
  runLocalReplyOnEndStreamTest(DecodePhase::Data);
}

TEST_F(FilterManagerDecodeLifecycleTest, LocalReplyOnEndStreamDisarmsOnceInTrailers) {
  runLocalReplyOnEndStreamTest(DecodePhase::Trailers);
}

TEST_F(FilterManagerDecodeLifecycleTest,
       TerminalDecoderFilterLocalReplyWithHalfCloseEnabledClosesStream) {
  ON_CALL(filter_manager_callbacks_, isHalfCloseEnabled()).WillByDefault(Return(true));
  auto filter = setupSingleDecoderFilter();

  InSequence s;
  EXPECT_CALL(*filter, decodeHeaders(_, true)).WillOnce([&](RequestHeaderMap&, bool) {
    filter->callbacks_->sendLocalReply(Code::ServiceUnavailable, "no healthy upstream", nullptr,
                                       std::nullopt, "no_healthy_upstream");
    return FilterHeadersStatus::StopIteration;
  });
  EXPECT_CALL(*filter, onLocalReply(_)).WillOnce(Return(LocalErrorStatus::Continue));
  EXPECT_CALL(*filter, decodeComplete());
  EXPECT_CALL(filter_manager_callbacks_, disarmRequestTimeout());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "503"), false));
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, true));
  EXPECT_CALL(filter_manager_callbacks_, endStream()).WillOnce([this]() {
    filter_manager_->destroyFilters();
  });
  EXPECT_CALL(*filter, onDestroy());

  filter_manager_->decodeHeaders(*headers_, true);
}

TEST_F(FilterManagerDecodeLifecycleTest, GracefulGoAwayInDecodeHeadersDisarmsOnEndStream) {
  runGracefulGoAwayAbortTest(DecodePhase::Headers, /*end_stream=*/true);
}

TEST_F(FilterManagerDecodeLifecycleTest,
       GracefulGoAwayInDecodeHeadersDoesNotDisarmBeforeEndStream) {
  runGracefulGoAwayAbortTest(DecodePhase::Headers, /*end_stream=*/false);
}

TEST_F(FilterManagerDecodeLifecycleTest, GracefulGoAwayInDecodeDataDisarmsOnEndStream) {
  runGracefulGoAwayAbortTest(DecodePhase::Data, /*end_stream=*/true);
}

TEST_F(FilterManagerDecodeLifecycleTest, GracefulGoAwayInDecodeDataDoesNotDisarmBeforeEndStream) {
  runGracefulGoAwayAbortTest(DecodePhase::Data, /*end_stream=*/false);
}

TEST_F(FilterManagerDecodeLifecycleTest, GracefulGoAwayInDecodeTrailersDisarmsTimeout) {
  runGracefulGoAwayAbortTest(DecodePhase::Trailers, /*end_stream=*/true);
}

TEST_F(FilterManagerDecodeLifecycleTest, SynchronousDestroyInDecodeHeadersSkipsDecodeComplete) {
  runSynchronousDestroyInDecodeTest(DecodePhase::Headers);
}

TEST_F(FilterManagerDecodeLifecycleTest, SynchronousDestroyInDecodeDataSkipsDecodeComplete) {
  runSynchronousDestroyInDecodeTest(DecodePhase::Data);
}

TEST_F(FilterManagerDecodeLifecycleTest, SynchronousDestroyInDecodeTrailersSkipsDecodeComplete) {
  runSynchronousDestroyInDecodeTest(DecodePhase::Trailers);
}

TEST_F(FilterManagerDecodeLifecycleTest,
       TerminalDecoderFilterBufferOverflowOnEndStreamSkipsPostDestroyDisarm) {
  auto filter = setupSingleDecoderFilter();
  filter_manager_->setBufferLimit(2);

  InSequence s;
  EXPECT_CALL(*filter, decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*filter, decodeData(_, true))
      .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
  EXPECT_CALL(*filter, decodeComplete());
  EXPECT_CALL(filter_manager_callbacks_, onRequestDataTooLarge());
  EXPECT_CALL(*filter, onLocalReply(_)).WillOnce(Return(LocalErrorStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, disarmRequestTimeout());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "413"), false));
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, true));
  EXPECT_CALL(filter_manager_callbacks_, endStream()).WillOnce([this] {
    filter_manager_->destroyFilters();
  });
  EXPECT_CALL(*filter, onDestroy());

  filter_manager_->decodeHeaders(*headers_, false);
  sendData("aaa", true);
}

TEST_F(FilterManagerDecodeLifecycleTest,
       DecodeHeadersInjectedBodyDestroyInMaybeContinueDecodingSkipsPostDestroyDisarm) {
  auto [filter_1, filter_2] = setupTwoDecoderFilters();
  EXPECT_CALL(*filter_2, decodeComplete()).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, disarmRequestTimeout()).Times(0);

  InSequence s;
  EXPECT_CALL(*filter_1, decodeHeaders(_, true))
      .WillOnce([f1 = filter_1.get()](RequestHeaderMap&, bool) {
        Buffer::OwnedImpl body("body");
        f1->callbacks_->addDecodedData(body, false);
        return FilterHeadersStatus::Continue;
      });
  EXPECT_CALL(*filter_1, decodeComplete());
  EXPECT_CALL(*filter_2, decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*filter_2, decodeData(_, true))
      .WillOnce([f2 = filter_2.get()](Buffer::Instance&, bool) {
        f2->callbacks_->resetStream(StreamResetReason::LocalReset, "");
        return FilterDataStatus::StopIterationNoBuffer;
      });
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, ""))
      .WillOnce(
          [this](StreamResetReason, absl::string_view) { filter_manager_->destroyFilters(); });
  EXPECT_CALL(*filter_1, onDestroy());
  EXPECT_CALL(*filter_2, onDestroy());

  filter_manager_->decodeHeaders(*headers_, true);
}

TEST_F(FilterManagerDecodeLifecycleTest, LocalReplyFromDecodeCompleteInDecodeDataIsDeferred) {
  auto filter = setupSingleDecoderFilter();
  bool encoded_during_decode_complete = false;

  InSequence s;
  EXPECT_CALL(*filter, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter, decodeData(_, true)).WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*filter, decodeComplete()).WillOnce([&]() {
    filter->callbacks_->sendLocalReply(Code::BadRequest, "bad_body", nullptr, std::nullopt,
                                       "bad_body");
    EXPECT_FALSE(encoded_during_decode_complete);
  });
  EXPECT_CALL(*filter, onLocalReply(_)).WillOnce(Return(LocalErrorStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, disarmRequestTimeout());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "400"), false))
      .WillOnce([&](ResponseHeaderMap&, bool) { encoded_during_decode_complete = true; });
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, true));
  EXPECT_CALL(filter_manager_callbacks_, endStream()).WillOnce([this]() {
    filter_manager_->destroyFilters();
  });
  EXPECT_CALL(*filter, onDestroy());

  filter_manager_->decodeHeaders(*headers_, false);
  sendData("body", true);
}

TEST_F(FilterManagerDecodeLifecycleTest, LocalReplyFromDecodeCompleteInDecodeTrailersIsDeferred) {
  auto [filter_1, filter_2] = setupTwoDecoderFilters();
  bool encoded_during_decode_complete = false;
  EXPECT_CALL(*filter_2, decodeData(_, _)).Times(0);

  InSequence s;
  EXPECT_CALL(*filter_1, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_2, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_1, decodeTrailers(_)).WillOnce(Return(FilterTrailersStatus::Continue));
  EXPECT_CALL(*filter_1, decodeComplete());
  EXPECT_CALL(*filter_2, decodeTrailers(_)).WillOnce(Return(FilterTrailersStatus::Continue));
  EXPECT_CALL(*filter_2, decodeComplete())
      .WillOnce([&, f1 = filter_1.get(), f2 = filter_2.get()]() {
        Buffer::OwnedImpl extra("extra");
        f1->callbacks_->injectDecodedDataToFilterChain(extra, false);
        f2->callbacks_->sendLocalReply(Code::BadRequest, "bad_trailers", nullptr, std::nullopt,
                                       "bad_trailers");
        EXPECT_FALSE(encoded_during_decode_complete);
      });
  EXPECT_CALL(*filter_1, onLocalReply(_)).WillOnce(Return(LocalErrorStatus::Continue));
  EXPECT_CALL(*filter_2, onLocalReply(_)).WillOnce(Return(LocalErrorStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, disarmRequestTimeout());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "400"), false))
      .WillOnce([&](ResponseHeaderMap&, bool) { encoded_during_decode_complete = true; });
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, true));
  EXPECT_CALL(filter_manager_callbacks_, endStream()).WillOnce([this]() {
    filter_manager_->destroyFilters();
  });
  EXPECT_CALL(*filter_1, onDestroy());
  EXPECT_CALL(*filter_2, onDestroy());

  filter_manager_->decodeHeaders(*headers_, false);
  sendTrailers();
}

TEST_F(FilterManagerDecodeLifecycleTest, ResetFromDecodeCompleteInDecodeDataStopsIteration) {
  auto [filter_1, filter_2] = setupTwoDecoderFilters();
  EXPECT_CALL(*filter_2, decodeData(_, _)).Times(0);

  InSequence s;
  EXPECT_CALL(*filter_1, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_2, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_1, decodeData(_, true)).WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*filter_1, decodeComplete()).WillOnce([f1 = filter_1.get()]() {
    f1->callbacks_->resetStream(StreamResetReason::LocalReset, "");
  });
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, ""))
      .WillOnce([this](StreamResetReason, absl::string_view) {
        filter_manager_->onDownstreamReset();
        filter_manager_->destroyFilters();
      });
  EXPECT_CALL(*filter_1, onDestroy());
  EXPECT_CALL(*filter_2, onDestroy());

  filter_manager_->decodeHeaders(*headers_, false);
  sendData("body", true);
}

TEST_F(FilterManagerDecodeLifecycleTest, ResetFromDecodeCompleteInDecodeTrailersStopsIteration) {
  auto [filter_1, filter_2] = setupTwoDecoderFilters();
  EXPECT_CALL(*filter_2, decodeTrailers(_)).Times(0);

  InSequence s;
  EXPECT_CALL(*filter_1, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_2, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_1, decodeTrailers(_)).WillOnce(Return(FilterTrailersStatus::Continue));
  EXPECT_CALL(*filter_1, decodeComplete()).WillOnce([f1 = filter_1.get()]() {
    f1->callbacks_->resetStream(StreamResetReason::LocalReset, "");
  });
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, ""))
      .WillOnce([this](StreamResetReason, absl::string_view) {
        filter_manager_->onDownstreamReset();
        filter_manager_->destroyFilters();
      });
  EXPECT_CALL(*filter_1, onDestroy());
  EXPECT_CALL(*filter_2, onDestroy());

  filter_manager_->decodeHeaders(*headers_, false);
  sendTrailers();
}

// Guards that DecodeComplete is in IsDecodingMask so a local reply from decodeComplete() during
// decodeHeaders() is deferred, stops iteration before the next filter, and executes afterward.
TEST_F(FilterManagerDecodeLifecycleTest, LocalReplyFromDecodeCompleteInDecodeHeadersIsDeferred) {
  auto [filter_1, filter_2] = setupTwoDecoderFilters();
  bool encoded_during_decode_complete = false;
  EXPECT_CALL(*filter_2, decodeHeaders(_, _)).Times(0);

  InSequence s;
  EXPECT_CALL(*filter_1, decodeHeaders(_, true)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_1, decodeComplete()).WillOnce([&]() {
    filter_1->callbacks_->sendLocalReply(Code::BadRequest, "bad_headers", nullptr, std::nullopt,
                                         "bad_headers");
    EXPECT_FALSE(encoded_during_decode_complete);
  });
  EXPECT_CALL(*filter_1, onLocalReply(_)).WillOnce(Return(LocalErrorStatus::Continue));
  EXPECT_CALL(*filter_2, onLocalReply(_)).WillOnce(Return(LocalErrorStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, disarmRequestTimeout());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "400"), false))
      .WillOnce([&](ResponseHeaderMap&, bool) { encoded_during_decode_complete = true; });
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, true));
  EXPECT_CALL(filter_manager_callbacks_, endStream()).WillOnce([this]() {
    filter_manager_->destroyFilters();
  });
  EXPECT_CALL(*filter_1, onDestroy());
  EXPECT_CALL(*filter_2, onDestroy());

  filter_manager_->decodeHeaders(*headers_, true);
}

// Guards that resetStream() from decodeComplete() during decodeHeaders() aborts iteration before
// the next filter.
TEST_F(FilterManagerDecodeLifecycleTest, ResetFromDecodeCompleteInDecodeHeadersStopsIteration) {
  auto [filter_1, filter_2] = setupTwoDecoderFilters();
  EXPECT_CALL(*filter_2, decodeHeaders(_, _)).Times(0);

  InSequence s;
  EXPECT_CALL(*filter_1, decodeHeaders(_, true)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_1, decodeComplete()).WillOnce([f1 = filter_1.get()]() {
    f1->callbacks_->resetStream(StreamResetReason::LocalReset, "");
  });
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, ""))
      .WillOnce([this](StreamResetReason, absl::string_view) {
        filter_manager_->onDownstreamReset();
        filter_manager_->destroyFilters();
      });
  EXPECT_CALL(*filter_1, onDestroy());
  EXPECT_CALL(*filter_2, onDestroy());

  filter_manager_->decodeHeaders(*headers_, true);
}

// Guards that graceful GOAWAY from decodeComplete() during decodeHeaders() stops iteration before
// the next filter and disarms the request timeout.
TEST_F(FilterManagerDecodeLifecycleTest,
       GracefulGoAwayFromDecodeCompleteInDecodeHeadersStopsIteration) {
  auto [filter_1, filter_2] = setupTwoDecoderFilters();
  EXPECT_CALL(*filter_2, decodeHeaders(_, _)).Times(0);

  InSequence s;
  EXPECT_CALL(*filter_1, decodeHeaders(_, true)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_1, decodeComplete()).WillOnce([f1 = filter_1.get()]() {
    f1->callbacks_->sendGoAwayAndClose(/*graceful=*/true);
  });
  EXPECT_CALL(filter_manager_callbacks_, sendGoAwayAndClose(true));
  EXPECT_CALL(filter_manager_callbacks_, disarmRequestTimeout());
  EXPECT_CALL(*filter_1, onDestroy());
  EXPECT_CALL(*filter_2, onDestroy());

  filter_manager_->decodeHeaders(*headers_, true);
  filter_manager_->destroyFilters();
}

// Guards that DecodeComplete is active (and DecodeHeaders/DecodeData/DecodeTrailers are cleared)
// during decodeComplete(), so addDecodedData() is rejected consistently across all decode phases.
TEST_F(FilterManagerDecodeLifecycleTest, AddDecodedDataFromDecodeCompleteTriggersEnvoyBug) {
  for (DecodePhase phase : {DecodePhase::Headers, DecodePhase::Data, DecodePhase::Trailers}) {
    initialize();
    auto filter = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
    EXPECT_CALL(filter_factory_, createFilterChain(_))
        .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
          callbacks.setFilterConfigName("configName1");
          createDecoderFilterFactoryCb(filter)(callbacks);
          return true;
        });
    initHeaders();
    ON_CALL(*filter, decodeHeaders(_, _)).WillByDefault(Return(FilterHeadersStatus::Continue));
    ON_CALL(*filter, decodeData(_, _)).WillByDefault(Return(FilterDataStatus::Continue));
    ON_CALL(*filter, decodeTrailers(_)).WillByDefault(Return(FilterTrailersStatus::Continue));
    bool decode_complete_called = false;
    ON_CALL(*filter, decodeComplete()).WillByDefault([&]() {
      decode_complete_called = true;
      Buffer::OwnedImpl extra("extra");
      EXPECT_ENVOY_BUG(filter->callbacks_->addDecodedData(extra, false), "Invalid request data");
    });

    driveThroughPhase(phase, /*end_stream=*/true);
    EXPECT_TRUE(decode_complete_called);
    filter_manager_->destroyFilters();
  }
}

// Guards that forwardRequestTrailers() does not re-enter decodeTrailers() while DecodeComplete is
// active (e.g., when decodeComplete() injects data), so the next filter receives trailers and
// decodeComplete() exactly once after the earlier filter's decodeComplete() returns.
TEST_F(FilterManagerDecodeLifecycleTest, ForwardRequestTrailersSkippedDuringDecodeComplete) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.filter_manager_forward_held_trailers", "true"}});
  auto [filter_1, filter_2] = setupTwoDecoderFilters();
  bool filter_1_complete_finished = false;

  InSequence s;
  EXPECT_CALL(*filter_1, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_2, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_1, decodeTrailers(_)).WillOnce(Return(FilterTrailersStatus::Continue));
  EXPECT_CALL(*filter_1, decodeComplete()).WillOnce([&, f1 = filter_1.get()]() {
    Buffer::OwnedImpl extra("extra");
    f1->callbacks_->injectDecodedDataToFilterChain(extra, false);
    filter_1_complete_finished = true;
  });
  EXPECT_CALL(*filter_2, decodeData(_, false)).WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*filter_2, decodeTrailers(_)).WillOnce([&](RequestTrailerMap&) {
    EXPECT_TRUE(filter_1_complete_finished);
    return FilterTrailersStatus::Continue;
  });
  EXPECT_CALL(*filter_2, decodeComplete());
  EXPECT_CALL(filter_manager_callbacks_, disarmRequestTimeout());
  EXPECT_CALL(*filter_1, onDestroy());
  EXPECT_CALL(*filter_2, onDestroy());

  filter_manager_->decodeHeaders(*headers_, false);
  sendTrailers();
  filter_manager_->destroyFilters();
}

class FilterManagerEncodeLifecycleTest : public FilterManagerTest {
public:
  enum class EncodePhase { Headers, Data, Trailers };

  using StrictEncoderFilterPtr = std::shared_ptr<StrictMock<MockStreamEncoderFilter>>;

  struct TwoEncoderChain {
    // Encoder filters execute in reverse registration order: first_filter runs before
    // second_filter.
    StrictEncoderFilterPtr first_filter;
    StrictEncoderFilterPtr second_filter;
    std::shared_ptr<NiceMock<MockStreamDecoderFilter>> driver_decoder;
  };

  TwoEncoderChain setupTwoEncoderFilters() {
    initialize();
    auto second_filter = std::make_shared<StrictMock<MockStreamEncoderFilter>>();
    auto first_filter = std::make_shared<StrictMock<MockStreamEncoderFilter>>();
    auto driver_decoder = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
    EXPECT_CALL(*second_filter, setEncoderFilterCallbacks(_));
    EXPECT_CALL(*first_filter, setEncoderFilterCallbacks(_));
    EXPECT_CALL(filter_factory_, createFilterChain(_))
        .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
          callbacks.setFilterConfigName("secondEncoder");
          createEncoderFilterFactoryCb(second_filter)(callbacks);
          callbacks.setFilterConfigName("firstEncoder");
          createEncoderFilterFactoryCb(first_filter)(callbacks);
          callbacks.setFilterConfigName("driverDecoder");
          createDecoderFilterFactoryCb(driver_decoder)(callbacks);
          return true;
        });
    filter_manager_->createDownstreamFilterChain();
    ON_CALL(filter_manager_callbacks_, requestHeaders())
        .WillByDefault(Return(makeOptRef(*request_headers_)));
    ON_CALL(filter_manager_callbacks_, responseHeaders())
        .WillByDefault([this]() -> ResponseHeaderMapOptRef {
          return makeOptRefFromPtr(filter_manager_callbacks_.response_headers_.get());
        });
    ON_CALL(filter_manager_callbacks_, responseTrailers())
        .WillByDefault([this]() -> ResponseTrailerMapOptRef {
          return makeOptRefFromPtr(filter_manager_callbacks_.response_trailers_.get());
        });
    filter_manager_->requestHeadersInitialized();
    filter_manager_->decodeHeaders(*request_headers_, true);
    return {first_filter, second_filter, driver_decoder};
  }

  void driveEncodeThroughPhase(MockStreamDecoderFilter& driver, EncodePhase phase) {
    auto response_headers =
        std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}});
    switch (phase) {
    case EncodePhase::Headers:
      driver.callbacks_->encodeHeaders(std::move(response_headers), true, "upstream_response");
      return;
    case EncodePhase::Data: {
      driver.callbacks_->encodeHeaders(std::move(response_headers), false, "upstream_response");
      Buffer::OwnedImpl body("body");
      driver.callbacks_->encodeData(body, true);
      return;
    }
    case EncodePhase::Trailers: {
      driver.callbacks_->encodeHeaders(std::move(response_headers), false, "upstream_response");
      auto trailers = std::make_unique<TestResponseTrailerMapImpl>(
          TestResponseTrailerMapImpl{{"trailer", "value"}});
      driver.callbacks_->encodeTrailers(std::move(trailers));
      return;
    }
    }
  }

  // Mirrors the HCM, which destroys the filters as soon as it sees a downstream reset.
  void downstreamReset() {
    filter_manager_->onDownstreamReset();
    filter_manager_->destroyFilters();
  }

  RequestHeaderMapPtr request_headers_{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
};

// Guards that EncodeComplete is in IsEncodingMask so sendLocalReply() from encodeComplete() during
// encodeHeaders() sends a direct local reply and stops iteration before the next encoder filter.
TEST_F(FilterManagerEncodeLifecycleTest,
       SendLocalReplyFromEncodeCompleteInEncodeHeadersStopsIteration) {
  auto chain = setupTwoEncoderFilters();
  EXPECT_CALL(*chain.second_filter, encodeHeaders(_, _)).Times(0);

  InSequence s;
  EXPECT_CALL(*chain.first_filter, encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*chain.first_filter, encodeComplete()).WillOnce([&]() {
    chain.first_filter->callbacks_->sendLocalReply(Code::InternalServerError, "err", nullptr,
                                                   std::nullopt, "encode_complete_err");
  });
  EXPECT_CALL(*chain.second_filter, onLocalReply(_)).WillOnce(Return(LocalErrorStatus::Continue));
  EXPECT_CALL(*chain.first_filter, onLocalReply(_)).WillOnce(Return(LocalErrorStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "500"), false));
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, true));
  EXPECT_CALL(filter_manager_callbacks_, endStream()).WillOnce([this]() {
    filter_manager_->destroyFilters();
  });
  EXPECT_CALL(*chain.second_filter, onDestroy());
  EXPECT_CALL(*chain.first_filter, onDestroy());

  driveEncodeThroughPhase(*chain.driver_decoder, EncodePhase::Headers);
}

// Guards that resetStream() from encodeComplete() during encodeHeaders() aborts iteration before
// the next encoder filter and before forwarding headers downstream.
TEST_F(FilterManagerEncodeLifecycleTest, ResetFromEncodeCompleteInEncodeHeadersStopsIteration) {
  auto chain = setupTwoEncoderFilters();
  EXPECT_CALL(*chain.second_filter, encodeHeaders(_, _)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _)).Times(0);

  InSequence s;
  EXPECT_CALL(*chain.first_filter, encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*chain.first_filter, encodeComplete()).WillOnce([&]() {
    chain.first_filter->callbacks_->resetStream(StreamResetReason::LocalReset, "");
  });
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, ""))
      .WillOnce([this](StreamResetReason, absl::string_view) {
        filter_manager_->onDownstreamReset();
        filter_manager_->destroyFilters();
      });
  EXPECT_CALL(*chain.second_filter, onDestroy());
  EXPECT_CALL(*chain.first_filter, onDestroy());

  driveEncodeThroughPhase(*chain.driver_decoder, EncodePhase::Headers);
}

// Guards that graceful GOAWAY from encodeComplete() during encodeHeaders() aborts iteration before
// the next encoder filter and before forwarding headers downstream.
TEST_F(FilterManagerEncodeLifecycleTest,
       GracefulGoAwayFromEncodeCompleteInEncodeHeadersStopsIteration) {
  auto chain = setupTwoEncoderFilters();
  EXPECT_CALL(*chain.second_filter, encodeHeaders(_, _)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _)).Times(0);

  InSequence s;
  EXPECT_CALL(*chain.first_filter, encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*chain.first_filter, encodeComplete()).WillOnce([&]() {
    filter_manager_->sendGoAwayAndClose(/*graceful=*/true);
  });
  EXPECT_CALL(filter_manager_callbacks_, sendGoAwayAndClose(true));
  EXPECT_CALL(*chain.second_filter, onDestroy());
  EXPECT_CALL(*chain.first_filter, onDestroy());

  driveEncodeThroughPhase(*chain.driver_decoder, EncodePhase::Headers);
  filter_manager_->destroyFilters();
}

// Guards that resetStream() from encodeComplete() during encodeData() aborts iteration before the
// next encoder filter and before forwarding data downstream.
TEST_F(FilterManagerEncodeLifecycleTest, ResetFromEncodeCompleteInEncodeDataStopsIteration) {
  auto chain = setupTwoEncoderFilters();
  EXPECT_CALL(*chain.second_filter, encodeData(_, _)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, _)).Times(0);

  InSequence s;
  EXPECT_CALL(*chain.first_filter, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*chain.second_filter, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "200"), false));
  EXPECT_CALL(*chain.first_filter, encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*chain.first_filter, encodeComplete()).WillOnce([&]() {
    chain.first_filter->callbacks_->resetStream(StreamResetReason::LocalReset, "");
  });
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, ""))
      .WillOnce([this](StreamResetReason, absl::string_view) {
        filter_manager_->onDownstreamReset();
        filter_manager_->destroyFilters();
      });
  EXPECT_CALL(*chain.second_filter, onDestroy());
  EXPECT_CALL(*chain.first_filter, onDestroy());

  driveEncodeThroughPhase(*chain.driver_decoder, EncodePhase::Data);
}

// Guards that sendLocalReply() from encodeComplete() during encodeData() resets the stream and
// stops iteration before the next encoder filter.
TEST_F(FilterManagerEncodeLifecycleTest,
       SendLocalReplyFromEncodeCompleteInEncodeDataStopsIteration) {
  auto chain = setupTwoEncoderFilters();
  EXPECT_CALL(*chain.second_filter, encodeData(_, _)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, _)).Times(0);

  InSequence s;
  EXPECT_CALL(*chain.first_filter, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*chain.second_filter, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "200"), false));
  EXPECT_CALL(*chain.first_filter, encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*chain.first_filter, encodeComplete()).WillOnce([&]() {
    chain.first_filter->callbacks_->sendLocalReply(Code::InternalServerError, "err", nullptr,
                                                   std::nullopt, "encode_complete_err");
  });
  EXPECT_CALL(*chain.second_filter, onLocalReply(_)).WillOnce(Return(LocalErrorStatus::Continue));
  EXPECT_CALL(*chain.first_filter, onLocalReply(_)).WillOnce(Return(LocalErrorStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, ""))
      .WillOnce([this](StreamResetReason, absl::string_view) {
        filter_manager_->onDownstreamReset();
        filter_manager_->destroyFilters();
      });
  EXPECT_CALL(*chain.second_filter, onDestroy());
  EXPECT_CALL(*chain.first_filter, onDestroy());

  driveEncodeThroughPhase(*chain.driver_decoder, EncodePhase::Data);
}

// Guards that resetStream() from encodeComplete() during encodeTrailers() aborts iteration before
// the next encoder filter and before forwarding trailers downstream.
TEST_F(FilterManagerEncodeLifecycleTest, ResetFromEncodeCompleteInEncodeTrailersStopsIteration) {
  auto chain = setupTwoEncoderFilters();
  EXPECT_CALL(*chain.second_filter, encodeTrailers(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(_)).Times(0);

  InSequence s;
  EXPECT_CALL(*chain.first_filter, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*chain.second_filter, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "200"), false));
  EXPECT_CALL(*chain.first_filter, encodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::Continue));
  EXPECT_CALL(*chain.first_filter, encodeComplete()).WillOnce([&]() {
    chain.first_filter->callbacks_->resetStream(StreamResetReason::LocalReset, "");
  });
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, ""))
      .WillOnce([this](StreamResetReason, absl::string_view) {
        filter_manager_->onDownstreamReset();
        filter_manager_->destroyFilters();
      });
  EXPECT_CALL(*chain.second_filter, onDestroy());
  EXPECT_CALL(*chain.first_filter, onDestroy());

  driveEncodeThroughPhase(*chain.driver_decoder, EncodePhase::Trailers);
}

// Guards that sendLocalReply() from encodeComplete() during encodeTrailers() resets the stream and
// stops iteration before the next encoder filter.
TEST_F(FilterManagerEncodeLifecycleTest,
       SendLocalReplyFromEncodeCompleteInEncodeTrailersStopsIteration) {
  auto chain = setupTwoEncoderFilters();
  EXPECT_CALL(*chain.second_filter, encodeTrailers(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(_)).Times(0);

  InSequence s;
  EXPECT_CALL(*chain.first_filter, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*chain.second_filter, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "200"), false));
  EXPECT_CALL(*chain.first_filter, encodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::Continue));
  EXPECT_CALL(*chain.first_filter, encodeComplete()).WillOnce([&]() {
    chain.first_filter->callbacks_->sendLocalReply(Code::InternalServerError, "err", nullptr,
                                                   std::nullopt, "encode_complete_err");
  });
  EXPECT_CALL(*chain.second_filter, onLocalReply(_)).WillOnce(Return(LocalErrorStatus::Continue));
  EXPECT_CALL(*chain.first_filter, onLocalReply(_)).WillOnce(Return(LocalErrorStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, ""))
      .WillOnce([this](StreamResetReason, absl::string_view) {
        filter_manager_->onDownstreamReset();
        filter_manager_->destroyFilters();
      });
  EXPECT_CALL(*chain.second_filter, onDestroy());
  EXPECT_CALL(*chain.first_filter, onDestroy());

  driveEncodeThroughPhase(*chain.driver_decoder, EncodePhase::Trailers);
}

// Guards that synchronous filter destruction during encodeHeaders/encodeData/encodeTrailers skips
// encodeComplete().
TEST_F(FilterManagerEncodeLifecycleTest, SynchronousDestroyInEncodeSkipsEncodeComplete) {
  for (EncodePhase phase : {EncodePhase::Headers, EncodePhase::Data, EncodePhase::Trailers}) {
    auto chain = setupTwoEncoderFilters();
    EXPECT_CALL(*chain.first_filter, encodeComplete()).Times(0);
    EXPECT_CALL(*chain.second_filter, encodeComplete()).Times(0);

    InSequence s;
    if (phase == EncodePhase::Headers) {
      EXPECT_CALL(*chain.first_filter, encodeHeaders(_, true))
          .WillOnce([&](ResponseHeaderMap&, bool) {
            chain.first_filter->callbacks_->resetStream(StreamResetReason::LocalReset, "");
            return FilterHeadersStatus::StopIteration;
          });
    } else {
      EXPECT_CALL(*chain.first_filter, encodeHeaders(_, false))
          .WillOnce(Return(FilterHeadersStatus::Continue));
      EXPECT_CALL(*chain.second_filter, encodeHeaders(_, false))
          .WillOnce(Return(FilterHeadersStatus::Continue));
      EXPECT_CALL(filter_manager_callbacks_,
                  encodeHeaders(ContainsHeader(":status", "200"), false));
      if (phase == EncodePhase::Data) {
        EXPECT_CALL(*chain.first_filter, encodeData(_, true))
            .WillOnce([&](Buffer::Instance&, bool) {
              chain.first_filter->callbacks_->resetStream(StreamResetReason::LocalReset, "");
              return FilterDataStatus::StopIterationNoBuffer;
            });
      } else {
        EXPECT_CALL(*chain.first_filter, encodeTrailers(_)).WillOnce([&](ResponseTrailerMap&) {
          chain.first_filter->callbacks_->resetStream(StreamResetReason::LocalReset, "");
          return FilterTrailersStatus::StopIteration;
        });
      }
    }
    EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, ""))
        .WillOnce([this](StreamResetReason, absl::string_view) {
          filter_manager_->onDownstreamReset();
          filter_manager_->destroyFilters();
        });
    EXPECT_CALL(*chain.second_filter, onDestroy());
    EXPECT_CALL(*chain.first_filter, onDestroy());

    driveEncodeThroughPhase(*chain.driver_decoder, phase);
  }
}

TEST_F(FilterManagerEncodeLifecycleTest, EncodeCallbacksSkippedAfterDownstreamReset) {
  auto chain = setupTwoEncoderFilters();
  EXPECT_CALL(*chain.second_filter, onDestroy());
  EXPECT_CALL(*chain.first_filter, onDestroy());
  downstreamReset();

  // The strict encoder filters fail on any encode callback after onDestroy().
  EXPECT_CALL(filter_manager_callbacks_, encode1xxHeaders(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeMetadata(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, _)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, endStream()).Times(0);

  StreamDecoderFilterCallbacks& callbacks = *chain.driver_decoder->callbacks_;
  callbacks.encode1xxHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "100"}}));
  callbacks.encodeHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
      false, "upstream_response");
  callbacks.encodeMetadata(std::make_unique<MetadataMap>(MetadataMap{{"key", "value"}}));
  Buffer::OwnedImpl body("body");
  callbacks.encodeData(body, false);
  callbacks.encodeTrailers(std::make_unique<TestResponseTrailerMapImpl>(
      TestResponseTrailerMapImpl{{"trailer", "value"}}));
}

TEST_F(FilterManagerEncodeLifecycleTest, DownstreamResetInEncodeCallbackStopsIteration) {
  for (EncodePhase phase : {EncodePhase::Headers, EncodePhase::Data, EncodePhase::Trailers}) {
    auto chain = setupTwoEncoderFilters();
    // The strict second filter fails on any encode callback after onDestroy().
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, _)).Times(0);
    EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(_)).Times(0);
    EXPECT_CALL(filter_manager_callbacks_, endStream()).Times(0);
    if (phase == EncodePhase::Headers) {
      EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _)).Times(0);
    }

    InSequence s;
    if (phase == EncodePhase::Headers) {
      EXPECT_CALL(*chain.first_filter, encodeHeaders(_, true))
          .WillOnce([this](ResponseHeaderMap&, bool) {
            downstreamReset();
            return FilterHeadersStatus::Continue;
          });
    } else {
      EXPECT_CALL(*chain.first_filter, encodeHeaders(_, false))
          .WillOnce(Return(FilterHeadersStatus::Continue));
      EXPECT_CALL(*chain.second_filter, encodeHeaders(_, false))
          .WillOnce(Return(FilterHeadersStatus::Continue));
      EXPECT_CALL(filter_manager_callbacks_,
                  encodeHeaders(ContainsHeader(":status", "200"), false));
      if (phase == EncodePhase::Data) {
        EXPECT_CALL(*chain.first_filter, encodeData(_, true))
            .WillOnce([this](Buffer::Instance&, bool) {
              downstreamReset();
              return FilterDataStatus::Continue;
            });
      } else {
        EXPECT_CALL(*chain.first_filter, encodeTrailers(_)).WillOnce([this](ResponseTrailerMap&) {
          downstreamReset();
          return FilterTrailersStatus::Continue;
        });
      }
    }
    EXPECT_CALL(*chain.second_filter, onDestroy());
    EXPECT_CALL(*chain.first_filter, onDestroy());

    driveEncodeThroughPhase(*chain.driver_decoder, phase);
  }
}

TEST_F(FilterManagerEncodeLifecycleTest, DownstreamResetInEncode1xxHeadersStopsIteration) {
  auto chain = setupTwoEncoderFilters();
  EXPECT_CALL(filter_manager_callbacks_, encode1xxHeaders(_)).Times(0);

  InSequence s;
  EXPECT_CALL(*chain.first_filter, encode1xxHeaders(_)).WillOnce([this](ResponseHeaderMap&) {
    downstreamReset();
    return Filter1xxHeadersStatus::Continue;
  });
  EXPECT_CALL(*chain.second_filter, onDestroy());
  EXPECT_CALL(*chain.first_filter, onDestroy());

  chain.driver_decoder->callbacks_->encode1xxHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "100"}}));
}

TEST_F(FilterManagerEncodeLifecycleTest, DownstreamResetInEncodeMetadataStopsIteration) {
  auto chain = setupTwoEncoderFilters();
  EXPECT_CALL(filter_manager_callbacks_, encodeMetadata(_)).Times(0);

  InSequence s;
  EXPECT_CALL(*chain.first_filter, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*chain.second_filter, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "200"), false));
  EXPECT_CALL(*chain.first_filter, encodeMetadata(_)).WillOnce([this](MetadataMap&) {
    downstreamReset();
    return FilterMetadataStatus::Continue;
  });
  EXPECT_CALL(*chain.second_filter, onDestroy());
  EXPECT_CALL(*chain.first_filter, onDestroy());

  chain.driver_decoder->callbacks_->encodeHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
      false, "upstream_response");
  chain.driver_decoder->callbacks_->encodeMetadata(
      std::make_unique<MetadataMap>(MetadataMap{{"key", "value"}}));
}

// Guards that EncodeComplete is active (and EncodeHeaders/EncodeData/EncodeTrailers are cleared)
// during encodeComplete(), so addEncodedData() is rejected consistently across all encode phases.
TEST_F(FilterManagerEncodeLifecycleTest, AddEncodedDataFromEncodeCompleteTriggersEnvoyBug) {
  for (EncodePhase phase : {EncodePhase::Headers, EncodePhase::Data, EncodePhase::Trailers}) {
    initialize();
    auto encoder_filter = std::make_shared<NiceMock<MockStreamEncoderFilter>>();
    auto driver_decoder = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
    EXPECT_CALL(filter_factory_, createFilterChain(_))
        .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
          callbacks.setFilterConfigName("encoder1");
          createEncoderFilterFactoryCb(encoder_filter)(callbacks);
          callbacks.setFilterConfigName("driverDecoder");
          createDecoderFilterFactoryCb(driver_decoder)(callbacks);
          return true;
        });
    filter_manager_->createDownstreamFilterChain();
    ON_CALL(filter_manager_callbacks_, requestHeaders())
        .WillByDefault(Return(makeOptRef(*request_headers_)));
    ON_CALL(filter_manager_callbacks_, responseHeaders())
        .WillByDefault([this]() -> ResponseHeaderMapOptRef {
          return makeOptRefFromPtr(filter_manager_callbacks_.response_headers_.get());
        });
    ON_CALL(filter_manager_callbacks_, responseTrailers())
        .WillByDefault([this]() -> ResponseTrailerMapOptRef {
          return makeOptRefFromPtr(filter_manager_callbacks_.response_trailers_.get());
        });
    filter_manager_->requestHeadersInitialized();
    filter_manager_->decodeHeaders(*request_headers_, true);

    ON_CALL(*encoder_filter, encodeHeaders(_, _))
        .WillByDefault(Return(FilterHeadersStatus::Continue));
    ON_CALL(*encoder_filter, encodeData(_, _)).WillByDefault(Return(FilterDataStatus::Continue));
    ON_CALL(*encoder_filter, encodeTrailers(_))
        .WillByDefault(Return(FilterTrailersStatus::Continue));
    bool encode_complete_called = false;
    ON_CALL(*encoder_filter, encodeComplete()).WillByDefault([&]() {
      encode_complete_called = true;
      Buffer::OwnedImpl extra("extra");
      EXPECT_ENVOY_BUG(encoder_filter->callbacks_->addEncodedData(extra, false),
                       "Invalid response data");
    });

    driveEncodeThroughPhase(*driver_decoder, phase);
    EXPECT_TRUE(encode_complete_called);
    filter_manager_->destroyFilters();
  }
}

// Guards that forwardResponseTrailers() does not re-enter encodeTrailers() while EncodeComplete is
// active (e.g., when encodeComplete() injects data), so the next filter receives trailers and
// encodeComplete() exactly once after the earlier filter's encodeComplete() returns.
TEST_F(FilterManagerEncodeLifecycleTest, ForwardResponseTrailersSkippedDuringEncodeComplete) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.filter_manager_forward_held_trailers", "true"}});
  auto chain = setupTwoEncoderFilters();
  bool first_filter_complete_finished = false;

  InSequence s;
  EXPECT_CALL(*chain.first_filter, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*chain.second_filter, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "200"), false));
  EXPECT_CALL(*chain.first_filter, encodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::Continue));
  EXPECT_CALL(*chain.first_filter, encodeComplete()).WillOnce([&]() {
    Buffer::OwnedImpl extra("extra");
    chain.first_filter->callbacks_->injectEncodedDataToFilterChain(extra, false);
    first_filter_complete_finished = true;
  });
  EXPECT_CALL(*chain.second_filter, encodeData(_, false))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false));
  EXPECT_CALL(*chain.second_filter, encodeTrailers(_)).WillOnce([&](ResponseTrailerMap&) {
    EXPECT_TRUE(first_filter_complete_finished);
    return FilterTrailersStatus::Continue;
  });
  EXPECT_CALL(*chain.second_filter, encodeComplete());
  EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(_));
  EXPECT_CALL(filter_manager_callbacks_, endStream());
  EXPECT_CALL(*chain.second_filter, onDestroy());
  EXPECT_CALL(*chain.first_filter, onDestroy());

  driveEncodeThroughPhase(*chain.driver_decoder, EncodePhase::Trailers);
  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, InjectedDecodedDataKeepsStreamEndStream) {
  // The legacy flag would rewrite the stream-level flag; the positional marker ignores it.
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.ext_proc_inject_data_with_state_update", "true"}});
  initializeChain(true);
  records_[1].decode_data = [](Buffer::Instance& data, bool) {
    data.drain(data.length());
    return FilterDataStatus::StopIterationNoBuffer;
  };

  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);
  EXPECT_TRUE(filter_manager_->decoderObservedEndStream());

  Buffer::OwnedImpl chunk1("a1");
  filters_[1]->decoder_callbacks_->injectDecodedDataToFilterChain(chunk1, false);
  EXPECT_TRUE(filter_manager_->decoderObservedEndStream());
  Buffer::OwnedImpl chunk2("a2");
  filters_[1]->decoder_callbacks_->injectDecodedDataToFilterChain(chunk2, true);
  EXPECT_TRUE(filter_manager_->decoderObservedEndStream());
  EXPECT_EQ((Chunks{{"a1", false}, {"a2", true}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

class FilterManagerTrailersTest : public FilterManagerTest {
public:
  using Chunks = std::vector<std::pair<std::string, bool>>;

  struct FilterRecord {
    std::function<FilterHeadersStatus(bool)> decode_headers = [](bool) {
      return FilterHeadersStatus::Continue;
    };
    std::function<FilterDataStatus(Buffer::Instance&, bool)> decode_data =
        [](Buffer::Instance&, bool) { return FilterDataStatus::Continue; };
    std::function<FilterTrailersStatus()> decode_trailers = [] {
      return FilterTrailersStatus::Continue;
    };
    std::function<FilterHeadersStatus(bool)> encode_headers = [](bool) {
      return FilterHeadersStatus::Continue;
    };
    std::function<FilterDataStatus(Buffer::Instance&, bool)> encode_data =
        [](Buffer::Instance&, bool) { return FilterDataStatus::Continue; };
    std::function<FilterTrailersStatus()> encode_trailers = [] {
      return FilterTrailersStatus::Continue;
    };
    std::vector<bool> decoded_headers;
    Chunks decoded_data;
    int decoded_trailers{};
    std::vector<bool> encoded_headers;
    Chunks encoded_data;
    int encoded_trailers{};
  };

  void initializeChain(bool forward_held_trailers) {
    scoped_runtime_.mergeValues({{"envoy.reloadable_features.filter_manager_forward_held_trailers",
                                  forward_held_trailers ? "true" : "false"}});
    initialize();

    // The last filter consumes the request body, as the router does.
    records_[2].decode_data = [](Buffer::Instance& data, bool) {
      data.drain(data.length());
      return FilterDataStatus::Continue;
    };
    for (size_t i = 0; i < filters_.size(); i++) {
      filters_[i] = std::make_shared<NiceMock<MockStreamFilter>>();
      FilterRecord& record = records_[i];
      ON_CALL(*filters_[i], decodeHeaders(_, _))
          .WillByDefault(Invoke([&record](RequestHeaderMap&, bool end_stream) {
            record.decoded_headers.push_back(end_stream);
            return record.decode_headers(end_stream);
          }));
      ON_CALL(*filters_[i], decodeData(_, _))
          .WillByDefault(Invoke([&record](Buffer::Instance& data, bool end_stream) {
            record.decoded_data.emplace_back(data.toString(), end_stream);
            return record.decode_data(data, end_stream);
          }));
      ON_CALL(*filters_[i], decodeTrailers(_)).WillByDefault(Invoke([&record](RequestTrailerMap&) {
        record.decoded_trailers++;
        return record.decode_trailers();
      }));
      ON_CALL(*filters_[i], encodeHeaders(_, _))
          .WillByDefault(Invoke([&record](ResponseHeaderMap&, bool end_stream) {
            record.encoded_headers.push_back(end_stream);
            return record.encode_headers(end_stream);
          }));
      ON_CALL(*filters_[i], encodeData(_, _))
          .WillByDefault(Invoke([&record](Buffer::Instance& data, bool end_stream) {
            record.encoded_data.emplace_back(data.toString(), end_stream);
            return record.encode_data(data, end_stream);
          }));
      ON_CALL(*filters_[i], encodeTrailers(_)).WillByDefault(Invoke([&record](ResponseTrailerMap&) {
        record.encoded_trailers++;
        return record.encode_trailers();
      }));
    }

    EXPECT_CALL(filter_factory_, createFilterChain(_))
        .WillRepeatedly(Invoke([this](FilterChainFactoryCallbacks& callbacks) -> bool {
          // The filter manager keeps a view of the name, so it must outlive the stream.
          constexpr std::array<absl::string_view, 3> names{"filter0", "filter1", "filter2"};
          for (size_t i = 0; i < filters_.size(); i++) {
            callbacks.setFilterConfigName(names[i]);
            createStreamFilterFactoryCb(filters_[i])(callbacks);
          }
          return true;
        }));

    ON_CALL(filter_manager_callbacks_, requestHeaders())
        .WillByDefault(Return(makeOptRef(*request_headers_)));
    ON_CALL(filter_manager_callbacks_, requestTrailers())
        .WillByDefault(Invoke([this]() -> RequestTrailerMapOptRef {
          return makeOptRefFromPtr(request_trailers_.get());
        }));
    ON_CALL(filter_manager_callbacks_, setRequestTrailers(_))
        .WillByDefault(Invoke(
            [this](RequestTrailerMapPtr&& trailers) { request_trailers_ = std::move(trailers); }));
    ON_CALL(filter_manager_callbacks_, encodeHeaders(_, _))
        .WillByDefault(Invoke(
            [this](ResponseHeaderMap&, bool end_stream) { sent_headers_.push_back(end_stream); }));
    ON_CALL(filter_manager_callbacks_, encodeData(_, _))
        .WillByDefault(Invoke([this](Buffer::Instance& data, bool end_stream) {
          sent_data_.emplace_back(data.toString(), end_stream);
          data.drain(data.length());
        }));
    ON_CALL(filter_manager_callbacks_, encodeTrailers(_))
        .WillByDefault(Invoke([this](ResponseTrailerMap&) { sent_trailers_++; }));

    filter_manager_->createDownstreamFilterChain();
    filter_manager_->requestHeadersInitialized();
  }

  void decodeData(absl::string_view body, bool end_stream) {
    Buffer::OwnedImpl data(body);
    filter_manager_->decodeData(data, end_stream);
  }

  void decodeTrailers() {
    request_trailers_ = std::make_unique<TestRequestTrailerMapImpl>(
        TestRequestTrailerMapImpl{{"trailer", "value"}});
    filter_manager_->decodeTrailers(*request_trailers_);
  }

  // The response is originated by the last decoder filter, i.e. the first encoder filter.
  void encodeHeaders(bool end_stream) {
    filters_[2]->decoder_callbacks_->encodeHeaders(
        std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
        end_stream, "details");
  }

  void encodeData(absl::string_view body, bool end_stream) {
    Buffer::OwnedImpl data(body);
    filters_[2]->decoder_callbacks_->encodeData(data, end_stream);
  }

  void encodeTrailers() {
    filters_[2]->decoder_callbacks_->encodeTrailers(std::make_unique<TestResponseTrailerMapImpl>(
        TestResponseTrailerMapImpl{{"trailer", "value"}}));
  }

  TestScopedRuntime scoped_runtime_;
  std::array<std::shared_ptr<MockStreamFilter>, 3> filters_;
  std::array<FilterRecord, 3> records_;
  RequestHeaderMapPtr request_headers_{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "POST"}}};
  RequestTrailerMapPtr request_trailers_;
  std::vector<bool> sent_headers_;
  Chunks sent_data_;
  int sent_trailers_{};
};

TEST_F(FilterManagerTrailersTest, RequestTrailersHeldByEarlierFilterAreNotForwardedEarly) {
  initializeChain(true);
  records_[0].decode_trailers = [] { return FilterTrailersStatus::StopIteration; };
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  records_[1].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };

  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", false);
  decodeTrailers();

  // Trailers are held by filter 0, so filter 1 forwards only its data.
  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"aaa", false}}), records_[2].decoded_data);
  EXPECT_EQ(0, records_[1].decoded_trailers);
  EXPECT_EQ(0, records_[2].decoded_trailers);

  filters_[0]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ(1, records_[1].decoded_trailers);
  EXPECT_EQ(1, records_[2].decoded_trailers);
  // Filter 0 replays the drained shared buffer as an empty frame before the trailers.
  EXPECT_EQ((Chunks{{"aaa", false}, {"", false}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, RequestTrailersReachingStoppedFilterAreForwardedOnResume) {
  initializeChain(true);
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  records_[1].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };
  records_[1].decode_trailers = [] { return FilterTrailersStatus::StopIteration; };

  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", false);
  decodeTrailers();
  EXPECT_EQ(1, records_[1].decoded_trailers);

  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"aaa", false}}), records_[2].decoded_data);
  EXPECT_EQ(1, records_[2].decoded_trailers);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, ResponseTrailersHeldByEarlierFilterAreNotForwardedEarly) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  records_[2].encode_trailers = [] { return FilterTrailersStatus::StopIteration; };
  records_[1].encode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  records_[1].encode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };

  encodeHeaders(false);
  encodeData("aaa", false);
  encodeTrailers();

  filters_[1]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ((Chunks{{"aaa", false}}), sent_data_);
  EXPECT_EQ(0, records_[1].encoded_trailers);
  EXPECT_EQ(0, sent_trailers_);

  filters_[2]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ(1, records_[1].encoded_trailers);
  EXPECT_EQ(1, sent_trailers_);
  // Filter 2 replays the drained shared buffer as an empty frame before the trailers.
  EXPECT_EQ((Chunks{{"aaa", false}, {"", false}}), sent_data_);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, RequestTrailersAddedBeforeStopAllFilterAreForwarded) {
  initializeChain(true);
  records_[0].decode_data = [this](Buffer::Instance&, bool end_stream) {
    if (end_stream) {
      filters_[0]->decoder_callbacks_->addDecodedTrailers().addCopy(LowerCaseString("added"), "1");
    }
    return FilterDataStatus::Continue;
  };
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopAllIterationAndBuffer; };

  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);
  EXPECT_EQ(0, records_[1].decoded_trailers);

  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"aaa", false}}), records_[2].decoded_data);
  EXPECT_EQ(1, records_[1].decoded_trailers);
  EXPECT_EQ(1, records_[2].decoded_trailers);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, ResponseTrailersAddedBeforeStoppedFilterAreForwarded) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  records_[2].encode_data = [this](Buffer::Instance&, bool end_stream) {
    if (end_stream) {
      filters_[2]->encoder_callbacks_->addEncodedTrailers().addCopy(LowerCaseString("added"), "1");
    }
    return FilterDataStatus::Continue;
  };
  records_[1].encode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };
  records_[1].encode_trailers = [] { return FilterTrailersStatus::StopIteration; };

  encodeHeaders(false);
  encodeData("aaa", true);
  // Filter 1 gets the trailers while it holds the data.
  EXPECT_EQ(1, records_[1].encoded_trailers);
  EXPECT_EQ(0, sent_trailers_);

  filters_[1]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ((Chunks{{"aaa", false}}), sent_data_);
  EXPECT_EQ(1, records_[0].encoded_trailers);
  EXPECT_EQ(1, sent_trailers_);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, ResponseTrailersAddedBeforeStopAllFilterAreForwarded) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  records_[2].encode_data = [this](Buffer::Instance&, bool end_stream) {
    if (end_stream) {
      filters_[2]->encoder_callbacks_->addEncodedTrailers().addCopy(LowerCaseString("added"), "1");
    }
    return FilterDataStatus::Continue;
  };
  records_[1].encode_headers = [](bool) { return FilterHeadersStatus::StopAllIterationAndBuffer; };

  encodeHeaders(false);
  encodeData("aaa", true);
  EXPECT_EQ(0, records_[1].encoded_trailers);

  filters_[1]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ((Chunks{{"aaa", false}}), sent_data_);
  EXPECT_EQ(1, records_[1].encoded_trailers);
  EXPECT_EQ(1, sent_trailers_);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, RequestTrailersAddedByFilterContinuingOnDataAreDecodedOnce) {
  initializeChain(true);
  records_[0].decode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  records_[0].decode_data = [this](Buffer::Instance&, bool) {
    filters_[0]->decoder_callbacks_->addDecodedTrailers().addCopy(LowerCaseString("added"), "1");
    return FilterDataStatus::Continue;
  };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);

  EXPECT_EQ((Chunks{{"aaa", false}}), records_[1].decoded_data);
  EXPECT_EQ(1, records_[1].decoded_trailers);
  EXPECT_EQ(1, records_[2].decoded_trailers);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, RequestTrailersAddedByStoppingFilterFollowItsData) {
  initializeChain(true);
  records_[0].decode_data = [this](Buffer::Instance&, bool) {
    filters_[0]->decoder_callbacks_->addDecodedTrailers().addCopy(LowerCaseString("added"), "1");
    return FilterDataStatus::StopIterationAndBuffer;
  };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);
  EXPECT_TRUE(records_[1].decoded_data.empty());
  EXPECT_EQ(0, records_[1].decoded_trailers);

  filters_[0]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"aaa", false}}), records_[2].decoded_data);
  EXPECT_EQ(1, records_[1].decoded_trailers);
  EXPECT_EQ(1, records_[2].decoded_trailers);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, ResponseTrailersAddedByStoppingFilterFollowItsData) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  records_[2].encode_data = [this](Buffer::Instance&, bool) {
    filters_[2]->encoder_callbacks_->addEncodedTrailers().addCopy(LowerCaseString("added"), "1");
    return FilterDataStatus::StopIterationAndBuffer;
  };
  encodeHeaders(false);
  encodeData("aaa", true);
  EXPECT_TRUE(sent_data_.empty());
  EXPECT_EQ(0, records_[1].encoded_trailers);

  filters_[2]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ((Chunks{{"aaa", false}}), sent_data_);
  EXPECT_EQ(1, records_[1].encoded_trailers);
  EXPECT_EQ(1, sent_trailers_);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, ResponseTrailersAddedByFilterContinuingOnDataAreEncodedOnce) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  records_[2].encode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  records_[2].encode_data = [this](Buffer::Instance&, bool) {
    filters_[2]->encoder_callbacks_->addEncodedTrailers().addCopy(LowerCaseString("added"), "1");
    return FilterDataStatus::Continue;
  };
  encodeHeaders(false);
  encodeData("aaa", true);

  EXPECT_EQ((Chunks{{"aaa", false}}), sent_data_);
  EXPECT_EQ(1, records_[1].encoded_trailers);
  EXPECT_EQ(1, sent_trailers_);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, RequestTrailersAddedBeforeStoppedFilterReachIt) {
  initializeChain(true);
  records_[0].decode_data = [this](Buffer::Instance&, bool) {
    filters_[0]->decoder_callbacks_->addDecodedTrailers().addCopy(LowerCaseString("added"), "1");
    return FilterDataStatus::Continue;
  };
  records_[1].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };
  records_[1].decode_trailers = [] { return FilterTrailersStatus::StopIteration; };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);
  // Filter 1 gets the trailers while it holds the data.
  EXPECT_EQ(1, records_[1].decoded_trailers);
  EXPECT_EQ(0, records_[2].decoded_trailers);

  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"aaa", false}}), records_[2].decoded_data);
  EXPECT_EQ(1, records_[2].decoded_trailers);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, RequestTrailersAddedBeforeFilterContinuingOnDataAreDecodedOnce) {
  initializeChain(true);
  records_[0].decode_data = [this](Buffer::Instance&, bool) {
    filters_[0]->decoder_callbacks_->addDecodedTrailers().addCopy(LowerCaseString("added"), "1");
    return FilterDataStatus::Continue;
  };
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);

  EXPECT_EQ(1, records_[1].decoded_trailers);
  EXPECT_EQ((Chunks{{"aaa", false}}), records_[2].decoded_data);
  EXPECT_EQ(1, records_[2].decoded_trailers);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, ResponseTrailersAddedBeforeFilterContinuingOnDataAreEncodedOnce) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  records_[2].encode_data = [this](Buffer::Instance&, bool) {
    filters_[2]->encoder_callbacks_->addEncodedTrailers().addCopy(LowerCaseString("added"), "1");
    return FilterDataStatus::Continue;
  };
  records_[1].encode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  encodeHeaders(false);
  encodeData("aaa", true);

  // Without the guard, filter 1 never receives these trailers.
  EXPECT_EQ(1, records_[1].encoded_trailers);
  EXPECT_EQ(1, records_[0].encoded_trailers);
  EXPECT_EQ((Chunks{{"aaa", false}}), sent_data_);
  EXPECT_EQ(1, sent_trailers_);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, RequestTrailersAddedBeforeStopAllFilterWaitForItToResume) {
  initializeChain(true);
  records_[0].decode_data = [this](Buffer::Instance&, bool) {
    filters_[0]->decoder_callbacks_->addDecodedTrailers().addCopy(LowerCaseString("added"), "1");
    return FilterDataStatus::Continue;
  };
  records_[2].decode_headers = [](bool) { return FilterHeadersStatus::StopAllIterationAndBuffer; };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);
  EXPECT_EQ(0, records_[1].decoded_trailers);
  EXPECT_EQ(0, records_[2].decoded_trailers);

  // Filter 1 gets the trailers too, after its data.
  filters_[2]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"aaa", false}}), records_[2].decoded_data);
  EXPECT_EQ(1, records_[1].decoded_trailers);
  EXPECT_EQ(1, records_[2].decoded_trailers);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, ResponseTrailersAddedBeforeStopAllFilterWaitForItToResume) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  records_[2].encode_data = [this](Buffer::Instance&, bool) {
    filters_[2]->encoder_callbacks_->addEncodedTrailers().addCopy(LowerCaseString("added"), "1");
    return FilterDataStatus::Continue;
  };
  records_[0].encode_headers = [](bool) { return FilterHeadersStatus::StopAllIterationAndBuffer; };
  encodeHeaders(false);
  encodeData("aaa", true);
  EXPECT_EQ(0, records_[1].encoded_trailers);
  EXPECT_EQ(0, records_[0].encoded_trailers);
  EXPECT_EQ(0, sent_trailers_);

  // Filter 1 gets the trailers too, after its data.
  filters_[0]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ(1, records_[1].encoded_trailers);
  EXPECT_EQ((Chunks{{"aaa", false}}), sent_data_);
  EXPECT_EQ(1, records_[0].encoded_trailers);
  EXPECT_EQ(1, sent_trailers_);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest,
       ResponseTrailersAddedBeforeStoppedFilterNeverReachItWithoutGuard) {
  initializeChain(false);
  filter_manager_->decodeHeaders(*request_headers_, true);
  records_[2].encode_data = [this](Buffer::Instance&, bool) {
    filters_[2]->encoder_callbacks_->addEncodedTrailers().addCopy(LowerCaseString("added"), "1");
    return FilterDataStatus::Continue;
  };
  records_[1].encode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };
  encodeHeaders(false);
  encodeData("aaa", true);
  // Filter 1 never gets the trailers; they are sent from the filter after it on resume.
  EXPECT_EQ(0, records_[1].encoded_trailers);

  filters_[1]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ(0, records_[1].encoded_trailers);
  EXPECT_EQ((Chunks{{"aaa", false}}), sent_data_);
  EXPECT_EQ(1, sent_trailers_);

  filter_manager_->destroyFilters();
}

enum class TrailersDirection { Request, Response };

enum class TrailersAddPhase { None, Data, StoppingData, HeaderOnlyHeaders };

enum class TrailersStopKind {
  None,
  BufferData,
  ContinueOnData,
  StopAll,
  StopTrailers,
  // Stops all iteration on headers, buffers the data on resume, and continues on trailers.
  StopAllThenBufferData,
};

struct TrailersCase {
  TrailersDirection direction;
  TrailersAddPhase add_phase;
  // Position in data-flow order of the filter adding the trailers, ignored for None.
  int adder;
  TrailersStopKind stop_kind;
  // Position in data-flow order of the filter stopping, after the adder.
  int stopper;
};

std::string trailersCaseName(const testing::TestParamInfo<TrailersCase>& info) {
  constexpr std::array<absl::string_view, 4> phases{"CodecTrailers", "AddInData",
                                                    "AddInStoppingData", "AddInHeaderOnly"};
  constexpr std::array<absl::string_view, 6> kinds{
      "NoStop", "BufferData", "ContinueOnData", "StopAll", "StopTrailers", "StopAllThenBufferData"};
  const TrailersCase& c = info.param;
  return absl::StrCat(c.direction == TrailersDirection::Request ? "Request" : "Response",
                      phases[static_cast<int>(c.add_phase)],
                      c.add_phase == TrailersAddPhase::None ? "" : absl::StrCat("At", c.adder),
                      kinds[static_cast<int>(c.stop_kind)],
                      c.stop_kind == TrailersStopKind::None ? "" : absl::StrCat("At", c.stopper));
}

std::vector<TrailersCase> allTrailersCases() {
  std::vector<TrailersCase> cases;
  for (TrailersDirection direction : {TrailersDirection::Request, TrailersDirection::Response}) {
    for (TrailersAddPhase phase :
         {TrailersAddPhase::None, TrailersAddPhase::Data, TrailersAddPhase::StoppingData,
          TrailersAddPhase::HeaderOnlyHeaders}) {
      for (int adder = 0; adder < 3; adder++) {
        if (phase == TrailersAddPhase::None && adder > 0) {
          break;
        }
        cases.push_back({direction, phase, adder, TrailersStopKind::None, 0});
        for (TrailersStopKind kind :
             {TrailersStopKind::BufferData, TrailersStopKind::ContinueOnData,
              TrailersStopKind::StopAll, TrailersStopKind::StopTrailers,
              TrailersStopKind::StopAllThenBufferData}) {
          // Codec trailers can be stopped anywhere; added trailers only after the adder.
          for (int stopper = phase == TrailersAddPhase::None ? 0 : adder + 1; stopper < 3;
               stopper++) {
            cases.push_back({direction, phase, adder, kind, stopper});
          }
        }
      }
    }
  }
  return cases;
}

class FilterManagerTrailersInvariantTest : public FilterManagerTrailersTest,
                                           public testing::WithParamInterface<TrailersCase> {
public:
  bool request() const { return GetParam().direction == TrailersDirection::Request; }
  // Filter index at a position in data-flow order.
  size_t filterAt(int position) const { return request() ? position : 2 - position; }

  void log(size_t filter, absl::string_view event) {
    events_[filter].push_back(std::string(event));
  }

  void configureAdder() {
    const TrailersCase& c = GetParam();
    if (c.add_phase == TrailersAddPhase::None) {
      return;
    }
    const size_t i = filterAt(c.adder);
    const bool stops = c.add_phase == TrailersAddPhase::StoppingData;
    if (c.add_phase == TrailersAddPhase::HeaderOnlyHeaders) {
      auto add = [this, i](bool end_stream) {
        Buffer::OwnedImpl body("aaa");
        if (request()) {
          filters_[i]->decoder_callbacks_->addDecodedData(body, false);
          filters_[i]->decoder_callbacks_->addDecodedTrailers().addCopy(LowerCaseString("a"), "1");
        } else {
          filters_[i]->encoder_callbacks_->addEncodedData(body, false);
          filters_[i]->encoder_callbacks_->addEncodedTrailers().addCopy(LowerCaseString("a"), "1");
        }
        EXPECT_TRUE(end_stream);
        return FilterHeadersStatus::Continue;
      };
      (request() ? records_[i].decode_headers : records_[i].encode_headers) = add;
      return;
    }
    auto add = [this, i, stops](Buffer::Instance&, bool end_stream) {
      if (end_stream) {
        if (request()) {
          filters_[i]->decoder_callbacks_->addDecodedTrailers().addCopy(LowerCaseString("a"), "1");
        } else {
          filters_[i]->encoder_callbacks_->addEncodedTrailers().addCopy(LowerCaseString("a"), "1");
        }
      }
      return stops ? FilterDataStatus::StopIterationAndBuffer : FilterDataStatus::Continue;
    };
    (request() ? records_[i].decode_data : records_[i].encode_data) = add;
  }

  void configureStopper() {
    const TrailersCase& c = GetParam();
    const size_t i = filterAt(c.stopper);
    auto& headers = request() ? records_[i].decode_headers : records_[i].encode_headers;
    auto& data = request() ? records_[i].decode_data : records_[i].encode_data;
    auto& trailers = request() ? records_[i].decode_trailers : records_[i].encode_trailers;
    switch (c.stop_kind) {
    case TrailersStopKind::None:
      break;
    case TrailersStopKind::BufferData:
      data = [](Buffer::Instance&, bool) { return FilterDataStatus::StopIterationAndBuffer; };
      break;
    case TrailersStopKind::ContinueOnData:
      headers = [](bool) { return FilterHeadersStatus::StopIteration; };
      data = [](Buffer::Instance&, bool) { return FilterDataStatus::Continue; };
      break;
    case TrailersStopKind::StopAll:
      headers = [](bool) { return FilterHeadersStatus::StopAllIterationAndBuffer; };
      break;
    case TrailersStopKind::StopTrailers:
      trailers = [] { return FilterTrailersStatus::StopIteration; };
      break;
    case TrailersStopKind::StopAllThenBufferData:
      headers = [](bool) { return FilterHeadersStatus::StopAllIterationAndBuffer; };
      data = [](Buffer::Instance&, bool) { return FilterDataStatus::StopIterationAndBuffer; };
      break;
    }
  }

  // Resumes the filter unless it already resumed on its own, e.g. by continuing on trailers.
  void resume(size_t i) {
    if (request()) {
      auto* filter = dynamic_cast<ActiveStreamDecoderFilter*>(filters_[i]->decoder_callbacks_);
      if (!filter->canIterate()) {
        filters_[i]->decoder_callbacks_->continueDecoding();
      }
    } else {
      auto* filter = dynamic_cast<ActiveStreamEncoderFilter*>(filters_[i]->encoder_callbacks_);
      if (!filter->canIterate()) {
        filters_[i]->encoder_callbacks_->continueEncoding();
      }
    }
  }

  void run() {
    const TrailersCase& c = GetParam();
    initializeChain(true);
    configureAdder();
    configureStopper();
    // The terminal request filter drains the body; the codec is the response sink.
    for (size_t i = 0; i < 3; i++) {
      auto log_data = [this, i](std::function<FilterDataStatus(Buffer::Instance&, bool)>& f) {
        f = [this, i, inner = f](Buffer::Instance& data, bool end_stream) {
          log(i, absl::StrCat("data:", data.toString(), end_stream ? ":end" : ""));
          return inner(data, end_stream);
        };
      };
      auto log_trailers = [this, i](std::function<FilterTrailersStatus()>& f) {
        f = [this, i, inner = f] {
          log(i, "trailers");
          return inner();
        };
      };
      log_data(request() ? records_[i].decode_data : records_[i].encode_data);
      log_trailers(request() ? records_[i].decode_trailers : records_[i].encode_trailers);
    }
    ON_CALL(filter_manager_callbacks_, encodeData(_, _))
        .WillByDefault(Invoke([this](Buffer::Instance& data, bool end_stream) {
          log(3, absl::StrCat("data:", data.toString(), end_stream ? ":end" : ""));
          data.drain(data.length());
        }));
    ON_CALL(filter_manager_callbacks_, encodeTrailers(_))
        .WillByDefault(Invoke([this](ResponseTrailerMap&) { log(3, "trailers"); }));

    const bool header_only = c.add_phase == TrailersAddPhase::HeaderOnlyHeaders;
    if (request()) {
      filter_manager_->decodeHeaders(*request_headers_, header_only);
      if (!header_only) {
        decodeData("aaa", c.add_phase != TrailersAddPhase::None);
        if (c.add_phase == TrailersAddPhase::None) {
          decodeTrailers();
        }
      }
    } else {
      filter_manager_->decodeHeaders(*request_headers_, true);
      encodeHeaders(header_only);
      if (!header_only) {
        encodeData("aaa", c.add_phase != TrailersAddPhase::None);
        if (c.add_phase == TrailersAddPhase::None) {
          encodeTrailers();
        }
      }
    }
    // Resume whatever stopped, the adder first.
    if (c.add_phase == TrailersAddPhase::StoppingData) {
      resume(filterAt(c.adder));
    }
    if (c.stop_kind == TrailersStopKind::BufferData) {
      // A filter that buffers until the end of the stream resumes only once the trailers reach it.
      const size_t i = filterAt(c.stopper);
      EXPECT_TRUE(request()
                      ? dynamic_cast<ActiveStreamDecoderFilter*>(filters_[i]->decoder_callbacks_)
                            ->canIterate()
                      : dynamic_cast<ActiveStreamEncoderFilter*>(filters_[i]->encoder_callbacks_)
                            ->canIterate());
    } else if (c.stop_kind != TrailersStopKind::None &&
               c.stop_kind != TrailersStopKind::ContinueOnData) {
      resume(filterAt(c.stopper));
    }

    verify();
    filter_manager_->destroyFilters();
  }

  // Every filter the trailers pass through, and the response sink, sees the whole body exactly
  // once, never with end_stream, and then the trailers exactly once.
  void verifyReceiver(size_t receiver, bool saw_body) {
    SCOPED_TRACE(receiver == 3 ? std::string("codec") : absl::StrCat("filter", receiver));
    const std::vector<std::string>& events = events_[receiver];
    std::string body;
    int trailers = 0;
    for (const std::string& event : events) {
      if (event == "trailers") {
        trailers++;
        continue;
      }
      EXPECT_EQ(0, trailers) << "data after trailers: " << absl::StrJoin(events, ",");
      EXPECT_FALSE(absl::EndsWith(event, ":end")) << absl::StrJoin(events, ",");
      body += event.substr(5);
    }
    EXPECT_EQ(saw_body ? "aaa" : "", body) << absl::StrJoin(events, ",");
    EXPECT_EQ(1, trailers) << absl::StrJoin(events, ",");
  }

  void verify() {
    const TrailersCase& c = GetParam();
    const int first = c.add_phase == TrailersAddPhase::None ? 0 : c.adder + 1;
    for (int position = first; position < 3; position++) {
      verifyReceiver(filterAt(position), true);
    }
    if (!request()) {
      verifyReceiver(3, true);
    }
    // The adder never receives its own trailers, nor do the filters before it.
    for (int position = 0; position < first; position++) {
      EXPECT_EQ(0, std::count(events_[filterAt(position)].begin(),
                              events_[filterAt(position)].end(), "trailers"));
    }
  }

  std::array<std::vector<std::string>, 4> events_;
};

INSTANTIATE_TEST_SUITE_P(AllCases, FilterManagerTrailersInvariantTest,
                         testing::ValuesIn(allTrailersCases()), trailersCaseName);

TEST_P(FilterManagerTrailersInvariantTest, TrailersFollowDataExactlyOnce) { run(); }

TEST_F(FilterManagerTrailersTest, RequestTrailersAddedByResumedFilterWaitForLastStopAll) {
  initializeChain(true);
  // Filter 0 buffers the body, then adds trailers and resumes on the last frame.
  records_[0].decode_data = [this](Buffer::Instance&, bool end_stream) {
    if (!end_stream) {
      return FilterDataStatus::StopIterationAndBuffer;
    }
    filters_[0]->decoder_callbacks_->addDecodedTrailers().addCopy(LowerCaseString("added"), "1");
    return FilterDataStatus::Continue;
  };
  records_[2].decode_headers = [](bool) { return FilterHeadersStatus::StopAllIterationAndBuffer; };

  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", false);
  decodeData("bbb", true);
  EXPECT_EQ(1, records_[1].decoded_trailers);
  // The trailers stay parked at the stopped filter.
  EXPECT_TRUE(records_[2].decoded_data.empty());
  EXPECT_EQ(0, records_[2].decoded_trailers);

  filters_[2]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"aaabbb", false}}), records_[2].decoded_data);
  EXPECT_EQ(1, records_[2].decoded_trailers);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, ResponseTrailersAddedByResumedFilterWaitForStopAll) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  // Filter 2 is the first encoder filter: it buffers the body, then adds trailers and resumes on
  // the last frame.
  records_[2].encode_data = [this](Buffer::Instance&, bool end_stream) {
    if (!end_stream) {
      return FilterDataStatus::StopIterationAndBuffer;
    }
    filters_[2]->encoder_callbacks_->addEncodedTrailers().addCopy(LowerCaseString("added"), "1");
    return FilterDataStatus::Continue;
  };
  records_[1].encode_headers = [](bool) { return FilterHeadersStatus::StopAllIterationAndBuffer; };

  encodeHeaders(false);
  encodeData("aaa", false);
  encodeData("bbb", true);
  // Nothing passes the stopped filter, the trailers included.
  EXPECT_TRUE(sent_headers_.empty());
  EXPECT_EQ(0, records_[1].encoded_trailers);
  EXPECT_EQ(0, records_[0].encoded_trailers);
  EXPECT_EQ(0, sent_trailers_);

  filters_[1]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ((std::vector<bool>{false}), sent_headers_);
  EXPECT_EQ((Chunks{{"aaabbb", false}}), sent_data_);
  EXPECT_EQ(1, records_[1].encoded_trailers);
  EXPECT_EQ(1, records_[0].encoded_trailers);
  EXPECT_EQ(1, sent_trailers_);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, ResponseTrailersHeldAtStopAllFilterReachItOnceAfterResume) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  records_[1].encode_headers = [](bool) { return FilterHeadersStatus::StopAllIterationAndBuffer; };
  // On resume, filter 1 buffers the replayed data and stops on the trailers.
  records_[1].encode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };
  records_[1].encode_trailers = [] { return FilterTrailersStatus::StopIteration; };

  encodeHeaders(false);
  encodeData("aaa", false);
  encodeTrailers();
  EXPECT_EQ(0, records_[1].encoded_trailers);

  filters_[1]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ(1, records_[1].encoded_trailers);
  EXPECT_TRUE(sent_data_.empty());
  EXPECT_EQ(0, sent_trailers_);

  filters_[1]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ((Chunks{{"aaa", false}}), sent_data_);
  EXPECT_EQ(1, records_[1].encoded_trailers);
  EXPECT_EQ(1, records_[0].encoded_trailers);
  EXPECT_EQ(1, sent_trailers_);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, ResponseTrailersNotForwardedAfterTooLargeReplyEndsStream) {
  initializeChain(true);
  filters_[0]->decoder_callbacks_->setBufferLimit(2);
  filter_manager_->decodeHeaders(*request_headers_, true);
  records_[2].encode_data = [this](Buffer::Instance&, bool end_stream) {
    if (end_stream) {
      filters_[2]->encoder_callbacks_->addEncodedTrailers().addCopy(LowerCaseString("added"), "1");
    }
    return FilterDataStatus::Continue;
  };
  records_[1].encode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  records_[1].encode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };

  encodeHeaders(false);
  // The 500 goes straight to the codec and ends the stream, which destroys the filters as on
  // HTTP/1.
  EXPECT_CALL(filter_manager_callbacks_, onResponseDataTooLarge());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "500"), _));
  EXPECT_CALL(filter_manager_callbacks_, endStream()).WillOnce([this] {
    filter_manager_->destroyFilters();
  });
  encodeData("aaa", true);

  EXPECT_EQ(0, records_[1].encoded_trailers);
  EXPECT_EQ(0, records_[0].encoded_trailers);
  EXPECT_EQ(0, sent_trailers_);
}

TEST_F(FilterManagerTrailersTest, RequestTrailersNotForwardedAfterTooLargeReplyEndsStream) {
  initializeChain(true);
  filters_[0]->decoder_callbacks_->setBufferLimit(2);
  records_[0].decode_data = [this](Buffer::Instance&, bool end_stream) {
    if (end_stream) {
      filters_[0]->decoder_callbacks_->addDecodedTrailers().addCopy(LowerCaseString("added"), "1");
    }
    return FilterDataStatus::Continue;
  };
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  records_[1].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };

  filter_manager_->decodeHeaders(*request_headers_, false);
  // The 413 ends the stream, which destroys the filters as on HTTP/1.
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "413"), _));
  EXPECT_CALL(filter_manager_callbacks_, endStream()).WillOnce([this] {
    filter_manager_->destroyFilters();
  });
  decodeData("aaa", true);

  EXPECT_EQ(0, records_[1].decoded_trailers);
  EXPECT_EQ(0, records_[2].decoded_trailers);
}

TEST_F(FilterManagerTrailersTest,
       RequestTrailersAddedByFilterContinuingOnDataAreDecodedTwiceWithoutGuard) {
  initializeChain(false);
  records_[0].decode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  records_[0].decode_data = [this](Buffer::Instance&, bool) {
    filters_[0]->decoder_callbacks_->addDecodedTrailers().addCopy(LowerCaseString("added"), "1");
    return FilterDataStatus::Continue;
  };
  // Filter 1 holds the trailers, so neither dispatch completes the decoder chain.
  records_[1].decode_trailers = [] { return FilterTrailersStatus::StopIteration; };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);

  EXPECT_EQ((Chunks{{"aaa", false}}), records_[1].decoded_data);
  // Sent once by the resumed filter 0 and again from filter 0 after the data loop.
  EXPECT_EQ(2, records_[1].decoded_trailers);
  EXPECT_EQ(0, records_[2].decoded_trailers);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, ResponseTrailersAddedWithoutStopAreEncodedOnceWithoutGuard) {
  initializeChain(false);
  filter_manager_->decodeHeaders(*request_headers_, true);
  records_[2].encode_data = [this](Buffer::Instance&, bool) {
    filters_[2]->encoder_callbacks_->addEncodedTrailers().addCopy(LowerCaseString("added"), "1");
    return FilterDataStatus::Continue;
  };
  encodeHeaders(false);
  encodeData("aaa", true);

  // Dispatched from filter 2 after the data reaches the codec.
  EXPECT_EQ(0, records_[2].encoded_trailers);
  EXPECT_EQ(1, records_[1].encoded_trailers);
  EXPECT_EQ(1, records_[0].encoded_trailers);
  EXPECT_EQ((Chunks{{"aaa", false}}), sent_data_);
  EXPECT_EQ(1, sent_trailers_);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest,
       RequestTrailersNotForwardedAfterTooLargeReplyEndsStreamWithoutGuard) {
  initializeChain(false);
  filters_[0]->decoder_callbacks_->setBufferLimit(2);
  records_[0].decode_data = [this](Buffer::Instance&, bool end_stream) {
    if (end_stream) {
      filters_[0]->decoder_callbacks_->addDecodedTrailers().addCopy(LowerCaseString("added"), "1");
    }
    return FilterDataStatus::Continue;
  };
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  records_[1].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };
  records_[1].encode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };

  filter_manager_->decodeHeaders(*request_headers_, false);
  // Hold response headers at filter 1 so the 413 from requestDataTooLarge() takes the direct
  // local reply path without aborting the decoder filter chain.
  encodeHeaders(false);
  EXPECT_CALL(filter_manager_callbacks_, onRequestDataTooLarge());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "413"), _));
  EXPECT_CALL(filter_manager_callbacks_, endStream()).WillOnce([this] {
    filter_manager_->destroyFilters();
  });
  decodeData("aaa", true);

  EXPECT_EQ(0, records_[1].decoded_trailers);
  EXPECT_EQ(0, records_[2].decoded_trailers);
}

FilterManagerTest::EncoderTrailerChain FilterManagerTest::setupEncoderTrailerChain(
    bool with_middle_filter, FilterHeadersStatus last_headers_status,
    FilterHeadersStatus first_headers_status, bool request_end_stream) {
  EncoderTrailerChain chain;
  if (with_middle_filter) {
    chain.middle_filter = std::make_shared<NiceMock<MockStreamEncoderFilter>>();
  }

  // Registration order is last_filter -> [middle_filter ->] first_filter -> router_filter, so
  // encoder iteration visits first_filter first and last_filter last.
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([this, last_filter = chain.last_filter, middle_filter = chain.middle_filter,
                       first_filter = chain.first_filter, router_filter = chain.router_filter](
                          FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.setFilterConfigName("last_filter");
        createEncoderFilterFactoryCb(last_filter)(callbacks);
        if (middle_filter != nullptr) {
          callbacks.setFilterConfigName("middle_filter");
          createEncoderFilterFactoryCb(middle_filter)(callbacks);
        }
        callbacks.setFilterConfigName("first_filter");
        createEncoderFilterFactoryCb(first_filter)(callbacks);
        callbacks.setFilterConfigName("router_filter");
        createDecoderFilterFactoryCb(router_filter)(callbacks);
        return true;
      });

  chain.request_headers = std::make_unique<TestRequestHeaderMapImpl>(
      TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}});
  ON_CALL(filter_manager_callbacks_, requestHeaders())
      .WillByDefault(Return(makeOptRef(*chain.request_headers)));

  filter_manager_->createDownstreamFilterChain();
  filter_manager_->requestHeadersInitialized();
  EXPECT_CALL(*chain.router_filter, decodeHeaders(_, request_end_stream))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  filter_manager_->decodeHeaders(*chain.request_headers, request_end_stream);

  EXPECT_CALL(*chain.first_filter, encodeHeaders(_, false)).WillOnce(Return(first_headers_status));
  if (first_headers_status == FilterHeadersStatus::Continue) {
    if (chain.middle_filter != nullptr) {
      EXPECT_CALL(*chain.middle_filter, encodeHeaders(_, false))
          .WillOnce(Return(FilterHeadersStatus::Continue));
    }
    EXPECT_CALL(*chain.last_filter, encodeHeaders(_, false)).WillOnce(Return(last_headers_status));
  }
  chain.router_filter->callbacks_->encodeHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
      false, "via_upstream");
  return chain;
}

class MockDeferredResetFilterManager : public DownstreamFilterManager {
public:
  using DownstreamFilterManager::DownstreamFilterManager;

  MOCK_METHOD(void, onDeferredNoErrorReset, (), (override));
};

class FilterManagerDeferredResetTest : public FilterManagerTest,
                                       public testing::WithParamInterface<std::tuple<bool, bool>> {
public:
  void SetUp() override {
    runtime_.mergeValues(
        {{"envoy.reloadable_features.filter_manager_defer_no_error_reset",
          deferReset() ? "true" : "false"},
         {"envoy.reloadable_features.filter_manager_per_filter_buffer",
          std::get<1>(GetParam()) ? "true" : "false"},
         {"envoy.reloadable_features.ext_proc_inject_data_with_state_update", "true"}});
    initialize();
  }

  bool deferReset() const { return std::get<0>(GetParam()); }

  TestScopedRuntime runtime_;
};

INSTANTIATE_TEST_SUITE_P(RuntimeGuard, FilterManagerDeferredResetTest,
                         testing::Combine(testing::Bool(), testing::Bool()));

TEST_P(FilterManagerDeferredResetTest, CleanResetWaitsForInjectedResponseData) {
  ON_CALL(filter_manager_callbacks_, isHalfCloseEnabled()).WillByDefault(Return(true));
  EncoderTrailerChain chain = setupEncoderTrailerChain(
      /*with_middle_filter=*/false, FilterHeadersStatus::Continue, FilterHeadersStatus::Continue,
      /*request_end_stream=*/false);
  Buffer::OwnedImpl held_data;
  EXPECT_CALL(*chain.first_filter, encodeData(_, true)).WillOnce([&](Buffer::Instance& data, bool) {
    held_data.move(data);
    return FilterDataStatus::StopIterationNoBuffer;
  });
  Buffer::OwnedImpl payload("payload");
  chain.router_filter->callbacks_->encodeData(payload, true);

  // Release a partial chunk before the reset. With the legacy buffer this updates the
  // stream's observed end_stream flag, but the upstream response has still been fully received.
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
      .WillOnce([](Buffer::Instance& data, bool) {
        EXPECT_EQ("pay", data.toString());
        data.drain(data.length());
      });
  Buffer::OwnedImpl first_chunk;
  first_chunk.move(held_data, 3);
  chain.first_filter->callbacks_->injectEncodedDataToFilterChain(first_chunk, false);

  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::RemoteResetNoError, ""))
      .Times(deferReset() ? 0 : 1);
  chain.router_filter->callbacks_->resetStream(StreamResetReason::RemoteResetNoError, "");
  testing::Mock::VerifyAndClearExpectations(&filter_manager_callbacks_);

  if (deferReset()) {
    // The upstream has closed, so further request data must not reach the router.
    EXPECT_CALL(*chain.router_filter, decodeData(_, _)).Times(0);
    Buffer::OwnedImpl late_request_data("late request data");
    filter_manager_->decodeData(late_request_data, false);

    InSequence sequence;
    // A rate limiter can release multiple chunks before its final end_stream.
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
        .WillOnce([](Buffer::Instance& data, bool) {
          EXPECT_EQ("lo", data.toString());
          data.drain(data.length());
        });
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, true))
        .WillOnce([](Buffer::Instance& data, bool) {
          EXPECT_EQ("ad", data.toString());
          data.drain(data.length());
        });
    EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::RemoteResetNoError, ""));
    EXPECT_CALL(filter_manager_callbacks_, endStream()).Times(0);
    first_chunk.move(held_data, 2);
    chain.first_filter->callbacks_->injectEncodedDataToFilterChain(first_chunk, false);
    chain.first_filter->callbacks_->injectEncodedDataToFilterChain(held_data, true);
  }
  filter_manager_->destroyFilters();
}

TEST_P(FilterManagerDeferredResetTest, CleanResetWaitsForResponseTrailers) {
  auto manager = std::make_unique<StrictMock<MockDeferredResetFilterManager>>(
      filter_manager_callbacks_, dispatcher_, connection_, 0, nullptr, true, 10000, filter_factory_,
      local_reply_, protocol_, time_source_, filter_state_, overload_manager_);
  EXPECT_CALL(*manager, onDeferredNoErrorReset()).Times(deferReset() ? 1 : 0);
  filter_manager_->destroyFilters();
  filter_manager_ = std::move(manager);

  EncoderTrailerChain chain = setupEncoderTrailerChain(/*with_middle_filter=*/false);
  EXPECT_CALL(*chain.first_filter, encodeTrailers(_))
      .WillOnce(Return(FilterTrailersStatus::StopIteration));
  ResponseTrailerMapPtr trailers = std::make_unique<TestResponseTrailerMapImpl>();
  trailers->addCopy(LowerCaseString("x-trailer"), "value");
  chain.router_filter->callbacks_->encodeTrailers(std::move(trailers));

  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::RemoteResetNoError, ""))
      .Times(deferReset() ? 0 : 1);
  chain.router_filter->callbacks_->resetStream(StreamResetReason::RemoteResetNoError, "");
  testing::Mock::VerifyAndClearExpectations(&filter_manager_callbacks_);

  if (deferReset()) {
    InSequence sequence;
    EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(ContainsHeader("x-trailer", "value")));
    EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::RemoteResetNoError, ""));
    EXPECT_CALL(filter_manager_callbacks_, endStream()).Times(0);
    chain.first_filter->callbacks_->continueEncoding();
  }
  filter_manager_->destroyFilters();
}

TEST_P(FilterManagerDeferredResetTest, DirectLocalReplyCompletesBeforeDeferredCleanReset) {
  EncoderTrailerChain chain = setupEncoderTrailerChain(
      /*with_middle_filter=*/false, FilterHeadersStatus::Continue,
      FilterHeadersStatus::StopIteration, /*request_end_stream=*/false);
  EXPECT_CALL(*chain.first_filter, encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
  Buffer::OwnedImpl payload("held upstream response");
  chain.router_filter->callbacks_->encodeData(payload, true);

  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::RemoteResetNoError, ""))
      .Times(deferReset() ? 0 : 1);
  chain.router_filter->callbacks_->resetStream(StreamResetReason::RemoteResetNoError, "");
  testing::Mock::VerifyAndClearExpectations(&filter_manager_callbacks_);

  EXPECT_CALL(filter_manager_callbacks_, endStream()).Times(0);
  if (deferReset()) {
    InSequence sequence;
    EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "502"), false));
    EXPECT_CALL(filter_manager_callbacks_, encodeData(BufferString("replacement response"), true));
    EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::RemoteResetNoError, ""));
  } else {
    // A reset already propagated with the guard off, so a subsequent local reply is ignored.
    EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _)).Times(0);
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, _)).Times(0);
    EXPECT_CALL(filter_manager_callbacks_, resetStream(_, _)).Times(0);
  }
  chain.first_filter->callbacks_->sendLocalReply(Code::BadGateway, "replacement response", nullptr,
                                                 std::nullopt, "replacement_while_draining");
  filter_manager_->destroyFilters();
}

TEST_P(FilterManagerDeferredResetTest, ErrorResetDoesNotWaitForResponse) {
  EncoderTrailerChain chain = setupEncoderTrailerChain(/*with_middle_filter=*/false);
  EXPECT_CALL(*chain.first_filter, encodeData(_, true))
      .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
  Buffer::OwnedImpl payload("payload");
  chain.router_filter->callbacks_->encodeData(payload, true);

  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::RemoteResetNoError, ""))
      .Times(deferReset() ? 0 : 1);
  chain.router_filter->callbacks_->resetStream(StreamResetReason::RemoteResetNoError, "");
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, "error"));
  chain.router_filter->callbacks_->resetStream(StreamResetReason::LocalReset, "error");
  filter_manager_->destroyFilters();
}

TEST_P(FilterManagerDeferredResetTest, CleanResetBeforeResponseDoesNotWait) {
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::RemoteResetNoError, ""));
  filter_manager_->resetStream(StreamResetReason::RemoteResetNoError, "");
  filter_manager_->destroyFilters();
}

TEST_P(FilterManagerDeferredResetTest, CleanResetDuringResponseDoesNotWait) {
  EncoderTrailerChain chain = setupEncoderTrailerChain(/*with_middle_filter=*/false);
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false));
  Buffer::OwnedImpl payload("partial response");
  chain.router_filter->callbacks_->encodeData(payload, false);

  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::RemoteResetNoError, ""));
  chain.router_filter->callbacks_->resetStream(StreamResetReason::RemoteResetNoError, "");
  filter_manager_->destroyFilters();
}

TEST_P(FilterManagerDeferredResetTest, CleanResetAfterResponseDoesNotWait) {
  EncoderTrailerChain chain = setupEncoderTrailerChain(/*with_middle_filter=*/false);
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, true));
  EXPECT_CALL(filter_manager_callbacks_, endStream());
  Buffer::OwnedImpl payload("payload");
  chain.router_filter->callbacks_->encodeData(payload, true);
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::RemoteResetNoError, ""));
  chain.router_filter->callbacks_->resetStream(StreamResetReason::RemoteResetNoError, "");
  filter_manager_->destroyFilters();
}

// Exercises encodeData(..., /*end_stream=*/true) when first_filter adds trailers and
// last_filter returns StopIterationNoBuffer before resuming asynchronously. With the guard
// off, the trailers are dropped and the codec never sees the end of the stream; with it on,
// last_filter receives them and ends the stream on resume.
void FilterManagerTest::runEncodeDataAddTrailersOnStopIterationNoBufferTest(
    bool forward_held_trailers) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.filter_manager_forward_held_trailers",
                               forward_held_trailers ? "true" : "false"}});

  initialize();
  EncoderTrailerChain chain = setupEncoderTrailerChain(/*with_middle_filter=*/false);

  EXPECT_CALL(*chain.first_filter, encodeData(_, true))
      .WillOnce([&](Buffer::Instance&, bool) -> FilterDataStatus {
        chain.first_filter->callbacks_->addEncodedTrailers().addCopy(LowerCaseString("x-trailer"),
                                                                     "val");
        return FilterDataStatus::Continue;
      });

  std::string captured_data;
  EXPECT_CALL(*chain.last_filter, encodeData(_, false))
      .WillOnce([&](Buffer::Instance& data, bool) -> FilterDataStatus {
        captured_data = data.toString();
        data.drain(data.length());
        return FilterDataStatus::StopIterationNoBuffer;
      });

  if (forward_held_trailers) {
    EXPECT_CALL(*chain.last_filter, encodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::StopIteration));
  } else {
    EXPECT_CALL(*chain.last_filter, encodeTrailers(_)).Times(0);
    EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(_)).Times(0);
    EXPECT_CALL(filter_manager_callbacks_, endStream()).Times(0);
  }

  Buffer::OwnedImpl response_chunk("body");
  chain.router_filter->callbacks_->encodeData(response_chunk, true);
  EXPECT_EQ("body", captured_data);

  if (forward_held_trailers) {
    InSequence s;
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
        .WillOnce(
            [](Buffer::Instance& data, bool) { EXPECT_EQ("transcoded_body", data.toString()); });
    EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(ContainsHeader("x-trailer", "val")));
    EXPECT_CALL(filter_manager_callbacks_, endStream());

    Buffer::OwnedImpl transcoded_chunk("transcoded_body");
    chain.last_filter->callbacks_->injectEncodedDataToFilterChain(transcoded_chunk, false);
    chain.last_filter->callbacks_->continueEncoding();
  }

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTest, EncodeDataAddedTrailersDroppedOnStopIterationWithoutGuard) {
  runEncodeDataAddTrailersOnStopIterationNoBufferTest(/*forward_held_trailers=*/false);
}

TEST_F(FilterManagerTest, EncodeDataAddedTrailersPropagatedOnStopIterationNoBuffer) {
  runEncodeDataAddTrailersOnStopIterationNoBufferTest(/*forward_held_trailers=*/true);
}

// A filter that buffers (StopIterationAndBuffer) still receives trailers added by an earlier filter
// synchronously; its continueEncoding() then flushes the buffered data before the trailers.
TEST_F(FilterManagerTest, EncodeDataAddedTrailersPropagatedOnStopIterationAndBuffer) {
  initialize();
  EncoderTrailerChain chain = setupEncoderTrailerChain(/*with_middle_filter=*/false);

  EXPECT_CALL(*chain.first_filter, encodeData(_, true))
      .WillOnce([&](Buffer::Instance&, bool) -> FilterDataStatus {
        chain.first_filter->callbacks_->addEncodedTrailers().addCopy(LowerCaseString("x-trailer"),
                                                                     "val");
        return FilterDataStatus::Continue;
      });
  EXPECT_CALL(*chain.last_filter, encodeData(_, false))
      .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
  EXPECT_CALL(*chain.last_filter, encodeTrailers(ContainsHeader("x-trailer", "val")))
      .WillOnce(Return(FilterTrailersStatus::StopIteration));

  Buffer::OwnedImpl body("buffered_body");
  chain.router_filter->callbacks_->encodeData(body, true);

  {
    InSequence s;
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
        .WillOnce(
            [](Buffer::Instance& data, bool) { EXPECT_EQ("buffered_body", data.toString()); });
    EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(ContainsHeader("x-trailer", "val")));
    EXPECT_CALL(filter_manager_callbacks_, endStream());
  }
  chain.last_filter->callbacks_->continueEncoding();

  filter_manager_->destroyFilters();
}

// When a filter paused in encodeHeaders() returns Continue in encodeData(), commonContinue()
// flushes headers and data while encodeData() propagates added trailers through all intermediate
// filters without skipping or duplicate trailer encoding.
TEST_F(FilterManagerTest, EncodeDataAddedTrailersNotDoubleEncodedOnContinueFromPausedHeaders) {
  initialize();
  EncoderTrailerChain chain = setupEncoderTrailerChain(
      /*with_middle_filter=*/true,
      /*last_headers_status=*/FilterHeadersStatus::StopIteration);

  {
    InSequence s;
    EXPECT_CALL(*chain.first_filter, encodeData(_, true))
        .WillOnce([&](Buffer::Instance&, bool) -> FilterDataStatus {
          chain.first_filter->callbacks_->addEncodedTrailers().addCopy(LowerCaseString("x-trailer"),
                                                                       "once");
          return FilterDataStatus::Continue;
        });
    EXPECT_CALL(*chain.middle_filter, encodeData(_, false))
        .WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(*chain.last_filter, encodeData(_, false))
        .WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false));
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
        .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ("payload", data.toString()); });
    EXPECT_CALL(*chain.middle_filter, encodeTrailers(ContainsHeader("x-trailer", "once")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(*chain.middle_filter, encodeComplete());
    EXPECT_CALL(*chain.last_filter, encodeTrailers(ContainsHeader("x-trailer", "once")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(*chain.last_filter, encodeComplete());
    EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(ContainsHeader("x-trailer", "once")));
    EXPECT_CALL(filter_manager_callbacks_, endStream());
  }

  Buffer::OwnedImpl payload("payload");
  chain.router_filter->callbacks_->encodeData(payload, true);

  filter_manager_->destroyFilters();
}

// If one filter both calls addEncodedTrailers() and stops iteration in encodeData(),
// continueEncoding() flushes its buffered data before encoding the trailers.
TEST_F(FilterManagerTest, EncodeDataSameFilterAddsTrailersAndStopsIteration) {
  initialize();
  EncoderTrailerChain chain = setupEncoderTrailerChain(/*with_middle_filter=*/false);

  EXPECT_CALL(*chain.first_filter, encodeData(_, true))
      .WillOnce([&](Buffer::Instance&, bool) -> FilterDataStatus {
        chain.first_filter->callbacks_->addEncodedTrailers().addCopy(LowerCaseString("x-trailer"),
                                                                     "deferred");
        return FilterDataStatus::StopIterationAndBuffer;
      });
  EXPECT_CALL(*chain.last_filter, encodeData(_, _)).Times(0);
  EXPECT_CALL(*chain.last_filter, encodeTrailers(_)).Times(0);

  Buffer::OwnedImpl payload("deferred_payload");
  chain.router_filter->callbacks_->encodeData(payload, true);

  {
    InSequence s;
    EXPECT_CALL(*chain.last_filter, encodeData(_, false))
        .WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
        .WillOnce(
            [](Buffer::Instance& data, bool) { EXPECT_EQ("deferred_payload", data.toString()); });
    EXPECT_CALL(*chain.last_filter, encodeTrailers(ContainsHeader("x-trailer", "deferred")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(ContainsHeader("x-trailer", "deferred")));
    EXPECT_CALL(filter_manager_callbacks_, endStream());
  }
  chain.first_filter->callbacks_->continueEncoding();

  filter_manager_->destroyFilters();
}

// If a later encoder filter calls sendLocalReply() during encodeData(), newly added
// trailers are not propagated down the aborted encoder chain.
TEST_F(FilterManagerTest, EncodeDataAddedTrailersSkippedWhenLaterFilterSendsLocalReply) {
  initialize();
  EncoderTrailerChain chain = setupEncoderTrailerChain(/*with_middle_filter=*/false);

  EXPECT_CALL(*chain.first_filter, encodeData(_, true))
      .WillOnce([&](Buffer::Instance&, bool) -> FilterDataStatus {
        chain.first_filter->callbacks_->addEncodedTrailers().addCopy(LowerCaseString("x-trailer"),
                                                                     "aborted");
        return FilterDataStatus::Continue;
      });
  EXPECT_CALL(*chain.last_filter, encodeData(_, false))
      .WillOnce([&](Buffer::Instance&, bool) -> FilterDataStatus {
        chain.last_filter->callbacks_->sendLocalReply(Code::InternalServerError, "error", nullptr,
                                                      std::nullopt, "encode_data_abort");
        return FilterDataStatus::StopIterationNoBuffer;
      });
  EXPECT_CALL(*chain.last_filter, encodeTrailers(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, resetStream(_, _));

  Buffer::OwnedImpl payload("payload");
  chain.router_filter->callbacks_->encodeData(payload, true);

  filter_manager_->destroyFilters();
}

// When the filter after the trailer-adding filter stopped all iteration in encodeHeaders(), the
// intermediate filter receives the added trailers right away, while the stopped filter receives
// data and then trailers exactly once when it resumes (from itself, via
// iterate_from_current_filter_).
TEST_F(FilterManagerTest, EncodeDataAddedTrailersPropagatedUpToStopAllFilterThenContinued) {
  initialize();
  EncoderTrailerChain chain = setupEncoderTrailerChain(
      /*with_middle_filter=*/true,
      /*last_headers_status=*/FilterHeadersStatus::StopAllIterationAndBuffer);

  {
    InSequence s;
    EXPECT_CALL(*chain.first_filter, encodeData(_, true))
        .WillOnce([&](Buffer::Instance&, bool) -> FilterDataStatus {
          chain.first_filter->callbacks_->addEncodedTrailers().addCopy(LowerCaseString("x-trailer"),
                                                                       "val");
          return FilterDataStatus::Continue;
        });
    EXPECT_CALL(*chain.middle_filter, encodeData(_, false))
        .WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(*chain.middle_filter, encodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(*chain.middle_filter, encodeComplete());
  }
  EXPECT_CALL(*chain.last_filter, encodeData(_, _)).Times(0);
  EXPECT_CALL(*chain.last_filter, encodeTrailers(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, _)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(_)).Times(0);

  Buffer::OwnedImpl payload("payload");
  chain.router_filter->callbacks_->encodeData(payload, true);
  ::testing::Mock::VerifyAndClearExpectations(chain.last_filter.get());
  ::testing::Mock::VerifyAndClearExpectations(&filter_manager_callbacks_);

  {
    InSequence s;
    EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false));
    EXPECT_CALL(*chain.last_filter, encodeData(_, false))
        .WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
        .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ("payload", data.toString()); });
    EXPECT_CALL(*chain.last_filter, encodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(*chain.last_filter, encodeComplete());
    EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(ContainsHeader("x-trailer", "val")));
    EXPECT_CALL(filter_manager_callbacks_, endStream());
  }
  chain.last_filter->callbacks_->continueEncoding();

  filter_manager_->destroyFilters();
}

// A filter paused in encodeHeaders() with StopAllIteration that, on resume, buffers the body again
// (StopIterationAndBuffer) and only continues from encodeTrailers() must still deliver body then
// trailers once. The resume from encodeTrailers() nests inside the first continueEncoding(), while
// iterate_from_current_filter_ is still set; the nested pass must start at the next filter rather
// than at this one, which has already seen the end of the stream.
TEST_F(FilterManagerTest, EncodeDataStopAllFilterRebuffersBodyThenContinuesFromEncodeTrailers) {
  initialize();
  EncoderTrailerChain chain = setupEncoderTrailerChain(
      /*with_middle_filter=*/false,
      /*last_headers_status=*/FilterHeadersStatus::StopAllIterationAndBuffer);

  EXPECT_CALL(*chain.first_filter, encodeData(_, true))
      .WillOnce([&](Buffer::Instance&, bool) -> FilterDataStatus {
        chain.first_filter->callbacks_->addEncodedTrailers().addCopy(LowerCaseString("x-trailer"),
                                                                     "val");
        return FilterDataStatus::Continue;
      });
  EXPECT_CALL(*chain.last_filter, encodeData(_, _)).Times(0);
  EXPECT_CALL(*chain.last_filter, encodeTrailers(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, _)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(_)).Times(0);

  Buffer::OwnedImpl payload("payload");
  chain.router_filter->callbacks_->encodeData(payload, true);
  ::testing::Mock::VerifyAndClearExpectations(chain.last_filter.get());
  ::testing::Mock::VerifyAndClearExpectations(&filter_manager_callbacks_);

  {
    InSequence s;
    EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false));
    EXPECT_CALL(*chain.last_filter, encodeData(_, false))
        .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
    EXPECT_CALL(*chain.last_filter, encodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(*chain.last_filter, encodeComplete());
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
        .WillOnce([](Buffer::Instance& data, bool) {
          EXPECT_EQ("payload", data.toString());
          data.drain(data.length());
        });
    EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(ContainsHeader("x-trailer", "val")));
    EXPECT_CALL(filter_manager_callbacks_, endStream());
  }
  chain.last_filter->callbacks_->continueEncoding();

  filter_manager_->destroyFilters();
}

// The first encoder filter adds trailers and stops with StopIterationNoBuffer, then streams
// multiple end_stream=false chunks into a StopAllIterationAndBuffer later filter that resumes after
// the first chunk. The later filter must flush the first chunk while deferring trailers until
// first_filter injects the remaining chunk and calls continueEncoding().
TEST_F(FilterManagerTest, EncodeDataAddedTrailersHolderStreamsMultipleChunksIntoStopAllFilter) {
  initialize();
  EncoderTrailerChain chain = setupEncoderTrailerChain(
      /*with_middle_filter=*/false,
      /*last_headers_status=*/FilterHeadersStatus::StopAllIterationAndBuffer);

  EXPECT_CALL(*chain.first_filter, encodeData(_, true))
      .WillOnce([&](Buffer::Instance& data, bool) -> FilterDataStatus {
        chain.first_filter->callbacks_->addEncodedTrailers().addCopy(LowerCaseString("x-trailer"),
                                                                     "val");
        data.drain(data.length());
        return FilterDataStatus::StopIterationNoBuffer;
      });
  EXPECT_CALL(*chain.first_filter, encodeComplete());
  Buffer::OwnedImpl input("input");
  chain.router_filter->callbacks_->encodeData(input, true);
  ::testing::Mock::VerifyAndClearExpectations(chain.first_filter.get());

  Buffer::OwnedImpl part1("part1");
  chain.first_filter->callbacks_->injectEncodedDataToFilterChain(part1, false);

  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false));
  EXPECT_CALL(*chain.last_filter, encodeData(_, false))
      .WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
      .WillOnce([](Buffer::Instance& data, bool) {
        EXPECT_EQ("part1", data.toString());
        data.drain(data.length());
      });
  EXPECT_CALL(*chain.last_filter, encodeTrailers(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(_)).Times(0);
  chain.last_filter->callbacks_->continueEncoding();
  ::testing::Mock::VerifyAndClearExpectations(chain.last_filter.get());
  ::testing::Mock::VerifyAndClearExpectations(&filter_manager_callbacks_);

  const auto empty_buffer =
      testing::Truly([](Buffer::Instance& data) { return data.length() == 0; });
  const auto part2_buffer =
      testing::Truly([](Buffer::Instance& data) { return data.toString() == "part2"; });
  EXPECT_CALL(*chain.last_filter, encodeData(empty_buffer, false))
      .Times(testing::AnyNumber())
      .WillRepeatedly(Return(FilterDataStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, encodeData(empty_buffer, false))
      .Times(testing::AnyNumber());
  {
    InSequence s;
    EXPECT_CALL(*chain.last_filter, encodeData(part2_buffer, false))
        .WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(filter_manager_callbacks_, encodeData(part2_buffer, false))
        .WillOnce([](Buffer::Instance& data, bool) { data.drain(data.length()); });
    EXPECT_CALL(*chain.last_filter, encodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(*chain.last_filter, encodeComplete());
    EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(ContainsHeader("x-trailer", "val")));
    EXPECT_CALL(filter_manager_callbacks_, endStream());
  }
  Buffer::OwnedImpl part2("part2");
  chain.first_filter->callbacks_->injectEncodedDataToFilterChain(part2, false);
  chain.first_filter->callbacks_->continueEncoding();

  filter_manager_->destroyFilters();
}

// The first encoder filter, paused in StopAllIterationAndBuffer, resumes after data and trailers
// arrive from router_filter into a later filter that stops on headers (StopIteration) and buffers
// data (StopIterationAndBuffer) until encodeTrailers(). Because trailers have already reached
// first_filter, its doTrailers() must deliver them to last_filter rather than deferring because
// last_filter stopped on data.
TEST_F(FilterManagerTest, EncodeDataStopAllResumesIntoLaterBufferingFilter) {
  initialize();
  EncoderTrailerChain chain = setupEncoderTrailerChain(
      /*with_middle_filter=*/false,
      /*last_headers_status=*/FilterHeadersStatus::Continue,
      /*first_headers_status=*/FilterHeadersStatus::StopAllIterationAndBuffer);

  Buffer::OwnedImpl payload("payload");
  chain.router_filter->callbacks_->encodeData(payload, false);
  auto trailers = std::make_unique<TestResponseTrailerMapImpl>(
      TestResponseTrailerMapImpl{{"x-trailer", "val"}});
  chain.router_filter->callbacks_->encodeTrailers(std::move(trailers));

  {
    InSequence s;
    EXPECT_CALL(*chain.last_filter, encodeHeaders(_, false))
        .WillOnce(Return(FilterHeadersStatus::StopIteration));
    EXPECT_CALL(*chain.first_filter, encodeData(_, false))
        .WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(*chain.last_filter, encodeData(_, false))
        .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
    EXPECT_CALL(*chain.first_filter, encodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(*chain.first_filter, encodeComplete());
    EXPECT_CALL(*chain.last_filter, encodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(*chain.last_filter, encodeComplete());
    EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false));
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
        .WillOnce([](Buffer::Instance& data, bool) {
          EXPECT_EQ("payload", data.toString());
          data.drain(data.length());
        });
    EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(ContainsHeader("x-trailer", "val")));
    EXPECT_CALL(filter_manager_callbacks_, endStream());
  }
  chain.first_filter->callbacks_->continueEncoding();

  filter_manager_->destroyFilters();
}

// A filter paused in encodeHeaders() with StopAllIteration that resumes before an earlier filter
// has released the body must not encode the added trailers from itself (it re-iterates from
// itself, but the earlier stopped filter still owns the stream); that filter's continueEncoding()
// delivers body then trailers exactly once.
TEST_F(FilterManagerTest, EncodeDataAddedTrailersDeferredWhenStopAllFilterResumesFirst) {
  initialize();
  EncoderTrailerChain chain = setupEncoderTrailerChain(
      /*with_middle_filter=*/true,
      /*last_headers_status=*/FilterHeadersStatus::StopAllIterationAndBuffer);

  EXPECT_CALL(*chain.first_filter, encodeData(_, true))
      .WillOnce([&](Buffer::Instance&, bool) -> FilterDataStatus {
        chain.first_filter->callbacks_->addEncodedTrailers().addCopy(LowerCaseString("x-trailer"),
                                                                     "val");
        return FilterDataStatus::Continue;
      });
  std::string held_body;
  EXPECT_CALL(*chain.middle_filter, encodeData(_, false))
      .WillOnce([&](Buffer::Instance& data, bool) -> FilterDataStatus {
        held_body = data.toString();
        data.drain(data.length());
        return FilterDataStatus::StopIterationNoBuffer;
      });
  EXPECT_CALL(*chain.middle_filter, encodeTrailers(ContainsHeader("x-trailer", "val")))
      .WillOnce(Return(FilterTrailersStatus::StopIteration));
  EXPECT_CALL(*chain.last_filter, encodeData(_, _)).Times(0);
  EXPECT_CALL(*chain.last_filter, encodeTrailers(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, endStream()).Times(0);

  Buffer::OwnedImpl payload("payload");
  chain.router_filter->callbacks_->encodeData(payload, true);
  EXPECT_EQ("payload", held_body);

  // The StopAll filter resumes first: it flushes headers but must not encode the trailers.
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false));
  chain.last_filter->callbacks_->continueEncoding();
  ::testing::Mock::VerifyAndClearExpectations(chain.last_filter.get());
  ::testing::Mock::VerifyAndClearExpectations(&filter_manager_callbacks_);

  // The middle filter releases the body and then continues; body precedes trailers at the codec.
  {
    InSequence s;
    EXPECT_CALL(*chain.last_filter, encodeData(_, false))
        .WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
        .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ("payload", data.toString()); });
    EXPECT_CALL(*chain.last_filter, encodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(*chain.last_filter, encodeComplete());
    EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(ContainsHeader("x-trailer", "val")));
    EXPECT_CALL(filter_manager_callbacks_, endStream());
  }
  Buffer::OwnedImpl released(held_body);
  chain.middle_filter->callbacks_->injectEncodedDataToFilterChain(released, false);
  chain.middle_filter->callbacks_->continueEncoding();

  filter_manager_->destroyFilters();
}

// Three async filters each hold one frame (StopIterationNoBuffer), the last of them adds trailers,
// and a fourth filter is paused on headers with StopAllIteration. Whatever order they resume in,
// the codec must see all data before the trailers and the trailers exactly once. Here the paused
// filter resumes first (it must defer the trailers: an earlier filter still owns the stream),
// followed by filter_1, filter_2, and filter_3 in encode order.
TEST_F(FilterManagerTest, EncodeDataAddedTrailersOrderedAcrossMultipleStoppedFilters) {
  initialize();

  // Encode order: filter_1 -> filter_2 -> filter_3 -> filter_4 -> codec.
  auto filter_4 = std::make_shared<NiceMock<MockStreamEncoderFilter>>();
  auto filter_3 = std::make_shared<NiceMock<MockStreamEncoderFilter>>();
  auto filter_2 = std::make_shared<NiceMock<MockStreamEncoderFilter>>();
  auto filter_1 = std::make_shared<NiceMock<MockStreamEncoderFilter>>();
  auto router_filter = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.setFilterConfigName("filter_4");
        createEncoderFilterFactoryCb(filter_4)(callbacks);
        callbacks.setFilterConfigName("filter_3");
        createEncoderFilterFactoryCb(filter_3)(callbacks);
        callbacks.setFilterConfigName("filter_2");
        createEncoderFilterFactoryCb(filter_2)(callbacks);
        callbacks.setFilterConfigName("filter_1");
        createEncoderFilterFactoryCb(filter_1)(callbacks);
        callbacks.setFilterConfigName("router");
        createDecoderFilterFactoryCb(router_filter)(callbacks);
        return true;
      });
  RequestHeaderMapPtr request_headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
  ON_CALL(filter_manager_callbacks_, requestHeaders())
      .WillByDefault(Return(makeOptRef(*request_headers)));
  filter_manager_->createDownstreamFilterChain();
  filter_manager_->requestHeadersInitialized();
  EXPECT_CALL(*router_filter, decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  filter_manager_->decodeHeaders(*request_headers, true);

  EXPECT_CALL(*filter_1, encodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_2, encodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_3, encodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_4, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopAllIterationAndBuffer));
  router_filter->callbacks_->encodeHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
      false, "via_upstream");

  // Each stopping filter drains the frame it holds and replays it on resume.
  std::string held_by_3, held_by_2, held_by_1;
  auto hold = [](std::string& held) {
    return [&held](Buffer::Instance& data, bool) -> FilterDataStatus {
      held += data.toString();
      data.drain(data.length());
      return FilterDataStatus::StopIterationNoBuffer;
    };
  };

  // Frame 1: filter_3 stops.
  EXPECT_CALL(*filter_1, encodeData(_, false)).WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*filter_2, encodeData(_, false)).WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*filter_3, encodeData(_, false)).WillOnce(hold(held_by_3));
  Buffer::OwnedImpl frame1("abc");
  router_filter->callbacks_->encodeData(frame1, false);
  EXPECT_EQ("abc", held_by_3);

  // Frame 2: filter_2 stops.
  EXPECT_CALL(*filter_1, encodeData(_, false)).WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*filter_2, encodeData(_, false)).WillOnce(hold(held_by_2));
  Buffer::OwnedImpl frame2("def");
  router_filter->callbacks_->encodeData(frame2, false);
  EXPECT_EQ("def", held_by_2);

  // Frame 3 (end of stream): filter_1 adds trailers and stops.
  EXPECT_CALL(*filter_1, encodeData(_, true))
      .WillOnce([&](Buffer::Instance& data, bool) -> FilterDataStatus {
        filter_1->callbacks_->addEncodedTrailers().addCopy(LowerCaseString("x-trailer"), "val");
        held_by_1 += data.toString();
        data.drain(data.length());
        return FilterDataStatus::StopIterationNoBuffer;
      });
  EXPECT_CALL(*filter_4, encodeData(_, _)).Times(0);
  EXPECT_CALL(*filter_4, encodeTrailers(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(_)).Times(0);
  Buffer::OwnedImpl frame3("ghi");
  router_filter->callbacks_->encodeData(frame3, true);
  EXPECT_EQ("ghi", held_by_1);

  // filter_4 resumes first: headers go out, nothing else may (earlier filters still hold body).
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false));
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, _)).Times(0);
  filter_4->callbacks_->continueEncoding();
  ::testing::Mock::VerifyAndClearExpectations(filter_4.get());
  ::testing::Mock::VerifyAndClearExpectations(&filter_manager_callbacks_);

  // filter_1 resumes: replays its frame into filter_2, which holds it, then hands trailers to
  // filter_2.
  EXPECT_CALL(*filter_2, encodeData(_, false)).WillOnce(hold(held_by_2));
  EXPECT_CALL(*filter_2, encodeTrailers(ContainsHeader("x-trailer", "val")))
      .WillOnce(Return(FilterTrailersStatus::StopIteration));
  Buffer::OwnedImpl replay_1(held_by_1);
  filter_1->callbacks_->injectEncodedDataToFilterChain(replay_1, false);
  filter_1->callbacks_->continueEncoding();
  EXPECT_EQ("defghi", held_by_2);

  // filter_2 resumes: same hand-off to filter_3.
  EXPECT_CALL(*filter_3, encodeData(_, false)).WillOnce(hold(held_by_3));
  EXPECT_CALL(*filter_3, encodeTrailers(ContainsHeader("x-trailer", "val")))
      .WillOnce(Return(FilterTrailersStatus::StopIteration));
  Buffer::OwnedImpl replay_2(held_by_2);
  filter_2->callbacks_->injectEncodedDataToFilterChain(replay_2, false);
  filter_2->callbacks_->continueEncoding();
  EXPECT_EQ("abcdefghi", held_by_3);

  // filter_3 resumes last: the whole body reaches filter_4 and the codec, then trailers, once.
  {
    InSequence s;
    EXPECT_CALL(*filter_4, encodeData(_, false)).WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
        .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ("abcdefghi", data.toString()); });
    EXPECT_CALL(*filter_4, encodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(*filter_4, encodeComplete());
    EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(ContainsHeader("x-trailer", "val")));
    EXPECT_CALL(filter_manager_callbacks_, endStream());
  }
  Buffer::OwnedImpl replay_3(held_by_3);
  filter_3->callbacks_->injectEncodedDataToFilterChain(replay_3, false);
  filter_3->callbacks_->continueEncoding();

  filter_manager_->destroyFilters();
}

// A filter replaying an earlier frame into a paused StopAllIteration filter must not cause
// that filter to emit trailers ahead of an earlier filter that still holds the final frame.
// Encode order is filter_1 -> filter_2 -> filter_3 -> filter_4: filter_3 holds frame 1,
// filter_2 holds the final frame (after filter_1 added trailers), and filter_4 is paused on
// headers. filter_3 resumes first, then filter_4 (which must still defer the trailers), then
// filter_2; the codec sees both frames and then the trailers once.
TEST_F(FilterManagerTest, EncodeDataAddedTrailersNotStolenByReplayIntoStopAllFilter) {
  initialize();

  auto filter_4 = std::make_shared<NiceMock<MockStreamEncoderFilter>>();
  auto filter_3 = std::make_shared<NiceMock<MockStreamEncoderFilter>>();
  auto filter_2 = std::make_shared<NiceMock<MockStreamEncoderFilter>>();
  auto filter_1 = std::make_shared<NiceMock<MockStreamEncoderFilter>>();
  auto router_filter = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillRepeatedly([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.setFilterConfigName("filter_4");
        createEncoderFilterFactoryCb(filter_4)(callbacks);
        callbacks.setFilterConfigName("filter_3");
        createEncoderFilterFactoryCb(filter_3)(callbacks);
        callbacks.setFilterConfigName("filter_2");
        createEncoderFilterFactoryCb(filter_2)(callbacks);
        callbacks.setFilterConfigName("filter_1");
        createEncoderFilterFactoryCb(filter_1)(callbacks);
        callbacks.setFilterConfigName("router");
        createDecoderFilterFactoryCb(router_filter)(callbacks);
        return true;
      });
  RequestHeaderMapPtr request_headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "GET"}}};
  ON_CALL(filter_manager_callbacks_, requestHeaders())
      .WillByDefault(Return(makeOptRef(*request_headers)));
  filter_manager_->createDownstreamFilterChain();
  filter_manager_->requestHeadersInitialized();
  EXPECT_CALL(*router_filter, decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  filter_manager_->decodeHeaders(*request_headers, true);

  EXPECT_CALL(*filter_1, encodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_2, encodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_3, encodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_4, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopAllIterationAndBuffer));
  router_filter->callbacks_->encodeHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
      false, "via_upstream");

  auto hold = [](std::string& held) {
    return [&held](Buffer::Instance& data, bool) -> FilterDataStatus {
      held += data.toString();
      data.drain(data.length());
      return FilterDataStatus::StopIterationNoBuffer;
    };
  };
  std::string held_by_3, held_by_2;

  // Frame 1: filter_3 holds it.
  EXPECT_CALL(*filter_1, encodeData(_, false)).WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*filter_2, encodeData(_, false)).WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*filter_3, encodeData(_, false)).WillOnce(hold(held_by_3));
  Buffer::OwnedImpl frame1("abc");
  router_filter->callbacks_->encodeData(frame1, false);
  EXPECT_EQ("abc", held_by_3);

  // Frame 2 (end of stream): filter_1 adds trailers, filter_2 holds the frame and stops the
  // forwarded trailers.
  EXPECT_CALL(*filter_1, encodeData(_, true))
      .WillOnce([&](Buffer::Instance&, bool) -> FilterDataStatus {
        filter_1->callbacks_->addEncodedTrailers().addCopy(LowerCaseString("x-trailer"), "val");
        return FilterDataStatus::Continue;
      });
  EXPECT_CALL(*filter_2, encodeData(_, false)).WillOnce(hold(held_by_2));
  EXPECT_CALL(*filter_2, encodeTrailers(ContainsHeader("x-trailer", "val")))
      .WillOnce(Return(FilterTrailersStatus::StopIteration));
  EXPECT_CALL(*filter_4, encodeData(_, _)).Times(0);
  EXPECT_CALL(*filter_4, encodeTrailers(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(_)).Times(0);
  Buffer::OwnedImpl frame2("def");
  router_filter->callbacks_->encodeData(frame2, true);
  EXPECT_EQ("def", held_by_2);

  // filter_3 resumes first: its replay of frame 1 is buffered by the paused filter_4.
  // filter_4 must still defer trailers while filter_2 holds frame 2.
  Buffer::OwnedImpl replay1(held_by_3);
  filter_3->callbacks_->injectEncodedDataToFilterChain(replay1, false);
  filter_3->callbacks_->continueEncoding();

  // filter_4 resumes: headers and the buffered frame 1 go out, trailers must still wait.
  {
    InSequence s;
    EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false));
    EXPECT_CALL(*filter_4, encodeData(_, false)).WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
        .WillOnce([](Buffer::Instance& data, bool) {
          EXPECT_EQ("abc", data.toString());
          data.drain(data.length()); // The codec consumes the buffered frame.
        });
  }
  filter_4->callbacks_->continueEncoding();
  ::testing::Mock::VerifyAndClearExpectations(filter_4.get());
  ::testing::Mock::VerifyAndClearExpectations(&filter_manager_callbacks_);

  // filter_2 resumes last: frame 2, then the trailers, exactly once. Its continueEncoding()
  // also replays the (now empty) shared buffer that filter_4 drained above, which is
  // pre-existing FilterManager behavior and carries no bytes.
  {
    InSequence s;
    EXPECT_CALL(*filter_3, encodeData(_, false))
        .WillOnce([](Buffer::Instance& data, bool) -> FilterDataStatus {
          EXPECT_EQ("def", data.toString());
          return FilterDataStatus::Continue;
        });
    EXPECT_CALL(*filter_4, encodeData(_, false)).WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
        .WillOnce([](Buffer::Instance& data, bool) {
          EXPECT_EQ("def", data.toString());
          data.drain(data.length());
        });
    EXPECT_CALL(*filter_3, encodeData(_, false))
        .WillOnce([](Buffer::Instance& data, bool) -> FilterDataStatus {
          EXPECT_EQ(0, data.length());
          return FilterDataStatus::Continue;
        });
    EXPECT_CALL(*filter_4, encodeData(_, false)).WillOnce(Return(FilterDataStatus::Continue));
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
        .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ(0, data.length()); });
    EXPECT_CALL(*filter_3, encodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(*filter_4, encodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(*filter_4, encodeComplete());
    EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(ContainsHeader("x-trailer", "val")));
    EXPECT_CALL(filter_manager_callbacks_, endStream());
  }
  Buffer::OwnedImpl replay2(held_by_2);
  filter_2->callbacks_->injectEncodedDataToFilterChain(replay2, false);
  filter_2->callbacks_->continueEncoding();

  filter_manager_->destroyFilters();
}

// A filter that saw the final data frame before any trailers existed (end_stream_ already true)
// holds it and later injects it with end_stream=true; the next filter adds trailers on that
// injected frame and the last filter stops. When the first filter then calls continueEncoding(),
// its doTrailers() must not deliver the trailers again: the adder would receive its own trailers
// and a second encodeComplete(), and the last filter a duplicate encodeTrailers().
TEST_F(FilterManagerTest, EncodeDataAddedTrailersNotRedeliveredByFilterThatSawEndStream) {
  initialize();
  EncoderTrailerChain chain = setupEncoderTrailerChain(/*with_middle_filter=*/true);

  // first_filter sees end_stream=true (no trailers yet), holds the frame and stops.
  std::string held;
  EXPECT_CALL(*chain.first_filter, encodeData(_, true))
      .WillOnce([&](Buffer::Instance& data, bool) -> FilterDataStatus {
        held = data.toString();
        data.drain(data.length());
        return FilterDataStatus::StopIterationNoBuffer;
      });
  EXPECT_CALL(*chain.first_filter, encodeComplete());
  Buffer::OwnedImpl payload("payload");
  chain.router_filter->callbacks_->encodeData(payload, true);
  EXPECT_EQ("payload", held);

  // first_filter injects the frame with end_stream=true: middle_filter adds trailers, last_filter
  // holds the frame and stops the forwarded trailers. Each sees trailers/encodeComplete once.
  std::string held_by_last;
  {
    InSequence s;
    EXPECT_CALL(*chain.middle_filter, encodeData(_, true))
        .WillOnce([&](Buffer::Instance&, bool) -> FilterDataStatus {
          chain.middle_filter->callbacks_->addEncodedTrailers().addCopy(
              LowerCaseString("x-trailer"), "val");
          return FilterDataStatus::Continue;
        });
    EXPECT_CALL(*chain.middle_filter, encodeComplete());
    EXPECT_CALL(*chain.last_filter, encodeData(_, false))
        .WillOnce([&](Buffer::Instance& data, bool) -> FilterDataStatus {
          held_by_last = data.toString();
          data.drain(data.length());
          return FilterDataStatus::StopIterationNoBuffer;
        });
    EXPECT_CALL(*chain.last_filter, encodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::StopIteration));
    EXPECT_CALL(*chain.last_filter, encodeComplete());
  }
  EXPECT_CALL(*chain.middle_filter, encodeTrailers(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(_)).Times(0);
  Buffer::OwnedImpl replay(held);
  chain.first_filter->callbacks_->injectEncodedDataToFilterChain(replay, true);
  chain.first_filter->callbacks_->continueEncoding();
  EXPECT_EQ("payload", held_by_last);
  ::testing::Mock::VerifyAndClearExpectations(chain.middle_filter.get());
  ::testing::Mock::VerifyAndClearExpectations(chain.last_filter.get());
  ::testing::Mock::VerifyAndClearExpectations(&filter_manager_callbacks_);

  // last_filter releases the body and continues: the codec gets the body, then the trailers, once.
  // (Its continueEncoding() may also replay the empty stream-wide buffer created when first_filter
  // first stopped; that pre-existing behavior carries no bytes and is tolerated here.)
  const auto empty_buffer =
      testing::Truly([](Buffer::Instance& data) { return data.length() == 0; });
  const auto payload_buffer =
      testing::Truly([](Buffer::Instance& data) { return data.toString() == "payload"; });
  EXPECT_CALL(filter_manager_callbacks_, encodeData(empty_buffer, false))
      .Times(testing::AnyNumber());
  {
    InSequence s;
    EXPECT_CALL(filter_manager_callbacks_, encodeData(payload_buffer, false));
    EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(ContainsHeader("x-trailer", "val")));
    EXPECT_CALL(filter_manager_callbacks_, endStream());
  }
  EXPECT_CALL(*chain.last_filter, encodeTrailers(_)).Times(0);
  Buffer::OwnedImpl release(held_by_last);
  chain.last_filter->callbacks_->injectEncodedDataToFilterChain(release, false);
  chain.last_filter->callbacks_->continueEncoding();

  filter_manager_->destroyFilters();
}

// When a filter paused in encodeHeaders() sits after the stopping filter and resumes
// asynchronously before it, doTrailers() defers; the stopping filter's later continueEncoding()
// delivers data and then trailers exactly once.
TEST_F(FilterManagerTest, EncodeDataAddedTrailersDeferredWhenPausedFilterResumesFirst) {
  initialize();
  EncoderTrailerChain chain = setupEncoderTrailerChain(
      /*with_middle_filter=*/true,
      /*last_headers_status=*/FilterHeadersStatus::StopIteration);

  EXPECT_CALL(*chain.first_filter, encodeData(_, true))
      .WillOnce([&](Buffer::Instance&, bool) -> FilterDataStatus {
        chain.first_filter->callbacks_->addEncodedTrailers().addCopy(LowerCaseString("x-trailer"),
                                                                     "val");
        return FilterDataStatus::Continue;
      });
  EXPECT_CALL(*chain.middle_filter, encodeData(_, false))
      .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
  EXPECT_CALL(*chain.middle_filter, encodeTrailers(ContainsHeader("x-trailer", "val")))
      .WillOnce(Return(FilterTrailersStatus::StopIteration));
  EXPECT_CALL(*chain.last_filter, encodeData(_, _)).Times(0);
  EXPECT_CALL(*chain.last_filter, encodeTrailers(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(_)).Times(0);

  Buffer::OwnedImpl payload("payload");
  chain.router_filter->callbacks_->encodeData(payload, true);

  // The paused last_filter resumes first: it flushes headers and the shared buffered data
  // but must not encode the trailers it has not been handed yet.
  {
    InSequence s;
    EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false));
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
        .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ("payload", data.toString()); });
  }
  chain.last_filter->callbacks_->continueEncoding();
  ::testing::Mock::VerifyAndClearExpectations(chain.last_filter.get());
  ::testing::Mock::VerifyAndClearExpectations(&filter_manager_callbacks_);

  {
    InSequence s;
    EXPECT_CALL(*chain.last_filter, encodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(*chain.last_filter, encodeComplete());
    EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(ContainsHeader("x-trailer", "val")));
    EXPECT_CALL(filter_manager_callbacks_, endStream());
  }
  chain.middle_filter->callbacks_->continueEncoding();

  filter_manager_->destroyFilters();
}

// A filter that stopped all iteration in encodeHeaders(), then adds trailers in encodeData() when
// it resumes, must not receive its own trailers or a second encodeComplete() when the next filter
// stops: trailer forwarding starts after the filter that added them.
TEST_F(FilterManagerTest, EncodeDataAdderResumingFromStopAllDoesNotReceiveOwnTrailers) {
  initialize();
  EncoderTrailerChain chain = setupEncoderTrailerChain(
      /*with_middle_filter=*/false, /*last_headers_status=*/FilterHeadersStatus::Continue,
      /*first_headers_status=*/FilterHeadersStatus::StopAllIterationAndBuffer);

  // Data is buffered at the stopped first_filter without reaching anyone.
  EXPECT_CALL(*chain.first_filter, encodeData(_, _)).Times(0);
  EXPECT_CALL(*chain.last_filter, encodeData(_, _)).Times(0);
  Buffer::OwnedImpl payload("payload");
  chain.router_filter->callbacks_->encodeData(payload, true);
  ::testing::Mock::VerifyAndClearExpectations(chain.first_filter.get());
  ::testing::Mock::VerifyAndClearExpectations(chain.last_filter.get());

  {
    InSequence s;
    EXPECT_CALL(*chain.last_filter, encodeHeaders(_, false))
        .WillOnce(Return(FilterHeadersStatus::Continue));
    EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false));
    EXPECT_CALL(*chain.first_filter, encodeData(_, true))
        .WillOnce([&](Buffer::Instance&, bool) -> FilterDataStatus {
          chain.first_filter->callbacks_->addEncodedTrailers().addCopy(LowerCaseString("x-trailer"),
                                                                       "val");
          return FilterDataStatus::Continue;
        });
    EXPECT_CALL(*chain.first_filter, encodeComplete());
    EXPECT_CALL(*chain.last_filter, encodeData(_, false))
        .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
    EXPECT_CALL(*chain.last_filter, encodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::StopIteration));
    EXPECT_CALL(*chain.last_filter, encodeComplete());
  }
  EXPECT_CALL(*chain.first_filter, encodeTrailers(_)).Times(0);
  chain.first_filter->callbacks_->continueEncoding();
  ::testing::Mock::VerifyAndClearExpectations(chain.first_filter.get());
  ::testing::Mock::VerifyAndClearExpectations(chain.last_filter.get());

  {
    InSequence s;
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, false))
        .WillOnce([](Buffer::Instance& data, bool) {
          EXPECT_EQ("payload", data.toString());
          data.drain(data.length());
        });
    EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(ContainsHeader("x-trailer", "val")));
    EXPECT_CALL(filter_manager_callbacks_, endStream());
  }
  chain.last_filter->callbacks_->continueEncoding();

  filter_manager_->destroyFilters();
}

// On the decode path, a filter resuming from StopAllIterationAndBuffer that re-buffers the request
// body (StopIterationAndBuffer) until decodeTrailers() returns Continue must still deliver the
// buffered body then trailers once: commonHandleAfterTrailersCallback() clears
// iterate_from_current_filter_ before the nested commonContinue() so the nested pass starts at the
// next filter rather than re-entering this one (which already has end_stream_ set).
TEST_F(FilterManagerTest, DecodeTrailersStopAllFilterRebuffersBodyThenContinuesFromDecodeTrailers) {
  initialize();

  auto buffer_filter = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
  auto router_filter = std::make_shared<NiceMock<MockStreamDecoderFilter>>();

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.setFilterConfigName("buffer_filter");
        createDecoderFilterFactoryCb(buffer_filter)(callbacks);
        callbacks.setFilterConfigName("router_filter");
        createDecoderFilterFactoryCb(router_filter)(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  RequestHeaderMapPtr headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "POST"}}};
  ON_CALL(filter_manager_callbacks_, requestHeaders()).WillByDefault(Return(makeOptRef(*headers)));
  RequestTrailerMapPtr trailers{new TestRequestTrailerMapImpl{{"x-trailer", "val"}}};
  ON_CALL(filter_manager_callbacks_, requestTrailers())
      .WillByDefault(Return(makeOptRef(*trailers)));

  EXPECT_CALL(*buffer_filter, decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopAllIterationAndBuffer));
  EXPECT_CALL(*router_filter, decodeHeaders(_, _)).Times(0);
  filter_manager_->requestHeadersInitialized();
  filter_manager_->decodeHeaders(*headers, false);

  Buffer::OwnedImpl payload("payload");
  filter_manager_->decodeData(payload, false);
  filter_manager_->decodeTrailers(*trailers);

  {
    InSequence s;
    EXPECT_CALL(*router_filter, decodeHeaders(_, false))
        .WillOnce(Return(FilterHeadersStatus::Continue));
    EXPECT_CALL(*buffer_filter, decodeData(_, false))
        .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
    EXPECT_CALL(*buffer_filter, decodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(*buffer_filter, decodeComplete());
    EXPECT_CALL(*router_filter, decodeData(_, false)).WillOnce([](Buffer::Instance& data, bool) {
      EXPECT_EQ("payload", data.toString());
      return FilterDataStatus::Continue;
    });
    EXPECT_CALL(*router_filter, decodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(*router_filter, decodeComplete());
  }
  buffer_filter->callbacks_->continueDecoding();

  filter_manager_->destroyFilters();
}

// Same decode-path scenario when request trailers were synthesized via addDecodedTrailers() by
// an earlier decoder filter during decodeData(end_stream=true) rather than sent by the client.
TEST_F(FilterManagerTest,
       DecodeDataAddedTrailersStopAllFilterRebuffersBodyThenContinuesFromDecodeTrailers) {
  initialize();

  auto adder_filter = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
  auto buffer_filter = std::make_shared<NiceMock<MockStreamDecoderFilter>>();
  auto router_filter = std::make_shared<NiceMock<MockStreamDecoderFilter>>();

  EXPECT_CALL(filter_factory_, createFilterChain(_))
      .WillOnce([&](FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.setFilterConfigName("adder_filter");
        createDecoderFilterFactoryCb(adder_filter)(callbacks);
        callbacks.setFilterConfigName("buffer_filter");
        createDecoderFilterFactoryCb(buffer_filter)(callbacks);
        callbacks.setFilterConfigName("router_filter");
        createDecoderFilterFactoryCb(router_filter)(callbacks);
        return true;
      });
  filter_manager_->createDownstreamFilterChain();

  RequestHeaderMapPtr headers{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "POST"}}};
  ON_CALL(filter_manager_callbacks_, requestHeaders()).WillByDefault(Return(makeOptRef(*headers)));
  RequestTrailerMapPtr saved_trailers;
  EXPECT_CALL(filter_manager_callbacks_, setRequestTrailers(_))
      .WillOnce([&](RequestTrailerMapPtr&& new_trailers) {
        saved_trailers = std::move(new_trailers);
        ON_CALL(filter_manager_callbacks_, requestTrailers())
            .WillByDefault(Return(makeOptRef(*saved_trailers)));
      });

  EXPECT_CALL(*adder_filter, decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*buffer_filter, decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopAllIterationAndBuffer));
  EXPECT_CALL(*router_filter, decodeHeaders(_, _)).Times(0);
  filter_manager_->requestHeadersInitialized();
  filter_manager_->decodeHeaders(*headers, false);

  EXPECT_CALL(*adder_filter, decodeData(_, true))
      .WillOnce([&](Buffer::Instance&, bool) -> FilterDataStatus {
        adder_filter->callbacks_->addDecodedTrailers().addCopy(LowerCaseString("x-trailer"), "val");
        return FilterDataStatus::Continue;
      });
  Buffer::OwnedImpl payload("payload");
  filter_manager_->decodeData(payload, true);

  {
    InSequence s;
    EXPECT_CALL(*router_filter, decodeHeaders(_, false))
        .WillOnce(Return(FilterHeadersStatus::Continue));
    EXPECT_CALL(*buffer_filter, decodeData(_, false))
        .WillOnce(Return(FilterDataStatus::StopIterationAndBuffer));
    EXPECT_CALL(*buffer_filter, decodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(*buffer_filter, decodeComplete());
    EXPECT_CALL(*router_filter, decodeData(_, false)).WillOnce([](Buffer::Instance& data, bool) {
      EXPECT_EQ("payload", data.toString());
      return FilterDataStatus::Continue;
    });
    EXPECT_CALL(*router_filter, decodeTrailers(ContainsHeader("x-trailer", "val")))
        .WillOnce(Return(FilterTrailersStatus::Continue));
    EXPECT_CALL(*router_filter, decodeComplete());
  }
  buffer_filter->callbacks_->continueDecoding();

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, RequestStopAllFilterCanModifyDataParkedAtIt) {
  initializeChain(true);
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopAllIterationAndBuffer; };

  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);
  // Filter 0 let the data through, so the filter it is parked at owns it.
  filters_[1]->decoder_callbacks_->modifyDecodingBuffer([](Buffer::Instance& buffer) {
    buffer.drain(buffer.length());
    buffer.add("AAA");
  });

  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"AAA", true}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerTrailersTest, ResponseStopAllFilterCanModifyDataParkedAtIt) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  records_[1].encode_headers = [](bool) { return FilterHeadersStatus::StopAllIterationAndBuffer; };

  encodeHeaders(false);
  encodeData("aaa", true);
  // Filter 2 let the data through, so the filter it is parked at owns it.
  filters_[1]->encoder_callbacks_->modifyEncodingBuffer([](Buffer::Instance& buffer) {
    buffer.drain(buffer.length());
    buffer.add("AAA");
  });

  filters_[1]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ((Chunks{{"AAA", true}}), sent_data_);

  filter_manager_->destroyFilters();
}

class FilterManagerObservedEndStreamTest : public FilterManagerTest {
public:
  using Chunks = std::vector<std::pair<std::string, bool>>;

  void initializeChain(bool per_filter_buffer) {
    scoped_runtime_.mergeValues({{"envoy.reloadable_features.filter_manager_per_filter_buffer",
                                  per_filter_buffer ? "true" : "false"}});
    initialize();

    for (size_t i = 0; i < filters_.size(); i++) {
      filters_[i] = std::make_shared<NiceMock<MockStreamFilter>>();
      ON_CALL(*filters_[i], decodeHeaders(_, _))
          .WillByDefault(Invoke([this, i](RequestHeaderMap&, bool end_stream) {
            decoded_headers_[i].push_back(end_stream);
            return decode_headers_[i];
          }));
      ON_CALL(*filters_[i], decodeData(_, _))
          .WillByDefault(Invoke([this, i](Buffer::Instance& data, bool end_stream) {
            decoded_data_[i].emplace_back(data.toString(), end_stream);
            // Filter 0 consumes the body to inject it later; the last filter consumes it, as the
            // router does.
            if (i != 1) {
              data.drain(data.length());
              return i == 0 ? FilterDataStatus::StopIterationNoBuffer : FilterDataStatus::Continue;
            }
            return FilterDataStatus::Continue;
          }));
      ON_CALL(*filters_[i], encodeHeaders(_, _))
          .WillByDefault(
              Invoke([this, i](ResponseHeaderMap&, bool) { return encode_headers_[i]; }));
    }

    EXPECT_CALL(filter_factory_, createFilterChain(_))
        .WillRepeatedly(Invoke([this](FilterChainFactoryCallbacks& callbacks) -> bool {
          constexpr std::array<absl::string_view, 3> names{"filter0", "filter1", "filter2"};
          for (size_t i = 0; i < filters_.size(); i++) {
            callbacks.setFilterConfigName(names[i]);
            createStreamFilterFactoryCb(filters_[i])(callbacks);
          }
          return true;
        }));
    ON_CALL(filter_manager_callbacks_, requestHeaders())
        .WillByDefault(Return(makeOptRef(*request_headers_)));
    ON_CALL(filter_manager_callbacks_, encodeHeaders(_, _))
        .WillByDefault(Invoke(
            [this](ResponseHeaderMap&, bool end_stream) { sent_headers_.push_back(end_stream); }));

    filter_manager_->createDownstreamFilterChain();
    filter_manager_->requestHeadersInitialized();
  }

  void decodeData(absl::string_view body, bool end_stream) {
    Buffer::OwnedImpl data(body);
    filter_manager_->decodeData(data, end_stream);
  }

  // The response is originated by the last decoder filter, i.e. the first encoder filter.
  void encodeHeaders(bool end_stream) {
    filters_[2]->decoder_callbacks_->encodeHeaders(
        std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
        end_stream, "details");
  }

  // Filter 0 consumes the whole request and filter 1 resumes before filter 0 injects the body.
  void resumeBeforeInjectedBody() {
    decode_headers_[1] = FilterHeadersStatus::StopIteration;
    filter_manager_->decodeHeaders(*request_headers_, false);
    decodeData("aaa", true);
    filters_[1]->decoder_callbacks_->continueDecoding();
  }

  TestScopedRuntime scoped_runtime_;
  std::array<std::shared_ptr<MockStreamFilter>, 3> filters_;
  std::array<FilterHeadersStatus, 3> decode_headers_{
      FilterHeadersStatus::Continue, FilterHeadersStatus::Continue, FilterHeadersStatus::Continue};
  std::array<FilterHeadersStatus, 3> encode_headers_{
      FilterHeadersStatus::Continue, FilterHeadersStatus::Continue, FilterHeadersStatus::Continue};
  std::array<std::vector<bool>, 3> decoded_headers_;
  std::array<Chunks, 3> decoded_data_;
  RequestHeaderMapPtr request_headers_{
      new TestRequestHeaderMapImpl{{":authority", "host"}, {":path", "/"}, {":method", "POST"}}};
  std::vector<bool> sent_headers_;
};

TEST_F(FilterManagerObservedEndStreamTest, ResumedFilterDoesNotEndStreamBeforeInjectedBody) {
  initializeChain(true);
  resumeBeforeInjectedBody();
  // The end of stream has not reached filter 1 yet.
  EXPECT_EQ(std::vector<bool>{false}, decoded_headers_[2]);
  EXPECT_TRUE(decoded_data_[2].empty());

  Buffer::OwnedImpl body("aaa");
  filters_[0]->decoder_callbacks_->injectDecodedDataToFilterChain(body, true);
  EXPECT_EQ((Chunks{{"aaa", true}}), decoded_data_[2]);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerObservedEndStreamTest, ResumedFilterEndsStreamEarlyWithoutGuard) {
  initializeChain(false);
  resumeBeforeInjectedBody();
  // The stream-level flag ends the stream at filter 2 before filter 0 injects the body.
  EXPECT_EQ((Chunks{{"", true}}), decoded_data_[2]);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerObservedEndStreamTest, InjectedDecodedHeadersWithEndStreamSetMarker) {
  initializeChain(true);
  decode_headers_[0] = FilterHeadersStatus::StopIteration;
  filter_manager_->decodeHeaders(*request_headers_, false);
  auto* filter = dynamic_cast<ActiveStreamDecoderFilter*>(filters_[0]->decoder_callbacks_);
  ASSERT_NE(nullptr, filter);
  EXPECT_FALSE(filter->observedEndStream());

  filters_[0]->decoder_callbacks_->injectDecodedHeadersToFilterChain(true);
  EXPECT_EQ(std::vector<bool>{true}, decoded_headers_[1]);
  EXPECT_TRUE(filter->observedEndStream());

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerObservedEndStreamTest, InjectedEncodedHeadersWithEndStreamSetMarker) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  encode_headers_[2] = FilterHeadersStatus::StopIteration;
  encodeHeaders(false);
  auto* filter = dynamic_cast<ActiveStreamEncoderFilter*>(filters_[2]->encoder_callbacks_);
  ASSERT_NE(nullptr, filter);
  EXPECT_FALSE(filter->observedEndStream());

  filters_[2]->encoder_callbacks_->injectEncodedHeadersToFilterChain(true);
  EXPECT_EQ(std::vector<bool>{true}, sent_headers_);
  EXPECT_TRUE(filter->observedEndStream());

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerObservedEndStreamTest, InjectedDecodedDataKeepsStreamEndStream) {
  // The legacy flag would rewrite the stream-level flag; the positional marker ignores it.
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.ext_proc_inject_data_with_state_update", "true"}});
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);
  EXPECT_TRUE(filter_manager_->decoderObservedEndStream());

  Buffer::OwnedImpl chunk1("a1");
  filters_[0]->decoder_callbacks_->injectDecodedDataToFilterChain(chunk1, false);
  EXPECT_TRUE(filter_manager_->decoderObservedEndStream());
  Buffer::OwnedImpl chunk2("a2");
  filters_[0]->decoder_callbacks_->injectDecodedDataToFilterChain(chunk2, true);
  EXPECT_TRUE(filter_manager_->decoderObservedEndStream());
  EXPECT_EQ((Chunks{{"a1", false}, {"a2", true}}), decoded_data_[2]);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerObservedEndStreamTest, HalfCloseKeepsInjectedRequestBodyUntilInjectionEnds) {
  initializeChain(true);
  ON_CALL(filter_manager_callbacks_, isHalfCloseEnabled()).WillByDefault(Return(true));
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);
  Buffer::OwnedImpl chunk1("a1");
  filters_[0]->decoder_callbacks_->injectDecodedDataToFilterChain(chunk1, false);

  // Filter 0 is still injecting, so a complete response does not close the stream yet.
  EXPECT_CALL(filter_manager_callbacks_, endStream()).Times(0);
  encodeHeaders(true);
  testing::Mock::VerifyAndClearExpectations(&filter_manager_callbacks_);

  EXPECT_CALL(filter_manager_callbacks_, endStream());
  Buffer::OwnedImpl chunk2("a2");
  filters_[0]->decoder_callbacks_->injectDecodedDataToFilterChain(chunk2, true);
  EXPECT_EQ((Chunks{{"a1", false}, {"a2", true}}), decoded_data_[2]);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerObservedEndStreamTest, RecreateStreamRefusedWhileEarlierFilterIsInjecting) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);
  Buffer::OwnedImpl chunk1("a1");
  filters_[0]->decoder_callbacks_->injectDecodedDataToFilterChain(chunk1, false);

  EXPECT_CALL(filter_manager_callbacks_, recreateStream(_)).Times(0);
  EXPECT_FALSE(filters_[2]->decoder_callbacks_->recreateStream(nullptr));

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerObservedEndStreamTest, RecreateStreamAllowedAfterInjectionEnds) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);
  Buffer::OwnedImpl chunk1("a1");
  filters_[0]->decoder_callbacks_->injectDecodedDataToFilterChain(chunk1, false);
  Buffer::OwnedImpl chunk2("a2");
  filters_[0]->decoder_callbacks_->injectDecodedDataToFilterChain(chunk2, true);

  EXPECT_CALL(filter_manager_callbacks_, recreateStream(_));
  EXPECT_TRUE(filters_[2]->decoder_callbacks_->recreateStream(nullptr));

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerObservedEndStreamTest, InjectionWithoutGuardLeavesRecreateToStreamFlag) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.ext_proc_inject_data_with_state_update", "false"}});
  initializeChain(false);
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);
  Buffer::OwnedImpl chunk1("a1");
  filters_[0]->decoder_callbacks_->injectDecodedDataToFilterChain(chunk1, false);

  // Legacy behavior: nothing tracks the pending injection.
  EXPECT_CALL(filter_manager_callbacks_, recreateStream(_));
  EXPECT_TRUE(filters_[2]->decoder_callbacks_->recreateStream(nullptr));

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerObservedEndStreamTest, ResumedEncoderFilterDoesNotEndStreamBeforeInjectedBody) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  // Filter 2, the first encoder filter, consumes the response body to inject it later.
  ON_CALL(*filters_[2], encodeData(_, _)).WillByDefault(Invoke([](Buffer::Instance& data, bool) {
    data.drain(data.length());
    return FilterDataStatus::StopIterationNoBuffer;
  }));
  std::vector<std::pair<std::string, bool>> sent_data;
  ON_CALL(filter_manager_callbacks_, encodeData(_, _))
      .WillByDefault(Invoke([&sent_data](Buffer::Instance& data, bool end_stream) {
        sent_data.emplace_back(data.toString(), end_stream);
        data.drain(data.length());
      }));
  encode_headers_[1] = FilterHeadersStatus::StopIteration;
  encodeHeaders(false);
  Buffer::OwnedImpl response_body("aaa");
  filters_[2]->decoder_callbacks_->encodeData(response_body, true);

  filters_[1]->encoder_callbacks_->continueEncoding();
  // The end of stream has not reached filter 1 yet.
  EXPECT_EQ(std::vector<bool>{false}, sent_headers_);
  EXPECT_TRUE(sent_data.empty());

  Buffer::OwnedImpl body("aaa");
  filters_[2]->encoder_callbacks_->injectEncodedDataToFilterChain(body, true);
  EXPECT_EQ((Chunks{{"aaa", true}}), sent_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerObservedEndStreamTest, RecreateStreamRefusedWhileInjectingByDefault) {
  // Default runtime: the inject guard rewrites the stream-level flag.
  initializeChain(false);
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);
  Buffer::OwnedImpl chunk1("a1");
  filters_[0]->decoder_callbacks_->injectDecodedDataToFilterChain(chunk1, false);

  EXPECT_FALSE(filter_manager_->decoderObservedEndStream());
  EXPECT_CALL(filter_manager_callbacks_, recreateStream(_)).Times(0);
  EXPECT_FALSE(filters_[2]->decoder_callbacks_->recreateStream(nullptr));

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerObservedEndStreamTest, ClientEndStreamAfterInjectionAllowsRecreateStream) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", false);
  Buffer::OwnedImpl chunk1("a1");
  filters_[0]->decoder_callbacks_->injectDecodedDataToFilterChain(chunk1, false);
  EXPECT_TRUE(filter_manager_->decoderInjectionPending());

  // Same as the stream-level flag without per-filter buffer: the client's end of stream wins.
  decodeData("bbb", true);
  EXPECT_FALSE(filter_manager_->decoderInjectionPending());
  EXPECT_CALL(filter_manager_callbacks_, recreateStream(_));
  EXPECT_TRUE(filters_[2]->decoder_callbacks_->recreateStream(nullptr));

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerObservedEndStreamTest, ClientTrailersAfterInjectionAllowRecreateStream) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", false);
  Buffer::OwnedImpl chunk1("a1");
  filters_[0]->decoder_callbacks_->injectDecodedDataToFilterChain(chunk1, false);
  EXPECT_TRUE(filter_manager_->decoderInjectionPending());

  TestRequestTrailerMapImpl trailers{{"foo", "bar"}};
  filter_manager_->decodeTrailers(trailers);
  EXPECT_FALSE(filter_manager_->decoderInjectionPending());
  EXPECT_CALL(filter_manager_callbacks_, recreateStream(_));
  EXPECT_TRUE(filters_[2]->decoder_callbacks_->recreateStream(nullptr));

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest,
       LaterFilterResumingFirstDoesNotSendEarlierHeldRequestBody) {
  initializeChain(true);
  records_[0].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);

  // Filter 1 resumes before filter 0, which still holds the body.
  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ(std::vector<bool>{false}, records_[2].decoded_headers);
  EXPECT_TRUE(records_[2].decoded_data.empty());
  EXPECT_EQ(nullptr, filters_[1]->decoder_callbacks_->decodingBuffer());

  filters_[0]->decoder_callbacks_->modifyDecodingBuffer(
      [](Buffer::Instance& buffer) { buffer.add("!"); });
  filters_[0]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"aaa!", true}}), records_[1].decoded_data);
  EXPECT_EQ((Chunks{{"aaa!", true}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, LaterFilterResumingFirstSendsEarlierHeldBodyWhenDisabled) {
  initializeChain(false);
  records_[0].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);

  // Legacy behavior: the body held by filter 0 skips filter 1 and ends the stream.
  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_TRUE(records_[1].decoded_data.empty());
  EXPECT_EQ((Chunks{{"aaa", true}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest,
       LaterFilterResumingFirstDoesNotSendEarlierHeldResponseBody) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  // Filter 2 is the first encoder filter.
  records_[2].encode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };
  records_[1].encode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  encodeHeaders(false);
  encodeData("aaa", true);

  filters_[1]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ(std::vector<bool>{false}, sent_headers_);
  EXPECT_TRUE(sent_data_.empty());
  EXPECT_EQ(nullptr, filters_[1]->encoder_callbacks_->encodingBuffer());

  filters_[2]->encoder_callbacks_->modifyEncodingBuffer(
      [](Buffer::Instance& buffer) { buffer.add("!"); });
  filters_[2]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ((Chunks{{"aaa!", true}}), records_[1].encoded_data);
  EXPECT_EQ((Chunks{{"aaa!", true}}), sent_data_);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, RouterKeepsRetryBodyWhenInjectionMakesItLatest) {
  initializeChain(true);
  // Filter 0 holds the body and injects it later.
  records_[0].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationNoBuffer;
  };
  // Filter 1 replaces the body and drops the original one.
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  records_[1].decode_data = [](Buffer::Instance& data, bool) {
    data.drain(data.length());
    return FilterDataStatus::Continue;
  };
  // Filter 2 keeps the body for retries, as the router does.
  records_[2].decode_data = [this](Buffer::Instance& data, bool) {
    filters_[2]->decoder_callbacks_->addDecodedData(data, true);
    return FilterDataStatus::StopIterationNoBuffer;
  };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);

  Buffer::OwnedImpl replacement("RRR");
  filters_[1]->decoder_callbacks_->addDecodedData(replacement, false);
  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"RRR", false}}), records_[2].decoded_data);

  Buffer::OwnedImpl chunk("aaa");
  filters_[0]->decoder_callbacks_->injectDecodedDataToFilterChain(chunk, true);
  EXPECT_EQ((Chunks{{"RRR", false}, {"", true}}), records_[2].decoded_data);
  EXPECT_EQ("RRR", filters_[2]->decoder_callbacks_->decodingBuffer()->toString());

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, BodyAddedBeforeDataReachedFilterPrecedesEarlierHeldBody) {
  initializeChain(true);
  records_[0].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };
  records_[1].decode_headers = [](bool) { return FilterHeadersStatus::StopIteration; };
  records_[1].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);

  Buffer::OwnedImpl added("RRR");
  filters_[1]->decoder_callbacks_->addDecodedData(added, false);
  filters_[0]->decoder_callbacks_->continueDecoding();
  EXPECT_TRUE(records_[2].decoded_data.empty());
  // Filter 1 keeps its own buffer, so the data reaching it follows what it already holds.
  EXPECT_EQ("RRRaaa", filters_[1]->decoder_callbacks_->decodingBuffer()->toString());

  filters_[1]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"RRRaaa", true}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, DroppingKeptBodyReleasesWatermarkHeldByEarlierFilter) {
  initializeChain(true);
  filters_[0]->decoder_callbacks_->setBufferLimit(8);
  int calls = 0;
  // Filter 0 passes the first frame and then waits with a watermark, as lua does in an httpCall.
  records_[0].decode_data = [&calls](Buffer::Instance&, bool) {
    return calls++ == 0 ? FilterDataStatus::Continue : FilterDataStatus::StopIterationAndWatermark;
  };
  // Filter 2 keeps the body for retries and drops it once it gives up, as the router does.
  records_[2].decode_data = [this](Buffer::Instance& data, bool) {
    const Buffer::Instance* kept = filters_[2]->decoder_callbacks_->decodingBuffer();
    if (kept != nullptr && kept->length() + data.length() > 8) {
      filters_[2]->decoder_callbacks_->modifyDecodingBuffer(
          [](Buffer::Instance& buffer) { buffer.drain(buffer.length()); });
      data.drain(data.length());
      return FilterDataStatus::Continue;
    }
    filters_[2]->decoder_callbacks_->addDecodedData(data, true);
    return FilterDataStatus::StopIterationNoBuffer;
  };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("kkkkkk", false);

  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterAboveWriteBufferHighWatermark());
  decodeData("hhhhh", false);
  testing::Mock::VerifyAndClearExpectations(&filter_manager_callbacks_);

  EXPECT_CALL(filter_manager_callbacks_, onDecoderFilterBelowWriteBufferLowWatermark());
  filters_[0]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ(0, filters_[2]->decoder_callbacks_->decodingBuffer()->length());

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, AddedReplayedDataIsForwardedOnContinueWithoutOtherGuard) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.filter_manager_forward_added_data_on_continue", "false"}});
  initializeChain(true);
  records_[0].decode_data = [](Buffer::Instance&, bool) {
    return FilterDataStatus::StopIterationAndBuffer;
  };
  // Filter 1 buffers the replayed frame through addDecodedData() and continues.
  records_[1].decode_data = [this](Buffer::Instance& data, bool) {
    filters_[1]->decoder_callbacks_->addDecodedData(data, false);
    return FilterDataStatus::Continue;
  };
  filter_manager_->decodeHeaders(*request_headers_, false);
  decodeData("aaa", true);

  filters_[0]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((Chunks{{"aaa", true}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest,
       BodyAddedWhileResumingHeadersIsSentWithResumingFilterBody) {
  initializeChain(true);
  records_[0].decode_headers = [this](bool) {
    Buffer::OwnedImpl data("aa");
    filters_[0]->decoder_callbacks_->addDecodedData(data, false);
    return FilterHeadersStatus::StopIteration;
  };
  records_[1].decode_headers = [this](bool) {
    Buffer::OwnedImpl data("bb");
    filters_[1]->decoder_callbacks_->addDecodedData(data, false);
    return FilterHeadersStatus::Continue;
  };

  filter_manager_->decodeHeaders(*request_headers_, true);
  EXPECT_TRUE(records_[1].decoded_headers.empty());

  // Filter 1 adds its body while filter 0 resumes the headers.
  filters_[0]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((std::vector<bool>{false}), records_[1].decoded_headers);
  EXPECT_EQ((std::vector<bool>{false}), records_[2].decoded_headers);
  EXPECT_EQ((Chunks{{"aabb", true}}), records_[1].decoded_data);
  EXPECT_EQ((Chunks{{"aabb", true}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, BodyAddedWhileResumingHeadersIsSentWithStreamBuffer) {
  initializeChain(false);
  records_[0].decode_headers = [this](bool) {
    Buffer::OwnedImpl data("aa");
    filters_[0]->decoder_callbacks_->addDecodedData(data, false);
    return FilterHeadersStatus::StopIteration;
  };
  records_[1].decode_headers = [this](bool) {
    Buffer::OwnedImpl data("bb");
    filters_[1]->decoder_callbacks_->addDecodedData(data, false);
    return FilterHeadersStatus::Continue;
  };

  filter_manager_->decodeHeaders(*request_headers_, true);
  EXPECT_TRUE(records_[1].decoded_headers.empty());

  // Filter 1 adds its body while filter 0 resumes the headers.
  filters_[0]->decoder_callbacks_->continueDecoding();
  EXPECT_EQ((std::vector<bool>{false}), records_[1].decoded_headers);
  EXPECT_EQ((std::vector<bool>{false}), records_[2].decoded_headers);
  EXPECT_EQ((Chunks{{"aabb", true}}), records_[1].decoded_data);
  EXPECT_EQ((Chunks{{"aabb", true}}), records_[2].decoded_data);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest,
       ResponseBodyAddedWhileResumingHeadersIsSentWithResumingFilterBody) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, true);
  records_[2].encode_headers = [this](bool) {
    Buffer::OwnedImpl data("aa");
    filters_[2]->encoder_callbacks_->addEncodedData(data, false);
    return FilterHeadersStatus::StopIteration;
  };
  records_[1].encode_headers = [this](bool) {
    Buffer::OwnedImpl data("bb");
    filters_[1]->encoder_callbacks_->addEncodedData(data, false);
    return FilterHeadersStatus::Continue;
  };

  encodeHeaders(true);
  EXPECT_TRUE(records_[1].encoded_headers.empty());

  // Filter 1 adds its body while filter 2 resumes the headers.
  filters_[2]->encoder_callbacks_->continueEncoding();
  EXPECT_EQ((std::vector<bool>{false}), sent_headers_);
  EXPECT_EQ((Chunks{{"aabb", true}}), records_[1].encoded_data);
  EXPECT_EQ((Chunks{{"aabb", true}}), sent_data_);

  filter_manager_->destroyFilters();
}

TEST_F(FilterManagerPerFilterBufferTest, ModifyBufferWithoutBufferedDataIsEnvoyBug) {
  initializeChain(true);
  filter_manager_->decodeHeaders(*request_headers_, false);
  encodeHeaders(false);

  // Filter 1 holds nothing of its own.
  EXPECT_ENVOY_BUG(filters_[1]->decoder_callbacks_->modifyDecodingBuffer(
                       [](Buffer::Instance& buffer) { buffer.add("!"); }),
                   "modifyDecodingBuffer() called by a filter that holds no buffered data");
  EXPECT_ENVOY_BUG(filters_[1]->encoder_callbacks_->modifyEncodingBuffer(
                       [](Buffer::Instance& buffer) { buffer.add("!"); }),
                   "modifyEncodingBuffer() called by a filter that holds no buffered data");

  filter_manager_->destroyFilters();
}

class TestBaseFilterManager : public FilterManager {
public:
  TestBaseFilterManager(FilterManagerCallbacks& filter_manager_callbacks,
                        Event::Dispatcher& dispatcher, OptRef<const Network::Connection> connection,
                        uint64_t stream_id, Buffer::BufferMemoryAccountSharedPtr account,
                        bool proxy_100_continue, uint32_t buffer_limit,
                        StreamInfo::StreamInfo& stream_info)
      : FilterManager(filter_manager_callbacks, dispatcher, connection, stream_id,
                      std::move(account), proxy_100_continue, buffer_limit),
        stream_info_(stream_info) {}

  using FilterManager::DeferredLocalReplyScope;

  StreamInfo::StreamInfo& streamInfo() override { return stream_info_; }
  const StreamInfo::StreamInfo& streamInfo() const override { return stream_info_; }

private:
  StreamInfo::StreamInfo& stream_info_;
};

class CustomHooksFilterManager : public TestBaseFilterManager {
public:
  CustomHooksFilterManager(FilterManagerCallbacks& filter_manager_callbacks,
                           Event::Dispatcher& dispatcher,
                           OptRef<const Network::Connection> connection, uint64_t stream_id,
                           Buffer::BufferMemoryAccountSharedPtr account, bool proxy_100_continue,
                           uint32_t buffer_limit, StreamInfo::StreamInfo& stream_info,
                           StreamInfo::StreamInfo& local_reply_stream_info)
      : TestBaseFilterManager(filter_manager_callbacks, dispatcher, connection, stream_id,
                              std::move(account), proxy_100_continue, buffer_limit, stream_info),
        local_reply_stream_info_(local_reply_stream_info) {}

  std::function<void()> on_before_local_reply_;
  std::function<void(ResponseHeaderMap&)> finalize_headers_;

protected:
  void onBeforeLocalReply() override {
    if (on_before_local_reply_) {
      on_before_local_reply_();
    }
  }
  StreamInfo::StreamInfo& localReplyStreamInfo() override { return local_reply_stream_info_; }
  void finalizeLocalReplyHeaders(ResponseHeaderMap& headers) override {
    if (finalize_headers_) {
      finalize_headers_(headers);
    }
  }

private:
  StreamInfo::StreamInfo& local_reply_stream_info_;
};

// Tests for the local reply pipeline on the base FilterManager, which the upstream filter manager
// uses. The filter chain is filter_1_ (a stream filter) followed by filter_2_ (a decoder filter).
class BaseFilterManagerTest : public FilterManagerTest {
public:
  enum class EncodePhase { Headers, Data, Trailers };

  void setupFilterChainAndRequest(absl::string_view method, bool grpc) {
    EXPECT_CALL(*filter_1_, setDecoderFilterCallbacks(_));
    EXPECT_CALL(*filter_1_, setEncoderFilterCallbacks(_));
    EXPECT_CALL(*filter_2_, setDecoderFilterCallbacks(_));
    EXPECT_CALL(filter_factory_, createFilterChain(_))
        .WillOnce([this](FilterChainFactoryCallbacks& callbacks) -> bool {
          callbacks.setFilterConfigName("filter_1");
          createStreamFilterFactoryCb(filter_1_)(callbacks);
          callbacks.setFilterConfigName("filter_2");
          createDecoderFilterFactoryCb(filter_2_)(callbacks);
          return true;
        });
    base_fm_->createFilterChain(filter_factory_);

    request_headers_ = std::make_unique<TestRequestHeaderMapImpl>(TestRequestHeaderMapImpl{
        {":authority", "host"}, {":path", "/"}, {":method", std::string(method)}});
    if (grpc) {
      request_headers_->setContentType(Headers::get().ContentTypeValues.Grpc);
    }
    ON_CALL(filter_manager_callbacks_, requestHeaders())
        .WillByDefault(Return(makeOptRef(*request_headers_)));
    base_fm_->requestHeadersInitialized();
  }

  void initializeBaseFilterManager(absl::string_view method = "GET", bool grpc = false) {
    base_fm_ = std::make_unique<TestBaseFilterManager>(
        filter_manager_callbacks_, dispatcher_, connection_, 0, nullptr, true, 10000, stream_info_);
    setupFilterChainAndRequest(method, grpc);
  }

  CustomHooksFilterManager& initializeCustomHooksFilterManager(absl::string_view method = "GET",
                                                               bool grpc = false) {
    auto custom_fm = std::make_unique<CustomHooksFilterManager>(
        filter_manager_callbacks_, dispatcher_, connection_, 0, nullptr, true, 10000, stream_info_,
        local_reply_stream_info_);
    auto& ref = *custom_fm;
    base_fm_ = std::move(custom_fm);
    setupFilterChainAndRequest(method, grpc);
    return ref;
  }

  void expectDecodeComplete() {
    EXPECT_CALL(*filter_1_, decodeComplete());
    EXPECT_CALL(*filter_2_, decodeComplete());
  }

  void decodeHeaderOnlyRequest() {
    EXPECT_CALL(*filter_1_, decodeHeaders(_, true)).WillOnce(Return(FilterHeadersStatus::Continue));
    EXPECT_CALL(*filter_2_, decodeHeaders(_, true)).WillOnce(Return(FilterHeadersStatus::Continue));
    expectDecodeComplete();
    base_fm_->decodeHeaders(*request_headers_, true);
  }

  void expectOnLocalReply(int times = 1) {
    EXPECT_CALL(*filter_1_, onLocalReply(_))
        .Times(times)
        .WillRepeatedly(Return(LocalErrorStatus::Continue));
    EXPECT_CALL(*filter_2_, onLocalReply(_))
        .Times(times)
        .WillRepeatedly(Return(LocalErrorStatus::Continue));
  }

  void expectDestroyFilters() {
    EXPECT_CALL(*filter_1_, onDestroy()).WillOnce([this]() { filters_destroyed_ = true; });
    EXPECT_CALL(*filter_2_, onDestroy()).WillOnce([this]() { filters_destroyed_ = true; });
  }

  void destroyFiltersNow() {
    expectDestroyFilters();
    base_fm_->destroyFilters();
  }

  // Makes the end of the encoded response destroy the filters synchronously, the way the upstream
  // request is cleaned up when an upstream filter local reply completes or is retried.
  void destroyFiltersOnEndStream() {
    expectDestroyFilters();
    EXPECT_CALL(filter_manager_callbacks_, endStream()).WillOnce([this]() {
      base_fm_->destroyFilters();
    });
  }

  void destroyFiltersOnReset() {
    expectDestroyFilters();
    EXPECT_CALL(filter_manager_callbacks_, resetStream(_, _))
        .WillOnce([this](StreamResetReason, absl::string_view) { base_fm_->destroyFilters(); });
  }

  void startUpstreamResponseHeaders() {
    EXPECT_CALL(*filter_1_, encodeHeaders(_, false))
        .WillOnce(Return(FilterHeadersStatus::Continue));
    // Simulate UpstreamRequestFilterManagerCallbacks::encodeHeaders moving response_headers_ out,
    // verifying subsequent local replies still detect started responses via
    // non_100_response_headers_encoded_.
    EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false))
        .WillOnce([this](ResponseHeaderMap&, bool) {
          filter_manager_callbacks_.response_headers_.reset();
        });
    filter_2_->callbacks_->encodeHeaders(
        std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
        false, "via_upstream");
  }

  void runAbortedLocalReplySkipsBodyTest(
      bool send_outside_decode, int expected_on_local_reply_calls,
      std::function<FilterHeadersStatus(ResponseHeaderMap&)> on_encode_headers) {
    initializeBaseFilterManager();
    expectOnLocalReply(expected_on_local_reply_calls);
    ON_CALL(*filter_1_, encodeData(_, _))
        .WillByDefault(Return(FilterDataStatus::StopIterationNoBuffer));
    EXPECT_CALL(*filter_1_, encodeData(_, _)).Times(0);

    EXPECT_CALL(*filter_1_, encodeHeaders(_, false))
        .WillOnce([on_encode_headers](ResponseHeaderMap& headers, bool) {
          EXPECT_EQ("400", headers.getStatusValue());
          return on_encode_headers(headers);
        });

    if (send_outside_decode) {
      decodeHeaderOnlyRequest();
      filter_2_->callbacks_->sendLocalReply(Code::BadRequest, "decoder_body", nullptr, std::nullopt,
                                            "decoder_local_reply");
    } else {
      EXPECT_CALL(*filter_1_, decodeHeaders(_, true))
          .WillOnce(Return(FilterHeadersStatus::Continue));
      EXPECT_CALL(*filter_2_, decodeHeaders(_, true))
          .WillOnce([this](RequestHeaderMap&, bool) -> FilterHeadersStatus {
            filter_2_->callbacks_->sendLocalReply(Code::BadRequest, "decoder_body", nullptr,
                                                  std::nullopt, "decoder_local_reply");
            return FilterHeadersStatus::StopIteration;
          });
      expectDecodeComplete();
      base_fm_->decodeHeaders(*request_headers_, true);
    }
    destroyFiltersNow();
  }

  void runLocalReplyInEncodeDestroyingFiltersTest(EncodePhase phase) {
    initializeBaseFilterManager();
    decodeHeaderOnlyRequest();
    expectOnLocalReply();
    EXPECT_CALL(*filter_1_, encodeComplete()).Times(0);

    switch (phase) {
    case EncodePhase::Headers: {
      destroyFiltersOnEndStream();
      EXPECT_CALL(*filter_1_, encodeHeaders(_, true))
          .WillOnce([this](ResponseHeaderMap&, bool) -> FilterHeadersStatus {
            filter_1_->encoder_callbacks_->sendLocalReply(Code::ServiceUnavailable, "", nullptr,
                                                          std::nullopt, "encode_headers_error");
            return FilterHeadersStatus::StopIteration;
          });
      EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, true));
      filter_2_->callbacks_->encodeHeaders(std::make_unique<TestResponseHeaderMapImpl>(
                                               TestResponseHeaderMapImpl{{":status", "200"}}),
                                           true, "via_upstream");
      break;
    }
    case EncodePhase::Data: {
      startUpstreamResponseHeaders();
      destroyFiltersOnReset();
      EXPECT_CALL(*filter_1_, encodeData(_, true))
          .WillOnce([this](Buffer::Instance&, bool) -> FilterDataStatus {
            filter_1_->encoder_callbacks_->sendLocalReply(Code::InternalServerError, "body_error",
                                                          nullptr, std::nullopt,
                                                          "encode_data_error");
            return FilterDataStatus::StopIterationNoBuffer;
          });
      EXPECT_CALL(filter_manager_callbacks_, encodeData(_, _)).Times(0);
      Buffer::OwnedImpl response_body("ok_body");
      filter_2_->callbacks_->encodeData(response_body, true);
      break;
    }
    case EncodePhase::Trailers: {
      startUpstreamResponseHeaders();
      destroyFiltersOnReset();
      EXPECT_CALL(*filter_1_, encodeTrailers(_))
          .WillOnce([this](ResponseTrailerMap&) -> FilterTrailersStatus {
            filter_1_->encoder_callbacks_->sendLocalReply(Code::InternalServerError,
                                                          "trailer_error", nullptr, std::nullopt,
                                                          "encode_trailers_error");
            return FilterTrailersStatus::Continue;
          });
      EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(_)).Times(0);
      EXPECT_CALL(filter_manager_callbacks_, endStream()).Times(0);
      filter_2_->callbacks_->encodeTrailers(std::make_unique<TestResponseTrailerMapImpl>(
          TestResponseTrailerMapImpl{{"x-trailer", "1"}}));
      break;
    }
    }
    EXPECT_TRUE(filters_destroyed_);
  }

  void runHeaderOnlyLocalReplyTest(absl::string_view method, bool grpc,
                                   absl::string_view expected_status,
                                   absl::string_view expected_grpc_status = "") {
    initializeBaseFilterManager(method, grpc);

    EXPECT_CALL(*filter_1_, decodeHeaders(_, true)).WillOnce(Return(FilterHeadersStatus::Continue));
    EXPECT_CALL(*filter_2_, decodeHeaders(_, true))
        .WillOnce([this](RequestHeaderMap&, bool) -> FilterHeadersStatus {
          filter_2_->callbacks_->sendLocalReply(Code::ServiceUnavailable, "local_reply_body",
                                                nullptr, std::nullopt, "base_fm_local_reply");
          return FilterHeadersStatus::StopIteration;
        });
    expectDecodeComplete();
    expectOnLocalReply();
    EXPECT_CALL(*filter_1_, encodeHeaders(_, true))
        .WillOnce([&](ResponseHeaderMap& headers, bool) -> FilterHeadersStatus {
          EXPECT_EQ(expected_status, headers.getStatusValue());
          if (!expected_grpc_status.empty()) {
            EXPECT_EQ(expected_grpc_status, headers.getGrpcStatusValue());
            EXPECT_EQ("local_reply_body", headers.getGrpcMessageValue());
          }
          return FilterHeadersStatus::Continue;
        });
    EXPECT_CALL(*filter_1_, encodeComplete());
    EXPECT_CALL(*filter_1_, encodeData(_, _)).Times(0);
    EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, true));
    EXPECT_CALL(filter_manager_callbacks_, encodeData(_, _)).Times(0);
    EXPECT_CALL(filter_manager_callbacks_, endStream());

    base_fm_->decodeHeaders(*request_headers_, true);
    destroyFiltersNow();
  }

  NiceMock<StreamInfo::MockStreamInfo> stream_info_;
  NiceMock<StreamInfo::MockStreamInfo> local_reply_stream_info_;
  std::shared_ptr<StrictMock<MockStreamFilter>> filter_1_{
      std::make_shared<StrictMock<MockStreamFilter>>()};
  std::shared_ptr<StrictMock<MockStreamDecoderFilter>> filter_2_{
      std::make_shared<StrictMock<MockStreamDecoderFilter>>()};
  RequestHeaderMapPtr request_headers_;
  bool filters_destroyed_{false};
  std::unique_ptr<TestBaseFilterManager> base_fm_;
};

TEST_F(BaseFilterManagerTest, SendLocalReplyViaFilterChain) {
  initializeBaseFilterManager();

  EXPECT_CALL(*filter_1_, decodeHeaders(_, true)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_2_, decodeHeaders(_, true))
      .WillOnce([this](RequestHeaderMap&, bool) -> FilterHeadersStatus {
        filter_2_->callbacks_->sendLocalReply(
            Code::ServiceUnavailable, "local_reply_body",
            [](ResponseHeaderMap& headers) {
              headers.addCopy(LowerCaseString("x-local-reply"), "true");
            },
            std::nullopt, "base_fm_local_reply");
        return FilterHeadersStatus::StopIteration;
      });
  expectDecodeComplete();
  expectOnLocalReply();

  EXPECT_CALL(*filter_1_, encodeHeaders(_, false))
      .WillOnce([](ResponseHeaderMap& headers, bool) -> FilterHeadersStatus {
        EXPECT_EQ("503", headers.getStatusValue());
        EXPECT_EQ("true",
                  headers.get(LowerCaseString("x-local-reply"))[0]->value().getStringView());
        headers.addCopy(LowerCaseString("x-encoder-modified"), "1");
        return FilterHeadersStatus::Continue;
      });
  EXPECT_CALL(*filter_1_, encodeData(_, true))
      .WillOnce([](Buffer::Instance& data, bool) -> FilterDataStatus {
        EXPECT_EQ("local_reply_body", data.toString());
        return FilterDataStatus::Continue;
      });
  EXPECT_CALL(*filter_1_, encodeComplete());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false))
      .WillOnce([](ResponseHeaderMap& headers, bool) {
        EXPECT_EQ("1",
                  headers.get(LowerCaseString("x-encoder-modified"))[0]->value().getStringView());
      });
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, true));
  EXPECT_CALL(filter_manager_callbacks_, endStream());
  // The default localReplyStreamInfo() records the details on streamInfo(), and the callbacks are
  // told about the local reply.
  EXPECT_CALL(stream_info_, setResponseCodeDetails(absl::string_view("base_fm_local_reply")));
  EXPECT_CALL(filter_manager_callbacks_, onLocalReply(Code::ServiceUnavailable));

  base_fm_->decodeHeaders(*request_headers_, true);
  destroyFiltersNow();
}

TEST_F(BaseFilterManagerTest, LocalReplyCustomizationHooksOrder) {
  CustomHooksFilterManager& custom_fm = initializeCustomHooksFilterManager();
  std::vector<std::string> call_order;

  custom_fm.on_before_local_reply_ = [&call_order]() {
    call_order.emplace_back("onBeforeLocalReply");
  };
  custom_fm.finalize_headers_ = [&call_order](ResponseHeaderMap& headers) {
    call_order.emplace_back("finalizeLocalReplyHeaders");
    headers.setCopy(LowerCaseString("x-hook-order"), "finalized");
    headers.setCopy(LowerCaseString("x-finalized-only"), "1");
  };

  EXPECT_CALL(stream_info_, setResponseCodeDetails(_)).Times(0);
  EXPECT_CALL(local_reply_stream_info_,
              setResponseCodeDetails(absl::string_view("custom_hooks_details")));
  EXPECT_CALL(*filter_1_, onLocalReply(_)).WillOnce([&call_order](const auto&) {
    call_order.emplace_back("onLocalReply:filter_1");
    return LocalErrorStatus::Continue;
  });
  EXPECT_CALL(*filter_2_, onLocalReply(_)).WillOnce([&call_order](const auto&) {
    call_order.emplace_back("onLocalReply:filter_2");
    return LocalErrorStatus::Continue;
  });

  EXPECT_CALL(*filter_1_, decodeHeaders(_, true)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_2_, decodeHeaders(_, true))
      .WillOnce([this, &call_order](RequestHeaderMap&, bool) -> FilterHeadersStatus {
        filter_2_->callbacks_->sendLocalReply(
            Code::ServiceUnavailable, "",
            [&call_order](ResponseHeaderMap& headers) {
              call_order.emplace_back("modify_headers");
              EXPECT_EQ("finalized",
                        headers.get(LowerCaseString("x-hook-order"))[0]->value().getStringView());
              headers.setCopy(LowerCaseString("x-hook-order"), "modified");
            },
            std::nullopt, "custom_hooks_details");
        return FilterHeadersStatus::StopIteration;
      });
  expectDecodeComplete();

  EXPECT_CALL(*filter_1_, encodeHeaders(_, true))
      .WillOnce([](ResponseHeaderMap& headers, bool) -> FilterHeadersStatus {
        EXPECT_EQ("503", headers.getStatusValue());
        EXPECT_EQ("modified",
                  headers.get(LowerCaseString("x-hook-order"))[0]->value().getStringView());
        EXPECT_EQ("1",
                  headers.get(LowerCaseString("x-finalized-only"))[0]->value().getStringView());
        return FilterHeadersStatus::Continue;
      });
  EXPECT_CALL(*filter_1_, encodeComplete());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, true));
  EXPECT_CALL(filter_manager_callbacks_, endStream());

  base_fm_->decodeHeaders(*request_headers_, true);
  EXPECT_EQ((std::vector<std::string>{"onBeforeLocalReply", "onLocalReply:filter_1",
                                      "onLocalReply:filter_2", "finalizeLocalReplyHeaders",
                                      "modify_headers"}),
            call_order);
  destroyFiltersNow();
}

TEST_F(BaseFilterManagerTest, SendLocalReplyToGrpcRequest) {
  // 503 maps to grpc-status UNAVAILABLE (14) on a headers-only :status 200 response.
  runHeaderOnlyLocalReplyTest("POST", /*grpc=*/true, /*expected_status=*/"200",
                              /*expected_grpc_status=*/"14");
}

TEST_F(BaseFilterManagerTest, SendLocalReplyToHeadRequest) {
  runHeaderOnlyLocalReplyTest("HEAD", /*grpc=*/false, /*expected_status=*/"503");
}

TEST_F(BaseFilterManagerTest, LocalReplyModifyHeadersCopyingStatusKeepsValidStatus) {
  initializeBaseFilterManager();
  decodeHeaderOnlyRequest();

  // Mirrors the upstream codec filter forwarding a failed websocket handshake as a local reply.
  const TestResponseHeaderMapImpl upstream_headers{{":status", "200"}, {"upgrade", "websocket"}};
  expectOnLocalReply();
  EXPECT_CALL(*filter_1_, encodeHeaders(_, true))
      .WillOnce([](ResponseHeaderMap& headers, bool) -> FilterHeadersStatus {
        EXPECT_EQ("403", headers.getStatusValue());
        EXPECT_EQ("websocket", headers.getUpgradeValue());
        return FilterHeadersStatus::Continue;
      });
  EXPECT_CALL(*filter_1_, encodeComplete());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, true))
      .WillOnce(
          [](ResponseHeaderMap& headers, bool) { EXPECT_EQ("403", headers.getStatusValue()); });

  filter_2_->callbacks_->sendLocalReply(
      Code::Forbidden, "",
      [&upstream_headers](ResponseHeaderMap& local_headers) {
        upstream_headers.iterate([&local_headers](const HeaderEntry& header) {
          local_headers.addCopy(LowerCaseString(header.key().getStringView()),
                                header.value().getStringView());
          return HeaderMap::Iterate::Continue;
        });
      },
      std::nullopt, "copied_status_local_reply");
  destroyFiltersNow();
}

TEST_F(BaseFilterManagerTest, ChainedLocalReplyInEncodeHeadersDoesNotEncodeOriginalBody) {
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "503"), false));
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, true))
      .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ("encoder_body", data.toString()); });
  EXPECT_CALL(filter_manager_callbacks_, endStream());

  runAbortedLocalReplySkipsBodyTest(
      /*send_outside_decode=*/false, /*expected_on_local_reply_calls=*/2,
      [this](ResponseHeaderMap&) {
        filter_1_->encoder_callbacks_->sendLocalReply(Code::ServiceUnavailable, "encoder_body",
                                                      nullptr, std::nullopt, "encoder_local_reply");
        return FilterHeadersStatus::StopIteration;
      });
}

TEST_F(BaseFilterManagerTest, ResetStreamInEncodeHeadersDoesNotEncodeLocalReplyBody) {
  EXPECT_CALL(filter_manager_callbacks_, resetStream(_, _));
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, _)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, endStream()).Times(0);

  runAbortedLocalReplySkipsBodyTest(
      /*send_outside_decode=*/false, /*expected_on_local_reply_calls=*/1,
      [this](ResponseHeaderMap&) {
        filter_1_->encoder_callbacks_->resetStream();
        return FilterHeadersStatus::StopIteration;
      });
}

TEST_F(BaseFilterManagerTest, RemovedStatusInEncodeHeadersDoesNotEncodeOriginalBody) {
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "502"), false));
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, true));
  EXPECT_CALL(filter_manager_callbacks_, endStream());

  runAbortedLocalReplySkipsBodyTest(
      /*send_outside_decode=*/true, /*expected_on_local_reply_calls=*/2,
      [](ResponseHeaderMap& headers) {
        headers.removeStatus();
        return FilterHeadersStatus::Continue;
      });
}

TEST_F(BaseFilterManagerTest, LocalReplyInEncodeHeadersDestroyingFiltersSkipsEncodeComplete) {
  runLocalReplyInEncodeDestroyingFiltersTest(EncodePhase::Headers);
}

TEST_F(BaseFilterManagerTest, LocalReplyInEncodeDataDestroyingFiltersSkipsEncodeComplete) {
  runLocalReplyInEncodeDestroyingFiltersTest(EncodePhase::Data);
}

TEST_F(BaseFilterManagerTest, LocalReplyInEncodeTrailersDestroyingFiltersSkipsPostDestroyCalls) {
  runLocalReplyInEncodeDestroyingFiltersTest(EncodePhase::Trailers);
}

TEST_F(BaseFilterManagerTest, DestroyDuringEncodeHeadersCallbackSkipsBodyContinuation) {
  initializeBaseFilterManager();
  decodeHeaderOnlyRequest();
  expectDestroyFilters();

  EXPECT_CALL(*filter_1_, encodeHeaders(_, true))
      .WillOnce([this](ResponseHeaderMap& headers, bool) -> FilterHeadersStatus {
        Buffer::OwnedImpl injected("injected_body");
        filter_1_->encoder_callbacks_->addEncodedData(injected, false);
        headers.setContentLength(injected.length());
        return FilterHeadersStatus::Continue;
      });
  EXPECT_CALL(*filter_1_, encodeComplete());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false))
      .WillOnce([this](ResponseHeaderMap&, bool) { base_fm_->destroyFilters(); });
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, _)).Times(0);

  filter_2_->callbacks_->encodeHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "503"}}),
      true, "via_upstream");
  EXPECT_TRUE(filters_destroyed_);
}

TEST_F(BaseFilterManagerTest, LocalReplyStreamInfoHookRecordsOwnerAndDetails) {
  initializeCustomHooksFilterManager();
  decodeHeaderOnlyRequest();
  expectOnLocalReply();

  EXPECT_CALL(stream_info_, setResponseCodeDetails(_)).Times(0);
  EXPECT_CALL(local_reply_stream_info_,
              setResponseCodeDetails(absl::string_view("hook_stream_info_details")));
  EXPECT_CALL(*filter_1_, encodeHeaders(_, true)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_1_, encodeComplete());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, true));
  EXPECT_CALL(filter_manager_callbacks_, endStream());

  filter_2_->callbacks_->sendLocalReply(Code::ServiceUnavailable, "", nullptr, std::nullopt,
                                        "hook_stream_info_details");
  destroyFiltersNow();
  EXPECT_FALSE(
      stream_info_.filterState()->hasData<LocalReplyOwnerObject>(LocalReplyFilterStateKey));
  ASSERT_TRUE(local_reply_stream_info_.filterState()->hasData<LocalReplyOwnerObject>(
      LocalReplyFilterStateKey));
  EXPECT_EQ("filter_2", local_reply_stream_info_.filterState()
                            ->getDataReadOnly<LocalReplyOwnerObject>(LocalReplyFilterStateKey)
                            ->serializeAsString());
}

TEST_F(BaseFilterManagerTest, PostDestroySendLocalReplyIsNoOp) {
  initializeCustomHooksFilterManager();
  decodeHeaderOnlyRequest();
  destroyFiltersNow();

  EXPECT_CALL(stream_info_, setResponseCodeDetails(_)).Times(0);
  EXPECT_CALL(local_reply_stream_info_, setResponseCodeDetails(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, onLocalReply(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _)).Times(0);

  filter_2_->callbacks_->sendLocalReply(Code::BadGateway, "", nullptr, std::nullopt,
                                        "after_destroy");
  EXPECT_FALSE(
      stream_info_.filterState()->hasData<LocalReplyOwnerObject>(LocalReplyFilterStateKey));
  EXPECT_FALSE(local_reply_stream_info_.filterState()->hasData<LocalReplyOwnerObject>(
      LocalReplyFilterStateKey));
}

TEST_F(BaseFilterManagerTest, PostDownstreamResetSendLocalReplyIsNoOp) {
  initializeCustomHooksFilterManager();
  decodeHeaderOnlyRequest();
  base_fm_->onDownstreamReset();

  EXPECT_CALL(stream_info_, setResponseCodeDetails(_)).Times(0);
  EXPECT_CALL(local_reply_stream_info_, setResponseCodeDetails(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, onLocalReply(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _)).Times(0);

  filter_2_->callbacks_->sendLocalReply(Code::BadGateway, "", nullptr, std::nullopt,
                                        "after_downstream_reset");
  destroyFiltersNow();
  EXPECT_FALSE(
      stream_info_.filterState()->hasData<LocalReplyOwnerObject>(LocalReplyFilterStateKey));
  EXPECT_FALSE(local_reply_stream_info_.filterState()->hasData<LocalReplyOwnerObject>(
      LocalReplyFilterStateKey));
}

TEST_F(BaseFilterManagerTest, PreparedLocalReplyClearedOnResetAndDuplicateLocalReplyIgnored) {
  initializeBaseFilterManager();

  EXPECT_CALL(*filter_1_, decodeHeaders(_, true)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_2_, decodeHeaders(_, true))
      .WillOnce([this](RequestHeaderMap&, bool) -> FilterHeadersStatus {
        base_fm_->sendLocalReply(Code::ServiceUnavailable, "first", nullptr, std::nullopt,
                                 "first_details");
        filter_2_->callbacks_->sendLocalReply(Code::BadGateway, "second", nullptr, std::nullopt,
                                              "second_details");
        filter_2_->callbacks_->resetStream(StreamResetReason::LocalReset, "");
        return FilterHeadersStatus::StopIteration;
      });
  expectDecodeComplete();
  expectOnLocalReply(1);
  EXPECT_CALL(stream_info_, setResponseCodeDetails(absl::string_view("first_details")));
  EXPECT_CALL(stream_info_, setResponseCodeDetails(absl::string_view("second_details"))).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, ""));
  EXPECT_CALL(*filter_1_, encodeHeaders(_, _)).Times(0);

  base_fm_->decodeHeaders(*request_headers_, true);
  EXPECT_FALSE(
      stream_info_.filterState()->hasData<LocalReplyOwnerObject>(LocalReplyFilterStateKey));
  destroyFiltersNow();
}

TEST_F(BaseFilterManagerTest, PreparedLocalReplySkippedAndClearedOnDownstreamReset) {
  initializeBaseFilterManager();

  EXPECT_CALL(*filter_1_, decodeHeaders(_, true)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_2_, decodeHeaders(_, true))
      .WillOnce([this](RequestHeaderMap&, bool) -> FilterHeadersStatus {
        filter_2_->callbacks_->sendLocalReply(Code::ServiceUnavailable, "body", nullptr,
                                              std::nullopt, "downstream_reset_details");
        base_fm_->onDownstreamReset();
        return FilterHeadersStatus::StopIteration;
      });
  expectDecodeComplete();
  expectOnLocalReply();
  EXPECT_CALL(*filter_1_, encodeHeaders(_, _)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _)).Times(0);

  base_fm_->decodeHeaders(*request_headers_, true);
  destroyFiltersNow();
}

TEST_F(BaseFilterManagerTest, DirectLocalReplyOnDownstreamResetInEncodeHeadersSkipsBody) {
  initializeBaseFilterManager();
  decodeHeaderOnlyRequest();
  expectOnLocalReply();

  EXPECT_CALL(*filter_1_, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  filter_2_->callbacks_->encodeHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
      false, "via_upstream");

  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "500"), false))
      .WillOnce([this](ResponseHeaderMap&, bool) { base_fm_->onDownstreamReset(); });
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, _)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, endStream()).Times(0);

  filter_1_->encoder_callbacks_->sendLocalReply(Code::InternalServerError, "direct_body", nullptr,
                                                std::nullopt, "direct_error");
  destroyFiltersNow();
}

TEST_F(BaseFilterManagerTest, DirectLocalReplyDestroyingFiltersInEncodeHeadersSkipsEndStream) {
  initializeBaseFilterManager();
  decodeHeaderOnlyRequest();
  expectDestroyFilters();
  expectOnLocalReply();

  EXPECT_CALL(*filter_1_, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  filter_2_->callbacks_->encodeHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
      false, "via_upstream");

  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "500"), true))
      .WillOnce([this](ResponseHeaderMap&, bool) { base_fm_->destroyFilters(); });
  EXPECT_CALL(filter_manager_callbacks_, endStream()).Times(0);

  filter_1_->encoder_callbacks_->sendLocalReply(Code::InternalServerError, "", nullptr,
                                                std::nullopt, "direct_empty_error");
  EXPECT_TRUE(filters_destroyed_);
}

TEST_F(BaseFilterManagerTest, Encode1xxHeadersSkipsCodecCallbackWhenDestroyed) {
  initializeBaseFilterManager();
  decodeHeaderOnlyRequest();
  destroyFiltersOnEndStream();

  EXPECT_CALL(*filter_1_, encode1xxHeaders(_))
      .WillOnce([this](ResponseHeaderMap&) -> Filter1xxHeadersStatus {
        filter_1_->decoder_callbacks_->encodeHeaders(
            std::make_unique<TestResponseHeaderMapImpl>(
                TestResponseHeaderMapImpl{{":status", "200"}}),
            true, "early_response");
        return Filter1xxHeadersStatus::Continue;
      });
  EXPECT_CALL(*filter_1_, encodeHeaders(_, true)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_1_, encodeComplete());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "200"), true));
  EXPECT_CALL(filter_manager_callbacks_, encode1xxHeaders(_)).Times(0);

  filter_2_->callbacks_->encode1xxHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "100"}}));
  EXPECT_TRUE(filters_destroyed_);
}

TEST_F(BaseFilterManagerTest, ContinueEncodingNoOpAfterDownstreamResetOrDestroy) {
  initializeBaseFilterManager();
  decodeHeaderOnlyRequest();

  EXPECT_CALL(*filter_1_, encodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*filter_1_, encodeComplete());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _)).Times(0);

  filter_2_->callbacks_->encodeHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
      true, "via_upstream");

  base_fm_->onDownstreamReset();
  filter_1_->encoder_callbacks_->continueEncoding();
  destroyFiltersNow();
  filter_1_->encoder_callbacks_->continueEncoding();
}

TEST_F(BaseFilterManagerTest,
       OnLocalReplyResetImminentAbortsBothFilterChainsAndBlocksFurtherCalls) {
  initializeCustomHooksFilterManager();

  EXPECT_CALL(*filter_1_, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_2_, decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  base_fm_->decodeHeaders(*request_headers_, false);

  EXPECT_CALL(*filter_1_, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  filter_2_->callbacks_->encodeHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
      false, "via_upstream");

  EXPECT_CALL(local_reply_stream_info_,
              setResponseCodeDetails(absl::string_view("reset_imminent_details")));
  EXPECT_CALL(filter_manager_callbacks_, onLocalReply(Code::InternalServerError));
  EXPECT_CALL(*filter_1_, onLocalReply(_))
      .WillOnce(Return(LocalErrorStatus::ContinueAndResetStream));
  EXPECT_CALL(*filter_2_, onLocalReply(_)).WillOnce(Return(LocalErrorStatus::Continue));
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, ""));
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _)).Times(0);

  base_fm_->sendLocalReply(Code::InternalServerError, "err", nullptr, std::nullopt,
                           "reset_imminent_details");

  // Both filter chains stay aborted and further frames or local replies are ignored even when
  // resetStream() did not destroy filters or set saw_downstream_reset_.
  filter_2_->callbacks_->continueDecoding();
  filter_1_->encoder_callbacks_->continueEncoding();
  Buffer::OwnedImpl more_data("more");
  base_fm_->decodeData(more_data, true);
  filter_2_->callbacks_->sendLocalReply(Code::BadGateway, "ignored", nullptr, std::nullopt,
                                        "after_reset");
  EXPECT_FALSE(local_reply_stream_info_.filterState()->hasData<LocalReplyOwnerObject>(
      LocalReplyFilterStateKey));
  destroyFiltersNow();
}

TEST_F(BaseFilterManagerTest, MidResponseLocalReplyResetAbortsBothFilterChainsAndHeldTrailers) {
  initializeBaseFilterManager();
  base_fm_->setBufferLimit(5);

  EXPECT_CALL(*filter_1_, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_2_, decodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  base_fm_->decodeHeaders(*request_headers_, false);

  startUpstreamResponseHeaders();

  EXPECT_CALL(*filter_1_, encodeData(_, true))
      .WillOnce([this](Buffer::Instance&, bool) -> FilterDataStatus {
        filter_1_->encoder_callbacks_->addEncodedTrailers().addCopy(LowerCaseString("x-trailer"),
                                                                    "held");
        return FilterDataStatus::StopIterationAndBuffer;
      });
  EXPECT_CALL(*filter_1_, encodeComplete());
  EXPECT_CALL(filter_manager_callbacks_, onResponseDataTooLarge());
  expectOnLocalReply(1);
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, ""));
  EXPECT_CALL(filter_manager_callbacks_, encodeTrailers(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, _)).Times(0);

  Buffer::OwnedImpl oversized("oversized_payload");
  filter_2_->callbacks_->encodeData(oversized, true);

  filter_2_->callbacks_->continueDecoding();
  filter_1_->encoder_callbacks_->continueEncoding();
  filter_2_->callbacks_->sendLocalReply(Code::BadGateway, "", nullptr, std::nullopt,
                                        "after_mid_response_reset");
  destroyFiltersNow();
}

TEST_F(BaseFilterManagerTest, NestedEncode1xxInDecodeHeadersLocalReplyAbortsBothChains) {
  initializeBaseFilterManager();
  expectOnLocalReply();

  EXPECT_CALL(*filter_1_, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_2_, decodeHeaders(_, false))
      .WillOnce([this](RequestHeaderMap&, bool) -> FilterHeadersStatus {
        filter_2_->callbacks_->encode1xxHeaders(std::make_unique<TestResponseHeaderMapImpl>(
            TestResponseHeaderMapImpl{{":status", "100"}}));
        return FilterHeadersStatus::Continue;
      });
  EXPECT_CALL(*filter_1_, encode1xxHeaders(_))
      .WillOnce([this](ResponseHeaderMap&) -> Filter1xxHeadersStatus {
        filter_1_->encoder_callbacks_->sendLocalReply(Code::BadGateway, "1xx_err", nullptr,
                                                      std::nullopt, "nested_1xx_error");
        return Filter1xxHeadersStatus::Continue;
      });
  EXPECT_CALL(*filter_1_, encodeHeaders(_, _)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encode1xxHeaders(_)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "502"), false));
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, true))
      .WillOnce([](Buffer::Instance& data, bool) { EXPECT_EQ("1xx_err", data.toString()); });
  EXPECT_CALL(filter_manager_callbacks_, endStream());

  base_fm_->decodeHeaders(*request_headers_, false);
  destroyFiltersNow();
}

TEST_F(BaseFilterManagerTest,
       NestedEncodeHeadersInDecodeHeadersSendGoAwayAndCloseAbortsBothChains) {
  initializeBaseFilterManager();

  EXPECT_CALL(*filter_1_, decodeHeaders(_, false)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_2_, decodeHeaders(_, false))
      .WillOnce([this](RequestHeaderMap&, bool) -> FilterHeadersStatus {
        filter_2_->callbacks_->encodeHeaders(std::make_unique<TestResponseHeaderMapImpl>(
                                                 TestResponseHeaderMapImpl{{":status", "200"}}),
                                             false, "via_upstream");
        return FilterHeadersStatus::Continue;
      });
  EXPECT_CALL(*filter_1_, encodeHeaders(_, false))
      .WillOnce([this](ResponseHeaderMap&, bool) -> FilterHeadersStatus {
        filter_1_->decoder_callbacks_->sendGoAwayAndClose(/*graceful=*/true);
        return FilterHeadersStatus::Continue;
      });
  EXPECT_CALL(filter_manager_callbacks_, sendGoAwayAndClose(true));
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _)).Times(0);

  base_fm_->decodeHeaders(*request_headers_, false);
  destroyFiltersNow();
}

TEST_F(BaseFilterManagerTest, DirectLocalReplyOnLocalResetInEncodeHeadersSkipsBody) {
  initializeBaseFilterManager();
  decodeHeaderOnlyRequest();
  expectOnLocalReply();

  EXPECT_CALL(*filter_1_, encodeHeaders(_, false))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  filter_2_->callbacks_->encodeHeaders(
      std::make_unique<TestResponseHeaderMapImpl>(TestResponseHeaderMapImpl{{":status", "200"}}),
      false, "via_upstream");

  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(ContainsHeader(":status", "500"), false))
      .WillOnce([this](ResponseHeaderMap&, bool) { filter_1_->encoder_callbacks_->resetStream(); });
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, ""));
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, _)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, endStream()).Times(0);

  filter_1_->encoder_callbacks_->sendLocalReply(Code::InternalServerError, "direct_body", nullptr,
                                                std::nullopt, "direct_error");
  destroyFiltersNow();
}

TEST_F(BaseFilterManagerTest, FirstOfTwoLocalRepliesInOneCallbackIsEncoded) {
  initializeBaseFilterManager();

  EXPECT_CALL(*filter_1_, decodeHeaders(_, true)).WillOnce(Return(FilterHeadersStatus::Continue));
  EXPECT_CALL(*filter_2_, decodeHeaders(_, true))
      .WillOnce([this](RequestHeaderMap&, bool) -> FilterHeadersStatus {
        filter_2_->callbacks_->sendLocalReply(Code::ServiceUnavailable, "first", nullptr,
                                              std::nullopt, "first_details");
        filter_2_->callbacks_->sendLocalReply(Code::BadGateway, "second", nullptr, std::nullopt,
                                              "second_details");
        return FilterHeadersStatus::StopIteration;
      });
  expectDecodeComplete();
  expectOnLocalReply(1);
  EXPECT_CALL(stream_info_, setResponseCodeDetails(absl::string_view("first_details")));
  EXPECT_CALL(stream_info_, setResponseCodeDetails(absl::string_view("second_details"))).Times(0);
  EXPECT_CALL(*filter_1_, encodeHeaders(_, false))
      .WillOnce([](ResponseHeaderMap& headers, bool) -> FilterHeadersStatus {
        EXPECT_EQ("503", headers.getStatusValue());
        return FilterHeadersStatus::Continue;
      });
  EXPECT_CALL(*filter_1_, encodeData(_, true))
      .WillOnce([](Buffer::Instance& data, bool) -> FilterDataStatus {
        EXPECT_EQ("first", data.toString());
        return FilterDataStatus::Continue;
      });
  EXPECT_CALL(*filter_1_, encodeComplete());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false));
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, true));
  EXPECT_CALL(filter_manager_callbacks_, endStream());

  base_fm_->decodeHeaders(*request_headers_, true);
  destroyFiltersNow();
}

TEST_F(BaseFilterManagerTest, DeferredLocalReplyScopeEncodesWhenOutermostScopeExits) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.reverse_conn_force_local_reply", "true"}});
  initializeBaseFilterManager();

  expectOnLocalReply(1);
  bool encoded = false;
  EXPECT_CALL(*filter_1_, encodeHeaders(ContainsHeader(":status", "403"), false))
      .WillOnce([&encoded](ResponseHeaderMap&, bool) -> FilterHeadersStatus {
        encoded = true;
        return FilterHeadersStatus::Continue;
      });
  EXPECT_CALL(*filter_1_, encodeData(_, true))
      .WillOnce([](Buffer::Instance& data, bool) -> FilterDataStatus {
        EXPECT_EQ("deferred_body", data.toString());
        return FilterDataStatus::Continue;
      });
  EXPECT_CALL(*filter_1_, encodeComplete());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false));
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, true));
  EXPECT_CALL(filter_manager_callbacks_, endStream());

  {
    TestBaseFilterManager::DeferredLocalReplyScope outer_scope(*base_fm_);
    {
      TestBaseFilterManager::DeferredLocalReplyScope inner_scope(*base_fm_);
      filter_2_->callbacks_->sendLocalReply(Code::Forbidden, "deferred_body", nullptr, std::nullopt,
                                            "deferred_details");
      EXPECT_FALSE(encoded);
    }
    EXPECT_FALSE(encoded);
  }
  EXPECT_TRUE(encoded);
  destroyFiltersNow();
}

TEST_F(BaseFilterManagerTest, DeferredLocalReplyScopeAllowsContinueDecodingAndDefersReply) {
  initializeBaseFilterManager();

  EXPECT_CALL(*filter_1_, decodeHeaders(_, true))
      .WillOnce(Return(FilterHeadersStatus::StopIteration));
  EXPECT_CALL(*filter_1_, decodeComplete());
  base_fm_->decodeHeaders(*request_headers_, true);

  expectOnLocalReply(1);
  bool encoded = false;
  EXPECT_CALL(*filter_2_, decodeHeaders(_, true))
      .WillOnce([this](RequestHeaderMap&, bool) -> FilterHeadersStatus {
        filter_2_->callbacks_->sendLocalReply(Code::ServiceUnavailable, "continued_reply", nullptr,
                                              std::nullopt, "continued_details");
        return FilterHeadersStatus::StopIteration;
      });
  EXPECT_CALL(*filter_2_, decodeComplete());
  EXPECT_CALL(*filter_1_, encodeHeaders(ContainsHeader(":status", "503"), false))
      .WillOnce([&encoded](ResponseHeaderMap&, bool) -> FilterHeadersStatus {
        encoded = true;
        return FilterHeadersStatus::Continue;
      });
  EXPECT_CALL(*filter_1_, encodeData(_, true)).WillOnce(Return(FilterDataStatus::Continue));
  EXPECT_CALL(*filter_1_, encodeComplete());
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, false));
  EXPECT_CALL(filter_manager_callbacks_, encodeData(_, true));
  EXPECT_CALL(filter_manager_callbacks_, endStream());

  {
    TestBaseFilterManager::DeferredLocalReplyScope scope(*base_fm_);
    filter_1_->decoder_callbacks_->continueDecoding();
    EXPECT_FALSE(encoded);
  }
  EXPECT_TRUE(encoded);
  destroyFiltersNow();
}

TEST_F(BaseFilterManagerTest, DeferredLocalReplyScopeResetStreamDropsPreparedReply) {
  initializeBaseFilterManager();

  expectOnLocalReply(1);
  EXPECT_CALL(filter_manager_callbacks_, resetStream(StreamResetReason::LocalReset, ""));
  EXPECT_CALL(*filter_1_, encodeHeaders(_, _)).Times(0);
  EXPECT_CALL(filter_manager_callbacks_, encodeHeaders(_, _)).Times(0);

  {
    TestBaseFilterManager::DeferredLocalReplyScope scope(*base_fm_);
    filter_2_->callbacks_->sendLocalReply(Code::Forbidden, "dropped", nullptr, std::nullopt,
                                          "dropped_details");
    filter_2_->callbacks_->resetStream(StreamResetReason::LocalReset, "");
  }
  destroyFiltersNow();
}

// Verify filterConfigName() exposes a zero-copy view of the underlying filter config name.
TEST(LocalReplyOwnerObjectTest, FilterConfigName) {
  constexpr absl::string_view kFilterConfigName = "envoy.filters.http.custom";
  const LocalReplyOwnerObject owner(kFilterConfigName);
  EXPECT_EQ(owner.filterConfigName(), kFilterConfigName);
  EXPECT_EQ(owner.filterConfigName().data(), kFilterConfigName.data());
  EXPECT_EQ(owner.serializeAsString(), kFilterConfigName);

  const LocalReplyOwnerObject empty_owner("");
  EXPECT_TRUE(empty_owner.filterConfigName().empty());
}

} // namespace
} // namespace Http
} // namespace Envoy
