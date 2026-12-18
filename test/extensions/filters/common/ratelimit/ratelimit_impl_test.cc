#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include "envoy/service/ratelimit/v3/rls.pb.h"
#include "envoy/stats/scope.h"

#include "source/common/http/header_map_impl.h"
#include "source/common/http/headers.h"
#include "source/common/tracing/http_tracer_impl.h"
#include "source/extensions/filters/common/ratelimit/ratelimit_impl.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/grpc/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/mocks/tracing/mocks.h"
#include "test/mocks/upstream/cluster_info.h"
#include "test/test_common/printers.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::Eq;
using testing::Ref;
using testing::Return;

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace RateLimit {
namespace {

class MockRequestCallbacks : public RequestCallbacks {
public:
  void complete(LimitStatus status, DescriptorStatusListPtr&& descriptor_statuses,
                Http::ResponseHeaderMapPtr&& response_headers_to_add,
                Http::RequestHeaderMapPtr&& request_headers_to_add,
                const std::string& response_body, DynamicMetadataPtr&& dynamic_metadata) override {
    complete_(status, descriptor_statuses.get(), response_headers_to_add.get(),
              request_headers_to_add.get(), response_body, dynamic_metadata.get());
  }

  MOCK_METHOD(void, complete_,
              (LimitStatus status, const DescriptorStatusList* descriptor_statuses,
               const Http::ResponseHeaderMap* response_headers_to_add,
               const Http::RequestHeaderMap* request_headers_to_add,
               const std::string& response_body, const Protobuf::Struct* dynamic_metadata));
};

class RateLimitGrpcClientTest : public testing::Test {
public:
  RateLimitGrpcClientTest()
      : async_client_(new Grpc::MockAsyncClient()),
        client_(Grpc::RawAsyncClientPtr{async_client_},
                std::optional<std::chrono::milliseconds>()) {}

  Grpc::MockAsyncClient* async_client_;
  Grpc::MockAsyncRequest async_request_;
  GrpcClientImpl client_;
  MockRequestCallbacks request_callbacks_;
  testing::NiceMock<Tracing::MockSpan> span_;
  StreamInfo::MockStreamInfo stream_info_;
};

TEST_F(RateLimitGrpcClientTest, DefaultUnitMultiplierIsOmitted) {
  envoy::service::ratelimit::v3::RateLimitRequest request;
  GrpcClientImpl::createRequest(
      request, "foo", {{{{"foo", "bar"}}, {{42, envoy::type::v3::RateLimitUnit::MINUTE}}}}, 0);

  ASSERT_EQ(1, request.descriptors_size());
  ASSERT_TRUE(request.descriptors(0).has_limit());
  EXPECT_FALSE(request.descriptors(0).limit().has_unit_multiplier());
}

TEST_F(RateLimitGrpcClientTest, Basic) {
  Grpc::ResponsePtr<envoy::service::ratelimit::v3::RateLimitResponse> response;

  {
    envoy::service::ratelimit::v3::RateLimitRequest request;
    Http::TestRequestHeaderMapImpl headers;
    GrpcClientImpl::createRequest(request, "foo", {{{{"foo", "bar"}}}}, 0);
    EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(request), Ref(client_), _, _))
        .WillOnce([this](absl::string_view service_full_name, absl::string_view method_name,
                         Buffer::InstancePtr&&, Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                         const Http::AsyncClient::RequestOptions&) -> Grpc::AsyncRequest* {
          std::string service_name = "envoy.service.ratelimit.v3.RateLimitService";
          EXPECT_EQ(service_name, service_full_name);
          EXPECT_EQ("ShouldRateLimit", method_name);
          return &async_request_;
        });

    client_.limit(request_callbacks_, "foo", {{{{"foo", "bar"}}}}, Tracing::NullSpan::instance(),
                  stream_info_);

    client_.onCreateInitialMetadata(headers);
    EXPECT_EQ(nullptr, headers.RequestId());

    response = Grpc::ResponsePtr<envoy::service::ratelimit::v3::RateLimitResponse>();
    response->set_overall_code(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT);
    EXPECT_CALL(span_, setTag(Eq("ratelimit_status"), Eq("over_limit")));
    EXPECT_CALL(request_callbacks_, complete_(LimitStatus::OverLimit, _, _, _, _, _));
    client_.onSuccess(std::move(response), span_);
  }

  {
    envoy::service::ratelimit::v3::RateLimitRequest request;
    Http::TestRequestHeaderMapImpl headers;
    GrpcClientImpl::createRequest(request, "foo", {{{{"foo", "bar"}, {"bar", "baz"}}}}, 0);
    EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(request), _, _, _))
        .WillOnce(Return(&async_request_));

    client_.limit(request_callbacks_, "foo", {{{{"foo", "bar"}, {"bar", "baz"}}}},
                  Tracing::NullSpan::instance(), stream_info_);

    client_.onCreateInitialMetadata(headers);

    response = Grpc::ResponsePtr<envoy::service::ratelimit::v3::RateLimitResponse>();
    response->set_overall_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
    EXPECT_CALL(span_, setTag(Eq("ratelimit_status"), Eq("ok")));
    EXPECT_CALL(request_callbacks_, complete_(LimitStatus::OK, _, _, _, _, _));
    client_.onSuccess(std::move(response), span_);
  }

  {
    envoy::service::ratelimit::v3::RateLimitRequest request;
    GrpcClientImpl::createRequest(
        request, "foo",
        {{{{"foo", "bar"}, {"bar", "baz"}}}, {{{"foo2", "bar2"}, {"bar2", "baz2"}}}}, 0);
    EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(request), _, _, _))
        .WillOnce(Return(&async_request_));

    client_.limit(request_callbacks_, "foo",
                  {{{{"foo", "bar"}, {"bar", "baz"}}}, {{{"foo2", "bar2"}, {"bar2", "baz2"}}}},
                  Tracing::NullSpan::instance(), stream_info_);

    response = Grpc::ResponsePtr<envoy::service::ratelimit::v3::RateLimitResponse>();
    EXPECT_CALL(request_callbacks_, complete_(LimitStatus::Error, _, _, _, _, _));
    client_.onFailure(Grpc::Status::Unknown, "", span_);
  }

  {
    envoy::service::ratelimit::v3::RateLimitRequest request;
    Http::TestRequestHeaderMapImpl headers;
    GrpcClientImpl::createRequest(
        request, "foo",
        {{{{"foo", "bar"}, {"bar", "baz"}}, {{42, envoy::type::v3::RateLimitUnit::MINUTE, 30}}}},
        0);
    ASSERT_TRUE(request.descriptors(0).limit().has_unit_multiplier());
    EXPECT_EQ(30, request.descriptors(0).limit().unit_multiplier().value());
    EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(request), _, _, _))
        .WillOnce(Return(&async_request_));

    client_.limit(
        request_callbacks_, "foo",
        {{{{"foo", "bar"}, {"bar", "baz"}}, {{42, envoy::type::v3::RateLimitUnit::MINUTE, 30}}}},
        Tracing::NullSpan::instance(), stream_info_);

    client_.onCreateInitialMetadata(headers);

    response = Grpc::ResponsePtr<envoy::service::ratelimit::v3::RateLimitResponse>();
    response->set_overall_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
    EXPECT_CALL(span_, setTag(Eq("ratelimit_status"), Eq("ok")));
    EXPECT_CALL(request_callbacks_, complete_(LimitStatus::OK, _, _, _, _, _));
    client_.onSuccess(std::move(response), span_);
  }
}

TEST_F(RateLimitGrpcClientTest, Cancel) {
  Grpc::ResponsePtr<envoy::service::ratelimit::v3::RateLimitResponse> response;

  EXPECT_CALL(*async_client_, sendRaw(_, _, _, _, _, _)).WillOnce(Return(&async_request_));

  client_.limit(request_callbacks_, "foo", {{{{"foo", "bar"}}}}, Tracing::NullSpan::instance(),
                stream_info_);

  EXPECT_CALL(async_request_, cancel());
  client_.cancel();
}

// Makes request with hits_addend > 0.
TEST_F(RateLimitGrpcClientTest, RequestWithHitsAddend) {
  Grpc::ResponsePtr<envoy::service::ratelimit::v3::RateLimitResponse> response;
  envoy::service::ratelimit::v3::RateLimitRequest request;
  Http::TestRequestHeaderMapImpl headers;
  uint32_t hits_addend = 5;
  GrpcClientImpl::createRequest(request, "foo", {{{{"foo", "bar"}}}}, hits_addend);
  EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(request), Ref(client_), _, _))
      .WillOnce([this](absl::string_view service_full_name, absl::string_view method_name,
                       Buffer::InstancePtr&&, Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                       const Http::AsyncClient::RequestOptions&) -> Grpc::AsyncRequest* {
        std::string service_name = "envoy.service.ratelimit.v3.RateLimitService";
        EXPECT_EQ(service_name, service_full_name);
        EXPECT_EQ("ShouldRateLimit", method_name);
        return &async_request_;
      });

  client_.limit(request_callbacks_, "foo", {{{{"foo", "bar"}}}}, Tracing::NullSpan::instance(),
                stream_info_, hits_addend);

  client_.onCreateInitialMetadata(headers);
  EXPECT_EQ(nullptr, headers.RequestId());

  response = Grpc::ResponsePtr<envoy::service::ratelimit::v3::RateLimitResponse>();
  response->set_overall_code(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT);
  EXPECT_CALL(span_, setTag(Eq("ratelimit_status"), Eq("over_limit")));
  EXPECT_CALL(request_callbacks_, complete_(LimitStatus::OverLimit, _, _, _, _, _));
  client_.onSuccess(std::move(response), span_);
}

// Makes request with per descriptor hits_addend.
TEST_F(RateLimitGrpcClientTest, RequestWithPerDescriptorHitsAddend) {
  Grpc::ResponsePtr<envoy::service::ratelimit::v3::RateLimitResponse> response;
  envoy::service::ratelimit::v3::RateLimitRequest request;
  Http::TestRequestHeaderMapImpl headers;
  GrpcClientImpl::createRequest(request, "foo", {{{{"foo", "bar"}}, {}, 1234}}, 0);
  EXPECT_EQ(request.descriptors().begin()->hits_addend().value(), 1234);

  EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(request), Ref(client_), _, _))
      .WillOnce([this](absl::string_view service_full_name, absl::string_view method_name,
                       Buffer::InstancePtr&&, Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                       const Http::AsyncClient::RequestOptions&) -> Grpc::AsyncRequest* {
        std::string service_name = "envoy.service.ratelimit.v3.RateLimitService";
        EXPECT_EQ(service_name, service_full_name);
        EXPECT_EQ("ShouldRateLimit", method_name);
        return &async_request_;
      });

  client_.limit(request_callbacks_, "foo", {{{{"foo", "bar"}}, {}, 1234}},
                Tracing::NullSpan::instance(), stream_info_, 0);

  client_.onCreateInitialMetadata(headers);
  EXPECT_EQ(nullptr, headers.RequestId());

  response = Grpc::ResponsePtr<envoy::service::ratelimit::v3::RateLimitResponse>();
  response->set_overall_code(envoy::service::ratelimit::v3::RateLimitResponse::OVER_LIMIT);
  EXPECT_CALL(span_, setTag(Eq("ratelimit_status"), Eq("over_limit")));
  EXPECT_CALL(request_callbacks_, complete_(LimitStatus::OverLimit, _, _, _, _, _));
  client_.onSuccess(std::move(response), span_);
}

// Makes request with per descriptor is_negative_hits set.
TEST_F(RateLimitGrpcClientTest, RequestWithPerDescriptorIsNegativeHits) {
  Grpc::ResponsePtr<envoy::service::ratelimit::v3::RateLimitResponse> response;
  envoy::service::ratelimit::v3::RateLimitRequest request;
  Http::TestRequestHeaderMapImpl headers;
  Envoy::RateLimit::Descriptor desc;
  desc.entries_ = {{"foo", "bar"}};
  desc.hits_addend_ = 5678;
  desc.is_negative_hits_ = true;
  std::vector<Envoy::RateLimit::Descriptor> descriptors = {desc};
  GrpcClientImpl::createRequest(request, "foo", descriptors, 0);
  EXPECT_EQ(request.descriptors().begin()->hits_addend().value(), 5678);
  EXPECT_TRUE(request.descriptors().begin()->is_negative_hits());

  EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(request), Ref(client_), _, _))
      .WillOnce([this](absl::string_view service_full_name, absl::string_view method_name,
                       Buffer::InstancePtr&&, Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                       const Http::AsyncClient::RequestOptions&) -> Grpc::AsyncRequest* {
        std::string service_name = "envoy.service.ratelimit.v3.RateLimitService";
        EXPECT_EQ(service_name, service_full_name);
        EXPECT_EQ("ShouldRateLimit", method_name);
        return &async_request_;
      });

  client_.limit(request_callbacks_, "foo", descriptors, Tracing::NullSpan::instance(), stream_info_,
                0);

  client_.onCreateInitialMetadata(headers);
  EXPECT_EQ(nullptr, headers.RequestId());

  response = Grpc::ResponsePtr<envoy::service::ratelimit::v3::RateLimitResponse>();
  response->set_overall_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
  EXPECT_CALL(span_, setTag(Eq("ratelimit_status"), Eq("ok")));
  EXPECT_CALL(request_callbacks_, complete_(LimitStatus::OK, _, _, _, _, _));
  client_.onSuccess(std::move(response), span_);
}

TEST_F(RateLimitGrpcClientTest, SendRequestAndDetach) {
  Grpc::ResponsePtr<envoy::service::ratelimit::v3::RateLimitResponse> response;

  {
    envoy::service::ratelimit::v3::RateLimitRequest request;
    Http::TestRequestHeaderMapImpl headers;
    GrpcClientImpl::createRequest(request, "foo", {{{{"foo", "bar"}}}}, 0);
    EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(request), Ref(client_), _, _))
        .WillOnce([this](absl::string_view service_full_name, absl::string_view method_name,
                         Buffer::InstancePtr&&, Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                         const Http::AsyncClient::RequestOptions&) -> Grpc::AsyncRequest* {
          std::string service_name = "envoy.service.ratelimit.v3.RateLimitService";
          EXPECT_EQ(service_name, service_full_name);
          EXPECT_EQ("ShouldRateLimit", method_name);
          return &async_request_;
        });

    EXPECT_CALL(async_request_, detach());
    client_.limit(request_callbacks_, "foo", {{{{"foo", "bar"}}}}, Tracing::NullSpan::instance(),
                  stream_info_, 0);
    client_.detach();

    response = Grpc::ResponsePtr<envoy::service::ratelimit::v3::RateLimitResponse>();
    response->set_overall_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
    EXPECT_CALL(request_callbacks_, complete_(LimitStatus::OK, _, _, _, _, _));
    client_.onSuccess(std::move(response), span_);
  }

  // Send request and then fail before detach, and than call the detach should be no-op.
  {
    envoy::service::ratelimit::v3::RateLimitRequest request;
    GrpcClientImpl::createRequest(request, "foo", {{{{"foo", "bar"}}}}, 0);
    EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(request), Ref(client_), _, _))
        .WillOnce([this](absl::string_view service_full_name, absl::string_view method_name,
                         Buffer::InstancePtr&&, Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                         const Http::AsyncClient::RequestOptions&) -> Grpc::AsyncRequest* {
          std::string service_name = "envoy.service.ratelimit.v3.RateLimitService";
          EXPECT_EQ(service_name, service_full_name);
          EXPECT_EQ("ShouldRateLimit", method_name);
          return &async_request_;
        });

    client_.limit(request_callbacks_, "foo", {{{{"foo", "bar"}}}}, Tracing::NullSpan::instance(),
                  stream_info_, 0);

    EXPECT_CALL(request_callbacks_, complete_(LimitStatus::Error, _, _, _, _, _));
    client_.onFailure(Grpc::Status::Unknown, "", span_);

    // Detach should be no-op since the request has already failed.
    client_.detach();
  }
}

TEST_F(RateLimitGrpcClientTest, QuotaModeRequestAndResponseEchoValidation) {
  using QuotaMode = envoy::service::ratelimit::v3::QuotaMode;

  // 1) CHECK, CONSUME, and CHECK_AND_CONSUME are serialized into RateLimitRequest.quota_mode and
  // succeed when the server echoes the exact requested mode. CONSUME explicitly disables retries
  // in RequestOptions so it never inherits GrpcService.retry_policy, while other modes leave
  // retry_policy unset.
  for (QuotaMode mode : {QuotaMode::CHECK, QuotaMode::CONSUME, QuotaMode::CHECK_AND_CONSUME}) {
    envoy::service::ratelimit::v3::RateLimitRequest request;
    GrpcClientImpl::createRequest(request, "foo", {{{{"foo", "bar"}}}}, 0, mode);
    EXPECT_EQ(request.quota_mode(), mode);

    EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(request), Ref(client_), _, _))
        .WillOnce([this,
                   mode](absl::string_view service_full_name, absl::string_view method_name,
                         Buffer::InstancePtr&&, Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                         const Http::AsyncClient::RequestOptions& options) -> Grpc::AsyncRequest* {
          EXPECT_EQ("envoy.service.ratelimit.v3.RateLimitService", service_full_name);
          EXPECT_EQ("ShouldRateLimit", method_name);
          if (mode == QuotaMode::CONSUME) {
            EXPECT_FALSE(options.retry_policy.has_value());
            EXPECT_NE(nullptr, options.parsed_retry_policy);
            if (options.parsed_retry_policy != nullptr) {
              EXPECT_EQ(0U, options.parsed_retry_policy->retryOn());
              EXPECT_EQ(0U, options.parsed_retry_policy->numRetries());
              Http::TestRequestHeaderMapImpl retry_headers{{"x-envoy-retry-on", "reset"}};
              testing::NiceMock<Upstream::MockClusterInfo> cluster_info;
              testing::NiceMock<Server::Configuration::MockServerFactoryContext> factory_context;
              testing::NiceMock<Event::MockDispatcher> dispatcher;
              EXPECT_EQ(nullptr, options.parsed_retry_policy->createRetryState(
                                     retry_headers, cluster_info, factory_context, dispatcher,
                                     Upstream::ResourcePriority::Default, std::nullopt));
            }
          } else {
            EXPECT_FALSE(options.retry_policy.has_value());
            EXPECT_EQ(nullptr, options.parsed_retry_policy);
          }
          return &async_request_;
        });

    client_.limit(request_callbacks_, "foo", {{{{"foo", "bar"}}}}, Tracing::NullSpan::instance(),
                  stream_info_, 0, mode);

    auto response = std::make_unique<envoy::service::ratelimit::v3::RateLimitResponse>();
    response->set_overall_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
    response->set_quota_mode(mode);
    EXPECT_CALL(span_, setTag("ratelimit_status", "ok"));
    EXPECT_CALL(request_callbacks_, complete_(LimitStatus::OK, _, _, _, _, _));
    client_.onSuccess(std::move(response), span_);
  }

  // 2) Mismatched quota_mode in response (e.g. older server returning DEFAULT for CHECK or
  // CHECK_AND_CONSUME) is treated as LimitStatus::Error.
  for (QuotaMode mode : {QuotaMode::CHECK, QuotaMode::CHECK_AND_CONSUME}) {
    envoy::service::ratelimit::v3::RateLimitRequest request;
    GrpcClientImpl::createRequest(request, "foo", {{{{"foo", "bar"}}}}, 0, mode);
    EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(request), Ref(client_), _, _))
        .WillOnce([this](absl::string_view, absl::string_view, Buffer::InstancePtr&&,
                         Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                         const Http::AsyncClient::RequestOptions& options) -> Grpc::AsyncRequest* {
          EXPECT_FALSE(options.retry_policy.has_value());
          EXPECT_EQ(nullptr, options.parsed_retry_policy);
          return &async_request_;
        });

    client_.limit(request_callbacks_, "foo", {{{{"foo", "bar"}}}}, Tracing::NullSpan::instance(),
                  stream_info_, 0, mode);

    auto response = std::make_unique<envoy::service::ratelimit::v3::RateLimitResponse>();
    response->set_overall_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
    // Leave response quota_mode unset (DEFAULT != requested mode).
    EXPECT_CALL(request_callbacks_,
                complete_(LimitStatus::Error, nullptr, nullptr, nullptr, "", nullptr));
    client_.onSuccess(std::move(response), span_);
  }

  // 3) Unexpected CHECK_AND_CONSUME for a DEFAULT request is treated as Error when the runtime
  // guard is enabled (default), and accepted when the guard is disabled.
  {
    envoy::service::ratelimit::v3::RateLimitRequest request;
    GrpcClientImpl::createRequest(request, "foo", {{{{"foo", "bar"}}}}, 0);
    EXPECT_EQ(request.quota_mode(), QuotaMode::DEFAULT);
    EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(request), Ref(client_), _, _))
        .WillOnce([this](absl::string_view, absl::string_view, Buffer::InstancePtr&&,
                         Grpc::RawAsyncRequestCallbacks&, Tracing::Span&,
                         const Http::AsyncClient::RequestOptions& options) -> Grpc::AsyncRequest* {
          EXPECT_FALSE(options.retry_policy.has_value());
          EXPECT_EQ(nullptr, options.parsed_retry_policy);
          return &async_request_;
        });

    client_.limit(request_callbacks_, "foo", {{{{"foo", "bar"}}}}, Tracing::NullSpan::instance(),
                  stream_info_, 0);

    auto response = std::make_unique<envoy::service::ratelimit::v3::RateLimitResponse>();
    response->set_overall_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
    response->set_quota_mode(QuotaMode::CHECK_AND_CONSUME);
    EXPECT_CALL(request_callbacks_,
                complete_(LimitStatus::Error, nullptr, nullptr, nullptr, "", nullptr));
    client_.onSuccess(std::move(response), span_);
  }
  {
    TestScopedRuntime scoped_runtime;
    scoped_runtime.mergeValues(
        {{"envoy.reloadable_features.ratelimit_validate_default_quota_mode_echo", "false"}});

    // DEFAULT request accepts CHECK_AND_CONSUME echo when the DEFAULT guard is disabled.
    envoy::service::ratelimit::v3::RateLimitRequest default_req;
    GrpcClientImpl::createRequest(default_req, "foo", {{{{"foo", "bar"}}}}, 0);
    EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(default_req), Ref(client_), _, _))
        .WillOnce(Return(&async_request_));
    client_.limit(request_callbacks_, "foo", {{{{"foo", "bar"}}}}, Tracing::NullSpan::instance(),
                  stream_info_, 0);
    auto default_resp = std::make_unique<envoy::service::ratelimit::v3::RateLimitResponse>();
    default_resp->set_overall_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
    default_resp->set_quota_mode(QuotaMode::CHECK_AND_CONSUME);
    EXPECT_CALL(span_, setTag("ratelimit_status", "ok"));
    EXPECT_CALL(request_callbacks_, complete_(LimitStatus::OK, _, _, _, _, _));
    client_.onSuccess(std::move(default_resp), span_);

    // Explicit non-DEFAULT mode (CHECK) still enforces echo validation even when the DEFAULT guard
    // is disabled.
    envoy::service::ratelimit::v3::RateLimitRequest check_req;
    GrpcClientImpl::createRequest(check_req, "foo", {{{{"foo", "bar"}}}}, 0, QuotaMode::CHECK);
    EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(check_req), Ref(client_), _, _))
        .WillOnce(Return(&async_request_));
    client_.limit(request_callbacks_, "foo", {{{{"foo", "bar"}}}}, Tracing::NullSpan::instance(),
                  stream_info_, 0, QuotaMode::CHECK);
    auto check_resp = std::make_unique<envoy::service::ratelimit::v3::RateLimitResponse>();
    check_resp->set_overall_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
    EXPECT_CALL(request_callbacks_,
                complete_(LimitStatus::Error, nullptr, nullptr, nullptr, "", nullptr));
    client_.onSuccess(std::move(check_resp), span_);
  }

  // 4) cancel() aborts an in-flight non-DEFAULT request cleanly so the client can be reused.
  {
    envoy::service::ratelimit::v3::RateLimitRequest check_req;
    GrpcClientImpl::createRequest(check_req, "foo", {{{{"foo", "bar"}}}}, 0, QuotaMode::CHECK);
    EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(check_req), Ref(client_), _, _))
        .WillOnce(Return(&async_request_));
    EXPECT_CALL(async_request_, cancel());
    client_.limit(request_callbacks_, "foo", {{{{"foo", "bar"}}}}, Tracing::NullSpan::instance(),
                  stream_info_, 0, QuotaMode::CHECK);
    client_.cancel();

    envoy::service::ratelimit::v3::RateLimitRequest default_req;
    GrpcClientImpl::createRequest(default_req, "foo", {{{{"foo", "bar"}}}}, 0);
    EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(default_req), Ref(client_), _, _))
        .WillOnce(Return(&async_request_));
    client_.limit(request_callbacks_, "foo", {{{{"foo", "bar"}}}}, Tracing::NullSpan::instance(),
                  stream_info_, 0);
    auto response = std::make_unique<envoy::service::ratelimit::v3::RateLimitResponse>();
    response->set_overall_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
    EXPECT_CALL(span_, setTag("ratelimit_status", "ok"));
    EXPECT_CALL(request_callbacks_, complete_(LimitStatus::OK, _, _, _, _, _));
    client_.onSuccess(std::move(response), span_);
  }

  // 5) Synchronous send failure with non-DEFAULT mode invokes Error and resets client state.
  {
    envoy::service::ratelimit::v3::RateLimitRequest check_req;
    GrpcClientImpl::createRequest(check_req, "foo", {{{{"foo", "bar"}}}}, 0, QuotaMode::CHECK);
    EXPECT_CALL(request_callbacks_,
                complete_(LimitStatus::Error, nullptr, nullptr, nullptr, "", nullptr));
    EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(check_req), Ref(client_), _, _))
        .WillOnce([this](absl::string_view, absl::string_view, Buffer::InstancePtr&&,
                         Grpc::RawAsyncRequestCallbacks& cb, Tracing::Span&,
                         const Http::AsyncClient::RequestOptions&) -> Grpc::AsyncRequest* {
          cb.onFailure(Grpc::Status::Unavailable, "sync fail", span_);
          return nullptr;
        });
    client_.limit(request_callbacks_, "foo", {{{{"foo", "bar"}}}}, Tracing::NullSpan::instance(),
                  stream_info_, 0, QuotaMode::CHECK);
  }

  // 6) detach() on a CONSUME call followed by a mismatched echo completes with LimitStatus::Error.
  {
    envoy::service::ratelimit::v3::RateLimitRequest consume_req;
    GrpcClientImpl::createRequest(consume_req, "foo", {{{{"foo", "bar"}}}}, 0, QuotaMode::CONSUME);
    EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(consume_req), Ref(client_), _, _))
        .WillOnce(Return(&async_request_));
    EXPECT_CALL(async_request_, detach());
    client_.limit(request_callbacks_, "foo", {{{{"foo", "bar"}}}}, Tracing::NullSpan::instance(),
                  stream_info_, 0, QuotaMode::CONSUME);
    client_.detach();

    auto response = std::make_unique<envoy::service::ratelimit::v3::RateLimitResponse>();
    response->set_overall_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
    // Unset quota_mode (DEFAULT != CONSUME).
    EXPECT_CALL(request_callbacks_,
                complete_(LimitStatus::Error, nullptr, nullptr, nullptr, "", nullptr));
    client_.onSuccess(std::move(response), span_);
  }

  // 7) Unknown proto3 enum value in response quota_mode is treated as LimitStatus::Error and logs
  // its integer value rather than an empty string.
  {
    envoy::service::ratelimit::v3::RateLimitRequest check_req;
    GrpcClientImpl::createRequest(check_req, "foo", {{{{"foo", "bar"}}}}, 0, QuotaMode::CHECK);
    EXPECT_CALL(*async_client_, sendRaw(_, _, Grpc::ProtoBufferEq(check_req), Ref(client_), _, _))
        .WillOnce(Return(&async_request_));
    client_.limit(request_callbacks_, "foo", {{{{"foo", "bar"}}}}, Tracing::NullSpan::instance(),
                  stream_info_, 0, QuotaMode::CHECK);

    auto response = std::make_unique<envoy::service::ratelimit::v3::RateLimitResponse>();
    response->set_overall_code(envoy::service::ratelimit::v3::RateLimitResponse::OK);
    response->set_quota_mode(static_cast<QuotaMode>(99));
    EXPECT_CALL(request_callbacks_,
                complete_(LimitStatus::Error, nullptr, nullptr, nullptr, "", nullptr));
    client_.onSuccess(std::move(response), span_);
  }
}

} // namespace
} // namespace RateLimit
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
