#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "envoy/config/common/mutation_rules/v3/mutation_rules.pb.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/extensions/transport_sockets/tls/v3/cert.pb.h"
#include "envoy/extensions/upstreams/http/generic/v3/generic_connection_pool.pb.h"
#include "envoy/extensions/upstreams/http/http/v3/http_connection_pool.pb.h"
#include "envoy/extensions/upstreams/http/tcp/v3/tcp_connection_pool.pb.h"
#include "envoy/extensions/upstreams/tcp/generic/v3/generic_connection_pool.pb.h"
#include "envoy/grpc/status.h"
#include "envoy/http/conn_pool.h"
#include "envoy/router/retry.h"
#include "envoy/type/v3/percent.pb.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/base64.h"
#include "source/common/common/empty_string.h"
#include "source/common/config/metadata.h"
#include "source/common/config/well_known_names.h"
#include "source/common/http/context_impl.h"
#include "source/common/network/application_protocol.h"
#include "source/common/network/filter_state_proxy_info.h"
#include "source/common/network/socket_option_factory.h"
#include "source/common/network/upstream_server_name.h"
#include "source/common/network/upstream_socket_options_filter_state.h"
#include "source/common/network/upstream_subject_alt_names.h"
#include "source/common/network/utility.h"
#include "source/common/network/win32_redirect_records_option_impl.h"
#include "source/common/protobuf/protobuf.h"
#include "source/common/router/config_impl.h"
#include "source/common/router/context_impl.h"
#include "source/common/router/debug_config.h"
#include "source/common/router/router.h"
#include "source/common/router/upstream_codec_filter.h"
#include "source/common/stream_info/uint32_accessor_impl.h"
#include "source/common/stream_info/utility.h"
#include "source/common/tracing/http_tracer_impl.h"
#include "source/common/upstream/upstream_impl.h"

#include "test/common/http/common.h"
#include "test/common/router/router_test_base.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/router/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/ssl/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/mocks/upstream/host.h"
#include "test/mocks/upstream/thread_local_cluster.h"
#include "test/test_common/environment.h"
#include "test/test_common/printers.h"
#include "test/test_common/struct_matchers.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::Bool;
using testing::Contains;
using testing::Eq;
using testing::InSequence;
using testing::IsSupersetOf;
using testing::MockFunction;
using testing::NiceMock;
using testing::NotNull;
using testing::Property;
using testing::Return;
using testing::ReturnRef;
using testing::UnorderedElementsAre;

namespace Envoy {
namespace Router {

// Allows verifying the state of the upstream StreamInfo
class TestAccessLog : public AccessLog::Instance {
public:
  explicit TestAccessLog(std::function<void(const StreamInfo::StreamInfo&)> func) : func_(func) {}

  void log(const Formatter::Context&, const StreamInfo::StreamInfo& info) override { func_(info); }

private:
  std::function<void(const StreamInfo::StreamInfo&)> func_;
};

class TestAsyncHostSelectionHandle : public Upstream::AsyncHostSelectionHandle {
public:
  void cancel() override {}
};

class RouterTest : public RouterTestBase {
public:
  RouterTest()
      : RouterTestBase(false, false, false, false, Protobuf::RepeatedPtrField<std::string>{}) {
    EXPECT_CALL(callbacks_, activeSpan()).WillRepeatedly(ReturnRef(span_));
    // Add default mock for requestBodyBufferLimit which is called during router initialization.
    EXPECT_CALL(callbacks_.route_->route_entry_, requestBodyBufferLimit())
        .WillRepeatedly(Return(std::numeric_limits<uint64_t>::max()));
    ON_CALL(cm_.thread_local_cluster_, chooseHost(_)).WillByDefault([this] {
      return Upstream::HostSelectionResponse{cm_.thread_local_cluster_.lb_.host_};
    });
  };

  void testRequestResponse(bool with_trailers, bool can_use_http3 = true) {
    NiceMock<Http::MockRequestEncoder> encoder;
    Http::ResponseDecoder* response_decoder = nullptr;

    EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
        .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                      const Http::ConnectionPool::Instance::StreamOptions& options)
                      -> Http::ConnectionPool::Cancellable* {
          EXPECT_FALSE(options.can_send_early_data_);
          EXPECT_EQ(options.can_use_http3_, can_use_http3);
          response_decoder = &decoder;
          callbacks.onPoolReady(encoder, cm_.thread_local_cluster_.conn_pool_.host_,
                                upstream_stream_info_, Http::Protocol::Http10);
          return nullptr;
        });

    cm_.thread_local_cluster_.cluster_.info_->upstream_config_ =
        std::make_unique<envoy::config::core::v3::TypedExtensionConfig>();
    envoy::extensions::upstreams::http::generic::v3::GenericConnectionPoolProto generic_config;
    std::ignore = cm_.thread_local_cluster_.cluster_.info_->upstream_config_->mutable_typed_config()
                      ->PackFrom(generic_config);
    callbacks_.route_->route_entry_.connect_config_ =
        std::make_optional<RouteEntry::ConnectConfig>();

    EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _));

    Http::TestRequestHeaderMapImpl headers;
    HttpTestUtility::addDefaultHeaders(headers);
    headers.setMethod("POST");

    EXPECT_CALL(
        cm_.thread_local_cluster_.cluster_.info_->request_response_size_stats_store_,
        deliverHistogramToSinks(Property(&Stats::Metric::name, "upstream_rq_headers_size"), 74ull));
    EXPECT_CALL(
        cm_.thread_local_cluster_.cluster_.info_->request_response_size_stats_store_,
        deliverHistogramToSinks(Property(&Stats::Metric::name, "upstream_rq_headers_count"), 5ull));
    router_->decodeHeaders(headers, false);

    EXPECT_CALL(callbacks_.dispatcher_, createTimer_);
    EXPECT_CALL(
        cm_.thread_local_cluster_.cluster_.info_->request_response_size_stats_store_,
        deliverHistogramToSinks(Property(&Stats::Metric::name, "upstream_rq_body_size"), 5ull));
    Buffer::InstancePtr body_data(new Buffer::OwnedImpl("hello"));
    EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer,
              router_->decodeData(*body_data, !with_trailers));

    if (with_trailers) {
      Http::TestRequestTrailerMapImpl trailers{{"some", "trailer"}};
      router_->decodeTrailers(trailers);
    }

    EXPECT_CALL(
        cm_.thread_local_cluster_.cluster_.info_->request_response_size_stats_store_,
        deliverHistogramToSinks(Property(&Stats::Metric::name, "upstream_rs_headers_size"), 10ull));
    EXPECT_CALL(
        cm_.thread_local_cluster_.cluster_.info_->request_response_size_stats_store_,
        deliverHistogramToSinks(Property(&Stats::Metric::name, "upstream_rs_headers_count"), 1ull));
    Http::ResponseHeaderMapPtr response_headers(
        new Http::TestResponseHeaderMapImpl{{":status", "200"}});
    // NOLINTNEXTLINE: Silence null pointer access warning
    response_decoder->decodeHeaders(std::move(response_headers), false);

    EXPECT_CALL(
        cm_.thread_local_cluster_.cluster_.info_->request_response_size_stats_store_,
        deliverHistogramToSinks(Property(&Stats::Metric::name, "upstream_rs_body_size"), 7ull));
    Buffer::OwnedImpl response_data("goodbye");
    // NOLINTNEXTLINE: Silence null pointer access warning
    response_decoder->decodeData(response_data, !with_trailers);

    if (with_trailers) {
      Http::ResponseTrailerMapPtr response_trailers(
          new Http::TestResponseTrailerMapImpl{{"some-trailer", "13"}});
      // NOLINTNEXTLINE: Silence null pointer access warning
      response_decoder->decodeTrailers(std::move(response_trailers));
    }

    router_->onDestroy();
  }

  // testAutoSniOptions checks that UpstreamServerName is server_name if non-empty,
  // and that the first UpstreamSubjectAltNames is alt_server_name if non-empty.
  // UpstreamServerName is pre-set to pre_set_sni if non-empty.
  void testAutoSniOptions(
      std::optional<envoy::config::core::v3::UpstreamHttpProtocolOptions> dummy_option,
      Envoy::Http::TestRequestHeaderMapImpl headers, std::string server_name = "",
      std::string alt_server_name = "", std::string pre_set_sni = "",
      StreamInfo::FilterState::LifeSpan pre_set_life_span =
          StreamInfo::FilterState::LifeSpan::FilterChain) {
    NiceMock<StreamInfo::MockStreamInfo> stream_info;
    cm_.thread_local_cluster_.cluster_.info_->upstream_http_protocol_options_ = dummy_option;
    ON_CALL(callbacks_.stream_info_, filterState())
        .WillByDefault(ReturnRef(stream_info.filterState()));
    EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
        .WillOnce(Return(&cancellable_));

    if (!pre_set_sni.empty()) {
      // Simulate a network filter setting the server name, e.g. based on SNI seen by the
      // tls_inspector by using the LifeSpan::Connection
      stream_info.filterState()->setData(Network::UpstreamServerName::key(),
                                         std::make_unique<Network::UpstreamServerName>(pre_set_sni),
                                         pre_set_life_span);
    }
    expectResponseTimerCreate();

    HttpTestUtility::addDefaultHeaders(headers);
    router_->decodeHeaders(headers, true);
    if (!server_name.empty()) {
      EXPECT_EQ(server_name, stream_info.filterState()
                                 ->getDataReadOnly<Network::UpstreamServerName>(
                                     Network::UpstreamServerName::key())
                                 ->value());
    }
    if (!alt_server_name.empty()) {
      EXPECT_EQ(alt_server_name, stream_info.filterState()
                                     ->getDataReadOnly<Network::UpstreamSubjectAltNames>(
                                         Network::UpstreamSubjectAltNames::key())
                                     ->value()[0]);
    }
    EXPECT_CALL(cancellable_, cancel(_));
    router_->onDestroy();
    EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
    EXPECT_EQ(
        0U, callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
    EXPECT_EQ(
        0U, callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  }
};

TEST_F(RouterTest, SenselessTestForCoverage) {
  config_->timeSource();
  Http::MockFilterChainFactoryCallbacks callbacks;
  config_->createUpgradeFilterChain("", nullptr, callbacks);

  router_->route();
  router_->timeSource();
}

TEST_F(RouterTest, UpdateServerNameFilterStateWithoutHeaderOverride) {
  auto dummy_option = std::make_optional<envoy::config::core::v3::UpstreamHttpProtocolOptions>();
  dummy_option.value().set_auto_sni(true);

  Http::TestRequestHeaderMapImpl headers{};
  testAutoSniOptions(dummy_option, headers, "host");
}

TEST_F(RouterTest, DontUpdateServerNameFilterStateWhenExists) {
  auto dummy_option = std::make_optional<envoy::config::core::v3::UpstreamHttpProtocolOptions>();
  dummy_option.value().set_auto_sni(true);

  Http::TestRequestHeaderMapImpl headers{};
  testAutoSniOptions(dummy_option, headers, "old-host", "", "old-host");
}

TEST_F(RouterTest, DontUpdateServerNameFilterStateWhenExistsConnectionLifeSpan) {
  auto dummy_option = std::make_optional<envoy::config::core::v3::UpstreamHttpProtocolOptions>();
  dummy_option.value().set_auto_sni(true);

  Http::TestRequestHeaderMapImpl headers{};
  testAutoSniOptions(dummy_option, headers, "old-host", "", "old-host",
                     StreamInfo::FilterState::LifeSpan::Connection);
}

TEST_F(RouterTest, DontUpdateAutoSniOrSanWhenNonCanonicalObjectExistsConnectionLifeSpan) {
  auto dummy_option = std::make_optional<envoy::config::core::v3::UpstreamHttpProtocolOptions>();
  dummy_option.value().set_auto_sni(true);
  dummy_option.value().set_auto_san_validation(true);

  NiceMock<StreamInfo::MockStreamInfo> stream_info;
  cm_.thread_local_cluster_.cluster_.info_->upstream_http_protocol_options_ = dummy_option;
  ON_CALL(callbacks_.stream_info_, filterState())
      .WillByDefault(ReturnRef(stream_info.filterState()));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(Return(&cancellable_));

  // Pre-populate well-known auto_sni and auto_san_validation keys with non-canonical objects at a
  // longer lifespan. Router's hasIndexedData() guards must observe them and skip FilterChain writes
  // instead of triggering a conflicting-lifespan ENVOY_BUG.
  stream_info.filterState()->setData(Network::UpstreamServerName::key(),
                                     std::make_shared<StreamInfo::UInt32AccessorImpl>(11),
                                     StreamInfo::FilterState::LifeSpan::Connection);
  stream_info.filterState()->setData(Network::UpstreamSubjectAltNames::key(),
                                     std::make_shared<StreamInfo::UInt32AccessorImpl>(22),
                                     StreamInfo::FilterState::LifeSpan::Connection);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  EXPECT_EQ(nullptr,
            stream_info.filterState()
                ->getIndexedDataReadOnly<StreamInfo::FilterStateIndex::UpstreamServerName>());
  EXPECT_EQ(nullptr,
            stream_info.filterState()
                ->getIndexedDataReadOnly<StreamInfo::FilterStateIndex::UpstreamSubjectAltNames>());
  const auto* server_name_obj =
      stream_info.filterState()->getDataReadOnly<StreamInfo::UInt32AccessorImpl>(
          Network::UpstreamServerName::key());
  ASSERT_NE(nullptr, server_name_obj);
  EXPECT_EQ(11u, server_name_obj->value());
  const auto* san_obj = stream_info.filterState()->getDataReadOnly<StreamInfo::UInt32AccessorImpl>(
      Network::UpstreamSubjectAltNames::key());
  ASSERT_NE(nullptr, san_obj);
  EXPECT_EQ(22u, san_obj->value());

  EXPECT_CALL(cancellable_, cancel(_));
  router_->onDestroy();
}

TEST_F(RouterTest, UpdateServerNameFilterStateWithHostHeaderOverride) {
  auto dummy_option = std::make_optional<envoy::config::core::v3::UpstreamHttpProtocolOptions>();
  dummy_option.value().set_auto_sni(true);
  dummy_option.value().set_override_auto_sni_header(":authority");

  Http::TestRequestHeaderMapImpl headers{};
  testAutoSniOptions(dummy_option, headers, "host");
}

TEST_F(RouterTest, UpdateServerNameFilterStateWithHeaderOverride) {
  auto dummy_option = std::make_optional<envoy::config::core::v3::UpstreamHttpProtocolOptions>();
  dummy_option.value().set_auto_sni(true);
  dummy_option.value().set_override_auto_sni_header("x-host");

  const auto server_name = "foo.bar";
  Http::TestRequestHeaderMapImpl headers{{"x-host", server_name}};
  testAutoSniOptions(dummy_option, headers, server_name);
}

TEST_F(RouterTest, UpdateServerNameFilterStateWithHeaderOverrideWithMultipleHeaderValues) {
  auto dummy_option = std::make_optional<envoy::config::core::v3::UpstreamHttpProtocolOptions>();
  dummy_option.value().set_auto_sni(true);
  dummy_option.value().set_override_auto_sni_header("x-host");

  const auto server_name = "foo.bar";
  const auto server_name2 = "bar.foo";

  Http::TestRequestHeaderMapImpl headers{{"x-host", server_name}, {"x-host", server_name2}};

  // The first header value should be used as the server name.
  testAutoSniOptions(dummy_option, headers, server_name);
}

TEST_F(RouterTest, UpdateServerNameFilterStateWithEmptyValueHeaderOverride) {
  auto dummy_option = std::make_optional<envoy::config::core::v3::UpstreamHttpProtocolOptions>();
  dummy_option.value().set_auto_sni(true);
  dummy_option.value().set_override_auto_sni_header("x-host");

  Http::TestRequestHeaderMapImpl headers{{"x-host", ""}};
  testAutoSniOptions(dummy_option, headers, "host");
}

TEST_F(RouterTest, UpdateSubjectAltNamesFilterStateWithoutHeaderOverride) {
  auto dummy_option = std::make_optional<envoy::config::core::v3::UpstreamHttpProtocolOptions>();
  dummy_option.value().set_auto_sni(true);
  dummy_option.value().set_auto_san_validation(true);

  Http::TestRequestHeaderMapImpl headers{};
  testAutoSniOptions(dummy_option, headers, "host", "host");
}

TEST_F(RouterTest, UpdateSubjectAltNamesFilterStateWithHostHeaderOverride) {
  auto dummy_option = std::make_optional<envoy::config::core::v3::UpstreamHttpProtocolOptions>();
  dummy_option.value().set_auto_sni(true);
  dummy_option.value().set_auto_san_validation(true);
  dummy_option.value().set_override_auto_sni_header(":authority");

  Http::TestRequestHeaderMapImpl headers{};
  testAutoSniOptions(dummy_option, headers, "host", "host");
}

TEST_F(RouterTest, UpdateSubjectAltNamesFilterStateWithHeaderOverride) {
  auto dummy_option = std::make_optional<envoy::config::core::v3::UpstreamHttpProtocolOptions>();
  dummy_option.value().set_auto_sni(true);
  dummy_option.value().set_auto_san_validation(true);
  dummy_option.value().set_override_auto_sni_header("x-host");

  const auto server_name = "foo.bar";
  Http::TestRequestHeaderMapImpl headers{{"x-host", server_name}};
  testAutoSniOptions(dummy_option, headers, server_name, server_name);
}

TEST_F(RouterTest, UpdateSubjectAltNamesFilterStateWithEmptyValueHeaderOverride) {
  auto dummy_option = std::make_optional<envoy::config::core::v3::UpstreamHttpProtocolOptions>();
  dummy_option.value().set_auto_sni(true);
  dummy_option.value().set_auto_san_validation(true);
  dummy_option.value().set_override_auto_sni_header("x-host");

  Http::TestRequestHeaderMapImpl headers{{"x-host", ""}};
  testAutoSniOptions(dummy_option, headers, "host", "host");
}

TEST_F(RouterTest, UpdateSubjectAltNamesFilterStateWithIpHeaderOverride) {
  auto dummy_option = std::make_optional<envoy::config::core::v3::UpstreamHttpProtocolOptions>();
  dummy_option.value().set_auto_sni(true);
  dummy_option.value().set_auto_san_validation(true);
  dummy_option.value().set_override_auto_sni_header("x-host");

  const auto server_name = "127.0.0.1";
  Http::TestRequestHeaderMapImpl headers{{"x-host", server_name}};
  testAutoSniOptions(dummy_option, headers, "", server_name);
}

TEST_F(RouterTest, RouteNotFound) {
  EXPECT_CALL(callbacks_.stream_info_, setResponseFlag(StreamInfo::CoreResponseFlag::NoRouteFound));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  EXPECT_CALL(callbacks_, routeSharedPtr()).WillOnce(Return(nullptr));

  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1UL, stats_store_.counter("test.no_route").value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_EQ(callbacks_.details(), "route_not_found");
}

TEST_F(RouterTest, MissingRequiredHeaders) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  // The response completes synchronously while decoding headers, so no response timer is created.

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.removeMethod();

  EXPECT_CALL(encoder, encodeHeaders(_, _))
      .WillOnce([](const Http::RequestHeaderMap& headers, bool) -> Http::Status {
        return Http::HeaderUtility::checkRequiredRequestHeaders(headers);
      });
  // The upstream codec filter's local reply flows through the upstream filter chain and is
  // forwarded to the downstream by the router like an upstream response.
  EXPECT_CALL(callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_CALL(callbacks_, encodeHeaders_(_, false))
      .WillOnce([](Http::ResponseHeaderMap& headers, bool) {
        EXPECT_EQ("503", headers.getStatusValue());
      });
  EXPECT_CALL(callbacks_, encodeData(BufferString("missing required header: :method"), true));
  router_->decodeHeaders(headers, true);
  EXPECT_EQ("filter_removed_required_request_headers{missing_required_header:_:method}",
            callbacks_.details());
  router_->onDestroy();
}

// A local reply from an upstream HTTP filter never reached the host, so its end is not a completed
// upstream response and must not clear the request level failure count.
TEST_F(RouterTest, UpstreamFilterLocalReplyDoesNotReportRequestComplete) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.removeMethod();

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _))
      .Times(0);
  EXPECT_CALL(encoder, encodeHeaders(_, _))
      .WillOnce([](const Http::RequestHeaderMap& headers, bool) -> Http::Status {
        return Http::HeaderUtility::checkRequiredRequestHeaders(headers);
      });
  EXPECT_CALL(callbacks_, encodeHeaders_(_, false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  router_->decodeHeaders(headers, true);
  router_->onDestroy();
}

// With the runtime guard disabled, the upstream codec filter's local reply goes straight to the
// downstream filter manager, and the response timer is still created when the request completes.
TEST_F(RouterTest, MissingRequiredHeadersUpstreamFilterLocalReplyViaFilterChainDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.upstream_filter_local_reply_via_upstream_filter_chain",
        "false"}});
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.removeMethod();

  EXPECT_CALL(encoder, encodeHeaders(_, _))
      .WillOnce([](const Http::RequestHeaderMap& headers, bool) -> Http::Status {
        return Http::HeaderUtility::checkRequiredRequestHeaders(headers);
      });
  EXPECT_CALL(
      callbacks_,
      sendLocalReply(Http::Code::ServiceUnavailable, Eq("missing required header: :method"), _, _,
                     "filter_removed_required_request_headers{missing_required_header:_:method}"))
      .WillOnce([] {});
  EXPECT_CALL(callbacks_, encodeHeaders_(_, _)).Times(0);
  router_->decodeHeaders(headers, true);
  router_->onDestroy();
}

TEST_F(RouterTest, ClusterNotFound) {
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::NoClusterFound));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  ON_CALL(cm_, getThreadLocalCluster(_)).WillByDefault(Return(nullptr));
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1UL, stats_store_.counter("test.no_cluster").value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_EQ(callbacks_.details(), "cluster_not_found");
}

TEST_F(RouterTest, PoolFailureWithPriority) {
  ON_CALL(callbacks_.route_->route_entry_, priority())
      .WillByDefault(Return(Upstream::ResourcePriority::High));
  EXPECT_CALL(cm_.thread_local_cluster_,
              httpConnPool(_, Upstream::ResourcePriority::High, _, router_.get()));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::StreamDecoder&, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        callbacks.onPoolFailure(ConnectionPool::PoolFailureReason::RemoteConnectionFailure,
                                "tls version mismatch", cm_.thread_local_cluster_.conn_pool_.host_);
        return nullptr;
      });

  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "503"}, {"content-length", "98"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamConnectionFailure));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
  // Pool failure, so upstream request was not initiated.
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_EQ(
      callbacks_.details(),
      "upstream_reset_before_response_started{remote_connection_failure|tls_version_mismatch}");
}

TEST_F(RouterTest, PoolFailureDueToConnectTimeout) {
  ON_CALL(callbacks_.route_->route_entry_, priority())
      .WillByDefault(Return(Upstream::ResourcePriority::High));
  EXPECT_CALL(cm_.thread_local_cluster_,
              httpConnPool(_, Upstream::ResourcePriority::High, _, router_.get()));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::StreamDecoder&, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        callbacks.onPoolFailure(ConnectionPool::PoolFailureReason::Timeout, "connect_timeout",
                                cm_.thread_local_cluster_.conn_pool_.host_);
        return nullptr;
      });

  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "503"}, {"content-length", "91"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamConnectionFailure));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
  // Pool failure, so upstream request was not initiated.
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_EQ(callbacks_.details(),
            "upstream_reset_before_response_started{connection_timeout|connect_timeout}");
}

// A pending request timeout is reported as a connection timeout, but neither outlier detection nor
// the host's error stats count it, since it does not show that the host failed.
TEST_F(RouterTest, PoolFailureDueToPendingTimeout) {
  // The pool queues the request, and the pending request timeout fires after newStream returns.
  Http::ConnectionPool::Callbacks* conn_pool_callbacks = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::StreamDecoder&, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        conn_pool_callbacks = &callbacks;
        return &cancellable_;
      });
  expectResponseTimerCreate();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_, putResult(_, _))
      .Times(0);

  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "503"}, {"content-length", "91"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamConnectionFailure));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  ASSERT_NE(nullptr, conn_pool_callbacks);
  EXPECT_CALL(cancellable_, cancel(_)).Times(0);
  conn_pool_callbacks->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout",
                                     cm_.thread_local_cluster_.conn_pool_.host_);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(callbacks_.details(),
            "upstream_reset_before_response_started{connection_timeout|pending_request_timeout}");
  // The access log still names the host whose pool timed the request out.
  ASSERT_NE(nullptr, callbacks_.stream_info_.upstreamInfo());
  EXPECT_EQ(cm_.thread_local_cluster_.conn_pool_.host_,
            callbacks_.stream_info_.upstreamInfo()->upstreamHost());
}

TEST_F(RouterTest, Http1Upstream) {
  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, std::optional<Http::Protocol>(), _));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(Return(&cancellable_));
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  EXPECT_CALL(callbacks_.route_->route_entry_, finalizeRequestHeaders(_, _, _, true))
      .WillOnce([this](Http::RequestHeaderMap& headers, const Formatter::Context& context,
                       const StreamInfo::StreamInfo&, bool) {
        EXPECT_EQ(context.requestHeaders().ptr(), &headers);
        EXPECT_EQ(context.activeSpan().ptr(), &span_);
      });

  router_->decodeHeaders(headers, true);
  EXPECT_EQ("10", headers.get_("x-envoy-expected-rq-timeout-ms"));

  // When the router filter gets reset we should cancel the pool request.
  EXPECT_CALL(cancellable_, cancel(_));
  router_->onDestroy();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
}

TEST_F(RouterTest, Http2Upstream) {
  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, std::optional<Http::Protocol>(), _));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(Return(&cancellable_));
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);

  router_->decodeHeaders(headers, true);

  // When the router filter gets reset we should cancel the pool request.
  EXPECT_CALL(cancellable_, cancel(_));
  router_->onDestroy();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
}

TEST_F(RouterTest, HashPolicy) {
  ON_CALL(callbacks_.route_->route_entry_, hashPolicy())
      .WillByDefault(Return(&callbacks_.route_->route_entry_.hash_policy_));
  EXPECT_CALL(callbacks_.route_->route_entry_.hash_policy_, generateHash(_, _, _))
      .WillOnce(Return(std::optional<uint64_t>(10)));
  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _))
      .WillOnce([&](Upstream::HostConstSharedPtr, Upstream::ResourcePriority,
                    std::optional<Http::Protocol>, Upstream::LoadBalancerContext* context) {
        EXPECT_EQ(10UL, context->computeHashKey().value());
        return Upstream::HttpPoolData([]() {}, &cm_.thread_local_cluster_.conn_pool_);
      });
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(Return(&cancellable_));
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // When the router filter gets reset we should cancel the pool request.
  EXPECT_CALL(cancellable_, cancel(_));
  router_->onDestroy();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
}

TEST_F(RouterTest, HashPolicyNoHash) {
  ON_CALL(callbacks_.route_->route_entry_, hashPolicy())
      .WillByDefault(Return(&callbacks_.route_->route_entry_.hash_policy_));
  EXPECT_CALL(callbacks_.route_->route_entry_.hash_policy_, generateHash(_, _, _))
      .WillOnce(Return(std::optional<uint64_t>()));
  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, router_.get()))
      .WillOnce([&](Upstream::HostConstSharedPtr, Upstream::ResourcePriority,
                    std::optional<Http::Protocol>, Upstream::LoadBalancerContext* context) {
        EXPECT_FALSE(context->computeHashKey());
        return Upstream::HttpPoolData([]() {}, &cm_.thread_local_cluster_.conn_pool_);
      });
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(Return(&cancellable_));
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // When the router filter gets reset we should cancel the pool request.
  EXPECT_CALL(cancellable_, cancel(_));
  router_->onDestroy();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
}

TEST_F(RouterTest, AddHeadersFromUpstreamLb) {
  ON_CALL(cm_.thread_local_cluster_, chooseHost(_))
      .WillByDefault([this](Upstream::LoadBalancerContext* context) {
        context->setHeadersModifier([](Http::ResponseHeaderMap& headers) {
          headers.setCopy(Http::LowerCaseString("test-key"), "test-value");
        });
        return Upstream::HostSelectionResponse{cm_.thread_local_cluster_.lb_.host_};
      });

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce([](const Http::HeaderMap& headers, const bool) -> void {
        EXPECT_EQ(headers.get(Http::LowerCaseString("test-key"))[0]->value().getStringView(),
                  "test-value");
      });
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_EQ(callbacks_.details(), "via_upstream");
  // When the router filter gets reset we should cancel the pool request.
  router_->onDestroy();
}

TEST_F(RouterTest, HashKeyNoHashPolicy) {
  ON_CALL(callbacks_.route_->route_entry_, hashPolicy()).WillByDefault(Return(nullptr));
  EXPECT_FALSE(router_->computeHashKey().has_value());
}

TEST_F(RouterTest, AddCookie) {
  ON_CALL(callbacks_.route_->route_entry_, hashPolicy())
      .WillByDefault(Return(&callbacks_.route_->route_entry_.hash_policy_));
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _))
      .WillOnce([&](Upstream::HostConstSharedPtr, Upstream::ResourcePriority,
                    std::optional<Http::Protocol>, Upstream::LoadBalancerContext* context) {
        EXPECT_EQ(10UL, context->computeHashKey().value());
        return Upstream::HttpPoolData([]() {}, &cm_.thread_local_cluster_.conn_pool_);
      });

  std::string cookie_value;
  EXPECT_CALL(callbacks_.route_->route_entry_.hash_policy_, generateHash(_, _, _))
      .WillOnce([&](OptRef<const Http::RequestHeaderMap>, OptRef<const StreamInfo::StreamInfo>,
                    Http::HashPolicy::AddCookieCallback add_cookie) {
        cookie_value = add_cookie("foo", "", std::chrono::seconds(1337), {});
        return std::optional<uint64_t>(10);
      });

  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce([&](const Http::HeaderMap& headers, const bool) -> void {
        EXPECT_EQ(
            std::string{headers.get(Http::Headers::get().SetCookie)[0]->value().getStringView()},
            "foo=\"" + cookie_value + "\"; Max-Age=1337; HttpOnly");
      });
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_EQ(callbacks_.details(), "via_upstream");
  // When the router filter gets reset we should cancel the pool request.
  router_->onDestroy();
}

TEST_F(RouterTest, AddCookieNoDuplicate) {
  ON_CALL(callbacks_.route_->route_entry_, hashPolicy())
      .WillByDefault(Return(&callbacks_.route_->route_entry_.hash_policy_));
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _))
      .WillOnce([&](Upstream::HostConstSharedPtr, Upstream::ResourcePriority,
                    std::optional<Http::Protocol>, Upstream::LoadBalancerContext* context) {
        EXPECT_EQ(10UL, context->computeHashKey().value());
        return Upstream::HttpPoolData([]() {}, &cm_.thread_local_cluster_.conn_pool_);
      });
  EXPECT_CALL(callbacks_.route_->route_entry_.hash_policy_, generateHash(_, _, _))
      .WillOnce([&](OptRef<const Http::RequestHeaderMap>, OptRef<const StreamInfo::StreamInfo>,
                    Http::HashPolicy::AddCookieCallback add_cookie) {
        // this should be ignored
        add_cookie("foo", "", std::chrono::seconds(1337), {});
        return std::optional<uint64_t>(10);
      });

  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce([&](const Http::HeaderMap& headers, const bool) -> void {
        EXPECT_EQ(
            std::string{headers.get(Http::Headers::get().SetCookie)[0]->value().getStringView()},
            "foo=baz");
      });
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}, {"set-cookie", "foo=baz"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
  // When the router filter gets reset we should cancel the pool request.
  router_->onDestroy();
}

TEST_F(RouterTest, AddMultipleCookies) {
  ON_CALL(callbacks_.route_->route_entry_, hashPolicy())
      .WillByDefault(Return(&callbacks_.route_->route_entry_.hash_policy_));
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _))
      .WillOnce([&](Upstream::HostConstSharedPtr, Upstream::ResourcePriority,
                    std::optional<Http::Protocol>, Upstream::LoadBalancerContext* context) {
        EXPECT_EQ(10UL, context->computeHashKey().value());
        return Upstream::HttpPoolData([]() {}, &cm_.thread_local_cluster_.conn_pool_);
      });

  std::string choco_c, foo_c;
  EXPECT_CALL(callbacks_.route_->route_entry_.hash_policy_, generateHash(_, _, _))
      .WillOnce([&](OptRef<const Http::RequestHeaderMap>, OptRef<const StreamInfo::StreamInfo>,
                    Http::HashPolicy::AddCookieCallback add_cookie) {
        choco_c = add_cookie("choco", "", std::chrono::seconds(15), {});
        foo_c = add_cookie("foo", "/path", std::chrono::seconds(1337), {});
        return std::optional<uint64_t>(10);
      });

  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce([&](const Http::HeaderMap& headers, const bool) -> void {
        MockFunction<void(const std::string&)> cb;
        EXPECT_CALL(cb, Call("foo=\"" + foo_c + "\"; Max-Age=1337; Path=/path; HttpOnly"));
        EXPECT_CALL(cb, Call("choco=\"" + choco_c + "\"; Max-Age=15; HttpOnly"));

        headers.iterate([&cb](const Http::HeaderEntry& header) -> Http::HeaderMap::Iterate {
          if (header.key() == Http::Headers::get().SetCookie.get()) {
            cb.Call(std::string(header.value().getStringView()));
          }
          return Http::HeaderMap::Iterate::Continue;
        });
      });
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
  router_->onDestroy();
}

// Regression test for the crash in addDownstreamSetCookie() on the
// Http::AsyncClient-driven router path (ext_authz / ratelimit side calls,
// mirror/shadow), where there is no downstream connection. Previously the cookie
// seed unconditionally dereferenced the null downstream connection and crashed
// the worker whenever a cookie hash policy was configured. The call must now
// degrade to a stable empty seed and not crash.
TEST_F(RouterTest, AddCookieNullDownstreamConnection) {
  router_->downstream_connection_is_null_ = true;

  ON_CALL(callbacks_.route_->route_entry_, hashPolicy())
      .WillByDefault(Return(&callbacks_.route_->route_entry_.hash_policy_));
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _))
      .WillOnce(Invoke([&](Upstream::HostConstSharedPtr, Upstream::ResourcePriority,
                           std::optional<Http::Protocol>, Upstream::LoadBalancerContext* context) {
        EXPECT_EQ(10UL, context->computeHashKey().value());
        return Upstream::HttpPoolData([]() {}, &cm_.thread_local_cluster_.conn_pool_);
      }));

  std::string cookie_value = "not-empty";
  EXPECT_CALL(callbacks_.route_->route_entry_.hash_policy_, generateHash(_, _, _))
      .WillOnce(
          Invoke([&](OptRef<const Http::RequestHeaderMap>, OptRef<const StreamInfo::StreamInfo>,
                     Http::HashPolicy::AddCookieCallback add_cookie) {
            // Pre-fix this dereferenced the null downstream connection and crashed
            // the worker; it must now return a stable empty seed.
            cookie_value = add_cookie("foo", "", std::chrono::seconds(1337), {});
            return std::optional<uint64_t>(10);
          }));

  // With no downstream connection the cookie is not generated, so no Set-Cookie
  // header is emitted downstream.
  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce(Invoke([&](const Http::HeaderMap& headers, const bool) -> void {
        EXPECT_TRUE(headers.get(Http::Headers::get().SetCookie).empty());
      }));
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);

  // The worker did not crash and the async path produced a stable empty cookie.
  EXPECT_EQ(cookie_value, "");
  router_->onDestroy();
}

TEST_F(RouterTest, MetadataNoOp) { EXPECT_EQ(nullptr, router_->metadataMatchCriteria()); }

TEST_F(RouterTest, MetadataMatchCriteria) {
  ON_CALL(callbacks_.route_->route_entry_, metadataMatchCriteria())
      .WillByDefault(Return(&callbacks_.route_->route_entry_.metadata_matches_criteria_));
  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _))
      .WillOnce([&](Upstream::HostConstSharedPtr, Upstream::ResourcePriority,
                    std::optional<Http::Protocol>, Upstream::LoadBalancerContext* context) {
        EXPECT_EQ(context->metadataMatchCriteria(),
                  &callbacks_.route_->route_entry_.metadata_matches_criteria_);
        return Upstream::HttpPoolData([]() {}, &cm_.thread_local_cluster_.conn_pool_);
      });
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(Return(&cancellable_));
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // When the router filter gets reset we should cancel the pool request.
  EXPECT_CALL(cancellable_, cancel(_));
  router_->onDestroy();
}

TEST_F(RouterTest, MetadataMatchCriteriaFromRequest) {
  // Set up route metadata that will be overridden by request metadata
  setRouteMetadataMatchCriteria(R"EOF(
filter_metadata:
  envoy.lb:
    version: v3.0
)EOF");

  // Set up request metadata that overrides route metadata
  setRequestMetadata({{"version", "v3.1"}, {"stage", "devel"}});

  executeMetadataTest([](const auto& match) {
    EXPECT_EQ(match.size(), 2);
    auto it = match.begin();

    // Note: metadataMatchCriteria() keeps its entries sorted, so the order matters.

    // `stage` was only set by the request, not by the route entry.
    EXPECT_EQ((*it)->name(), "stage");
    EXPECT_EQ((*it)->value().value().string_value(), "devel");
    it++;

    // `version` should be what came from the request, overriding the route entry.
    EXPECT_EQ((*it)->name(), "version");
    EXPECT_EQ((*it)->value().value().string_value(), "v3.1");
  });
}

TEST_F(RouterTest, MetadataMatchCriteriaFromRequestNoRouteEntryMatch) {
  // No route metadata set
  ON_CALL(callbacks_.route_->route_entry_, metadataMatchCriteria()).WillByDefault(Return(nullptr));

  // Set up request metadata only
  setRequestMetadata({{"version", "v3.1"}, {"stage", "devel"}});

  executeMetadataTest([](const auto& match) {
    EXPECT_EQ(match.size(), 2);
    auto it = match.begin();

    // Note: metadataMatchCriteria() keeps its entries sorted, so the order matters.

    // `stage` was only set by the request.
    EXPECT_EQ((*it)->name(), "stage");
    EXPECT_EQ((*it)->value().value().string_value(), "devel");
    it++;

    // `version` should be what came from the request.
    EXPECT_EQ((*it)->name(), "version");
    EXPECT_EQ((*it)->value().value().string_value(), "v3.1");
  });
}

TEST_F(RouterTest, NoMetadataMatchCriteria) {
  ON_CALL(callbacks_.route_->route_entry_, metadataMatchCriteria()).WillByDefault(Return(nullptr));
  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _))
      .WillOnce([&](Upstream::HostConstSharedPtr, Upstream::ResourcePriority,
                    std::optional<Http::Protocol>, Upstream::LoadBalancerContext* context) {
        EXPECT_EQ(context->metadataMatchCriteria(), nullptr);
        return Upstream::HttpPoolData([]() {}, &cm_.thread_local_cluster_.conn_pool_);
      });
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(Return(&cancellable_));
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // When the router filter gets reset we should cancel the pool request.
  EXPECT_CALL(cancellable_, cancel(_));
  router_->onDestroy();
}

TEST_F(RouterTest, MetadataMatchCriteriaFromConnectionOnly) {
  setConnectionMetadata(R"EOF(
filter_metadata:
  envoy.lb:
    version: v3.1
)EOF");

  ON_CALL(callbacks_.route_->route_entry_, metadataMatchCriteria()).WillByDefault(Return(nullptr));

  executeMetadataTest([](const auto& match) {
    EXPECT_EQ(match.size(), 1);

    auto it = match.begin();
    EXPECT_EQ((*it)->name(), "version");
    EXPECT_EQ((*it)->value().value().string_value(), "v3.1");
  });
}

TEST_F(RouterTest, MetadataMatchCriteriaRouteAndConnection) {
  setRouteMetadataMatchCriteria(R"EOF(
filter_metadata:
  envoy.lb:
    version: v2.0
    env: prod
)EOF");

  setConnectionMetadata(R"EOF(
filter_metadata:
  envoy.lb:
    version: v3.0
    stage: devel
)EOF");

  executeMetadataTest([](const auto& match) {
    EXPECT_EQ(match.size(), 3);
    auto it = match.begin();

    EXPECT_EQ((*it)->name(), "env");
    EXPECT_EQ((*it)->value().value().string_value(), "prod");
    it++;

    EXPECT_EQ((*it)->name(), "stage");
    EXPECT_EQ((*it)->value().value().string_value(), "devel");
    it++;

    // Connection metadata overrides route metadata for "version"
    EXPECT_EQ((*it)->name(), "version");
    EXPECT_EQ((*it)->value().value().string_value(), "v3.0");
  });
}

TEST_F(RouterTest, MetadataMatchCriteriaConnectionAndRequest) {
  setConnectionMetadata(R"EOF(
filter_metadata:
  envoy.lb:
    version: v3.0
    stage: staging
)EOF");

  setRequestMetadata({{"version", "v4.0"}, {"env", "test"}});

  ON_CALL(callbacks_.route_->route_entry_, metadataMatchCriteria()).WillByDefault(Return(nullptr));

  executeMetadataTest([](const auto& match) {
    EXPECT_EQ(match.size(), 3);
    auto it = match.begin();

    EXPECT_EQ((*it)->name(), "env");
    EXPECT_EQ((*it)->value().value().string_value(), "test");
    it++;

    EXPECT_EQ((*it)->name(), "stage");
    EXPECT_EQ((*it)->value().value().string_value(), "staging");
    it++;

    // Request metadata overrides connection metadata for "version"
    EXPECT_EQ((*it)->name(), "version");
    EXPECT_EQ((*it)->value().value().string_value(), "v4.0");
  });
}

TEST_F(RouterTest, MetadataMatchCriteriaAllThreeTypes) {
  setRouteMetadataMatchCriteria(R"EOF(
filter_metadata:
  envoy.lb:
    version: v1.0
    env: prod
    cluster: east
)EOF");

  setConnectionMetadata(R"EOF(
filter_metadata:
  envoy.lb:
    version: v2.0
    stage: staging
)EOF");

  setRequestMetadata({{"version", "v3.0"}, {"deployment", "canary"}});

  executeMetadataTest([](const auto& match) {
    EXPECT_EQ(match.size(), 5);
    auto it = match.begin();

    // Sorted order: cluster, deployment, env, stage, version
    EXPECT_EQ((*it)->name(), "cluster");
    EXPECT_EQ((*it)->value().value().string_value(), "east");
    it++;

    EXPECT_EQ((*it)->name(), "deployment");
    EXPECT_EQ((*it)->value().value().string_value(), "canary");
    it++;

    EXPECT_EQ((*it)->name(), "env");
    EXPECT_EQ((*it)->value().value().string_value(), "prod");
    it++;

    EXPECT_EQ((*it)->name(), "stage");
    EXPECT_EQ((*it)->value().value().string_value(), "staging");
    it++;

    // Request metadata has highest priority for "version"
    EXPECT_EQ((*it)->name(), "version");
    EXPECT_EQ((*it)->value().value().string_value(), "v3.0");
  });
}

TEST_F(RouterTest, MetadataMatchCriteriaPrecedenceTest) {
  setRouteMetadataMatchCriteria(R"EOF(
filter_metadata:
  envoy.lb:
    priority_key: route_value
    route_only: route_data
)EOF");

  setConnectionMetadata(R"EOF(
filter_metadata:
  envoy.lb:
    priority_key: connection_value
    connection_only: connection_data
)EOF");

  setRequestMetadata({{"priority_key", "request_value"}, {"request_only", "request_data"}});

  executeMetadataTest([](const auto& match) {
    EXPECT_EQ(match.size(), 4);

    // Verify that request metadata wins for the conflicting key
    bool found_priority_key = false;
    for (const auto& criterion : match) {
      if (criterion->name() == "priority_key") {
        EXPECT_EQ(criterion->value().value().string_value(), "request_value");
        found_priority_key = true;
        break;
      }
    }
    EXPECT_TRUE(found_priority_key);
  });
}

TEST_F(RouterTest, CancelBeforeBoundToPool) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(Return(&cancellable_));
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // When the router filter gets reset we should cancel the pool request.
  EXPECT_CALL(cancellable_, cancel(_));
  router_->onDestroy();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
}

TEST_F(RouterTest, NoHost) {
  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _)).WillOnce(Return(std::nullopt));

  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "503"}, {"content-length", "19"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::NoHealthyUpstream));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(0U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_rq_maintenance_mode")
                    .value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_EQ(callbacks_.details(), "no_healthy_upstream");
}

TEST_F(RouterTest, AsyncHostSelectionClusterRemovedBeforeCompletion) {
  EXPECT_CALL(cm_.thread_local_cluster_, chooseHost(_))
      .WillOnce([](Upstream::LoadBalancerContext*) {
        return Upstream::HostSelectionResponse{nullptr,
                                               std::make_unique<TestAsyncHostSelectionHandle>()};
      });

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  EXPECT_EQ(Http::FilterHeadersStatus::StopAllIterationAndWatermark,
            router_->decodeHeaders(headers, true));

  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "503"}, {"content-length", "19"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  EXPECT_CALL(callbacks_, continueDecoding()).Times(0);
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::NoHealthyUpstream));

  router_->onAsyncHostSelection(nullptr, "load_balancer_destroyed");

  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_EQ(callbacks_.details(), "load_balancer_destroyed");
}

TEST_F(RouterTest, RouterLoadShedTest) {
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  ON_CALL(callbacks_, shouldLoadShed()).WillByDefault(Return(true));
  router_->decodeHeaders(headers, true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(callbacks_.details(), "overload");
  EXPECT_EQ(1UL, router_->stats().rq_overload_local_reply_.value());
}

TEST_F(RouterTest, MaintenanceMode) {
  EXPECT_CALL(*cm_.thread_local_cluster_.cluster_.info_, maintenanceMode()).WillOnce(Return(true));

  Http::TestResponseHeaderMapImpl response_headers{{":status", "503"},
                                                   {"content-length", "16"},
                                                   {"content-type", "text/plain"},
                                                   {"x-envoy-overloaded", "true"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamOverflow));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_rq_maintenance_mode")
                    .value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->load_report_stats_store_
                    .counter("upstream_rq_dropped")
                    .value());
  EXPECT_EQ(callbacks_.details(), "maintenance_mode");
}

// DropOverload pass test
TEST_F(RouterTest, DropOverloadPassed) {
  EXPECT_CALL(cm_.thread_local_cluster_, dropOverload()).WillRepeatedly(Return(UnitFloat(0.3)));
  EXPECT_CALL(random_, random())
      .WillRepeatedly(Return(0.5 * float(std::numeric_limits<uint64_t>::max())));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(0U, cm_.thread_local_cluster_.cluster_.info_->load_report_stats_store_
                    .counter("upstream_rq_drop_overload")
                    .value());
  EXPECT_EQ(0U, cm_.thread_local_cluster_.cluster_.info_->load_report_stats_store_
                    .counter("upstream_rq_dropped")
                    .value());
  router_->onDestroy();
}

// DropOverload drop test
TEST_F(RouterTest, DropOverloadDropped) {
  EXPECT_CALL(cm_.thread_local_cluster_, dropOverload()).WillRepeatedly(Return(UnitFloat(0.3)));
  EXPECT_CALL(random_, random())
      .WillRepeatedly(Return(0.2 * float(std::numeric_limits<uint64_t>::max())));

  Http::TestResponseHeaderMapImpl response_headers{{":status", "503"},
                                                   {"content-length", "13"},
                                                   {"content-type", "text/plain"},
                                                   {"x-envoy-drop-overload", "true"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  EXPECT_CALL(callbacks_.stream_info_, setResponseFlag(StreamInfo::CoreResponseFlag::DropOverLoad));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->load_report_stats_store_
                    .counter("upstream_rq_drop_overload")
                    .value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->load_report_stats_store_
                    .counter("upstream_rq_dropped")
                    .value());
  EXPECT_EQ(callbacks_.details(), "drop_overload");
}

// UnconditionalDropOverload drop test
TEST_F(RouterTest, UnconditionalDropOverloadDropped) {
  EXPECT_CALL(cm_.thread_local_cluster_, dropOverload()).WillRepeatedly(Return(UnitFloat(1.0)));
  Http::TestResponseHeaderMapImpl response_headers{{":status", "503"},
                                                   {"content-length", "27"},
                                                   {"content-type", "text/plain"},
                                                   {"x-envoy-unconditional-drop-overload", "true"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UnconditionalDropOverload));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->load_report_stats_store_
                    .counter("upstream_rq_drop_overload")
                    .value());
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->load_report_stats_store_
                    .counter("upstream_rq_dropped")
                    .value());
  EXPECT_EQ(callbacks_.details(), "unconditional_drop_overload");
}

TEST_F(RouterTest, ResponseCodeDetailsSetByUpstream) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
}

TEST_F(RouterTest, ResponseCodeSetByUpstream) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
  EXPECT_TRUE(callbacks_.streamInfo().responseCode().has_value());
  EXPECT_EQ(callbacks_.streamInfo().responseCode().value(), 200);
}

// Validate that x-envoy-upstream-service-time is added on a regular
// request/response path.
TEST_F(RouterTest, EnvoyUpstreamServiceTime) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  EXPECT_CALL(callbacks_, encodeHeaders_(_, true)).WillOnce([](Http::HeaderMap& headers, bool) {
    EXPECT_FALSE(headers.get(Http::Headers::get().EnvoyUpstreamServiceTime).empty());
  });
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
}

// With envoy.reloadable_features.preserve_downstream_keepalive enabled, the router removes the
// upstream's Keep-Alive header from a response to an HTTP/1.1 downstream, and with it disabled the
// header reaches the connection manager. The guard is read for every request, so a runtime change
// applies to the next one.
TEST_F(RouterTest, UpstreamKeepAliveFollowsPreserveDownstreamKeepAliveGuard) {
  TestScopedRuntime scoped_runtime;
  ON_CALL(callbacks_.stream_info_, protocol()).WillByDefault(Return(Http::Protocol::Http11));
  const auto upstream_keep_alive_reaches_downstream = [this]() -> bool {
    recreateFilter();
    NiceMock<Http::MockRequestEncoder> encoder;
    Http::ResponseDecoder* response_decoder = nullptr;
    expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http11);
    expectResponseTimerCreate();

    Http::TestRequestHeaderMapImpl headers;
    HttpTestUtility::addDefaultHeaders(headers);
    router_->decodeHeaders(headers, true);

    bool has_keep_alive = false;
    EXPECT_CALL(callbacks_, encodeHeaders_(_, true))
        .WillOnce([&has_keep_alive](Http::ResponseHeaderMap& response_headers, bool) {
          has_keep_alive = response_headers.KeepAlive() != nullptr;
        });
    response_decoder->decodeHeaders(Http::ResponseHeaderMapPtr(new Http::TestResponseHeaderMapImpl{
                                        {":status", "200"}, {"keep-alive", "timeout=5"}}),
                                    true);
    router_->onDestroy();
    return has_keep_alive;
  };

  EXPECT_FALSE(upstream_keep_alive_reaches_downstream());
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.preserve_downstream_keepalive", "false"}});
  EXPECT_TRUE(upstream_keep_alive_reaches_downstream());
  scoped_runtime.mergeValues({{"envoy.reloadable_features.preserve_downstream_keepalive", "true"}});
  EXPECT_FALSE(upstream_keep_alive_reaches_downstream());
}

// Test that x-envoy-degraded header causes ExtOriginRequestDegraded to be reported
TEST_F(RouterTest, OutlierDetectionDegradedHeaderWithSuccessResponse) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // Response with 200 status and x-envoy-degraded header
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_headers->setEnvoyDegraded("");

  // Should report degraded, not success
  allowRequestCompleteReport();
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::ExtOriginRequestDegraded, std::optional<uint64_t>(200)));

  response_decoder->decodeHeaders(std::move(response_headers), true);
}

// Test that 5xx error takes priority over degraded header
TEST_F(RouterTest, OutlierDetectionFivexxTakesPriorityOverDegraded) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // Response with 503 status and x-envoy-degraded header
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  response_headers->setEnvoyDegraded("");

  // Should report failed, not degraded (5xx takes priority)
  allowRequestCompleteReport();
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::ExtOriginRequestFailed, std::optional<uint64_t>(503)));

  response_decoder->decodeHeaders(std::move(response_headers), true);
}

// Test that response without degraded header reports success
TEST_F(RouterTest, OutlierDetectionSuccessResponseWithoutDegradedHeader) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // Response with 200 status and no x-envoy-degraded header
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});

  // Should report success
  allowRequestCompleteReport();
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::ExtOriginRequestSuccess, std::optional<uint64_t>(200)));

  response_decoder->decodeHeaders(std::move(response_headers), true);
}

// Test that 4xx response with degraded header reports degraded
TEST_F(RouterTest, OutlierDetectionFourxxWithDegradedHeader) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // Response with 404 status and x-envoy-degraded header
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "404"}});
  response_headers->setEnvoyDegraded("");

  // Should report degraded (4xx is not an ejection-level error)
  allowRequestCompleteReport();
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::ExtOriginRequestDegraded, std::optional<uint64_t>(404)));

  response_decoder->decodeHeaders(std::move(response_headers), true);
}

// Validate that x-envoy-attempt-count is added to request headers when the option is true.
TEST_F(RouterTest, EnvoyAttemptCountInRequest) {
  verifyAttemptCountInRequestBasic(
      /* set_include_attempt_count_in_request */ true,
      /* preset_count*/ std::nullopt,
      /* expected_count */ 1);
}

// Validate that x-envoy-attempt-count is overwritten by the router on request headers, if the
// header is sent from the downstream and the option is set to true.
TEST_F(RouterTest, EnvoyAttemptCountInRequestOverwritten) {
  verifyAttemptCountInRequestBasic(
      /* set_include_attempt_count_in_request */ true,
      /* preset_count*/ 123,
      /* expected_count */ 1);
}

// Validate that x-envoy-attempt-count is not overwritten by the router on request headers, if the
// header is sent from the downstream and the option is set to false.
TEST_F(RouterTest, EnvoyAttemptCountInRequestNotOverwritten) {
  verifyAttemptCountInRequestBasic(
      /* set_include_attempt_count_in_request */ false,
      /* preset_count*/ 123,
      /* expected_count */ 123);
}

class MockRetryOptionsPredicate : public Upstream::RetryOptionsPredicate {
public:
  MOCK_METHOD(UpdateOptionsReturn, updateOptions, (const UpdateOptionsParameters& parameters),
              (const));
};

// Also verify retry options predicates work.
TEST_F(RouterTest, EnvoyAttemptCountInRequestUpdatedInRetries) {
  auto retry_options_predicate = std::make_shared<MockRetryOptionsPredicate>();
  callbacks_.route_->route_entry_.retry_policy_->retry_options_predicates_.emplace_back(
      retry_options_predicate);

  setIncludeAttemptCountInRequest(true);

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  allowRequestCompleteReport();
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Initial request has 1 attempt.
  EXPECT_EQ(1, atoi(std::string(headers.getEnvoyAttemptCountValue()).c_str()));

  // 5xx response.
  router_->retry_state_->expectHeadersRetry();
  Upstream::RetryOptionsPredicate::UpdateOptionsReturn update_options_return{
      std::make_shared<Network::Socket::Options>()};
  EXPECT_CALL(*retry_options_predicate, updateOptions(_)).WillOnce(Return(update_options_return));
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage)
  response_decoder->decodeHeaders(std::move(response_headers1), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // Verify retry options predicate return values have been updated.
  EXPECT_EQ(update_options_return.new_upstream_socket_options_.value(),
            router_->upstreamSocketOptions());

  // We expect the 5xx response to kick off a new request.
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // The retry should cause the header to increase to 2.
  EXPECT_EQ(2, atoi(std::string(headers.getEnvoyAttemptCountValue()).c_str()));

  // Normal response.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->health_checker_, setUnhealthy(_))
      .Times(0);
  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers2), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
  EXPECT_EQ(2, callbacks_.stream_info_.attemptCount().value());
}

// Validate that x-envoy-attempt-count is added when option is true.
TEST_F(RouterTest, EnvoyAttemptCountInResponse) {
  verifyAttemptCountInResponseBasic(
      /* set_include_attempt_count_in_response */ true,
      /* preset_count */ std::nullopt,
      /* expected_count */ 1);
}

// Validate that x-envoy-attempt-count is overwritten by the router on response headers, if the
// header is sent from the upstream and the option is set to true.
TEST_F(RouterTest, EnvoyAttemptCountInResponseOverwritten) {
  verifyAttemptCountInResponseBasic(
      /* set_include_attempt_count_in_response */ true,
      /* preset_count */ 123,
      /* expected_count */ 1);
}

// Validate that x-envoy-attempt-count is not overwritten by the router on response headers, if the
// header is sent from the upstream and the option is not set to true.
TEST_F(RouterTest, EnvoyAttemptCountInResponseNotOverwritten) {
  verifyAttemptCountInResponseBasic(
      /* set_include_attempt_count_in_response */ false,
      /* preset_count */ 123,
      /* expected_count */ 123);
}

// Validate that router-set headers like x-envoy-expected-rq-timeout-ms are accessible in
// request_headers_to_add configuration.
TEST_F(RouterTest, RouterSetHeadersAccessibleInRequestHeadersToAdd) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        callbacks.onPoolReady(encoder, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });

  expectResponseTimerCreate();

  // Set up finalizeRequestHeaders to simulate request_headers_to_add with a reference to
  // x-envoy-expected-rq-timeout-ms. This will be called AFTER router-set headers are added.
  EXPECT_CALL(callbacks_.route_->route_entry_, finalizeRequestHeaders(_, _, _, _))
      .WillOnce([](Http::RequestHeaderMap& headers, const Formatter::Context&,
                   const StreamInfo::StreamInfo&, bool) {
        // Simulate request_headers_to_add configuration:
        // - header:
        //     key: x-timeout
        //     value: '%REQ(x-envoy-expected-rq-timeout-ms)%'
        //   append_action: ADD_IF_ABSENT
        const auto timeout_header =
            headers.get(Http::LowerCaseString("x-envoy-expected-rq-timeout-ms"));
        if (!timeout_header.empty()) {
          headers.addCopy(Http::LowerCaseString("x-timeout"),
                          timeout_header[0]->value().getStringView());
        }
      });

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // Verify that x-envoy-expected-rq-timeout-ms was set by the router.
  EXPECT_FALSE(headers.get_("x-envoy-expected-rq-timeout-ms").empty());

  // Verify that our request_headers_to_add logic was able to copy it to x-timeout.
  // This verifies the fix: finalizeRequestHeaders is called AFTER router-set headers.
  EXPECT_FALSE(headers.get_("x-timeout").empty());
  EXPECT_EQ(headers.get_("x-envoy-expected-rq-timeout-ms"), headers.get_("x-timeout"));

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
}

// Validate that x-envoy-attempt-count is present in local replies after an upstream attempt is
// made.
TEST_F(RouterTest, EnvoyAttemptCountInResponsePresentWithLocalReply) {
  setIncludeAttemptCountInResponse(true);

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::StreamDecoder&, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        callbacks.onPoolFailure(ConnectionPool::PoolFailureReason::RemoteConnectionFailure,
                                absl::string_view(), cm_.thread_local_cluster_.conn_pool_.host_);
        return nullptr;
      });

  Http::TestResponseHeaderMapImpl response_headers{{":status", "503"},
                                                   {"content-length", "98"},
                                                   {"content-type", "text/plain"},
                                                   {"x-envoy-attempt-count", "1"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamConnectionFailure));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  // Pool failure, so upstream request was never initiated.
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1)); // Expect 1 error for connection failure
  EXPECT_EQ(callbacks_.details(),
            "upstream_reset_before_response_started{remote_connection_failure}");
  EXPECT_EQ(1U, callbacks_.stream_info_.attemptCount().value());
}

// Validate that the x-envoy-attempt-count header in the downstream response reflects the number of
// of upstream requests that occurred when retries take place.
TEST_F(RouterTest, EnvoyAttemptCountInResponseWithRetries) {
  setIncludeAttemptCountInResponse(true);

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  allowRequestCompleteReport();
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_EQ(1U, callbacks_.stream_info_.attemptCount().value());

  // 5xx response.
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  response_decoder->decodeHeaders(std::move(response_headers1), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // We expect the 5xx response to kick off a new request.
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_EQ(2U, callbacks_.stream_info_.attemptCount().value());

  // Normal response.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->health_checker_, setUnhealthy(_))
      .Times(0);
  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  EXPECT_CALL(callbacks_, encodeHeaders_(_, true))
      .WillOnce([](Http::ResponseHeaderMap& headers, bool) {
        // Because a retry happened the number of attempts in the response headers should be 2.
        EXPECT_EQ(2, atoi(std::string(headers.getEnvoyAttemptCountValue()).c_str()));
      });
  response_decoder->decodeHeaders(std::move(response_headers2), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
}

// Validate that all DebugConfig options play nicely with each other.
TEST_F(RouterTest, AllDebugConfig) {
  auto debug_config = DebugConfigFactory().createFromBytes("true");
  callbacks_.streamInfo().filterState()->setData(DebugConfig::key(), std::move(debug_config),
                                                 StreamInfo::FilterState::LifeSpan::FilterChain);
  cm_.thread_local_cluster_.conn_pool_.host_->hostname_ = "scooby.doo";

  Http::TestResponseHeaderMapImpl response_headers{{":status", "204"},
                                                   {"x-envoy-not-forwarded", "true"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
}

TEST_F(RouterTest, DebugConfigFactory) {
  // Test creating DebugConfig with "true"
  auto debug_config_true = DebugConfigFactory().createFromBytes("true");
  EXPECT_NE(debug_config_true, nullptr);
  EXPECT_TRUE(dynamic_cast<DebugConfig*>(debug_config_true.get())->do_not_forward_);

  // Test creating DebugConfig with "false"
  auto debug_config_false = DebugConfigFactory().createFromBytes("false");
  EXPECT_NE(debug_config_false, nullptr);
  EXPECT_FALSE(dynamic_cast<DebugConfig*>(debug_config_false.get())->do_not_forward_);

  // Test factory name
  DebugConfigFactory factory;
  EXPECT_EQ(factory.name(), "envoy.router.debug_config");
}

TEST_F(RouterTest, NoRetriesOverflow) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  allowRequestCompleteReport();
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // 5xx response.
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  response_decoder->decodeHeaders(std::move(response_headers1), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // We expect the 5xx response to kick off a new request.
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // RetryOverflow kicks in.
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamOverflow));
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::NoOverflow));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->health_checker_, setUnhealthy(_))
      .Times(0);
  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  response_decoder->decodeHeaders(std::move(response_headers2), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 2));
  EXPECT_EQ(1UL,
            cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_retry_.value());
  EXPECT_EQ(1UL,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_retry_.value());
  EXPECT_EQ(1UL, route_stats_context_impl_->stats().upstream_rq_retry_.value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.cluster_.info_->trafficStats()
                     ->upstream_rq_retry_overflow_.value());
  EXPECT_EQ(1UL, callbacks_.route_->virtual_host_->virtual_cluster_.stats()
                     .upstream_rq_retry_overflow_.value());
  EXPECT_EQ(1UL, route_stats_context_impl_->stats().upstream_rq_retry_overflow_.value());
}

TEST_F(RouterTest, ResetDuringEncodeHeaders) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(callbacks_, removeDownstreamWatermarkCallbacks(_));
  EXPECT_CALL(callbacks_, addDownstreamWatermarkCallbacks(_));
  EXPECT_CALL(encoder, encodeHeaders(_, true))
      .WillOnce([&](const Http::HeaderMap&, bool) -> Http::Status {
        encoder.stream_.resetStream(Http::StreamResetReason::RemoteReset);
        return Http::okStatus();
      });

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  // First connection is successful and reset happens later on.
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectFailed, _))
      .Times(0);
  // The reset will be converted into an upstream codec filter local reply, which flows through
  // the upstream filter chain and is forwarded to the downstream by the router.
  // The local reply did not come from the upstream host, so it is not reported to outlier
  // detection.
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::ExtOriginRequestFailed, _))
      .Times(0);
  EXPECT_CALL(callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_CALL(callbacks_, encodeHeaders_(_, true))
      .WillOnce([](Http::ResponseHeaderMap& headers, bool) {
        EXPECT_EQ("503", headers.getStatusValue());
      });
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_EQ("upstream_reset_before_response_started{remote_reset}", callbacks_.details());
  router_->onDestroy();
}

// Requests whose upstream streams share one upstream connection, as the streams of an HTTP/2 or
// HTTP/3 connection do, and are reset when that connection goes away.
class RouterConnectionResetTest : public RouterTest {
public:
  // Starts a new upstream connection for the requests that follow. The pool hands every stream on
  // a connection that connection's filter state.
  void newUpstreamConnection() {
    upstream_stream_info_.filter_state_ = std::make_shared<StreamInfo::FilterStateImpl>(
        StreamInfo::FilterState::LifeSpan::Connection);
  }

  // Sends a request on a new router filter over the current upstream connection, then resets its
  // upstream stream with the reason before any response arrives.
  void sendAndResetRequest(Http::StreamResetReason reason, Http::Code code,
                           absl::string_view details) {
    recreateFilter();
    NiceMock<Http::MockRequestEncoder>& encoder = encoders_.emplace_back();
    Http::ResponseDecoder* response_decoder = nullptr;
    expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http2);
    expectResponseTimerCreate();
    Http::TestRequestHeaderMapImpl headers;
    HttpTestUtility::addDefaultHeaders(headers);
    router_->decodeHeaders(headers, true);
    // Each request still gets its own local reply, whether or not outlier detection counts it.
    auto local_replies = std::make_shared<int>(0);
    EXPECT_CALL(callbacks_, sendLocalReply(code, _, _, _, Eq(details)))
        .WillOnce([this,
                   local_replies](Http::Code reply_code, absl::string_view body,
                                  std::function<void(Http::ResponseHeaderMap&)> modify_headers,
                                  const std::optional<Grpc::Status::GrpcStatus> grpc_status,
                                  absl::string_view reply_details) {
          ++*local_replies;
          callbacks_.sendLocalReply_(reply_code, body, modify_headers, grpc_status, reply_details);
        })
        .RetiresOnSaturation();
    encoder.stream_.resetStream(reason);
    EXPECT_EQ(1, *local_replies);
    router_->onDestroy();
  }

  void expectOutlierResults(int connect_successes, int connect_failures) {
    EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
                putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, _))
        .Times(connect_successes);
    EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
                putResult(Upstream::Outlier::Result::LocalOriginConnectFailed, _))
        .Times(connect_failures);
  }

  // Turns on counting each upstream connection termination once, which is off by default.
  void countConnectionTerminationOnce() {
    scoped_runtime_.mergeValues(
        {{"envoy.reloadable_features.outlier_detection_count_connection_termination_once",
          "true"}});
  }

  bool connectionMarkedCounted() const {
    return upstream_stream_info_.filter_state_->hasDataWithName(
        "envoy.router.outlier_detection_connection_termination_counted");
  }

  static constexpr absl::string_view ConnectionTerminationDetails =
      "upstream_reset_before_response_started{connection_termination}";

  TestScopedRuntime scoped_runtime_;
  std::list<NiceMock<Http::MockRequestEncoder>> encoders_;
};

// One close that resets three streams of one upstream connection counts as one failure.
TEST_F(RouterConnectionResetTest, ConnectionTerminationCountsOncePerUpstreamConnection) {
  countConnectionTerminationOnce();
  expectOutlierResults(3, 1);
  newUpstreamConnection();
  for (int i = 0; i < 3; ++i) {
    sendAndResetRequest(Http::StreamResetReason::ConnectionTermination,
                        Http::Code::ServiceUnavailable, ConnectionTerminationDetails);
  }
  EXPECT_TRUE(connectionMarkedCounted());
}

// The termination of each upstream connection counts once.
TEST_F(RouterConnectionResetTest, ConnectionTerminationCountsOncePerEachUpstreamConnection) {
  countConnectionTerminationOnce();
  expectOutlierResults(4, 2);
  for (int connection = 0; connection < 2; ++connection) {
    newUpstreamConnection();
    sendAndResetRequest(Http::StreamResetReason::ConnectionTermination,
                        Http::Code::ServiceUnavailable, ConnectionTerminationDetails);
    sendAndResetRequest(Http::StreamResetReason::ConnectionTermination,
                        Http::Code::ServiceUnavailable, ConnectionTerminationDetails);
  }
}

// By default, every stream that the close resets counts.
TEST_F(RouterConnectionResetTest, ConnectionTerminationCountsEveryStreamByDefault) {
  expectOutlierResults(2, 2);
  newUpstreamConnection();
  sendAndResetRequest(Http::StreamResetReason::ConnectionTermination,
                      Http::Code::ServiceUnavailable, ConnectionTerminationDetails);
  sendAndResetRequest(Http::StreamResetReason::ConnectionTermination,
                      Http::Code::ServiceUnavailable, ConnectionTerminationDetails);
}

// By default, a connection termination leaves the connection unmarked.
TEST_F(RouterConnectionResetTest, ConnectionTerminationLeavesNoMarkerByDefault) {
  expectOutlierResults(1, 1);
  newUpstreamConnection();
  sendAndResetRequest(Http::StreamResetReason::ConnectionTermination,
                      Http::Code::ServiceUnavailable, ConnectionTerminationDetails);
  EXPECT_FALSE(connectionMarkedCounted());
}

// An object of another type under the marker's name, as config could set, is replaced by the
// marker, so the close still counts once.
TEST_F(RouterConnectionResetTest, ConnectionTerminationReplacesOtherObjectUnderMarkerName) {
  class OtherObject : public StreamInfo::FilterState::Object {};
  countConnectionTerminationOnce();
  expectOutlierResults(2, 1);
  newUpstreamConnection();
  upstream_stream_info_.filter_state_->setData(
      "envoy.router.outlier_detection_connection_termination_counted",
      std::make_shared<OtherObject>(), StreamInfo::FilterState::LifeSpan::Connection);
  sendAndResetRequest(Http::StreamResetReason::ConnectionTermination,
                      Http::Code::ServiceUnavailable, ConnectionTerminationDetails);
  sendAndResetRequest(Http::StreamResetReason::ConnectionTermination,
                      Http::Code::ServiceUnavailable, ConnectionTerminationDetails);
  EXPECT_EQ(nullptr, upstream_stream_info_.filter_state_->getDataReadOnly<OtherObject>(
                         "envoy.router.outlier_detection_connection_termination_counted"));
}

// A protocol error can reset one stream of a connection that stays open, so each counts.
TEST_F(RouterConnectionResetTest, ProtocolErrorCountsEveryStream) {
  countConnectionTerminationOnce();
  expectOutlierResults(2, 2);
  newUpstreamConnection();
  sendAndResetRequest(Http::StreamResetReason::ProtocolError, Http::Code::BadGateway,
                      "upstream_reset_before_response_started{protocol_error}");
  sendAndResetRequest(Http::StreamResetReason::ProtocolError, Http::Code::BadGateway,
                      "upstream_reset_before_response_started{protocol_error}");
}

// Only a connection termination marks the connection or goes uncounted once it is marked, so a
// refused stream before the counted termination, as an HTTP/2 upstream refuses the streams a
// GOAWAY leaves out, and a protocol error after it each count.
TEST_F(RouterConnectionResetTest, OtherResetReasonsCountAroundConnectionTermination) {
  countConnectionTerminationOnce();
  expectOutlierResults(3, 3);
  newUpstreamConnection();
  sendAndResetRequest(Http::StreamResetReason::RemoteRefusedStreamReset,
                      Http::Code::ServiceUnavailable,
                      "upstream_reset_before_response_started{remote_refused_stream_reset}");
  sendAndResetRequest(Http::StreamResetReason::ConnectionTermination,
                      Http::Code::ServiceUnavailable, ConnectionTerminationDetails);
  EXPECT_TRUE(connectionMarkedCounted());
  sendAndResetRequest(Http::StreamResetReason::ProtocolError, Http::Code::BadGateway,
                      "upstream_reset_before_response_started{protocol_error}");
}

TEST_F(RouterTest, UpstreamTimeoutAllStatsEmission) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout));
  EXPECT_CALL(encoder.stream_, resetStream(Http::StreamResetReason::LocalReset));
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage)
  response_decoder->decodeHeaders(std::move(response_headers), false);
  response_timeout_->invokeCallback();

  EXPECT_EQ(1U,
            cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_timeout")
                .value());
  EXPECT_EQ(
      1U, callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_timeout_.value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.conn_pool_.host_->stats().rq_timeout_.value());
}

// With the runtime guard off, timeouts are reported as LocalOriginTimeout as before.
TEST_F(RouterTest, ResponseTimeoutReportsLocalOriginTimeoutWithGuardOff) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.outlier_split_local_origin_request_failures", "false"}});

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginTimeout, _));
  response_timeout_->invokeCallback();
}

TEST_F(RouterTest, PerTryTimeoutReportsLocalOriginTimeoutWithGuardOff) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.outlier_split_local_origin_request_failures", "false"}});

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"},
                                         {"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  expectPerTryTimerCreate();
  expectResponseTimerCreate();
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginTimeout, _));
  per_try_timeout_->invokeCallback();
}

// An HTTP upstream's response headers are reported when they don't end the stream, and the end of
// the response is reported again, for any status.
TEST_F(RouterTest, UpstreamResponseEndStreamReportsRequestComplete) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // Headers without end_stream report once, since the host has started answering.
  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector,
              putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _));
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "500"}});
  response_decoder->decodeHeaders(std::move(response_headers), false);
  testing::Mock::VerifyAndClearExpectations(&outlier_detector);

  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector,
              putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _));
  Buffer::OwnedImpl body("body");
  response_decoder->decodeData(body, true);
}

// Sends a request with no body and returns the decoder the response arrives on, with every outlier
// report allowed except the ones the test pins afterwards.
class RouterRequestCompleteReportTest : public RouterTest {
public:
  void startRequest() {
    expectNewStreamWithImmediateEncoder(encoder_, &response_decoder_, Http::Protocol::Http10);
    expectResponseTimerCreate();
    HttpTestUtility::addDefaultHeaders(headers_);
    router_->decodeHeaders(headers_, true);
    EXPECT_CALL(outlierDetector(), putResult(_, _)).Times(testing::AnyNumber());
  }

  Upstream::Outlier::MockDetectorHostMonitor& outlierDetector() {
    return cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  }

  // The router keeps a reference to the request headers.
  Http::TestRequestHeaderMapImpl headers_;
  NiceMock<Http::MockRequestEncoder> encoder_;
  Http::ResponseDecoder* response_decoder_{};
};

TEST_F(RouterRequestCompleteReportTest, ResponseEndingOnHeadersReportsCompleteOnce) {
  startRequest();
  EXPECT_CALL(outlierDetector(),
              putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _));
  response_decoder_->decodeHeaders(
      Http::ResponseHeaderMapPtr(new Http::TestResponseHeaderMapImpl{{":status", "200"}}), true);
}

TEST_F(RouterRequestCompleteReportTest, ResponseEndingOnTrailersReportsHeadersAndComplete) {
  startRequest();
  // The headers report once, and the trailers end the response with one more report.
  EXPECT_CALL(outlierDetector(),
              putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _));
  response_decoder_->decodeHeaders(
      Http::ResponseHeaderMapPtr(new Http::TestResponseHeaderMapImpl{{":status", "200"}}), false);
  testing::Mock::VerifyAndClearExpectations(&outlierDetector());
  EXPECT_CALL(outlierDetector(), putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlierDetector(),
              putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _));
  response_decoder_->decodeTrailers(
      Http::ResponseTrailerMapPtr(new Http::TestResponseTrailerMapImpl{{"some", "trailer"}}));
}

// A streaming response the client cancels never reaches end_stream, so the headers are what clear
// the request level count.
TEST_F(RouterRequestCompleteReportTest, ResponseHeadersReportCompleteWhenStreamIsCancelled) {
  startRequest();
  EXPECT_CALL(outlierDetector(),
              putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _));
  response_decoder_->decodeHeaders(
      Http::ResponseHeaderMapPtr(new Http::TestResponseHeaderMapImpl{{":status", "200"}}), false);
  testing::Mock::VerifyAndClearExpectations(&outlierDetector());
  EXPECT_CALL(outlierDetector(), putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlierDetector(),
              putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _))
      .Times(0);
  router_->onDestroy();
}

TEST_F(RouterRequestCompleteReportTest, NoCompleteReportWithGuardOff) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.outlier_split_local_origin_request_failures", "false"}});
  startRequest();
  EXPECT_CALL(outlierDetector(),
              putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _))
      .Times(0);
  response_decoder_->decodeHeaders(
      Http::ResponseHeaderMapPtr(new Http::TestResponseHeaderMapImpl{{":status", "200"}}), true);
}

// The headers report has its own guard check, so cover a response that continues past its headers.
TEST_F(RouterRequestCompleteReportTest, NoCompleteReportOnHeadersWithBodyWithGuardOff) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.outlier_split_local_origin_request_failures", "false"}});
  startRequest();
  EXPECT_CALL(outlierDetector(),
              putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _))
      .Times(0);
  response_decoder_->decodeHeaders(
      Http::ResponseHeaderMapPtr(new Http::TestResponseHeaderMapImpl{{":status", "200"}}), false);
  // The response is still streaming, so end the upstream request before the router goes away.
  router_->onDestroy();
}

TEST_F(RouterRequestCompleteReportTest, NoCompleteReportOnUpstreamReset) {
  startRequest();
  EXPECT_CALL(outlierDetector(),
              putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _))
      .Times(0);
  encoder_.stream_.resetStream(Http::StreamResetReason::RemoteReset);
}

// After response headers the per try idle timer can fire because downstream backpressure paused
// upstream reads. That is reported as LocalOriginTimeout, which the next connection clears in split
// mode, and never as a request level failure.
class RouterIdleTimeoutAfterHeadersTest : public RouterTest {
public:
  void run(bool hedge) {
    callbacks_.route_->route_entry_.retry_policy_->per_try_idle_timeout_ =
        std::chrono::milliseconds(3000);
    if (hedge) {
      enableHedgeOnPerTryTimeout();
    }

    NiceMock<Http::MockRequestEncoder> encoder;
    Http::ResponseDecoder* response_decoder = nullptr;
    expectPerTryIdleTimerCreate(std::chrono::milliseconds(3000));
    expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

    Http::TestRequestHeaderMapImpl headers;
    HttpTestUtility::addDefaultHeaders(headers);
    router_->decodeHeaders(headers, false);
    expectResponseTimerCreate();
    Buffer::OwnedImpl data;
    router_->decodeData(data, true);

    EXPECT_CALL(*per_try_idle_timeout_, enableTimer(std::chrono::milliseconds(3000), _))
        .Times(testing::AnyNumber());
    response_decoder->decodeHeaders(
        Http::ResponseHeaderMapPtr(new Http::TestResponseHeaderMapImpl{{":status", "200"}}), false);

    auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
    EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
    EXPECT_CALL(outlier_detector,
                putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _))
        .Times(0);
    EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginTimeout, _));
    EXPECT_CALL(*per_try_idle_timeout_, disableTimer()).Times(testing::AnyNumber());
    per_try_idle_timeout_->invokeCallback();
    router_->onDestroy();
  }
};

TEST_F(RouterIdleTimeoutAfterHeadersTest, ReportsLocalOriginTimeout) { run(false); }

TEST_F(RouterIdleTimeoutAfterHeadersTest, HedgedReportsLocalOriginTimeout) { run(true); }

// An upstream HTTP filter that holds the request headers, like ext_proc waiting on its server.
class HoldHeadersFilter : public Http::StreamDecoderFilter {
public:
  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap&, bool) override {
    return Http::FilterHeadersStatus::StopIteration;
  }
  Http::FilterDataStatus decodeData(Buffer::Instance&, bool) override {
    return Http::FilterDataStatus::StopIterationAndBuffer;
  }
  Http::FilterTrailersStatus decodeTrailers(Http::RequestTrailerMap&) override {
    return Http::FilterTrailersStatus::StopIteration;
  }
  void setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks&) override {}
  void onDestroy() override {}
};

// If an upstream filter still holds the request headers when the response timeout fires, the host
// never saw the request, so the timeout is not a request level failure.
TEST_F(RouterTest, TimeoutBeforeFirstRequestByteReportsLocalOriginTimeout) {
  auto hold_filter = std::make_shared<HoldHeadersFilter>();
  EXPECT_CALL(*cm_.thread_local_cluster_.cluster_.info_, createFilterChain(_))
      .WillOnce([&](Http::FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.addStreamDecoderFilter(hold_filter);
        // Fall through to the router-specified chain, which provides the codec filter.
        return false;
      });
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _))
      .Times(0);
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginTimeout, _));
  response_timeout_->invokeCallback();
}

// An upstream HTTP filter that lets the headers through and holds the request body, like ext_proc
// in buffered body mode.
class HoldRequestBodyFilter : public Http::StreamDecoderFilter {
public:
  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap&, bool) override {
    return Http::FilterHeadersStatus::Continue;
  }
  Http::FilterDataStatus decodeData(Buffer::Instance&, bool) override {
    return Http::FilterDataStatus::StopIterationAndBuffer;
  }
  Http::FilterTrailersStatus decodeTrailers(Http::RequestTrailerMap&) override {
    return Http::FilterTrailersStatus::StopIteration;
  }
  void setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks&) override {}
  void onDestroy() override {}
};

// If an upstream filter still holds the request body when the response timeout fires, the host is
// still waiting for the last request byte, so the timeout is not a request level failure.
TEST_F(RouterTest, TimeoutWhileFilterHoldsRequestBodyReportsLocalOriginTimeout) {
  auto hold_filter = std::make_shared<HoldRequestBodyFilter>();
  EXPECT_CALL(*cm_.thread_local_cluster_.cluster_.info_, createFilterChain(_))
      .WillOnce([&](Http::FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.addStreamDecoderFilter(hold_filter);
        // Fall through to the router-specified chain, which provides the codec filter.
        return false;
      });
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  Buffer::OwnedImpl data("body");
  router_->decodeData(data, true);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _))
      .Times(0);
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginTimeout, _));
  response_timeout_->invokeCallback();
}

// An upgrade request without a body sends only its headers and waits for the 101, so a host that
// never answers it is charged at request level even though the last request byte was never sent.
TEST_F(RouterTest, BodylessUpgradeTimeoutBeforeSwitchingProtocolsReportsRequestTimeout) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{
      {"x-envoy-internal", "true"}, {"connection", "upgrade"}, {"upgrade", "websocket"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginTimeout, _))
      .Times(0);
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _));
  response_timeout_->invokeCallback();
}

// If the upgrade request declares a body, the router holds it until the 101, so a host that
// ignores the upgrade and waits for the body is not charged at request level.
TEST_F(RouterTest, UpgradeWithBodyTimeoutBeforeSwitchingProtocolsReportsLocalOriginTimeout) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"},
                                         {":method", "POST"},
                                         {"connection", "upgrade"},
                                         {"upgrade", "websocket"},
                                         {"content-length", "4"}};
  HttpTestUtility::addDefaultHeaders(headers, false);
  router_->decodeHeaders(headers, false);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _))
      .Times(0);
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginTimeout, _));
  response_timeout_->invokeCallback();
}

// If an upstream filter holds the headers of an upgrade that has no body, the host never saw the
// request, so the timeout is a connection level failure even though the upgrade is otherwise exempt
// from the last request byte check.
TEST_F(RouterTest, BodylessUpgradeHeldByUpstreamFilterReportsLocalOriginTimeout) {
  auto hold_filter = std::make_shared<HoldHeadersFilter>();
  EXPECT_CALL(*cm_.thread_local_cluster_.cluster_.info_, createFilterChain(_))
      .WillOnce([&](Http::FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.addStreamDecoderFilter(hold_filter);
        // Fall through to the router-specified chain, which provides the codec filter.
        return false;
      });
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{
      {"x-envoy-internal", "true"}, {"connection", "upgrade"}, {"upgrade", "websocket"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _))
      .Times(0);
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginTimeout, _));
  response_timeout_->invokeCallback();
}

// An upgrade that declares ``transfer-encoding`` has a body, so like one with a content-length it
// is not exempt from the last request byte check.
TEST_F(RouterTest, UpgradeWithTransferEncodingTimeoutReportsLocalOriginTimeout) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"},
                                         {":method", "POST"},
                                         {"connection", "upgrade"},
                                         {"upgrade", "websocket"},
                                         {"transfer-encoding", "chunked"}};
  HttpTestUtility::addDefaultHeaders(headers, false);
  router_->decodeHeaders(headers, false);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _))
      .Times(0);
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginTimeout, _));
  response_timeout_->invokeCallback();
}

// A CONNECT request without a body sends only its headers and waits for the answer, so a host that
// never answers it is charged at request level.
TEST_F(RouterTest, BodylessConnectTimeoutBeforeAcceptReportsRequestTimeout) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setMethod("CONNECT");
  headers.removePath();
  router_->decodeHeaders(headers, false);
  // The response timer for a CONNECT is only armed once the downstream request ends.
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginTimeout, _))
      .Times(0);
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _));
  response_timeout_->invokeCallback();
}

// An upgrade with ``content-length: 0`` declares no body, so it is exempt like a request with no
// body.
TEST_F(RouterTest, UpgradeWithZeroContentLengthTimeoutReportsRequestTimeout) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"},
                                         {"connection", "upgrade"},
                                         {"upgrade", "websocket"},
                                         {"content-length", "0"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginTimeout, _))
      .Times(0);
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _));
  response_timeout_->invokeCallback();
}

// Accepting an upgrade with a 101 clears the request level failure count, since an upgraded stream
// never ends with a normal completed response.
TEST_F(RouterTest, AcceptedUpgradeReportsRequestComplete) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{
      {"x-envoy-internal", "true"}, {"connection", "upgrade"}, {"upgrade", "websocket"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector,
              putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _));
  response_decoder->decodeHeaders(
      Http::ResponseHeaderMapPtr(new Http::TestResponseHeaderMapImpl{{":status", "101"}}), false);
  router_->onDestroy();
}

// A CONNECT answered with a 2xx is accepted and clears the request level failure count.
TEST_F(RouterTest, AcceptedConnectReportsRequestComplete) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setMethod("CONNECT");
  headers.removePath();
  router_->decodeHeaders(headers, false);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector,
              putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _));
  response_decoder->decodeHeaders(
      Http::ResponseHeaderMapPtr(new Http::TestResponseHeaderMapImpl{{":status", "200"}}), false);
  router_->onDestroy();
}

// Over HTTP/2 an upgrade is accepted with a 2xx, which clears the request level count.
TEST_F(RouterTest, AcceptedUpgradeOverHttp2ReportsRequestComplete) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http2);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{
      {"x-envoy-internal", "true"}, {"connection", "upgrade"}, {"upgrade", "websocket"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector,
              putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _));
  response_decoder->decodeHeaders(
      Http::ResponseHeaderMapPtr(new Http::TestResponseHeaderMapImpl{{":status", "200"}}), false);
  router_->onDestroy();
}

// A websocket 200 over HTTP/1.1 is a failed handshake. The upstream codec filter turns it into a
// local reply, so the router never sees the response headers and reports no request complete.
TEST_F(RouterTest, WebsocketAnswered200OverHttp11IsLocalReplyAndReportsNoRequestComplete) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http11);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{
      {"x-envoy-internal", "true"}, {"connection", "upgrade"}, {"upgrade", "websocket"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _))
      .Times(0);
  response_decoder->decodeHeaders(
      Http::ResponseHeaderMapPtr(new Http::TestResponseHeaderMapImpl{{":status", "200"}}), false);
  router_->onDestroy();
}

// A generic (non-websocket) upgrade answered with a 200 over HTTP/1.1 does reach the router, and
// the host did answer, so it clears the count.
TEST_F(RouterTest, GenericUpgradeAnswered200OverHttp11ReportsRequestComplete) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http11);

  Http::TestRequestHeaderMapImpl headers{
      {"x-envoy-internal", "true"}, {"connection", "upgrade"}, {"upgrade", "foo"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector,
              putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _));
  response_decoder->decodeHeaders(
      Http::ResponseHeaderMapPtr(new Http::TestResponseHeaderMapImpl{{":status", "200"}}), false);
  router_->onDestroy();
}

// A pool that reports no protocol is a raw TCP upstream. When it terminates a CONNECT, the 200 is
// Envoy's own and the host never answered, so the accept must not clear the failure counts.
TEST_F(RouterTest, ConnectWithoutUpstreamProtocolDoesNotReportRequestComplete) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        callbacks.onPoolReady(encoder, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, std::nullopt);
        return nullptr;
      });

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setMethod("CONNECT");
  headers.removePath();
  router_->decodeHeaders(headers, false);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _))
      .Times(0);
  response_decoder->decodeHeaders(
      Http::ResponseHeaderMapPtr(new Http::TestResponseHeaderMapImpl{{":status", "200"}}), false);
  router_->onDestroy();
}

// A CONNECT rejected with a non-2xx status is not an accepted tunnel, but the host did answer with
// response headers, so it still clears the request level count.
TEST_F(RouterTest, RejectedConnectReportsRequestComplete) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setMethod("CONNECT");
  headers.removePath();
  router_->decodeHeaders(headers, false);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector,
              putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _));
  response_decoder->decodeHeaders(
      Http::ResponseHeaderMapPtr(new Http::TestResponseHeaderMapImpl{{":status", "403"}}), false);
  router_->onDestroy();
}

// An upstream HTTP filter that holds the response headers, like ext_proc waiting on its server.
class HoldResponseHeadersFilter : public Http::StreamEncoderFilter {
public:
  Http::Filter1xxHeadersStatus encode1xxHeaders(Http::ResponseHeaderMap&) override {
    return Http::Filter1xxHeadersStatus::Continue;
  }
  Http::FilterHeadersStatus encodeHeaders(Http::ResponseHeaderMap&, bool) override {
    return Http::FilterHeadersStatus::StopIteration;
  }
  Http::FilterDataStatus encodeData(Buffer::Instance&, bool) override {
    return Http::FilterDataStatus::StopIterationAndBuffer;
  }
  Http::FilterTrailersStatus encodeTrailers(Http::ResponseTrailerMap&) override {
    return Http::FilterTrailersStatus::StopIteration;
  }
  Http::FilterMetadataStatus encodeMetadata(Http::MetadataMap&) override {
    return Http::FilterMetadataStatus::Continue;
  }
  void setEncoderFilterCallbacks(Http::StreamEncoderFilterCallbacks&) override {}
  void onDestroy() override {}
};

// If an upstream filter still holds the response headers when the response timeout fires, the host
// already answered, so the timeout stays a connection level failure.
TEST_F(RouterTest, TimeoutWhileFilterHoldsResponseHeadersReportsLocalOriginTimeout) {
  auto hold_filter = std::make_shared<HoldResponseHeadersFilter>();
  EXPECT_CALL(*cm_.thread_local_cluster_.cluster_.info_, createFilterChain(_))
      .WillOnce([&](Http::FilterChainFactoryCallbacks& callbacks) -> bool {
        callbacks.addStreamEncoderFilter(hold_filter);
        // Fall through to the router-specified chain, which provides the codec filter.
        return false;
      });
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  response_decoder->decodeHeaders(
      Http::ResponseHeaderMapPtr(new Http::TestResponseHeaderMapImpl{{":status", "200"}}), false);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _))
      .Times(0);
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginTimeout, _));
  response_timeout_->invokeCallback();
}

// A retried response that ends the stream is not a completed response, so it must not clear the
// request level failure count.
TEST_F(RouterTest, RetriedResponseDoesNotReportRequestComplete) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _))
      .Times(0);
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
  router_->onDestroy();
}

// Same, but the retried response continues past its headers. The headers report must come after the
// retry checks, so a retried response reports no request complete either way.
TEST_F(RouterTest, RetriedResponseWithBodyDoesNotReportRequestComplete) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  auto& outlier_detector = cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_;
  EXPECT_CALL(outlier_detector, putResult(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(outlier_detector, putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _))
      .Times(0);
  router_->retry_state_->expectHeadersRetry();
  EXPECT_CALL(encoder1.stream_, resetStream(Http::StreamResetReason::LocalReset));
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  response_decoder->decodeHeaders(std::move(response_headers), false);
  router_->onDestroy();
}

TEST_F(RouterTest, SoftPerTryTimeoutReportsLocalOriginTimeoutWithGuardOff) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.outlier_split_local_origin_request_failures", "false"}});
  enableHedgeOnPerTryTimeout();

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginTimeout, _));
  router_->retry_state_->expectHedgedPerTryTimeoutRetry();
  per_try_timeout_->invokeCallback();
  router_->onDestroy();
}

TEST_F(RouterTest, UpstreamTimeout) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout));
  EXPECT_CALL(encoder.stream_, resetStream(Http::StreamResetReason::LocalReset));
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "504"}, {"content-length", "24"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  EXPECT_CALL(*router_->retry_state_, shouldRetryReset(_, _, _, _)).Times(0);
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _));
  response_timeout_->invokeCallback();

  EXPECT_EQ(1U,
            cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_timeout")
                .value());
  EXPECT_EQ(
      1U, callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_timeout_.value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.conn_pool_.host_->stats().rq_timeout_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

// Verify that a gRPC request hitting the global response timeout gets
// DEADLINE_EXCEEDED (grpc-status 4) instead of UNAVAILABLE.
TEST_F(RouterTest, GrpcUpstreamTimeout) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_timeout_returns_deadline_exceeded", "true"}});

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                         {"grpc-timeout", "20S"}};
  HttpTestUtility::addDefaultHeaders(headers);
  callbacks_.is_grpc_request_ = true;
  router_->decodeHeaders(headers, false);
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout));
  EXPECT_CALL(encoder.stream_, resetStream(Http::StreamResetReason::LocalReset));
  Http::TestResponseHeaderMapImpl response_headers{{":status", "200"},
                                                   {"content-type", "application/grpc"},
                                                   {"grpc-status", "4"},
                                                   {"grpc-message", "upstream request timeout"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  EXPECT_CALL(*router_->retry_state_, shouldRetryReset(_, _, _, _)).Times(0);
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _));
  response_timeout_->invokeCallback();

  EXPECT_EQ(1U,
            cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_timeout")
                .value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.conn_pool_.host_->stats().rq_timeout_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

// Verify that a gRPC request hitting the per-try timeout gets
// DEADLINE_EXCEEDED (grpc-status 4) instead of UNAVAILABLE.
TEST_F(RouterTest, GrpcUpstreamPerTryTimeout) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_timeout_returns_deadline_exceeded", "true"}});

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                         {"grpc-timeout", "20S"},
                                         {"x-envoy-internal", "true"},
                                         {"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  callbacks_.is_grpc_request_ = true;
  router_->decodeHeaders(headers, false);

  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Buffer::OwnedImpl data;
  router_->decodeData(data, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout));
  EXPECT_CALL(encoder.stream_, resetStream(Http::StreamResetReason::LocalReset));
  Http::TestResponseHeaderMapImpl response_headers{{":status", "200"},
                                                   {"content-type", "application/grpc"},
                                                   {"grpc-status", "4"},
                                                   {"grpc-message", "upstream request timeout"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout,
                        std::optional<uint64_t>(504)));
  per_try_timeout_->invokeCallback();

  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_rq_per_try_timeout")
                    .value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.conn_pool_.host_->stats().rq_timeout_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

// Verify the timeout budget histograms are filled out correctly when using a
// global and per-try timeout in a successful request.
TEST_F(RouterTest, TimeoutBudgetHistogramStat) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-timeout-ms", "400"},
                                         {"x-envoy-upstream-rq-per-try-timeout-ms", "200"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Global timeout budget used.
  EXPECT_CALL(
      cm_.thread_local_cluster_.cluster_.info_->timeout_budget_stats_store_,
      deliverHistogramToSinks(
          Property(&Stats::Metric::name, "upstream_rq_timeout_budget_percent_used"), 20ull));
  // Per-try budget used.
  EXPECT_CALL(cm_.thread_local_cluster_.cluster_.info_->timeout_budget_stats_store_,
              deliverHistogramToSinks(
                  Property(&Stats::Metric::name, "upstream_rq_timeout_budget_per_try_percent_used"),
                  40ull));

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), false);
  test_time_.advanceTimeWait(std::chrono::milliseconds(80));
  response_decoder->decodeData(data, true);
}

// Verify the timeout budget histograms are filled out correctly when using a
// global and per-try timeout in a failed request.
TEST_F(RouterTest, TimeoutBudgetHistogramStatFailure) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-timeout-ms", "400"},
                                         {"x-envoy-upstream-rq-per-try-timeout-ms", "200"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Global timeout budget used.
  EXPECT_CALL(
      cm_.thread_local_cluster_.cluster_.info_->timeout_budget_stats_store_,
      deliverHistogramToSinks(
          Property(&Stats::Metric::name, "upstream_rq_timeout_budget_percent_used"), 20ull));
  // Per-try budget used.
  EXPECT_CALL(cm_.thread_local_cluster_.cluster_.info_->timeout_budget_stats_store_,
              deliverHistogramToSinks(
                  Property(&Stats::Metric::name, "upstream_rq_timeout_budget_per_try_percent_used"),
                  40ull));

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "500"}});
  response_decoder->decodeHeaders(std::move(response_headers), false);
  test_time_.advanceTimeWait(std::chrono::milliseconds(80));
  response_decoder->decodeData(data, true);
}

// Verify the timeout budget histograms are filled out correctly when only using a global timeout.
TEST_F(RouterTest, TimeoutBudgetHistogramStatOnlyGlobal) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  expectPerTryTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-timeout-ms", "200"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Global timeout budget used.
  EXPECT_CALL(
      cm_.thread_local_cluster_.cluster_.info_->timeout_budget_stats_store_,
      deliverHistogramToSinks(
          Property(&Stats::Metric::name, "upstream_rq_timeout_budget_percent_used"), 40ull));
  // Per-try budget used is zero out of an infinite timeout.
  EXPECT_CALL(
      cm_.thread_local_cluster_.cluster_.info_->timeout_budget_stats_store_,
      deliverHistogramToSinks(
          Property(&Stats::Metric::name, "upstream_rq_timeout_budget_per_try_percent_used"), 0ull));

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), false);
  test_time_.advanceTimeWait(std::chrono::milliseconds(80));
  response_decoder->decodeData(data, true);
}

// Verify the timeout budget histograms are filled out correctly across retries.
TEST_F(RouterTest, TimeoutBudgetHistogramStatDuringRetries) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder1 = nullptr;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder1, Http::Protocol::Http10);
  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"},
                                         {"x-envoy-upstream-rq-timeout-ms", "400"},
                                         {"x-envoy-upstream-rq-per-try-timeout-ms", "100"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Per-try budget used on the first request.
  EXPECT_CALL(cm_.thread_local_cluster_.cluster_.info_->timeout_budget_stats_store_,
              deliverHistogramToSinks(
                  Property(&Stats::Metric::name, "upstream_rq_timeout_budget_per_try_percent_used"),
                  100ull));
  // Global timeout histogram does not fire on the first request.
  EXPECT_CALL(cm_.thread_local_cluster_.cluster_.info_->timeout_budget_stats_store_,
              deliverHistogramToSinks(
                  Property(&Stats::Metric::name, "upstream_rq_timeout_budget_percent_used"), _))
      .Times(0);

  // Per-try timeout.
  test_time_.advanceTimeWait(std::chrono::milliseconds(100));
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "504"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(504)));
  response_decoder1->decodeHeaders(std::move(response_headers1), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // We expect the 5xx response to kick off a new request.
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  NiceMock<Http::MockRequestEncoder> encoder2;
  Http::ResponseDecoder* response_decoder2 = nullptr;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder2, Http::Protocol::Http10);

  expectPerTryTimerCreate();
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Per-try budget exhausted on the second try.
  EXPECT_CALL(cm_.thread_local_cluster_.cluster_.info_->timeout_budget_stats_store_,
              deliverHistogramToSinks(
                  Property(&Stats::Metric::name, "upstream_rq_timeout_budget_per_try_percent_used"),
                  100ull));
  // Global timeout percentage used across both tries.
  EXPECT_CALL(
      cm_.thread_local_cluster_.cluster_.info_->timeout_budget_stats_store_,
      deliverHistogramToSinks(
          Property(&Stats::Metric::name, "upstream_rq_timeout_budget_percent_used"), 50ull));

  // Trigger second request failure.
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout));
  EXPECT_CALL(encoder2.stream_, resetStream(Http::StreamResetReason::LocalReset));
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "504"}, {"content-length", "24"}, {"content-type", "text/plain"}};
  test_time_.advanceTimeWait(std::chrono::milliseconds(100));
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  EXPECT_CALL(*router_->retry_state_, shouldRetryReset(_, _, _, _));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _));
  per_try_timeout_->invokeCallback();

  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_rq_per_try_timeout")
                    .value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.conn_pool_.host_->stats().rq_timeout_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 2));
}

// Verify the timeout budget histograms are filled out correctly when the global timeout occurs
// during a retry.
TEST_F(RouterTest, TimeoutBudgetHistogramStatDuringGlobalTimeout) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder1 = nullptr;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder1, Http::Protocol::Http10);
  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"},
                                         {"x-envoy-upstream-rq-timeout-ms", "400"},
                                         {"x-envoy-upstream-rq-per-try-timeout-ms", "320"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Per-try budget used on the first request.
  EXPECT_CALL(cm_.thread_local_cluster_.cluster_.info_->timeout_budget_stats_store_,
              deliverHistogramToSinks(
                  Property(&Stats::Metric::name, "upstream_rq_timeout_budget_per_try_percent_used"),
                  50ull));
  // Global timeout histogram does not fire on the first request.
  EXPECT_CALL(cm_.thread_local_cluster_.cluster_.info_->timeout_budget_stats_store_,
              deliverHistogramToSinks(
                  Property(&Stats::Metric::name, "upstream_rq_timeout_budget_percent_used"), _))
      .Times(0);

  // 5xx response.
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  test_time_.advanceTimeWait(std::chrono::milliseconds(160));
  response_decoder1->decodeHeaders(std::move(response_headers1), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // We expect the 5xx response to kick off a new request.
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  NiceMock<Http::MockRequestEncoder> encoder2;
  Http::ResponseDecoder* response_decoder2 = nullptr;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder2, Http::Protocol::Http10);
  expectPerTryTimerCreate();
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Global timeout was hit, fires 100.
  EXPECT_CALL(
      cm_.thread_local_cluster_.cluster_.info_->timeout_budget_stats_store_,
      deliverHistogramToSinks(
          Property(&Stats::Metric::name, "upstream_rq_timeout_budget_percent_used"), 100ull));
  // Per-try budget used on the second request won't fire because the global timeout was hit.
  EXPECT_CALL(
      cm_.thread_local_cluster_.cluster_.info_->timeout_budget_stats_store_,
      deliverHistogramToSinks(
          Property(&Stats::Metric::name, "upstream_rq_timeout_budget_per_try_percent_used"), _))
      .Times(0);

  // Trigger global timeout.
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout));
  EXPECT_CALL(encoder2.stream_, resetStream(Http::StreamResetReason::LocalReset));
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "504"}, {"content-length", "24"}, {"content-type", "text/plain"}};
  test_time_.advanceTimeWait(std::chrono::milliseconds(240));
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  EXPECT_CALL(*router_->retry_state_, shouldRetryReset(_, _, _, _)).Times(0);
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _));
  response_timeout_->invokeCallback();

  EXPECT_EQ(1U,
            cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_timeout")
                .value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.conn_pool_.host_->stats().rq_timeout_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 2));
}

// Validate gRPC OK response stats are sane when response is trailers only.
TEST_F(RouterTest, GrpcOkTrailersOnly) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                         {"grpc-timeout", "20S"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}, {"grpc-status", "0"}});
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
}

// Validate gRPC AlreadyExists response stats are sane when response is trailers only.
TEST_F(RouterTest, GrpcAlreadyExistsTrailersOnly) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                         {"grpc-timeout", "20S"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}, {"grpc-status", "6"}});
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(409)));
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
}

// Validate gRPC Unavailable response stats are sane when response is trailers only.
TEST_F(RouterTest, GrpcOutlierDetectionUnavailableStatusCode) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                         {"grpc-timeout", "20S"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}, {"grpc-status", "14"}});
  // Outlier detector will use the gRPC response status code.
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

// Validate gRPC Internal response stats are sane when response is trailers only.
TEST_F(RouterTest, GrpcInternalTrailersOnly) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                         {"grpc-timeout", "20S"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}, {"grpc-status", "13"}});
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(500)));
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

// Validate gRPC response stats are sane when response is ended in a DATA
// frame.
TEST_F(RouterTest, GrpcDataEndStream) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                         {"grpc-timeout", "20S"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers), false);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  Buffer::OwnedImpl data;
  response_decoder->decodeData(data, true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

// Validate gRPC response stats are sane when response is reset after initial
// response HEADERS.
TEST_F(RouterTest, GrpcReset) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                         {"grpc-timeout", "20S"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  allowRequestCompleteReport();
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers), false);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectFailed, _));
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
  EXPECT_EQ(1UL, stats_store_.counter("test.rq_reset_after_downstream_response_started").value());
}

// Validate gRPC OK response stats are sane when response is not trailers only.
TEST_F(RouterTest, GrpcOk) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                         {"grpc-timeout", "20S"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(callbacks_.dispatcher_, pushTrackedObject(_));
  EXPECT_CALL(callbacks_.dispatcher_, popTrackedObject(_));
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers), false);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));

  EXPECT_CALL(callbacks_.dispatcher_, pushTrackedObject(_));
  EXPECT_CALL(callbacks_.dispatcher_, popTrackedObject(_));
  Http::ResponseTrailerMapPtr response_trailers(
      new Http::TestResponseTrailerMapImpl{{"grpc-status", "0"}});
  response_decoder->decodeTrailers(std::move(response_trailers));
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
}

// Validate gRPC Internal response stats are sane when response is not trailers only.
TEST_F(RouterTest, GrpcInternal) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                         {"grpc-timeout", "20S"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers), false);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  Http::ResponseTrailerMapPtr response_trailers(
      new Http::TestResponseTrailerMapImpl{{"grpc-status", "13"}});
  response_decoder->decodeTrailers(std::move(response_trailers));
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

TEST_F(RouterTest, UpstreamTimeoutWithAltResponse) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-timeout-alt-response", "204"},
                                         {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout));
  EXPECT_CALL(encoder.stream_, resetStream(Http::StreamResetReason::LocalReset));
  Http::TestResponseHeaderMapImpl response_headers{{":status", "204"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  EXPECT_CALL(*router_->retry_state_, shouldRetryReset(_, _, _, _)).Times(0);
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginTimeout, std::optional<uint64_t>(204)));
  response_timeout_->invokeCallback();

  EXPECT_EQ(1U,
            cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_timeout")
                .value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.conn_pool_.host_->stats().rq_timeout_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

// Verify the upstream per try idle timeout.
TEST_F(RouterTest, UpstreamPerTryIdleTimeout) {
  InSequence s;

  callbacks_.route_->route_entry_.retry_policy_->per_try_idle_timeout_ =
      std::chrono::milliseconds(3000);

  // This pattern helps ensure that we're actually invoking the callback.
  bool filter_state_verified = false;
  router_->config().upstream_logs_.push_back(
      std::make_shared<TestAccessLog>([&](const auto& stream_info) {
        filter_state_verified =
            stream_info.hasResponseFlag(StreamInfo::CoreResponseFlag::StreamIdleTimeout);
      }));

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  Http::ConnectionPool::Callbacks* pool_callbacks;

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        pool_callbacks = &callbacks;
        return nullptr;
      });

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  response_timeout_ = new Event::MockTimer(&callbacks_.dispatcher_);
  EXPECT_CALL(*response_timeout_, enableTimer(_, _));

  Buffer::OwnedImpl data;
  router_->decodeData(data, true);

  per_try_idle_timeout_ = new Event::MockTimer(&callbacks_.dispatcher_);
  EXPECT_CALL(*per_try_idle_timeout_, enableTimer(std::chrono::milliseconds(3000), _));
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  // The per try timeout timer should not be started yet.
  pool_callbacks->onPoolReady(encoder, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(encoder.stream_, resetStream(Http::StreamResetReason::LocalReset));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _));
  EXPECT_CALL(*per_try_idle_timeout_, disableTimer());
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout));
  EXPECT_CALL(*response_timeout_, disableTimer());
  EXPECT_CALL(callbacks_.stream_info_, setResponseCodeDetails("upstream_per_try_idle_timeout"));
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "504"}, {"content-length", "24"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  per_try_idle_timeout_->invokeCallback();

  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_rq_per_try_idle_timeout")
                    .value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.conn_pool_.host_->stats().rq_timeout_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
  EXPECT_TRUE(filter_state_verified);
}

// Verify the upstream per try idle timeout gets reset in the success case.
TEST_F(RouterTest, UpstreamPerTryIdleTimeoutSuccess) {
  InSequence s;

  callbacks_.route_->route_entry_.retry_policy_->per_try_idle_timeout_ =
      std::chrono::milliseconds(3000);

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  Http::ConnectionPool::Callbacks* pool_callbacks;

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        pool_callbacks = &callbacks;
        return nullptr;
      });

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  response_timeout_ = new Event::MockTimer(&callbacks_.dispatcher_);
  EXPECT_CALL(*response_timeout_, enableTimer(_, _));

  Buffer::OwnedImpl data;
  router_->decodeData(data, true);

  per_try_idle_timeout_ = new Event::MockTimer(&callbacks_.dispatcher_);
  EXPECT_CALL(*per_try_idle_timeout_, enableTimer(std::chrono::milliseconds(3000), _));
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  // The per try timeout timer should not be started yet.
  pool_callbacks->onPoolReady(encoder, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(*per_try_idle_timeout_, enableTimer(std::chrono::milliseconds(3000), _));
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), false);

  EXPECT_CALL(*per_try_idle_timeout_, enableTimer(std::chrono::milliseconds(3000), _));
  response_decoder->decodeData(data, false);

  EXPECT_CALL(*per_try_idle_timeout_, enableTimer(std::chrono::milliseconds(3000), _));
  EXPECT_CALL(*per_try_idle_timeout_, disableTimer());
  EXPECT_CALL(*response_timeout_, disableTimer());
  response_decoder->decodeData(data, true);
}

// Verifies that the per try timeout is initialized once the downstream request has been read.
TEST_F(RouterTest, UpstreamPerTryTimeout) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"},
                                         {"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  // We verify that both timeouts are started after decodeData(_, true) is called. This
  // verifies that we are not starting the initial per try timeout on the first onPoolReady.
  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Buffer::OwnedImpl data;
  router_->decodeData(data, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout));
  EXPECT_CALL(encoder.stream_, resetStream(Http::StreamResetReason::LocalReset));
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "504"}, {"content-length", "24"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout,
                        std::optional<uint64_t>(504)));
  per_try_timeout_->invokeCallback();

  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_rq_per_try_timeout")
                    .value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.conn_pool_.host_->stats().rq_timeout_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

// Verifies that the per try timeout starts when onPoolReady is called when it occurs
// after the downstream request has been read.
TEST_F(RouterTest, UpstreamPerTryTimeoutDelayedPoolReady) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  Http::ConnectionPool::Callbacks* pool_callbacks;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        pool_callbacks = &callbacks;
        return nullptr;
      });

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"},
                                         {"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  // Global timeout starts when decodeData(_, true) is called.
  expectResponseTimerCreate();
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);

  // Per try timeout starts when onPoolReady is called.
  expectPerTryTimerCreate();
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  pool_callbacks->onPoolReady(encoder, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout));
  EXPECT_CALL(encoder.stream_, resetStream(Http::StreamResetReason::LocalReset));
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "504"}, {"content-length", "24"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _));
  per_try_timeout_->invokeCallback();

  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_rq_per_try_timeout")
                    .value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.conn_pool_.host_->stats().rq_timeout_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

// Ensures that the per try callback is not set until the stream becomes available.
TEST_F(RouterTest, UpstreamPerTryTimeoutExcludesNewStream) {
  InSequence s;
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  Http::ConnectionPool::Callbacks* pool_callbacks;

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        pool_callbacks = &callbacks;
        return nullptr;
      });

  response_timeout_ = new Event::MockTimer(&callbacks_.dispatcher_);
  EXPECT_CALL(*response_timeout_, enableTimer(_, _));

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"},
                                         {"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);

  per_try_timeout_ = new Event::MockTimer(&callbacks_.dispatcher_);
  EXPECT_CALL(*per_try_timeout_, enableTimer(_, _));
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  // The per try timeout timer should not be started yet.
  pool_callbacks->onPoolReady(encoder, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(encoder.stream_, resetStream(Http::StreamResetReason::LocalReset));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _));
  EXPECT_CALL(*per_try_timeout_, disableTimer());
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout));
  EXPECT_CALL(*response_timeout_, disableTimer());
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "504"}, {"content-length", "24"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  per_try_timeout_->invokeCallback();

  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_rq_per_try_timeout")
                    .value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.conn_pool_.host_->stats().rq_timeout_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

// Tests that a retry is sent after the first request hits the per try timeout, but then
// headers received in response to the first request are still used (and the 2nd request
// canceled). Also verify retry options predicates work.
TEST_F(RouterTest, HedgedPerTryTimeoutFirstRequestSucceeds) {
  auto retry_options_predicate = std::make_shared<MockRetryOptionsPredicate>();
  callbacks_.route_->route_entry_.retry_policy_->retry_options_predicates_.emplace_back(
      retry_options_predicate);

  enableHedgeOnPerTryTimeout();

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder1 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder1 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder1, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)))
      .Times(2);
  expectPerTryTimerCreate();
  expectResponseTimerCreate();
  EXPECT_EQ(0U, router_->upstreamRequests().size());

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout,
                        std::optional<uint64_t>(504)));
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  NiceMock<Http::MockRequestEncoder> encoder2;
  Http::ResponseDecoder* response_decoder2 = nullptr;
  router_->retry_state_->expectHedgedPerTryTimeoutRetry();
  EXPECT_CALL(*retry_options_predicate, updateOptions(_));
  per_try_timeout_->invokeCallback();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder2 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });

  expectPerTryTimerCreate();
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_EQ(2U, router_->upstreamRequests().size());

  // We should not have updated any stats yet because no requests have been
  // canceled
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));

  // Now write a 200 back. We expect the 2nd stream to be reset and stats to be
  // incremented properly.
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(*router_->retry_state_, wouldRetryFromHeaders(_, _, _))
      .WillOnce(Return(RetryState::RetryDecision::NoRetry));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  EXPECT_CALL(encoder2.stream_, resetStream(_));

  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce([&](Http::ResponseHeaderMap& headers, bool end_stream) -> void {
        EXPECT_EQ(headers.Status()->value(), "200");
        EXPECT_TRUE(end_stream);
      });
  ASSERT(response_decoder1);
  response_decoder1->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
  EXPECT_EQ(0U, router_->upstreamRequests().size());

  // TODO: Verify hedge stats here once they are implemented.
}

TEST_F(RouterTest, RetryUpstream5xxRefreshesClusterOnRetry) {
  callbacks_.route_->route_entry_.retry_policy_->refresh_cluster_on_retry_ = true;
  cm_.initializeThreadLocalClusters({"fake_cluster", "alt_cluster"});

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  allowRequestCompleteReport();
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  ASSERT(response_decoder);
  response_decoder->decodeHeaders(std::move(response_headers1), true);

  EXPECT_CALL(callbacks_.downstream_callbacks_, refreshRouteCluster()).WillOnce([this]() {
    callbacks_.route_->route_entry_.cluster_name_ = "alt_cluster";
    cm_.thread_local_cluster_.cluster_.info_->name_ = "alt_cluster";
  });
  EXPECT_CALL(cm_, getThreadLocalCluster(absl::string_view("alt_cluster")))
      .WillOnce(Return(&cm_.thread_local_cluster_));

  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);

  router_->retry_state_->callback_();

  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers2), true);
}

// Tests that an upstream request is reset even if it can't be retried as long as there is
// another in-flight request we're waiting on.
// Sequence:
// 1) first upstream request per try timeout
// 2) second upstream request sent
// 3) second upstream request gets 5xx, retries exhausted, assert it's reset
// 4) first upstream request gets 2xx
TEST_F(RouterTest, HedgedPerTryTimeoutResetsOnBadHeaders) {
  enableHedgeOnPerTryTimeout();

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder1 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder1 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder1, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)))
      .Times(2);
  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout,
                        std::optional<uint64_t>(504)));
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  NiceMock<Http::MockRequestEncoder> encoder2;
  Http::ResponseDecoder* response_decoder2 = nullptr;
  router_->retry_state_->expectHedgedPerTryTimeoutRetry();
  per_try_timeout_->invokeCallback();

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder2 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  expectPerTryTimerCreate();
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // We should not have updated any stats yet because no requests have been
  // canceled
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));

  // Now write a 5xx back on the 2nd request with no retries remaining. The 2nd request
  // should be reset immediately.
  Http::ResponseHeaderMapPtr bad_response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "500"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(500)));
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  EXPECT_CALL(encoder2.stream_, resetStream(_));
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::NoOverflow));
  // Not end_stream, otherwise we wouldn't need to reset.
  ASSERT(response_decoder2);
  response_decoder2->decodeHeaders(std::move(bad_response_headers), false);

  // Now write a 200 back. We expect the 2nd stream to be reset and stats to be
  // incremented properly.
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);

  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce([&](Http::ResponseHeaderMap& headers, bool end_stream) -> void {
        EXPECT_EQ(headers.Status()->value(), "200");
        EXPECT_TRUE(end_stream);
      });
  response_decoder1->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));

  // TODO: Verify hedge stats here once they are implemented.
}

TEST_F(RouterTest, HedgedRetryDoesNotRefreshClusterOnRetry) {
  callbacks_.route_->route_entry_.retry_policy_->refresh_cluster_on_retry_ = true;
  enableHedgeOnPerTryTimeout();

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder1 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder1 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder1, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)))
      .Times(2);
  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  router_->retry_state_->expectHedgedPerTryTimeoutRetry();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout,
                        std::optional<uint64_t>(504)));
  per_try_timeout_->invokeCallback();

  EXPECT_CALL(callbacks_.downstream_callbacks_, refreshRouteCluster()).Times(0);
  NiceMock<Http::MockRequestEncoder> encoder2;
  Http::ResponseDecoder* response_decoder2 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder2 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  expectPerTryTimerCreate();
  router_->retry_state_->callback_();
  ASSERT(response_decoder2);

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(*router_->retry_state_, wouldRetryFromHeaders(_, _, _))
      .WillOnce(Return(RetryState::RetryDecision::NoRetry));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  EXPECT_CALL(encoder2.stream_, resetStream(_));
  EXPECT_CALL(callbacks_, encodeHeaders_(_, true));
  ASSERT(response_decoder1);
  response_decoder1->decodeHeaders(std::move(response_headers), true);
}

// Three requests sent: 1) 5xx error, 2) per try timeout, 3) gets good response
// headers.
TEST_F(RouterTest, HedgedPerTryTimeoutThirdRequestSucceeds) {
  enableHedgeOnPerTryTimeout();

  // Verify cluster request/response sizes are accounted for all requests/responses.
  EXPECT_CALL(
      cm_.thread_local_cluster_.cluster_.info_->request_response_size_stats_store_,
      deliverHistogramToSinks(Property(&Stats::Metric::name, "upstream_rq_headers_size"), 73ull))
      .Times(3);
  EXPECT_CALL(
      cm_.thread_local_cluster_.cluster_.info_->request_response_size_stats_store_,
      deliverHistogramToSinks(Property(&Stats::Metric::name, "upstream_rq_headers_count"), 5ull))
      .Times(3);
  EXPECT_CALL(
      cm_.thread_local_cluster_.cluster_.info_->request_response_size_stats_store_,
      deliverHistogramToSinks(Property(&Stats::Metric::name, "upstream_rq_body_size"), 0ull))
      .Times(3);
  EXPECT_CALL(
      cm_.thread_local_cluster_.cluster_.info_->request_response_size_stats_store_,
      deliverHistogramToSinks(Property(&Stats::Metric::name, "upstream_rs_headers_size"), 10ull))
      .Times(2);
  EXPECT_CALL(
      cm_.thread_local_cluster_.cluster_.info_->request_response_size_stats_store_,
      deliverHistogramToSinks(Property(&Stats::Metric::name, "upstream_rs_headers_count"), 1ull))
      .Times(2);
  EXPECT_CALL(
      cm_.thread_local_cluster_.cluster_.info_->request_response_size_stats_store_,
      deliverHistogramToSinks(Property(&Stats::Metric::name, "upstream_rs_body_size"), 0ull))
      .Times(2);

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder1 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder1 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        upstream_stream_info_.downstream_connection_info_provider_->setConnectionID(111);
        callbacks.onPoolReady(encoder1, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  expectResponseTimerCreate();
  expectPerTryTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);

  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "500"}});
  // Local origin connect success happens for first and third try.
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)))
      .Times(2);
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(500)));
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  EXPECT_CALL(callbacks_, encodeHeaders_(_, _)).Times(0);
  router_->retry_state_->expectHeadersRetry();
  // NOLINTNEXTLINE: Silence null pointer access warning
  response_decoder1->decodeHeaders(std::move(response_headers1), true);

  NiceMock<Http::MockRequestEncoder> encoder2;
  Http::ResponseDecoder* response_decoder2 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder2 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        upstream_stream_info_.downstream_connection_info_provider_->setConnectionID(222);
        callbacks.onPoolReady(encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  expectPerTryTimerCreate();
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // Now trigger a per try timeout on the 2nd request, expect a 3rd
  router_->retry_state_->expectHedgedPerTryTimeoutRetry();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout,
                        std::optional<uint64_t>(504)));
  NiceMock<Http::MockRequestEncoder> encoder3;
  Http::ResponseDecoder* response_decoder3 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder3 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        upstream_stream_info_.downstream_connection_info_provider_->setConnectionID(333);
        callbacks.onPoolReady(encoder3, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });

  EXPECT_CALL(callbacks_, encodeHeaders_(_, _)).Times(0);
  per_try_timeout_->invokeCallback();
  expectPerTryTimerCreate();
  router_->retry_state_->callback_();
  EXPECT_EQ(3U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // Now write a 200 back. We expect the 2nd stream to be reset and stats to be
  // incremented properly.
  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  EXPECT_CALL(encoder2.stream_, resetStream(_));
  EXPECT_CALL(encoder3.stream_, resetStream(_)).Times(0);

  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce([&](Http::ResponseHeaderMap& headers, bool end_stream) -> void {
        EXPECT_EQ(headers.Status()->value(), "200");
        EXPECT_TRUE(end_stream);
      });
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  // NOLINTNEXTLINE: Silence null pointer access warning
  response_decoder3->decodeHeaders(std::move(response_headers2), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));

  EXPECT_EQ(333U, callbacks_.stream_info_.upstreamInfo()->upstreamConnectionId());

  // TODO: Verify hedge stats here once they are implemented.
}

// First request times out and is retried, and then a response is received.
// Make sure we don't attempt to retry because we already retried for timeout.
TEST_F(RouterTest, RetryOnlyOnceForSameUpstreamRequest) {
  enableHedgeOnPerTryTimeout();

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder1 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder1 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder1, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)))
      .Times(2);
  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout,
                        std::optional<uint64_t>(504)));
  router_->retry_state_->expectHedgedPerTryTimeoutRetry();
  per_try_timeout_->invokeCallback();

  NiceMock<Http::MockRequestEncoder> encoder2;
  Http::ResponseDecoder* response_decoder2 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder2 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });

  expectPerTryTimerCreate();
  router_->retry_state_->callback_();

  // Now send a 5xx back and make sure we don't ask whether we should retry it.
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "500"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(500)));
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _)).Times(0);
  EXPECT_CALL(*router_->retry_state_, wouldRetryFromHeaders(_, _, _))
      .WillOnce(Return(RetryState::RetryDecision::RetryWithBackoff));
  ASSERT(response_decoder1);
  response_decoder1->decodeHeaders(std::move(response_headers1), true);

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout,
                        std::optional<uint64_t>(504)));

  response_timeout_->invokeCallback();
}

// Sequence: upstream request hits soft per try timeout and is retried, and
// then "bad" response headers come back before the retry has been scheduled.
// Ensures that the "bad" headers are not sent downstream because there is
// still an attempt pending.
TEST_F(RouterTest, BadHeadersDroppedIfPreviousRetryScheduled) {
  enableHedgeOnPerTryTimeout();

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder1 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder1 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder1, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)))
      .Times(2);
  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout,
                        std::optional<uint64_t>(504)));
  router_->retry_state_->expectHedgedPerTryTimeoutRetry();
  per_try_timeout_->invokeCallback();

  expectPerTryTimerCreate();

  // Now send a 5xx back and make sure we don't ask whether we should retry it
  // and also that we don't respond downstream with it.
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "500"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(500)));
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _)).Times(0);
  EXPECT_CALL(*router_->retry_state_, wouldRetryFromHeaders(_, _, _))
      .WillOnce(Return(RetryState::RetryDecision::RetryWithBackoff));
  EXPECT_CALL(callbacks_, encodeHeaders_(_, _)).Times(0);
  ASSERT(response_decoder1);
  response_decoder1->decodeHeaders(std::move(response_headers1), true);

  // Now trigger the retry for the per try timeout earlier.
  NiceMock<Http::MockRequestEncoder> encoder2;
  Http::ResponseDecoder* response_decoder2 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder2 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  router_->retry_state_->callback_();

  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce([&](Http::ResponseHeaderMap& headers, bool end_stream) -> void {
        EXPECT_EQ(headers.Status()->value(), "200");
        EXPECT_TRUE(end_stream);
      });
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder2->decodeHeaders(std::move(response_headers2), true);
}

// Test retrying a request, when the first attempt fails before the client
// has sent any of the body. Also verify retry options predicates work.
TEST_F(RouterTest, RetryRequestBeforeBody) {
  auto retry_options_predicate = std::make_shared<MockRetryOptionsPredicate>();
  callbacks_.route_->route_entry_.retry_policy_->retry_options_predicates_.emplace_back(
      retry_options_predicate);

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{
      {"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}, {"myheader", "present"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  router_->retry_state_->expectResetRetry();
  EXPECT_CALL(*retry_options_predicate, updateOptions(_));
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);

  NiceMock<Http::MockRequestEncoder> encoder2;
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);
  EXPECT_CALL(encoder2, encodeHeaders(ContainsHeader("myheader", "present"), false));
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // Complete request. Ensure original headers are present.
  const std::string body("body");
  EXPECT_CALL(encoder2, encodeData(BufferString(body), true));
  Buffer::OwnedImpl buf(body);
  router_->decodeData(buf, true);

  // Send successful response, verify success.
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl({{":status", "200"}}));
  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce([&](Http::ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ(headers.Status()->value(), "200");
      });
  // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage)
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
}

// Test retrying a request, when the first attempt fails while the client
// is sending the body.
TEST_F(RouterTest, RetryRequestDuringBody) {
  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true))
      .WillRepeatedly([&](Buffer::Instance& data, bool) { decoding_buffer.move(data); });

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{
      {"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}, {"myheader", "present"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  const std::string body1("body1");
  Buffer::OwnedImpl buf1(body1);
  EXPECT_CALL(*router_->retry_state_, enabled()).WillOnce(Return(true));
  router_->decodeData(buf1, false);

  router_->retry_state_->expectResetRetry();
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);

  NiceMock<Http::MockRequestEncoder> encoder2;
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(encoder2, encodeHeaders(ContainsHeader("myheader", "present"), false));
  EXPECT_CALL(encoder2, encodeData(BufferString(body1), false));
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // Complete request. Ensure original headers are present.
  const std::string body2("body2");
  EXPECT_CALL(encoder2, encodeData(BufferString(body2), true));
  Buffer::OwnedImpl buf2(body2);
  EXPECT_CALL(*router_->retry_state_, enabled()).WillOnce(Return(true));
  router_->decodeData(buf2, true);

  // Send successful response, verify success.
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl({{":status", "200"}}));
  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce([&](Http::ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ(headers.Status()->value(), "200");
      });
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
}

// Test retrying a request, when the first attempt fails while the client
// is sending the body, with more data arriving in between upstream attempts
// (which would normally happen during the backoff timer interval), but not end_stream.
TEST_F(RouterTest, RetryRequestDuringBodyDataBetweenAttemptsNotEndStream) {
  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true))
      .WillRepeatedly([&](Buffer::Instance& data, bool) { decoding_buffer.move(data); });

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{
      {"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}, {"myheader", "present"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  const std::string body1("body1");
  Buffer::OwnedImpl buf1(body1);
  EXPECT_CALL(*router_->retry_state_, enabled()).Times(3).WillRepeatedly(Return(true));
  router_->decodeData(buf1, false);

  router_->retry_state_->expectResetRetry();
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);

  const std::string body2("body2");
  Buffer::OwnedImpl buf2(body2);
  router_->decodeData(buf2, false);

  NiceMock<Http::MockRequestEncoder> encoder2;
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(encoder2, encodeHeaders(ContainsHeader("myheader", "present"), false));
  EXPECT_CALL(encoder2, encodeData(BufferString(body1 + body2), false));
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // Complete request. Ensure original headers are present.
  const std::string body3("body3");
  EXPECT_CALL(encoder2, encodeData(BufferString(body3), true));
  Buffer::OwnedImpl buf3(body3);
  router_->decodeData(buf3, true);

  // Send successful response, verify success.
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl({{":status", "200"}}));
  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce([&](Http::ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ(headers.Status()->value(), "200");
      });
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
}

// Test when the upstream request gets reset while the client is sending the body
// with more data arriving but not buffering any data.
TEST_F(RouterTest, UpstreamResetDuringBodyDataTransferNotBufferingNotEndStream) {
  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true))
      .WillRepeatedly([&](Buffer::Instance& data, bool) { decoding_buffer.move(data); });

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"}, {"myheader", "present"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  const std::string body1("body1");
  Buffer::OwnedImpl buf1(body1);

  // Send data while the upstream request is reset, should not have any failure.
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);
  router_->decodeData(buf1, false);

  EXPECT_EQ(callbacks_.details(), "upstream_reset_before_response_started");
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

// Test retrying a request, when the first attempt fails while the client
// is sending the body, with the rest of the request arriving in between upstream
// request attempts.
TEST_F(RouterTest, RetryRequestDuringBodyCompleteBetweenAttempts) {
  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true))
      .WillRepeatedly([&](Buffer::Instance& data, bool) { decoding_buffer.move(data); });

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{
      {"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}, {"myheader", "present"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  const std::string body1("body1");
  Buffer::OwnedImpl buf1(body1);
  EXPECT_CALL(*router_->retry_state_, enabled()).Times(2).WillRepeatedly(Return(true));
  router_->decodeData(buf1, false);

  router_->retry_state_->expectResetRetry();
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);

  // Complete request while there is no upstream request. The global timeout is armed during the
  // backoff.
  expectResponseTimerCreate();
  const std::string body2("body2");
  Buffer::OwnedImpl buf2(body2);
  router_->decodeData(buf2, true);

  NiceMock<Http::MockRequestEncoder> encoder2;
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(encoder2, encodeHeaders(ContainsHeader("myheader", "present"), false));
  EXPECT_CALL(encoder2, encodeData(BufferString(body1 + body2), true));
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // Send successful response, verify success.
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl({{":status", "200"}}));
  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce([&](Http::ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ(headers.Status()->value(), "200");
      });
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
}

// Test retrying a request, when the first attempt fails while the client
// is sending the body, with the trailers arriving in between upstream
// request attempts.
TEST_F(RouterTest, RetryRequestDuringBodyTrailerBetweenAttempts) {
  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true))
      .WillRepeatedly([&](Buffer::Instance& data, bool) { decoding_buffer.move(data); });

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{
      {"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}, {"myheader", "present"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  const std::string body1("body1");
  Buffer::OwnedImpl buf1(body1);
  EXPECT_CALL(*router_->retry_state_, enabled()).WillOnce(Return(true));
  router_->decodeData(buf1, false);

  router_->retry_state_->expectResetRetry();
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);

  // Complete request while there is no upstream request. The global timeout is armed during the
  // backoff.
  expectResponseTimerCreate();
  Http::TestRequestTrailerMapImpl trailers{{"some", "trailer"}};
  router_->decodeTrailers(trailers);

  NiceMock<Http::MockRequestEncoder> encoder2;
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(encoder2, encodeHeaders(ContainsHeader("myheader", "present"), false));
  EXPECT_CALL(encoder2, encodeData(BufferString(body1), false));
  EXPECT_CALL(encoder2, encodeTrailers(HeaderMapEqualRef(&trailers)));
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // Send successful response, verify success.
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl({{":status", "200"}}));
  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce([&](Http::ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ(headers.Status()->value(), "200");
      });
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
}

// The global timeout armed when the request completes during a retry backoff ends the request with
// a 504, and the pending retry is not started.
TEST_F(RouterTest, RetryRequestDuringBodyCompleteBetweenAttemptsGlobalTimeout) {
  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true))
      .WillRepeatedly([&](Buffer::Instance& data, bool) { decoding_buffer.move(data); });

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  Buffer::OwnedImpl buf1("body1");
  EXPECT_CALL(*router_->retry_state_, enabled()).Times(2).WillRepeatedly(Return(true));
  router_->decodeData(buf1, false);

  router_->retry_state_->expectResetRetry();
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);

  expectResponseTimerCreate();
  Buffer::OwnedImpl buf2("body2");
  router_->decodeData(buf2, true);

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _)).Times(0);
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout));
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "504"}, {"content-length", "24"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  response_timeout_->invokeCallback();
  EXPECT_EQ(callbacks_.details(), "response_timeout");
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  // No attempt was in flight when the timeout fired.
  EXPECT_EQ(0U,
            cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_timeout_.value());
}

// An attempt reset synchronously while sending a header only request leaves a retry waiting for its
// backoff timer when the request completes. The global timeout is still armed.
TEST_F(RouterTest, RetryImmediateResetOnEndStreamGlobalTimeout) {
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::StreamDecoder&, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        router_->retry_state_->expectResetRetry();
        callbacks.onPoolFailure(ConnectionPool::PoolFailureReason::RemoteConnectionFailure,
                                absl::string_view(), cm_.thread_local_cluster_.conn_pool_.host_);
        return nullptr;
      });
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "connect-failure"},
                                         {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _)).Times(0);
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout));
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "504"}, {"content-length", "24"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  response_timeout_->invokeCallback();
  EXPECT_EQ(callbacks_.details(), "response_timeout");
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
}

// Test retrying a request, when the first attempt fails while the client
// is sending the body, with the rest of the request arriving in between upstream
// request attempts, but exceeding the buffer limit causing a downstream request abort.
TEST_F(RouterTest, RetryRequestDuringBodyBufferLimitExceeded) {
  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true))
      .WillRepeatedly([&](Buffer::Instance& data, bool) { decoding_buffer.move(data); });
  EXPECT_CALL(callbacks_.route_->route_entry_, requestBodyBufferLimit()).WillOnce(Return(50));

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{
      {"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}, {"myheader", "present"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  // Send 40 bytes - should be within request body buffer limit (50).
  const std::string body1(40, 'x');
  Buffer::OwnedImpl buf1(body1);
  EXPECT_CALL(*router_->retry_state_, enabled()).Times(2).WillRepeatedly(Return(true));
  router_->decodeData(buf1, false);

  router_->retry_state_->expectResetRetry();
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);

  // Send additional 15 bytes - total 55 bytes, which should exceed request body buffer limit (50).
  const std::string body2(15, 'y');
  Buffer::OwnedImpl buf2(body2);
  router_->decodeData(buf2, false);

  EXPECT_EQ(callbacks_.details(), "request_payload_exceeded_retry_buffer_limit");
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("retry_or_shadow_abandoned")
                    .value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

// Test when request_body_buffer_limit is set we should use request_body_buffer_limit
// regardless of other settings.
TEST_F(RouterTest, BufferLimitLogicCase1RequestBodyBufferLimitSet) {
  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true))
      .WillRepeatedly([&](Buffer::Instance& data, bool) { decoding_buffer.move(data); });

  // Use route level buffer limit.
  EXPECT_CALL(callbacks_.route_->route_entry_, requestBodyBufferLimit()).WillRepeatedly(Return(60));

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  // Send initial data (55 bytes)
  const std::string body1(55, 'x');
  Buffer::OwnedImpl buf1(body1);
  EXPECT_CALL(*router_->retry_state_, enabled()).Times(2).WillRepeatedly(Return(true));
  router_->decodeData(buf1, false);

  // Simulate upstream failure to trigger retry logic
  router_->retry_state_->expectResetRetry();
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);

  // Send additional data (10 bytes) - total 65 bytes should exceed limit of 60
  const std::string body2(10, 'y');
  Buffer::OwnedImpl buf2(body2);
  router_->decodeData(buf2, false);

  EXPECT_EQ(callbacks_.details(), "request_payload_exceeded_retry_buffer_limit");
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("retry_or_shadow_abandoned")
                    .value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

// Route level request buffer limit will override the connection buffer limit.
TEST_F(RouterTest, BufferLimitLogicCase2PerRequestSetRequestBodyNotSet) {
  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true))
      .WillRepeatedly([&](Buffer::Instance& data, bool) { decoding_buffer.move(data); });
  // Set up the connection buffer limit mock to return 40 as expected
  EXPECT_CALL(callbacks_, bufferLimit()).WillRepeatedly(Return(40));

  // Route level request buffer limit is set to 20, which should override connection buffer limit
  // of 40.
  EXPECT_CALL(callbacks_.route_->route_entry_, requestBodyBufferLimit()).WillRepeatedly(Return(20));

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  // Send initial data (15 bytes)
  const std::string body1(15, 'x');
  Buffer::OwnedImpl buf1(body1);
  EXPECT_CALL(*router_->retry_state_, enabled()).Times(2).WillRepeatedly(Return(true));
  router_->decodeData(buf1, false);

  // Simulate upstream failure to trigger retry logic
  router_->retry_state_->expectResetRetry();
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);

  // Send additional data (10 bytes) - total 25 bytes should exceed limit of 20
  const std::string body2(10, 'y');
  Buffer::OwnedImpl buf2(body2);
  router_->decodeData(buf2, false);

  EXPECT_EQ(callbacks_.details(), "request_payload_exceeded_retry_buffer_limit");
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("retry_or_shadow_abandoned")
                    .value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

// Test that when neither fields are set we use per_connection_buffer_limit_bytes.
TEST_F(RouterTest, BufferLimitLogicCase3NeitherFieldSet) {
  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true))
      .WillRepeatedly([&](Buffer::Instance& data, bool) { decoding_buffer.move(data); });
  // Set up the connection buffer limit mock to return 40 as expected
  EXPECT_CALL(callbacks_, bufferLimit()).WillRepeatedly(Return(40));

  // Case 3: both fields not set
  // Should use connection_limit = 40 (default from RouterTestBase)
  EXPECT_CALL(callbacks_.route_->route_entry_, requestBodyBufferLimit())
      .WillRepeatedly(Return(std::numeric_limits<uint64_t>::max())); // Not set

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  // Send initial data (35 bytes)
  const std::string body1(35, 'x');
  Buffer::OwnedImpl buf1(body1);
  EXPECT_CALL(*router_->retry_state_, enabled()).Times(2).WillRepeatedly(Return(true));
  router_->decodeData(buf1, false);

  // Simulate upstream failure to trigger retry logic
  router_->retry_state_->expectResetRetry();
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);

  // Send additional data (10 bytes) - total 45 bytes should exceed connection limit of 40
  const std::string body2(10, 'y');
  Buffer::OwnedImpl buf2(body2);
  router_->decodeData(buf2, false);

  EXPECT_EQ(callbacks_.details(), "request_payload_exceeded_retry_buffer_limit");
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("retry_or_shadow_abandoned")
                    .value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

// Test edge case: Zero limits should prevent buffering
TEST_F(RouterTest, BufferLimitLogicEdgeCaseZeroLimits) {
  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true))
      .WillRepeatedly([&](Buffer::Instance& data, bool) { decoding_buffer.move(data); });

  // Set request_body_buffer_limit to 0 (should prevent any buffering)
  EXPECT_CALL(callbacks_.route_->route_entry_, requestBodyBufferLimit()).WillRepeatedly(Return(0));

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  // Simulate upstream failure to trigger retry logic first
  router_->retry_state_->expectResetRetry();
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);

  // Send even 1 byte - should immediately exceed the 0 limit
  const std::string body(1, 'x');
  Buffer::OwnedImpl buf(body);
  EXPECT_CALL(*router_->retry_state_, enabled()).WillRepeatedly(Return(true));

  // Should trigger buffer limit exceeded immediately
  router_->decodeData(buf, false);

  EXPECT_EQ(callbacks_.details(), "request_payload_exceeded_retry_buffer_limit");
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("retry_or_shadow_abandoned")
                    .value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

// Test mixed buffer limit scenarios with multiple content chunks
TEST_F(RouterTest, BufferLimitLogicMultipleDataChunks) {
  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true))
      .WillRepeatedly([&](Buffer::Instance& data, bool) { decoding_buffer.move(data); });
  EXPECT_CALL(callbacks_, bufferLimit()).WillRepeatedly(Return(40));

  // Buffer limit that should allow multiple small chunks but fail on larger ones
  EXPECT_CALL(callbacks_.route_->route_entry_, requestBodyBufferLimit()).WillRepeatedly(Return(25));

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  // Send small chunks that accumulate near the limit
  EXPECT_CALL(*router_->retry_state_, enabled()).WillRepeatedly(Return(true));

  // First chunk: 10 bytes
  const std::string body1(10, 'a');
  Buffer::OwnedImpl buf1(body1);
  router_->decodeData(buf1, false);

  // Second chunk: 10 more bytes (total 20, still under 25)
  const std::string body2(10, 'b');
  Buffer::OwnedImpl buf2(body2);
  router_->decodeData(buf2, false);

  // Simulate upstream failure to trigger retry logic
  router_->retry_state_->expectResetRetry();
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);

  // Third chunk: 10 more bytes (total 30, exceeds limit of 25)
  const std::string body3(10, 'c');
  Buffer::OwnedImpl buf3(body3);
  router_->decodeData(buf3, false);

  EXPECT_EQ(callbacks_.details(), "request_payload_exceeded_retry_buffer_limit");
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("retry_or_shadow_abandoned")
                    .value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

// Test request_body_buffer_limit with exactly uint32_t max value behavior
TEST_F(RouterTest, BufferLimitLogicMaxUint32Boundary) {
  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true))
      .WillRepeatedly([&](Buffer::Instance& data, bool) { decoding_buffer.move(data); });
  EXPECT_CALL(callbacks_, bufferLimit()).WillRepeatedly(Return(40));

  // Test exactly at uint32_t max boundary
  const uint64_t large_limit = static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) + 100;
  EXPECT_CALL(callbacks_.route_->route_entry_, requestBodyBufferLimit())
      .WillRepeatedly(Return(large_limit));

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  // Send data that's much smaller than the large limit
  const std::string body(1000, 'x');
  Buffer::OwnedImpl buf(body);
  EXPECT_CALL(*router_->retry_state_, enabled()).WillRepeatedly(Return(true));
  router_->decodeData(buf, true);

  // Send a successful upstream response to complete the request
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);

  // Should be successful with the large buffer limit
  EXPECT_EQ(1000U, decoding_buffer.length());
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
}

// Two requests are sent (slow request + hedged retry) and then global timeout
// is hit. Verify everything gets cleaned up.
TEST_F(RouterTest, HedgedPerTryTimeoutGlobalTimeout) {
  enableHedgeOnPerTryTimeout();

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder1 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder1 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder1, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)))
      .Times(2);
  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout,
                        std::optional<uint64_t>(504)));
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  EXPECT_CALL(callbacks_, encodeHeaders_(_, _)).Times(0);
  router_->retry_state_->expectHedgedPerTryTimeoutRetry();
  per_try_timeout_->invokeCallback();

  NiceMock<Http::MockRequestEncoder> encoder2;
  Http::ResponseDecoder* response_decoder2 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder2 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  expectPerTryTimerCreate();
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));

  // Now trigger global timeout, expect everything to be reset
  EXPECT_CALL(encoder1.stream_, resetStream(_));
  EXPECT_CALL(encoder2.stream_, resetStream(_));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout,
                        std::optional<uint64_t>(504)));

  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce([&](Http::ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ(headers.Status()->value(), "504");
      });
  response_timeout_->invokeCallback();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 2));
  EXPECT_EQ(2, cm_.thread_local_cluster_.conn_pool_.host_->stats_.rq_timeout_.value());
  // TODO: Verify hedge stats here once they are implemented.
}

// Sequence: 1) per try timeout w/ hedge retry, 2) second request gets a 5xx
// response, no retries remaining 3) first request gets a 5xx response.
TEST_F(RouterTest, HedgingRetriesExhaustedBadResponse) {
  enableHedgeOnPerTryTimeout();

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder1 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder1 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder1, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)));
  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout,
                        std::optional<uint64_t>(504)));
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  EXPECT_CALL(callbacks_, encodeHeaders_(_, _)).Times(0);
  router_->retry_state_->expectHedgedPerTryTimeoutRetry();
  per_try_timeout_->invokeCallback();

  NiceMock<Http::MockRequestEncoder> encoder2;
  Http::ResponseDecoder* response_decoder2 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder2 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)));
  expectPerTryTimerCreate();
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));

  // Now trigger a 503 in response to the second request.
  Http::ResponseHeaderMapPtr bad_response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));

  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::NoRetryLimitExceeded));
  ASSERT(response_decoder2);
  response_decoder2->decodeHeaders(std::move(bad_response_headers1), true);

  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // Now trigger a 503 in response to the first request.
  Http::ResponseHeaderMapPtr bad_response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));

  // We should not call shouldRetryHeaders() because you never retry the same
  // request twice.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _)).Times(0);

  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce([&](Http::ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ(headers.Status()->value(), "503");
      });
  response_decoder1->decodeHeaders(std::move(bad_response_headers2), true);

  EXPECT_TRUE(verifyHostUpstreamStats(0, 2));
  EXPECT_EQ(1UL,
            cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_retry_.value());
  EXPECT_EQ(1UL,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_retry_.value());
  EXPECT_EQ(1UL, route_stats_context_impl_->stats().upstream_rq_retry_.value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.cluster_.info_->trafficStats()
                     ->upstream_rq_retry_limit_exceeded_.value());
  EXPECT_EQ(1UL, callbacks_.route_->virtual_host_->virtual_cluster_.stats()
                     .upstream_rq_retry_limit_exceeded_.value());
  EXPECT_EQ(1UL, route_stats_context_impl_->stats().upstream_rq_retry_limit_exceeded_.value());
}

// Sequence: 1) per try timeout w/ hedge retry, 2) first request gets reset by upstream,
// 3) 2nd request gets a 200 which should be sent downstream.
TEST_F(RouterTest, HedgingRetriesProceedAfterReset) {
  enableHedgeOnPerTryTimeout();

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder1 = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder1, Http::Protocol::Http10);

  // First is reset
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectFailed, _));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)))
      .Times(2);
  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout,
                        std::optional<uint64_t>(504)));
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  EXPECT_CALL(callbacks_, encodeHeaders_(_, _)).Times(0);
  router_->retry_state_->expectHedgedPerTryTimeoutRetry();
  per_try_timeout_->invokeCallback();

  NiceMock<Http::MockRequestEncoder> encoder2;
  Http::ResponseDecoder* response_decoder2 = nullptr;
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder2, Http::Protocol::Http10);

  expectPerTryTimerCreate();
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));

  // Now trigger an upstream reset in response to the first request.
  EXPECT_CALL(encoder1.stream_, resetStream(_));
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);

  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // We should not call shouldRetryReset() because you never retry the same
  // request twice.
  EXPECT_CALL(*router_->retry_state_, shouldRetryReset(_, _, _, _)).Times(0);

  // Now trigger a 200 in response to the second request.
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});

  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce([&](Http::ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ(headers.Status()->value(), "200");
      });
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder2->decodeHeaders(std::move(response_headers), true);

  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
}

// Sequence: 1) request with data hits per try timeout w/ hedge retry, 2)
// second request is immediately reset 3) 1st request gets a 200.
// The goal of this test is to ensure that the router can properly detect that an immediate
// reset happens and that we don't accidentally write data twice on the first request.
TEST_F(RouterTest, HedgingRetryImmediatelyReset) {
  enableHedgeOnPerTryTimeout();

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  router_->retry_425_response_ = true;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  expectPerTryTimerCreate();
  expectResponseTimerCreate();
  Buffer::OwnedImpl body("test body");
  EXPECT_CALL(encoder, encodeData(_, _));
  Buffer::InstancePtr body_data(new Buffer::OwnedImpl("hello"));
  router_->retry_state_->expectHedgedPerTryTimeoutRetry();
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, router_->decodeData(*body_data, true));

  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout,
                        std::optional<uint64_t>(504)));
  EXPECT_CALL(encoder.stream_, resetStream(_)).Times(0);
  EXPECT_CALL(callbacks_, encodeHeaders_(_, _)).Times(0);
  per_try_timeout_->invokeCallback();

  NiceMock<Http::MockRequestEncoder> encoder2;
  // Per-timeout retry wouldn't enable 0-RTT.
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::StreamDecoder&, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions& options)
                    -> Http::ConnectionPool::Cancellable* {
        EXPECT_FALSE(options.can_send_early_data_);
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
                    putResult(Upstream::Outlier::Result::LocalOriginConnectFailed, _));
        callbacks.onPoolFailure(ConnectionPool::PoolFailureReason::RemoteConnectionFailure,
                                absl::string_view(), cm_.thread_local_cluster_.conn_pool_.host_);
        return nullptr;
      });
  EXPECT_CALL(*router_->retry_state_,
              shouldRetryReset(_, /*http3_used=*/RetryState::Http3Used::Unknown, _, _))
      .WillOnce(Return(RetryStatus::NoRetryLimitExceeded));
  ON_CALL(callbacks_, decodingBuffer()).WillByDefault(Return(body_data.get()));
  router_->retry_state_->callback_();

  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // Now trigger a 200 in response to the first request.
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});

  // The request was already retried when the per try timeout occurred so it
  // should't even consult the retry state.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _)).Times(0);
  EXPECT_CALL(callbacks_, encodeHeaders_(_, _))
      .WillOnce([&](Http::ResponseHeaderMap& headers, bool) -> void {
        EXPECT_EQ(headers.Status()->value(), "200");
      });
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers), true);

  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
  // Pool failure for the first try, so only 1 upstream request was made.
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
}

TEST_F(RouterTest, RetryNoneHealthy) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  router_->retry_state_->expectResetRetry();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectFailed, _));
  encoder1.stream_.resetStream(Http::StreamResetReason::LocalReset);

  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _)).WillOnce(Return(std::nullopt));
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "503"}, {"content-length", "19"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::NoHealthyUpstream));
  router_->retry_state_->callback_();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
  // Pool failure for the first try, so only 1 upstream request was made.
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
}

TEST_F(RouterTest, RetryAsyncHostSelectionClusterRemovedBeforeCompletion) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  response_decoder->decodeHeaders(std::move(response_headers1), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  EXPECT_CALL(cm_.thread_local_cluster_, chooseHost(_))
      .WillOnce([](Upstream::LoadBalancerContext*) {
        return Upstream::HostSelectionResponse{nullptr,
                                               std::make_unique<TestAsyncHostSelectionHandle>()};
      });
  router_->retry_state_->callback_();

  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "503"}, {"content-length", "19"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::NoHealthyUpstream));

  router_->onAsyncHostSelection(nullptr, "load_balancer_destroyed");

  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_EQ(callbacks_.details(), "load_balancer_destroyed");
}

TEST_F(RouterTest, RetryUpstreamReset) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  EXPECT_CALL(*router_->retry_state_, enabled()).WillOnce(Return(true));
  EXPECT_CALL(callbacks_, addDecodedData(_, _));
  Buffer::OwnedImpl body("test body");
  router_->decodeData(body, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_CALL(*router_->retry_state_,
              shouldRetryReset(Http::StreamResetReason::RemoteReset, _, _, _))
      .WillOnce([this](const Http::StreamResetReason, RetryState::Http3Used http3_used,
                       RetryState::DoRetryResetCallback callback, bool) {
        EXPECT_EQ(RetryState::Http3Used::No, http3_used);
        router_->retry_state_->callback_ = [callback]() { callback(/*disable_http3=*/false); };
        return RetryStatus::Yes;
      });
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectFailed, _));
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);

  // We expect this reset to kick off a new request.
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions& options)
                    -> Http::ConnectionPool::Cancellable* {
        EXPECT_TRUE(options.can_use_http3_);
        response_decoder = &decoder;
        EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
                    putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                              std::optional<uint64_t>(std::nullopt)));
        callbacks.onPoolReady(encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });

  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // Normal response.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
  EXPECT_EQ(1UL,
            cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_retry_.value());
  EXPECT_EQ(1UL,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_retry_.value());
  EXPECT_EQ(1UL, route_stats_context_impl_->stats().upstream_rq_retry_.value());
  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_retry_success_.value());
  EXPECT_EQ(1UL, callbacks_.route_->virtual_host_->virtual_cluster_.stats()
                     .upstream_rq_retry_success_.value());
  EXPECT_EQ(1UL, route_stats_context_impl_->stats().upstream_rq_retry_success_.value());
}

TEST_F(RouterTest, RetryHttp3UpstreamReset) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  router_->retry_425_response_ = true;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http3);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  EXPECT_CALL(*router_->retry_state_, enabled()).WillOnce(Return(true));
  EXPECT_CALL(callbacks_, addDecodedData(_, _));
  Buffer::OwnedImpl body("test body");
  router_->decodeData(body, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_CALL(*router_->retry_state_,
              shouldRetryReset(Http::StreamResetReason::RemoteReset, _, _, _))
      .WillOnce([this](const Http::StreamResetReason, RetryState::Http3Used http3_used,
                       RetryState::DoRetryResetCallback callback, bool) {
        EXPECT_EQ(RetryState::Http3Used::Yes, http3_used);
        router_->retry_state_->callback_ = [callback]() { callback(/*disable_http3=*/true); };
        return RetryStatus::Yes;
      });

  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectFailed, _));
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);

  // We expect this reset to kick off a new request.
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions& options)
                    -> Http::ConnectionPool::Cancellable* {
        EXPECT_TRUE(options.can_send_early_data_);
        EXPECT_FALSE(options.can_use_http3_);
        response_decoder = &decoder;
        EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
                    putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                              std::optional<uint64_t>(std::nullopt)));
        callbacks.onPoolReady(encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });

  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // Normal response.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
}

TEST_F(RouterTest, NoRetryWithBodyLimit) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  // Set a per route body limit which disallows any buffering.
  EXPECT_CALL(callbacks_.route_->route_entry_, requestBodyBufferLimit()).WillOnce(Return(0));
  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  // Unlike RetryUpstreamReset above the data won't be buffered as the body exceeds the buffer limit
  EXPECT_CALL(*router_->retry_state_, enabled()).WillOnce(Return(true));
  EXPECT_CALL(callbacks_, addDecodedData(_, _)).Times(0);
  Buffer::OwnedImpl body("t");
  router_->decodeData(body, false);
  Buffer::OwnedImpl body2("t");
  // Ensure subsequent chunks after overflow are also not buffered.
  router_->decodeData(body2, false);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("retry_or_shadow_abandoned")
                    .value());

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
}

TEST_F(RouterTest, EnableRedirectAndRetryButNoRetryWithBodyLimit) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  // Enable redirects also. This feature will not be used but will affect buffer logic.
  enableRedirects(3);

  // Set a per route body limit which disallows any buffering.
  EXPECT_CALL(callbacks_.route_->route_entry_, requestBodyBufferLimit()).WillOnce(Return(0));
  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  // Unlike RetryUpstreamReset above the data won't be buffered as the body exceeds the buffer limit
  EXPECT_CALL(*router_->retry_state_, enabled()).WillOnce(Return(true));
  EXPECT_CALL(callbacks_, addDecodedData(_, _)).Times(0);
  Buffer::OwnedImpl body("t");
  router_->decodeData(body, false);
  Buffer::OwnedImpl body2("t");
  // Ensure subsequent chunks after overflow are also not buffered.
  router_->decodeData(body2, false);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("retry_or_shadow_abandoned")
                    .value());

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
}

// Verifies that when the request fails with an upstream reset (per try timeout in this case)
// before an upstream host has been established, then the onHostAttempted function will not be
// invoked. This ensures that we're not passing a null host to the retry plugins.
TEST_F(RouterTest, RetryUpstreamPerTryTimeout) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder1, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });

  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"},
                                         {"x-envoy-internal", "true"},
                                         {"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  router_->retry_state_->expectResetRetry();
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout, _));
  per_try_timeout_->invokeCallback();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // We expect this reset to kick off a new request.
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
                    putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                              std::optional<uint64_t>(std::nullopt)));
        callbacks.onPoolReady(encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });

  expectPerTryTimerCreate();
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Normal response.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  ASSERT(response_decoder);
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
  EXPECT_EQ(1UL,
            cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_retry_.value());
  EXPECT_EQ(1UL,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_retry_.value());
  EXPECT_EQ(1UL, route_stats_context_impl_->stats().upstream_rq_retry_.value());
  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_retry_success_.value());
  EXPECT_EQ(1UL, callbacks_.route_->virtual_host_->virtual_cluster_.stats()
                     .upstream_rq_retry_success_.value());
  EXPECT_EQ(1UL, route_stats_context_impl_->stats().upstream_rq_retry_success_.value());
}

// A pending request timeout is retried as a connection timeout reset. The retry state learns the
// host, so that a retry may avoid it, but outlier detection and the host's error stats do not.
TEST_F(RouterTest, RetryUpstreamPendingTimeout) {
  Http::ConnectionPool::Callbacks* conn_pool_callbacks;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::StreamDecoder&, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        conn_pool_callbacks = &callbacks;
        return nullptr;
      });
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "connect-failure"},
                                         {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  const Upstream::HostDescriptionConstSharedPtr host = cm_.thread_local_cluster_.conn_pool_.host_;
  EXPECT_CALL(*router_->retry_state_, onHostAttempted(host));
  EXPECT_CALL(*router_->retry_state_,
              shouldRetryReset(Http::StreamResetReason::ConnectionTimeout, _, _, _))
      .WillOnce([this](const Http::StreamResetReason, RetryState::Http3Used,
                       RetryState::DoRetryResetCallback callback, bool) {
        router_->retry_state_->callback_ = [callback]() { callback(false); };
        return RetryStatus::Yes;
      });
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_, putResult(_, _))
      .Times(0);
  conn_pool_callbacks->onPoolFailure(ConnectionPool::PoolFailureReason::PendingTimeout,
                                     "pending request timeout", host);
  testing::Mock::VerifyAndClearExpectations(
      &cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));

  Http::ResponseDecoder* response_decoder = nullptr;
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  router_->retry_state_->callback_();

  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
  EXPECT_EQ(1UL,
            cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_retry_.value());
}

// Asserts that onHostAttempted is *not* called when the upstream connection fails in such
// a way that no host is present.
TEST_F(RouterTest, RetryUpstreamConnectionFailure) {
  Http::ConnectionPool::Callbacks* conn_pool_callbacks;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::StreamDecoder&, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        conn_pool_callbacks = &callbacks;
        return nullptr;
      });
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  EXPECT_CALL(*router_->retry_state_, onHostAttempted(_)).Times(0);

  router_->retry_state_->expectResetRetry();

  conn_pool_callbacks->onPoolFailure(ConnectionPool::PoolFailureReason::RemoteConnectionFailure,
                                     absl::string_view(), nullptr);
  // Pool failure, so no upstream request was made.
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  Http::ResponseDecoder* response_decoder = nullptr;
  // We expect this reset to kick off a new request.
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });

  router_->retry_state_->callback_();
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Normal response.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
  EXPECT_EQ(1UL,
            cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_retry_.value());
  EXPECT_EQ(1UL,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_retry_.value());
  EXPECT_EQ(1UL, route_stats_context_impl_->stats().upstream_rq_retry_.value());
  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_retry_success_.value());
  EXPECT_EQ(1UL, callbacks_.route_->virtual_host_->virtual_cluster_.stats()
                     .upstream_rq_retry_success_.value());
  EXPECT_EQ(1UL, route_stats_context_impl_->stats().upstream_rq_retry_success_.value());
}

TEST_F(RouterTest, DontResetStartedResponseOnUpstreamPerTryTimeout) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"},
                                         {"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Since the response is already started we don't retry.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  EXPECT_CALL(callbacks_, encodeHeaders_(_, false));
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  Buffer::OwnedImpl body("test body");
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers), false);
  per_try_timeout_->invokeCallback();
  EXPECT_CALL(callbacks_, encodeData(_, true));
  response_decoder->decodeData(body, true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
  EXPECT_EQ(0U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_rq_per_try_timeout")
                    .value());
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
}

TEST_F(RouterTest, RetryUpstreamResetResponseStarted) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  allowRequestCompleteReport();
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Since the response is already started we don't retry.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  EXPECT_CALL(callbacks_, encodeHeaders_(_, false));
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers), false);
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectFailed, _));
  // Normally, sendLocalReply will actually send the reply, but in this case the
  // HCM will detect the headers have already been sent and not route through
  // the encoder again.
  EXPECT_CALL(callbacks_, sendLocalReply(_, _, _, _, _)).WillOnce([] {});
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);
  // For normal HTTP, once we have a 200 we consider this a success, even if a
  // later reset occurs.
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
}

TEST_F(RouterTest, RetryUpstreamReset1xxResponseStarted) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // The 100-continue will result in resetting retry_state_, so when the stream
  // is reset we won't even check shouldRetryReset() (or shouldRetryHeaders()).
  EXPECT_CALL(*router_->retry_state_, shouldRetryReset(_, _, _, _)).Times(0);
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _)).Times(0);
  EXPECT_CALL(callbacks_, encode1xxHeaders_(_));
  Http::ResponseHeaderMapPtr continue_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "100"}});
  // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage)
  response_decoder->decode1xxHeaders(std::move(continue_headers));
  EXPECT_EQ(
      1U,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_100").value());
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectFailed, _));
  encoder1.stream_.resetStream(Http::StreamResetReason::RemoteReset);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
}

TEST_F(RouterTest, RetryUpstream5xx) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  allowRequestCompleteReport();
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // 5xx response.
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  response_decoder->decodeHeaders(std::move(response_headers1), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // We expect the 5xx response to kick off a new request.
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);

  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Normal response.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->health_checker_, setUnhealthy(_))
      .Times(0);
  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers2), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
  EXPECT_EQ(1UL,
            cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_retry_.value());
  EXPECT_EQ(1UL,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_retry_.value());
  EXPECT_EQ(1UL, route_stats_context_impl_->stats().upstream_rq_retry_.value());
  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_retry_success_.value());
  EXPECT_EQ(1UL, callbacks_.route_->virtual_host_->virtual_cluster_.stats()
                     .upstream_rq_retry_success_.value());
  EXPECT_EQ(1UL, route_stats_context_impl_->stats().upstream_rq_retry_success_.value());
}

class ScopedLrsSkipIdleClustersRuntime {
protected:
  explicit ScopedLrsSkipIdleClustersRuntime(bool skip_idle_clusters) {
    scoped_runtime_.mergeValues(
        {{"envoy.restart_features.lrs_skip_idle_clusters", skip_idle_clusters ? "true" : "false"}});
  }

  TestScopedRuntime scoped_runtime_;
};

// The test below runs with envoy.restart_features.lrs_skip_idle_clusters enabled and disabled.
class RouterHostLoadUpdatesTest : public testing::WithParamInterface<bool>,
                                  private ScopedLrsSkipIdleClustersRuntime,
                                  public RouterTest {
protected:
  RouterHostLoadUpdatesTest() : ScopedLrsSkipIdleClustersRuntime(GetParam()) {}
};

INSTANTIATE_TEST_SUITE_P(SkipIdleClusters, RouterHostLoadUpdatesTest, testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "SkipIdleClusters" : "VisitAllClusters";
                         });

// Validate that an error and a success charged to the upstream host each mark the host load
// updates of its cluster (see Upstream::HostLoadUpdates) if
// envoy.restart_features.lrs_skip_idle_clusters is enabled, and do not mark them otherwise.
TEST_P(RouterHostLoadUpdatesTest, ErrorAndSuccessMarkHostLoadUpdates) {
  allowRequestCompleteReport();
  const bool mark_host_load_updates = GetParam();
  Upstream::HostLoadUpdates& host_load_updates =
      cm_.thread_local_cluster_.conn_pool_.host_->cluster_.host_load_updates_;

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_FALSE(host_load_updates.take());

  // The 5xx response is charged to the host as an error.
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  response_decoder->decodeHeaders(std::move(response_headers1), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
  EXPECT_EQ(mark_host_load_updates, host_load_updates.take());

  // The retry gets a normal response, which is charged to the host as a success.
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);
  router_->retry_state_->callback_();

  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers2), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
  EXPECT_EQ(mark_host_load_updates, host_load_updates.take());
}

// Verify that upstream_rq_retry_backoff_exponential_ is incremented when the retry
// state indicates the retry used exponential backoff.
TEST_F(RouterTest, RetryUpstreamExponentialBackoff) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  allowRequestCompleteReport();
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // 5xx response triggers a retry.
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  response_decoder->decodeHeaders(std::move(response_headers1), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // The retry uses exponential backoff.
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);
  EXPECT_CALL(*router_->retry_state_, doRetryType())
      .WillOnce(Return(RetryState::DoRetryType::Exponential));
  router_->retry_state_->callback_();

  // Normal response.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers2), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));

  EXPECT_EQ(1UL, cm_.thread_local_cluster_.cluster_.info_->trafficStats()
                     ->upstream_rq_retry_backoff_exponential_.value());
  EXPECT_EQ(0UL, cm_.thread_local_cluster_.cluster_.info_->trafficStats()
                     ->upstream_rq_retry_backoff_ratelimited_.value());
}

// Verify that upstream_rq_retry_backoff_ratelimited_ is incremented when the retry
// state indicates the retry used rate-limited backoff.
TEST_F(RouterTest, RetryUpstreamRateLimitedBackoff) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  allowRequestCompleteReport();
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "envoy-ratelimited"},
                                         {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // Rate-limited response triggers a retry.
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "429"}, {"x-envoy-ratelimited", "true"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(429)));
  response_decoder->decodeHeaders(std::move(response_headers1), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // The retry uses rate-limited backoff.
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);
  EXPECT_CALL(*router_->retry_state_, doRetryType())
      .WillOnce(Return(RetryState::DoRetryType::Ratelimited));
  router_->retry_state_->callback_();

  // Normal response.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers2), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));

  EXPECT_EQ(0UL, cm_.thread_local_cluster_.cluster_.info_->trafficStats()
                     ->upstream_rq_retry_backoff_exponential_.value());
  EXPECT_EQ(1UL, cm_.thread_local_cluster_.cluster_.info_->trafficStats()
                     ->upstream_rq_retry_backoff_ratelimited_.value());
}

TEST_F(RouterTest, RetryTimeoutDuringRetryDelay) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // 5xx response.
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  response_decoder->decodeHeaders(std::move(response_headers1), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // Fire timeout.
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout));

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_, putResponseTime(_))
      .Times(0);
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "504"}, {"content-length", "24"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  response_timeout_->invokeCallback();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
}

TEST_F(RouterTest, MaxStreamDurationValidlyConfiguredWithoutRetryPolicy) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  setUpstreamMaxStreamDuration(500);
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectMaxStreamDurationTimerCreate(std::chrono::milliseconds(500));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  max_stream_duration_timer_->invokeCallback();

  router_->onDestroy();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
}

TEST_F(RouterTest, MaxStreamDurationDisabledIfSetToZero) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  setUpstreamMaxStreamDuration(0);
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  // not to be called timer creation.
  EXPECT_CALL(callbacks_.dispatcher_, createTimer_).Times(0);

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  router_->onDestroy();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
}

TEST_F(RouterTest, MaxStreamDurationCallbackNotCalled) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  setUpstreamMaxStreamDuration(5000);
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectMaxStreamDurationTimerCreate(std::chrono::milliseconds(5000));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  router_->onDestroy();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
}

TEST_F(RouterTest, MaxStreamDurationWhenDownstreamAlreadyStartedWithoutRetryPolicy) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  setUpstreamMaxStreamDuration(500);
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectMaxStreamDurationTimerCreate(std::chrono::milliseconds(500));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), false);
  max_stream_duration_timer_->invokeCallback();

  router_->onDestroy();
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
}

TEST_F(RouterTest, MaxStreamDurationWithRetryPolicy) {
  // First upstream request
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  setUpstreamMaxStreamDuration(500);
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectMaxStreamDurationTimerCreate(std::chrono::milliseconds(500));

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "reset"},
                                         {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  router_->retry_state_->expectResetRetry();
  max_stream_duration_timer_->invokeCallback();

  // Second upstream request
  NiceMock<Http::MockRequestEncoder> encoder2;
  setUpstreamMaxStreamDuration(500);
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);

  expectMaxStreamDurationTimerCreate(std::chrono::milliseconds(500));
  router_->retry_state_->callback_();

  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
  // With upstream half close enabled router filter no longer resets the stream
  // when upstream half closing first. As such it needs to be destroyed explicitly
  // to avoid clean up problems in mocks
  router_->onDestroy();
}

TEST_F(RouterTest, RetryTimeoutDuringRetryDelayWithUpstreamRequestNoHost) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // 5xx response.
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  response_decoder->decodeHeaders(std::move(response_headers1), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  Envoy::ConnectionPool::MockCancellable cancellable;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks&,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        return &cancellable;
      });
  router_->retry_state_->callback_();

  // Fire timeout.
  EXPECT_CALL(cancellable, cancel(_));
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout));

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_, putResponseTime(_))
      .Times(0);
  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "504"}, {"content-length", "24"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  response_timeout_->invokeCallback();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
  // Timeout fired so no retry was done.
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
}

// Retry timeout during a retry delay leading to no upstream host, as well as an alt response code.
TEST_F(RouterTest, RetryTimeoutDuringRetryDelayWithUpstreamRequestNoHostAltResponseCode) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"},
                                         {"x-envoy-internal", "true"},
                                         {"x-envoy-upstream-rq-timeout-alt-response", "204"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // 5xx response.
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  response_decoder->decodeHeaders(std::move(response_headers1), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  Envoy::ConnectionPool::MockCancellable cancellable;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks&,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        return &cancellable;
      });
  router_->retry_state_->callback_();

  // Fire timeout.
  EXPECT_CALL(cancellable, cancel(_));
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout));

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_, putResponseTime(_))
      .Times(0);
  Http::TestResponseHeaderMapImpl response_headers{{":status", "204"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  response_timeout_->invokeCallback();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
  // no retry was done.
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
}

TEST_F(RouterTest, RetryUpstream5xxNotComplete) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  allowRequestCompleteReport();
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  Buffer::InstancePtr body_data(new Buffer::OwnedImpl("hello"));
  EXPECT_CALL(*router_->retry_state_, enabled()).WillOnce(Return(true));
  EXPECT_CALL(callbacks_, addDecodedData(_, true));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, router_->decodeData(*body_data, false));

  Http::TestRequestTrailerMapImpl trailers{{"some", "trailer"}};
  router_->decodeTrailers(trailers);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // 5xx response.
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(encoder1.stream_, resetStream(Http::StreamResetReason::LocalReset));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  response_decoder->decodeHeaders(std::move(response_headers1), false);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));
  EXPECT_EQ(
      0U,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_503").value());

  // We expect the 5xx response to kick off a new request.
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);

  ON_CALL(callbacks_, decodingBuffer()).WillByDefault(Return(body_data.get()));
  EXPECT_CALL(encoder2, encodeHeaders(_, false));
  EXPECT_CALL(encoder2, encodeData(_, false));
  EXPECT_CALL(encoder2, encodeTrailers(_));
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Normal response.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_, putResponseTime(_));
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->health_checker_,
      setUnhealthy(Upstream::HealthCheckHostMonitor::UnhealthyType::ImmediateHealthCheckFail));
  Http::ResponseHeaderMapPtr response_headers2(new Http::TestResponseHeaderMapImpl{
      {":status", "200"}, {"x-envoy-immediate-health-check-fail", "true"}});
  response_decoder->decodeHeaders(std::move(response_headers2), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));

  EXPECT_EQ(1U,
            cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("retry.upstream_rq_503")
                .value());
  // General upstream_rq_503 should be 0 because the 503 was retried (not a final response)
  EXPECT_EQ(
      0U,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_503").value());
  EXPECT_EQ(
      1U,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_200").value());
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("zone.zone_name.to_az.upstream_rq_200")
                    .value());
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("zone.zone_name.to_az.upstream_rq_2xx")
                    .value());
  EXPECT_EQ(1UL,
            cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_retry_.value());
  EXPECT_EQ(1UL,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_retry_.value());
  EXPECT_EQ(1UL, route_stats_context_impl_->stats().upstream_rq_retry_.value());
  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_retry_success_.value());
  EXPECT_EQ(1UL, callbacks_.route_->virtual_host_->virtual_cluster_.stats()
                     .upstream_rq_retry_success_.value());
  EXPECT_EQ(1UL, route_stats_context_impl_->stats().upstream_rq_retry_success_.value());
}

// Test retry with 2 attempts before success: 503 -> 503 -> 200
TEST_F(RouterTest, RetryUpstream5xxTwoAttempts) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  allowRequestCompleteReport();
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  Buffer::InstancePtr body_data(new Buffer::OwnedImpl("hello"));
  EXPECT_CALL(*router_->retry_state_, enabled()).WillOnce(Return(true));
  EXPECT_CALL(callbacks_, addDecodedData(_, true));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, router_->decodeData(*body_data, false));

  Http::TestRequestTrailerMapImpl trailers{{"some", "trailer"}};
  router_->decodeTrailers(trailers);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // First 503 response - triggers retry #1
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(encoder1.stream_, resetStream(Http::StreamResetReason::LocalReset));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  response_decoder->decodeHeaders(std::move(response_headers1), false);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // Retry attempt #1
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);

  ON_CALL(callbacks_, decodingBuffer()).WillByDefault(Return(body_data.get()));
  EXPECT_CALL(encoder2, encodeHeaders(_, false));
  EXPECT_CALL(encoder2, encodeData(_, false));
  EXPECT_CALL(encoder2, encodeTrailers(_));
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Second 503 response - triggers retry #2
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(encoder2.stream_, resetStream(Http::StreamResetReason::LocalReset));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  response_decoder->decodeHeaders(std::move(response_headers2), false);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 2));

  // Retry attempt #2
  NiceMock<Http::MockRequestEncoder> encoder3;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder3, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(encoder3, encodeHeaders(_, false));
  EXPECT_CALL(encoder3, encodeData(_, false));
  EXPECT_CALL(encoder3, encodeTrailers(_));
  router_->retry_state_->callback_();
  EXPECT_EQ(3U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Final successful response - 200
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_, putResponseTime(_));
  Http::ResponseHeaderMapPtr response_headers3(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers3), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 2));

  // Verify retry counters
  EXPECT_EQ(2U,
            cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("retry.upstream_rq_503")
                .value());
  // General upstream_rq_503 should be 0 because both 503s were retried (not final responses)
  EXPECT_EQ(
      0U,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_503").value());
  // Only the final 200 response should be counted
  EXPECT_EQ(
      1U,
      cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("upstream_rq_200").value());
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("zone.zone_name.to_az.upstream_rq_200")
                    .value());
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("zone.zone_name.to_az.upstream_rq_2xx")
                    .value());
  EXPECT_EQ(2UL,
            cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_retry_.value());
  EXPECT_EQ(2UL,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_retry_.value());
  EXPECT_EQ(2UL, route_stats_context_impl_->stats().upstream_rq_retry_.value());
  EXPECT_EQ(
      1UL,
      cm_.thread_local_cluster_.cluster_.info_->trafficStats()->upstream_rq_retry_success_.value());
  EXPECT_EQ(1UL, callbacks_.route_->virtual_host_->virtual_cluster_.stats()
                     .upstream_rq_retry_success_.value());
  EXPECT_EQ(1UL, route_stats_context_impl_->stats().upstream_rq_retry_success_.value());
}

// Validate gRPC Cancelled response stats are sane when retry is taking effect.
TEST_F(RouterTest, RetryUpstreamGrpcCancelled) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-grpc-on", "cancelled"},
                                         {"x-envoy-internal", "true"},
                                         {"content-type", "application/grpc"},
                                         {"grpc-timeout", "20S"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // gRPC with status "cancelled" (1)
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}, {"grpc-status", "1"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(499)));
  response_decoder->decodeHeaders(std::move(response_headers1), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // We expect the grpc-status to result in a retried request.
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)));
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);

  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Normal response.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}, {"grpc-status", "0"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
}

// Verifies that the initial host is select with max host count of one, but during retries
// RetryPolicy will be consulted.
TEST_F(RouterTest, RetryRespectsMaxHostSelectionCount) {
  router_->reject_all_hosts_ = true;

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  allowRequestCompleteReport();
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  ON_CALL(*router_->retry_state_, hostSelectionMaxAttempts()).WillByDefault(Return(3));
  // The router should accept any host at this point, since we're not in a retry.
  EXPECT_EQ(1, router_->hostSelectionRetryCount());

  Buffer::InstancePtr body_data(new Buffer::OwnedImpl("hello"));
  EXPECT_CALL(*router_->retry_state_, enabled()).WillOnce(Return(true));
  EXPECT_CALL(callbacks_, addDecodedData(_, true));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, router_->decodeData(*body_data, false));

  Http::TestRequestTrailerMapImpl trailers{{"some", "trailer"}};
  router_->decodeTrailers(trailers);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // 5xx response.
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(encoder1.stream_, resetStream(Http::StreamResetReason::LocalReset));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  response_decoder->decodeHeaders(std::move(response_headers1), false);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // We expect the 5xx response to kick off a new request.
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);

  ON_CALL(callbacks_, decodingBuffer()).WillByDefault(Return(body_data.get()));
  EXPECT_CALL(encoder2, encodeHeaders(_, false));
  EXPECT_CALL(encoder2, encodeData(_, false));
  EXPECT_CALL(encoder2, encodeTrailers(_));
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Now that we're triggered a retry, we should see the configured number of host selections.
  EXPECT_EQ(3, router_->hostSelectionRetryCount());

  // Normal response.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->health_checker_, setUnhealthy(_))
      .Times(0);
  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers2), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
}

// Verifies that the initial request accepts any host, but during retries
// RetryPolicy will be consulted.
TEST_F(RouterTest, RetryRespectsRetryHostPredicate) {
  router_->reject_all_hosts_ = true;

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  allowRequestCompleteReport();
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  NiceMock<Upstream::MockHost> host;
  // The router should accept any host at this point, since we're not in a retry.
  EXPECT_FALSE(router_->shouldSelectAnotherHost(host));

  Buffer::InstancePtr body_data(new Buffer::OwnedImpl("hello"));
  EXPECT_CALL(*router_->retry_state_, enabled()).WillOnce(Return(true));
  EXPECT_CALL(callbacks_, addDecodedData(_, true));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, router_->decodeData(*body_data, false));

  Http::TestRequestTrailerMapImpl trailers{{"some", "trailer"}};
  router_->decodeTrailers(trailers);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // 5xx response.
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(encoder1.stream_, resetStream(Http::StreamResetReason::LocalReset));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  response_decoder->decodeHeaders(std::move(response_headers1), false);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // We expect the 5xx response to kick off a new request.
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);

  ON_CALL(callbacks_, decodingBuffer()).WillByDefault(Return(body_data.get()));
  EXPECT_CALL(encoder2, encodeHeaders(_, false));
  EXPECT_CALL(encoder2, encodeData(_, false));
  EXPECT_CALL(encoder2, encodeTrailers(_));
  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // Now that we're triggered a retry, we should see the router reject hosts.
  EXPECT_TRUE(router_->shouldSelectAnotherHost(host));

  // Normal response.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->health_checker_, setUnhealthy(_))
      .Times(0);
  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers2), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
}

TEST_F(RouterTest, InternalRedirectRejectedWhenReachingMaxInternalRedirect) {
  enableRedirects(3);
  setNumPreviousRedirect(3);
  sendRequest();

  EXPECT_CALL(callbacks_, recreateStream(_)).Times(0);

  response_decoder_->decodeHeaders(std::move(redirect_headers_), false);

  Buffer::OwnedImpl data("1234567890");
  response_decoder_->decodeData(data, true);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_failed_total")
                    .value());
  EXPECT_EQ(1UL,
            stats_store_.counter("test.passthrough_internal_redirect_too_many_redirects").value());
}

TEST_F(RouterTest, InternalRedirectRejectedWithEmptyLocation) {
  enableRedirects();
  sendRequest();

  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(302)));

  redirect_headers_->setLocation("");

  EXPECT_CALL(callbacks_, recreateStream(_)).Times(0);

  response_decoder_->decodeHeaders(std::move(redirect_headers_), false);

  Buffer::OwnedImpl data("1234567890");
  response_decoder_->decodeData(data, true);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_failed_total")
                    .value());
  EXPECT_EQ(1UL, stats_store_.counter("test.passthrough_internal_redirect_bad_location").value());
}

TEST_F(RouterTest, InternalRedirectRejectedWithInvalidLocation) {
  enableRedirects();
  sendRequest();

  redirect_headers_->setLocation("h");

  EXPECT_CALL(callbacks_, recreateStream(_)).Times(0);

  response_decoder_->decodeHeaders(std::move(redirect_headers_), false);

  Buffer::OwnedImpl data("1234567890");
  response_decoder_->decodeData(data, true);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_failed_total")
                    .value());
  EXPECT_EQ(1UL, stats_store_.counter("test.passthrough_internal_redirect_bad_location").value());
}

TEST_F(RouterTest, InternalRedirectRejectedWithoutCompleteRequest) {
  enableRedirects();
  sendRequest(false);

  EXPECT_CALL(callbacks_, recreateStream(_)).Times(0);

  response_decoder_->decodeHeaders(std::move(redirect_headers_), false);

  Buffer::OwnedImpl data("1234567890");
  response_decoder_->decodeData(data, true);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_failed_total")
                    .value());
  // With upstream half close enabled router filter no longer resets the stream
  // when upstream half closing first. As such it needs to be destroyed explicitly
  // to avoid clean up problems in mocks
  router_->onDestroy();
}

TEST_F(RouterTest, InternalRedirectRejectedWithoutLocation) {
  enableRedirects();
  sendRequest();

  redirect_headers_->removeLocation();

  EXPECT_CALL(callbacks_, recreateStream(_)).Times(0);

  response_decoder_->decodeHeaders(std::move(redirect_headers_), false);
  Buffer::OwnedImpl data("1234567890");
  response_decoder_->decodeData(data, true);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_failed_total")
                    .value());
}

TEST_F(RouterTest, InternalRedirectAcceptedWithRequestBody) {
  enableRedirects();
  sendRequest(false);

  EXPECT_CALL(callbacks_.dispatcher_, createTimer_);

  Buffer::InstancePtr body_data(new Buffer::OwnedImpl("random_fake_data"));
  EXPECT_CALL(callbacks_, addDecodedData(_, true));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, router_->decodeData(*body_data, true));

  const std::vector<Http::LowerCaseString> toCopy;
  EXPECT_CALL(callbacks_.route_->route_entry_.internal_redirect_policy_, responseHeadersToCopy())
      .WillOnce(ReturnRef(toCopy));

  EXPECT_CALL(callbacks_.downstream_callbacks_, clearRouteCache());
  EXPECT_CALL(callbacks_, recreateStream(_)).WillOnce(Return(true));

  response_decoder_->decodeHeaders(std::move(redirect_headers_), false);
  Buffer::OwnedImpl response_data("1234567890");
  response_decoder_->decodeData(response_data, false);
  EXPECT_EQ(0U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_failed_total")
                    .value());
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_succeeded_total")
                    .value());

  // In production, the HCM recreateStream would have called this.
  router_->onDestroy();
  EXPECT_EQ(1, callbacks_.streamInfo()
                   .filterState()
                   ->getDataMutable<StreamInfo::UInt32Accessor>("num_internal_redirects")
                   ->value());
}

TEST_F(RouterTest, InternalRedirectWithRequestBodyBufferOverflow) {
  EXPECT_CALL(callbacks_.route_->route_entry_, requestBodyBufferLimit()).WillOnce(Return(10));

  enableRedirects();
  sendRequest(false);

  EXPECT_CALL(callbacks_.dispatcher_, createTimer_);

  Buffer::InstancePtr body_data(new Buffer::OwnedImpl("random_fake_data"));
  // We will not buffer the body data because it exceeds the buffer limit. But note the initial
  // request is still valid.
  EXPECT_CALL(callbacks_, addDecodedData(_, _)).Times(0);
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, router_->decodeData(*body_data, true));

  // No redirect because buffer overflowed.
  EXPECT_CALL(callbacks_.route_->route_entry_.internal_redirect_policy_, responseHeadersToCopy())
      .Times(0);
  EXPECT_CALL(callbacks_.downstream_callbacks_, clearRouteCache()).Times(0);
  EXPECT_CALL(callbacks_, recreateStream(_)).Times(0);

  response_decoder_->decodeHeaders(std::move(redirect_headers_), false);
  Buffer::OwnedImpl response_data("1234567890");
  response_decoder_->decodeData(response_data, false);

  router_->onDestroy();
  EXPECT_FALSE(callbacks_.streamInfo().filterState()->hasDataWithName("num_internal_redirects"));

  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("retry_or_shadow_abandoned")
                    .value());
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_failed_total")
                    .value());
}

// Regression test: when an upstream filter (e.g. the buffer filter) has already buffered all
// request data, the decoding buffer and the data argument to decodeData() are the same object.
// The buffer overflow check must not double-count the size in this case.
TEST_F(RouterTest, InternalRedirectNoDoubleCountWhenDecodingBufferIsData) {
  // Body is 15 bytes, limit is 20. Without the fix, the check would compute 15+15=30 > 20
  // and incorrectly mark the request as buffer-overflowed.
  Buffer::OwnedImpl body_data("fifteen_bytes!!");
  ASSERT_EQ(15, body_data.length());

  EXPECT_CALL(callbacks_.route_->route_entry_, requestBodyBufferLimit()).WillRepeatedly(Return(20));
  // Return a pointer to the SAME buffer to simulate the buffer filter having
  // already buffered the data into the shared decoding buffer.
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&body_data));
  EXPECT_CALL(callbacks_, addDecodedData(_, true));

  enableRedirects();
  sendRequest(false);

  EXPECT_CALL(callbacks_.dispatcher_, createTimer_);

  // Data should be buffered (not rejected) since 15 < 20.
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, router_->decodeData(body_data, true));

  // The redirect should proceed because the buffer did not overflow.
  EXPECT_EQ(0U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("retry_or_shadow_abandoned")
                    .value());

  router_->onDestroy();
}

TEST_F(RouterTest, CrossSchemeRedirectRejectedByPolicy) {
  enableRedirects();
  sendRequest();

  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(302)));

  redirect_headers_->setLocation("https://www.foo.com");

  EXPECT_CALL(callbacks_, recreateStream(_)).Times(0);

  response_decoder_->decodeHeaders(std::move(redirect_headers_), true);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_failed_total")
                    .value());
  EXPECT_EQ(1UL, stats_store_.counter("test.passthrough_internal_redirect_unsafe_scheme").value());
}

TEST_F(RouterTest, InternalRedirectRejectedByPredicate) {
  enableRedirects();
  sendRequest();

  redirect_headers_->setLocation("http://www.foo.com/some/path");

  auto mock_predicate = std::make_shared<NiceMock<MockInternalRedirectPredicate>>();

  EXPECT_CALL(callbacks_.downstream_callbacks_, clearRouteCache());
  EXPECT_CALL(callbacks_.route_->route_entry_.internal_redirect_policy_, predicates())
      .WillOnce(Return(std::vector<InternalRedirectPredicateSharedPtr>({mock_predicate})));
  EXPECT_CALL(*mock_predicate, acceptTargetRoute(_, _, _, _)).WillOnce(Return(false));
  ON_CALL(*mock_predicate, name()).WillByDefault(Return("mock_predicate"));
  const std::vector<Http::LowerCaseString> toCopy;
  EXPECT_CALL(callbacks_.route_->route_entry_.internal_redirect_policy_, responseHeadersToCopy())
      .WillOnce(ReturnRef(toCopy));
  EXPECT_CALL(callbacks_, recreateStream(_)).Times(0);

  response_decoder_->decodeHeaders(std::move(redirect_headers_), true);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_failed_total")
                    .value());
  EXPECT_EQ(1UL, stats_store_.counter("test.passthrough_internal_redirect_predicate").value());

  // Make sure the original host/path is preserved.
  EXPECT_EQ("host", default_request_headers_.getHostValue());
  EXPECT_EQ("/", default_request_headers_.getPathValue());
  // Make sure x-envoy-original-url is not set for unsuccessful redirect.
  EXPECT_EQ(nullptr, default_request_headers_.EnvoyOriginalUrl());
}

TEST_F(RouterTest, HttpInternalRedirectSucceeded) {
  enableRedirects(3);
  setNumPreviousRedirect(2);
  sendRequest();

  EXPECT_CALL(callbacks_.downstream_callbacks_, clearRouteCache());
  EXPECT_CALL(callbacks_, recreateStream(_)).WillOnce(Return(true));
  const std::vector<Http::LowerCaseString> toCopy;
  EXPECT_CALL(callbacks_.route_->route_entry_.internal_redirect_policy_, responseHeadersToCopy())
      .WillOnce(ReturnRef(toCopy));

  response_decoder_->decodeHeaders(std::move(redirect_headers_), false);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_succeeded_total")
                    .value());

  // In production, the HCM recreateStream would have called this.
  router_->onDestroy();
  EXPECT_EQ(3, callbacks_.streamInfo()
                   .filterState()
                   ->getDataMutable<StreamInfo::UInt32Accessor>("num_internal_redirects")
                   ->value());
}

TEST_F(RouterTest, HttpInternalRedirectMatchedToDirectResponseSucceeded) {
  NiceMock<MockDirectResponseEntry> direct_response;

  enableRedirects();
  sendRequest();
  EXPECT_CALL(callbacks_.downstream_callbacks_, clearRouteCache()).WillOnce([&]() -> void {
    // Direct message route should be matched after internal redirect
    EXPECT_CALL(*callbacks_.route_, routeEntry()).WillRepeatedly(Return(nullptr));
    EXPECT_CALL(*callbacks_.route_, directResponseEntry()).WillRepeatedly(Return(&direct_response));
  });
  EXPECT_CALL(callbacks_, recreateStream(_)).WillOnce(Return(true));
  const std::vector<Http::LowerCaseString> toCopy;
  EXPECT_CALL(callbacks_.route_->route_entry_.internal_redirect_policy_, responseHeadersToCopy())
      .WillOnce(ReturnRef(toCopy));

  response_decoder_->decodeHeaders(std::move(redirect_headers_), false);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_succeeded_total")
                    .value());

  // In production, the HCM recreateStream would have called this.
  router_->onDestroy();
  EXPECT_EQ(1, callbacks_.streamInfo()
                   .filterState()
                   ->getDataMutable<StreamInfo::UInt32Accessor>("num_internal_redirects")
                   ->value());
}

TEST_F(RouterTest, InternalRedirectStripsFragment) {
  enableRedirects();
  default_request_headers_.setForwardedProto("http");
  sendRequest();

  EXPECT_CALL(callbacks_.downstream_callbacks_, clearRouteCache());
  EXPECT_CALL(callbacks_, recreateStream(_)).WillOnce(Return(true));
  Http::ResponseHeaderMapPtr redirect_headers{new Http::TestResponseHeaderMapImpl{
      {":status", "302"}, {"location", "http://www.foo.com/#fragment"}}};
  const std::vector<Http::LowerCaseString> toCopy;
  EXPECT_CALL(callbacks_.route_->route_entry_.internal_redirect_policy_, responseHeadersToCopy())
      .WillOnce(ReturnRef(toCopy));

  response_decoder_->decodeHeaders(std::move(redirect_headers), false);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_succeeded_total")
                    .value());

  // In production, the HCM recreateStream would have called this.
  router_->onDestroy();
  EXPECT_EQ("/", default_request_headers_.getPathValue());
}

TEST_F(RouterTest, InternalRedirectKeepsFragmentWithOveride) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.http_reject_path_with_fragment", "false"}});
  enableRedirects();
  default_request_headers_.setForwardedProto("http");
  sendRequest();

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(302)));

  EXPECT_CALL(callbacks_.downstream_callbacks_, clearRouteCache());
  EXPECT_CALL(callbacks_, recreateStream(_)).WillOnce(Return(true));
  const std::vector<Http::LowerCaseString> toCopy;
  EXPECT_CALL(callbacks_.route_->route_entry_.internal_redirect_policy_, responseHeadersToCopy())
      .WillOnce(ReturnRef(toCopy));
  Http::ResponseHeaderMapPtr redirect_headers{new Http::TestResponseHeaderMapImpl{
      {":status", "302"}, {"location", "http://www.foo.com/#fragment"}}};
  response_decoder_->decodeHeaders(std::move(redirect_headers), false);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_succeeded_total")
                    .value());

  // In production, the HCM recreateStream would have called this.
  router_->onDestroy();
  EXPECT_EQ("/#fragment", default_request_headers_.getPathValue());
}

TEST_F(RouterTest, HttpsInternalRedirectSucceeded) {
  auto ssl_connection = std::make_shared<Ssl::MockConnectionInfo>();
  enableRedirects(3);
  setNumPreviousRedirect(1);
  default_request_headers_.setScheme("https");

  sendRequest();

  redirect_headers_->setLocation("https://www.foo.com");
  EXPECT_CALL(connection_, ssl()).WillOnce(Return(ssl_connection));
  EXPECT_CALL(callbacks_.downstream_callbacks_, clearRouteCache());
  EXPECT_CALL(callbacks_, recreateStream(_)).WillOnce(Return(true));
  const std::vector<Http::LowerCaseString> toCopy;
  EXPECT_CALL(callbacks_.route_->route_entry_.internal_redirect_policy_, responseHeadersToCopy())
      .WillOnce(ReturnRef(toCopy));
  response_decoder_->decodeHeaders(std::move(redirect_headers_), false);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_succeeded_total")
                    .value());

  // In production, the HCM recreateStream would have called this.
  router_->onDestroy();
}

TEST_F(RouterTest, CrossSchemeRedirectAllowedByPolicy) {
  auto ssl_connection = std::make_shared<Ssl::MockConnectionInfo>();
  enableRedirects();
  default_request_headers_.setScheme("https");

  sendRequest();

  redirect_headers_->setLocation("http://www.foo.com");
  EXPECT_CALL(connection_, ssl()).WillOnce(Return(ssl_connection));
  EXPECT_CALL(callbacks_.route_->route_entry_.internal_redirect_policy_,
              isCrossSchemeRedirectAllowed())
      .WillOnce(Return(true));
  EXPECT_CALL(callbacks_.downstream_callbacks_, clearRouteCache());
  EXPECT_CALL(callbacks_, recreateStream(_)).WillOnce(Return(true));
  const std::vector<Http::LowerCaseString> toCopy;
  EXPECT_CALL(callbacks_.route_->route_entry_.internal_redirect_policy_, responseHeadersToCopy())
      .WillOnce(ReturnRef(toCopy));
  response_decoder_->decodeHeaders(std::move(redirect_headers_), false);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_succeeded_total")
                    .value());

  // In production, the HCM recreateStream would have called this.
  router_->onDestroy();
}

TEST_F(RouterTest, ResponseHeadersTCopyCopiesHeadersOrClears) {
  enableRedirects();
  default_request_headers_.setCopy(Http::LowerCaseString("x-to-clear"), "value");

  sendRequest();

  redirect_headers_->setCopy(Http::LowerCaseString("x-to-copy"), "bar");

  std::vector<Http::LowerCaseString> toCopy;
  toCopy.emplace_back("x-to-clear");
  toCopy.emplace_back("x-to-copy");
  EXPECT_CALL(callbacks_.route_->route_entry_.internal_redirect_policy_, responseHeadersToCopy())
      .WillOnce(ReturnRef(toCopy));
  EXPECT_CALL(callbacks_.downstream_callbacks_, clearRouteCache());
  EXPECT_CALL(callbacks_, recreateStream(_)).WillOnce(Return(true));
  response_decoder_->decodeHeaders(std::move(redirect_headers_), false);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_succeeded_total")
                    .value());

  // In production, the HCM recreateStream would have called this.
  router_->onDestroy();
  EXPECT_TRUE(default_request_headers_.get(Http::LowerCaseString("x-to-clear")).empty());
  auto copyResult = default_request_headers_.get(Http::LowerCaseString("x-to-copy"));
  EXPECT_FALSE(copyResult.empty());
  EXPECT_EQ(1, copyResult.size());
  EXPECT_EQ("bar", copyResult[0]->value().getStringView());
}

namespace {

std::shared_ptr<ShadowPolicyImpl>
makeShadowPolicy(std::string cluster = "", std::string cluster_header = "",
                 std::optional<std::string> runtime_key = std::nullopt,
                 std::optional<envoy::type::v3::FractionalPercent> default_value = std::nullopt,
                 bool trace_sampled = true,
                 std::vector<envoy::config::common::mutation_rules::v3::HeaderMutation>
                     request_headers_mutations = {},
                 std::string host_rewrite_literal = "") {
  envoy::config::route::v3::RouteAction::RequestMirrorPolicy policy;
  policy.set_cluster(cluster);
  policy.set_cluster_header(cluster_header);
  if (runtime_key.has_value()) {
    policy.mutable_runtime_fraction()->set_runtime_key(runtime_key.value());
  }
  if (default_value.has_value()) {
    *policy.mutable_runtime_fraction()->mutable_default_value() = default_value.value();
  }
  policy.mutable_trace_sampled()->set_value(trace_sampled);

  // Add HeaderMutation objects directly
  for (const auto& mutation : request_headers_mutations) {
    *policy.add_request_headers_mutations() = mutation;
  }

  if (!host_rewrite_literal.empty()) {
    policy.set_host_rewrite_literal(host_rewrite_literal);
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> factory_context;
  return THROW_OR_RETURN_VALUE(ShadowPolicyImpl::create(policy, factory_context),
                               std::shared_ptr<ShadowPolicyImpl>);
}

std::shared_ptr<ShadowPolicyImpl>
makeShadowPolicyWithStats(Server::Configuration::MockServerFactoryContext& factory_context,
                          std::string cluster, std::string cluster_header,
                          std::string runtime_key) {
  envoy::config::route::v3::RouteAction::RequestMirrorPolicy policy;
  policy.set_cluster(cluster);
  policy.set_cluster_header(cluster_header);
  policy.mutable_runtime_fraction()->set_runtime_key(runtime_key);
  policy.set_stat_prefix("test_mirror");
  return THROW_OR_RETURN_VALUE(ShadowPolicyImpl::create(policy, factory_context),
                               std::shared_ptr<ShadowPolicyImpl>);
}

} // namespace

class RouterShadowingTest : public RouterTest, public testing::WithParamInterface<bool> {
public:
  RouterShadowingTest() : streaming_shadow_(GetParam()) {
    // Add default mock for requestBodyBufferLimit which is called during router initialization.
    EXPECT_CALL(callbacks_.route_->route_entry_, requestBodyBufferLimit())
        .WillRepeatedly(Return(std::numeric_limits<uint64_t>::max()));
    // Recreate router filter so it latches the correct value of streaming shadow.
    router_ = std::make_unique<RouterTestFilter>(config_, config_->default_stats_);
    router_->setDecoderFilterCallbacks(callbacks_);
    router_->downstream_connection_.stream_info_.downstream_connection_info_provider_
        ->setLocalAddress(host_address_);
    router_->downstream_connection_.stream_info_.downstream_connection_info_provider_
        ->setRemoteAddress(Network::Utility::parseInternetAddressAndPortNoThrow("1.2.3.4:80"));
  }

protected:
  bool streaming_shadow_;
  TestScopedRuntime scoped_runtime_;
};

INSTANTIATE_TEST_SUITE_P(StreamingShadow, RouterShadowingTest, Bool());

TEST_P(RouterShadowingTest, ShadowNoClusterHeaderInHeader) {
  ShadowPolicyPtr policy = makeShadowPolicy("", "some_header", "bar");
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .WillOnce(Return(true));

  expectResponseTimerCreate();
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  EXPECT_CALL(*shadow_writer_, streamingShadow_(_, _, _)).Times(0);
  router_->decodeHeaders(headers, false);

  Buffer::InstancePtr body_data(new Buffer::OwnedImpl("hello"));
  // With streaming shadows always enabled, we never call addDecodedData.
  EXPECT_CALL(callbacks_, addDecodedData(_, true)).Times(0);
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, router_->decodeData(*body_data, false));

  Http::TestRequestTrailerMapImpl trailers{{"some", "trailer"}};
  router_->decodeTrailers(trailers);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});

  EXPECT_CALL(*shadow_writer_, shadow_(_, _, _)).Times(0);
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
}

TEST_P(RouterShadowingTest, ShadowClusterNameEmptyInHeader) {
  ShadowPolicyPtr policy = makeShadowPolicy("", "some_header", "bar");
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .WillOnce(Return(true));

  expectResponseTimerCreate();
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.addCopy("some_header", "");
  EXPECT_CALL(*shadow_writer_, streamingShadow_(_, _, _)).Times(0);
  router_->decodeHeaders(headers, false);

  Buffer::InstancePtr body_data(new Buffer::OwnedImpl("hello"));
  // With streaming shadows always enabled, we never call addDecodedData.
  EXPECT_CALL(callbacks_, addDecodedData(_, true)).Times(0);
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, router_->decodeData(*body_data, false));

  Http::TestRequestTrailerMapImpl trailers{{"some", "trailer"}};
  router_->decodeTrailers(trailers);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(*shadow_writer_, shadow_(_, _, _)).Times(0);
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
}

TEST_P(RouterShadowingTest, StreamingShadow) {
  if (!streaming_shadow_) {
    GTEST_SKIP();
  }
  ShadowPolicyPtr policy = makeShadowPolicy("foo", "", "bar");
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  policy = makeShadowPolicy("fizz", "", "buzz", envoy::type::v3::FractionalPercent(), false);
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .WillOnce(Return(true));
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("buzz",
                     testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)), 43))
      .WillOnce(Return(true));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  NiceMock<Http::MockAsyncClient> foo_client;
  NiceMock<Http::MockAsyncClientOngoingRequest> foo_request(&foo_client);
  EXPECT_CALL(*shadow_writer_, streamingShadow_("foo", _, _))
      .WillOnce([&](const std::string&, Http::RequestHeaderMapPtr&,
                    const Http::AsyncClient::RequestOptions& options) {
        EXPECT_EQ(std::optional<std::chrono::milliseconds>(10), options.timeout);
        EXPECT_TRUE(options.sampled_.value());
        return &foo_request;
      });
  NiceMock<Http::MockAsyncClient> fizz_client;
  NiceMock<Http::MockAsyncClientOngoingRequest> fizz_request(&fizz_client);
  EXPECT_CALL(*shadow_writer_, streamingShadow_("fizz", _, _))
      .Times(1)
      .WillOnce([&](const std::string&, Http::RequestHeaderMapPtr&,
                    const Http::AsyncClient::RequestOptions& options) {
        EXPECT_EQ(std::optional<std::chrono::milliseconds>(10), options.timeout);
        EXPECT_FALSE(options.sampled_.value());
        return &fizz_request;
      });
  router_->decodeHeaders(headers, false);

  Buffer::InstancePtr body_data(new Buffer::OwnedImpl("hello"));
  EXPECT_CALL(callbacks_, addDecodedData(_, _)).Times(0);
  EXPECT_CALL(foo_request, sendData(BufferString("hello"), false));
  EXPECT_CALL(fizz_request, sendData(BufferString("hello"), false));
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, router_->decodeData(*body_data, false));

  Http::TestRequestTrailerMapImpl trailers{{"some", "trailer"}};
  EXPECT_CALL(callbacks_, decodingBuffer()).Times(0);
  EXPECT_CALL(foo_request, captureAndSendTrailers_(ContainsHeader("some", "trailer")));
  EXPECT_CALL(fizz_request, captureAndSendTrailers_(ContainsHeader("some", "trailer")));
  router_->decodeTrailers(trailers);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
}

TEST_P(RouterShadowingTest, NoShadowForConnect) {
  ShadowPolicyPtr policy = makeShadowPolicy("foo");
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setMethod("CONNECT");
  router_->decodeHeaders(headers, false);

  Buffer::InstancePtr body_data(new Buffer::OwnedImpl("hello"));
  EXPECT_CALL(callbacks_, addDecodedData(_, true)).Times(0);
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, router_->decodeData(*body_data, false));

  router_->onDestroy();
}

TEST_P(RouterShadowingTest, NoShadowWhenRequestRejectedImmediately) {
  ShadowPolicyPtr policy = makeShadowPolicy("foo", "", "bar");
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .WillOnce(Return(true));

  EXPECT_CALL(*shadow_writer_, streamingShadow_(_, _, _)).Times(0);
  EXPECT_CALL(*shadow_writer_, shadow_(_, _, _)).Times(0);
  EXPECT_CALL(callbacks_, sendLocalReply(Http::Code::ServiceUnavailable, _, _, _, _)).WillOnce([] {
  });
  EXPECT_CALL(encoder, encodeHeaders(_, true))
      .WillOnce([this](const Http::RequestHeaderMap&, bool) -> Http::Status {
        callbacks_.sendLocalReply(Http::Code::ServiceUnavailable, "", {}, std::nullopt,
                                  "rejected_immediately");
        Http::StreamFilterBase::LocalReplyData local_reply_data{
            Http::Code::ServiceUnavailable, std::nullopt, "rejected_immediately", false};
        router_->onLocalReply(local_reply_data);
        return Http::okStatus();
      });

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  router_->onDestroy();
}

TEST_P(RouterShadowingTest, ShadowRequestCarriesParentContext) {
  ShadowPolicyPtr policy = makeShadowPolicy("foo", "", "bar");
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .WillOnce(Return(true));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  NiceMock<Http::MockAsyncClient> foo_client;
  NiceMock<Http::MockAsyncClientOngoingRequest> foo_request(&foo_client);

  EXPECT_CALL(*shadow_writer_, streamingShadow_("foo", _, _))
      .WillOnce([&](const std::string&, Http::RequestHeaderMapPtr&,
                    const Http::AsyncClient::RequestOptions& options) {
        EXPECT_NE(options.parent_context.stream_info, nullptr);
        EXPECT_EQ(callbacks_.streamInfo().route(), options.parent_context.stream_info->route());
        return &foo_request;
      });

  router_->decodeHeaders(headers, false);

  EXPECT_CALL(foo_request, removeWatermarkCallbacks());
  EXPECT_CALL(foo_request, cancel());

  router_->onDestroy();
}

// The downstream request's dynamic ``envoy.lb`` metadata (request-level merged over
// connection-level) must be forwarded to the shadow stream so that subset load balancing can
// select the same host subset as the main request.
TEST_P(RouterShadowingTest, ShadowRequestInheritsDynamicMetadata) {
  ShadowPolicyPtr policy = makeShadowPolicy("foo", "", "bar");
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  setConnectionMetadata(R"EOF(
filter_metadata:
  envoy.lb:
    version: v1
    from_connection: "yes"
)EOF");
  setRequestMetadata({{"version", "v2"}});

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .WillOnce(Return(true));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  NiceMock<Http::MockAsyncClient> foo_client;
  NiceMock<Http::MockAsyncClientOngoingRequest> foo_request(&foo_client);

  EXPECT_CALL(*shadow_writer_, streamingShadow_("foo", _, _))
      .WillOnce([&](const std::string&, Http::RequestHeaderMapPtr&,
                    const Http::AsyncClient::RequestOptions& options) {
        const auto it =
            options.metadata.filter_metadata().find(Envoy::Config::MetadataFilters::get().ENVOY_LB);
        EXPECT_NE(it, options.metadata.filter_metadata().end());
        const auto& fields = it->second.fields();
        // Request-level value wins; connection-only value is preserved.
        EXPECT_THAT(fields, UnorderedElementsAre(IsStructString("version", "v2"),
                                                 IsStructString("from_connection", "yes")));
        return &foo_request;
      });

  router_->decodeHeaders(headers, false);

  EXPECT_CALL(foo_request, removeWatermarkCallbacks());
  EXPECT_CALL(foo_request, cancel());

  router_->onDestroy();
}

// With the guard disabled, the shadow stream receives no forwarded ``envoy.lb`` metadata.
TEST_P(RouterShadowingTest, ShadowRequestDoesNotInheritDynamicMetadataWhenDisabled) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.shadow_policy_inherit_dynamic_metadata", "false"}});
  ShadowPolicyPtr policy = makeShadowPolicy("foo", "", "bar");
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  setRequestMetadata({{"version", "v2"}});

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .WillOnce(Return(true));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  NiceMock<Http::MockAsyncClient> foo_client;
  NiceMock<Http::MockAsyncClientOngoingRequest> foo_request(&foo_client);

  EXPECT_CALL(*shadow_writer_, streamingShadow_("foo", _, _))
      .WillOnce([&](const std::string&, Http::RequestHeaderMapPtr&,
                    const Http::AsyncClient::RequestOptions& options) {
        EXPECT_TRUE(options.metadata.filter_metadata().empty());
        return &foo_request;
      });

  router_->decodeHeaders(headers, false);

  EXPECT_CALL(foo_request, removeWatermarkCallbacks());
  EXPECT_CALL(foo_request, cancel());

  router_->onDestroy();
}

// Connection-level ``envoy.lb`` metadata alone (no request-level) is still inherited.
TEST_P(RouterShadowingTest, ShadowRequestInheritsConnectionOnlyDynamicMetadata) {
  ShadowPolicyPtr policy = makeShadowPolicy("foo", "", "bar");
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  setConnectionMetadata(R"EOF(
filter_metadata:
  envoy.lb:
    version: v1
    from_connection: "yes"
)EOF");

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .WillOnce(Return(true));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  NiceMock<Http::MockAsyncClient> foo_client;
  NiceMock<Http::MockAsyncClientOngoingRequest> foo_request(&foo_client);

  EXPECT_CALL(*shadow_writer_, streamingShadow_("foo", _, _))
      .WillOnce([&](const std::string&, Http::RequestHeaderMapPtr&,
                    const Http::AsyncClient::RequestOptions& options) {
        const auto it =
            options.metadata.filter_metadata().find(Envoy::Config::MetadataFilters::get().ENVOY_LB);
        EXPECT_NE(it, options.metadata.filter_metadata().end());
        const auto& fields = it->second.fields();
        EXPECT_THAT(fields, UnorderedElementsAre(IsStructString("version", "v1"),
                                                 IsStructString("from_connection", "yes")));
        return &foo_request;
      });

  router_->decodeHeaders(headers, false);

  EXPECT_CALL(foo_request, removeWatermarkCallbacks());
  EXPECT_CALL(foo_request, cancel());

  router_->onDestroy();
}

// Every policy receives the same forwarded metadata. Guards the move-into-last-policy optimization:
// non-last policies must still see a full copy.
TEST_P(RouterShadowingTest, ShadowRequestForwardsDynamicMetadataToAllPolicies) {
  if (!streaming_shadow_) {
    GTEST_SKIP();
  }
  ShadowPolicyPtr policy = makeShadowPolicy("foo", "", "bar");
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  policy = makeShadowPolicy("fizz", "", "buzz");
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  setRequestMetadata({{"version", "v2"}});

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .WillOnce(Return(true));
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("buzz",
                     testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)), 43))
      .WillOnce(Return(true));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  NiceMock<Http::MockAsyncClient> foo_client;
  NiceMock<Http::MockAsyncClientOngoingRequest> foo_request(&foo_client);
  NiceMock<Http::MockAsyncClient> fizz_client;
  NiceMock<Http::MockAsyncClientOngoingRequest> fizz_request(&fizz_client);

  auto expect_metadata = [](const Http::AsyncClient::RequestOptions& options) {
    const auto it =
        options.metadata.filter_metadata().find(Envoy::Config::MetadataFilters::get().ENVOY_LB);
    EXPECT_NE(it, options.metadata.filter_metadata().end());
    EXPECT_THAT(it->second.fields(), Contains(IsStructString("version", "v2")));
  };

  EXPECT_CALL(*shadow_writer_, streamingShadow_("foo", _, _))
      .WillOnce([&](const std::string&, Http::RequestHeaderMapPtr&,
                    const Http::AsyncClient::RequestOptions& options) {
        expect_metadata(options);
        return &foo_request;
      });
  EXPECT_CALL(*shadow_writer_, streamingShadow_("fizz", _, _))
      .WillOnce([&](const std::string&, Http::RequestHeaderMapPtr&,
                    const Http::AsyncClient::RequestOptions& options) {
        expect_metadata(options);
        return &fizz_request;
      });

  router_->decodeHeaders(headers, false);

  EXPECT_CALL(foo_request, removeWatermarkCallbacks());
  EXPECT_CALL(foo_request, cancel());
  EXPECT_CALL(fizz_request, removeWatermarkCallbacks());
  EXPECT_CALL(fizz_request, cancel());

  router_->onDestroy();
}

TEST_P(RouterShadowingTest, ShadowStatsSampledAndPassedToWriter) {
  std::shared_ptr<ShadowPolicyImpl> policy =
      makeShadowPolicyWithStats(factory_context_, "foo", "", "bar");
  ASSERT_NE(nullptr, policy->stats());
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .WillOnce(Return(true));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  NiceMock<Http::MockAsyncClient> foo_client;
  NiceMock<Http::MockAsyncClientOngoingRequest> foo_request(&foo_client);
  EXPECT_CALL(*shadow_writer_, streamingShadow_("foo", _, _)).WillOnce(Return(&foo_request));

  router_->decodeHeaders(headers, false);
  EXPECT_EQ(policy->stats(), shadow_writer_->last_stats_);
  EXPECT_EQ(1U, factory_context_.store_.counterFromString("mirror.test_mirror.rq_sampled").value());
  EXPECT_EQ(0U,
            factory_context_.store_.counterFromString("mirror.test_mirror.rq_no_cluster").value());

  EXPECT_CALL(foo_request, removeWatermarkCallbacks());
  EXPECT_CALL(foo_request, cancel());

  router_->onDestroy();
}

TEST_P(RouterShadowingTest, ShadowStatsNotSampled) {
  std::shared_ptr<ShadowPolicyImpl> policy =
      makeShadowPolicyWithStats(factory_context_, "foo", "", "bar");
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .WillOnce(Return(false));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  EXPECT_CALL(*shadow_writer_, streamingShadow_(_, _, _)).Times(0);

  router_->decodeHeaders(headers, false);
  EXPECT_EQ(0U, factory_context_.store_.counterFromString("mirror.test_mirror.rq_sampled").value());

  router_->onDestroy();
}

TEST_P(RouterShadowingTest, ShadowStatsNoClusterInHeader) {
  std::shared_ptr<ShadowPolicyImpl> policy =
      makeShadowPolicyWithStats(factory_context_, "", "some_header", "bar");
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .WillOnce(Return(true));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  EXPECT_CALL(*shadow_writer_, streamingShadow_(_, _, _)).Times(0);

  router_->decodeHeaders(headers, false);
  EXPECT_EQ(1U, factory_context_.store_.counterFromString("mirror.test_mirror.rq_sampled").value());
  EXPECT_EQ(1U,
            factory_context_.store_.counterFromString("mirror.test_mirror.rq_no_cluster").value());

  router_->onDestroy();
}

// A mirror selected for a request that gets a local reply is counted as sampled but never reaches
// the shadow writer.
TEST_P(RouterShadowingTest, ShadowStatsSkippedOnLocalReply) {
  std::shared_ptr<ShadowPolicyImpl> policy =
      makeShadowPolicyWithStats(factory_context_, "foo", "", "bar");
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .WillOnce(Return(true));

  EXPECT_CALL(*shadow_writer_, streamingShadow_(_, _, _)).Times(0);
  EXPECT_CALL(*shadow_writer_, shadow_(_, _, _)).Times(0);
  EXPECT_CALL(callbacks_, sendLocalReply(Http::Code::ServiceUnavailable, _, _, _, _)).WillOnce([] {
  });
  EXPECT_CALL(encoder, encodeHeaders(_, true))
      .WillOnce([this](const Http::RequestHeaderMap&, bool) -> Http::Status {
        callbacks_.sendLocalReply(Http::Code::ServiceUnavailable, "", {}, std::nullopt,
                                  "rejected_immediately");
        Http::StreamFilterBase::LocalReplyData local_reply_data{
            Http::Code::ServiceUnavailable, std::nullopt, "rejected_immediately", false};
        router_->onLocalReply(local_reply_data);
        return Http::okStatus();
      });

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U, factory_context_.store_.counterFromString("mirror.test_mirror.rq_sampled").value());
  EXPECT_EQ(0U,
            factory_context_.store_.counterFromString("mirror.test_mirror.rq_no_cluster").value());

  router_->onDestroy();
}

TEST_P(RouterShadowingTest, ShadowRetryPolicyAndTimeout) {
  envoy::config::route::v3::RouteAction::RequestMirrorPolicy config;
  config.set_cluster("foo");
  config.mutable_runtime_fraction()->set_runtime_key("bar");
  config.mutable_retry_policy()->set_retry_on("5xx");
  config.mutable_retry_policy()->mutable_num_retries()->set_value(2);
  config.mutable_timeout()->set_seconds(3);
  std::shared_ptr<ShadowPolicyImpl> policy = THROW_OR_RETURN_VALUE(
      ShadowPolicyImpl::create(config, factory_context_), std::shared_ptr<ShadowPolicyImpl>);
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  callbacks_.route_->route_entry_.shadow_policies_.push_back(makeShadowPolicy("fizz", "", "bar"));
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .Times(2)
      .WillRepeatedly(Return(true));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  NiceMock<Http::MockAsyncClient> client;
  NiceMock<Http::MockAsyncClientOngoingRequest> foo_request(&client);
  NiceMock<Http::MockAsyncClientOngoingRequest> fizz_request(&client);
  EXPECT_CALL(*shadow_writer_, streamingShadow_("foo", _, _))
      .WillOnce([&](const std::string&, Http::RequestHeaderMapPtr& shadow_headers,
                    const Http::AsyncClient::RequestOptions& options) {
        EXPECT_EQ(std::chrono::milliseconds(3000), options.timeout);
        EXPECT_EQ(nullptr, shadow_headers->EnvoyExpectedRequestTimeoutMs());
        EXPECT_EQ(policy->retryPolicy(), options.parsed_retry_policy);
        EXPECT_EQ(2U, options.parsed_retry_policy->numRetries());
        EXPECT_TRUE(options.buffer_body_for_retry);
        return &foo_request;
      });
  // A mirror without its own retry policy and timeout keeps the primary request timeout and is
  // not retried.
  EXPECT_CALL(*shadow_writer_, streamingShadow_("fizz", _, _))
      .WillOnce([&](const std::string&, Http::RequestHeaderMapPtr& shadow_headers,
                    const Http::AsyncClient::RequestOptions& options) {
        EXPECT_EQ(std::chrono::milliseconds(10), options.timeout);
        EXPECT_EQ("10", shadow_headers->getEnvoyExpectedRequestTimeoutMsValue());
        EXPECT_EQ(nullptr, options.parsed_retry_policy);
        EXPECT_FALSE(options.retry_policy.has_value());
        EXPECT_FALSE(options.buffer_body_for_retry);
        return &fizz_request;
      });

  router_->decodeHeaders(headers, false);

  EXPECT_CALL(foo_request, removeWatermarkCallbacks());
  EXPECT_CALL(foo_request, cancel());
  EXPECT_CALL(fizz_request, removeWatermarkCallbacks());
  EXPECT_CALL(fizz_request, cancel());
  router_->onDestroy();
}

// With respect_expected_rq_timeout, the router keeps the timeout headers of the primary request,
// which the mirror router would honor. A mirror with its own timeout or retry policy does not get
// them, so that the per try timeout of the primary request does not bound all its attempts.
TEST_P(RouterShadowingTest, ShadowTimeoutDropsPrimaryTimeoutHeaders) {
  shadow_writer_ = new MockShadowWriter();
  config_ = std::make_shared<FilterConfig>(
      factory_context_, *stats_store_.rootScope(), pool_.add("test"), *stats_store_.rootScope(),
      cm_, runtime_, random_, ShadowWriterPtr{shadow_writer_}, true, false, false,
      true /* respect_expected_rq_timeout */, false, false, false,
      Protobuf::RepeatedPtrField<std::string>{}, test_time_.timeSystem(), http_context_,
      router_context_);
  router_ = std::make_unique<RouterTestFilter>(config_, config_->default_stats_);
  router_->setDecoderFilterCallbacks(callbacks_);
  router_->downstream_connection_.stream_info_.downstream_connection_info_provider_
      ->setLocalAddress(host_address_);
  router_->downstream_connection_.stream_info_.downstream_connection_info_provider_
      ->setRemoteAddress(Network::Utility::parseInternetAddressAndPortNoThrow("1.2.3.4:80"));

  envoy::config::route::v3::RouteAction::RequestMirrorPolicy config;
  config.set_cluster("foo");
  config.mutable_runtime_fraction()->set_runtime_key("bar");
  config.mutable_timeout()->set_seconds(3);
  callbacks_.route_->route_entry_.shadow_policies_.push_back(THROW_OR_RETURN_VALUE(
      ShadowPolicyImpl::create(config, factory_context_), std::shared_ptr<ShadowPolicyImpl>));
  envoy::config::route::v3::RouteAction::RequestMirrorPolicy retry_config;
  retry_config.set_cluster("baz");
  retry_config.mutable_runtime_fraction()->set_runtime_key("bar");
  retry_config.mutable_retry_policy()->set_retry_on("5xx");
  callbacks_.route_->route_entry_.shadow_policies_.push_back(THROW_OR_RETURN_VALUE(
      ShadowPolicyImpl::create(retry_config, factory_context_), std::shared_ptr<ShadowPolicyImpl>));
  callbacks_.route_->route_entry_.shadow_policies_.push_back(makeShadowPolicy("fizz", "", "bar"));
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .Times(3)
      .WillRepeatedly(Return(true));
  // The primary request has a global timeout of 50ms and a per try timeout of 20ms, so its
  // x-envoy-expected-rq-timeout-ms header is rewritten to 20.
  Http::TestRequestHeaderMapImpl headers{{"x-envoy-expected-rq-timeout-ms", "50"},
                                         {"x-envoy-upstream-rq-timeout-ms", "60"},
                                         {"x-envoy-upstream-rq-per-try-timeout-ms", "20"}};
  HttpTestUtility::addDefaultHeaders(headers);
  NiceMock<Http::MockAsyncClient> client;
  NiceMock<Http::MockAsyncClientOngoingRequest> foo_request(&client);
  NiceMock<Http::MockAsyncClientOngoingRequest> baz_request(&client);
  NiceMock<Http::MockAsyncClientOngoingRequest> fizz_request(&client);
  EXPECT_CALL(*shadow_writer_, streamingShadow_("foo", _, _))
      .WillOnce([&](const std::string&, Http::RequestHeaderMapPtr& shadow_headers,
                    const Http::AsyncClient::RequestOptions& options) {
        EXPECT_EQ(std::chrono::milliseconds(3000), options.timeout);
        EXPECT_EQ(nullptr, shadow_headers->EnvoyExpectedRequestTimeoutMs());
        EXPECT_EQ(nullptr, shadow_headers->EnvoyUpstreamRequestTimeoutMs());
        return &foo_request;
      });
  // A mirror with a retry policy and no timeout keeps the global timeout of the primary request
  // for all its attempts.
  EXPECT_CALL(*shadow_writer_, streamingShadow_("baz", _, _))
      .WillOnce([&](const std::string&, Http::RequestHeaderMapPtr& shadow_headers,
                    const Http::AsyncClient::RequestOptions& options) {
        EXPECT_EQ(std::chrono::milliseconds(50), options.timeout);
        EXPECT_EQ(nullptr, shadow_headers->EnvoyExpectedRequestTimeoutMs());
        EXPECT_EQ(nullptr, shadow_headers->EnvoyUpstreamRequestTimeoutMs());
        return &baz_request;
      });
  EXPECT_CALL(*shadow_writer_, streamingShadow_("fizz", _, _))
      .WillOnce([&](const std::string&, Http::RequestHeaderMapPtr& shadow_headers,
                    const Http::AsyncClient::RequestOptions& options) {
        EXPECT_EQ(std::chrono::milliseconds(50), options.timeout);
        EXPECT_EQ("20", shadow_headers->getEnvoyExpectedRequestTimeoutMsValue());
        EXPECT_EQ("60", shadow_headers->getEnvoyUpstreamRequestTimeoutMsValue());
        return &fizz_request;
      });

  router_->decodeHeaders(headers, false);

  EXPECT_CALL(foo_request, removeWatermarkCallbacks());
  EXPECT_CALL(foo_request, cancel());
  EXPECT_CALL(baz_request, removeWatermarkCallbacks());
  EXPECT_CALL(baz_request, cancel());
  EXPECT_CALL(fizz_request, removeWatermarkCallbacks());
  EXPECT_CALL(fizz_request, cancel());
  router_->onDestroy();
}

// A header-only mirror with a retry policy has no body to buffer. A timeout of 0 disables the
// mirror timeout and still drops the timeout headers of the primary request, while the header
// mutations of the mirror can set them.
TEST_P(RouterShadowingTest, ShadowHeaderOnlyZeroTimeoutAndTimeoutHeaderMutation) {
  shadow_writer_ = new MockShadowWriter();
  config_ = std::make_shared<FilterConfig>(
      factory_context_, *stats_store_.rootScope(), pool_.add("test"), *stats_store_.rootScope(),
      cm_, runtime_, random_, ShadowWriterPtr{shadow_writer_}, true, false, false,
      true /* respect_expected_rq_timeout */, false, false, false,
      Protobuf::RepeatedPtrField<std::string>{}, test_time_.timeSystem(), http_context_,
      router_context_);
  router_ = std::make_unique<RouterTestFilter>(config_, config_->default_stats_);
  router_->setDecoderFilterCallbacks(callbacks_);
  router_->downstream_connection_.stream_info_.downstream_connection_info_provider_
      ->setLocalAddress(host_address_);
  router_->downstream_connection_.stream_info_.downstream_connection_info_provider_
      ->setRemoteAddress(Network::Utility::parseInternetAddressAndPortNoThrow("1.2.3.4:80"));

  envoy::config::route::v3::RouteAction::RequestMirrorPolicy config;
  config.set_cluster("foo");
  config.mutable_runtime_fraction()->set_runtime_key("bar");
  config.mutable_retry_policy()->set_retry_on("5xx");
  config.mutable_timeout()->set_seconds(0);
  callbacks_.route_->route_entry_.shadow_policies_.push_back(THROW_OR_RETURN_VALUE(
      ShadowPolicyImpl::create(config, factory_context_), std::shared_ptr<ShadowPolicyImpl>));
  envoy::config::route::v3::RouteAction::RequestMirrorPolicy mutation_config;
  mutation_config.set_cluster("baz");
  mutation_config.mutable_runtime_fraction()->set_runtime_key("bar");
  mutation_config.mutable_retry_policy()->set_retry_on("5xx");
  TestUtility::loadFromYaml(R"EOF(
append:
  header:
    key: "x-envoy-upstream-rq-timeout-ms"
    value: "500"
  append_action: "OVERWRITE_IF_EXISTS_OR_ADD"
)EOF",
                            *mutation_config.add_request_headers_mutations());
  callbacks_.route_->route_entry_.shadow_policies_.push_back(
      THROW_OR_RETURN_VALUE(ShadowPolicyImpl::create(mutation_config, factory_context_),
                            std::shared_ptr<ShadowPolicyImpl>));
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .Times(2)
      .WillRepeatedly(Return(true));
  Http::TestRequestHeaderMapImpl headers{{"x-envoy-expected-rq-timeout-ms", "50"},
                                         {"x-envoy-upstream-rq-timeout-ms", "60"}};
  HttpTestUtility::addDefaultHeaders(headers);
  EXPECT_CALL(*shadow_writer_, shadow_("foo", _, _))
      .WillOnce([&](const std::string&, Http::RequestMessagePtr& request,
                    const Http::AsyncClient::RequestOptions& options) {
        EXPECT_EQ(std::chrono::milliseconds(0), options.timeout);
        EXPECT_EQ(nullptr, request->headers().EnvoyExpectedRequestTimeoutMs());
        EXPECT_EQ(nullptr, request->headers().EnvoyUpstreamRequestTimeoutMs());
        EXPECT_NE(nullptr, options.parsed_retry_policy);
        EXPECT_FALSE(options.buffer_body_for_retry);
      });
  EXPECT_CALL(*shadow_writer_, shadow_("baz", _, _))
      .WillOnce([&](const std::string&, Http::RequestMessagePtr& request,
                    const Http::AsyncClient::RequestOptions& options) {
        EXPECT_EQ(std::chrono::milliseconds(50), options.timeout);
        EXPECT_EQ(nullptr, request->headers().EnvoyExpectedRequestTimeoutMs());
        EXPECT_EQ("500", request->headers().getEnvoyUpstreamRequestTimeoutMsValue());
        EXPECT_FALSE(options.buffer_body_for_retry);
      });

  router_->decodeHeaders(headers, true);
  router_->onDestroy();
}

TEST_P(RouterShadowingTest, ShadowWithHeaderManipulation) {
  const std::vector<std::string> mutation_yamls = {
      R"EOF(
append:
  header:
    key: "x-mirror-test"
    value: "mirror-value"
  append_action: "OVERWRITE_IF_EXISTS_OR_ADD"
)EOF",
      R"EOF(
append:
  header:
    key: "x-mirror-static"
    value: "static-value"
  append_action: "APPEND_IF_EXISTS_OR_ADD"
)EOF",
      R"EOF(
remove: "x-sensitive-header"
)EOF",
      R"EOF(
remove: "authorization"
)EOF"};

  std::vector<envoy::config::common::mutation_rules::v3::HeaderMutation> mutations;
  for (const auto& yaml : mutation_yamls) {
    envoy::config::common::mutation_rules::v3::HeaderMutation mutation;
    TestUtility::loadFromYaml(yaml, mutation);
    mutations.push_back(mutation);
  }

  ShadowPolicyPtr policy = makeShadowPolicy("foo", "", "bar", std::nullopt, true, mutations);
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .WillOnce(Return(true));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setCopy(Http::LowerCaseString("x-sensitive-header"), "secret");
  headers.setCopy(Http::LowerCaseString("authorization"), "Bearer token123");

  NiceMock<Http::MockAsyncClient> foo_client;
  NiceMock<Http::MockAsyncClientOngoingRequest> foo_request(&foo_client);

  EXPECT_CALL(*shadow_writer_, streamingShadow_("foo", _, _))
      .WillOnce([&](const std::string&, Http::RequestHeaderMapPtr& shadow_headers,
                    const Http::AsyncClient::RequestOptions&) {
        // Verify headers were added
        EXPECT_EQ("mirror-value", shadow_headers->get(Http::LowerCaseString("x-mirror-test"))[0]
                                      ->value()
                                      .getStringView());
        EXPECT_EQ("static-value", shadow_headers->get(Http::LowerCaseString("x-mirror-static"))[0]
                                      ->value()
                                      .getStringView());

        // Verify headers were removed
        EXPECT_TRUE(shadow_headers->get(Http::LowerCaseString("x-sensitive-header")).empty());
        EXPECT_TRUE(shadow_headers->get(Http::LowerCaseString("authorization")).empty());

        return &foo_request;
      });

  router_->decodeHeaders(headers, false);

  Buffer::InstancePtr body_data(new Buffer::OwnedImpl("hello"));
  EXPECT_CALL(callbacks_, addDecodedData(_, true)).Times(0);
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, router_->decodeData(*body_data, true));

  response_decoder->decodeHeaders(std::make_unique<Http::TestResponseHeaderMapImpl>(
                                      Http::TestResponseHeaderMapImpl{{":status", "200"}}),
                                  true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));

  router_->onDestroy();
}

TEST_P(RouterShadowingTest, ShadowWithMixedMutationsAndHostRewrite) {
  const std::vector<std::string> mutation_yamls = {
      R"EOF(
append:
  header:
    key: "x-test-env"
    value: "shadow"
  append_action: "APPEND_IF_EXISTS_OR_ADD"
)EOF",
      R"EOF(
append:
  header:
    key: "x-shadow-id"
    value: "12345"
  append_action: "APPEND_IF_EXISTS_OR_ADD"
)EOF",
      R"EOF(
remove: "x-remove-me"
)EOF"};

  std::vector<envoy::config::common::mutation_rules::v3::HeaderMutation> mutations;
  for (const auto& yaml : mutation_yamls) {
    envoy::config::common::mutation_rules::v3::HeaderMutation mutation;
    TestUtility::loadFromYaml(yaml, mutation);
    mutations.push_back(mutation);
  }

  ShadowPolicyPtr policy =
      makeShadowPolicy("foo", "", "bar", std::nullopt, true, mutations, "shadow-host.example.com");
  callbacks_.route_->route_entry_.shadow_policies_.push_back(policy);
  ON_CALL(callbacks_, streamId()).WillByDefault(Return(43));

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("bar", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)),
                     43))
      .WillOnce(Return(true));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setCopy(Http::LowerCaseString("x-remove-me"), "should-be-removed");

  NiceMock<Http::MockAsyncClient> foo_client;
  NiceMock<Http::MockAsyncClientOngoingRequest> foo_request(&foo_client);

  EXPECT_CALL(*shadow_writer_, streamingShadow_("foo", _, _))
      .WillOnce([&](const std::string&, Http::RequestHeaderMapPtr& shadow_headers,
                    const Http::AsyncClient::RequestOptions&) {
        // Verify header mutations
        EXPECT_EQ(
            "shadow",
            shadow_headers->get(Http::LowerCaseString("x-test-env"))[0]->value().getStringView());
        EXPECT_EQ(
            "12345",
            shadow_headers->get(Http::LowerCaseString("x-shadow-id"))[0]->value().getStringView());
        EXPECT_TRUE(shadow_headers->get(Http::LowerCaseString("x-remove-me")).empty());

        // Verify host was rewritten
        EXPECT_EQ("shadow-host.example.com", shadow_headers->getHostValue());

        return &foo_request;
      });

  router_->decodeHeaders(headers, false);

  Buffer::InstancePtr body_data(new Buffer::OwnedImpl("hello"));
  EXPECT_CALL(callbacks_, addDecodedData(_, true)).Times(0);
  EXPECT_EQ(Http::FilterDataStatus::StopIterationNoBuffer, router_->decodeData(*body_data, true));

  response_decoder->decodeHeaders(std::make_unique<Http::TestResponseHeaderMapImpl>(
                                      Http::TestResponseHeaderMapImpl{{":status", "200"}}),
                                  true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));

  router_->onDestroy();
}

TEST_F(RouterTest, AltStatName) {
  // Also test no upstream timeout here.
  EXPECT_CALL(callbacks_.route_->route_entry_, timeout())
      .WillOnce(Return(std::chrono::milliseconds(0)));
  EXPECT_CALL(callbacks_.dispatcher_, createTimer_(_)).Times(0);

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-alt-stat-name", "alt_stat"},
                                         {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_, putResponseTime(_));

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"},
                                          {"x-envoy-upstream-canary", "true"},
                                          {"x-envoy-virtual-cluster", "hello"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));

  EXPECT_EQ(1U,
            stats_store_.counter("vhost.fake_vhost.vcluster.fake_virtual_cluster.upstream_rq_200")
                .value());
  EXPECT_EQ(1U,
            cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("canary.upstream_rq_200")
                .value());
  EXPECT_EQ(
      1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("alt_stat.upstream_rq_200")
              .value());
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("alt_stat.zone.zone_name.to_az.upstream_rq_200")
                    .value());
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("alt_stat.zone.zone_name.to_az.upstream_rq_200")
                    .value());
}

TEST_F(RouterTest, Redirect) {
  MockDirectResponseEntry direct_response;
  EXPECT_CALL(direct_response, newUri(_, _)).WillOnce(Return("hello"));
  EXPECT_CALL(direct_response, rewritePathHeader(_, _));
  EXPECT_CALL(direct_response, responseCode()).WillRepeatedly(Return(Http::Code::MovedPermanently));
  EXPECT_CALL(direct_response, formatBody(_, _, _, _)).WillOnce(Return(EMPTY_STRING));
  EXPECT_CALL(direct_response, responseContentType()).WillRepeatedly(Return(absl::string_view{}));
  EXPECT_CALL(direct_response, finalizeResponseHeaders(_, _, _));
  EXPECT_CALL(*callbacks_.route_, directResponseEntry()).WillRepeatedly(Return(&direct_response));

  Http::TestResponseHeaderMapImpl response_headers{{":status", "301"}, {"location", "hello"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_FALSE(callbacks_.stream_info_.attemptCount().has_value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
}

TEST_F(RouterTest, RedirectFound) {
  MockDirectResponseEntry direct_response;
  EXPECT_CALL(direct_response, newUri(_, _)).WillOnce(Return("hello"));
  EXPECT_CALL(direct_response, rewritePathHeader(_, _));
  EXPECT_CALL(direct_response, responseCode()).WillRepeatedly(Return(Http::Code::Found));
  EXPECT_CALL(direct_response, formatBody(_, _, _, _)).WillOnce(Return(EMPTY_STRING));
  EXPECT_CALL(direct_response, responseContentType()).WillRepeatedly(Return(absl::string_view{}));
  EXPECT_CALL(direct_response, finalizeResponseHeaders(_, _, _));
  EXPECT_CALL(*callbacks_.route_, directResponseEntry()).WillRepeatedly(Return(&direct_response));

  Http::TestResponseHeaderMapImpl response_headers{{":status", "302"}, {"location", "hello"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_FALSE(callbacks_.stream_info_.attemptCount().has_value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
}

TEST_F(RouterTest, DirectResponse) {
  NiceMock<MockDirectResponseEntry> direct_response;
  EXPECT_CALL(direct_response, responseCode()).WillRepeatedly(Return(Http::Code::OK));
  EXPECT_CALL(direct_response, formatBody(_, _, _, _)).WillRepeatedly(Return(EMPTY_STRING));
  EXPECT_CALL(*callbacks_.route_, directResponseEntry()).WillRepeatedly(Return(&direct_response));

  Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_FALSE(callbacks_.stream_info_.attemptCount().has_value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(1UL, router_->stats().rq_direct_response_.value());
}

TEST_F(RouterTest, DirectResponseWithBody) {
  NiceMock<MockDirectResponseEntry> direct_response;
  EXPECT_CALL(direct_response, responseCode()).WillRepeatedly(Return(Http::Code::OK));
  const std::string response_body("static response");
  EXPECT_CALL(direct_response, formatBody(_, _, _, _)).WillRepeatedly(Return(response_body));
  EXPECT_CALL(*callbacks_.route_, directResponseEntry()).WillRepeatedly(Return(&direct_response));

  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "200"}, {"content-length", "15"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_FALSE(callbacks_.stream_info_.attemptCount().has_value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(1UL, router_->stats().rq_direct_response_.value());
}

TEST_F(RouterTest, DirectResponseWithLocation) {
  NiceMock<MockDirectResponseEntry> direct_response;
  EXPECT_CALL(direct_response, newUri(_, _)).WillOnce(Return("http://host/"));
  EXPECT_CALL(direct_response, responseCode()).WillRepeatedly(Return(Http::Code::Created));
  EXPECT_CALL(direct_response, formatBody(_, _, _, _)).WillRepeatedly(Return(EMPTY_STRING));
  EXPECT_CALL(*callbacks_.route_, directResponseEntry()).WillRepeatedly(Return(&direct_response));

  Http::TestResponseHeaderMapImpl response_headers{{":status", "201"},
                                                   {"location", "http://host/"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_FALSE(callbacks_.stream_info_.attemptCount().has_value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(1UL, router_->stats().rq_direct_response_.value());
}

TEST_F(RouterTest, DirectResponseWithoutLocation) {
  NiceMock<MockDirectResponseEntry> direct_response;
  EXPECT_CALL(direct_response, newUri(_, _)).WillOnce(Return("http://host/"));
  EXPECT_CALL(direct_response, responseCode()).WillRepeatedly(Return(Http::Code::OK));
  EXPECT_CALL(direct_response, formatBody(_, _, _, _)).WillRepeatedly(Return(EMPTY_STRING));
  EXPECT_CALL(*callbacks_.route_, directResponseEntry()).WillRepeatedly(Return(&direct_response));

  Http::TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), true));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_FALSE(callbacks_.stream_info_.attemptCount().has_value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(1UL, router_->stats().rq_direct_response_.value());
}

// Verifies that when responseContentType() returns a non-empty string, the Content-Type header
// in the response is set to that value.
TEST_F(RouterTest, DirectResponseWithBodyFormatContentType) {
  NiceMock<MockDirectResponseEntry> direct_response;
  EXPECT_CALL(direct_response, responseCode()).WillRepeatedly(Return(Http::Code::OK));
  const std::string response_body("Hello");
  EXPECT_CALL(direct_response, formatBody(_, _, _, _)).WillRepeatedly(Return(response_body));
  EXPECT_CALL(direct_response, responseContentType()).WillRepeatedly(Return("text/html"));
  EXPECT_CALL(*callbacks_.route_, directResponseEntry()).WillRepeatedly(Return(&direct_response));

  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "200"}, {"content-length", "5"}, {"content-type", "text/html"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_FALSE(callbacks_.stream_info_.attemptCount().has_value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(1UL, router_->stats().rq_direct_response_.value());
}

// Verifies that when responseContentType() returns an empty string, the Content-Type header
// is NOT explicitly set by the router (falls back to default behavior).
TEST_F(RouterTest, DirectResponseWithBodyFormatNoContentType) {
  NiceMock<MockDirectResponseEntry> direct_response;
  EXPECT_CALL(direct_response, responseCode()).WillRepeatedly(Return(Http::Code::OK));
  const std::string response_body("Hello");
  EXPECT_CALL(direct_response, formatBody(_, _, _, _)).WillRepeatedly(Return(response_body));
  EXPECT_CALL(direct_response, responseContentType()).WillRepeatedly(Return(absl::string_view{}));
  EXPECT_CALL(*callbacks_.route_, directResponseEntry()).WillRepeatedly(Return(&direct_response));

  Http::TestResponseHeaderMapImpl response_headers{
      {":status", "200"}, {"content-length", "5"}, {"content-type", "text/plain"}};
  EXPECT_CALL(callbacks_, encodeHeaders_(HeaderMapEqualRef(&response_headers), false));
  EXPECT_CALL(callbacks_, encodeData(_, true));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  EXPECT_FALSE(callbacks_.stream_info_.attemptCount().has_value());
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(1UL, router_->stats().rq_direct_response_.value());
}

// Verifies that we propagate the upstream connection filter state to the upstream and downstream
// request filter state.
TEST_F(RouterTest, PropagatesUpstreamFilterState) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;

  // This pattern helps ensure that we're actually invoking the callback.
  bool filter_state_verified = false;
  router_->config().upstream_logs_.push_back(
      std::make_shared<TestAccessLog>([&](const auto& stream_info) {
        filter_state_verified =
            stream_info.upstreamInfo()->upstreamFilterState()->hasDataWithName("upstream data");
      }));

  upstream_stream_info_.filterState()->setData(
      "upstream data", std::make_unique<StreamInfo::UInt32AccessorImpl>(123),
      StreamInfo::FilterState::LifeSpan::Connection);
  expectResponseTimerCreate();
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  // NOLINTNEXTLINE: Silence null pointer access warning
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));

  EXPECT_TRUE(filter_state_verified);
  EXPECT_TRUE(callbacks_.streamInfo().upstreamInfo()->upstreamFilterState()->hasDataWithName(
      "upstream data"));
}

TEST_F(RouterTest, PropagatesShadowState) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  ON_CALL(callbacks_.stream_info_, isShadow()).WillByDefault(Return(true));

  // This pattern helps ensure that we're actually invoking the callback.
  bool shadow_state_verified = false;
  router_->config().upstream_logs_.push_back(std::make_shared<TestAccessLog>(
      [&](const auto& stream_info) { shadow_state_verified = stream_info.isShadow(); }));
  expectResponseTimerCreate();
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  ASSERT_THAT(response_decoder, NotNull());

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
  EXPECT_TRUE(shadow_state_verified);
}

TEST_F(RouterTest, UpstreamSSLConnection) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;

  std::string session_id = "D62A523A65695219D46FE1FFE285A4C371425ACE421B110B5B8D11D3EB4D5F0B";
  auto connection_info = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*connection_info, sessionId()).WillByDefault(ReturnRef(session_id));
  upstream_stream_info_.downstream_connection_info_provider_->setSslConnection(connection_info);

  expectResponseTimerCreate();
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage)
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));

  ASSERT_NE(nullptr, callbacks_.streamInfo().upstreamInfo()->upstreamSslConnection());
  EXPECT_EQ(session_id,
            callbacks_.streamInfo().upstreamInfo()->upstreamSslConnection()->sessionId());
  EXPECT_FALSE(callbacks_.streamInfo().upstreamInfo()->upstreamConnectionId().has_value());
  EXPECT_FALSE(callbacks_.streamInfo().upstreamInfo()->upstreamInterfaceName().has_value());
}

// Verify that upstream timing information is set into the StreamInfo after the upstream
// request completes.
TEST_F(RouterTest, UpstreamTimingSingleRequest) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  StreamInfo::StreamInfoImpl stream_info(test_time_.timeSystem(), nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain);
  ON_CALL(callbacks_, streamInfo()).WillByDefault(ReturnRef(stream_info));
  EXPECT_EQ(nullptr, stream_info.upstreamInfo());

  Http::TestRequestHeaderMapImpl headers{};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  test_time_.advanceTimeWait(std::chrono::milliseconds(32));
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage)
  response_decoder->decodeHeaders(std::move(response_headers), false);
  test_time_.advanceTimeWait(std::chrono::milliseconds(43));

  // Upstream timing data is now available live.
  ASSERT_NE(nullptr, stream_info.upstreamInfo());
  auto& upstream_timing = stream_info.upstreamInfo()->upstreamTiming();
  EXPECT_TRUE(upstream_timing.first_upstream_tx_byte_sent_.has_value());
  EXPECT_TRUE(upstream_timing.last_upstream_tx_byte_sent_.has_value());
  EXPECT_TRUE(upstream_timing.first_upstream_rx_byte_received_.has_value());
  EXPECT_FALSE(upstream_timing.last_upstream_rx_byte_received_.has_value());

  response_decoder->decodeData(data, true);

  // Now all these should be set.
  EXPECT_TRUE(upstream_timing.first_upstream_tx_byte_sent_.has_value());
  EXPECT_TRUE(upstream_timing.last_upstream_tx_byte_sent_.has_value());
  EXPECT_TRUE(upstream_timing.first_upstream_rx_byte_received_.has_value());
  EXPECT_TRUE(upstream_timing.last_upstream_rx_byte_received_.has_value());

  // Timings should match our sleep() calls.
  EXPECT_EQ(upstream_timing.last_upstream_rx_byte_received_.value() -
                upstream_timing.first_upstream_rx_byte_received_.value(),
            std::chrono::milliseconds(43));
  EXPECT_EQ(upstream_timing.last_upstream_tx_byte_sent_.value() -
                upstream_timing.first_upstream_tx_byte_sent_.value(),
            std::chrono::milliseconds(32));
  // Verify that first_upstream_rx_body_byte_received_ is set when response body arrives.
  EXPECT_TRUE(upstream_timing.first_upstream_rx_body_byte_received_.has_value());
}

// Verify that first upstream body timing is recorded correctly.
TEST_F(RouterTest, UpstreamFirstBodyTiming) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  StreamInfo::StreamInfoImpl stream_info(test_time_.timeSystem(), nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain);
  ON_CALL(callbacks_, streamInfo()).WillByDefault(ReturnRef(stream_info));

  Http::TestRequestHeaderMapImpl headers{};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  test_time_.advanceTimeWait(std::chrono::milliseconds(10));
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), false);
  // Advance time before sending response body to create measurable duration.
  test_time_.advanceTimeWait(std::chrono::milliseconds(50));
  // This triggers the body timing to be recorded.
  response_decoder->decodeData(data, true);

  // Verify timing was recorded.
  auto& upstream_timing = stream_info.upstreamInfo()->upstreamTiming();
  EXPECT_TRUE(upstream_timing.first_upstream_rx_body_byte_received_.has_value());

  // Verify the body timing is after header timing.
  EXPECT_TRUE(upstream_timing.first_upstream_rx_byte_received_.has_value());
  EXPECT_GE(upstream_timing.first_upstream_rx_body_byte_received_.value(),
            upstream_timing.first_upstream_rx_byte_received_.value());
}

// Verify streaming response scenario where headers and body arrive separately.
TEST_F(RouterTest, UpstreamFirstBodyTimingForStreaming) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http2);
  expectResponseTimerCreate();

  StreamInfo::StreamInfoImpl stream_info(test_time_.timeSystem(), nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain);
  ON_CALL(callbacks_, streamInfo()).WillByDefault(ReturnRef(stream_info));

  // Simulate a streaming request.
  Http::TestRequestHeaderMapImpl headers{};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  test_time_.advanceTimeWait(std::chrono::milliseconds(10));
  Buffer::OwnedImpl data("request_data");
  router_->decodeData(data, true);

  // Simulate upstream sending response headers immediately.
  test_time_.advanceTimeWait(std::chrono::milliseconds(5));
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), false);

  // Verify first byte received timing is set (from headers).
  auto& upstream_timing = stream_info.upstreamInfo()->upstreamTiming();
  EXPECT_TRUE(upstream_timing.first_upstream_rx_byte_received_.has_value());
  EXPECT_FALSE(upstream_timing.first_upstream_rx_body_byte_received_.has_value());

  // Simulate delay before first response body arrives.
  test_time_.advanceTimeWait(std::chrono::milliseconds(100));

  // First response body arrives.
  Buffer::OwnedImpl response_data("first_response_chunk");
  response_decoder->decodeData(response_data, false);

  // Verify body timing is now set and is after headers.
  EXPECT_TRUE(upstream_timing.first_upstream_rx_body_byte_received_.has_value());
  // The key assertion: body arrived later than headers.
  EXPECT_GT(upstream_timing.first_upstream_rx_body_byte_received_.value(),
            upstream_timing.first_upstream_rx_byte_received_.value());

  // Verify the duration is approximately the time we waited (100ms).
  auto body_delay = upstream_timing.first_upstream_rx_body_byte_received_.value() -
                    upstream_timing.first_upstream_rx_byte_received_.value();
  EXPECT_GE(body_delay, std::chrono::milliseconds(100));
  EXPECT_LT(body_delay, std::chrono::milliseconds(110));

  // Capture the first body byte timestamp before sending more data.
  auto first_body_byte_time = upstream_timing.first_upstream_rx_body_byte_received_.value();

  // Continue streaming more response chunks.
  test_time_.advanceTimeWait(std::chrono::milliseconds(20));
  response_decoder->decodeData(response_data, false);

  // Verify that the first body byte timestamp hasn't changed after the second data chunk.
  EXPECT_EQ(upstream_timing.first_upstream_rx_body_byte_received_.value(), first_body_byte_time);

  // End the stream with trailers.
  Http::ResponseTrailerMapPtr response_trailers(
      new Http::TestResponseTrailerMapImpl{{"x-custom-trailer", "value"}});
  response_decoder->decodeTrailers(std::move(response_trailers));
}

// Verify that upstream timing information is set into the StreamInfo when a
// retry occurs (and not before).
TEST_F(RouterTest, UpstreamTimingRetry) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  StreamInfo::StreamInfoImpl stream_info(test_time_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain);
  ON_CALL(callbacks_, streamInfo()).WillByDefault(ReturnRef(stream_info));

  // Check that upstream timing is updated after the first request.
  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  router_->retry_state_->expectHeadersRetry();

  test_time_.advanceTimeWait(std::chrono::milliseconds(32));
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  test_time_.advanceTimeWait(std::chrono::milliseconds(43));

  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::ResponseHeaderMapPtr bad_response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});

  // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage)
  response_decoder->decodeHeaders(std::move(bad_response_headers), true);

  router_->retry_state_->callback_();
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  MonotonicTime retry_time = test_time_.monotonicTime();

  Http::ResponseHeaderMapPtr good_response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(good_response_headers), false);

  test_time_.advanceTimeWait(std::chrono::milliseconds(153));

  response_decoder->decodeData(data, true);

  auto& upstream_timing = stream_info.upstreamInfo()->upstreamTiming();
  EXPECT_TRUE(upstream_timing.first_upstream_tx_byte_sent_.has_value());
  EXPECT_TRUE(upstream_timing.last_upstream_tx_byte_sent_.has_value());
  EXPECT_TRUE(upstream_timing.first_upstream_rx_byte_received_.has_value());
  EXPECT_TRUE(upstream_timing.last_upstream_rx_byte_received_.has_value());

  EXPECT_EQ(upstream_timing.last_upstream_rx_byte_received_.value() -
                upstream_timing.first_upstream_rx_byte_received_.value(),
            std::chrono::milliseconds(153));

  // Time spent in upstream tx is 0 because we're using simulated time and
  // don't have a good way to insert a "sleep" there, but values being present
  // and equal to the time the retry was sent is good enough of a test.
  StreamInfo::TimingUtility timing(stream_info);
  EXPECT_EQ(timing.lastUpstreamTxByteSent().value() - timing.firstUpstreamTxByteSent().value(),
            std::chrono::milliseconds(0));
  EXPECT_EQ(timing.lastUpstreamTxByteSent().value() +
                stream_info.startTimeMonotonic().time_since_epoch(),
            retry_time.time_since_epoch());
  EXPECT_EQ(timing.firstUpstreamTxByteSent().value() +
                stream_info.startTimeMonotonic().time_since_epoch(),
            retry_time.time_since_epoch());
}

// Verify that upstream timing information is set into the StreamInfo when a
// global timeout occurs.
TEST_F(RouterTest, UpstreamTimingTimeout) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  StreamInfo::StreamInfoImpl stream_info(test_time_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain);
  ON_CALL(callbacks_, streamInfo()).WillByDefault(ReturnRef(stream_info));

  expectResponseTimerCreate();
  test_time_.advanceTimeWait(std::chrono::milliseconds(10));

  // Check that upstream timing is updated after the first request.
  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-timeout-ms", "50"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  auto& upstream_timing = stream_info.upstreamInfo()->upstreamTiming();
  EXPECT_FALSE(upstream_timing.last_upstream_rx_byte_received_.has_value());

  test_time_.advanceTimeWait(std::chrono::milliseconds(13));
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  test_time_.advanceTimeWait(std::chrono::milliseconds(33));

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage)
  response_decoder->decodeHeaders(std::move(response_headers), false);

  test_time_.advanceTimeWait(std::chrono::milliseconds(99));
  response_timeout_->invokeCallback();

  EXPECT_TRUE(upstream_timing.first_upstream_tx_byte_sent_.has_value());
  EXPECT_TRUE(upstream_timing.last_upstream_tx_byte_sent_.has_value());
  EXPECT_TRUE(upstream_timing.first_upstream_rx_byte_received_.has_value());
  // False because no end_stream was seen.
  EXPECT_FALSE(upstream_timing.last_upstream_rx_byte_received_.has_value());
  StreamInfo::TimingUtility timing(stream_info);
  EXPECT_EQ(timing.firstUpstreamTxByteSent().value(), std::chrono::milliseconds(10));
  EXPECT_EQ(timing.lastUpstreamTxByteSent().value(), std::chrono::milliseconds(23));
  EXPECT_EQ(timing.firstUpstreamRxByteReceived().value(), std::chrono::milliseconds(56));
}

TEST(RouterFilterUtilityTest, FinalHedgingParamsHedgeOnPerTryTimeout) {
  Http::TestRequestHeaderMapImpl empty_headers;
  { // route says true, header not present, expect true.
    NiceMock<MockRouteEntry> route;
    route.hedge_policy_.hedge_on_per_try_timeout_ = true;
    EXPECT_CALL(route, hedgePolicy).WillRepeatedly(ReturnRef(route.hedge_policy_));
    FilterUtility::HedgingParams hedgingParams =
        FilterUtility::finalHedgingParams(route, empty_headers);
    EXPECT_TRUE(hedgingParams.hedge_on_per_try_timeout_);
  }
  { // route says false, header not present, expect false.
    NiceMock<MockRouteEntry> route;
    route.hedge_policy_.hedge_on_per_try_timeout_ = false;
    EXPECT_CALL(route, hedgePolicy).WillRepeatedly(ReturnRef(route.hedge_policy_));
    FilterUtility::HedgingParams hedgingParams =
        FilterUtility::finalHedgingParams(route, empty_headers);
    EXPECT_FALSE(hedgingParams.hedge_on_per_try_timeout_);
  }
  { // route says false, header says true, expect true.
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-hedge-on-per-try-timeout", "true"}};
    NiceMock<MockRouteEntry> route;
    route.hedge_policy_.hedge_on_per_try_timeout_ = false;
    EXPECT_CALL(route, hedgePolicy).WillRepeatedly(ReturnRef(route.hedge_policy_));
    FilterUtility::HedgingParams hedgingParams = FilterUtility::finalHedgingParams(route, headers);
    EXPECT_TRUE(hedgingParams.hedge_on_per_try_timeout_);
  }
  { // route says false, header says false, expect false.
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-hedge-on-per-try-timeout", "false"}};
    NiceMock<MockRouteEntry> route;
    route.hedge_policy_.hedge_on_per_try_timeout_ = false;
    EXPECT_CALL(route, hedgePolicy).WillRepeatedly(ReturnRef(route.hedge_policy_));
    FilterUtility::HedgingParams hedgingParams = FilterUtility::finalHedgingParams(route, headers);
    EXPECT_FALSE(hedgingParams.hedge_on_per_try_timeout_);
  }
  { // route says true, header says false, expect false.
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-hedge-on-per-try-timeout", "false"}};
    NiceMock<MockRouteEntry> route;
    route.hedge_policy_.hedge_on_per_try_timeout_ = true;
    EXPECT_CALL(route, hedgePolicy).WillRepeatedly(ReturnRef(route.hedge_policy_));
    FilterUtility::HedgingParams hedgingParams = FilterUtility::finalHedgingParams(route, headers);
    EXPECT_FALSE(hedgingParams.hedge_on_per_try_timeout_);
  }
  { // route says true, header says true, expect true.
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-hedge-on-per-try-timeout", "true"}};
    NiceMock<MockRouteEntry> route;
    route.hedge_policy_.hedge_on_per_try_timeout_ = true;
    EXPECT_CALL(route, hedgePolicy).WillRepeatedly(ReturnRef(route.hedge_policy_));
    FilterUtility::HedgingParams hedgingParams = FilterUtility::finalHedgingParams(route, headers);
    EXPECT_TRUE(hedgingParams.hedge_on_per_try_timeout_);
  }
  { // route says true, header is invalid, expect true.
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-hedge-on-per-try-timeout", "bad"}};
    NiceMock<MockRouteEntry> route;
    route.hedge_policy_.hedge_on_per_try_timeout_ = true;
    EXPECT_CALL(route, hedgePolicy).WillRepeatedly(ReturnRef(route.hedge_policy_));
    FilterUtility::HedgingParams hedgingParams = FilterUtility::finalHedgingParams(route, headers);
    EXPECT_TRUE(hedgingParams.hedge_on_per_try_timeout_);
  }
  { // route says false, header is invalid, expect false.
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-hedge-on-per-try-timeout", "bad"}};
    NiceMock<MockRouteEntry> route;
    route.hedge_policy_.hedge_on_per_try_timeout_ = false;
    EXPECT_CALL(route, hedgePolicy).WillRepeatedly(ReturnRef(route.hedge_policy_));
    FilterUtility::HedgingParams hedgingParams = FilterUtility::finalHedgingParams(route, headers);
    EXPECT_FALSE(hedgingParams.hedge_on_per_try_timeout_);
  }
}

TEST(RouterFilterUtilityTest, FinalTimeout) {
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, timeout()).WillOnce(Return(std::chrono::milliseconds(10)));
    Http::TestRequestHeaderMapImpl headers;
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, false, false, false);
    EXPECT_EQ(std::chrono::milliseconds(10), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, timeout()).WillOnce(Return(std::chrono::milliseconds(10)));
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-timeout-ms", "15"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, false, false, false);
    EXPECT_EQ(std::chrono::milliseconds(15), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
    EXPECT_EQ("15", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, timeout()).WillOnce(Return(std::chrono::milliseconds(10)));
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-timeout-ms", "bad"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, false, false, false);
    EXPECT_EQ(std::chrono::milliseconds(10), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
    EXPECT_EQ("10", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, timeout()).WillOnce(Return(std::chrono::milliseconds(10)));
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-timeout-ms", "15"},
                                           {"x-envoy-upstream-rq-per-try-timeout-ms", "15"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, false, false, false);
    EXPECT_EQ(std::chrono::milliseconds(15), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-per-try-timeout-ms"));
    EXPECT_EQ("15", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, timeout()).WillOnce(Return(std::chrono::milliseconds(10)));
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-timeout-ms", "15"},
                                           {"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, false, false, false);
    EXPECT_EQ(std::chrono::milliseconds(15), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(5), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-per-try-timeout-ms"));
    EXPECT_EQ("5", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, timeout()).WillOnce(Return(std::chrono::milliseconds(10)));
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-timeout-ms", "15"},
                                           {"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, false, true, false);
    EXPECT_EQ(std::chrono::milliseconds(15), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(5), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-per-try-timeout-ms"));
    EXPECT_EQ("15", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, maxGrpcTimeout())
        .WillRepeatedly(Return(std::optional<std::chrono::milliseconds>(10)));
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-timeout-ms", "15"},
                                           {"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, true, true, false);
    EXPECT_EQ(std::chrono::milliseconds(15), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(5), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-per-try-timeout-ms"));
    EXPECT_EQ("15", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_EQ("15m", headers.get_("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    route.retry_policy_->per_try_timeout_ = std::chrono::milliseconds(7);
    EXPECT_CALL(route, timeout()).WillOnce(Return(std::chrono::milliseconds(10)));
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-timeout-ms", "15"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, false, false, false);
    EXPECT_EQ(std::chrono::milliseconds(15), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(7), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-per-try-timeout-ms"));
    EXPECT_EQ("7", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    route.retry_policy_->per_try_timeout_ = std::chrono::milliseconds(10);
    EXPECT_CALL(route, timeout()).WillOnce(Return(std::chrono::milliseconds(0)));
    Http::TestRequestHeaderMapImpl headers;
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, false, false, false);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(10), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-per-try-timeout-ms"));
    EXPECT_EQ("10", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    route.retry_policy_->per_try_timeout_ = std::chrono::milliseconds(7);
    EXPECT_CALL(route, timeout()).WillOnce(Return(std::chrono::milliseconds(10)));
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-timeout-ms", "15"},
                                           {"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, false, false, false);
    EXPECT_EQ(std::chrono::milliseconds(15), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(5), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-per-try-timeout-ms"));
    EXPECT_EQ("5", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, maxGrpcTimeout())
        .WillRepeatedly(Return(std::optional<std::chrono::milliseconds>(0)));
    Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, true, false, false);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, maxGrpcTimeout()).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(route, timeout()).WillOnce(Return(std::chrono::milliseconds(10)));
    Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, true, false, false);
    EXPECT_EQ(std::chrono::milliseconds(10), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, maxGrpcTimeout())
        .WillRepeatedly(Return(std::optional<std::chrono::milliseconds>(0)));
    Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                           {"grpc-timeout", "1000m"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, true, false, false);
    EXPECT_EQ(std::chrono::milliseconds(1000), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
    EXPECT_EQ("1000m", headers.get_("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, maxGrpcTimeout())
        .WillRepeatedly(Return(std::optional<std::chrono::milliseconds>(999)));
    Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                           {"grpc-timeout", "1000m"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, true, false, false);
    EXPECT_EQ(std::chrono::milliseconds(999), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
    EXPECT_EQ("999m", headers.get_("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, maxGrpcTimeout())
        .WillRepeatedly(Return(std::optional<std::chrono::milliseconds>(999)));
    Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                           {"grpc-timeout", "0m"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, true, false, false);
    EXPECT_EQ(std::chrono::milliseconds(999), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
    EXPECT_EQ("999m", headers.get_("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, maxGrpcTimeout())
        .WillRepeatedly(Return(std::optional<std::chrono::milliseconds>(999)));
    EXPECT_CALL(route, grpcTimeoutOffset())
        .WillRepeatedly(Return(std::optional<std::chrono::milliseconds>(10)));
    Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                           {"grpc-timeout", "100m"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, true, false, false);
    EXPECT_EQ(std::chrono::milliseconds(90), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, maxGrpcTimeout())
        .WillRepeatedly(Return(std::optional<std::chrono::milliseconds>(999)));
    EXPECT_CALL(route, grpcTimeoutOffset())
        .WillRepeatedly(Return(std::optional<std::chrono::milliseconds>(10)));
    Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                           {"grpc-timeout", "1m"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, true, false, false);
    EXPECT_EQ(std::chrono::milliseconds(1), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, maxGrpcTimeout())
        .WillRepeatedly(Return(std::optional<std::chrono::milliseconds>(0)));
    Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                           {"grpc-timeout", "1000m"},
                                           {"x-envoy-upstream-rq-timeout-ms", "15"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, true, false, false);
    EXPECT_EQ(std::chrono::milliseconds(15), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
    EXPECT_EQ("15", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_EQ("15m", headers.get_("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, maxGrpcTimeout())
        .WillRepeatedly(Return(std::optional<std::chrono::milliseconds>(0)));
    Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                           {"grpc-timeout", "1000m"},
                                           {"x-envoy-upstream-rq-timeout-ms", "bad"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, true, false, false);
    EXPECT_EQ(std::chrono::milliseconds(1000), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
    EXPECT_EQ("1000", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_EQ("1000m", headers.get_("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, maxGrpcTimeout())
        .WillRepeatedly(Return(std::optional<std::chrono::milliseconds>(0)));
    Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                           {"grpc-timeout", "1000m"},
                                           {"x-envoy-upstream-rq-timeout-ms", "15"},
                                           {"x-envoy-upstream-rq-per-try-timeout-ms", "15"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, true, false, false);
    EXPECT_EQ(std::chrono::milliseconds(15), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-per-try-timeout-ms"));
    EXPECT_EQ("15", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_EQ("15m", headers.get_("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, maxGrpcTimeout())
        .WillRepeatedly(Return(std::optional<std::chrono::milliseconds>(0)));
    Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                           {"grpc-timeout", "1000m"},
                                           {"x-envoy-upstream-rq-timeout-ms", "15"},
                                           {"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, true, false, false);
    EXPECT_EQ(std::chrono::milliseconds(15), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(5), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-per-try-timeout-ms"));
    EXPECT_EQ("5", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_EQ("5m", headers.get_("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, maxGrpcTimeout())
        .WillRepeatedly(Return(std::optional<std::chrono::milliseconds>(0)));
    route.retry_policy_->per_try_timeout_ = std::chrono::milliseconds(7);
    Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                           {"grpc-timeout", "1000m"},
                                           {"x-envoy-upstream-rq-timeout-ms", "15"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, true, false, false);
    EXPECT_EQ(std::chrono::milliseconds(15), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(7), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-per-try-timeout-ms"));
    EXPECT_EQ("7", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_EQ("7m", headers.get_("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, maxGrpcTimeout())
        .WillRepeatedly(Return(std::optional<std::chrono::milliseconds>(0)));
    route.retry_policy_->per_try_timeout_ = std::chrono::milliseconds(7);
    Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                           {"grpc-timeout", "1000m"},
                                           {"x-envoy-upstream-rq-timeout-ms", "15"},
                                           {"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, true, false, false);
    EXPECT_EQ(std::chrono::milliseconds(15), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(5), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-per-try-timeout-ms"));
    EXPECT_EQ("5", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_EQ("5m", headers.get_("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, maxGrpcTimeout())
        .WillRepeatedly(Return(std::optional<std::chrono::milliseconds>(10000)));
    Http::TestRequestHeaderMapImpl headers{{"content-type", "application/grpc"},
                                           {"grpc-timeout", "6666666666666H"}};
    FilterUtility::finalTimeout(route, headers, true, true, false, false);
    EXPECT_EQ("10000", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_EQ("10000m", headers.get_("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, timeout()).WillOnce(Return(std::chrono::milliseconds(10)));
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-expected-rq-timeout-ms", "8"}};
    // Make ingress envoy respect `x-envoy-expected-rq-timeout-ms` header.
    bool respect_expected_rq_timeout = true;
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, false, false,
                                                      respect_expected_rq_timeout);
    EXPECT_EQ(std::chrono::milliseconds(8), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
    EXPECT_EQ("8", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, timeout()).WillOnce(Return(std::chrono::milliseconds(10)));
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-expected-rq-timeout-ms", "8"},
                                           {"x-envoy-upstream-rq-per-try-timeout-ms", "4"}};
    // Make ingress envoy respect `x-envoy-expected-rq-timeout-ms` header.
    bool respect_expected_rq_timeout = true;
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, false, false,
                                                      respect_expected_rq_timeout);
    EXPECT_EQ(std::chrono::milliseconds(8), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(4), timeout.per_try_timeout_);
    EXPECT_EQ("4", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, timeout()).WillOnce(Return(std::chrono::milliseconds(10)));
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-timeout-ms", "8"}};
    // Test that ingress envoy populates `x-envoy-expected-rq-timeout-ms` header if it has not been
    // set by egress envoy.
    bool respect_expected_rq_timeout = true;
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, false, false,
                                                      respect_expected_rq_timeout);
    EXPECT_EQ(std::chrono::milliseconds(8), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-per-try-timeout-ms"));
    EXPECT_EQ("8", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("grpc-timeout"));
  }
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, timeout()).WillOnce(Return(std::chrono::milliseconds(10)));
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-timeout-ms", "8"}};
    // Make envoy override `x-envoy-expected-rq-timeout-ms` header.
    // Test that ingress envoy sets `x-envoy-expected-rq-timeout-ms` header.
    bool respect_expected_rq_timeout = false;
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, false, false,
                                                      respect_expected_rq_timeout);
    EXPECT_EQ(std::chrono::milliseconds(8), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-per-try-timeout-ms"));
    EXPECT_EQ("8", headers.get_("x-envoy-expected-rq-timeout-ms"));
    EXPECT_FALSE(headers.has("grpc-timeout"));
  }
}

TEST(RouterFilterUtilityTest, FinalTimeoutSupressEnvoyHeaders) {
  {
    NiceMock<MockRouteEntry> route;
    EXPECT_CALL(route, timeout()).WillOnce(Return(std::chrono::milliseconds(10)));
    Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-timeout-ms", "15"}};
    TimeoutData timeout = FilterUtility::finalTimeout(route, headers, true, false, false, false);
    EXPECT_EQ(std::chrono::milliseconds(15), timeout.global_timeout_);
    EXPECT_EQ(std::chrono::milliseconds(0), timeout.per_try_timeout_);
    EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
  }
}

TEST(RouterFilterUtilityTest, SetUpstreamScheme) {
  TestScopedRuntime scoped_runtime;

  // With upstream scheme, set scheme based on upstream encryption level
  {
    Http::TestRequestHeaderMapImpl headers;
    FilterUtility::setUpstreamScheme(headers, false, false, true);
    EXPECT_EQ("http", headers.get_(":scheme"));
  }
  {
    Http::TestRequestHeaderMapImpl headers;
    FilterUtility::setUpstreamScheme(headers, false, true, true);
    EXPECT_EQ("https", headers.get_(":scheme"));
  }

  // With no scheme and x-forwarded-proto, set scheme based on downstream
  // encryption level
  {
    Http::TestRequestHeaderMapImpl headers;
    FilterUtility::setUpstreamScheme(headers, false, false, false);
    EXPECT_EQ("http", headers.get_(":scheme"));
  }
  {
    Http::TestRequestHeaderMapImpl headers;
    FilterUtility::setUpstreamScheme(headers, true, false, false);
    EXPECT_EQ("https", headers.get_(":scheme"));
  }

  // With invalid x-forwarded-proto, still use scheme.
  {
    Http::TestRequestHeaderMapImpl headers;
    headers.setForwardedProto("foo");
    FilterUtility::setUpstreamScheme(headers, true, false, false);
    EXPECT_EQ("https", headers.get_(":scheme"));
  }

  // Use valid x-forwarded-proto.
  {
    Http::TestRequestHeaderMapImpl headers;
    headers.setForwardedProto(Http::Headers::get().SchemeValues.Http);
    FilterUtility::setUpstreamScheme(headers, true, false, false);
    EXPECT_EQ("http", headers.get_(":scheme"));
  }

  // Trust scheme over x-forwarded-proto.
  {
    Http::TestRequestHeaderMapImpl headers;
    headers.setScheme(Http::Headers::get().SchemeValues.Https);
    headers.setForwardedProto(Http::Headers::get().SchemeValues.Http);
    FilterUtility::setUpstreamScheme(headers, false, false, false);
    EXPECT_EQ("https", headers.get_(":scheme"));
  }
}

TEST(RouterFilterUtilityTest, ShouldShadow) {
  {
    auto policy = makeShadowPolicy("cluster");
    NiceMock<Runtime::MockLoader> runtime;
    EXPECT_CALL(
        runtime.snapshot_,
        featureEnabled(
            "", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(100)), _))
        .WillOnce(Return(true));
    EXPECT_TRUE(FilterUtility::shouldShadow(*policy, runtime, 5));
  }
  {
    auto policy = makeShadowPolicy("cluster", "", "foo");
    NiceMock<Runtime::MockLoader> runtime;
    EXPECT_CALL(
        runtime.snapshot_,
        featureEnabled("foo",
                       testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)), 5))
        .WillOnce(Return(false));
    EXPECT_FALSE(FilterUtility::shouldShadow(*policy, runtime, 5));
  }
  {
    auto policy = makeShadowPolicy("cluster", "", "foo");
    NiceMock<Runtime::MockLoader> runtime;
    EXPECT_CALL(
        runtime.snapshot_,
        featureEnabled("foo",
                       testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)), 5))
        .WillOnce(Return(true));
    EXPECT_TRUE(FilterUtility::shouldShadow(*policy, runtime, 5));
  }
  {
    auto policy = makeShadowPolicy("", "cluster_header", "foo");
    NiceMock<Runtime::MockLoader> runtime;
    EXPECT_CALL(
        runtime.snapshot_,
        featureEnabled("foo",
                       testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(0)), 5))
        .WillOnce(Return(true));
    EXPECT_TRUE(FilterUtility::shouldShadow(*policy, runtime, 5));
  }
  // Use default value instead of runtime key.
  {
    envoy::type::v3::FractionalPercent fractional_percent;
    fractional_percent.set_numerator(5);
    fractional_percent.set_denominator(envoy::type::v3::FractionalPercent::HUNDRED);
    auto policy = makeShadowPolicy("cluster", "", std::nullopt, fractional_percent);
    NiceMock<Runtime::MockLoader> runtime;
    EXPECT_CALL(runtime.snapshot_,
                featureEnabled(
                    "", testing::Matcher<const envoy::type::v3::FractionalPercent&>(Percent(5)), 3))
        .WillOnce(Return(true));
    EXPECT_TRUE(FilterUtility::shouldShadow(*policy, runtime, 3));
  }
}

TEST_F(RouterTest, CanaryStatusTrue) {
  EXPECT_CALL(callbacks_.route_->route_entry_, timeout())
      .WillOnce(Return(std::chrono::milliseconds(0)));
  EXPECT_CALL(callbacks_.dispatcher_, createTimer_(_)).Times(0);

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-alt-stat-name", "alt_stat"},
                                         {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  const std::optional<std::string> virtual_cluster_name =
      std::optional<std::string>("fake_virtual_cluster");
  EXPECT_CALL(callbacks_.stream_info_, setVirtualClusterName(virtual_cluster_name));
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"},
                                          {"x-envoy-upstream-canary", "false"},
                                          {"x-envoy-virtual-cluster", "hello"}});
  ON_CALL(*cm_.thread_local_cluster_.conn_pool_.host_, canary()).WillByDefault(Return(true));
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));

  EXPECT_EQ(1U,
            cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("canary.upstream_rq_200")
                .value());
}

TEST_F(RouterTest, CanaryStatusFalse) {
  EXPECT_CALL(callbacks_.route_->route_entry_, timeout())
      .WillOnce(Return(std::chrono::milliseconds(0)));
  EXPECT_CALL(callbacks_.dispatcher_, createTimer_(_)).Times(0);

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-alt-stat-name", "alt_stat"},
                                         {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  const std::optional<std::string> virtual_cluster_name =
      std::optional<std::string>("fake_virtual_cluster");
  EXPECT_CALL(callbacks_.stream_info_, setVirtualClusterName(virtual_cluster_name));
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"},
                                          {"x-envoy-upstream-canary", "false"},
                                          {"x-envoy-virtual-cluster", "hello"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));

  EXPECT_EQ(0U,
            cm_.thread_local_cluster_.cluster_.info_->stats_store_.counter("canary.upstream_rq_200")
                .value());
}

TEST_F(RouterTest, AutoHostRewriteEnabled) {
  NiceMock<Http::MockRequestEncoder> encoder;
  std::string req_host{"foo.bar.com"};

  Http::TestRequestHeaderMapImpl incoming_headers;
  HttpTestUtility::addDefaultHeaders(incoming_headers);
  incoming_headers.setHost(req_host);

  cm_.thread_local_cluster_.conn_pool_.host_->hostname_ = "scooby.doo";
  Http::TestRequestHeaderMapImpl outgoing_headers;
  HttpTestUtility::addDefaultHeaders(outgoing_headers);
  outgoing_headers.setHost(cm_.thread_local_cluster_.conn_pool_.host_->hostname_);
  outgoing_headers.setEnvoyOriginalHost(req_host);
  outgoing_headers.setForwardedHost(req_host);

  EXPECT_CALL(callbacks_.route_->route_entry_, timeout())
      .WillOnce(Return(std::chrono::milliseconds(0)));

  expectNewStreamWithImmediateEncoder(encoder, &response_decoder_, Http::Protocol::Http10);

  // :authority header in the outgoing request should match the DNS name of
  // the selected upstream host
  EXPECT_CALL(encoder, encodeHeaders(HeaderMapEqualRef(&outgoing_headers), true))
      .WillOnce([&](const Http::HeaderMap&, bool) -> Http::Status {
        encoder.stream_.resetStream(Http::StreamResetReason::RemoteReset);
        return Http::okStatus();
      });

  EXPECT_CALL(callbacks_, sendLocalReply(_, _, _, _, _)).Times(0);
  EXPECT_CALL(callbacks_, encodeHeaders_(_, true))
      .WillOnce([](Http::ResponseHeaderMap& headers, bool) {
        EXPECT_EQ("503", headers.getStatusValue());
      });
  EXPECT_CALL(callbacks_.route_->route_entry_, autoHostRewrite()).WillOnce(Return(true));
  EXPECT_CALL(callbacks_.route_->route_entry_, appendXfh()).WillOnce(Return(true));
  router_->decodeHeaders(incoming_headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  router_->onDestroy();
}

TEST_F(RouterTest, AutoHostRewriteDisabled) {
  NiceMock<Http::MockRequestEncoder> encoder;
  std::string req_host{"foo.bar.com"};

  Http::TestRequestHeaderMapImpl incoming_headers;
  HttpTestUtility::addDefaultHeaders(incoming_headers);
  incoming_headers.setHost(req_host);

  cm_.thread_local_cluster_.conn_pool_.host_->hostname_ = "scooby.doo";

  EXPECT_CALL(callbacks_.route_->route_entry_, timeout())
      .WillOnce(Return(std::chrono::milliseconds(0)));

  expectNewStreamWithImmediateEncoder(encoder, &response_decoder_, Http::Protocol::Http10);

  // :authority header in the outgoing request should match the :authority header of
  // the incoming request
  EXPECT_CALL(encoder, encodeHeaders(HeaderMapEqualRef(&incoming_headers), true))
      .WillOnce([&](const Http::HeaderMap&, bool) -> Http::Status {
        encoder.stream_.resetStream(Http::StreamResetReason::RemoteReset);
        return Http::okStatus();
      });

  EXPECT_CALL(callbacks_.route_->route_entry_, autoHostRewrite()).WillOnce(Return(false));
  router_->decodeHeaders(incoming_headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
  router_->onDestroy();
}

TEST_F(RouterTest, UpstreamSocketOptionsReturnedEmpty) {
  auto options = router_->upstreamSocketOptions();
  EXPECT_EQ(options.get(), nullptr);
}

TEST_F(RouterTest, IpTransparentOptions) {
  Network::Socket::OptionsSharedPtr expected_options =
      Network::SocketOptionFactory::buildIpTransparentOptions();
  EXPECT_CALL(callbacks_, getUpstreamSocketOptions())
      .Times(1)
      .WillRepeatedly(Return(expected_options));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setMethod("CONNECT");
  router_->decodeHeaders(headers, false);

  auto options = router_->upstreamSocketOptions();
  EXPECT_EQ(expected_options->size(), options->size());

  for (size_t i = 0; i < 2; i++) {
    NiceMock<Network::MockConnectionSocket> dummy_socket;
    auto state = envoy::config::core::v3::SocketOption::STATE_PREBIND;
    auto expected_details = expected_options->at(i)->getOptionDetails(dummy_socket, state);
    auto returned_details = options->at(i)->getOptionDetails(dummy_socket, state);
    EXPECT_TRUE(expected_details == returned_details);
  }
  router_->onDestroy();
}

TEST_F(RouterTest, RedirectRecords) {
  auto redirect_records = std::make_shared<Network::Win32RedirectRecords>();
  memcpy(redirect_records->buf_, reinterpret_cast<void*>(redirect_records_data_.data()),
         redirect_records_data_.size());
  redirect_records->buf_size_ = redirect_records_data_.size();
  router_->downstream_connection_.stream_info_.filterState()->setData(
      Network::UpstreamSocketOptionsFilterState::key(),
      std::make_unique<Network::UpstreamSocketOptionsFilterState>(),
      StreamInfo::FilterState::LifeSpan::Connection);
  router_->downstream_connection_.stream_info_.filterState()
      ->getDataMutable<Network::UpstreamSocketOptionsFilterState>(
          Network::UpstreamSocketOptionsFilterState::key())
      ->addOption(Network::SocketOptionFactory::buildWFPRedirectRecordsOptions(*redirect_records));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setMethod("CONNECT");
  router_->decodeHeaders(headers, false);

  Network::Socket::OptionsSharedPtr expected_options =
      Network::SocketOptionFactory::buildWFPRedirectRecordsOptions(*redirect_records);
  auto options = router_->upstreamSocketOptions();
  EXPECT_EQ(1, options->size());

  NiceMock<Network::MockConnectionSocket> dummy_socket;
  auto state = envoy::config::core::v3::SocketOption::STATE_PREBIND;
  auto expected_details = expected_options->at(0)->getOptionDetails(dummy_socket, state);
  auto returned_details = options->at(0)->getOptionDetails(dummy_socket, state);
  EXPECT_TRUE(expected_details == returned_details);
  router_->onDestroy();
}

TEST_F(RouterTest, ApplicationProtocols) {
  callbacks_.streamInfo().filterState()->setData(
      Network::ApplicationProtocols::key(),
      std::make_unique<Network::ApplicationProtocols>(std::vector<std::string>{"foo", "bar"}),
      StreamInfo::FilterState::LifeSpan::FilterChain);

  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _))
      .WillOnce([&](Upstream::HostConstSharedPtr, Upstream::ResourcePriority,
                    std::optional<Http::Protocol>, Upstream::LoadBalancerContext* context) {
        Network::TransportSocketOptionsConstSharedPtr transport_socket_options =
            context->upstreamTransportSocketOptions();
        EXPECT_NE(transport_socket_options, nullptr);
        EXPECT_FALSE(transport_socket_options->applicationProtocolListOverride().empty());
        EXPECT_EQ(transport_socket_options->applicationProtocolListOverride().size(), 2);
        EXPECT_EQ(transport_socket_options->applicationProtocolListOverride()[0], "foo");
        EXPECT_EQ(transport_socket_options->applicationProtocolListOverride()[1], "bar");
        return Upstream::HttpPoolData([]() {}, &cm_.thread_local_cluster_.conn_pool_);
      });
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(Return(&cancellable_));

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // When the router filter gets reset we should cancel the pool request.
  EXPECT_CALL(cancellable_, cancel(_));
  router_->onDestroy();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
}

// Verify that CONNECT payload is not sent upstream until :200 response headers
// are received.
TEST_F(RouterTest, ConnectPauseAndResume) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  EXPECT_CALL(encoder, encodeHeaders(_, false));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setMethod("CONNECT");
  headers.removePath();
  router_->decodeHeaders(headers, false);

  // Make sure any early data does not go upstream.
  EXPECT_CALL(encoder, encodeData(_, _)).Times(0);
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);

  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));

  // Now send the response headers, and ensure the deferred payload is proxied.
  EXPECT_CALL(encoder, encodeData(_, _));
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), false);
  // Now end the stream.
  response_decoder->decodeData(data, true);
}

// Invalid upstream will fail over to generic in opt mode, but crash in debug mode.
TEST_F(RouterTest, InvalidUpstream) {
  // Explicitly configure an HTTP upstream, to test factory creation.
  cm_.thread_local_cluster_.cluster_.info_->upstream_config_ =
      std::make_unique<envoy::config::core::v3::TypedExtensionConfig>();
  // Configure a TCP upstream rather than an HTTP upstream.
  envoy::extensions::upstreams::tcp::generic::v3::GenericConnectionPoolProto generic_config;
  std::ignore =
      cm_.thread_local_cluster_.cluster_.info_->upstream_config_->mutable_typed_config()->PackFrom(
          generic_config);

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  ON_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillByDefault([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                         const Http::ConnectionPool::Instance::StreamOptions&)
                         -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        callbacks.onPoolReady(encoder, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setMethod("CONNECT");
  EXPECT_ENVOY_BUG(router_->decodeHeaders(headers, false),
                   "envoy bug failure: factory != nullptr.");

  router_->onDestroy();
}

// Verify that CONNECT payload is not sent upstream if non-200 response headers are received.
TEST_F(RouterTest, ConnectPauseNoResume) {
  // Explicitly configure an HTTP upstream, to test factory creation.
  cm_.thread_local_cluster_.cluster_.info_->upstream_config_ =
      std::make_unique<envoy::config::core::v3::TypedExtensionConfig>();
  envoy::extensions::upstreams::http::http::v3::HttpConnectionPoolProto http_config;
  std::ignore =
      cm_.thread_local_cluster_.cluster_.info_->upstream_config_->mutable_typed_config()->PackFrom(
          http_config);

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  // CONNECT proxied to an HTTP upstream does not get independent half close.
  EXPECT_CALL(callbacks_.downstream_callbacks_, enableHalfClose()).Times(0);
  EXPECT_CALL(encoder, encodeHeaders(_, false));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setMethod("CONNECT");
  headers.removePath();
  router_->decodeHeaders(headers, false);

  // Make sure any early data does not go upstream.
  EXPECT_CALL(encoder, encodeData(_, _)).Times(0);
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);

  // Now send the response headers, and ensure the deferred payload is not proxied.
  EXPECT_CALL(encoder, encodeData(_, _)).Times(0);
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "400"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
}

TEST_F(RouterTest, ConnectExplicitTcpUpstream) {
  // Explicitly configure a TCP upstream, to test factory creation.
  cm_.thread_local_cluster_.cluster_.info_->upstream_config_ =
      std::make_unique<envoy::config::core::v3::TypedExtensionConfig>();
  envoy::extensions::upstreams::http::tcp::v3::TcpConnectionPoolProto tcp_config;
  std::ignore =
      cm_.thread_local_cluster_.cluster_.info_->upstream_config_->mutable_typed_config()->PackFrom(
          tcp_config);
  callbacks_.route_->route_entry_.connect_config_ = std::make_optional<RouteEntry::ConnectConfig>();

  callbacks_.stream_info_.protocol_ = Http::Protocol::Http2;

  // Make sure newConnection is called on the TCP pool, not newStream on the HTTP pool.
  EXPECT_CALL(cm_.thread_local_cluster_.tcp_conn_pool_, newConnection(_));
  // A TCP upstream gets independent half close.
  EXPECT_CALL(callbacks_.downstream_callbacks_, enableHalfClose());
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setMethod("CONNECT");
  headers.removePath();
  router_->decodeHeaders(headers, false);

  router_->onDestroy();
}

TEST_F(RouterTest, ConnectExplicitTcpUpstreamHalfCloseDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.tcp_tunnel_allow_upstream_half_close", "false"}});
  cm_.thread_local_cluster_.cluster_.info_->upstream_config_ =
      std::make_unique<envoy::config::core::v3::TypedExtensionConfig>();
  envoy::extensions::upstreams::http::tcp::v3::TcpConnectionPoolProto tcp_config;
  std::ignore =
      cm_.thread_local_cluster_.cluster_.info_->upstream_config_->mutable_typed_config()->PackFrom(
          tcp_config);
  callbacks_.route_->route_entry_.connect_config_ = std::make_optional<RouteEntry::ConnectConfig>();
  callbacks_.stream_info_.protocol_ = Http::Protocol::Http2;

  EXPECT_CALL(cm_.thread_local_cluster_.tcp_conn_pool_, newConnection(_));
  EXPECT_CALL(callbacks_.downstream_callbacks_, enableHalfClose()).Times(0);
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setMethod("CONNECT");
  headers.removePath();
  router_->decodeHeaders(headers, false);

  router_->onDestroy();
}

TEST_F(RouterTest, ConnectExplicitTcpUpstreamHttp1Downstream) {
  cm_.thread_local_cluster_.cluster_.info_->upstream_config_ =
      std::make_unique<envoy::config::core::v3::TypedExtensionConfig>();
  envoy::extensions::upstreams::http::tcp::v3::TcpConnectionPoolProto tcp_config;
  std::ignore =
      cm_.thread_local_cluster_.cluster_.info_->upstream_config_->mutable_typed_config()->PackFrom(
          tcp_config);
  callbacks_.route_->route_entry_.connect_config_ = std::make_optional<RouteEntry::ConnectConfig>();
  callbacks_.stream_info_.protocol_ = Http::Protocol::Http11;

  EXPECT_CALL(cm_.thread_local_cluster_.tcp_conn_pool_, newConnection(_));
  EXPECT_CALL(callbacks_.downstream_callbacks_, enableHalfClose()).Times(0);
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setMethod("CONNECT");
  headers.removePath();
  router_->decodeHeaders(headers, false);

  router_->onDestroy();
}

TEST_F(RouterTest, PostExplicitTcpUpstream) {
  // Explicitly configure a generic upstream, to test factory creation.
  cm_.thread_local_cluster_.cluster_.info_->upstream_config_ =
      std::make_unique<envoy::config::core::v3::TypedExtensionConfig>();
  envoy::extensions::upstreams::http::generic::v3::GenericConnectionPoolProto generic_config;
  std::ignore =
      cm_.thread_local_cluster_.cluster_.info_->upstream_config_->mutable_typed_config()->PackFrom(
          generic_config);
  callbacks_.route_->route_entry_.connect_config_ = std::make_optional<RouteEntry::ConnectConfig>();
  callbacks_.route_->route_entry_.connect_config_.value().set_allow_post(true);

  // Make sure newConnection is called on the TCP pool, not newStream on the HTTP pool.
  EXPECT_CALL(cm_.thread_local_cluster_.tcp_conn_pool_, newConnection(_));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setMethod("POST");
  router_->decodeHeaders(headers, false);

  router_->onDestroy();
}

TEST_F(RouterTest, PostHttpUpstream) {
  // Explicitly configure a generic upstream, to test factory creation.
  cm_.thread_local_cluster_.cluster_.info_->upstream_config_ =
      std::make_unique<envoy::config::core::v3::TypedExtensionConfig>();
  envoy::extensions::upstreams::http::generic::v3::GenericConnectionPoolProto generic_config;
  std::ignore =
      cm_.thread_local_cluster_.cluster_.info_->upstream_config_->mutable_typed_config()->PackFrom(
          generic_config);
  callbacks_.route_->route_entry_.connect_config_ = std::make_optional<RouteEntry::ConnectConfig>();

  // Make sure POST request result in the HTTP pool.
  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, _, _));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setMethod("POST");
  router_->decodeHeaders(headers, false);

  router_->onDestroy();
}

TEST_F(RouterTest, SetDynamicMaxStreamDuration) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder_, Http::Protocol::Http10);

  expectMaxStreamDurationTimerCreate(std::chrono::milliseconds(500));

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-stream-duration-ms", "500"}};

  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  max_stream_duration_timer_->invokeCallback();

  router_->onDestroy();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
}

TEST_F(RouterTest, NotSetDynamicMaxStreamDurationIfHeaderOverflows) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder_, Http::Protocol::Http10);

  // The timer will not be created.
  EXPECT_CALL(callbacks_.dispatcher_, createTimer_).Times(0);

  Http::TestRequestHeaderMapImpl headers{
      {"x-envoy-upstream-stream-duration-ms", "18446744073709551615"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  router_->onDestroy();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
}

TEST_F(RouterTest, NotSetDynamicMaxStreamDurationIfZero) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder_, Http::Protocol::Http10);

  // The timer will not be created.
  EXPECT_CALL(callbacks_.dispatcher_, createTimer_).Times(0);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-stream-duration-ms", "0"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  router_->onDestroy();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
}

// Test that request/response header/body sizes are properly recorded.
TEST_F(RouterTest, RequestResponseSize) { testRequestResponse(false); }

// Test that request/response header/body sizes are properly recorded
// when there are trailers in both the request/response.
TEST_F(RouterTest, RequestResponseSizeWithTrailers) { testRequestResponse(true); }

TEST_F(RouterTest, Http3DisabledForHttp11Proxies) {
  auto address = Network::Utility::parseInternetAddressAndPortNoThrow("127.0.0.1:20");
  std::string hostname = "www.lyft.com";
  callbacks_.stream_info_.filterState()->setData(
      Network::Http11ProxyInfoFilterState::key(),
      std::make_unique<Network::Http11ProxyInfoFilterState>(hostname, address),
      StreamInfo::FilterState::LifeSpan::FilterChain);
  testRequestResponse(true, false);
}

TEST_F(RouterTest, ExpectedUpstreamTimeoutUpdatedDuringRetries) {
  auto retry_options_predicate = std::make_shared<MockRetryOptionsPredicate>();
  callbacks_.route_->route_entry_.retry_policy_->retry_options_predicates_.emplace_back(
      retry_options_predicate);

  setIncludeAttemptCountInRequest(true);

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  allowRequestCompleteReport();
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"},
                                         {"x-envoy-internal", "true"},
                                         {"x-envoy-upstream-rq-timeout-ms", "200"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(1U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  test_time_.advanceTimeWait(std::chrono::milliseconds(50));

  // Initial request has 1 attempt.
  EXPECT_EQ(1, atoi(std::string(headers.getEnvoyAttemptCountValue()).c_str()));
  EXPECT_EQ(200, atoi(std::string(headers.getEnvoyExpectedRequestTimeoutMsValue()).c_str()));

  // 5xx response.
  router_->retry_state_->expectHeadersRetry();
  Upstream::RetryOptionsPredicate::UpdateOptionsReturn update_options_return{
      std::make_shared<Network::Socket::Options>()};
  EXPECT_CALL(*retry_options_predicate, updateOptions(_)).WillOnce(Return(update_options_return));
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage)
  response_decoder->decodeHeaders(std::move(response_headers1), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // Verify retry options predicate return values have been updated.
  EXPECT_EQ(update_options_return.new_upstream_socket_options_.value(),
            router_->upstreamSocketOptions());

  // We expect the 5xx response to kick off a new request.
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);

  router_->retry_state_->callback_();
  EXPECT_EQ(2U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());

  // The retry should cause the header to increase to 2.
  EXPECT_EQ(2, atoi(std::string(headers.getEnvoyAttemptCountValue()).c_str()));
  // We already used 50ms of our 200ms timeout before the retry was triggered
  EXPECT_EQ(150, atoi(std::string(headers.getEnvoyExpectedRequestTimeoutMsValue()).c_str()));

  // Normal response.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->health_checker_, setUnhealthy(_))
      .Times(0);
  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers2), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
  EXPECT_EQ(2, callbacks_.stream_info_.attemptCount().value());
}

TEST(RouterFilterUtilityTest, SetTimeoutHeaders) {
  {
    NiceMock<MockRouteEntry> route;
    Http::TestRequestHeaderMapImpl headers;
    TimeoutData timeout;
    timeout.global_timeout_ = std::chrono::milliseconds(200);
    timeout.per_try_timeout_ = std::chrono::milliseconds(0);

    FilterUtility::setTimeoutHeaders(0, timeout, route, headers, true, false, false);
    EXPECT_EQ("200",
              headers.get_(
                  "x-envoy-expected-rq-timeout-ms")); // No per try configured, use global timeout
  }
  {
    NiceMock<MockRouteEntry> route;
    Http::TestRequestHeaderMapImpl headers;
    TimeoutData timeout;
    timeout.global_timeout_ = std::chrono::milliseconds(200);
    timeout.per_try_timeout_ = std::chrono::milliseconds(0);

    FilterUtility::setTimeoutHeaders(150, timeout, route, headers, true, false, false);
    EXPECT_EQ("50", headers.get_("x-envoy-expected-rq-timeout-ms")); // Remains of global timeout
  }
  {
    NiceMock<MockRouteEntry> route;
    Http::TestRequestHeaderMapImpl headers;
    TimeoutData timeout;
    timeout.global_timeout_ = std::chrono::milliseconds(200);
    timeout.per_try_timeout_ = std::chrono::milliseconds(150);

    FilterUtility::setTimeoutHeaders(0, timeout, route, headers, true, false, false);
    EXPECT_EQ("150", headers.get_("x-envoy-expected-rq-timeout-ms")); // Per try timeout
  }
  {
    NiceMock<MockRouteEntry> route;
    Http::TestRequestHeaderMapImpl headers;
    TimeoutData timeout;
    timeout.global_timeout_ = std::chrono::milliseconds(200);
    timeout.per_try_timeout_ = std::chrono::milliseconds(150);

    FilterUtility::setTimeoutHeaders(25, timeout, route, headers, true, false, false);
    EXPECT_EQ("150", headers.get_("x-envoy-expected-rq-timeout-ms")); // Per try timeout
  }
  {
    NiceMock<MockRouteEntry> route;
    Http::TestRequestHeaderMapImpl headers;
    TimeoutData timeout;
    timeout.global_timeout_ = std::chrono::milliseconds(200);
    timeout.per_try_timeout_ = std::chrono::milliseconds(150);

    FilterUtility::setTimeoutHeaders(150, timeout, route, headers, true, false, false);
    EXPECT_EQ("50", headers.get_("x-envoy-expected-rq-timeout-ms")); // Remains of global timeout
  }
  {
    NiceMock<MockRouteEntry> route;
    Http::TestRequestHeaderMapImpl headers;
    TimeoutData timeout;
    timeout.global_timeout_ = std::chrono::milliseconds(200);
    timeout.per_try_timeout_ = std::chrono::milliseconds(150);

    FilterUtility::setTimeoutHeaders(300, timeout, route, headers, true, false, false);
    EXPECT_EQ("1", headers.get_("x-envoy-expected-rq-timeout-ms")); // Over time
  }
  {
    NiceMock<MockRouteEntry> route;
    Http::TestRequestHeaderMapImpl headers;
    TimeoutData timeout;
    timeout.global_timeout_ = std::chrono::milliseconds(200);
    timeout.per_try_timeout_ = std::chrono::milliseconds(150);

    FilterUtility::setTimeoutHeaders(0, timeout, route, headers, true, false, true);
    EXPECT_EQ("200", headers.get_("x-envoy-expected-rq-timeout-ms")); // Global timeout as hedged
  }
  {
    NiceMock<MockRouteEntry> route;
    Http::TestRequestHeaderMapImpl headers;
    TimeoutData timeout;
    timeout.global_timeout_ = std::chrono::milliseconds(200);
    timeout.per_try_timeout_ = std::chrono::milliseconds(150);

    FilterUtility::setTimeoutHeaders(25, timeout, route, headers, true, false, true);
    EXPECT_EQ("175", headers.get_(
                         "x-envoy-expected-rq-timeout-ms")); // Remains of global timeout as hedged
  }
  {
    NiceMock<MockRouteEntry> route;
    Http::TestRequestHeaderMapImpl headers;
    TimeoutData timeout;
    timeout.global_timeout_ = std::chrono::milliseconds(200);
    timeout.per_try_timeout_ = std::chrono::milliseconds(150);

    FilterUtility::setTimeoutHeaders(150, timeout, route, headers, true, false, true);
    EXPECT_EQ("50", headers.get_(
                        "x-envoy-expected-rq-timeout-ms")); // Remains of global timeout as hedged
  }
}

TEST_F(RouterTest, HasEarlyDataAndRetryUpon425) {
  Http::TestRequestHeaderMapImpl headers;
  // This is a GET request.
  HttpTestUtility::addDefaultHeaders(headers);

  router_->retry_425_response_ = true;
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder1 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions& options)
                    -> Http::ConnectionPool::Cancellable* {
        EXPECT_TRUE(options.can_use_http3_);
        EXPECT_TRUE(options.can_send_early_data_);
        response_decoder1 = &decoder;
        callbacks.onPoolReady(encoder1, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  expectResponseTimerCreate();
  EXPECT_CALL(encoder1, encodeHeaders(_, _));
  router_->decodeHeaders(headers, true);

  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "425"}});
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, HeaderMapEqualRef(&headers), _))
      .WillOnce([this](const Http::ResponseHeaderMap&, const Http::RequestHeaderMap&,
                       RetryState::DoRetryHeaderCallback callback) {
        router_->retry_state_->callback_ = [callback]() { callback(/*disable_early_data=*/true); };
        return RetryStatus::Yes;
      });
  ASSERT(response_decoder1);
  response_decoder1->decodeHeaders(std::move(response_headers1), true);
  EXPECT_TRUE(verifyHostUpstreamStats(0, 1));

  // Expect retry upon 425 response.
  NiceMock<Http::MockRequestEncoder> encoder2;
  Http::ResponseDecoder* response_decoder2 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions& options)
                    -> Http::ConnectionPool::Cancellable* {
        EXPECT_FALSE(options.can_send_early_data_);
        EXPECT_TRUE(options.can_use_http3_);
        response_decoder2 = &decoder;
        callbacks.onPoolReady(encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  EXPECT_CALL(encoder2, encodeHeaders(HeaderMapEqualRef(&headers), _));
  router_->retry_state_->callback_();

  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  EXPECT_CALL(callbacks_, encodeHeaders_(_, _));
  response_decoder2->decodeHeaders(std::move(response_headers2), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 1));
}

// Test the case that request with upstream override host.
TEST_F(RouterTest, RequestWithUpstreamOverrideHost) {
  NiceMock<Http::MockRequestEncoder> encoder_for_first_reqeust;
  Http::ResponseDecoder* response_decoder = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        callbacks.onPoolReady(encoder_for_first_reqeust, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  expectResponseTimerCreate();

  // Simulate the load balancer to call the `overrideHostToSelect`. When `overrideHostToSelect` of
  // `LoadBalancerContext` is called, `upstreamOverrideHost` of StreamDecoderFilterCallbacks will be
  // called to get address of upstream host that should be selected first.
  Upstream::LoadBalancerContext::OverrideHost expected_host{"1.2.3.4", false};
  EXPECT_CALL(callbacks_, upstreamOverrideHost())
      .WillOnce(Return(OptRef<const Upstream::LoadBalancerContext::OverrideHost>(expected_host)));

  OptRef<const Upstream::LoadBalancerContext::OverrideHost> override_host =
      router_->overrideHostToSelect();
  EXPECT_EQ("1.2.3.4", override_host->host);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);

  // Simulate the normal first request.
  router_->decodeHeaders(headers, true);

  // Mock response with status 503.
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers_503(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  ASSERT(response_decoder != nullptr);
  // NOLINTNEXTLINE: Silence null pointer access warning
  response_decoder->decodeHeaders(std::move(response_headers_503), true);

  // Kick off a new request.
  NiceMock<Http::MockRequestEncoder> encoder_for_retry_request;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        callbacks.onPoolReady(encoder_for_retry_request, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  router_->retry_state_->callback_();

  // Simulate the load balancer to call the `overrideHostToSelect` again. The upstream override host
  // will be ignored when the request is retried.
  EXPECT_CALL(callbacks_, upstreamOverrideHost()).Times(0);
  EXPECT_FALSE(router_->overrideHostToSelect().has_value());

  // Normal response.
  Http::ResponseHeaderMapPtr response_headers_200(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});

  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  ASSERT(response_decoder != nullptr);
  // NOLINTNEXTLINE: Silence null pointer access warning
  response_decoder->decodeHeaders(std::move(response_headers_200), true);

  EXPECT_EQ(2, callbacks_.stream_info_.attemptCount().value());

  router_->onDestroy();
}

TEST_F(RouterTest, OverwriteSchemeWithUpstreamTransportProtocol) {
  EXPECT_CALL(callbacks_.stream_info_, shouldSchemeMatchUpstream()).WillRepeatedly(Return(true));
  EXPECT_CALL(cm_.thread_local_cluster_, httpConnPool(_, _, std::optional<Http::Protocol>(), _));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce(Return(&cancellable_));
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setScheme("https");
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(headers.getSchemeValue(), "http");

  // When the router filter gets reset we should cancel the pool request.
  EXPECT_CALL(cancellable_, cancel(_));
  router_->onDestroy();
  EXPECT_TRUE(verifyHostUpstreamStats(0, 0));
  EXPECT_EQ(0U,
            callbacks_.route_->virtual_host_->virtual_cluster_.stats().upstream_rq_total_.value());
}

TEST_F(RouterTest, OrcaLoadReport) {
  EXPECT_CALL(callbacks_.route_->route_entry_, timeout())
      .WillOnce(Return(std::chrono::milliseconds(0)));
  EXPECT_CALL(callbacks_.dispatcher_, createTimer_(_)).Times(0);

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));

  // Create LRS endpoint metric reporting config with three metrics.
  Envoy::Orca::LrsReportMetricNames metric_names;
  metric_names.push_back("cpu_utilization");
  metric_names.push_back("named_metrics.good");
  metric_names.push_back("named_metrics.not-in-report");
  ON_CALL(*cm_.thread_local_cluster_.cluster_.info_, lrsReportMetricNames())
      .WillByDefault(Return(makeOptRef<const Envoy::Orca::LrsReportMetricNames>(metric_names)));
  // Send three metrics, one of which is not in the config.
  xds::data::orca::v3::OrcaLoadReport orca_load_report;
  orca_load_report.set_cpu_utilization(0.5);
  orca_load_report.mutable_named_metrics()->insert({"not-in-config", 0.1});
  orca_load_report.mutable_named_metrics()->insert({"good", 0.7});
  std::string proto_string = TestUtility::getProtobufBinaryStringFromMessage(orca_load_report);
  std::string orca_load_report_header_bin =
      Envoy::Base64::encode(proto_string.c_str(), proto_string.length());
  Http::ResponseHeaderMapPtr response_headers(new Http::TestResponseHeaderMapImpl{
      {":status", "200"}, {"endpoint-load-metrics-bin", orca_load_report_header_bin}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
  auto load_metric_stats_map =
      cm_.thread_local_cluster_.conn_pool_.host_->loadMetricStats().latch();
  ASSERT_NE(load_metric_stats_map, nullptr);
  EXPECT_EQ(load_metric_stats_map->size(), 2);
  EXPECT_EQ(load_metric_stats_map->at("cpu_utilization").total_metric_value, 0.5);
  EXPECT_EQ(load_metric_stats_map->at("cpu_utilization").num_requests_with_metric, 1);
  EXPECT_EQ(load_metric_stats_map->at("named_metrics.good").total_metric_value, 0.7);
  EXPECT_EQ(load_metric_stats_map->at("named_metrics.good").num_requests_with_metric, 1);
}

TEST_F(RouterTest, OrcaLoadReport_NoConfiguredMetricNames) {
  EXPECT_CALL(callbacks_.route_->route_entry_, timeout())
      .WillOnce(Return(std::chrono::milliseconds(0)));
  EXPECT_CALL(callbacks_.dispatcher_, createTimer_(_)).Times(0);

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // Verify that no load metric stats are added when there are no configured metric names.
  xds::data::orca::v3::OrcaLoadReport orca_load_report;
  orca_load_report.set_cpu_utilization(0.5);
  orca_load_report.mutable_named_metrics()->insert({"good", 0.7});
  std::string proto_string = TestUtility::getProtobufBinaryStringFromMessage(orca_load_report);
  std::string orca_load_report_header_bin =
      Envoy::Base64::encode(proto_string.c_str(), proto_string.length());
  Http::ResponseHeaderMapPtr response_headers(new Http::TestResponseHeaderMapImpl{
      {":status", "200"}, {"endpoint-load-metrics-bin", orca_load_report_header_bin}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
  auto load_metric_stats_map =
      cm_.thread_local_cluster_.conn_pool_.host_->loadMetricStats().latch();
  ASSERT_EQ(load_metric_stats_map, nullptr);
}

TEST_F(RouterTest, OrcaLoadReportCallbacks) {
  EXPECT_CALL(callbacks_.route_->route_entry_, timeout())
      .WillOnce(Return(std::chrono::milliseconds(0)));
  EXPECT_CALL(callbacks_.dispatcher_, createTimer_(_)).Times(0);

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // Configure the HostLbData to receive the report.
  auto host_lb_policy_data = std::make_unique<Upstream::MockHostLbPolicyData>();
  auto host_lb_policy_data_raw_ptr = host_lb_policy_data.get();
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(host_lb_policy_data));

  xds::data::orca::v3::OrcaLoadReport received_orca_load_report;
  EXPECT_CALL(*host_lb_policy_data_raw_ptr, onOrcaLoadReport(_, _))
      .WillOnce([&](const xds::data::orca::v3::OrcaLoadReport& orca_load_report,
                    OptRef<const StreamInfo::StreamInfo>) {
        received_orca_load_report = orca_load_report;
        return absl::OkStatus();
      });

  // Send ORCA report in the headers.
  xds::data::orca::v3::OrcaLoadReport headers_orca_load_report;
  headers_orca_load_report.set_cpu_utilization(0.5);
  headers_orca_load_report.mutable_named_metrics()->insert({"good", 0.7});
  std::string headers_proto_string =
      TestUtility::getProtobufBinaryStringFromMessage(headers_orca_load_report);
  std::string headers_orca_load_report_header_bin =
      Envoy::Base64::encode(headers_proto_string.c_str(), headers_proto_string.length());
  Http::ResponseHeaderMapPtr response_headers(new Http::TestResponseHeaderMapImpl{
      {":status", "200"}, {"endpoint-load-metrics-bin", headers_orca_load_report_header_bin}});
  response_decoder->decodeHeaders(std::move(response_headers), false);

  // Send different ORCA report in the trailers. Expect it to be ignored.
  xds::data::orca::v3::OrcaLoadReport trailers_orca_load_report;
  trailers_orca_load_report.set_cpu_utilization(1.0);
  trailers_orca_load_report.mutable_named_metrics()->insert({"good", 0.1});
  std::string trailers_proto_string =
      TestUtility::getProtobufBinaryStringFromMessage(trailers_orca_load_report);
  std::string trailers_orca_load_report_header_bin =
      Envoy::Base64::encode(trailers_proto_string.c_str(), trailers_proto_string.length());
  Http::ResponseTrailerMapPtr response_trailers(new Http::TestResponseTrailerMapImpl{
      {":status", "200"}, {"endpoint-load-metrics-bin", trailers_orca_load_report_header_bin}});
  response_decoder->decodeTrailers(std::move(response_trailers));
  // Verify that received load report is set in headers.
  EXPECT_EQ(received_orca_load_report.cpu_utilization(),
            headers_orca_load_report.cpu_utilization());
}

TEST_F(RouterTest, OrcaLoadReportCallbackReturnsError) {
  EXPECT_CALL(callbacks_.route_->route_entry_, timeout())
      .WillOnce(Return(std::chrono::milliseconds(0)));
  EXPECT_CALL(callbacks_.dispatcher_, createTimer_(_)).Times(0);

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // Configure the HostLbData to receive the report.
  auto host_lb_policy_data = std::make_unique<Upstream::MockHostLbPolicyData>();
  auto host_lb_policy_data_raw_ptr = host_lb_policy_data.get();
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(host_lb_policy_data));

  xds::data::orca::v3::OrcaLoadReport received_orca_load_report;
  EXPECT_CALL(*host_lb_policy_data_raw_ptr, onOrcaLoadReport(_, _))
      .WillOnce([&](const xds::data::orca::v3::OrcaLoadReport& orca_load_report,
                    OptRef<const StreamInfo::StreamInfo>) {
        received_orca_load_report = orca_load_report;
        // Return an error that gets logged by router filter.
        return absl::InvalidArgumentError("Unexpected ORCA load Report");
      });

  // Send metrics in the trailers.
  xds::data::orca::v3::OrcaLoadReport orca_load_report;
  orca_load_report.set_cpu_utilization(0.5);
  orca_load_report.mutable_named_metrics()->insert({"good", 0.7});
  std::string proto_string = TestUtility::getProtobufBinaryStringFromMessage(orca_load_report);
  std::string orca_load_report_header_bin =
      Envoy::Base64::encode(proto_string.c_str(), proto_string.length());
  Http::ResponseTrailerMapPtr response_trailers(new Http::TestResponseTrailerMapImpl{
      {":status", "200"}, {"endpoint-load-metrics-bin", orca_load_report_header_bin}});
  response_decoder->decodeTrailers(std::move(response_trailers));
  EXPECT_EQ(received_orca_load_report.named_metrics().at("good"), 0.7);
}

TEST_F(RouterTest, OrcaLoadReportInvalidHeaderValue) {
  EXPECT_CALL(callbacks_.route_->route_entry_, timeout())
      .WillOnce(Return(std::chrono::milliseconds(0)));
  EXPECT_CALL(callbacks_.dispatcher_, createTimer_(_)).Times(0);

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // Configure the HostLbData to receive the report, but don't expect it to be
  // called for invalid orca header.
  auto host_lb_policy_data = std::make_unique<Upstream::MockHostLbPolicyData>();
  auto host_lb_policy_data_raw_ptr = host_lb_policy_data.get();
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(host_lb_policy_data));
  EXPECT_CALL(*host_lb_policy_data_raw_ptr, onOrcaLoadReport(_, _)).Times(0);

  // Send report with invalid ORCA proto.
  std::string proto_string = "Invalid ORCA proto value";
  std::string orca_load_report_header_bin =
      Envoy::Base64::encode(proto_string.c_str(), proto_string.length());
  Http::ResponseHeaderMapPtr response_headers(new Http::TestResponseHeaderMapImpl{
      {":status", "200"}, {"endpoint-load-metrics-bin", orca_load_report_header_bin}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
}

TEST_F(RouterTest, OrcaLoadReportCallbacksFanOutToMultipleHostDataEntries) {
  EXPECT_CALL(callbacks_.route_->route_entry_, timeout())
      .WillOnce(Return(std::chrono::milliseconds(0)));
  EXPECT_CALL(callbacks_.dispatcher_, createTimer_(_)).Times(0);

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  auto first_lb_policy_data = std::make_unique<Upstream::MockHostLbPolicyData>();
  auto* first_lb_policy_data_raw_ptr = first_lb_policy_data.get();
  auto second_lb_policy_data = std::make_unique<Upstream::MockHostLbPolicyData>();
  auto* second_lb_policy_data_raw_ptr = second_lb_policy_data.get();
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(first_lb_policy_data));
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(second_lb_policy_data));

  EXPECT_CALL(*first_lb_policy_data_raw_ptr, onOrcaLoadReport(_, _))
      .WillOnce(Return(absl::OkStatus()));
  EXPECT_CALL(*second_lb_policy_data_raw_ptr, onOrcaLoadReport(_, _))
      .WillOnce(Return(absl::OkStatus()));

  xds::data::orca::v3::OrcaLoadReport orca_load_report;
  orca_load_report.set_cpu_utilization(0.5);
  orca_load_report.mutable_named_metrics()->insert({"good", 0.7});
  std::string proto_string = TestUtility::getProtobufBinaryStringFromMessage(orca_load_report);
  std::string orca_load_report_header_bin =
      Envoy::Base64::encode(proto_string.c_str(), proto_string.length());
  Http::ResponseHeaderMapPtr response_headers(new Http::TestResponseHeaderMapImpl{
      {":status", "200"}, {"endpoint-load-metrics-bin", orca_load_report_header_bin}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
}

TEST_F(RouterTest, OrcaLoadReportSkipsEntriesNotInterestedInOrca) {
  EXPECT_CALL(callbacks_.route_->route_entry_, timeout())
      .WillOnce(Return(std::chrono::milliseconds(0)));
  EXPECT_CALL(callbacks_.dispatcher_, createTimer_(_)).Times(0);

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // First entry opts out of ORCA reports.
  auto non_orca_data =
      std::make_unique<Upstream::MockHostLbPolicyData>(/*receives_orca_load_report=*/false);
  auto* non_orca_data_raw_ptr = non_orca_data.get();
  auto orca_data = std::make_unique<Upstream::MockHostLbPolicyData>();
  auto* orca_data_raw_ptr = orca_data.get();
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(non_orca_data));
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(orca_data));

  // Non-ORCA entry should never be called, ORCA entry should be called.
  EXPECT_CALL(*non_orca_data_raw_ptr, onOrcaLoadReport(_, _)).Times(0);
  EXPECT_CALL(*orca_data_raw_ptr, onOrcaLoadReport(_, _)).WillOnce(Return(absl::OkStatus()));

  xds::data::orca::v3::OrcaLoadReport orca_load_report;
  orca_load_report.set_cpu_utilization(0.5);
  std::string proto_string = TestUtility::getProtobufBinaryStringFromMessage(orca_load_report);
  std::string orca_load_report_header_bin =
      Envoy::Base64::encode(proto_string.c_str(), proto_string.length());
  Http::ResponseHeaderMapPtr response_headers(new Http::TestResponseHeaderMapImpl{
      {":status", "200"}, {"endpoint-load-metrics-bin", orca_load_report_header_bin}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
}

// Verify that the response headers report the status and the time since the request was sent, only
// to the host LB policy data that opts in, and only once.
TEST_F(RouterTest, UpstreamRequestResultOnResponseHeaders) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  auto result_data = std::make_unique<Upstream::MockHostLbPolicyData>(
      /*receives_orca_load_report=*/false, /*receives_upstream_request_result=*/true);
  auto* result_data_raw_ptr = result_data.get();
  auto other_data =
      std::make_unique<Upstream::MockHostLbPolicyData>(/*receives_orca_load_report=*/false);
  auto* other_data_raw_ptr = other_data.get();
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(result_data));
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(other_data));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  test_time_.advanceTimeWait(std::chrono::milliseconds(30));

  EXPECT_CALL(*other_data_raw_ptr, onUpstreamRequestResult(_)).Times(0);
  EXPECT_CALL(*result_data_raw_ptr, onUpstreamRequestResult(_))
      .WillOnce([](const Upstream::UpstreamRequestResult& result) {
        EXPECT_EQ(std::optional<uint64_t>(200), result.response_code);
        EXPECT_EQ(std::chrono::milliseconds(30), result.latency);
      });
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
}

// Verify that an attempt the router retries on its response headers is reported, and so is the
// retry.
TEST_F(RouterTest, UpstreamRequestResultForEachRetriedAttempt) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  auto result_data = std::make_unique<Upstream::MockHostLbPolicyData>(
      /*receives_orca_load_report=*/false, /*receives_upstream_request_result=*/true);
  auto* result_data_raw_ptr = result_data.get();
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(result_data));

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  router_->retry_state_->expectHeadersRetry();
  EXPECT_CALL(*result_data_raw_ptr, onUpstreamRequestResult(_))
      .WillOnce([](const Upstream::UpstreamRequestResult& result) {
        EXPECT_EQ(std::optional<uint64_t>(503), result.response_code);
      });
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  response_decoder->decodeHeaders(std::move(response_headers1), true);

  NiceMock<Http::MockRequestEncoder> encoder2;
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);
  router_->retry_state_->callback_();

  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  EXPECT_CALL(*result_data_raw_ptr, onUpstreamRequestResult(_))
      .WillOnce([](const Upstream::UpstreamRequestResult& result) {
        EXPECT_EQ(std::optional<uint64_t>(200), result.response_code);
      });
  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers2), true);
}

// Verify that an attempt that times out before its response headers reports no status and the time
// since the request was sent.
TEST_F(RouterTest, UpstreamRequestResultOnPerTryTimeout) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  auto result_data = std::make_unique<Upstream::MockHostLbPolicyData>(
      /*receives_orca_load_report=*/false, /*receives_upstream_request_result=*/true);
  auto* result_data_raw_ptr = result_data.get();
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(result_data));

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-internal", "true"},
                                         {"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  test_time_.advanceTimeWait(std::chrono::milliseconds(3));
  expectPerTryTimerCreate();
  expectResponseTimerCreate();
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);
  test_time_.advanceTimeWait(std::chrono::milliseconds(5));

  EXPECT_CALL(*result_data_raw_ptr, onUpstreamRequestResult(_))
      .WillOnce([](const Upstream::UpstreamRequestResult& result) {
        EXPECT_EQ(std::nullopt, result.response_code);
        EXPECT_EQ(std::chrono::milliseconds(5), result.latency);
      });
  per_try_timeout_->invokeCallback();
}

// Verify that an attempt the host resets before its response headers reports no status and the
// time since the request was sent.
TEST_F(RouterTest, UpstreamRequestResultOnUpstreamReset) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  auto result_data = std::make_unique<Upstream::MockHostLbPolicyData>(
      /*receives_orca_load_report=*/false, /*receives_upstream_request_result=*/true);
  auto* result_data_raw_ptr = result_data.get();
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(result_data));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  test_time_.advanceTimeWait(std::chrono::milliseconds(10));

  EXPECT_CALL(*result_data_raw_ptr, onUpstreamRequestResult(_))
      .WillOnce([](const Upstream::UpstreamRequestResult& result) {
        EXPECT_EQ(std::nullopt, result.response_code);
        EXPECT_EQ(std::chrono::milliseconds(10), result.latency);
      });
  encoder.stream_.resetStream(Http::StreamResetReason::RemoteReset);
}

// Verify that the latency runs from the last request byte, so a slow upload does not count against
// the host.
TEST_F(RouterTest, UpstreamRequestResultTimedFromTheWholeRequest) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  auto result_data = std::make_unique<Upstream::MockHostLbPolicyData>(
      /*receives_orca_load_report=*/false, /*receives_upstream_request_result=*/true);
  auto* result_data_raw_ptr = result_data.get();
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(result_data));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  test_time_.advanceTimeWait(std::chrono::milliseconds(20));
  expectResponseTimerCreate();
  Buffer::OwnedImpl data("request body");
  router_->decodeData(data, true);
  test_time_.advanceTimeWait(std::chrono::milliseconds(10));

  EXPECT_CALL(*result_data_raw_ptr, onUpstreamRequestResult(_))
      .WillOnce([](const Upstream::UpstreamRequestResult& result) {
        EXPECT_EQ(std::optional<uint64_t>(200), result.response_code);
        EXPECT_EQ(std::chrono::milliseconds(10), result.latency);
      });
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), true);
}

// Verify that a response that arrives before the whole request was sent is timed from the request
// headers.
TEST_F(RouterTest, UpstreamRequestResultOnResponseBeforeRequestEnd) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  auto result_data = std::make_unique<Upstream::MockHostLbPolicyData>(
      /*receives_orca_load_report=*/false, /*receives_upstream_request_result=*/true);
  auto* result_data_raw_ptr = result_data.get();
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(result_data));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  test_time_.advanceTimeWait(std::chrono::milliseconds(5));

  EXPECT_CALL(*result_data_raw_ptr, onUpstreamRequestResult(_))
      .WillOnce([](const Upstream::UpstreamRequestResult& result) {
        EXPECT_EQ(std::optional<uint64_t>(200), result.response_code);
        EXPECT_EQ(std::chrono::milliseconds(5), result.latency);
      });
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  response_decoder->decodeHeaders(std::move(response_headers), false);
  router_->onDestroy();
}

// Verify that a CONNECT the host resets before answering is reported, timed from the request
// headers, since its body waits for the host's answer.
TEST_F(RouterTest, UpstreamRequestResultOnConnectReset) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  auto result_data = std::make_unique<Upstream::MockHostLbPolicyData>(
      /*receives_orca_load_report=*/false, /*receives_upstream_request_result=*/true);
  auto* result_data_raw_ptr = result_data.get();
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(result_data));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setMethod("CONNECT");
  headers.removePath();
  router_->decodeHeaders(headers, false);
  Buffer::OwnedImpl data;
  router_->decodeData(data, true);
  test_time_.advanceTimeWait(std::chrono::milliseconds(5));

  EXPECT_CALL(*result_data_raw_ptr, onUpstreamRequestResult(_))
      .WillOnce([](const Upstream::UpstreamRequestResult& result) {
        EXPECT_EQ(std::nullopt, result.response_code);
        EXPECT_EQ(std::chrono::milliseconds(5), result.latency);
      });
  encoder.stream_.resetStream(Http::StreamResetReason::RemoteReset);
}

// Verify that a hedged attempt cancelled by the response of another attempt reports no status and
// the time since its request was sent, after the winner reports its response.
TEST_F(RouterTest, UpstreamRequestResultForCancelledHedge) {
  enableHedgeOnPerTryTimeout();

  auto result_data = std::make_unique<Upstream::MockHostLbPolicyData>(
      /*receives_orca_load_report=*/false, /*receives_upstream_request_result=*/true);
  auto* result_data_raw_ptr = result_data.get();
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(result_data));

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder1 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder1 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder1, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  test_time_.advanceTimeWait(std::chrono::milliseconds(3));

  NiceMock<Http::MockRequestEncoder> encoder2;
  router_->retry_state_->expectHedgedPerTryTimeoutRetry();
  per_try_timeout_->invokeCallback();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder&, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  expectPerTryTimerCreate();
  router_->retry_state_->callback_();
  EXPECT_EQ(2U, router_->upstreamRequests().size());
  test_time_.advanceTimeWait(std::chrono::milliseconds(2));

  EXPECT_CALL(*result_data_raw_ptr, onUpstreamRequestResult(_))
      .WillOnce([](const Upstream::UpstreamRequestResult& result) {
        EXPECT_EQ(std::optional<uint64_t>(200), result.response_code);
        EXPECT_EQ(std::chrono::milliseconds(5), result.latency);
      })
      .WillOnce([](const Upstream::UpstreamRequestResult& result) {
        EXPECT_EQ(std::nullopt, result.response_code);
        EXPECT_EQ(std::chrono::milliseconds(2), result.latency);
      });
  EXPECT_CALL(*router_->retry_state_, wouldRetryFromHeaders(_, _, _))
      .WillOnce(Return(RetryState::RetryDecision::NoRetry));
  EXPECT_CALL(encoder2.stream_, resetStream(_));
  response_decoder1->decodeHeaders(
      Http::ResponseHeaderMapPtr{new Http::TestResponseHeaderMapImpl{{":status", "200"}}}, true);
  EXPECT_EQ(0U, router_->upstreamRequests().size());
}

// Verify that an attempt the client abandons during the upload is not reported, since the host
// never had the whole request.
TEST_F(RouterTest, UpstreamRequestResultNotReportedForDisconnectDuringUpload) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  auto result_data = std::make_unique<Upstream::MockHostLbPolicyData>(
      /*receives_orca_load_report=*/false, /*receives_upstream_request_result=*/true);
  auto* result_data_raw_ptr = result_data.get();
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(result_data));
  EXPECT_CALL(*result_data_raw_ptr, onUpstreamRequestResult(_)).Times(0);

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  test_time_.advanceTimeWait(std::chrono::milliseconds(10));
  router_->onDestroy();
}

// Verify that an attempt the client abandons after the whole request was sent reports no status and
// the time since then.
TEST_F(RouterTest, UpstreamRequestResultOnDisconnectAfterRequest) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  auto result_data = std::make_unique<Upstream::MockHostLbPolicyData>(
      /*receives_orca_load_report=*/false, /*receives_upstream_request_result=*/true);
  auto* result_data_raw_ptr = result_data.get();
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(result_data));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  test_time_.advanceTimeWait(std::chrono::milliseconds(7));

  EXPECT_CALL(*result_data_raw_ptr, onUpstreamRequestResult(_))
      .WillOnce([](const Upstream::UpstreamRequestResult& result) {
        EXPECT_EQ(std::nullopt, result.response_code);
        EXPECT_EQ(std::chrono::milliseconds(7), result.latency);
      });
  router_->onDestroy();
}

// Verify that an attempt that never sent a request byte to the host is not reported.
TEST_F(RouterTest, UpstreamRequestResultNotReportedWithoutRequestSent) {
  auto result_data = std::make_unique<Upstream::MockHostLbPolicyData>(
      /*receives_orca_load_report=*/false, /*receives_upstream_request_result=*/true);
  auto* result_data_raw_ptr = result_data.get();
  cm_.thread_local_cluster_.conn_pool_.host_->addLbPolicyData(std::move(result_data));

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::StreamDecoder&, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        callbacks.onPoolFailure(ConnectionPool::PoolFailureReason::RemoteConnectionFailure, "",
                                cm_.thread_local_cluster_.conn_pool_.host_);
        return nullptr;
      });
  EXPECT_CALL(*result_data_raw_ptr, onUpstreamRequestResult(_)).Times(0);

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
}

// Verify that RemoteResetNoError after response headers have been sent downstream
// (downstream_response_started_ = true) resets the downstream stream without error flags.
TEST_F(RouterTest, RemoteResetNoErrorAfterResponseStarted) {
  allowRequestCompleteReport();
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(callbacks_, removeDownstreamWatermarkCallbacks(_));
  EXPECT_CALL(callbacks_, addDownstreamWatermarkCallbacks(_));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)));
  router_->decodeHeaders(headers, false);

  // Upstream sends response headers (not end_stream), setting downstream_response_started_.
  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers), false);

  // RemoteResetNoError arrives — should reset downstream stream, no error.
  EXPECT_CALL(callbacks_, resetStream(Http::StreamResetReason::RemoteResetNoError, _));
  encoder.stream_.resetStream(Http::StreamResetReason::RemoteResetNoError);

  // No error response flags should be set.
  EXPECT_FALSE(
      callbacks_.stream_info_.hasResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRemoteReset));

  router_->onDestroy();
}

// Verify that RemoteResetNoError before the downstream response has started (defensive case)
// sends a local reply instead of silently dropping the request.
TEST_F(RouterTest, RemoteResetNoErrorBeforeResponseStarted) {
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);

  EXPECT_CALL(callbacks_, removeDownstreamWatermarkCallbacks(_));
  EXPECT_CALL(callbacks_, addDownstreamWatermarkCallbacks(_));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)));
  router_->decodeHeaders(headers, true);

  // RemoteResetNoError arrives before any response headers — should trigger IS_ENVOY_BUG
  // and send a local reply to avoid a downstream request hang.
  EXPECT_ENVOY_BUG(encoder.stream_.resetStream(Http::StreamResetReason::RemoteResetNoError),
                   "RemoteResetNoError should not be raised unless the entire "
                   "response was received already.");

  router_->onDestroy();
}

enum class BufferedResponseEnd { Headers, Data, Trailers };

class RouterDeferredResetTest
    : public RouterTest,
      public testing::WithParamInterface<std::tuple<BufferedResponseEnd, bool, bool>> {};

INSTANTIATE_TEST_SUITE_P(ResponseEnd, RouterDeferredResetTest,
                         testing::Combine(testing::Values(BufferedResponseEnd::Headers,
                                                          BufferedResponseEnd::Data,
                                                          BufferedResponseEnd::Trailers),
                                          testing::Bool(), testing::Bool()));

// Completing the upstream response removes the request and synchronously destroys its filters.
// Returning from the encoder callback must not deliver the deferred reset and remove it again.
TEST_P(RouterDeferredResetTest, BufferedUpstreamResponseDoesNotRemoveRequestTwice) {
  TestScopedRuntime runtime;
  runtime.mergeValues({{"envoy.reloadable_features.filter_manager_defer_no_error_reset", "true"},
                       {"envoy.reloadable_features.filter_manager_per_filter_buffer",
                        std::get<1>(GetParam()) ? "true" : "false"}});
  const auto response_end = std::get<0>(GetParam());
  auto filter = std::make_shared<testing::StrictMock<Http::MockStreamEncoderFilter>>();
  EXPECT_CALL(*filter, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter, encodeComplete());
  bool filters_destroyed = false;
  EXPECT_CALL(*filter, onDestroy()).WillOnce([&] { filters_destroyed = true; });
  EXPECT_CALL(*cm_.thread_local_cluster_.cluster_.info_, createFilterChain(_))
      .WillOnce([&](Http::FilterChainFactoryCallbacks& callbacks) {
        callbacks.addStreamEncoderFilter(filter);
        callbacks.addStreamDecoderFilter(std::make_shared<UpstreamCodecFilter>());
        return true;
      });

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http2);
  EXPECT_CALL(callbacks_, addDownstreamWatermarkCallbacks(_));
  bool watermark_callbacks_removed = false;
  EXPECT_CALL(callbacks_, removeDownstreamWatermarkCallbacks(_)).WillOnce([&] {
    watermark_callbacks_removed = true;
  });
  EXPECT_CALL(callbacks_, resetStream(_, _)).Times(0);
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)));
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, std::get<2>(GetParam()));
  ASSERT_EQ(1, router_->upstreamRequests().size());
  auto* upstream_request = router_->upstreamRequests().front().get();
  EXPECT_CALL(callbacks_.dispatcher_, deferredDelete_(upstream_request));
  // Queue a read disable before headers reach the router, including when headers themselves
  // are held until after the codec reset.
  upstream_request->readDisableOrDefer(true);

  bool response_complete = false;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  if (response_end == BufferedResponseEnd::Headers) {
    EXPECT_CALL(*filter, encodeHeaders(_, true))
        .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
    EXPECT_CALL(callbacks_, encodeHeaders_(_, true)).WillOnce([&] { response_complete = true; });
  } else {
    EXPECT_CALL(*filter, encodeHeaders(_, false))
        .WillOnce(Return(Http::FilterHeadersStatus::Continue));
    EXPECT_CALL(callbacks_, encodeHeaders_(_, false));
  }
  response_decoder->decodeHeaders(std::make_unique<Http::TestResponseHeaderMapImpl>(
                                      Http::TestResponseHeaderMapImpl{{":status", "200"}}),
                                  response_end == BufferedResponseEnd::Headers);

  if (response_end == BufferedResponseEnd::Data) {
    EXPECT_CALL(*filter, encodeData(_, true))
        .WillOnce(Return(Http::FilterDataStatus::StopIterationAndBuffer));
    EXPECT_CALL(callbacks_, encodeData(BufferString("buffered response"), true)).WillOnce([&] {
      response_complete = true;
    });
    Buffer::OwnedImpl data("buffered response");
    response_decoder->decodeData(data, true);
  } else if (response_end == BufferedResponseEnd::Trailers) {
    EXPECT_CALL(*filter, encodeTrailers(_))
        .WillOnce(Return(Http::FilterTrailersStatus::StopIteration));
    EXPECT_CALL(callbacks_, encodeTrailers_(ContainsHeader("trailer", "value"))).WillOnce([&] {
      response_complete = true;
    });
    response_decoder->decodeTrailers(std::make_unique<Http::TestResponseTrailerMapImpl>(
        Http::TestResponseTrailerMapImpl{{"trailer", "value"}}));
  }

  EXPECT_CALL(encoder.stream_, resetStream(Http::StreamResetReason::RemoteResetNoError));
  EXPECT_CALL(encoder.stream_, resetStream(Http::StreamResetReason::LocalReset)).Times(0);
  encoder.stream_.resetStream(Http::StreamResetReason::RemoteResetNoError);
  EXPECT_TRUE(watermark_callbacks_removed);
  EXPECT_FALSE(filter->callbacks_->upstreamCallbacks()->upstream().has_value());
  EXPECT_FALSE(upstream_request->createPerTryTimeoutOnRequestComplete());
  EXPECT_FALSE(response_complete);
  EXPECT_FALSE(filters_destroyed);
  EXPECT_EQ(1, router_->upstreamRequests().size());

  filter->callbacks_->continueEncoding();
  EXPECT_TRUE(response_complete);
  EXPECT_TRUE(filters_destroyed);
  EXPECT_TRUE(router_->upstreamRequests().empty());
  router_->onDestroy();
}

class RouterDeferredResetTimerTest
    : public RouterTest,
      public testing::WithParamInterface<std::tuple<BufferedResponseEnd, bool>> {
public:
  ~RouterDeferredResetTimerTest() override {
    // Requests can own timers on timer_dispatcher_, which must outlive their destruction.
    router_->onDestroy();
    callbacks_.dispatcher_.clearDeferredDeleteList();
  }

  void advancePastUpstreamDeadlines() {
    test_time_.advanceTimeAndRun(std::chrono::seconds(2), *timer_dispatcher_,
                                 Event::Dispatcher::RunType::NonBlock);
  }

  Api::ApiPtr timer_api_{Api::createApiForTest(test_time_.timeSystem())};
  Event::DispatcherPtr timer_dispatcher_{timer_api_->allocateDispatcher("upstream_deadlines")};
};

INSTANTIATE_TEST_SUITE_P(ResponseEnd, RouterDeferredResetTimerTest,
                         testing::Combine(testing::Values(BufferedResponseEnd::Headers,
                                                          BufferedResponseEnd::Data,
                                                          BufferedResponseEnd::Trailers),
                                          testing::Bool()));

TEST_P(RouterDeferredResetTimerTest, BufferedCleanResponseDrainsWithoutUpstreamTimeouts) {
  TestScopedRuntime runtime;
  runtime.mergeValues({{"envoy.reloadable_features.filter_manager_defer_no_error_reset", "true"},
                       {"envoy.reloadable_features.filter_manager_per_filter_buffer",
                        std::get<1>(GetParam()) ? "true" : "false"}});
  const auto response_end = std::get<0>(GetParam());
  ON_CALL(callbacks_.route_->route_entry_, timeout())
      .WillByDefault(Return(std::chrono::milliseconds(0)));
  callbacks_.route_->route_entry_.retry_policy_->per_try_timeout_ = std::chrono::milliseconds(100);
  callbacks_.route_->route_entry_.retry_policy_->per_try_idle_timeout_ =
      std::chrono::milliseconds(100);
  setUpstreamMaxStreamDuration(1000);
  uint32_t timers_created = 0;
  EXPECT_CALL(callbacks_.dispatcher_, createTimer_(_)).WillRepeatedly([&](Event::TimerCb callback) {
    ++timers_created;
    return timer_dispatcher_->createTimer(std::move(callback)).release();
  });

  auto filter = std::make_shared<testing::StrictMock<Http::MockStreamEncoderFilter>>();
  EXPECT_CALL(*filter, setEncoderFilterCallbacks(_));
  EXPECT_CALL(*filter, encodeComplete());
  EXPECT_CALL(*filter, onDestroy());
  EXPECT_CALL(*cm_.thread_local_cluster_.cluster_.info_, createFilterChain(_))
      .WillOnce([&](Http::FilterChainFactoryCallbacks& callbacks) {
        callbacks.addStreamEncoderFilter(filter);
        callbacks.addStreamDecoderFilter(std::make_shared<UpstreamCodecFilter>());
        return true;
      });
  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http2);
  EXPECT_CALL(callbacks_, addDownstreamWatermarkCallbacks(_));
  EXPECT_CALL(callbacks_, removeDownstreamWatermarkCallbacks(_));
  EXPECT_CALL(callbacks_, resetStream(_, _)).Times(0);
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginTimeout, _))
      .Times(0);
  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);
  EXPECT_EQ(3, timers_created);

  bool response_complete = false;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(testing::Ne(Upstream::Outlier::Result::LocalOriginTimeout),
                        std::optional<uint64_t>(200)));
  if (response_end == BufferedResponseEnd::Headers) {
    EXPECT_CALL(*filter, encodeHeaders(_, true))
        .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
    EXPECT_CALL(callbacks_, encodeHeaders_(_, true)).WillOnce([&] { response_complete = true; });
  } else {
    EXPECT_CALL(*filter, encodeHeaders(_, false))
        .WillOnce(Return(Http::FilterHeadersStatus::Continue));
    EXPECT_CALL(callbacks_, encodeHeaders_(_, false));
  }
  response_decoder->decodeHeaders(std::make_unique<Http::TestResponseHeaderMapImpl>(
                                      Http::TestResponseHeaderMapImpl{{":status", "200"}}),
                                  response_end == BufferedResponseEnd::Headers);

  Buffer::OwnedImpl held_data;
  if (response_end == BufferedResponseEnd::Data) {
    EXPECT_CALL(*filter, encodeData(_, true)).WillOnce([&](Buffer::Instance& data, bool) {
      held_data.move(data);
      return Http::FilterDataStatus::StopIterationNoBuffer;
    });
    Buffer::OwnedImpl data("buffered response");
    response_decoder->decodeData(data, true);
  } else if (response_end == BufferedResponseEnd::Trailers) {
    EXPECT_CALL(*filter, encodeTrailers(_))
        .WillOnce(Return(Http::FilterTrailersStatus::StopIteration));
    EXPECT_CALL(callbacks_, encodeTrailers_(ContainsHeader("trailer", "value"))).WillOnce([&] {
      response_complete = true;
    });
    response_decoder->decodeTrailers(std::make_unique<Http::TestResponseTrailerMapImpl>(
        Http::TestResponseTrailerMapImpl{{"trailer", "value"}}));
  }
  encoder.stream_.resetStream(Http::StreamResetReason::RemoteResetNoError);
  advancePastUpstreamDeadlines();
  EXPECT_FALSE(response_complete);
  ASSERT_EQ(1, router_->upstreamRequests().size());

  if (response_end == BufferedResponseEnd::Data) {
    EXPECT_CALL(callbacks_, encodeData(BufferString("buffered "), false));
    Buffer::OwnedImpl chunk;
    chunk.move(held_data, 9);
    filter->callbacks_->injectEncodedDataToFilterChain(chunk, false);
    // Partial delivery must not re-arm the idle timer while the final data is still held.
    advancePastUpstreamDeadlines();
    ASSERT_EQ(1, router_->upstreamRequests().size());
    EXPECT_CALL(callbacks_, encodeData(BufferString("response"), true)).WillOnce([&] {
      response_complete = true;
    });
    filter->callbacks_->injectEncodedDataToFilterChain(held_data, true);
  } else {
    filter->callbacks_->continueEncoding();
  }
  EXPECT_TRUE(response_complete);
  EXPECT_TRUE(router_->upstreamRequests().empty());
  EXPECT_EQ(3, timers_created);
  EXPECT_EQ(0, cm_.thread_local_cluster_.conn_pool_.host_->stats().rq_timeout_.value());
}

class CustomRetryStateTestPolicy : public TestRetryPolicy {
public:
  RetryStatePtr createRetryState(Http::RequestHeaderMap&, const Upstream::ClusterInfo&,
                                 Server::Configuration::CommonFactoryContext&, Event::Dispatcher&,
                                 Upstream::ResourcePriority,
                                 OptRef<StreamInfo::StreamInfo> stream_info) const override {
    create_called_ = true;
    received_stream_info_ = stream_info.ptr();
    auto state = std::make_unique<NiceMock<MockRetryState>>();
    ON_CALL(*state, enabled()).WillByDefault(Return(true));
    EXPECT_CALL(*state, isAutomaticallyConfiguredForHttp3()).WillOnce(Return(true));
    return state;
  }

  mutable bool create_called_{false};
  mutable StreamInfo::StreamInfo* received_stream_info_{nullptr};
};

TEST_F(RouterTest, ProdFilterDelegatesToRetryPolicyCreateRetryState) {
  auto custom_policy = std::make_shared<CustomRetryStateTestPolicy>();
  RetryPolicyConstSharedPtr policy_ptr = custom_policy;
  ON_CALL(callbacks_.route_->route_entry_, retryPolicy()).WillByDefault(ReturnRef(policy_ptr));

  ProdFilter prod_filter(config_, config_->default_stats_);
  prod_filter.setDecoderFilterCallbacks(callbacks_);

  NiceMock<Http::MockRequestEncoder> encoder;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder, &response_decoder, Http::Protocol::Http10);
  EXPECT_CALL(callbacks_, removeDownstreamWatermarkCallbacks(_));
  EXPECT_CALL(callbacks_, addDownstreamWatermarkCallbacks(_));
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)));

  Http::TestRequestHeaderMapImpl headers;
  HttpTestUtility::addDefaultHeaders(headers);
  prod_filter.decodeHeaders(headers, true);

  EXPECT_TRUE(custom_policy->create_called_);
  EXPECT_EQ(&callbacks_.stream_info_, custom_policy->received_stream_info_);

  prod_filter.onDestroy();
}

TEST_F(RouterTest, RetryBufferOverflowDrainsKeptBodyWithPerFilterBuffer) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.filter_manager_per_filter_buffer", "true"}});
  recreateFilter();

  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true)).WillOnce([&](Buffer::Instance& data, bool) {
    decoding_buffer.move(data);
  });
  EXPECT_CALL(callbacks_, modifyDecodingBuffer(_))
      .WillOnce(
          [&](std::function<void(Buffer::Instance&)> callback) { callback(decoding_buffer); });
  EXPECT_CALL(callbacks_.route_->route_entry_, requestBodyBufferLimit()).WillOnce(Return(50));

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  // Kept for a retry: within the limit.
  Buffer::OwnedImpl buf1(std::string(40, 'x'));
  EXPECT_CALL(*router_->retry_state_, enabled()).Times(2).WillRepeatedly(Return(true));
  router_->decodeData(buf1, false);
  EXPECT_EQ(40U, decoding_buffer.length());

  // Over the limit with the upstream still active: retries are given up, the kept body is dropped
  // and the new frame still goes upstream.
  Buffer::OwnedImpl buf2(std::string(15, 'y'));
  EXPECT_CALL(encoder1, encodeData(BufferString(std::string(15, 'y')), true));
  router_->decodeData(buf2, true);
  EXPECT_EQ(0U, decoding_buffer.length());
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("retry_or_shadow_abandoned")
                    .value());

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers), true);
  EXPECT_TRUE(verifyHostUpstreamStats(1, 0));
}

TEST_F(RouterTest, RetryBufferOverflowKeepsKeptBodyWithoutPerFilterBuffer) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.filter_manager_per_filter_buffer", "false"}});
  recreateFilter();

  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true)).WillOnce([&](Buffer::Instance& data, bool) {
    decoding_buffer.move(data);
  });
  EXPECT_CALL(callbacks_, modifyDecodingBuffer(_)).Times(0);
  EXPECT_CALL(callbacks_.route_->route_entry_, requestBodyBufferLimit()).WillOnce(Return(50));

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  Buffer::OwnedImpl buf1(std::string(40, 'x'));
  EXPECT_CALL(*router_->retry_state_, enabled()).Times(2).WillRepeatedly(Return(true));
  router_->decodeData(buf1, false);

  // Without per-filter buffer the kept body is left in place, as before.
  Buffer::OwnedImpl buf2(std::string(15, 'y'));
  EXPECT_CALL(encoder1, encodeData(BufferString(std::string(15, 'y')), true));
  router_->decodeData(buf2, true);
  EXPECT_EQ(40U, decoding_buffer.length());

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers), true);
}

TEST_F(RouterTest, RetryBufferOverflowKeepsDecodingBufferWhenItIsDataWithPerFilterBuffer) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.filter_manager_per_filter_buffer", "true"}});
  recreateFilter();

  // The frame is the router's own buffer replayed after a stop-all; it must still go upstream.
  Buffer::OwnedImpl body_data(std::string(60, 'x'));
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&body_data));
  EXPECT_CALL(callbacks_, modifyDecodingBuffer(_)).Times(0);
  EXPECT_CALL(callbacks_.route_->route_entry_, requestBodyBufferLimit()).WillOnce(Return(50));

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  EXPECT_CALL(*router_->retry_state_, enabled()).WillOnce(Return(true));
  EXPECT_CALL(encoder1, encodeData(BufferString(std::string(60, 'x')), true));
  router_->decodeData(body_data, true);

  Http::ResponseHeaderMapPtr response_headers(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers), true);
}

TEST_F(RouterTest, ResponseEndingRetriesDropsKeptBodyWithPerFilterBuffer) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.filter_manager_per_filter_buffer", "true"}});
  recreateFilter();

  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true)).WillOnce([&](Buffer::Instance& data, bool) {
    decoding_buffer.move(data);
  });
  EXPECT_CALL(callbacks_, modifyDecodingBuffer(_))
      .WillOnce(
          [&](std::function<void(Buffer::Instance&)> callback) { callback(decoding_buffer); });

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  Buffer::OwnedImpl buf1(std::string(40, 'x'));
  EXPECT_CALL(*router_->retry_state_, enabled()).WillRepeatedly(Return(true));
  router_->decodeData(buf1, false);
  EXPECT_EQ(40U, decoding_buffer.length());

  // The response ends retries before the request ends.
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(
      Http::ResponseHeaderMapPtr{new Http::TestResponseHeaderMapImpl{{":status", "200"}}}, false);

  Buffer::OwnedImpl buf2(std::string(15, 'y'));
  EXPECT_CALL(encoder1, encodeData(BufferString(std::string(15, 'y')), true));
  router_->decodeData(buf2, true);
  EXPECT_EQ(0U, decoding_buffer.length());

  Buffer::OwnedImpl response_body("done");
  response_decoder->decodeData(response_body, true);
}

TEST_F(RouterTest, ResponseEndingRetriesKeepsKeptBodyWithoutPerFilterBuffer) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.filter_manager_per_filter_buffer", "false"}});
  recreateFilter();

  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true)).WillOnce([&](Buffer::Instance& data, bool) {
    decoding_buffer.move(data);
  });
  EXPECT_CALL(callbacks_, modifyDecodingBuffer(_)).Times(0);

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  Buffer::OwnedImpl buf1(std::string(40, 'x'));
  EXPECT_CALL(*router_->retry_state_, enabled()).WillRepeatedly(Return(true));
  router_->decodeData(buf1, false);
  EXPECT_EQ(40U, decoding_buffer.length());

  // The response ends retries before the request ends.
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(
      Http::ResponseHeaderMapPtr{new Http::TestResponseHeaderMapImpl{{":status", "200"}}}, false);

  Buffer::OwnedImpl buf2(std::string(15, 'y'));
  EXPECT_CALL(encoder1, encodeData(BufferString(std::string(15, 'y')), true));
  router_->decodeData(buf2, true);
  EXPECT_EQ(40U, decoding_buffer.length());

  Buffer::OwnedImpl response_body("done");
  response_decoder->decodeData(response_body, true);
}

TEST_F(RouterTest, KeptBodyNotDroppedWhenDecodingBufferHoldsOtherFiltersData) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.filter_manager_per_filter_buffer", "true"}});
  recreateFilter();

  Buffer::OwnedImpl decoding_buffer;
  EXPECT_CALL(callbacks_, decodingBuffer()).WillRepeatedly(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, true)).WillOnce([&](Buffer::Instance& data, bool) {
    decoding_buffer.move(data);
  });
  EXPECT_CALL(callbacks_, modifyDecodingBuffer(_)).Times(0);

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);

  Buffer::OwnedImpl buf1(std::string(40, 'x'));
  EXPECT_CALL(*router_->retry_state_, enabled()).WillRepeatedly(Return(true));
  router_->decodeData(buf1, false);
  EXPECT_EQ(40U, decoding_buffer.length());

  // The filter manager latched the shared buffer, so it also holds an earlier filter's data.
  decoding_buffer.add("zz");

  // The response ends retries before the request ends.
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(
      Http::ResponseHeaderMapPtr{new Http::TestResponseHeaderMapImpl{{":status", "200"}}}, false);

  Buffer::OwnedImpl buf2(std::string(15, 'y'));
  EXPECT_CALL(encoder1, encodeData(BufferString(std::string(15, 'y')), true));
  router_->decodeData(buf2, true);
  EXPECT_EQ(42U, decoding_buffer.length());

  Buffer::OwnedImpl response_body("done");
  response_decoder->decodeData(response_body, true);
}

TEST_F(RouterTest, GetEffectiveRetryPolicyUsesInitialClusterAcrossCrossClusterRetries) {
  auto initial_cluster_policy = std::make_shared<NiceMock<TestRetryPolicy>>();
  initial_cluster_policy->refresh_cluster_on_retry_ = true;
  auto predicate = std::make_shared<NiceMock<MockRetryOptionsPredicate>>();
  initial_cluster_policy->retry_options_predicates_.push_back(predicate);
  cm_.thread_local_cluster_.cluster_.info_->retry_policy_ = initial_cluster_policy.get();

  NiceMock<Upstream::MockThreadLocalCluster> alt_cluster;
  alt_cluster.cluster_.info_->name_ = "alt_cluster";
  alt_cluster.cluster_.info_->retry_policy_ = nullptr;
  ON_CALL(alt_cluster, chooseHost(_)).WillByDefault([&alt_cluster] {
    return Upstream::HostSelectionResponse{alt_cluster.lb_.host_};
  });

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  // First retry: refreshRouteCluster switches to alt_cluster (which has no cluster retry policy),
  // moving the initial cluster into expired_clusters_.
  EXPECT_CALL(*predicate, updateOptions(_))
      .WillOnce(Return(Upstream::RetryOptionsPredicate::UpdateOptionsReturn{std::nullopt}));
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  ASSERT(response_decoder);
  response_decoder->decodeHeaders(std::move(response_headers1), true);

  EXPECT_CALL(callbacks_.downstream_callbacks_, refreshRouteCluster()).WillOnce([this]() {
    callbacks_.route_->route_entry_.cluster_name_ = "alt_cluster";
  });
  EXPECT_CALL(cm_, getThreadLocalCluster(absl::string_view("alt_cluster")))
      .WillOnce(Return(&alt_cluster));

  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(
      alt_cluster.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  EXPECT_CALL(alt_cluster.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder2, alt_cluster.conn_pool_.host_, upstream_stream_info_,
                              Http::Protocol::Http10);
        return nullptr;
      });
  router_->retry_state_->callback_();

  // Second retry: cluster_ is now alt_cluster, so getEffectiveRetryPolicy() still returns the
  // cached initial cluster retry policy and runs its predicate.
  auto updated_options = std::make_shared<Network::Socket::Options>();
  EXPECT_CALL(*predicate, updateOptions(_))
      .WillOnce(Return(Upstream::RetryOptionsPredicate::UpdateOptionsReturn{updated_options}));
  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(alt_cluster.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  response_decoder->decodeHeaders(std::move(response_headers2), true);
  EXPECT_EQ(updated_options, router_->upstreamSocketOptions());
  router_->onDestroy();
}

TEST_F(RouterTest, RetryStatePerAttemptHooksAndResponseHeaderModification) {
  setIncludeAttemptCountInRequest(true);
  setIncludeAttemptCountInResponse(true);
  ON_CALL(*callbacks_.route_->virtual_host_, includeIsTimeoutRetryHeader())
      .WillByDefault(Return(true));

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  allowRequestCompleteReport();
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  ASSERT(response_decoder);
  response_decoder->decodeHeaders(std::move(response_headers1), true);

  EXPECT_CALL(*router_->retry_state_, onRetryAttempt(_, Ref(callbacks_.stream_info_)))
      .WillOnce([](Http::RequestHeaderMap& req_headers, StreamInfo::StreamInfo&) {
        req_headers.setCopy(Http::LowerCaseString("x-prepared"), "candidate-2");
      });

  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder, Http::Protocol::Http10);
  EXPECT_CALL(encoder2, encodeHeaders(_, true))
      .WillOnce([](const Http::RequestHeaderMap& retry_headers, bool) -> Http::Status {
        EXPECT_EQ("2", retry_headers.getEnvoyAttemptCountValue());
        EXPECT_EQ("false", retry_headers.getEnvoyIsTimeoutRetryValue());
        EXPECT_EQ(
            "candidate-2",
            retry_headers.get(Http::LowerCaseString("x-prepared"))[0]->value().getStringView());
        return Http::okStatus();
      });

  auto unrefreshed_route = std::make_shared<NiceMock<MockRoute>>();
  unrefreshed_route->route_entry_.cluster_name_ = "wrong_cluster";
  ON_CALL(callbacks_, routeSharedPtr()).WillByDefault(Return(unrefreshed_route));
  EXPECT_CALL(callbacks_.downstream_callbacks_, refreshRouteCluster()).Times(0);

  router_->retry_state_->callback_();

  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  testing::Sequence completion_seq;
  EXPECT_CALL(*router_->retry_state_, onRetryComplete(Ref(callbacks_.stream_info_)))
      .InSequence(completion_seq);
  EXPECT_CALL(*router_->retry_state_, onResponseHeaders(_, Ref(callbacks_.stream_info_)))
      .InSequence(completion_seq)
      .WillOnce([](Http::ResponseHeaderMap& resp_headers, StreamInfo::StreamInfo&) {
        EXPECT_EQ("2", resp_headers.getEnvoyAttemptCountValue());
        resp_headers.setCopy(Http::LowerCaseString("x-routed-model"), "candidate-2");
      });
  EXPECT_CALL(callbacks_, encodeHeaders_(_, true))
      .WillOnce([](Http::ResponseHeaderMap& resp_headers, bool) {
        EXPECT_EQ("2", resp_headers.getEnvoyAttemptCountValue());
        EXPECT_EQ(
            "candidate-2",
            resp_headers.get(Http::LowerCaseString("x-routed-model"))[0]->value().getStringView());
      });
  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers2), true);
}

TEST_F(RouterTest,
       RetryRefreshesAutoSniAndClearsStaleRouterAutoSniWhenSwitchingToNonAutoSniCluster) {
  envoy::config::core::v3::UpstreamHttpProtocolOptions upstream_options;
  upstream_options.set_auto_sni(true);
  upstream_options.set_auto_san_validation(true);
  cm_.thread_local_cluster_.cluster_.info_->upstream_http_protocol_options_ = upstream_options;
  callbacks_.route_->route_entry_.retry_policy_->refresh_cluster_on_retry_ = true;

  NiceMock<Upstream::MockThreadLocalCluster> fallback_cluster;
  fallback_cluster.cluster_.info_->name_ = "fallback_no_auto_sni";
  fallback_cluster.cluster_.info_->upstream_http_protocol_options_ = std::nullopt;

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  setRequestMetadata({{"model", "model-a"}});
  Http::TestRequestHeaderMapImpl headers{{":authority", "model-a.example.com"},
                                         {"x-envoy-retry-on", "5xx"},
                                         {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setHost("model-a.example.com");
  router_->decodeHeaders(headers, true);

  ASSERT_NE(nullptr, router_->upstreamTransportSocketOptions());
  EXPECT_EQ("model-a.example.com",
            router_->upstreamTransportSocketOptions()->serverNameOverride().value_or(""));
  EXPECT_THAT(router_->upstreamTransportSocketOptions()->verifySubjectAltNameListOverride(),
              testing::ElementsAre("model-a.example.com"));

  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  ASSERT(response_decoder);
  response_decoder->decodeHeaders(std::move(response_headers1), true);

  EXPECT_CALL(*router_->retry_state_, onRetryAttempt(_, Ref(callbacks_.stream_info_)))
      .WillOnce([](Http::RequestHeaderMap& request_headers,
                   StreamInfo::StreamInfo& downstream_stream_info) {
        request_headers.setHost("10.0.0.1:443");
        Protobuf::Struct lb_meta;
        (*lb_meta.mutable_fields())["model"].set_string_value("model-b");
        downstream_stream_info.setDynamicMetadata(Envoy::Config::MetadataFilters::get().ENVOY_LB,
                                                  lb_meta);
      });
  EXPECT_CALL(callbacks_.downstream_callbacks_, refreshRouteCluster()).WillOnce([this]() {
    callbacks_.route_->route_entry_.cluster_name_ = "fallback_no_auto_sni";
  });
  EXPECT_CALL(cm_, getThreadLocalCluster(absl::string_view("fallback_no_auto_sni")))
      .WillOnce(Return(&fallback_cluster));
  EXPECT_CALL(fallback_cluster, chooseHost(_))
      .WillOnce([&](Upstream::LoadBalancerContext* lb_context) -> Upstream::HostSelectionResponse {
        // Stale Attempt 1 router-generated SNI/SAN must be cleared when switching to a cluster
        // without auto_sni / auto_san_validation.
        EXPECT_EQ(nullptr, lb_context->upstreamTransportSocketOptions());
        auto verify_retry_criteria = [](const Router::MetadataMatchCriteria* retry_criteria) {
          ASSERT_NE(nullptr, retry_criteria);
          ASSERT_FALSE(retry_criteria->metadataMatchCriteria().empty());
          EXPECT_EQ("model-b",
                    retry_criteria->metadataMatchCriteria()[0]->value().value().string_value());
        };
        verify_retry_criteria(lb_context->metadataMatchCriteria());
        return Upstream::HostSelectionResponse{fallback_cluster.lb_.host_};
      });

  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(
      fallback_cluster.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  EXPECT_CALL(fallback_cluster.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder2, fallback_cluster.conn_pool_.host_, upstream_stream_info_,
                              Http::Protocol::Http10);
        return nullptr;
      });
  EXPECT_CALL(encoder2, encodeHeaders(_, true));

  router_->retry_state_->callback_();

  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
      .WillOnce(Return(RetryStatus::No));
  Http::ResponseHeaderMapPtr response_headers2(
      new Http::TestResponseHeaderMapImpl{{":status", "200"}});
  // allowRequestCompleteReport() only covers the default host, and the final response comes from
  // the fallback host.
  EXPECT_CALL(fallback_cluster.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestComplete, _));
  EXPECT_CALL(fallback_cluster.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(200)));
  response_decoder->decodeHeaders(std::move(response_headers2), true);
}

TEST_F(RouterTest, RetryRefreshTransportAndLbRuntimeGuardDisabledPreservesInitialState) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.router_refresh_transport_and_lb_on_retry", "false"}});
  recreateFilter();

  envoy::config::core::v3::UpstreamHttpProtocolOptions upstream_options;
  upstream_options.set_auto_sni(true);
  cm_.thread_local_cluster_.cluster_.info_->upstream_http_protocol_options_ = upstream_options;

  callbacks_.route_->route_entry_.retry_policy_->refresh_cluster_on_retry_ = true;
  ON_CALL(callbacks_.stream_info_, shouldSchemeMatchUpstream()).WillByDefault(Return(true));

  auto ssl_ctx = std::make_shared<NiceMock<Ssl::MockClientContext>>();
  NiceMock<Network::MockTransportSocketFactory> tls_socket_factory;
  ON_CALL(tls_socket_factory, sslCtx()).WillByDefault(Return(ssl_ctx));
  ON_CALL(*cm_.thread_local_cluster_.lb_.host_, transportSocketFactory())
      .WillByDefault(ReturnRef(tls_socket_factory));
  ON_CALL(*cm_.thread_local_cluster_.conn_pool_.host_, transportSocketFactory())
      .WillByDefault(ReturnRef(tls_socket_factory));

  NiceMock<Upstream::MockThreadLocalCluster> plaintext_cluster;
  plaintext_cluster.cluster_.info_->name_ = "plaintext_fallback";
  plaintext_cluster.lb_.host_->cluster_.name_ = "plaintext_fallback";
  plaintext_cluster.conn_pool_.host_->cluster_.name_ = "plaintext_fallback";

  Protobuf::Struct initial_lb_meta;
  (*initial_lb_meta.mutable_fields())["model"].set_string_value("model-a");
  callbacks_.stream_info_.setDynamicMetadata(Envoy::Config::MetadataFilters::get().ENVOY_LB,
                                             initial_lb_meta);

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_, chooseHost(_))
      .WillOnce(
          [this](Upstream::LoadBalancerContext* lb_context) -> Upstream::HostSelectionResponse {
            auto verify_initial_criteria = [](const Router::MetadataMatchCriteria* criteria) {
              ASSERT_NE(nullptr, criteria);
              ASSERT_FALSE(criteria->metadataMatchCriteria().empty());
              EXPECT_EQ("model-a",
                        criteria->metadataMatchCriteria()[0]->value().value().string_value());
            };
            verify_initial_criteria(lb_context->metadataMatchCriteria());
            return Upstream::HostSelectionResponse{cm_.thread_local_cluster_.lb_.host_};
          });
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{":authority", "model-a.example.com"},
                                         {"x-envoy-retry-on", "5xx"},
                                         {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setHost("model-a.example.com");
  EXPECT_CALL(encoder1, encodeHeaders(_, true))
      .WillOnce([](const Http::RequestHeaderMap& encoded_headers, bool) {
        EXPECT_EQ("https", encoded_headers.getSchemeValue());
        return Http::okStatus();
      });
  router_->decodeHeaders(headers, true);

  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  ASSERT(response_decoder);
  response_decoder->decodeHeaders(std::move(response_headers1), true);

  EXPECT_CALL(*router_->retry_state_, onRetryAttempt(_, Ref(callbacks_.stream_info_)))
      .WillOnce([](Http::RequestHeaderMap& request_headers,
                   StreamInfo::StreamInfo& downstream_stream_info) {
        request_headers.setHost("model-b.example.com");
        Protobuf::Struct lb_meta;
        (*lb_meta.mutable_fields())["model"].set_string_value("model-b");
        downstream_stream_info.setDynamicMetadata(Envoy::Config::MetadataFilters::get().ENVOY_LB,
                                                  lb_meta);
      });
  EXPECT_CALL(callbacks_.downstream_callbacks_, refreshRouteCluster()).WillOnce([this]() {
    callbacks_.route_->route_entry_.cluster_name_ = "plaintext_fallback";
  });
  EXPECT_CALL(cm_, getThreadLocalCluster(absl::string_view("plaintext_fallback")))
      .WillOnce(Return(&plaintext_cluster));
  EXPECT_CALL(plaintext_cluster, chooseHost(_))
      .WillOnce([&](Upstream::LoadBalancerContext* lb_context) -> Upstream::HostSelectionResponse {
        auto verify_cached_criteria = [](const Router::MetadataMatchCriteria* criteria) {
          ASSERT_NE(nullptr, criteria);
          ASSERT_FALSE(criteria->metadataMatchCriteria().empty());
          EXPECT_EQ("model-a",
                    criteria->metadataMatchCriteria()[0]->value().value().string_value());
        };
        verify_cached_criteria(lb_context->metadataMatchCriteria());
        return Upstream::HostSelectionResponse{plaintext_cluster.lb_.host_};
      });

  NiceMock<Http::MockRequestEncoder> encoder2;
  EXPECT_CALL(
      plaintext_cluster.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  EXPECT_CALL(plaintext_cluster.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder2, plaintext_cluster.conn_pool_.host_, upstream_stream_info_,
                              Http::Protocol::Http10);
        return nullptr;
      });
  EXPECT_CALL(encoder2, encodeHeaders(_, true))
      .WillOnce([](const Http::RequestHeaderMap& encoded_headers, bool) {
        // Guard disabled: :scheme stays "https" from Attempt 1 even on plaintext fallback cluster.
        EXPECT_EQ("https", encoded_headers.getSchemeValue());
        return Http::okStatus();
      });

  router_->retry_state_->callback_();
  ASSERT_NE(nullptr, router_->upstreamTransportSocketOptions());
  EXPECT_EQ("model-a.example.com",
            router_->upstreamTransportSocketOptions()->serverNameOverride().value_or(""));

  router_->onDestroy();
}

TEST_F(RouterTest, HedgedRetryPreservesAutoSniAndTransportSocketOptions) {
  envoy::config::core::v3::UpstreamHttpProtocolOptions upstream_options;
  upstream_options.set_auto_sni(true);
  upstream_options.set_auto_san_validation(true);
  cm_.thread_local_cluster_.cluster_.info_->upstream_http_protocol_options_ = upstream_options;
  enableHedgeOnPerTryTimeout();

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder1 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder1 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder1, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess,
                        std::optional<uint64_t>(std::nullopt)))
      .Times(2);
  expectPerTryTimerCreate();
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{":authority", "model-a.example.com"},
                                         {"x-envoy-upstream-rq-per-try-timeout-ms", "5"}};
  HttpTestUtility::addDefaultHeaders(headers);
  headers.setHost("model-a.example.com");
  router_->decodeHeaders(headers, true);

  ASSERT_NE(nullptr, router_->upstreamTransportSocketOptions());
  EXPECT_EQ("model-a.example.com",
            router_->upstreamTransportSocketOptions()->serverNameOverride().value_or(""));
  EXPECT_THAT(router_->upstreamTransportSocketOptions()->verifySubjectAltNameListOverride(),
              testing::ElementsAre("model-a.example.com"));

  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(Upstream::Outlier::Result::LocalOriginRequestTimeout,
                        std::optional<uint64_t>(504)));
  EXPECT_CALL(encoder1.stream_, resetStream(_)).Times(0);
  router_->retry_state_->expectHedgedPerTryTimeoutRetry();
  per_try_timeout_->invokeCallback();

  EXPECT_CALL(*router_->retry_state_, onRetryAttempt(_, Ref(callbacks_.stream_info_)))
      .WillOnce([](Http::RequestHeaderMap& request_headers, StreamInfo::StreamInfo&) {
        request_headers.setHost("model-b.example.com");
      });

  NiceMock<Http::MockRequestEncoder> encoder2;
  Http::ResponseDecoder* response_decoder2 = nullptr;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder& decoder, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        response_decoder2 = &decoder;
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        callbacks.onPoolReady(encoder2, cm_.thread_local_cluster_.conn_pool_.host_,
                              upstream_stream_info_, Http::Protocol::Http10);
        return nullptr;
      });
  EXPECT_CALL(encoder2, encodeHeaders(_, true));
  expectPerTryTimerCreate();

  router_->retry_state_->callback_();

  // Hedged retries keep earlier attempts in flight, so FilterState SNI/SAN and
  // transport_socket_options_ remain pinned to Attempt 1.
  const auto* sni =
      callbacks_.stream_info_.filterState()
          ->getIndexedDataReadOnly<StreamInfo::FilterStateIndex::UpstreamServerName>();
  ASSERT_NE(nullptr, sni);
  EXPECT_EQ("model-a.example.com", sni->value());
  const auto* san =
      callbacks_.stream_info_.filterState()
          ->getIndexedDataReadOnly<StreamInfo::FilterStateIndex::UpstreamSubjectAltNames>();
  ASSERT_NE(nullptr, san);
  EXPECT_THAT(san->value(), testing::ElementsAre("model-a.example.com"));
  ASSERT_NE(nullptr, router_->upstreamTransportSocketOptions());
  EXPECT_EQ("model-a.example.com",
            router_->upstreamTransportSocketOptions()->serverNameOverride().value_or(""));
  EXPECT_THAT(router_->upstreamTransportSocketOptions()->verifySubjectAltNameListOverride(),
              testing::ElementsAre("model-a.example.com"));

  EXPECT_CALL(encoder1.stream_, resetStream(_));
  EXPECT_CALL(encoder2.stream_, resetStream(_));
  router_->onDestroy();
}

TEST_F(RouterTest, DeferredLocalReplyOnUpstreamAbortInvokesOnResponseHeadersOutOfStack) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_, newStream(_, _, _))
      .WillOnce([&](Http::ResponseDecoder&, Http::ConnectionPool::Callbacks& callbacks,
                    const Http::ConnectionPool::Instance::StreamOptions&)
                    -> Http::ConnectionPool::Cancellable* {
        EXPECT_CALL(*router_->retry_state_, onHostAttempted(_));
        EXPECT_CALL(*router_->retry_state_, shouldRetryReset(_, _, _, _))
            .WillOnce(Return(RetryStatus::No));
        EXPECT_CALL(*router_->retry_state_, onRetryComplete(Ref(callbacks_.stream_info_)));
        callbacks.onPoolFailure(Http::ConnectionPool::PoolFailureReason::RemoteConnectionFailure,
                                "connect_fail", cm_.thread_local_cluster_.conn_pool_.host_);
        return nullptr;
      });

  std::function<void(Http::ResponseHeaderMap&)> deferred_modify_headers;
  EXPECT_CALL(callbacks_, sendLocalReply(Http::Code::ServiceUnavailable, _, _, _, _))
      .WillOnce([&](Http::Code, absl::string_view,
                    std::function<void(Http::ResponseHeaderMap&)> modify_headers,
                    const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        // Capture modify_headers without running it inline, matching DownstreamFilterManager's
        // prepareLocalReplyViaFilterChain when IsDecodingMask is set.
        deferred_modify_headers = std::move(modify_headers);
      });

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  EXPECT_EQ(Http::FilterHeadersStatus::StopIteration, router_->decodeHeaders(headers, true));

  // Execute the deferred local reply out-of-stack after decodeHeaders and onUpstreamAbort returned.
  ASSERT_TRUE(static_cast<bool>(deferred_modify_headers));
  EXPECT_CALL(*router_->retry_state_, onResponseHeaders(_, Ref(callbacks_.stream_info_)))
      .WillOnce([](Http::ResponseHeaderMap& response_headers, StreamInfo::StreamInfo&) {
        response_headers.addCopy(Http::LowerCaseString("x-retry-diag"), "deferred-ok");
      });
  Http::TestResponseHeaderMapImpl local_response_headers{{":status", "503"}};
  deferred_modify_headers(local_response_headers);
  EXPECT_EQ("deferred-ok", local_response_headers.get(Http::LowerCaseString("x-retry-diag"))[0]
                               ->value()
                               .getStringView());

  router_->onDestroy();
}

TEST_F(RouterTest, DoRetryAfterRetryCompleteTriggersEnvoyBugAndNoOps) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  ASSERT(response_decoder);
  response_decoder->decodeHeaders(std::move(response_headers1), true);

  // Global response timeout fires during backoff, completing retries via cleanup().
  EXPECT_CALL(*router_->retry_state_, onRetryComplete(Ref(callbacks_.stream_info_)));
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::UpstreamRequestTimeout));
  EXPECT_CALL(callbacks_, sendLocalReply(Http::Code::GatewayTimeout, _, _, _, _));
  response_timeout_->invokeCallback();

  // If a buggy custom RetryState failed to cancel its timer in onRetryComplete(), invoking the
  // stale retry callback triggers IS_ENVOY_BUG and safely returns without starting an attempt.
  EXPECT_CALL(cm_.thread_local_cluster_, chooseHost(_)).Times(0);
  EXPECT_ENVOY_BUG(router_->retry_state_->callback_(), "doRetry called after retry completion");

  router_->onDestroy();
}

TEST_F(RouterTest, NoHealthyUpstreamOnRetryInvokesOnRetryCompleteBeforeOnResponseHeaders) {
  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  EXPECT_CALL(
      cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
      putResult(Upstream::Outlier::Result::LocalOriginConnectSuccess, std::optional<uint64_t>{}));
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, true);

  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  EXPECT_CALL(cm_.thread_local_cluster_.conn_pool_.host_->outlier_detector_,
              putResult(_, std::optional<uint64_t>(503)));
  ASSERT(response_decoder);
  response_decoder->decodeHeaders(std::move(response_headers1), true);

  EXPECT_CALL(cm_.thread_local_cluster_, chooseHost(_))
      .WillOnce(Return(Upstream::HostSelectionResponse{nullptr}));

  testing::Sequence completion_seq;
  EXPECT_CALL(*router_->retry_state_, onRetryComplete(Ref(callbacks_.stream_info_)))
      .InSequence(completion_seq);
  EXPECT_CALL(*router_->retry_state_, onResponseHeaders(_, Ref(callbacks_.stream_info_)))
      .InSequence(completion_seq);
  EXPECT_CALL(callbacks_.stream_info_,
              setResponseFlag(StreamInfo::CoreResponseFlag::NoHealthyUpstream));
  EXPECT_CALL(callbacks_, sendLocalReply(Http::Code::ServiceUnavailable, _, _, _, _))
      .WillOnce([](Http::Code, absl::string_view,
                   std::function<void(Http::ResponseHeaderMap&)> modify_headers,
                   const std::optional<Grpc::Status::GrpcStatus>, absl::string_view) {
        ASSERT_TRUE(static_cast<bool>(modify_headers));
        Http::TestResponseHeaderMapImpl local_headers{{":status", "503"}};
        modify_headers(local_headers);
      });

  router_->retry_state_->callback_();
  router_->onDestroy();
}

TEST_F(RouterTest, DisableRequestBodyBufferingSkipsDecodingBufferAndInitiatesRetry) {
  for (bool with_trailers : {false, true}) {
    SCOPED_TRACE(with_trailers ? "with_trailers" : "without_trailers");
    callbacks_.stream_info_.setShouldDisableRequestBodyBuffering(true);
    ON_CALL(callbacks_, bufferLimit()).WillByDefault(Return(4));

    NiceMock<Http::MockRequestEncoder> encoder1;
    Http::ResponseDecoder* response_decoder = nullptr;
    expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
    expectResponseTimerCreate();

    Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"},
                                           {"x-envoy-internal", "true"}};
    HttpTestUtility::addDefaultHeaders(headers);
    router_->decodeHeaders(headers, false);
    ON_CALL(*router_->retry_state_, enabled()).WillByDefault(Return(true));

    // Router must not buffer body in FilterManager::decodingBuffer() or trigger buffer overflow
    // even when payload exceeds bufferLimit().
    EXPECT_CALL(callbacks_, addDecodedData(_, _)).Times(0);
    EXPECT_CALL(*router_->retry_state_, onRetryComplete(_)).Times(0);
    EXPECT_CALL(encoder1, encodeData(BufferString("hello world"), !with_trailers));
    Buffer::OwnedImpl body("hello world");
    router_->decodeData(body, !with_trailers);
    EXPECT_EQ(0U, cm_.thread_local_cluster_.cluster_.info_->traffic_stats_
                      ->retry_or_shadow_abandoned_.value());

    Http::TestRequestTrailerMapImpl trailers{{"x-trailer", "yes"}};
    if (with_trailers) {
      EXPECT_CALL(encoder1, encodeTrailers(HeaderMapEqualRef(&trailers)));
      router_->decodeTrailers(trailers);
    }

    router_->retry_state_->expectHeadersRetry();
    Http::ResponseHeaderMapPtr response_headers1(
        new Http::TestResponseHeaderMapImpl{{":status", "503"}});
    response_decoder->decodeHeaders(std::move(response_headers1), true);

    NiceMock<Http::MockRequestEncoder> encoder2;
    Http::ResponseDecoder* response_decoder2 = nullptr;
    expectNewStreamWithImmediateEncoder(encoder2, &response_decoder2, Http::Protocol::Http10);
    // Without decodingBuffer(), Attempt 2 sends end_stream on headers (or headers + trailers) so
    // an upstream HTTP filter can inject the pre-buffered body.
    EXPECT_CALL(encoder2, encodeHeaders(_, !with_trailers));
    EXPECT_CALL(encoder2, encodeData(_, _)).Times(0);
    if (with_trailers) {
      EXPECT_CALL(encoder2, encodeTrailers(HeaderMapEqualRef(&trailers)));
    }
    router_->retry_state_->callback_();

    EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _))
        .WillOnce(Return(RetryStatus::No));
    EXPECT_CALL(*router_->retry_state_, onRetryComplete(Ref(callbacks_.stream_info_)));
    EXPECT_CALL(callbacks_, encodeHeaders_(_, true));
    Http::ResponseHeaderMapPtr response_headers2(
        new Http::TestResponseHeaderMapImpl{{":status", "200"}});
    response_decoder2->decodeHeaders(std::move(response_headers2), true);
    router_->onDestroy();
    recreateFilter();
  }
}

TEST_F(RouterTest, DisableRequestBodyBufferingFailsClosedOnMidUploadReset) {
  callbacks_.stream_info_.setShouldDisableRequestBodyBuffering(true);

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  ON_CALL(*router_->retry_state_, enabled()).WillByDefault(Return(true));

  EXPECT_CALL(callbacks_, addDecodedData(_, _)).Times(0);
  EXPECT_CALL(encoder1, encodeData(BufferString("chunk1"), false));
  Buffer::OwnedImpl chunk1("chunk1");
  router_->decodeData(chunk1, false);

  // Attempt 1 resets before downstream end-of-stream: must fail closed without retrying.
  EXPECT_CALL(*router_->retry_state_, shouldRetryReset(_, _, _, _)).Times(0);
  EXPECT_CALL(*router_->retry_state_, onRetryComplete(Ref(callbacks_.stream_info_)));
  EXPECT_CALL(callbacks_, sendLocalReply(Http::Code::ServiceUnavailable, _, _, _, _));
  encoder1.stream_.resetStream(Http::StreamResetReason::ConnectionTermination);
  router_->onDestroy();
}

TEST_F(RouterTest, DisableRequestBodyBufferingFailsClosedOnMidUploadRetriableHeaders) {
  callbacks_.stream_info_.setShouldDisableRequestBodyBuffering(true);

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  ON_CALL(*router_->retry_state_, enabled()).WillByDefault(Return(true));

  EXPECT_CALL(callbacks_, addDecodedData(_, _)).Times(0);
  EXPECT_CALL(encoder1, encodeData(BufferString("chunk1"), false));
  Buffer::OwnedImpl chunk1("chunk1");
  router_->decodeData(chunk1, false);

  // Attempt 1 returns retriable 503 headers before downstream end-of-stream: must fail closed
  // without retrying and forward the 503 downstream.
  EXPECT_CALL(*router_->retry_state_, shouldRetryHeaders(_, _, _)).Times(0);
  EXPECT_CALL(*router_->retry_state_, onRetryComplete(Ref(callbacks_.stream_info_)));
  EXPECT_CALL(callbacks_, encodeHeaders_(_, true));
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  response_decoder->decodeHeaders(std::move(response_headers1), true);
  router_->onDestroy();
}

TEST_F(RouterTest, DisableRequestBodyBufferingSkipsRedirectForBodyRequest) {
  callbacks_.stream_info_.setShouldDisableRequestBodyBuffering(true);
  enableRedirects();
  sendRequest(false);

  EXPECT_CALL(callbacks_, addDecodedData(_, _)).Times(0);
  EXPECT_CALL(original_encoder_, encodeData(BufferString("body"), true));
  Buffer::OwnedImpl body("body");
  router_->decodeData(body, true);

  // Because body buffering was skipped, internal redirect must fail closed instead of recreating
  // the stream with an empty body.
  EXPECT_CALL(callbacks_, recreateStream(_)).Times(0);
  EXPECT_CALL(callbacks_, encodeHeaders_(_, true));
  response_decoder_->decodeHeaders(std::move(redirect_headers_), true);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_failed_total")
                    .value());
  router_->onDestroy();
}

TEST_F(RouterTest, DisableRequestBodyBufferingAllowsRedirectForBodylessRequest) {
  callbacks_.stream_info_.setShouldDisableRequestBodyBuffering(true);
  enableRedirects();
  sendRequest(/*end_stream=*/true);

  EXPECT_CALL(callbacks_, recreateStream(_)).WillOnce(Return(true));
  response_decoder_->decodeHeaders(std::move(redirect_headers_), true);
  EXPECT_EQ(1U, cm_.thread_local_cluster_.cluster_.info_->stats_store_
                    .counter("upstream_internal_redirect_succeeded_total")
                    .value());
  router_->onDestroy();
}

TEST_F(RouterTest, DisableRequestBodyBufferingSkipsDecodingBufferReplayOnRetry) {
  callbacks_.stream_info_.setShouldDisableRequestBodyBuffering(true);

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "5xx"}, {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  ON_CALL(*router_->retry_state_, enabled()).WillByDefault(Return(true));

  // Even if decodingBuffer() is populated (e.g., by an earlier downstream filter), retries must
  // not replay it when shouldDisableRequestBodyBuffering() is true.
  Buffer::OwnedImpl decoding_buffer("body");
  ON_CALL(callbacks_, decodingBuffer()).WillByDefault(Return(&decoding_buffer));
  EXPECT_CALL(callbacks_, addDecodedData(_, _)).Times(0);
  EXPECT_CALL(encoder1, encodeData(BufferString("body"), true));
  Buffer::OwnedImpl body("body");
  router_->decodeData(body, true);

  router_->retry_state_->expectHeadersRetry();
  Http::ResponseHeaderMapPtr response_headers1(
      new Http::TestResponseHeaderMapImpl{{":status", "503"}});
  response_decoder->decodeHeaders(std::move(response_headers1), true);

  NiceMock<Http::MockRequestEncoder> encoder2;
  Http::ResponseDecoder* response_decoder2 = nullptr;
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder2, Http::Protocol::Http10);
  EXPECT_CALL(encoder2, encodeHeaders(_, true));
  EXPECT_CALL(encoder2, encodeData(_, _)).Times(0);
  router_->retry_state_->callback_();

  EXPECT_CALL(encoder2.stream_, resetStream(_));
  router_->onDestroy();
}

TEST_F(RouterTest, DisableRequestBodyBufferingAllowsSyncResetRetryOnFinalDataChunk) {
  callbacks_.stream_info_.setShouldDisableRequestBodyBuffering(true);

  NiceMock<Http::MockRequestEncoder> encoder1;
  Http::ResponseDecoder* response_decoder = nullptr;
  expectNewStreamWithImmediateEncoder(encoder1, &response_decoder, Http::Protocol::Http10);
  expectResponseTimerCreate();

  Http::TestRequestHeaderMapImpl headers{{"x-envoy-retry-on", "reset"},
                                         {"x-envoy-internal", "true"}};
  HttpTestUtility::addDefaultHeaders(headers);
  router_->decodeHeaders(headers, false);
  ON_CALL(*router_->retry_state_, enabled()).WillByDefault(Return(true));

  // A synchronous reset while forwarding the final downstream data chunk occurs before
  // onRequestComplete(), but downstream end-of-stream has already been received so retry proceeds.
  EXPECT_CALL(callbacks_, addDecodedData(_, _)).Times(0);
  router_->retry_state_->expectResetRetry();
  EXPECT_CALL(encoder1, encodeData(BufferString("body"), true))
      .WillOnce(Invoke([&encoder1](Buffer::Instance&, bool) {
        encoder1.stream_.resetStream(Http::StreamResetReason::ConnectionTermination);
      }));
  Buffer::OwnedImpl body("body");
  router_->decodeData(body, true);

  NiceMock<Http::MockRequestEncoder> encoder2;
  Http::ResponseDecoder* response_decoder2 = nullptr;
  expectNewStreamWithImmediateEncoder(encoder2, &response_decoder2, Http::Protocol::Http10);
  EXPECT_CALL(encoder2, encodeHeaders(_, true));
  EXPECT_CALL(encoder2, encodeData(_, _)).Times(0);
  router_->retry_state_->callback_();

  EXPECT_CALL(encoder2.stream_, resetStream(_));
  router_->onDestroy();
}

} // namespace Router
} // namespace Envoy
