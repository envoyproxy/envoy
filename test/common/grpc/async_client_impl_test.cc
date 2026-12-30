#include "envoy/config/core/v3/grpc_service.pb.h"
#include "envoy/http/header_map.h"
#include "envoy/tracing/trace_context.h"
#include "envoy/tracing/trace_driver.h"

#include "source/common/grpc/async_client_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/socket_impl.h"

#include "test/mocks/http/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/tracing/mocks.h"
#include "test/proto/helloworld.pb.h"
#include "test/test_common/test_runtime.h"

#include "absl/strings/string_view.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::Const;
using testing::Eq;
using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace Grpc {
namespace {

class EnvoyAsyncClientImplTest : public testing::Test {
public:
  EnvoyAsyncClientImplTest()
      : method_descriptor_(helloworld::Greeter::descriptor()->FindMethodByName("SayHello")) {

    config.mutable_envoy_grpc()->set_cluster_name("test_cluster");

    auto& initial_metadata_entry = *config.mutable_initial_metadata()->Add();
    initial_metadata_entry.set_key("downstream-local-address");
    initial_metadata_entry.set_value("%DOWNSTREAM_LOCAL_ADDRESS_WITHOUT_PORT%");
    config.mutable_retry_policy()->mutable_num_retries()->set_value(3);
    *config.mutable_retry_policy()->mutable_retry_on() = "5xx";

    grpc_client_ = *AsyncClientImpl::create(config, context_);
    cm_.initializeThreadLocalClusters({"test_cluster"});
    ON_CALL(cm_.thread_local_cluster_, httpAsyncClient()).WillByDefault(ReturnRef(http_client_));
  }

  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  NiceMock<Upstream::MockClusterManager>& cm_{context_.cluster_manager_};
  envoy::config::core::v3::GrpcService config;
  const Protobuf::MethodDescriptor* method_descriptor_;
  NiceMock<Http::MockAsyncClient> http_client_;
  AsyncClient<helloworld::HelloRequest, helloworld::HelloReply> grpc_client_;
};

TEST_F(EnvoyAsyncClientImplTest, ThreadSafe) {
  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;

  Thread::ThreadPtr thread = Thread::threadFactoryForTest().createThread([&]() {
    // Verify that using the grpc client in a different thread cause assertion failure.
    EXPECT_DEBUG_DEATH(grpc_client_->start(*method_descriptor_, grpc_callbacks,
                                           Http::AsyncClient::StreamOptions()),
                       "isThreadSafe");
  });
  thread->join();
}

TEST_F(EnvoyAsyncClientImplTest, ParsedRetryPolicyWillBeUsed) {
  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks;

  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));

  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions& opts) {
        http_callbacks = &callbacks;
        EXPECT_NE(opts.parsed_retry_policy, nullptr);
        EXPECT_EQ(opts.parsed_retry_policy->numRetries(), 3);
        return &http_stream;
      });

  EXPECT_CALL(http_stream, sendHeaders(_, _)).WillOnce([&http_callbacks](Http::HeaderMap&, bool) {
    http_callbacks->onReset();
  });
  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks, Http::AsyncClient::StreamOptions());
  EXPECT_EQ(grpc_stream, nullptr);
}

TEST_F(EnvoyAsyncClientImplTest, ParsedRetryPolicyWillBeOverrideByCallerOptions) {
  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks;

  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));

  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions& opts) {
        http_callbacks = &callbacks;
        EXPECT_EQ(opts.parsed_retry_policy, nullptr);
        EXPECT_TRUE(opts.retry_policy.has_value());
        EXPECT_EQ(opts.retry_policy->num_retries().value(), 5);
        return &http_stream;
      });

  envoy::config::route::v3::RetryPolicy caller_retry_policy;
  caller_retry_policy.mutable_num_retries()->set_value(5);
  *caller_retry_policy.mutable_retry_on() = "5xx";

  EXPECT_CALL(http_stream, sendHeaders(_, _)).WillOnce([&http_callbacks](Http::HeaderMap&, bool) {
    http_callbacks->onReset();
  });
  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks,
                          Http::AsyncClient::StreamOptions().setRetryPolicy(caller_retry_policy));
  EXPECT_EQ(grpc_stream, nullptr);
}

// Validates that internal gRPC async client sets HTTP/2 protocol in StreamOptions by default.
TEST_F(EnvoyAsyncClientImplTest, Http2ProtocolOptionSetByDefault) {
  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([](Http::AsyncClient::StreamCallbacks&,
                   const Http::AsyncClient::StreamOptions& opts) -> Http::AsyncClient::Stream* {
        EXPECT_EQ(opts.protocol, Http::Protocol::Http2);
        return nullptr;
      });
  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks, Http::AsyncClient::StreamOptions());
  EXPECT_EQ(grpc_stream, nullptr);
}

// Validates that caller-provided protocol option is preserved.
TEST_F(EnvoyAsyncClientImplTest, CustomProtocolOptionPreserved) {
  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([](Http::AsyncClient::StreamCallbacks&,
                   const Http::AsyncClient::StreamOptions& opts) -> Http::AsyncClient::Stream* {
        EXPECT_EQ(opts.protocol, Http::Protocol::Http3);
        return nullptr;
      });
  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks,
                          Http::AsyncClient::StreamOptions().setProtocol(Http::Protocol::Http3));
  EXPECT_EQ(grpc_stream, nullptr);
}

// Validates that the HTTP stream keeps the async client default buffer limit when
// per_stream_buffer_limit_bytes is not configured.
TEST_F(EnvoyAsyncClientImplTest, PerStreamBufferLimitNotSetByDefault) {
  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([](Http::AsyncClient::StreamCallbacks&,
                   const Http::AsyncClient::StreamOptions& opts) -> Http::AsyncClient::Stream* {
        EXPECT_FALSE(opts.buffer_limit_.has_value());
        return nullptr;
      });
  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks, Http::AsyncClient::StreamOptions());
  EXPECT_EQ(grpc_stream, nullptr);
}

// Validates that per_stream_buffer_limit_bytes is used as the buffer limit of streams and unary
// requests.
TEST_F(EnvoyAsyncClientImplTest, PerStreamBufferLimitFromConfig) {
  config.mutable_envoy_grpc()->mutable_per_stream_buffer_limit_bytes()->set_value(1024 * 1024);
  grpc_client_ = *AsyncClientImpl::create(config, context_);

  EXPECT_CALL(http_client_, start(_, _))
      .Times(2)
      .WillRepeatedly(
          [](Http::AsyncClient::StreamCallbacks&,
             const Http::AsyncClient::StreamOptions& opts) -> Http::AsyncClient::Stream* {
            EXPECT_TRUE(opts.buffer_body_for_retry);
            EXPECT_NE(opts.parsed_retry_policy, nullptr);
            EXPECT_TRUE(opts.buffer_limit_.has_value());
            EXPECT_EQ(opts.buffer_limit_.value_or(0), 1024U * 1024U);
            return nullptr;
          });

  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> stream_callbacks;
  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, stream_callbacks,
                          Http::AsyncClient::StreamOptions().setBufferBodyForRetry(true));
  EXPECT_EQ(grpc_stream, nullptr);

  NiceMock<MockAsyncRequestCallbacks<helloworld::HelloReply>> request_callbacks;
  NiceMock<Tracing::MockSpan> active_span;
  EXPECT_CALL(active_span, spawnChild_(_, _, _))
      .WillOnce(Return(new NiceMock<Tracing::MockSpan>()));
  helloworld::HelloRequest request_msg;
  auto* grpc_request = grpc_client_->send(*method_descriptor_, request_msg, request_callbacks,
                                          active_span, Http::AsyncClient::RequestOptions());
  EXPECT_EQ(grpc_request, nullptr);
}

// Validates that a per-stream buffer limit set by the caller takes precedence over
// per_stream_buffer_limit_bytes.
TEST_F(EnvoyAsyncClientImplTest, PerStreamBufferLimitOverriddenByCallerOptions) {
  config.mutable_envoy_grpc()->mutable_per_stream_buffer_limit_bytes()->set_value(1024 * 1024);
  grpc_client_ = *AsyncClientImpl::create(config, context_);

  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([](Http::AsyncClient::StreamCallbacks&,
                   const Http::AsyncClient::StreamOptions& opts) -> Http::AsyncClient::Stream* {
        EXPECT_TRUE(opts.buffer_limit_.has_value());
        EXPECT_EQ(opts.buffer_limit_.value_or(0), 2048U);
        return nullptr;
      });
  auto grpc_stream = grpc_client_->start(*method_descriptor_, grpc_callbacks,
                                         Http::AsyncClient::StreamOptions().setBufferLimit(2048));
  EXPECT_EQ(grpc_stream, nullptr);
}

// Validates that the host header is the cluster name in grpc config.
TEST_F(EnvoyAsyncClientImplTest, HostIsClusterNameByDefault) {
  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks;

  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));

  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });

  EXPECT_CALL(grpc_callbacks,
              onCreateInitialMetadata(testing::Truly([](Http::RequestHeaderMap& headers) {
                return headers.Host()->value() == "test_cluster";
              })));
  EXPECT_CALL(http_stream, sendHeaders(_, _)).WillOnce([&http_callbacks](Http::HeaderMap&, bool) {
    http_callbacks->onReset();
  });
  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks, Http::AsyncClient::StreamOptions());
  EXPECT_EQ(grpc_stream, nullptr);
}

// Validate that the HTTP details are reported in the gRPC error message.
TEST_F(EnvoyAsyncClientImplTest, HttpRcdReportedInGrpcErrorMessage) {
  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks;

  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(testing::Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  stream_info.setResponseCodeDetails("upstream_reset");

  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });
  EXPECT_CALL(grpc_callbacks,
              onRemoteClose(Status::WellKnownGrpcStatus::Internal, "upstream_reset"));
  EXPECT_CALL(http_stream, sendHeaders(_, _)).WillOnce([&http_callbacks](Http::HeaderMap&, bool) {
    http_callbacks->onReset();
  });
  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks, Http::AsyncClient::StreamOptions());
  EXPECT_EQ(grpc_stream, nullptr);
}

// Validates that the host header is the authority field in grpc config.
TEST_F(EnvoyAsyncClientImplTest, HostIsOverrideByConfig) {
  envoy::config::core::v3::GrpcService config;
  config.mutable_envoy_grpc()->set_cluster_name("test_cluster");
  config.mutable_envoy_grpc()->set_authority("demo.com");

  grpc_client_ = *AsyncClientImpl::create(config, context_);
  EXPECT_CALL(cm_.thread_local_cluster_, httpAsyncClient()).WillRepeatedly(ReturnRef(http_client_));

  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks;

  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });

  EXPECT_CALL(grpc_callbacks,
              onCreateInitialMetadata(testing::Truly([](Http::RequestHeaderMap& headers) {
                return headers.Host()->value() == "demo.com";
              })));
  EXPECT_CALL(http_stream, sendHeaders(_, _)).WillOnce([&http_callbacks](Http::HeaderMap&, bool) {
    http_callbacks->onReset();
  });
  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks, Http::AsyncClient::StreamOptions());
  EXPECT_EQ(grpc_stream, nullptr);
}

// Validates that with the runtime guard enabled, "-bin" client initial metadata
// (from GrpcService.initial_metadata, tracer injectContext, and onCreateInitialMetadata) is
// treated as already Base64-encoded and sent as wire-ready HTTP/2 headers without re-encoding,
// injectContext() runs before onCreateInitialMetadata(), and appendCopy/multi addCopy are preserved.
TEST_F(EnvoyAsyncClientImplTest, BinaryMetadataInClientInitialMetadataIsNotDoubleEncodedOnStream) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_async_client_base64_bin_headers_in_header_map", "true"}});

  envoy::config::core::v3::GrpcService config;
  config.mutable_envoy_grpc()->set_cluster_name("test_cluster");
  config.mutable_envoy_grpc()->set_authority("demo.com");

  auto* initial_metadata_entry = config.mutable_initial_metadata()->Add();
  initial_metadata_entry->set_key("static-binary-metadata-bin");
  initial_metadata_entry->set_value("5L2g5aW977yM5LiW55WM44CC");

  initial_metadata_entry = config.mutable_initial_metadata()->Add();
  initial_metadata_entry->set_key("plain-header");
  initial_metadata_entry->set_value("AAABAgM=");

  grpc_client_ = *AsyncClientImpl::create(config, context_);
  EXPECT_CALL(cm_.thread_local_cluster_, httpAsyncClient()).WillRepeatedly(ReturnRef(http_client_));

  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks;

  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });

  // Unpadded Base64 of 29 bytes starting with \x00\x00, and padded Base64 of \x00\x00\x01\x02\x03.
  constexpr absl::string_view kUnpaddedTraceBin = "AABAQUJDREVGR0hJSktMTU5PAWFiY2RlZmdoAgE";
  constexpr absl::string_view kPaddedRefKeyBin = "AAABAgM=";

  Tracing::MockSpan parent_span;
  auto* child_span = new NiceMock<Tracing::MockSpan>();
  EXPECT_CALL(parent_span, spawnChild_(_, _, _)).WillOnce(Return(child_span));
  EXPECT_CALL(*child_span, injectContext(_, _))
      .WillOnce([kUnpaddedTraceBin, kPaddedRefKeyBin](Tracing::TraceContext& trace_context,
                                                      const Tracing::UpstreamContext&) {
        trace_context.set("grpc-trace-bin", kUnpaddedTraceBin);
        trace_context.set("traceparent", "tracer-traceparent");
        static const Tracing::TraceContextHandler kRefKeyBinHandler("x-trace-refkey-bin");
        kRefKeyBinHandler.setRefKey(trace_context, kPaddedRefKeyBin);
      });

  EXPECT_CALL(
      grpc_callbacks,
      onCreateInitialMetadata(testing::Truly([kUnpaddedTraceBin](Http::RequestHeaderMap& headers) {
        // injectContext() must run before onCreateInitialMetadata().
        const auto trace_bin = headers.get(Http::LowerCaseString("grpc-trace-bin"));
        EXPECT_FALSE(trace_bin.empty());
        if (!trace_bin.empty()) {
          EXPECT_EQ(trace_bin[0]->value().getStringView(), kUnpaddedTraceBin);
        }
        headers.setCopy(Http::LowerCaseString("traceparent"), "callback-traceparent");
        headers.addCopy(Http::LowerCaseString("somemore-bin"), "5pu05aSaYmlu");
        headers.addCopy(Http::LowerCaseString("invalid-base64-bin"), "not!base64");
        headers.appendCopy(Http::LowerCaseString("comma-joined-bin"), "AAAB");
        headers.appendCopy(Http::LowerCaseString("comma-joined-bin"), "AAABAgM=");
        headers.addCopy(Http::LowerCaseString("multi-bin"), "AAAB");
        headers.addCopy(Http::LowerCaseString("multi-bin"), "AAABAgM=");
        return true;
      })));
  EXPECT_CALL(
      http_stream,
      sendHeaders(
          testing::Truly([kUnpaddedTraceBin, kPaddedRefKeyBin](Http::HeaderMap& headers) {
            EXPECT_EQ(headers.get(Http::LowerCaseString("static-binary-metadata-bin"))[0]
                          ->value()
                          .getStringView(),
                      "5L2g5aW977yM5LiW55WM44CC");
            EXPECT_EQ(
                headers.get(Http::LowerCaseString("somemore-bin"))[0]->value().getStringView(),
                "5pu05aSaYmlu");
            EXPECT_EQ(
                headers.get(Http::LowerCaseString("grpc-trace-bin"))[0]->value().getStringView(),
                kUnpaddedTraceBin);
            EXPECT_EQ(headers.get(Http::LowerCaseString("x-trace-refkey-bin"))[0]
                          ->value()
                          .getStringView(),
                      kPaddedRefKeyBin);
            EXPECT_EQ(
                headers.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView(),
                "callback-traceparent");
            EXPECT_EQ(headers.get(Http::LowerCaseString("invalid-base64-bin"))[0]
                          ->value()
                          .getStringView(),
                      "not!base64");
            EXPECT_EQ(headers.get(Http::LowerCaseString("comma-joined-bin"))[0]
                          ->value()
                          .getStringView(),
                      "AAAB,AAABAgM=");
            const auto multi_bin = headers.get(Http::LowerCaseString("multi-bin"));
            EXPECT_EQ(multi_bin.size(), 2);
            if (multi_bin.size() == 2) {
              EXPECT_EQ(multi_bin[0]->value().getStringView(), "AAAB");
              EXPECT_EQ(multi_bin[1]->value().getStringView(), "AAABAgM=");
            }
            EXPECT_EQ(
                headers.get(Http::LowerCaseString("plain-header"))[0]->value().getStringView(),
                "AAABAgM=");
            return true;
          }),
          _))
      .WillOnce([&http_callbacks](Http::HeaderMap&, bool) { http_callbacks->onReset(); });
  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks,
                          Http::AsyncClient::StreamOptions().setParentSpan(parent_span));
  EXPECT_EQ(grpc_stream, nullptr);
}

// Validates that unary requests inject trace context once via activeSpan() before
// onCreateInitialMetadata() and keep "-bin" metadata single-encoded when the guard is enabled.
TEST_F(EnvoyAsyncClientImplTest, BinaryMetadataInClientInitialMetadataIsNotDoubleEncodedOnRequest) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_async_client_base64_bin_headers_in_header_map", "true"}});

  envoy::config::core::v3::GrpcService config;
  config.mutable_envoy_grpc()->set_cluster_name("test_cluster");
  config.mutable_envoy_grpc()->set_authority("demo.com");

  auto* initial_metadata_entry = config.mutable_initial_metadata()->Add();
  initial_metadata_entry->set_key("static-binary-metadata-bin");
  initial_metadata_entry->set_value("5L2g5aW977yM5LiW55WM44CC");

  initial_metadata_entry = config.mutable_initial_metadata()->Add();
  initial_metadata_entry->set_key("plain-header");
  initial_metadata_entry->set_value("AAABAgM=");

  grpc_client_ = *AsyncClientImpl::create(config, context_);
  EXPECT_CALL(cm_.thread_local_cluster_, httpAsyncClient()).WillRepeatedly(ReturnRef(http_client_));

  NiceMock<MockAsyncRequestCallbacks<helloworld::HelloReply>> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks;

  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });

  constexpr absl::string_view kUnpaddedTraceBin = "AABAQUJDREVGR0hJSktMTU5PAWFiY2RlZmdoAgE";
  constexpr absl::string_view kPaddedRefKeyBin = "AAABAgM=";

  Tracing::MockSpan parent_span;
  auto* child_span = new NiceMock<Tracing::MockSpan>();
  EXPECT_CALL(parent_span, spawnChild_(_, _, _)).WillOnce(Return(child_span));
  EXPECT_CALL(*child_span, injectContext(_, _))
      .WillOnce([kUnpaddedTraceBin, kPaddedRefKeyBin](Tracing::TraceContext& trace_context,
                                                      const Tracing::UpstreamContext&) {
        trace_context.set("grpc-trace-bin", kUnpaddedTraceBin);
        trace_context.set("traceparent", "tracer-traceparent");
        static const Tracing::TraceContextHandler kRefKeyBinHandler("x-trace-refkey-bin");
        kRefKeyBinHandler.setRefKey(trace_context, kPaddedRefKeyBin);
      });

  EXPECT_CALL(
      grpc_callbacks,
      onCreateInitialMetadata(testing::Truly([kUnpaddedTraceBin](Http::RequestHeaderMap& headers) {
        const auto trace_bin = headers.get(Http::LowerCaseString("grpc-trace-bin"));
        EXPECT_FALSE(trace_bin.empty());
        if (!trace_bin.empty()) {
          EXPECT_EQ(trace_bin[0]->value().getStringView(), kUnpaddedTraceBin);
        }
        headers.setCopy(Http::LowerCaseString("traceparent"), "callback-traceparent");
        headers.addCopy(Http::LowerCaseString("somemore-bin"), "5pu05aSaYmlu");
        headers.addCopy(Http::LowerCaseString("invalid-base64-bin"), "not!base64");
        return true;
      })));
  EXPECT_CALL(
      http_stream,
      sendHeaders(
          testing::Truly([kUnpaddedTraceBin, kPaddedRefKeyBin](Http::HeaderMap& headers) {
            EXPECT_EQ(headers.get(Http::LowerCaseString("static-binary-metadata-bin"))[0]
                          ->value()
                          .getStringView(),
                      "5L2g5aW977yM5LiW55WM44CC");
            EXPECT_EQ(
                headers.get(Http::LowerCaseString("somemore-bin"))[0]->value().getStringView(),
                "5pu05aSaYmlu");
            EXPECT_EQ(
                headers.get(Http::LowerCaseString("grpc-trace-bin"))[0]->value().getStringView(),
                kUnpaddedTraceBin);
            EXPECT_EQ(headers.get(Http::LowerCaseString("x-trace-refkey-bin"))[0]
                          ->value()
                          .getStringView(),
                      kPaddedRefKeyBin);
            EXPECT_EQ(
                headers.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView(),
                "callback-traceparent");
            EXPECT_EQ(headers.get(Http::LowerCaseString("invalid-base64-bin"))[0]
                          ->value()
                          .getStringView(),
                      "not!base64");
            EXPECT_EQ(
                headers.get(Http::LowerCaseString("plain-header"))[0]->value().getStringView(),
                "AAABAgM=");
            return true;
          }),
          _))
      .WillOnce([&http_callbacks](Http::HeaderMap&, bool) { http_callbacks->onReset(); });

  helloworld::HelloRequest request_msg;
  auto* grpc_request = grpc_client_->send(*method_descriptor_, request_msg, grpc_callbacks,
                                          parent_span, Http::AsyncClient::RequestOptions());
  EXPECT_EQ(grpc_request, nullptr);
}

// Validates legacy behavior when the runtime guard is disabled: all "-bin" client initial
// metadata values (excluding bare "-bin") are Base64-encoded on send while preserving multiple
// addCopy() entries and injectContext() -> onCreateInitialMetadata() ordering.
TEST_F(EnvoyAsyncClientImplTest, BinaryMetadataInClientInitialMetadataIsBase64EscapedWhenDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_async_client_base64_bin_headers_in_header_map", "false"}});

  envoy::config::core::v3::GrpcService config;
  config.mutable_envoy_grpc()->set_cluster_name("test_cluster");
  config.mutable_envoy_grpc()->set_authority("demo.com");

  auto initial_metadata_entry = config.mutable_initial_metadata()->Add();
  initial_metadata_entry->set_key("static-binary-metadata-bin");
  initial_metadata_entry->set_value("你好，世界。");

  initial_metadata_entry = config.mutable_initial_metadata()->Add();
  initial_metadata_entry->set_key("hello-world-in-japanese-bin");
  initial_metadata_entry->set_value("こんにちは 世界");

  initial_metadata_entry = config.mutable_initial_metadata()->Add();
  initial_metadata_entry->set_key("plain-header");
  initial_metadata_entry->set_value("AAABAgM=");

  grpc_client_ = *AsyncClientImpl::create(config, context_);
  EXPECT_CALL(cm_.thread_local_cluster_, httpAsyncClient()).WillRepeatedly(ReturnRef(http_client_));

  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks;

  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });
  Tracing::MockSpan parent_span;
  auto* child_span = new NiceMock<Tracing::MockSpan>();
  EXPECT_CALL(parent_span, spawnChild_(_, _, _)).WillOnce(Return(child_span));
  EXPECT_CALL(*child_span, injectContext(_, _))
      .WillOnce([](Tracing::TraceContext& trace_context, const Tracing::UpstreamContext&) {
        trace_context.set("grpc-trace-bin", "AAABAgM=");
        trace_context.set("traceparent", "tracer-traceparent");
      });

  // injectContext() runs before onCreateInitialMetadata(); base64EscapeBinHeaders() runs after
  // onCreateInitialMetadata() on all "-bin" entries when the runtime guard is disabled.
  EXPECT_CALL(grpc_callbacks,
              onCreateInitialMetadata(testing::Truly([](Http::RequestHeaderMap& headers) {
                const auto trace_bin = headers.get(Http::LowerCaseString("grpc-trace-bin"));
                EXPECT_FALSE(trace_bin.empty());
                if (!trace_bin.empty()) {
                  EXPECT_EQ(trace_bin[0]->value().getStringView(), "AAABAgM=");
                }
                headers.setCopy(Http::LowerCaseString("traceparent"), "callback-traceparent");
                headers.addCopy(Http::LowerCaseString("-bin"), "raw-bare-bin");
                headers.addCopy(Http::LowerCaseString("somemore-bin"), "更多bin");
                headers.addCopy(Http::LowerCaseString("dup-bin"), "first");
                headers.addCopy(Http::LowerCaseString("dup-bin"), "second");
                headers.appendCopy(Http::LowerCaseString("appended-bin"), "a");
                headers.appendCopy(Http::LowerCaseString("appended-bin"), "b");
                return true;
              })));
  EXPECT_CALL(
      http_stream,
      sendHeaders(
          testing::Truly([](Http::HeaderMap& headers) {
            EXPECT_EQ(headers.get(Http::LowerCaseString("static-binary-metadata-bin"))[0]
                          ->value()
                          .getStringView(),
                      "5L2g5aW977yM5LiW55WM44CC");
            EXPECT_EQ(headers.get(Http::LowerCaseString("hello-world-in-japanese-bin"))[0]
                          ->value()
                          .getStringView(),
                      "44GT44KT44Gr44Gh44GvIOS4lueVjA==");
            EXPECT_EQ(
                headers.get(Http::LowerCaseString("somemore-bin"))[0]->value().getStringView(),
                "5pu05aSaYmlu");
            EXPECT_EQ(headers.get(Http::LowerCaseString("-bin"))[0]->value().getStringView(),
                      "raw-bare-bin");
            const auto dup_bin = headers.get(Http::LowerCaseString("dup-bin"));
            EXPECT_EQ(dup_bin.size(), 2);
            if (dup_bin.size() == 2) {
              EXPECT_EQ(dup_bin[0]->value().getStringView(), "Zmlyc3Q=");
              EXPECT_EQ(dup_bin[1]->value().getStringView(), "c2Vjb25k");
            }
            EXPECT_EQ(
                headers.get(Http::LowerCaseString("appended-bin"))[0]->value().getStringView(),
                "YSxi");
            EXPECT_EQ(
                headers.get(Http::LowerCaseString("grpc-trace-bin"))[0]->value().getStringView(),
                "QUFBQkFnTT0=");
            EXPECT_EQ(
                headers.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView(),
                "callback-traceparent");
            EXPECT_EQ(
                headers.get(Http::LowerCaseString("plain-header"))[0]->value().getStringView(),
                "AAABAgM=");
            return true;
          }),
          _))
      .WillOnce([&http_callbacks](Http::HeaderMap&, bool) { http_callbacks->onReset(); });
  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks,
                          Http::AsyncClient::StreamOptions().setParentSpan(parent_span));
  EXPECT_EQ(grpc_stream, nullptr);
}

// Validates legacy unary request behavior when the runtime guard is disabled.
TEST_F(EnvoyAsyncClientImplTest,
       BinaryMetadataInClientInitialMetadataIsBase64EscapedWhenDisabledOnRequest) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_async_client_base64_bin_headers_in_header_map", "false"}});

  envoy::config::core::v3::GrpcService config;
  config.mutable_envoy_grpc()->set_cluster_name("test_cluster");
  config.mutable_envoy_grpc()->set_authority("demo.com");

  auto* initial_metadata_entry = config.mutable_initial_metadata()->Add();
  initial_metadata_entry->set_key("static-binary-metadata-bin");
  initial_metadata_entry->set_value("你好，世界。");

  grpc_client_ = *AsyncClientImpl::create(config, context_);
  EXPECT_CALL(cm_.thread_local_cluster_, httpAsyncClient()).WillRepeatedly(ReturnRef(http_client_));

  NiceMock<MockAsyncRequestCallbacks<helloworld::HelloReply>> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks;

  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });
  Tracing::MockSpan parent_span;
  auto* child_span = new NiceMock<Tracing::MockSpan>();
  EXPECT_CALL(parent_span, spawnChild_(_, _, _)).WillOnce(Return(child_span));
  EXPECT_CALL(*child_span, injectContext(_, _))
      .WillOnce([](Tracing::TraceContext& trace_context, const Tracing::UpstreamContext&) {
        trace_context.set("grpc-trace-bin", "AAABAgM=");
        trace_context.set("traceparent", "tracer-traceparent");
      });

  EXPECT_CALL(grpc_callbacks,
              onCreateInitialMetadata(testing::Truly([](Http::RequestHeaderMap& headers) {
                const auto trace_bin = headers.get(Http::LowerCaseString("grpc-trace-bin"));
                EXPECT_FALSE(trace_bin.empty());
                if (!trace_bin.empty()) {
                  EXPECT_EQ(trace_bin[0]->value().getStringView(), "AAABAgM=");
                }
                headers.setCopy(Http::LowerCaseString("traceparent"), "callback-traceparent");
                headers.addCopy(Http::LowerCaseString("dup-bin"), "first");
                headers.addCopy(Http::LowerCaseString("dup-bin"), "second");
                return true;
              })));
  EXPECT_CALL(
      http_stream,
      sendHeaders(
          testing::Truly([](Http::HeaderMap& headers) {
            EXPECT_EQ(headers.get(Http::LowerCaseString("static-binary-metadata-bin"))[0]
                          ->value()
                          .getStringView(),
                      "5L2g5aW977yM5LiW55WM44CC");
            const auto dup_bin = headers.get(Http::LowerCaseString("dup-bin"));
            EXPECT_EQ(dup_bin.size(), 2);
            if (dup_bin.size() == 2) {
              EXPECT_EQ(dup_bin[0]->value().getStringView(), "Zmlyc3Q=");
              EXPECT_EQ(dup_bin[1]->value().getStringView(), "c2Vjb25k");
            }
            EXPECT_EQ(
                headers.get(Http::LowerCaseString("grpc-trace-bin"))[0]->value().getStringView(),
                "QUFBQkFnTT0=");
            EXPECT_EQ(
                headers.get(Http::LowerCaseString("traceparent"))[0]->value().getStringView(),
                "callback-traceparent");
            return true;
          }),
          _))
      .WillOnce([&http_callbacks](Http::HeaderMap&, bool) { http_callbacks->onReset(); });

  helloworld::HelloRequest request_msg;
  auto* grpc_request = grpc_client_->send(*method_descriptor_, request_msg, grpc_callbacks,
                                          parent_span, Http::AsyncClient::RequestOptions());
  EXPECT_EQ(grpc_request, nullptr);
}

// Validates that "*-bin" server init metadata are NOT based64 decoded.
// See https://github.com/envoyproxy/envoy/issues/39054, we don't want arbitrary binary header
// values gets into Envoy before that's well understood by folks.
TEST_F(EnvoyAsyncClientImplTest, BinMetadataInServerInitialMetadataAreNotUnescaped) {
  envoy::config::core::v3::GrpcService config;
  config.mutable_envoy_grpc()->set_cluster_name("test_cluster");
  config.mutable_envoy_grpc()->set_authority("demo.com");
  grpc_client_ = *AsyncClientImpl::create(config, context_);
  EXPECT_CALL(cm_.thread_local_cluster_, httpAsyncClient()).WillRepeatedly(ReturnRef(http_client_));

  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks;

  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });
  EXPECT_CALL(grpc_callbacks, onReceiveInitialMetadata_(_))
      .WillOnce([&](const Http::ResponseHeaderMap& headers) {
        EXPECT_EQ(headers.get(Http::LowerCaseString("static-binary-metadata-bin"))[0]
                      ->value()
                      .getStringView(),
                  "5L2g5aW977yM5LiW55WM44CC");
        EXPECT_EQ(headers.get(Http::LowerCaseString("hello-world-in-japanese-bin"))[0]
                      ->value()
                      .getStringView(),
                  "44GT44KT44Gr44Gh44GvIOS4lueVjA==");
        EXPECT_EQ(headers.get(Http::LowerCaseString("somemore-bin"))[0]->value().getStringView(),
                  "5pu05aSaYmlu");
        return true;
      });
  EXPECT_CALL(http_stream, sendHeaders(_, _)).WillOnce([&http_callbacks](Http::HeaderMap&, bool) {
    http_callbacks->onHeaders(
        std::make_unique<Http::TestResponseHeaderMapImpl>(Http::TestResponseHeaderMapImpl{
            {"static-binary-metadata-bin", "5L2g5aW977yM5LiW55WM44CC"},
            {":status", "200"},
            {"hello-world-in-japanese-bin", "44GT44KT44Gr44Gh44GvIOS4lueVjA=="},
            {"somemore-bin", "5pu05aSaYmlu"}}),
        // This tells clients it's server initial metadata.
        /*end_stream=*/false);
    http_callbacks->onReset();
  });
  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks, Http::AsyncClient::StreamOptions());
  EXPECT_EQ(grpc_stream, nullptr);
}

// Validates that "*-bin" trailing metadata are based64 decoded.
// See https://github.com/envoyproxy/envoy/issues/39054, we don't want arbitrary binary header
// values gets into Envoy before that's well understood by folks.
TEST_F(EnvoyAsyncClientImplTest, BinMetadataInServerTrailinglMetadataAreNotUnescaped) {
  envoy::config::core::v3::GrpcService config;
  config.mutable_envoy_grpc()->set_cluster_name("test_cluster");
  config.mutable_envoy_grpc()->set_authority("demo.com");
  grpc_client_ = *AsyncClientImpl::create(config, context_);
  EXPECT_CALL(cm_.thread_local_cluster_, httpAsyncClient()).WillRepeatedly(ReturnRef(http_client_));

  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks;

  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });
  EXPECT_CALL(http_stream, reset()); // onTrailers will trigger reset.
  EXPECT_CALL(grpc_callbacks, onReceiveTrailingMetadata_(_))
      .WillOnce([&](const Http::ResponseTrailerMap& headers) {
        EXPECT_EQ(headers.get(Http::LowerCaseString("static-binary-metadata-bin"))[0]
                      ->value()
                      .getStringView(),
                  "5L2g5aW977yM5LiW55WM44CC");
        EXPECT_EQ(headers.get(Http::LowerCaseString("hello-world-in-japanese-bin"))[0]
                      ->value()
                      .getStringView(),
                  /*こんにちは 世界*/ "44GT44KT44Gr44Gh44GvIOS4lueVjA==");
        EXPECT_EQ(headers.get(Http::LowerCaseString("somemore-bin"))[0]->value().getStringView(),
                  /*更多bin*/ "5pu05aSaYmlu");
        return true;
      });
  EXPECT_CALL(http_stream, sendHeaders(_, _)).WillOnce([&http_callbacks](Http::HeaderMap&, bool) {
    http_callbacks->onHeaders(
        std::make_unique<Http::TestResponseHeaderMapImpl>(Http::TestResponseHeaderMapImpl{
            {"static-binary-metadata-bin", "5L2g5aW977yM5LiW55WM44CC"},
            {":status", "200"},
            {"hello-world-in-japanese-bin", "44GT44KT44Gr44Gh44GvIOS4lueVjA=="},
            {"somemore-bin", "5pu05aSaYmlu"}}),
        true);
    http_callbacks->onReset();
  });
  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks, Http::AsyncClient::StreamOptions());
  EXPECT_EQ(grpc_stream, nullptr);
}

// Validates that the metadata header is the initial metadata in gRPC service config and the value
// is interpolated.
TEST_F(EnvoyAsyncClientImplTest, MetadataIsInitialized) {
  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks;

  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });

  const std::string expected_downstream_local_address = "5.5.5.5";
  EXPECT_CALL(grpc_callbacks,
              onCreateInitialMetadata(testing::Truly([&expected_downstream_local_address](
                                                         Http::RequestHeaderMap& headers) {
                return headers.get(Http::LowerCaseString("downstream-local-address"))[0]->value() ==
                       expected_downstream_local_address;
              })));
  EXPECT_CALL(http_stream, sendHeaders(_, _)).WillOnce([&http_callbacks](Http::HeaderMap&, bool) {
    http_callbacks->onReset();
  });

  // Prepare the parent context of this call.
  auto connection_info_provider = std::make_shared<Network::ConnectionInfoSetterImpl>(
      std::make_shared<Network::Address::Ipv4Instance>(expected_downstream_local_address), nullptr);
  StreamInfo::StreamInfoImpl parent_stream_info{context_.time_system_, connection_info_provider,
                                                StreamInfo::FilterState::LifeSpan::FilterChain};
  Http::AsyncClient::ParentContext parent_context{&parent_stream_info};

  Http::AsyncClient::StreamOptions stream_options;
  stream_options.setParentContext(parent_context);

  auto grpc_stream = grpc_client_->start(*method_descriptor_, grpc_callbacks, stream_options);
  EXPECT_EQ(grpc_stream, nullptr);
}

// Validates that metadata is initialized without async client parent context.
TEST_F(EnvoyAsyncClientImplTest, MetadataIsInitializedWithoutStreamInfo) {
  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks;

  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });

  EXPECT_CALL(http_stream, sendHeaders(_, _)).WillOnce([&http_callbacks](Http::HeaderMap&, bool) {
    http_callbacks->onReset();
  });

  Tracing::MockSpan parent_span;
  Tracing::MockSpan* child_span{new Tracing::MockSpan()};

  EXPECT_CALL(parent_span, spawnChild_(_, "async helloworld.Greeter.SayHello egress", _))
      .WillOnce(Return(child_span));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().Component), Eq(Tracing::Tags::get().Proxy)));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamCluster), Eq("test_cluster")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamAddress), Eq("test_cluster")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().GrpcStatusCode), Eq("13")));
  EXPECT_CALL(*child_span, injectContext(_, _));
  EXPECT_CALL(*child_span, finishSpan());
  EXPECT_CALL(*child_span, setSampled(true));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().Error), Eq(Tracing::Tags::get().True)));

  auto stream_options =
      Http::AsyncClient::StreamOptions().setParentSpan(parent_span).setSampled(true);

  auto grpc_stream = grpc_client_->start(*method_descriptor_, grpc_callbacks, stream_options);
  EXPECT_EQ(grpc_stream, nullptr);
}

// Validates that a failure in the HTTP client returns immediately with status
// UNAVAILABLE.
TEST_F(EnvoyAsyncClientImplTest, StreamHttpStartFail) {
  MockAsyncStreamCallbacks<helloworld::HelloReply> grpc_callbacks;
  ON_CALL(http_client_, start(_, _)).WillByDefault(Return(nullptr));
  EXPECT_CALL(grpc_callbacks, onRemoteClose(Status::WellKnownGrpcStatus::Unavailable, ""));
  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks, Http::AsyncClient::StreamOptions());
  EXPECT_EQ(grpc_stream, nullptr);
}

// Validates that a failure in the HTTP client returns immediately with status
// UNAVAILABLE.
TEST_F(EnvoyAsyncClientImplTest, RequestHttpStartFail) {
  MockAsyncRequestCallbacks<helloworld::HelloReply> grpc_callbacks;
  ON_CALL(http_client_, start(_, _)).WillByDefault(Return(nullptr));
  EXPECT_CALL(grpc_callbacks, onFailure(Status::WellKnownGrpcStatus::Unavailable, "", _));
  helloworld::HelloRequest request_msg;

  Tracing::MockSpan active_span;
  Tracing::MockSpan* child_span{new Tracing::MockSpan()};
  EXPECT_CALL(active_span, spawnChild_(_, "async helloworld.Greeter.SayHello egress", _))
      .WillOnce(Return(child_span));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().Component), Eq(Tracing::Tags::get().Proxy)));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamCluster), Eq("test_cluster")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamAddress), Eq("test_cluster")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().GrpcStatusCode), Eq("14")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().Error), Eq(Tracing::Tags::get().True)));
  EXPECT_CALL(*child_span, finishSpan());
  EXPECT_CALL(*child_span, injectContext(_, _)).Times(0);

  auto* grpc_request = grpc_client_->send(*method_descriptor_, request_msg, grpc_callbacks,
                                          active_span, Http::AsyncClient::RequestOptions());
  EXPECT_EQ(grpc_request, nullptr);
}

// Validates that the request span is marked as not sampled when the caller opts out of sampling,
// and that the default does not override the sampling decision of the parent.
TEST_F(EnvoyAsyncClientImplTest, RequestSpanNotSampled) {
  MockAsyncRequestCallbacks<helloworld::HelloReply> grpc_callbacks;
  ON_CALL(http_client_, start(_, _)).WillByDefault(Return(nullptr));
  EXPECT_CALL(grpc_callbacks, onFailure(Status::WellKnownGrpcStatus::Unavailable, "", _));
  helloworld::HelloRequest request_msg;

  Tracing::MockSpan active_span;
  Tracing::MockSpan* child_span{new Tracing::MockSpan()};
  EXPECT_CALL(active_span, spawnChild_(_, "async helloworld.Greeter.SayHello egress", _))
      .WillOnce(Return(child_span));
  EXPECT_CALL(*child_span, setTag(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(*child_span, finishSpan());
  EXPECT_CALL(*child_span, setSampled(false));

  auto* grpc_request =
      grpc_client_->send(*method_descriptor_, request_msg, grpc_callbacks, active_span,
                         Http::AsyncClient::RequestOptions().setSampled(false));
  EXPECT_EQ(grpc_request, nullptr);
}

// Validates that the sampling decision of the parent is not overridden with default options.
TEST_F(EnvoyAsyncClientImplTest, RequestSpanDefaultSampling) {
  MockAsyncRequestCallbacks<helloworld::HelloReply> grpc_callbacks;
  ON_CALL(http_client_, start(_, _)).WillByDefault(Return(nullptr));
  EXPECT_CALL(grpc_callbacks, onFailure(Status::WellKnownGrpcStatus::Unavailable, "", _));
  helloworld::HelloRequest request_msg;

  Tracing::MockSpan active_span;
  Tracing::MockSpan* child_span{new Tracing::MockSpan()};
  EXPECT_CALL(active_span, spawnChild_(_, "async helloworld.Greeter.SayHello egress", _))
      .WillOnce(Return(child_span));
  EXPECT_CALL(*child_span, setTag(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(*child_span, finishSpan());
  EXPECT_CALL(*child_span, setSampled(_)).Times(0);

  auto* grpc_request = grpc_client_->send(*method_descriptor_, request_msg, grpc_callbacks,
                                          active_span, Http::AsyncClient::RequestOptions());
  EXPECT_EQ(grpc_request, nullptr);
}

// Validates that a failure to sendHeaders() in the HTTP client returns
// immediately with status INTERNAL.
TEST_F(EnvoyAsyncClientImplTest, StreamHttpSendHeadersFail) {
  MockAsyncStreamCallbacks<helloworld::HelloReply> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks;
  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });
  EXPECT_CALL(grpc_callbacks, onCreateInitialMetadata(_));
  EXPECT_CALL(http_stream, sendHeaders(_, _))
      .WillOnce([&http_callbacks](Http::HeaderMap& headers, bool end_stream) {
        UNREFERENCED_PARAMETER(headers);
        UNREFERENCED_PARAMETER(end_stream);
        http_callbacks->onReset();
      });
  EXPECT_CALL(grpc_callbacks, onReceiveTrailingMetadata_(_));
  EXPECT_CALL(grpc_callbacks, onRemoteClose(Status::WellKnownGrpcStatus::Internal, ""));
  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks, Http::AsyncClient::StreamOptions());
  EXPECT_EQ(grpc_stream, nullptr);
}

// Validates that a failure to sendHeaders() in the HTTP client returns
// immediately with status INTERNAL.
TEST_F(EnvoyAsyncClientImplTest, RequestHttpSendHeadersFail) {
  MockAsyncRequestCallbacks<helloworld::HelloReply> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks;
  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });
  EXPECT_CALL(grpc_callbacks, onCreateInitialMetadata(_));
  EXPECT_CALL(http_stream, sendHeaders(_, _))
      .WillOnce([&http_callbacks](Http::HeaderMap& headers, bool end_stream) {
        UNREFERENCED_PARAMETER(headers);
        UNREFERENCED_PARAMETER(end_stream);
        http_callbacks->onReset();
      });
  EXPECT_CALL(grpc_callbacks, onFailure(Status::WellKnownGrpcStatus::Internal, "", _));
  helloworld::HelloRequest request_msg;

  Tracing::MockSpan active_span;
  Tracing::MockSpan* child_span{new Tracing::MockSpan()};
  EXPECT_CALL(active_span, spawnChild_(_, "async helloworld.Greeter.SayHello egress", _))
      .WillOnce(Return(child_span));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().Component), Eq(Tracing::Tags::get().Proxy)));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamCluster), Eq("test_cluster")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamAddress), Eq("test_cluster")));
  EXPECT_CALL(*child_span, injectContext(_, _));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().GrpcStatusCode), Eq("13")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().Error), Eq(Tracing::Tags::get().True)));
  EXPECT_CALL(*child_span, finishSpan());

  auto* grpc_request = grpc_client_->send(*method_descriptor_, request_msg, grpc_callbacks,
                                          active_span, Http::AsyncClient::RequestOptions());
  EXPECT_EQ(grpc_request, nullptr);
}

// Validates that when the cluster is not present the grpc_client returns immediately with
// status UNAVAILABLE and error message "Cluster not available"
TEST_F(EnvoyAsyncClientImplTest, StreamHttpClientException) {
  MockAsyncStreamCallbacks<helloworld::HelloReply> grpc_callbacks;
  ON_CALL(cm_, getThreadLocalCluster(_)).WillByDefault(Return(nullptr));
  EXPECT_CALL(grpc_callbacks,
              onRemoteClose(Status::WellKnownGrpcStatus::Unavailable, "Cluster not available"));
  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks, Http::AsyncClient::StreamOptions());
  EXPECT_EQ(grpc_stream, nullptr);
}

TEST_F(EnvoyAsyncClientImplTest, AsyncRequestDetach) {
  NiceMock<MockAsyncRequestCallbacks<helloworld::HelloReply>> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks;

  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  ON_CALL(http_stream, streamInfo()).WillByDefault(ReturnRef(stream_info));

  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });

  const std::string expected_downstream_local_address = "5.5.5.5";
  EXPECT_CALL(grpc_callbacks, onCreateInitialMetadata(_));
  EXPECT_CALL(http_stream, sendHeaders(_, _));

  // Prepare the parent context of this call.
  auto connection_info_provider = std::make_shared<Network::ConnectionInfoSetterImpl>(
      std::make_shared<Network::Address::Ipv4Instance>(expected_downstream_local_address), nullptr);

  StreamInfo::StreamInfoImpl parent_stream_info{context_.time_system_, connection_info_provider,
                                                StreamInfo::FilterState::LifeSpan::FilterChain};
  Http::AsyncClient::ParentContext parent_context{&parent_stream_info};
  testing::NiceMock<Http::MockSidestreamWatermarkCallbacks> watermark_callbacks;
  auto parent_span = std::make_unique<Tracing::NullSpan>();

  Http::AsyncClient::StreamOptions stream_options;
  stream_options.setParentContext(parent_context);
  stream_options.setSidestreamWatermarkCallbacks(&watermark_callbacks);
  stream_options.setParentSpan(*parent_span);

  helloworld::HelloRequest request_msg;
  auto grpc_request = grpc_client_->send(*method_descriptor_, request_msg, grpc_callbacks,
                                         *parent_span, stream_options);
  EXPECT_NE(grpc_request, nullptr);

  EXPECT_CALL(http_stream, removeWatermarkCallbacks());
  stream_info.setParentStreamInfo(parent_stream_info); // Mock Envoy setting parent stream info.

  grpc_request->detach();

  EXPECT_FALSE(grpc_request->streamInfo().parentStreamInfo().has_value());

  // Clean up by simulating a reset from the HTTP stream.
  http_callbacks->onReset();
}

TEST_F(EnvoyAsyncClientImplTest, MultipleFramesWithResetInBetween) {
  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks;
  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });

  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks, Http::AsyncClient::StreamOptions());
  ASSERT_NE(grpc_stream, nullptr);

  // Buffer with two frames.
  Buffer::OwnedImpl data;
  uint8_t flags = 0;
  uint32_t len = 0;
  data.add(&flags, 1);
  data.add(&len, 4);
  data.add(&flags, 1);
  data.add(&len, 4);

  EXPECT_CALL(grpc_callbacks, onReceiveMessage_(_)).WillOnce([&](const helloworld::HelloReply&) {
    grpc_stream->resetStream();
  });

  http_callbacks->onData(data, false);
}

// Helper that starts a stream successfully and hands back the HTTP-level callbacks so the test can
// drive server-side events after the fact.
class WaitForRemoteCloseTest : public EnvoyAsyncClientImplTest {
protected:
  Http::AsyncClient::Stream*
  startStream(AsyncStreamCallbacks<helloworld::HelloReply>& grpc_callbacks,
              Http::AsyncClient::StreamCallbacks*& http_callbacks,
              AsyncStream<helloworld::HelloRequest>& grpc_stream,
              const Http::AsyncClient::StreamOptions& options = {}) {
    ON_CALL(Const(http_stream_), streamInfo()).WillByDefault(ReturnRef(stream_info_));
    ON_CALL(http_stream_, streamInfo()).WillByDefault(ReturnRef(stream_info_));
    EXPECT_CALL(http_client_, start(_, _))
        .WillOnce([&http_callbacks, this](Http::AsyncClient::StreamCallbacks& callbacks,
                                          const Http::AsyncClient::StreamOptions&) {
          http_callbacks = &callbacks;
          return &http_stream_;
        });
    // sendHeaders succeeds (does not reset), so the stream stays open.
    EXPECT_CALL(http_stream_, sendHeaders(_, _));
    grpc_stream = grpc_client_->start(*method_descriptor_, grpc_callbacks, options);
    return &http_stream_;
  }

  // Deliver a full sequence of server-side events (initial metadata, a data frame, and a stream
  // reset) that would each dispatch a callback on a live stream.
  void deliverServerEvents(Http::AsyncClient::StreamCallbacks* http_callbacks) {
    // Server initial metadata.
    http_callbacks->onHeaders(std::make_unique<Http::TestResponseHeaderMapImpl>(
                                  Http::TestResponseHeaderMapImpl{{":status", "200"}}),
                              false);
    // A single (empty) gRPC data frame: 1 byte of flags followed by a 4 byte length.
    Buffer::OwnedImpl data;
    uint8_t flags = 0;
    uint32_t len = 0;
    data.add(&flags, 1);
    data.add(&len, 4);
    http_callbacks->onData(data, false);
    // Server (remote) close.
    http_callbacks->onReset();
  }

  StreamInfo::StreamInfoImpl stream_info_{context_.time_system_, nullptr,
                                          StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream_;
};

// A local half-close may be followed by a remote close while the stream awaits deletion. The
// tracing span must not be finished again when the remote close arrives.
TEST_F(WaitForRemoteCloseTest, SpanFinishedOnceAfterLocalAndRemoteClose) {
  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks = nullptr;
  AsyncStream<helloworld::HelloRequest> grpc_stream;
  Tracing::MockSpan parent_span;
  auto* child_span = new NiceMock<Tracing::MockSpan>();
  EXPECT_CALL(parent_span, spawnChild_(_, "async helloworld.Greeter.SayHello egress", _))
      .WillOnce(Return(child_span));
  EXPECT_CALL(*child_span, finishSpan());

  Http::AsyncClient::StreamOptions options;
  options.setParentSpan(parent_span);
  startStream(grpc_callbacks, http_callbacks, grpc_stream, options);
  ASSERT_NE(grpc_stream, nullptr);
  ASSERT_NE(http_callbacks, nullptr);

  EXPECT_CALL(http_stream_, sendData(_, true));
  grpc_stream.closeStream();
  grpc_stream.waitForRemoteCloseAndDelete();

  EXPECT_CALL(http_stream_, reset());
  http_callbacks->onTrailers(std::make_unique<Http::TestResponseTrailerMapImpl>(
      Http::TestResponseTrailerMapImpl{{"grpc-status", "0"}}));
}

// After the owner detaches via waitForRemoteCloseAndDelete(), the underlying gRPC stream must not
// deliver any further callbacks. This is the guard that makes the ext_proc "graceful gRPC close"
// mode (envoy.reloadable_features.ext_proc_graceful_grpc_close) safe: the ext_proc
// ProcessorStreamImpl half-closes, calls waitForRemoteCloseAndDelete(), and is then destroyed while
// this AsyncStreamImpl lives on awaiting the server's close.
TEST_F(WaitForRemoteCloseTest, NoStreamCallbacksAfterWaitForRemoteCloseAndDelete) {
  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  Http::AsyncClient::StreamCallbacks* http_callbacks = nullptr;
  AsyncStream<helloworld::HelloRequest> grpc_stream;
  startStream(grpc_callbacks, http_callbacks, grpc_stream);
  ASSERT_NE(grpc_stream, nullptr);
  ASSERT_NE(http_callbacks, nullptr);

  // The owner detaches. From here, no callbacks may be delivered.
  grpc_stream.waitForRemoteCloseAndDelete();

  EXPECT_CALL(grpc_callbacks, onReceiveInitialMetadata_(_)).Times(0);
  EXPECT_CALL(grpc_callbacks, onReceiveMessage_(_)).Times(0);
  EXPECT_CALL(grpc_callbacks, onReceiveTrailingMetadata_(_)).Times(0);
  EXPECT_CALL(grpc_callbacks, onRemoteClose(_, _)).Times(0);

  deliverServerEvents(http_callbacks);
}

// Same scenario as above, but the callbacks object is actually destroyed after detaching (as the
// ext_proc ProcessorStreamImpl is). Delivering server events must not touch the freed object; this
// would be caught as a use-after-free under ASAN if the reference were not reset.
TEST_F(WaitForRemoteCloseTest, StreamSurvivesCallbacksDestroyedAfterWaitForRemoteCloseAndDelete) {
  auto grpc_callbacks =
      std::make_unique<NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>>>();
  Http::AsyncClient::StreamCallbacks* http_callbacks = nullptr;
  AsyncStream<helloworld::HelloRequest> grpc_stream;
  startStream(*grpc_callbacks, http_callbacks, grpc_stream);
  ASSERT_NE(grpc_stream, nullptr);
  ASSERT_NE(http_callbacks, nullptr);

  grpc_stream.waitForRemoteCloseAndDelete();

  // The owner destroys the callbacks object while the underlying stream lives on.
  grpc_callbacks.reset();

  // Must be a no-op rather than a use-after-free.
  deliverServerEvents(http_callbacks);
}

TEST_F(EnvoyAsyncClientImplTest, ErrorResponseWhileWaitingForGracefulClose) {
  envoy::config::core::v3::GrpcService config;
  config.mutable_envoy_grpc()->set_cluster_name("test_cluster");
  config.mutable_envoy_grpc()->set_authority("demo.com");
  grpc_client_ = *AsyncClientImpl::create(config, context_);
  EXPECT_CALL(cm_.thread_local_cluster_, httpAsyncClient()).WillRepeatedly(ReturnRef(http_client_));

  Http::AsyncClient::StreamCallbacks* http_callbacks;

  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });
  EXPECT_CALL(http_stream, sendHeaders(_, _));
  {
    NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
    auto grpc_stream = grpc_client_->start(*method_descriptor_, grpc_callbacks,
                                           Http::AsyncClient::StreamOptions());

    grpc_stream.waitForRemoteCloseAndDelete();
    // At this point both the stream and callback are deleted.
  }

  EXPECT_CALL(http_stream, reset());
  // Simulate the HTTP client sending an error response (i.e. due to a timeout) after the gRPC
  // stream and callback objects are deleted.
  http_callbacks->onHeaders(std::make_unique<Http::TestResponseHeaderMapImpl>(
                                Http::TestResponseHeaderMapImpl{{":status", "503"}}),
                            /*end_stream=*/false);
}

TEST_F(EnvoyAsyncClientImplTest, SpuriousDataWhileWaitingForGracefulClose) {
  envoy::config::core::v3::GrpcService config;
  config.mutable_envoy_grpc()->set_cluster_name("test_cluster");
  config.mutable_envoy_grpc()->set_authority("demo.com");
  grpc_client_ = *AsyncClientImpl::create(config, context_);
  EXPECT_CALL(cm_.thread_local_cluster_, httpAsyncClient()).WillRepeatedly(ReturnRef(http_client_));

  Http::AsyncClient::StreamCallbacks* http_callbacks;

  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });
  EXPECT_CALL(http_stream, sendHeaders(_, _));
  {
    NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
    auto grpc_stream = grpc_client_->start(*method_descriptor_, grpc_callbacks,
                                           Http::AsyncClient::StreamOptions());

    grpc_stream.waitForRemoteCloseAndDelete();
    // At this point both the stream and callback are deleted.
  }

  EXPECT_CALL(http_stream, reset());
  // Simulate the server sending a DATA frame (i.e. due to a message timing) after the stream and
  // callback are deleted.
  Envoy::Buffer::OwnedImpl data("some unexpected data");
  http_callbacks->onData(data, false);
}

TEST_F(EnvoyAsyncClientImplTest, ClientDestroyedWhileWaitingForGracefulClose) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.ext_proc_graceful_grpc_close", "true"}});
  envoy::config::core::v3::GrpcService config;
  config.mutable_envoy_grpc()->set_cluster_name("test_cluster");
  config.mutable_envoy_grpc()->set_authority("demo.com");
  RawAsyncClientPtr grpc_client_impl = *AsyncClientImpl::create(config, context_);
  auto grpc_client_ptr =
      std::make_unique<AsyncClient<helloworld::HelloRequest, helloworld::HelloReply>>(
          std::move(grpc_client_impl));
  EXPECT_CALL(cm_.thread_local_cluster_, httpAsyncClient()).WillRepeatedly(ReturnRef(http_client_));

  Http::AsyncClient::StreamCallbacks* http_callbacks;

  StreamInfo::StreamInfoImpl stream_info{context_.time_system_, nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  NiceMock<Http::MockAsyncClientStream> http_stream;
  ON_CALL(Const(http_stream), streamInfo()).WillByDefault(ReturnRef(stream_info));
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&http_callbacks, &http_stream](Http::AsyncClient::StreamCallbacks& callbacks,
                                                const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });
  EXPECT_CALL(http_stream, sendHeaders(_, _));
  {
    NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
    auto grpc_stream = grpc_client_ptr->start(*method_descriptor_, grpc_callbacks,
                                              Http::AsyncClient::StreamOptions());

    grpc_stream.waitForRemoteCloseAndDelete();
    // At this point both the stream and callback are deleted.
  }

  EXPECT_CALL(http_stream, reset());
  // Simulate the AsyncGrpcClient deletion. This can happen if the it is getting evicted from a
  // its cache in the cluster manager.
  // Expect that the stream is reset even if the stream is waiting for a graceful close.
  // Resetting the stream prevents any events from the sidestream server, possibly calling
  // deleted callbacks.
  grpc_client_ptr.reset();
}

// Verify that watermark callbacks registered via setWatermarkCallbacks() after stream creation are
// properly unregistered by removeWatermarkCallbacks().
TEST_F(EnvoyAsyncClientImplTest, SetAndRemoveWatermarkCallbacks) {
  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  NiceMock<Http::MockAsyncClientStream> http_stream;
  EXPECT_CALL(http_client_, start(_, _)).WillOnce(Return(&http_stream));
  EXPECT_CALL(http_stream, sendHeaders(_, _));

  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks, Http::AsyncClient::StreamOptions());
  ASSERT_NE(grpc_stream, nullptr);

  testing::StrictMock<Http::MockSidestreamWatermarkCallbacks> watermark_callbacks;
  EXPECT_CALL(http_stream, setWatermarkCallbacks(testing::Ref(watermark_callbacks)));
  grpc_stream.setWatermarkCallbacks(watermark_callbacks);

  EXPECT_CALL(http_stream, removeWatermarkCallbacks());
  grpc_stream.removeWatermarkCallbacks();
  // Calling removeWatermarkCallbacks() again is a no-op.
  grpc_stream.removeWatermarkCallbacks();

  EXPECT_CALL(http_stream, reset());
  grpc_stream.resetStream();
}

// Verify that watermark callbacks registered via setWatermarkCallbacks() after stream creation are
// unregistered when waitForRemoteCloseAndDelete() detaches the owner.
TEST_F(EnvoyAsyncClientImplTest, SetWatermarkCallbacksRemovedOnWaitForRemoteCloseAndDelete) {
  Http::AsyncClient::StreamCallbacks* http_callbacks = nullptr;
  NiceMock<Http::MockAsyncClientStream> http_stream;
  EXPECT_CALL(http_client_, start(_, _))
      .WillOnce([&](Http::AsyncClient::StreamCallbacks& callbacks,
                    const Http::AsyncClient::StreamOptions&) {
        http_callbacks = &callbacks;
        return &http_stream;
      });
  EXPECT_CALL(http_stream, sendHeaders(_, _));

  {
    NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
    testing::StrictMock<Http::MockSidestreamWatermarkCallbacks> watermark_callbacks;
    auto grpc_stream = grpc_client_->start(*method_descriptor_, grpc_callbacks,
                                           Http::AsyncClient::StreamOptions());
    ASSERT_NE(grpc_stream, nullptr);

    EXPECT_CALL(http_stream, setWatermarkCallbacks(testing::Ref(watermark_callbacks)));
    grpc_stream.setWatermarkCallbacks(watermark_callbacks);

    EXPECT_CALL(http_stream, removeWatermarkCallbacks());
    grpc_stream.waitForRemoteCloseAndDelete();
  }

  // Simulate remote close arriving after the owner and watermark callbacks have been destroyed.
  EXPECT_CALL(http_stream, reset());
  http_callbacks->onTrailers(
      std::make_unique<Http::TestResponseTrailerMapImpl>(Http::TestResponseTrailerMapImpl{
          {"grpc-status", "0"},
      }));
}

// Verify that watermark callbacks registered via setWatermarkCallbacks() after stream creation are
// unregistered when resetStream() cleans up the stream.
TEST_F(EnvoyAsyncClientImplTest, SetWatermarkCallbacksRemovedOnResetStream) {
  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  NiceMock<Http::MockAsyncClientStream> http_stream;
  EXPECT_CALL(http_client_, start(_, _)).WillOnce(Return(&http_stream));
  EXPECT_CALL(http_stream, sendHeaders(_, _));

  auto grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks, Http::AsyncClient::StreamOptions());
  ASSERT_NE(grpc_stream, nullptr);

  testing::StrictMock<Http::MockSidestreamWatermarkCallbacks> watermark_callbacks;
  EXPECT_CALL(http_stream, setWatermarkCallbacks(testing::Ref(watermark_callbacks)));
  grpc_stream.setWatermarkCallbacks(watermark_callbacks);

  EXPECT_CALL(http_stream, removeWatermarkCallbacks());
  EXPECT_CALL(http_stream, reset());
  grpc_stream.resetStream();
}

} // namespace
} // namespace Grpc
} // namespace Envoy
