#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "envoy/config/core/v3/grpc_service.pb.h"
#include "envoy/buffer/buffer.h"
#include "envoy/grpc/async_client.h"
#include "envoy/http/async_client.h"
#include "envoy/stats/scope.h"
#include "envoy/tracing/trace_context.h"
#include "envoy/tracing/trace_driver.h"

#include "source/common/api/api_impl.h"
#include "source/common/event/dispatcher_impl.h"
#include "source/common/grpc/common.h"
#include "source/common/grpc/google_async_client_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/common/stream_info/stream_info_impl.h"

#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/tracing/mocks.h"
#include "test/proto/helloworld.pb.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/test_time.h"
#include "test/test_common/utility.h"

#include "absl/strings/string_view.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::Eq;
using testing::NiceMock;
using testing::Return;

namespace Envoy {
namespace Grpc {
namespace {

class MockGenericStub : public GoogleStub {
public:
  MOCK_METHOD(grpc::GenericClientAsyncReaderWriter*, PrepareCall_,
              (grpc::ClientContext * context, const grpc::string& method,
               grpc::CompletionQueue* cq));

  std::unique_ptr<grpc::GenericClientAsyncReaderWriter>
  PrepareCall(grpc::ClientContext* context, const grpc::string& method,
              grpc::CompletionQueue* cq) override {
    return std::unique_ptr<grpc::GenericClientAsyncReaderWriter>(PrepareCall_(context, method, cq));
  }
};

class MockStubFactory : public GoogleStubFactory {
public:
  GoogleStubSharedPtr createStub(std::shared_ptr<grpc::Channel> /*channel*/) override {
    return shared_stub_;
  }

  NiceMock<MockGenericStub>* stub_ = new NiceMock<MockGenericStub>();
  GoogleStubSharedPtr shared_stub_{stub_};
};

class EnvoyGoogleAsyncClientImplTest : public testing::Test {
public:
  EnvoyGoogleAsyncClientImplTest()
      : api_(Api::createApiForTest(stats_store_)),
        dispatcher_(api_->allocateDispatcher("test_thread")), scope_(stats_store_.rootScope()),
        method_descriptor_(helloworld::Greeter::descriptor()->FindMethodByName("SayHello")),
        stat_names_(scope_->symbolTable()) {

    ON_CALL(context_, api()).WillByDefault(testing::ReturnRef(*api_));
    auto* google_grpc = config_.mutable_google_grpc();
    google_grpc->set_target_uri("fake_address");
    google_grpc->set_stat_prefix("test_cluster");

    auto& initial_metadata_entry = *config_.mutable_initial_metadata()->Add();
    initial_metadata_entry.set_key("downstream-local-address");
    initial_metadata_entry.set_value("%DOWNSTREAM_LOCAL_ADDRESS_WITHOUT_PORT%");

    tls_ = std::make_unique<GoogleAsyncClientThreadLocal>(*api_);
  }

  virtual void initialize() {
    auto client = std::make_unique<GoogleAsyncClientImpl>(*dispatcher_, *tls_, stub_factory_,
                                                          scope_, config_, context_, stat_names_);
    raw_grpc_client_ = client.get();
    grpc_client_ = std::move(client);
  }

  envoy::config::core::v3::GrpcService config_;
  DangerousDeprecatedTestTime test_time_;
  Stats::IsolatedStoreImpl stats_store_;
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  NiceMock<Server::Configuration::MockServerFactoryContext> context_;
  Stats::ScopeSharedPtr scope_;
  GoogleAsyncClientThreadLocalPtr tls_;
  MockStubFactory stub_factory_;
  const Protobuf::MethodDescriptor* method_descriptor_;
  StatNames stat_names_;
  GoogleAsyncClientImpl* raw_grpc_client_{nullptr};
  AsyncClient<helloworld::HelloRequest, helloworld::HelloReply> grpc_client_;
};

class RecordingGoogleAsyncStreamImpl : public GoogleAsyncStreamImpl {
public:
  RecordingGoogleAsyncStreamImpl(GoogleAsyncClientImpl& parent, absl::string_view service_full_name,
                                 absl::string_view method_name, RawAsyncStreamCallbacks& callbacks,
                                 const Http::AsyncClient::StreamOptions& options,
                                 std::multimap<std::string, std::string>& sent_metadata)
      : GoogleAsyncStreamImpl(parent, service_full_name, method_name, callbacks, options),
        sent_metadata_(sent_metadata) {}

protected:
  void addClientContextMetadata(const std::string& key, const std::string& value) override {
    sent_metadata_.emplace(key, value);
    GoogleAsyncStreamImpl::addClientContextMetadata(key, value);
  }

private:
  std::multimap<std::string, std::string>& sent_metadata_;
};

class RecordingGoogleAsyncRequestImpl : public GoogleAsyncRequestImpl {
public:
  RecordingGoogleAsyncRequestImpl(GoogleAsyncClientImpl& parent,
                                  absl::string_view service_full_name,
                                  absl::string_view method_name, Buffer::InstancePtr request,
                                  RawAsyncRequestCallbacks& callbacks, Tracing::Span& parent_span,
                                  const Http::AsyncClient::RequestOptions& options,
                                  std::multimap<std::string, std::string>& sent_metadata)
      : GoogleAsyncRequestImpl(parent, service_full_name, method_name, std::move(request),
                               callbacks, parent_span, options),
        sent_metadata_(sent_metadata) {}

protected:
  void addClientContextMetadata(const std::string& key, const std::string& value) override {
    sent_metadata_.emplace(key, value);
    GoogleAsyncStreamImpl::addClientContextMetadata(key, value);
  }

private:
  std::multimap<std::string, std::string>& sent_metadata_;
};

// Verify that grpc client check for thread consistency.
TEST_F(EnvoyGoogleAsyncClientImplTest, ThreadSafe) {
  initialize();
  ON_CALL(*stub_factory_.stub_, PrepareCall_(_, _, _)).WillByDefault(Return(nullptr));
  Thread::ThreadPtr thread = Thread::threadFactoryForTest().createThread([&]() {
    NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
    // Verify that using the grpc client in a different thread cause assertion failure.
    EXPECT_DEBUG_DEATH(grpc_client_->start(*method_descriptor_, grpc_callbacks,
                                           Http::AsyncClient::StreamOptions()),
                       "isThreadSafe");
  });
  thread->join();
}

// Validate that a failure in gRPC stub call creation returns immediately with
// status UNAVAILABLE.
TEST_F(EnvoyGoogleAsyncClientImplTest, StreamHttpStartFail) {
  initialize();

  Tracing::MockSpan parent_span;
  Tracing::MockSpan* child_span{new Tracing::MockSpan()};

  EXPECT_CALL(parent_span, spawnChild_(_, "async helloworld.Greeter.SayHello egress", _))
      .WillOnce(Return(child_span));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().Component), Eq(Tracing::Tags::get().Proxy)));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamCluster), Eq("test_cluster")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamAddress), Eq("fake_address")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().GrpcStatusCode), Eq("14")));
  EXPECT_CALL(*child_span, injectContext(_, _));
  EXPECT_CALL(*child_span, finishSpan());
  EXPECT_CALL(*child_span, setSampled(true));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().Error), Eq(Tracing::Tags::get().True)));

  EXPECT_CALL(*stub_factory_.stub_, PrepareCall_(_, _, _)).WillOnce(Return(nullptr));
  MockAsyncStreamCallbacks<helloworld::HelloReply> grpc_callbacks;
  EXPECT_CALL(grpc_callbacks, onCreateInitialMetadata(_));
  EXPECT_CALL(grpc_callbacks, onReceiveTrailingMetadata_(_));
  EXPECT_CALL(grpc_callbacks, onRemoteClose(Status::WellKnownGrpcStatus::Unavailable, ""));
  Http::AsyncClient::StreamOptions stream_options;
  stream_options.setParentSpan(parent_span).setSampled(true);

  auto grpc_stream = grpc_client_->start(*method_descriptor_, grpc_callbacks, stream_options);
  EXPECT_TRUE(grpc_stream == nullptr);
}

// Validate that the metadata header is the initial metadata in gRPC service config and the value is
// interpolated.
TEST_F(EnvoyGoogleAsyncClientImplTest, MetadataIsInitialized) {
  initialize();

  EXPECT_CALL(*stub_factory_.stub_, PrepareCall_(_, _, _)).WillOnce(Return(nullptr));
  MockAsyncStreamCallbacks<helloworld::HelloReply> grpc_callbacks;

  const std::string expected_downstream_local_address = "5.5.5.5";
  EXPECT_CALL(grpc_callbacks,
              onCreateInitialMetadata(testing::Truly([&expected_downstream_local_address](
                                                         Http::RequestHeaderMap& headers) {
                return headers.get(Http::LowerCaseString("downstream-local-address"))[0]->value() ==
                       expected_downstream_local_address;
              })));

  EXPECT_CALL(grpc_callbacks, onReceiveTrailingMetadata_(_));
  EXPECT_CALL(grpc_callbacks, onRemoteClose(Status::WellKnownGrpcStatus::Unavailable, ""));

  // Prepare the parent context of this call.
  auto connection_info_provider = std::make_shared<Network::ConnectionInfoSetterImpl>(
      std::make_shared<Network::Address::Ipv4Instance>(expected_downstream_local_address), nullptr);
  StreamInfo::StreamInfoImpl stream_info{test_time_.timeSystem(), connection_info_provider,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  Http::AsyncClient::ParentContext parent_context{&stream_info};

  Http::AsyncClient::StreamOptions stream_options;
  stream_options.setParentContext(parent_context);

  auto grpc_stream = grpc_client_->start(*method_descriptor_, grpc_callbacks, stream_options);
  EXPECT_TRUE(grpc_stream == nullptr);
}

// Validate that a failure in gRPC stub call creation returns immediately with
// status UNAVAILABLE.
TEST_F(EnvoyGoogleAsyncClientImplTest, RequestHttpStartFail) {
  initialize();

  EXPECT_CALL(*stub_factory_.stub_, PrepareCall_(_, _, _)).WillOnce(Return(nullptr));
  MockAsyncRequestCallbacks<helloworld::HelloReply> grpc_callbacks;
  EXPECT_CALL(grpc_callbacks, onCreateInitialMetadata(_));
  EXPECT_CALL(grpc_callbacks, onFailure(Status::WellKnownGrpcStatus::Unavailable, "", _));
  helloworld::HelloRequest request_msg;

  Tracing::MockSpan active_span;
  Tracing::MockSpan* child_span{new Tracing::MockSpan()};
  EXPECT_CALL(active_span, spawnChild_(_, "async helloworld.Greeter.SayHello egress", _))
      .WillOnce(Return(child_span));
  EXPECT_CALL(*child_span,
              setTag(Eq(Tracing::Tags::get().Component), Eq(Tracing::Tags::get().Proxy)));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamCluster), Eq("test_cluster")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().UpstreamAddress), Eq("fake_address")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().GrpcStatusCode), Eq("14")));
  EXPECT_CALL(*child_span, setTag(Eq(Tracing::Tags::get().Error), Eq(Tracing::Tags::get().True)));
  EXPECT_CALL(*child_span, finishSpan());
  EXPECT_CALL(*child_span, injectContext(_, _));

  auto* grpc_request = grpc_client_->send(*method_descriptor_, request_msg, grpc_callbacks,
                                          active_span, Http::AsyncClient::RequestOptions());
  EXPECT_TRUE(grpc_request == nullptr);
}

// Validate that the request span is marked as not sampled when the caller opts out of sampling.
TEST_F(EnvoyGoogleAsyncClientImplTest, RequestSpanNotSampled) {
  initialize();

  EXPECT_CALL(*stub_factory_.stub_, PrepareCall_(_, _, _)).WillOnce(Return(nullptr));
  MockAsyncRequestCallbacks<helloworld::HelloReply> grpc_callbacks;
  EXPECT_CALL(grpc_callbacks, onCreateInitialMetadata(_));
  EXPECT_CALL(grpc_callbacks, onFailure(Status::WellKnownGrpcStatus::Unavailable, "", _));
  helloworld::HelloRequest request_msg;

  Tracing::MockSpan active_span;
  Tracing::MockSpan* child_span{new Tracing::MockSpan()};
  EXPECT_CALL(active_span, spawnChild_(_, "async helloworld.Greeter.SayHello egress", _))
      .WillOnce(Return(child_span));
  EXPECT_CALL(*child_span, setTag(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(*child_span, finishSpan());
  EXPECT_CALL(*child_span, injectContext(_, _));
  EXPECT_CALL(*child_span, setSampled(false));

  auto* grpc_request =
      grpc_client_->send(*method_descriptor_, request_msg, grpc_callbacks, active_span,
                         Http::AsyncClient::RequestOptions().setSampled(false));
  EXPECT_TRUE(grpc_request == nullptr);
}

// Validate that the sampling decision of the parent is not overridden with default options.
TEST_F(EnvoyGoogleAsyncClientImplTest, RequestSpanDefaultSampling) {
  initialize();

  EXPECT_CALL(*stub_factory_.stub_, PrepareCall_(_, _, _)).WillOnce(Return(nullptr));
  MockAsyncRequestCallbacks<helloworld::HelloReply> grpc_callbacks;
  EXPECT_CALL(grpc_callbacks, onCreateInitialMetadata(_));
  EXPECT_CALL(grpc_callbacks, onFailure(Status::WellKnownGrpcStatus::Unavailable, "", _));
  helloworld::HelloRequest request_msg;

  Tracing::MockSpan active_span;
  Tracing::MockSpan* child_span{new Tracing::MockSpan()};
  EXPECT_CALL(active_span, spawnChild_(_, "async helloworld.Greeter.SayHello egress", _))
      .WillOnce(Return(child_span));
  EXPECT_CALL(*child_span, setTag(_, _)).Times(testing::AnyNumber());
  EXPECT_CALL(*child_span, finishSpan());
  EXPECT_CALL(*child_span, injectContext(_, _));
  EXPECT_CALL(*child_span, setSampled(_)).Times(0);

  auto* grpc_request = grpc_client_->send(*method_descriptor_, request_msg, grpc_callbacks,
                                          active_span, Http::AsyncClient::RequestOptions());
  EXPECT_TRUE(grpc_request == nullptr);
}

// Validate that with the runtime guard enabled, "-bin" headers in Http::RequestHeaderMap
// (from GrpcService.initial_metadata, tracer injectContext, and onCreateInitialMetadata) are
// Base64-decoded (padded, unpadded, and comma-delimited) before ClientContext::AddMetadata(),
// invalid Base64 falls back to raw value, non-"-bin" headers are untouched, and injectContext()
// runs before onCreateInitialMetadata() with requestHeaders() populated.
TEST_F(EnvoyGoogleAsyncClientImplTest, BinaryMetadataDecodedAtLibgrpcBoundaryOnStream) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_async_client_base64_bin_headers_in_header_map", "true"}});

  auto* entry = config_.mutable_initial_metadata()->Add();
  entry->set_key("static-binary-metadata-bin");
  entry->set_value("5L2g5aW977yM5LiW55WM44CC");

  entry = config_.mutable_initial_metadata()->Add();
  entry->set_key("plain-base64-looking");
  entry->set_value("AAABAgM=");
  initialize();

  // Unpadded Base64 of 29 bytes starting with \x00\x00, and padded Base64 of \x00\x00\x01\x02\x03.
  constexpr absl::string_view kUnpaddedTraceBin = "AABAQUJDREVGR0hJSktMTU5PAWFiY2RlZmdoAgE";
  const std::string kExpectedTraceBinRaw("\x00\x00@ABCDEFGHIJKLMNO\x01"
                                         "abcdefgh\x02\x01",
                                         29);
  constexpr absl::string_view kPaddedRefKeyBin = "AAABAgM=";
  const std::string kExpectedRefKeyBinRaw("\x00\x00\x01\x02\x03", 5);

  std::multimap<std::string, std::string> sent_metadata;
  EXPECT_CALL(*stub_factory_.stub_, PrepareCall_(_, _, _)).WillOnce(Return(nullptr));

  Tracing::MockSpan parent_span;
  auto* child_span = new NiceMock<Tracing::MockSpan>();
  EXPECT_CALL(parent_span, spawnChild_(_, _, _)).WillOnce(Return(child_span));
  EXPECT_CALL(*child_span, injectContext(_, _))
      .WillOnce([kUnpaddedTraceBin, kPaddedRefKeyBin](Tracing::TraceContext& trace_context,
                                                      const Tracing::UpstreamContext&) {
        EXPECT_TRUE(trace_context.requestHeaders().has_value());
        trace_context.set("grpc-trace-bin", kUnpaddedTraceBin);
        trace_context.set("traceparent", "tracer-traceparent");
        static const Tracing::TraceContextHandler kRefKeyBinHandler("x-trace-refkey-bin");
        kRefKeyBinHandler.setRefKey(trace_context, kPaddedRefKeyBin);
      });

  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  EXPECT_CALL(grpc_callbacks, onCreateInitialMetadata(_))
      .WillOnce([kUnpaddedTraceBin](Http::RequestHeaderMap& headers) {
        const auto trace_bin = headers.get(Http::LowerCaseString("grpc-trace-bin"));
        EXPECT_FALSE(trace_bin.empty());
        if (!trace_bin.empty()) {
          EXPECT_EQ(trace_bin[0]->value().getStringView(), kUnpaddedTraceBin);
        }
        headers.setCopy(Http::LowerCaseString("traceparent"), "callback-traceparent");
        headers.addCopy(Http::LowerCaseString("callback-padded-bin"),
                        "44GT44KT44Gr44Gh44GvIOS4lueVjA==");
        headers.addCopy(Http::LowerCaseString("callback-unpadded-bin"), "5pu05aSaYmlu");
        headers.addCopy(Http::LowerCaseString("all-zero-bin"), "AAAA");
        headers.appendCopy(Http::LowerCaseString("comma-joined-bin"), "AAAB");
        headers.appendCopy(Http::LowerCaseString("comma-joined-bin"), "AAABAgM=");
        headers.addCopy(Http::LowerCaseString("comma-ows-bin"), "AGZvbw== , YmFy");
        headers.addCopy(Http::LowerCaseString("comma-tab-ows-bin"), "AAAB,\tAAAC");
        headers.addCopy(Http::LowerCaseString("comma-ows-empty-bin"), "AAAB, ");
        headers.addCopy(Http::LowerCaseString("invalid-comma-bin"), "AAAB,not!base64");
        headers.addCopy(Http::LowerCaseString("comma-bad-pad-bin"), "AAAB,AA=");
        headers.addCopy(Http::LowerCaseString("trailing-comma-bin"), "AAAB,");
        headers.addCopy(Http::LowerCaseString("leading-comma-bin"), ",AAAB");
        headers.addCopy(Http::LowerCaseString("empty-middle-comma-bin"), "AAAB,,AAAC");
        headers.addCopy(Http::LowerCaseString("only-comma-bin"), ",");
        headers.addCopy(Http::LowerCaseString("short-pad-bin"), "AA=");
        headers.addCopy(Http::LowerCaseString("over-pad-bin"), "AAA==");
        headers.addCopy(Http::LowerCaseString("extra-pad-bin"), "AAAB==");
        headers.addCopy(Http::LowerCaseString("quad-pad-bin"), "====");
        headers.addCopy(Http::LowerCaseString("pad-only-two-bin"), "==");
        headers.addCopy(Http::LowerCaseString("pad-only-one-bin"), "=");
        headers.addCopy(Http::LowerCaseString("empty-bin"), "");
        headers.addCopy(Http::LowerCaseString("single-space-bin"), " ");
        headers.addCopy(Http::LowerCaseString("single-trailing-space-bin"), "foo ");
        headers.addCopy(Http::LowerCaseString("-bin"), "AAABAgM=");
        headers.addCopy(Http::LowerCaseString("invalid-base64-bin"), "not!base64");
        headers.addCopy(Http::LowerCaseString("whitespace-bin"), "hello world");
        headers.addCopy(Http::LowerCaseString("dot-pad-bin"), "hel.");
        headers.addCopy(Http::LowerCaseString("bad-padbits-bin"), "Zh==");
      });

  RecordingGoogleAsyncStreamImpl grpc_stream(
      *raw_grpc_client_, method_descriptor_->service()->full_name(), method_descriptor_->name(),
      grpc_callbacks, Http::AsyncClient::StreamOptions().setParentSpan(parent_span), sent_metadata);
  grpc_stream.initialize(false);

  auto findValue = [&sent_metadata](const std::string& key) -> std::string {
    auto it = sent_metadata.find(key);
    EXPECT_NE(it, sent_metadata.end()) << "Missing metadata key: " << key;
    return it != sent_metadata.end() ? it->second : "";
  };
  auto findAllValues = [&sent_metadata](const std::string& key) -> std::vector<std::string> {
    std::vector<std::string> values;
    auto range = sent_metadata.equal_range(key);
    for (auto it = range.first; it != range.second; ++it) {
      values.push_back(it->second);
    }
    return values;
  };
  EXPECT_EQ(findValue("static-binary-metadata-bin"), "你好，世界。");
  EXPECT_EQ(findValue("callback-padded-bin"), "こんにちは 世界");
  EXPECT_EQ(findValue("callback-unpadded-bin"), "更多bin");
  EXPECT_EQ(findValue("all-zero-bin"), std::string("\x00\x00\x00", 3));
  EXPECT_THAT(findAllValues("comma-joined-bin"),
              testing::ElementsAre(std::string("\x00\x00\x01", 3), kExpectedRefKeyBinRaw));
  EXPECT_THAT(findAllValues("comma-ows-bin"),
              testing::ElementsAre(std::string("\x00" "foo", 4), "bar"));
  EXPECT_THAT(findAllValues("comma-tab-ows-bin"),
              testing::ElementsAre(std::string("\x00\x00\x01", 3), std::string("\x00\x00\x02", 3)));
  EXPECT_THAT(findAllValues("comma-ows-empty-bin"),
              testing::ElementsAre(std::string("\x00\x00\x01", 3), ""));
  EXPECT_THAT(findAllValues("invalid-comma-bin"), testing::ElementsAre("AAAB,not!base64"));
  EXPECT_THAT(findAllValues("comma-bad-pad-bin"), testing::ElementsAre("AAAB,AA="));
  EXPECT_THAT(findAllValues("trailing-comma-bin"),
              testing::ElementsAre(std::string("\x00\x00\x01", 3), ""));
  EXPECT_THAT(findAllValues("leading-comma-bin"),
              testing::ElementsAre("", std::string("\x00\x00\x01", 3)));
  EXPECT_THAT(findAllValues("empty-middle-comma-bin"),
              testing::ElementsAre(std::string("\x00\x00\x01", 3), "",
                                   std::string("\x00\x00\x02", 3)));
  EXPECT_THAT(findAllValues("only-comma-bin"), testing::ElementsAre("", ""));
  EXPECT_EQ(findValue("short-pad-bin"), "AA=");
  EXPECT_EQ(findValue("over-pad-bin"), "AAA==");
  EXPECT_EQ(findValue("extra-pad-bin"), "AAAB==");
  EXPECT_EQ(findValue("quad-pad-bin"), "====");
  EXPECT_EQ(findValue("pad-only-two-bin"), "==");
  EXPECT_EQ(findValue("pad-only-one-bin"), "=");
  EXPECT_EQ(findValue("empty-bin"), "");
  EXPECT_EQ(findValue("single-space-bin"), " ");
  EXPECT_EQ(findValue("single-trailing-space-bin"), "foo ");
  EXPECT_EQ(findValue("-bin"), "AAABAgM=");
  EXPECT_EQ(findValue("grpc-trace-bin"), kExpectedTraceBinRaw);
  EXPECT_EQ(findValue("x-trace-refkey-bin"), kExpectedRefKeyBinRaw);
  EXPECT_EQ(findValue("traceparent"), "callback-traceparent");
  EXPECT_EQ(findValue("invalid-base64-bin"), "not!base64");
  EXPECT_EQ(findValue("whitespace-bin"), "hello world");
  EXPECT_EQ(findValue("dot-pad-bin"), "hel.");
  EXPECT_EQ(findValue("bad-padbits-bin"), "Zh==");
  EXPECT_EQ(findValue("plain-base64-looking"), "AAABAgM=");
}

// Validate the same Base64 decoding at the libgrpc boundary and single span injection on unary
// requests when the runtime guard is enabled.
TEST_F(EnvoyGoogleAsyncClientImplTest, BinaryMetadataDecodedAtLibgrpcBoundaryOnRequest) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_async_client_base64_bin_headers_in_header_map", "true"}});

  auto* entry = config_.mutable_initial_metadata()->Add();
  entry->set_key("static-binary-metadata-bin");
  entry->set_value("5L2g5aW977yM5LiW55WM44CC");

  entry = config_.mutable_initial_metadata()->Add();
  entry->set_key("plain-base64-looking");
  entry->set_value("AAABAgM=");
  initialize();

  constexpr absl::string_view kUnpaddedTraceBin = "AABAQUJDREVGR0hJSktMTU5PAWFiY2RlZmdoAgE";
  const std::string kExpectedTraceBinRaw("\x00\x00@ABCDEFGHIJKLMNO\x01"
                                         "abcdefgh\x02\x01",
                                         29);
  constexpr absl::string_view kPaddedRefKeyBin = "AAABAgM=";
  const std::string kExpectedRefKeyBinRaw("\x00\x00\x01\x02\x03", 5);

  std::multimap<std::string, std::string> sent_metadata;
  EXPECT_CALL(*stub_factory_.stub_, PrepareCall_(_, _, _)).WillOnce(Return(nullptr));

  Tracing::MockSpan parent_span;
  auto* child_span = new NiceMock<Tracing::MockSpan>();
  EXPECT_CALL(parent_span, spawnChild_(_, _, _)).WillOnce(Return(child_span));
  EXPECT_CALL(*child_span, injectContext(_, _))
      .WillOnce([kUnpaddedTraceBin, kPaddedRefKeyBin](Tracing::TraceContext& trace_context,
                                                      const Tracing::UpstreamContext&) {
        EXPECT_TRUE(trace_context.requestHeaders().has_value());
        trace_context.set("grpc-trace-bin", kUnpaddedTraceBin);
        trace_context.set("traceparent", "tracer-traceparent");
        static const Tracing::TraceContextHandler kRefKeyBinHandler("x-trace-refkey-bin");
        kRefKeyBinHandler.setRefKey(trace_context, kPaddedRefKeyBin);
      });

  NiceMock<MockAsyncRequestCallbacks<helloworld::HelloReply>> grpc_callbacks;
  EXPECT_CALL(grpc_callbacks, onCreateInitialMetadata(_))
      .WillOnce([kUnpaddedTraceBin](Http::RequestHeaderMap& headers) {
        const auto trace_bin = headers.get(Http::LowerCaseString("grpc-trace-bin"));
        EXPECT_FALSE(trace_bin.empty());
        if (!trace_bin.empty()) {
          EXPECT_EQ(trace_bin[0]->value().getStringView(), kUnpaddedTraceBin);
        }
        headers.setCopy(Http::LowerCaseString("traceparent"), "callback-traceparent");
        headers.addCopy(Http::LowerCaseString("callback-padded-bin"),
                        "44GT44KT44Gr44Gh44GvIOS4lueVjA==");
        headers.addCopy(Http::LowerCaseString("invalid-base64-bin"), "not!base64");
      });

  helloworld::HelloRequest request_msg;
  RecordingGoogleAsyncRequestImpl grpc_request(
      *raw_grpc_client_, method_descriptor_->service()->full_name(), method_descriptor_->name(),
      Common::serializeMessage(request_msg), grpc_callbacks, parent_span,
      Http::AsyncClient::RequestOptions(), sent_metadata);
  grpc_request.initialize(true);

  auto findValue = [&sent_metadata](const std::string& key) -> std::string {
    auto it = sent_metadata.find(key);
    EXPECT_NE(it, sent_metadata.end()) << "Missing metadata key: " << key;
    return it != sent_metadata.end() ? it->second : "";
  };
  EXPECT_EQ(findValue("static-binary-metadata-bin"), "你好，世界。");
  EXPECT_EQ(findValue("callback-padded-bin"), "こんにちは 世界");
  EXPECT_EQ(findValue("grpc-trace-bin"), kExpectedTraceBinRaw);
  EXPECT_EQ(findValue("x-trace-refkey-bin"), kExpectedRefKeyBinRaw);
  EXPECT_EQ(findValue("traceparent"), "callback-traceparent");
  EXPECT_EQ(findValue("invalid-base64-bin"), "not!base64");
  EXPECT_EQ(findValue("plain-base64-looking"), "AAABAgM=");
}

// Validate legacy behavior when the runtime guard is disabled: all "-bin" values are forwarded
// raw to ClientContext::AddMetadata(), trace_context.requestHeaders() remains populated, and
// injectContext() runs before onCreateInitialMetadata().
TEST_F(EnvoyGoogleAsyncClientImplTest, BinaryMetadataPassedRawWhenGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_async_client_base64_bin_headers_in_header_map", "false"}});

  auto* entry = config_.mutable_initial_metadata()->Add();
  entry->set_key("static-binary-metadata-bin");
  entry->set_value("你好，世界。");

  entry = config_.mutable_initial_metadata()->Add();
  entry->set_key("plain-header");
  entry->set_value("plain-value");
  initialize();

  constexpr absl::string_view kUnpaddedTraceBin = "AABAQUJDREVGR0hJSktMTU5PAWFiY2RlZmdoAgE";
  constexpr absl::string_view kPaddedRefKeyBin = "AAABAgM=";

  std::multimap<std::string, std::string> sent_metadata;
  EXPECT_CALL(*stub_factory_.stub_, PrepareCall_(_, _, _)).WillOnce(Return(nullptr));

  Tracing::MockSpan parent_span;
  auto* child_span = new NiceMock<Tracing::MockSpan>();
  EXPECT_CALL(parent_span, spawnChild_(_, _, _)).WillOnce(Return(child_span));
  EXPECT_CALL(*child_span, injectContext(_, _))
      .WillOnce([kUnpaddedTraceBin, kPaddedRefKeyBin](Tracing::TraceContext& trace_context,
                                                      const Tracing::UpstreamContext&) {
        EXPECT_TRUE(trace_context.requestHeaders().has_value());
        trace_context.set("-bin", "AAAB");
        trace_context.set("grpc-trace-bin", kUnpaddedTraceBin);
        trace_context.set("traceparent", "tracer-traceparent");
        static const Tracing::TraceContextHandler kRefKeyBinHandler("x-trace-refkey-bin");
        kRefKeyBinHandler.setRefKey(trace_context, kPaddedRefKeyBin);
      });

  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  EXPECT_CALL(grpc_callbacks, onCreateInitialMetadata(_))
      .WillOnce([kUnpaddedTraceBin](Http::RequestHeaderMap& headers) {
        const auto trace_bin = headers.get(Http::LowerCaseString("grpc-trace-bin"));
        EXPECT_FALSE(trace_bin.empty());
        if (!trace_bin.empty()) {
          EXPECT_EQ(trace_bin[0]->value().getStringView(), kUnpaddedTraceBin);
        }
        headers.setCopy(Http::LowerCaseString("traceparent"), "callback-traceparent");
        headers.addCopy(Http::LowerCaseString("somemore-bin"), "更多bin");
      });

  RecordingGoogleAsyncStreamImpl grpc_stream(
      *raw_grpc_client_, method_descriptor_->service()->full_name(), method_descriptor_->name(),
      grpc_callbacks, Http::AsyncClient::StreamOptions().setParentSpan(parent_span), sent_metadata);
  grpc_stream.initialize(false);

  auto findValue = [&sent_metadata](const std::string& key) -> std::string {
    auto it = sent_metadata.find(key);
    EXPECT_NE(it, sent_metadata.end()) << "Missing metadata key: " << key;
    return it != sent_metadata.end() ? it->second : "";
  };
  EXPECT_EQ(findValue("static-binary-metadata-bin"), "你好，世界。");
  EXPECT_EQ(findValue("somemore-bin"), "更多bin");
  EXPECT_EQ(findValue("-bin"), "AAAB");
  EXPECT_EQ(findValue("grpc-trace-bin"), kUnpaddedTraceBin);
  EXPECT_EQ(findValue("x-trace-refkey-bin"), kPaddedRefKeyBin);
  EXPECT_EQ(findValue("traceparent"), "callback-traceparent");
  EXPECT_EQ(findValue("plain-header"), "plain-value");
}

// Validate legacy unary request behavior when the runtime guard is disabled.
TEST_F(EnvoyGoogleAsyncClientImplTest, BinaryMetadataPassedRawWhenGuardDisabledOnRequest) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.grpc_async_client_base64_bin_headers_in_header_map", "false"}});

  auto* entry = config_.mutable_initial_metadata()->Add();
  entry->set_key("static-binary-metadata-bin");
  entry->set_value("你好，世界。");

  entry = config_.mutable_initial_metadata()->Add();
  entry->set_key("plain-header");
  entry->set_value("plain-value");
  initialize();

  constexpr absl::string_view kUnpaddedTraceBin = "AABAQUJDREVGR0hJSktMTU5PAWFiY2RlZmdoAgE";
  constexpr absl::string_view kPaddedRefKeyBin = "AAABAgM=";

  std::multimap<std::string, std::string> sent_metadata;
  EXPECT_CALL(*stub_factory_.stub_, PrepareCall_(_, _, _)).WillOnce(Return(nullptr));

  Tracing::MockSpan parent_span;
  auto* child_span = new NiceMock<Tracing::MockSpan>();
  EXPECT_CALL(parent_span, spawnChild_(_, _, _)).WillOnce(Return(child_span));
  EXPECT_CALL(*child_span, injectContext(_, _))
      .WillOnce([kUnpaddedTraceBin, kPaddedRefKeyBin](Tracing::TraceContext& trace_context,
                                                      const Tracing::UpstreamContext&) {
        EXPECT_TRUE(trace_context.requestHeaders().has_value());
        trace_context.set("-bin", "AAAB");
        trace_context.set("grpc-trace-bin", kUnpaddedTraceBin);
        trace_context.set("traceparent", "tracer-traceparent");
        static const Tracing::TraceContextHandler kRefKeyBinHandler("x-trace-refkey-bin");
        kRefKeyBinHandler.setRefKey(trace_context, kPaddedRefKeyBin);
      });

  NiceMock<MockAsyncRequestCallbacks<helloworld::HelloReply>> grpc_callbacks;
  EXPECT_CALL(grpc_callbacks, onCreateInitialMetadata(_))
      .WillOnce([kUnpaddedTraceBin](Http::RequestHeaderMap& headers) {
        const auto trace_bin = headers.get(Http::LowerCaseString("grpc-trace-bin"));
        EXPECT_FALSE(trace_bin.empty());
        if (!trace_bin.empty()) {
          EXPECT_EQ(trace_bin[0]->value().getStringView(), kUnpaddedTraceBin);
        }
        headers.setCopy(Http::LowerCaseString("traceparent"), "callback-traceparent");
        headers.addCopy(Http::LowerCaseString("somemore-bin"), "更多bin");
      });

  helloworld::HelloRequest request_msg;
  RecordingGoogleAsyncRequestImpl grpc_request(
      *raw_grpc_client_, method_descriptor_->service()->full_name(), method_descriptor_->name(),
      Common::serializeMessage(request_msg), grpc_callbacks, parent_span,
      Http::AsyncClient::RequestOptions(), sent_metadata);
  grpc_request.initialize(true);

  auto findValue = [&sent_metadata](const std::string& key) -> std::string {
    auto it = sent_metadata.find(key);
    EXPECT_NE(it, sent_metadata.end()) << "Missing metadata key: " << key;
    return it != sent_metadata.end() ? it->second : "";
  };
  EXPECT_EQ(findValue("static-binary-metadata-bin"), "你好，世界。");
  EXPECT_EQ(findValue("somemore-bin"), "更多bin");
  EXPECT_EQ(findValue("-bin"), "AAAB");
  EXPECT_EQ(findValue("grpc-trace-bin"), kUnpaddedTraceBin);
  EXPECT_EQ(findValue("x-trace-refkey-bin"), kPaddedRefKeyBin);
  EXPECT_EQ(findValue("traceparent"), "callback-traceparent");
  EXPECT_EQ(findValue("plain-header"), "plain-value");
}

class EnvoyGoogleLessMockedAsyncClientImplTest : public EnvoyGoogleAsyncClientImplTest {
public:
  void initialize() override {
    grpc_client_ = std::make_unique<GoogleAsyncClientImpl>(*dispatcher_, *tls_, real_stub_factory_,
                                                           scope_, config_, context_, stat_names_);
  }

  GoogleGenericStubFactory real_stub_factory_;
};

TEST_F(EnvoyGoogleLessMockedAsyncClientImplTest, TestOverflow) {
  // Set an (unreasonably) low byte limit.
  auto* google_grpc = config_.mutable_google_grpc();
  google_grpc->mutable_per_stream_buffer_limit_bytes()->set_value(1);
  initialize();

  NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
  AsyncStream<helloworld::HelloRequest> grpc_stream =
      grpc_client_->start(*method_descriptor_, grpc_callbacks, Http::AsyncClient::RequestOptions());
  EXPECT_FALSE(grpc_stream == nullptr);
  EXPECT_FALSE(grpc_stream->isAboveWriteBufferHighWatermark());

  // With no data in the message, it won't back up.
  helloworld::HelloRequest request_msg;
  grpc_stream->sendMessage(request_msg, false);
  EXPECT_FALSE(grpc_stream->isAboveWriteBufferHighWatermark());

  // With actual data we pass the very small byte limit.
  request_msg.set_name("bob");
  grpc_stream->sendMessage(request_msg, false);
  EXPECT_TRUE(grpc_stream->isAboveWriteBufferHighWatermark());
}

TEST_F(EnvoyGoogleLessMockedAsyncClientImplTest, AsyncRequestDetach) {
  // Set an (unreasonably) low byte limit.
  auto* google_grpc = config_.mutable_google_grpc();
  google_grpc->mutable_per_stream_buffer_limit_bytes()->set_value(1);
  initialize();

  NiceMock<MockAsyncRequestCallbacks<helloworld::HelloReply>> grpc_callbacks;

  Http::AsyncClient::RequestOptions request_options;
  auto parent_span = std::make_shared<Tracing::NullSpan>();
  StreamInfo::StreamInfoImpl stream_info{test_time_.timeSystem(), nullptr,
                                         StreamInfo::FilterState::LifeSpan::FilterChain};
  request_options.setParentSpan(*parent_span);
  request_options.setParentContext(Http::AsyncClient::ParentContext{&stream_info});

  helloworld::HelloRequest request_msg;
  auto grpc_request = grpc_client_->send(*method_descriptor_, request_msg, grpc_callbacks,
                                         *parent_span, request_options);
  EXPECT_FALSE(grpc_request == nullptr);

  // Detach the request. No big sense for google async client but just test the code path.
  grpc_request->detach();

  grpc_request->cancel();
}

TEST_F(EnvoyGoogleLessMockedAsyncClientImplTest, ClientDestroyedWhileWaitingForGracefulClose) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.ext_proc_graceful_grpc_close", "true"}});
  RawAsyncClientPtr grpc_client_impl = std::make_unique<GoogleAsyncClientImpl>(
      *dispatcher_, *tls_, real_stub_factory_, scope_, config_, context_, stat_names_);
  auto grpc_client_ptr =
      std::make_unique<AsyncClient<helloworld::HelloRequest, helloworld::HelloReply>>(
          std::move(grpc_client_impl));

  {
    NiceMock<MockAsyncStreamCallbacks<helloworld::HelloReply>> grpc_callbacks;
    AsyncStream<helloworld::HelloRequest> grpc_stream = grpc_client_ptr->start(
        *method_descriptor_, grpc_callbacks, Http::AsyncClient::RequestOptions());

    grpc_stream.waitForRemoteCloseAndDelete();
    // At this point both the stream and callback are deleted.
  }

  // Simulate the AsyncGrpcClient deletion. This can happen if it is getting evicted from a
  // its cache in the cluster manager.
  // There is no way to verify that the queue was cancelled, the test can only check that nothing is
  // crashing.
  grpc_client_ptr.reset();
}

} // namespace
} // namespace Grpc
} // namespace Envoy
