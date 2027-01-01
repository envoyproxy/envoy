#include <string>

#include "envoy/extensions/filters/network/http_connection_manager/v3/http_connection_manager.pb.h"
#include "envoy/http/request_id_extension.h"
#include "envoy/type/v3/percent.pb.h"

#include "source/common/common/random_generator.h"
#include "source/common/http/conn_manager_utility.h"
#include "source/common/http/header_utility.h"
#include "source/common/http/headers.h"
#include "source/common/http/matching/data_impl.h"
#include "source/common/json/json_loader.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/utility.h"
#include "source/common/runtime/runtime_impl.h"
#include "source/extensions/filters/network/http_connection_manager/forward_client_cert_details.h"
#include "source/extensions/http/original_ip_detection/xff/xff.h"
#include "source/extensions/request_id/uuid/config.h"

#include "test/common/http/custom_header_extension.h"
#include "test/common/http/xff_extension.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/local_info/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/mocks/ssl/mocks.h"
#include "test/mocks/stream_info/mocks.h"
#include "test/test_common/printers.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using ::Envoy::StatusHelpers::IsOkAndHolds;
using testing::_;
using testing::An;
using testing::Const;
using testing::Matcher;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace Http {

class MockRequestIDExtension : public RequestIDExtension {
public:
  explicit MockRequestIDExtension(Random::RandomGenerator& random)
      : real_(Extensions::RequestId::UUIDRequestIDExtension::defaultInstance(random)) {
    ON_CALL(*this, set(_, _, _))
        .WillByDefault([this](Http::RequestHeaderMap& request_headers, bool keep_external_id,
                              bool edge_request) {
          return real_->set(request_headers, keep_external_id, edge_request);
        });
    ON_CALL(*this, setInResponse(_, _))
        .WillByDefault([this](Http::ResponseHeaderMap& response_headers,
                              const Http::RequestHeaderMap& request_headers) {
          return real_->setInResponse(response_headers, request_headers);
        });
    ON_CALL(*this, get(_)).WillByDefault([this](const Http::RequestHeaderMap& request_headers) {
      return real_->get(request_headers);
    });
    ON_CALL(*this, getInteger(_))
        .WillByDefault([this](const Http::RequestHeaderMap& request_headers) {
          return real_->getInteger(request_headers);
        });
    ON_CALL(*this, getTraceReason(_))
        .WillByDefault([this](const Http::RequestHeaderMap& request_headers) {
          return real_->getTraceReason(request_headers);
        });
    ON_CALL(*this, setTraceReason(_, _))
        .WillByDefault(
            [this](Http::RequestHeaderMap& request_headers, Tracing::Reason trace_status) {
              real_->setTraceReason(request_headers, trace_status);
            });
    ON_CALL(*this, useRequestIdForTraceSampling()).WillByDefault(Return(true));
  }

  MOCK_METHOD(void, set, (Http::RequestHeaderMap&, bool, bool));
  MOCK_METHOD(void, setInResponse, (Http::ResponseHeaderMap&, const Http::RequestHeaderMap&));
  MOCK_METHOD(std::optional<absl::string_view>, get, (const Http::RequestHeaderMap&), (const));
  MOCK_METHOD(std::optional<uint64_t>, getInteger, (const Http::RequestHeaderMap&), (const));
  MOCK_METHOD(Tracing::Reason, getTraceReason, (const Http::RequestHeaderMap&));
  MOCK_METHOD(void, setTraceReason, (Http::RequestHeaderMap&, Tracing::Reason));
  MOCK_METHOD(bool, useRequestIdForTraceSampling, (), (const));

private:
  RequestIDExtensionSharedPtr real_;
};

class MockInternalAddressConfig : public Http::InternalAddressConfig {
public:
  MOCK_METHOD(bool, isInternalAddress, (const Network::Address::Instance&), (const));
};

const Http::LowerCaseString& traceStatusHeader() {
  static Http::LowerCaseString header("x-trace-status");
  return header;
}

class ConnectionManagerUtilityTest : public testing::Test {
public:
  ConnectionManagerUtilityTest()
      : request_id_extension_(std::make_shared<NiceMock<MockRequestIDExtension>>(random_)),
        request_id_extension_to_return_(request_id_extension_),
        local_reply_(LocalReply::Factory::createDefault()) {
    ON_CALL(config_, userAgent()).WillByDefault(ReturnRef(user_agent_));

    envoy::type::v3::FractionalPercent percent1;
    percent1.set_numerator(100);
    envoy::type::v3::FractionalPercent percent2;
    percent2.set_numerator(10000);
    percent2.set_denominator(envoy::type::v3::FractionalPercent::TEN_THOUSAND);
    tracing_config_ = {Tracing::OperationName::Ingress,
                       {},
                       percent1,
                       percent2,
                       percent1,
                       nullptr,
                       nullptr,
                       256,
                       false};
    ON_CALL(config_, tracingConfig()).WillByDefault(Return(&tracing_config_));
    ON_CALL(config_, localReply()).WillByDefault(ReturnRef(*local_reply_));

    ON_CALL(config_, via()).WillByDefault(ReturnRef(via_));
    ON_CALL(config_, requestIDExtension())
        .WillByDefault(ReturnRef(request_id_extension_to_return_));
    ON_CALL(config_, pathWithEscapedSlashesAction())
        .WillByDefault(Return(envoy::extensions::filters::network::http_connection_manager::v3::
                                  HttpConnectionManager::KEEP_UNCHANGED));

    detection_extensions_.push_back(getXFFExtension(0, true));
    ON_CALL(config_, originalIpDetectionExtensions())
        .WillByDefault(ReturnRef(detection_extensions_));
    ON_CALL(Const(config_), forwardClientCertMatcher())
        .WillByDefault(ReturnRef(forward_client_cert_matcher_));
    ON_CALL(Const(config_), forwardClientCert())
        .WillByDefault(Return(Http::ForwardClientCertType::Sanitize));
    ON_CALL(Const(config_), setCurrentClientCertDetails())
        .WillByDefault(ReturnRef(set_current_client_cert_details_));
    ON_CALL(Const(config_), clientCertFormat()).WillByDefault(Return(Http::ClientCertFormat::Text));
  }

  struct MutateRequestRet {
    MutateRequestRet() = default;
    MutateRequestRet(const std::string& downstream_address, bool internal,
                     Tracing::Reason trace_reason)
        : downstream_address_(downstream_address), internal_(internal),
          trace_reason_(trace_reason) {}
    bool operator==(const MutateRequestRet& rhs) const {
      return downstream_address_ == rhs.downstream_address_ && internal_ == rhs.internal_ &&
             trace_reason_ == rhs.trace_reason_;
    }

    std::string downstream_address_;
    bool internal_;
    Tracing::Reason trace_reason_;
    std::optional<OriginalIPRejectRequestOptions> reject_request_{std::nullopt};
  };

  // This is a convenience method used to call mutateRequestHeaders(). It is done in this
  // convoluted way to force tests to check both the final downstream address as well as whether
  // the request is internal/external, given the importance of these two pieces of data.
  MutateRequestRet callMutateRequestHeaders(RequestHeaderMap& headers, Protocol) {
    MutateRequestRet ret;
    NiceMock<StreamInfo::MockStreamInfo> mock_stream_info;
    const auto result = ConnectionManagerUtility::mutateRequestHeaders(
        headers, connection_, config_, route_config_, local_info_, mock_stream_info);
    ret.downstream_address_ = result.final_remote_address->asString();
    ret.reject_request_ = result.reject_request;
    ret.trace_reason_ =
        ConnectionManagerUtility::mutateTracingRequestHeader(headers, runtime_, config_, &route_);
    ret.internal_ = HeaderUtility::isEnvoyInternalRequest(headers);
    return ret;
  }

  NiceMock<Network::MockConnection> connection_;
  NiceMock<Random::MockRandomGenerator> random_;
  const std::shared_ptr<MockRequestIDExtension> request_id_extension_;
  const std::shared_ptr<RequestIDExtension> request_id_extension_to_return_;
  std::vector<Http::OriginalIPDetectionSharedPtr> detection_extensions_;
  NiceMock<MockConnectionManagerConfig> config_;
  NiceMock<Router::MockConfig> route_config_;
  NiceMock<Router::MockRoute> route_;
  std::optional<std::string> user_agent_;
  NiceMock<Runtime::MockLoader> runtime_;
  Http::TracingConnectionManagerConfig tracing_config_;
  NiceMock<LocalInfo::MockLocalInfo> local_info_;
  LocalReply::LocalReplyPtr local_reply_;
  std::string canary_node_{"canary"};
  std::string empty_node_;
  std::string via_;
  std::string node_id_;
  Matcher::MatchTreePtr<Http::HttpMatchingData> forward_client_cert_matcher_;
  std::vector<Http::ClientCertDetailsType> set_current_client_cert_details_;
};

// Tests for ConnectionManagerUtility::determineNextProtocol.
TEST_F(ConnectionManagerUtilityTest, DetermineNextProtocol) {
  {
    Network::MockConnection connection;
    EXPECT_CALL(connection, nextProtocol()).WillRepeatedly(Return("hello"));
    Buffer::OwnedImpl data("");
    EXPECT_EQ("hello", ConnectionManagerUtility::determineNextProtocol(connection, data));
  }

  {
    Network::MockConnection connection;
    EXPECT_CALL(connection, nextProtocol()).WillRepeatedly(Return(""));
    Buffer::OwnedImpl data("");
    EXPECT_EQ("", ConnectionManagerUtility::determineNextProtocol(connection, data));
  }

  {
    Network::MockConnection connection;
    EXPECT_CALL(connection, nextProtocol()).WillRepeatedly(Return(""));
    Buffer::OwnedImpl data("GET / HTTP/1.1");
    EXPECT_EQ("", ConnectionManagerUtility::determineNextProtocol(connection, data));
  }

  {
    Network::MockConnection connection;
    EXPECT_CALL(connection, nextProtocol()).WillRepeatedly(Return(""));
    Buffer::OwnedImpl data("PRI * HTTP/2.0\r\n");
    EXPECT_EQ(Utility::AlpnNames::get().Http2,
              ConnectionManagerUtility::determineNextProtocol(connection, data));
  }

  {
    Network::MockConnection connection;
    EXPECT_CALL(connection, nextProtocol()).WillRepeatedly(Return(""));
    Buffer::OwnedImpl data("PRI * HTTP/2");
    EXPECT_EQ(Utility::AlpnNames::get().Http2,
              ConnectionManagerUtility::determineNextProtocol(connection, data));
  }

  {
    Network::MockConnection connection;
    EXPECT_CALL(connection, nextProtocol()).WillRepeatedly(Return(""));
    Buffer::OwnedImpl data("PRI * HTTP/");
    EXPECT_EQ("", ConnectionManagerUtility::determineNextProtocol(connection, data));
  }

  {
    Network::MockConnection connection;
    EXPECT_CALL(connection, nextProtocol()).WillRepeatedly(Return(""));
    Buffer::OwnedImpl data(" PRI * HTTP/2");
    EXPECT_EQ("", ConnectionManagerUtility::determineNextProtocol(connection, data));
  }
}

// Verify external request and XFF is set when we are using remote address and the address is
// external.
TEST_F(ConnectionManagerUtilityTest, UseRemoteAddressWhenNotLocalHostRemoteAddress) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("12.12.12.12"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers;

  EXPECT_EQ((MutateRequestRet{"12.12.12.12:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ(connection_.stream_info_.downstream_connection_info_provider_->remoteAddress()
                ->ip()
                ->addressAsString(),
            headers.get_(Headers::get().ForwardedFor));
}

TEST_F(ConnectionManagerUtilityTest, RemoveRefererIfUrlInvalid) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"referer", "fo\\0o"}};
  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_TRUE(headers.get(Http::CustomHeaders::get().Referer).empty());
}

TEST_F(ConnectionManagerUtilityTest, RemoveRefererIfMultipleEntriesAreFound) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"referer", "https://example.com/"},
                                   {"referer", "https://google.com/"}};

  // If the referer header is registered with `CustomInlineHeaderRegistry` somewhere else already,
  // multiple headers will be placed into same slot. (i.e., single entry). Thus, assert here
  // to ensure that two entries are created before proceeding to test multiple entries removal.
  ASSERT_EQ(headers.size(), 2);
  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_TRUE(headers.get(Http::CustomHeaders::get().Referer).empty());
}

TEST_F(ConnectionManagerUtilityTest, RemoveRefererIfFragmentIsFound) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"referer", "https://example.com/foo/bar/#fragment"}};
  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_TRUE(headers.get(Http::CustomHeaders::get().Referer).empty());
}

TEST_F(ConnectionManagerUtilityTest, RemoveRefererIfMalformedPath) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"referer", "https://example.com/  /foo"}};
  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_TRUE(headers.get(Http::CustomHeaders::get().Referer).empty());
}

TEST_F(ConnectionManagerUtilityTest, RemoveRefererIfUserinfoIncluded) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"referer", "https://user:info@example.com"}};
  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_TRUE(headers.get(Http::CustomHeaders::get().Referer).empty());
}

TEST_F(ConnectionManagerUtilityTest, ValidRefererPassesSanitization) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"referer", "https://example.com/"}};
  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ("https://example.com/",
            headers.get(Http::CustomHeaders::get().Referer)[0]->value().getStringView());
}

TEST_F(ConnectionManagerUtilityTest, AlphaNumCharRefererPassesSanitization) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"referer", "android-app+1.0://example.com/"}};
  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ("android-app+1.0://example.com/",
            headers.get(Http::CustomHeaders::get().Referer)[0]->value().getStringView());
}

TEST_F(ConnectionManagerUtilityTest, ValidPathOnlyRefererPassesSanitization) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"referer", "/foo/bar/"}};
  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ("/foo/bar/",
            headers.get(Http::CustomHeaders::get().Referer)[0]->value().getStringView());
}

TEST_F(ConnectionManagerUtilityTest, ValidFileOnlyRefererPassesSanitization) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"referer", "resource.html"}};
  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ("resource.html",
            headers.get(Http::CustomHeaders::get().Referer)[0]->value().getStringView());
}

// Verify that we don't append XFF when skipXffAppend(), even if using remote
// address and where the address is external.
TEST_F(ConnectionManagerUtilityTest, SkipXffAppendUseRemoteAddress) {
  EXPECT_CALL(config_, skipXffAppend()).WillOnce(Return(true));
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("12.12.12.12"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers;

  EXPECT_EQ((MutateRequestRet{"12.12.12.12:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_FALSE(headers.has(Headers::get().ForwardedFor));
}

// Verify that we pass-thru XFF when skipXffAppend(), even if using remote
// address and where the address is external.
TEST_F(ConnectionManagerUtilityTest, SkipXffAppendPassThruUseRemoteAddress) {
  EXPECT_CALL(config_, skipXffAppend()).WillOnce(Return(true));
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("12.12.12.12"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"x-forwarded-for", "198.51.100.1"}};

  EXPECT_EQ((MutateRequestRet{"12.12.12.12:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ("198.51.100.1", headers.getForwardedForValue());
}

TEST_F(ConnectionManagerUtilityTest, PreserveForwardedProtoWhenInternal) {
  TestScopedRuntime scoped_runtime;

  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(1));
  EXPECT_CALL(config_, skipXffAppend()).WillOnce(Return(true));
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("12.12.12.12"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"x-forwarded-proto", "https"}};

  callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ("https", headers.getForwardedProtoValue());
  // Given :scheme was not set, it will be set to X-Forwarded-Proto
  EXPECT_EQ("https", headers.getSchemeValue());

  // Make sure if x-forwarded-proto changes it doesn't cause problems.
  headers.setForwardedProto("ftp");
  EXPECT_EQ("https", headers.getSchemeValue());
}

TEST_F(ConnectionManagerUtilityTest, OverwriteForwardedProtoWhenExternal) {
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(0));
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1"));
  TestRequestHeaderMapImpl headers{{"x-forwarded-proto", "https"}};
  Network::Address::Ipv4Instance local_address("10.3.2.1");
  ON_CALL(config_, localAddress()).WillByDefault(ReturnRef(local_address));

  callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ("http", headers.getForwardedProtoValue());
  // Given :scheme was not set, it will be set to X-Forwarded-Proto
  EXPECT_EQ("http", headers.getSchemeValue());
}

TEST_F(ConnectionManagerUtilityTest, PreserveForwardedProtoWhenInternalButSetScheme) {
  TestScopedRuntime scoped_runtime;

  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(1));
  EXPECT_CALL(config_, skipXffAppend()).WillOnce(Return(true));
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("12.12.12.12"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"x-forwarded-proto", "foo"}};

  callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ("foo", headers.getForwardedProtoValue());
  // Given :scheme was not set, but X-Forwarded-Proto is not a valid scheme,
  // scheme will be set based on encryption level.
  EXPECT_EQ("http", headers.getSchemeValue());
}

TEST_F(ConnectionManagerUtilityTest, SchemeIsRespected) {
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(0));
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1"));
  TestRequestHeaderMapImpl headers{{"x-forwarded-proto", "https"}, {":scheme", "https"}};
  Network::Address::Ipv4Instance local_address("10.3.2.1");
  ON_CALL(config_, localAddress()).WillByDefault(ReturnRef(local_address));

  callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ("http", headers.getForwardedProtoValue());
  // Given :scheme was set, it will not be changed.
  EXPECT_EQ("https", headers.getSchemeValue());
}

TEST_F(ConnectionManagerUtilityTest, SchemeOverwrite) {
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(0));
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1"));
  TestRequestHeaderMapImpl headers{};
  Network::Address::Ipv4Instance local_address("10.3.2.1");
  ON_CALL(config_, localAddress()).WillByDefault(ReturnRef(local_address));

  // Scheme was present. Do not overwrite anything
  // Scheme and X-Forwarded-Proto will be overwritten.
  config_.scheme_ = "https";
  callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ("https", headers.getSchemeValue());
  EXPECT_EQ("https", headers.getForwardedProtoValue());
}

// Verify internal request and XFF is set when we are using remote address and the address is
// internal according to user configuration.
TEST_F(ConnectionManagerUtilityTest, UseRemoteAddressWhenUserConfiguredRemoteAddress) {
  auto config = std::make_unique<NiceMock<MockInternalAddressConfig>>();
  ON_CALL(*config, isInternalAddress).WillByDefault(Return(true));
  config_.internal_address_config_ = std::move(config);

  Network::Address::Ipv4Instance local_address("10.3.2.1");
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, localAddress()).WillByDefault(ReturnRef(local_address));

  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("12.12.12.12"));

  TestRequestHeaderMapImpl headers;
  EXPECT_EQ((MutateRequestRet{"12.12.12.12:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ("12.12.12.12", headers.get_(Headers::get().ForwardedFor));
}

// Verify internal request and XFF is set when we are using remote address the address is internal.
TEST_F(ConnectionManagerUtilityTest, UseRemoteAddressWhenLocalHostRemoteAddress) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1"));
  Network::Address::Ipv4Instance local_address("10.3.2.1");
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, localAddress()).WillByDefault(ReturnRef(local_address));
  TestRequestHeaderMapImpl headers;

  EXPECT_EQ((MutateRequestRet{"127.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ(local_address.ip()->addressAsString(), headers.get_(Headers::get().ForwardedFor));
}

// Verify that we trust Nth address from XFF when using remote address with xff_num_trusted_hops.
TEST_F(ConnectionManagerUtilityTest, UseRemoteAddressWithXFFTrustedHops) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("203.0.113.128"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(1));
  TestRequestHeaderMapImpl headers{{"x-forwarded-for", "198.51.100.1"}};
  EXPECT_EQ((MutateRequestRet{"198.51.100.1:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ(headers.EnvoyExternalAddress()->value(), "198.51.100.1");
}

// Verify that xff_num_trusted_hops works when not using remote address.
TEST_F(ConnectionManagerUtilityTest, UseXFFTrustedHopsWithoutRemoteAddress) {
  // Reconfigure XFF detection.
  detection_extensions_.clear();
  detection_extensions_.push_back(getXFFExtension(1, true));
  ON_CALL(config_, originalIpDetectionExtensions()).WillByDefault(ReturnRef(detection_extensions_));

  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(false));
  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(1));
  TestRequestHeaderMapImpl headers{{"x-forwarded-for", "198.51.100.2, 198.51.100.1"}};
  EXPECT_EQ((MutateRequestRet{"198.51.100.2:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ(headers.EnvoyExternalAddress(), nullptr);
}

// Verify that xff_num_trusted_hops appends XFF with the remote address.
TEST_F(ConnectionManagerUtilityTest, XFFTrustedHopsAppendsXFF) {
  detection_extensions_.clear();
  detection_extensions_.push_back(getXFFExtension(1, false));
  ON_CALL(config_, originalIpDetectionExtensions()).WillByDefault(ReturnRef(detection_extensions_));

  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1"));
  Network::Address::Ipv4Instance local_address("203.0.113.128");
  ON_CALL(config_, localAddress()).WillByDefault(ReturnRef(local_address));

  TestRequestHeaderMapImpl headers{{"x-forwarded-for", "198.51.100.2, 198.51.100.1"}};
  EXPECT_EQ((MutateRequestRet{"198.51.100.2:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ(headers.EnvoyExternalAddress(), nullptr);
  EXPECT_EQ(headers.getForwardedForValue(), "198.51.100.2, 198.51.100.1,203.0.113.128");
}

// Verify that we use the first address in XFF and XFF is appended to.
TEST_F(ConnectionManagerUtilityTest, UseXFFTrustedCIDRs) {
  std::vector<Network::Address::CidrRange> cidrs = {
      Network::Address::CidrRange::create("198.51.100.0", 24).value(),
  };
  detection_extensions_.clear();
  detection_extensions_.push_back(getXFFExtension(cidrs, false));
  ON_CALL(config_, originalIpDetectionExtensions()).WillByDefault(ReturnRef(detection_extensions_));

  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("198.51.100.10"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(false));
  TestRequestHeaderMapImpl headers{{"x-forwarded-for", "198.51.100.2, 198.51.100.1"}};
  EXPECT_EQ((MutateRequestRet{"198.51.100.2:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ(headers.EnvoyExternalAddress(), nullptr);
  EXPECT_EQ(headers.getForwardedForValue(), "198.51.100.2, 198.51.100.1,198.51.100.10");
}

// Verify that we use the last address from XFF when the remote address is in `xff_trusted_cidrs`
// and that XFF is not appended.
TEST_F(ConnectionManagerUtilityTest, UseXFFTrustedCIDRsSkipAppendXFF) {
  std::vector<Network::Address::CidrRange> cidrs = {
      Network::Address::CidrRange::create("198.51.100.0", 24).value(),
  };
  detection_extensions_.clear();
  detection_extensions_.push_back(getXFFExtension(cidrs, true));
  ON_CALL(config_, originalIpDetectionExtensions()).WillByDefault(ReturnRef(detection_extensions_));

  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("198.51.100.10"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(false));

  TestRequestHeaderMapImpl headers{{"x-forwarded-for", "198.51.100.2, 198.51.100.1"}};
  EXPECT_EQ((MutateRequestRet{"198.51.100.2:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ(headers.EnvoyExternalAddress(), nullptr);
  EXPECT_EQ(headers.getForwardedForValue(), "198.51.100.2, 198.51.100.1");
}

// Verify that we use the downstream address when XFF contains an invalid IP.
TEST_F(ConnectionManagerUtilityTest, UseXFFTrustedCIDRsFailsOnBadIP) {
  std::vector<Network::Address::CidrRange> cidrs = {
      Network::Address::CidrRange::create("198.51.100.0", 24).value(),
  };
  detection_extensions_.clear();
  detection_extensions_.push_back(getXFFExtension(cidrs, false));
  ON_CALL(config_, originalIpDetectionExtensions()).WillByDefault(ReturnRef(detection_extensions_));

  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("198.51.100.10"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(false));
  TestRequestHeaderMapImpl headers{{"x-forwarded-for", "10.3.2.1, a.b.c.d, 198.51.100.1"}};
  EXPECT_EQ((MutateRequestRet{"198.51.100.10:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ(headers.EnvoyExternalAddress(), nullptr);
  EXPECT_EQ(headers.ForwardedFor()->value().getStringView(),
            "10.3.2.1, a.b.c.d, 198.51.100.1,198.51.100.10");
}

// Verify that when the XFF header has an empty value we use the remote IP,
// set it in XFF, and it's not marked as internal.
TEST_F(ConnectionManagerUtilityTest, UseXFFTrustedCIDRsEmptyXFFHeader) {
  std::vector<Network::Address::CidrRange> cidrs = {
      Network::Address::CidrRange::create("198.51.100.0", 24).value(),
  };
  detection_extensions_.clear();
  detection_extensions_.push_back(getXFFExtension(cidrs, false));
  ON_CALL(config_, originalIpDetectionExtensions()).WillByDefault(ReturnRef(detection_extensions_));

  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.3.2.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(false));
  TestRequestHeaderMapImpl headers{{"x-forwarded-for", ""}};
  EXPECT_EQ((MutateRequestRet{"10.3.2.1:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ(headers.EnvoyExternalAddress(), nullptr);
  EXPECT_EQ(headers.getForwardedForValue(), "10.3.2.1");
}

// Below we have a series of tests that exercise the examples found in
// https://www.envoyproxy.io/docs/envoy/latest/configuration/http/http_conn_man/headers.html#x-forwarded-for

TEST_F(ConnectionManagerUtilityTest, DocumentationExample1) {
  // Settings:
  const auto useRemoteAddress = true;
  const auto xffNumTrustedHops = 0;

  // Request details:
  const auto downstreamIPAddress = "192.0.2.5";
  const auto receivedXFFHeader = "203.0.113.128,203.0.113.10,203.0.113.1";

  // Expected results:
  const auto trustedClientAddress = "192.0.2.5:0";
  const auto xEnvoyExternalAddress = "192.0.2.5";
  const auto modifiedXFFHeader = "203.0.113.128,203.0.113.10,203.0.113.1,192.0.2.5";
  const auto envoyInternal = false;

  detection_extensions_.clear();
  detection_extensions_.push_back(getXFFExtension(xffNumTrustedHops, false));

  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(xffNumTrustedHops));
  ON_CALL(config_, originalIpDetectionExtensions()).WillByDefault(ReturnRef(detection_extensions_));

  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>(downstreamIPAddress));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(useRemoteAddress));
  TestRequestHeaderMapImpl headers;
  headers.setForwardedFor(receivedXFFHeader);

  const auto mutateRequestRet = callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ(mutateRequestRet.downstream_address_, trustedClientAddress);
  EXPECT_EQ(mutateRequestRet.internal_, envoyInternal);
  EXPECT_NE(headers.EnvoyExternalAddress(), nullptr);
  EXPECT_EQ(headers.EnvoyExternalAddress()->value(), xEnvoyExternalAddress);

  EXPECT_EQ(headers.getForwardedForValue(), absl::string_view{modifiedXFFHeader});
}

TEST_F(ConnectionManagerUtilityTest, DocumentationExample2) {
  // Settings:
  const auto useRemoteAddress = false;
  const auto xffNumTrustedHops = 0;

  // Request details:
  const auto downstreamIPAddress = "10.11.12.13";
  const auto receivedXFFHeader = "203.0.113.128,203.0.113.10,203.0.113.1,192.0.2.5";

  // Expected results:
  const auto trustedClientAddress = "192.0.2.5:0";
  const auto envoyInternal = false;

  detection_extensions_.clear();
  detection_extensions_.push_back(getXFFExtension(xffNumTrustedHops, false));

  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(xffNumTrustedHops));
  ON_CALL(config_, originalIpDetectionExtensions()).WillByDefault(ReturnRef(detection_extensions_));

  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>(downstreamIPAddress));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(useRemoteAddress));
  TestRequestHeaderMapImpl headers;
  headers.setForwardedFor(receivedXFFHeader);

  const auto mutateRequestRet = callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ(mutateRequestRet.downstream_address_, trustedClientAddress);
  EXPECT_EQ(mutateRequestRet.internal_, envoyInternal);
  EXPECT_EQ(headers.EnvoyExternalAddress(), nullptr);
}

TEST_F(ConnectionManagerUtilityTest, DocumentationExample3) {
  // Settings:
  const auto useRemoteAddress = true;
  const auto xffNumTrustedHops = 2;

  // Request details:
  const auto downstreamIPAddress = "192.0.2.5";
  const auto receivedXFFHeader = "203.0.113.128,203.0.113.10,203.0.113.1";

  // Expected results:
  const auto trustedClientAddress = "203.0.113.10:0";
  const auto modifiedXFFHeader = "203.0.113.128,203.0.113.10,203.0.113.1,192.0.2.5";
  const auto envoyInternal = false;

  detection_extensions_.clear();
  detection_extensions_.push_back(getXFFExtension(xffNumTrustedHops, false));

  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(xffNumTrustedHops));
  ON_CALL(config_, originalIpDetectionExtensions()).WillByDefault(ReturnRef(detection_extensions_));

  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>(downstreamIPAddress));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(useRemoteAddress));
  TestRequestHeaderMapImpl headers;
  headers.setForwardedFor(receivedXFFHeader);

  const auto mutateRequestRet = callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ(mutateRequestRet.downstream_address_, trustedClientAddress);
  EXPECT_EQ(mutateRequestRet.internal_, envoyInternal);
  EXPECT_NE(headers.EnvoyExternalAddress(), nullptr);
  EXPECT_EQ(headers.EnvoyExternalAddress()->value(), "203.0.113.10");

  EXPECT_EQ(headers.getForwardedForValue(), absl::string_view{modifiedXFFHeader});
}

TEST_F(ConnectionManagerUtilityTest, DocumentationExample4) {
  // Settings:
  const auto useRemoteAddress = true;
  const auto xffNumTrustedHops = 2;

  // Request details:
  const auto downstreamIPAddress = "10.11.12.13";
  const auto receivedXFFHeader = "203.0.113.128,203.0.113.10,203.0.113.1,192.0.2.5";

  // Expected results:
  const auto trustedClientAddress = "203.0.113.1:0";
  const auto modifiedXFFHeader = "203.0.113.128,203.0.113.10,203.0.113.1,192.0.2.5,10.11.12.13";
  const auto envoyInternal = false;

  detection_extensions_.clear();
  detection_extensions_.push_back(getXFFExtension(xffNumTrustedHops, false));

  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(xffNumTrustedHops));
  ON_CALL(config_, originalIpDetectionExtensions()).WillByDefault(ReturnRef(detection_extensions_));

  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>(downstreamIPAddress));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(useRemoteAddress));
  TestRequestHeaderMapImpl headers;
  headers.setForwardedFor(receivedXFFHeader);

  const auto mutateRequestRet = callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ(mutateRequestRet.downstream_address_, trustedClientAddress);
  EXPECT_EQ(mutateRequestRet.internal_, envoyInternal);
  EXPECT_NE(headers.EnvoyExternalAddress(), nullptr);
  EXPECT_EQ(headers.EnvoyExternalAddress()->value(), "203.0.113.1");

  EXPECT_EQ(headers.getForwardedForValue(), absl::string_view{modifiedXFFHeader});
}

TEST_F(ConnectionManagerUtilityTest, DocumentationExample5) {
  // Settings:
  const auto useRemoteAddress = false;
  const auto xffNumTrustedHops = 0;

  // Request details:
  const auto downstreamIPAddress = "10.20.30.40";

  // Expected results:
  const auto trustedClientAddress = "10.20.30.40:0";
  const auto modifiedXFFHeader = "10.20.30.40";
  const auto envoyInternal = false;

  detection_extensions_.clear();
  detection_extensions_.push_back(getXFFExtension(xffNumTrustedHops, false));

  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(xffNumTrustedHops));
  ON_CALL(config_, originalIpDetectionExtensions()).WillByDefault(ReturnRef(detection_extensions_));

  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>(downstreamIPAddress));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(useRemoteAddress));
  TestRequestHeaderMapImpl headers;

  const auto mutateRequestRet = callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ(mutateRequestRet.downstream_address_, trustedClientAddress);
  EXPECT_EQ(mutateRequestRet.internal_, envoyInternal);
  EXPECT_EQ(headers.EnvoyExternalAddress(), nullptr);

  EXPECT_EQ(headers.getForwardedForValue(), absl::string_view{modifiedXFFHeader});
}

TEST_F(ConnectionManagerUtilityTest, DocumentationExample6) {
  // Settings:
  const auto useRemoteAddress = false;
  const auto xffNumTrustedHops = 0;

  // Request details:
  const auto downstreamIPAddress = "10.20.30.50";
  const auto receivedXFFHeader = "10.20.30.40";

  // Expected results:
  const auto trustedClientAddress = "10.20.30.40:0";
  const auto modifiedXFFHeader = "10.20.30.40,10.20.30.50";
  const auto envoyInternal = true;

  detection_extensions_.clear();
  detection_extensions_.push_back(getXFFExtension(xffNumTrustedHops, false));

  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(xffNumTrustedHops));
  ON_CALL(config_, originalIpDetectionExtensions()).WillByDefault(ReturnRef(detection_extensions_));

  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>(downstreamIPAddress));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(useRemoteAddress));
  TestRequestHeaderMapImpl headers;
  headers.setForwardedFor(receivedXFFHeader);

  const auto mutateRequestRet = callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ(mutateRequestRet.downstream_address_, trustedClientAddress);
  EXPECT_EQ(mutateRequestRet.internal_, envoyInternal);
  EXPECT_EQ(headers.EnvoyExternalAddress(), nullptr);

  EXPECT_EQ(headers.getForwardedForValue(), absl::string_view{modifiedXFFHeader});
}

TEST_F(ConnectionManagerUtilityTest, DocumentationExample7) {
  // Settings:
  const auto useRemoteAddress = false;
  const unsigned char prefix_len = 24;
  const auto xffTrustedCidrs =
      std::vector<std::pair<std::string, unsigned char>>{std::make_pair("192.0.2.0", prefix_len)};

  // Request details:
  const auto downstreamIPAddress = "192.0.2.5";
  const auto receivedXFFHeader = "203.0.113.128,203.0.113.10,192.0.2.1";

  // Expected results:
  const auto trustedClientAddress = "203.0.113.10:0";
  const auto modifiedXFFHeader = "203.0.113.128,203.0.113.10,192.0.2.1,192.0.2.5";
  const auto envoyInternal = false;

  std::vector<Network::Address::CidrRange> cidrs;
  cidrs.reserve(xffTrustedCidrs.size());
  for (const auto& cidr : xffTrustedCidrs) {
    cidrs.push_back(Network::Address::CidrRange::create(cidr.first, cidr.second).value());
  }

  detection_extensions_.clear();
  detection_extensions_.push_back(getXFFExtension(cidrs, false));

  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(0));
  ON_CALL(config_, originalIpDetectionExtensions()).WillByDefault(ReturnRef(detection_extensions_));

  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>(downstreamIPAddress));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(useRemoteAddress));
  TestRequestHeaderMapImpl headers;
  headers.setForwardedFor(receivedXFFHeader);

  const auto mutateRequestRet = callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ(mutateRequestRet.downstream_address_, trustedClientAddress);
  EXPECT_EQ(mutateRequestRet.internal_, envoyInternal);
  EXPECT_EQ(headers.EnvoyExternalAddress(), nullptr);

  EXPECT_EQ(headers.getForwardedForValue(), absl::string_view{modifiedXFFHeader});
}

TEST_F(ConnectionManagerUtilityTest, DocumentationExample8) {
  // Settings:
  const auto useRemoteAddress = false;
  const auto xffTrustedCidrs =
      std::vector<std::pair<std::string, unsigned char>>{{"192.0.2.0", 24}, {"198.51.100.0", 24}};

  // Request details:
  const auto downstreamIPAddress = "192.0.2.5";
  const auto receivedXFFHeader = "203.0.113.128,203.0.113.10,198.51.100.1";

  // Expected results:
  const auto trustedClientAddress = "203.0.113.10:0";
  const auto modifiedXFFHeader = "203.0.113.128,203.0.113.10,198.51.100.1,192.0.2.5";
  const auto envoyInternal = false;

  std::vector<Network::Address::CidrRange> cidrs;
  cidrs.reserve(xffTrustedCidrs.size());
  for (const auto& cidr : xffTrustedCidrs) {
    cidrs.push_back(Network::Address::CidrRange::create(cidr.first, cidr.second).value());
  }

  detection_extensions_.clear();
  detection_extensions_.push_back(getXFFExtension(cidrs, false));

  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(0));
  ON_CALL(config_, originalIpDetectionExtensions()).WillByDefault(ReturnRef(detection_extensions_));

  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>(downstreamIPAddress));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(useRemoteAddress));
  TestRequestHeaderMapImpl headers;
  headers.setForwardedFor(receivedXFFHeader);

  const auto mutateRequestRet = callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ(mutateRequestRet.downstream_address_, trustedClientAddress);
  EXPECT_EQ(mutateRequestRet.internal_, envoyInternal);
  EXPECT_EQ(headers.EnvoyExternalAddress(), nullptr);

  EXPECT_EQ(headers.getForwardedForValue(), absl::string_view{modifiedXFFHeader});
}
// End of documentation examples.

// Verify we preserve hop by hop headers if configured to do so.
TEST_F(ConnectionManagerUtilityTest, PreserveHopByHop) {
  TestRequestHeaderMapImpl request_headers;
  TestResponseHeaderMapImpl response_headers{{"connection", "foo"},
                                             {"transfer-encoding", "foo"},
                                             {"upgrade", "eep"},
                                             {"keep-alive", "ads"},
                                             {"proxy-connection", "dsa"}};
  ConnectionManagerUtility::mutateResponseHeaders(response_headers, &request_headers, config_, via_,
                                                  connection_.stream_info_, node_id_, false);
  EXPECT_TRUE(response_headers.has(Headers::get().Connection));
  EXPECT_TRUE(response_headers.has(Headers::get().TransferEncoding));
  EXPECT_TRUE(response_headers.has(Headers::get().Upgrade));
  EXPECT_TRUE(response_headers.has(Headers::get().KeepAlive));
  EXPECT_TRUE(response_headers.has(Headers::get().ProxyConnection));
}

// Verify that we don't set the via header on requests/responses when empty.
TEST_F(ConnectionManagerUtilityTest, ViaEmpty) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));

  TestRequestHeaderMapImpl request_headers;
  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(request_headers, Protocol::Http2));
  EXPECT_FALSE(request_headers.has(Headers::get().Via));

  TestResponseHeaderMapImpl response_headers;
  ConnectionManagerUtility::mutateResponseHeaders(response_headers, &request_headers, config_, via_,
                                                  connection_.stream_info_, node_id_);
  EXPECT_FALSE(response_headers.has(Headers::get().Via));
}

// Verify that we append a non-empty via header on requests/responses.
TEST_F(ConnectionManagerUtilityTest, ViaAppend) {
  via_ = "foo";
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));

  TestRequestHeaderMapImpl request_headers;
  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(request_headers, Protocol::Http2));
  EXPECT_EQ("foo", request_headers.get_(Headers::get().Via));

  TestResponseHeaderMapImpl response_headers;
  // Pretend we're doing a 100-continue transform here.
  ConnectionManagerUtility::mutateResponseHeaders(response_headers, &request_headers, config_, "",
                                                  connection_.stream_info_, node_id_);
  // The actual response header processing.
  ConnectionManagerUtility::mutateResponseHeaders(response_headers, &request_headers, config_, via_,
                                                  connection_.stream_info_, node_id_);
  EXPECT_EQ("foo", response_headers.get_(Headers::get().Via));
}

// Verify that we don't set user agent when it is already set.
TEST_F(ConnectionManagerUtilityTest, UserAgentDontSet) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"user-agent", "foo"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ("foo", headers.get_(Headers::get().UserAgent));
  EXPECT_FALSE(headers.has(Headers::get().EnvoyDownstreamServiceCluster));
  EXPECT_FALSE(headers.has(Headers::get().EnvoyDownstreamServiceNode));
}

// Verify that we do set user agent when it is empty.
TEST_F(ConnectionManagerUtilityTest, UserAgentSetWhenIncomingEmpty) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(local_info_, nodeName()).WillByDefault(ReturnRef(canary_node_));
  user_agent_ = "bar";
  TestRequestHeaderMapImpl headers{{"user-agent", ""},
                                   {"x-envoy-downstream-service-cluster", "foo"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ("bar", headers.get_(Headers::get().UserAgent));
  EXPECT_EQ("bar", headers.get_(Headers::get().EnvoyDownstreamServiceCluster));
  EXPECT_EQ("canary", headers.get_(Headers::get().EnvoyDownstreamServiceNode));
}

// Test not-cleaning/cleaning the force trace headers in different scenarios.
TEST_F(ConnectionManagerUtilityTest, InternalServiceForceTrace) {
  const std::string uuid = "f4dca0a9-12c7-4307-8002-969403baf480";
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(false));

  {
    // Internal request, make traceable.
    TestRequestHeaderMapImpl headers{
        {"x-forwarded-for", "10.0.0.1"}, {"x-request-id", uuid}, {"x-envoy-force-trace", "true"}};
    EXPECT_CALL(random_, uuid()).Times(0);
    EXPECT_CALL(runtime_.snapshot_,
                featureEnabled("tracing.global_enabled",
                               An<const envoy::type::v3::FractionalPercent&>(), _))
        .WillOnce(Return(true));

    EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::ServiceForced}),
              callMutateRequestHeaders(headers, Protocol::Http2));
    // Traceable (forced trace) variant of uuid
    EXPECT_EQ("f4dca0a9-12c7-a307-8002-969403baf480", headers.get_(Headers::get().RequestId));
  }

  {
    // Not internal request, force trace header should be cleaned.
    TestRequestHeaderMapImpl headers{
        {"x-forwarded-for", "34.0.0.1"}, {"x-request-id", uuid}, {"x-envoy-force-trace", "true"}};
    EXPECT_CALL(random_, uuid()).Times(0);
    EXPECT_CALL(runtime_.snapshot_,
                featureEnabled("tracing.random_sampling",
                               An<const envoy::type::v3::FractionalPercent&>(), _))
        .WillOnce(Return(false));

    EXPECT_EQ((MutateRequestRet{"34.0.0.1:0", false, Tracing::Reason::NotTraceable}),
              callMutateRequestHeaders(headers, Protocol::Http2));
    EXPECT_EQ(uuid, headers.get_(Headers::get().RequestId));
    EXPECT_FALSE(headers.has(Headers::get().EnvoyForceTrace));
  }
}

// Test generating request-id in various edge request scenarios.
TEST_F(ConnectionManagerUtilityTest, EdgeRequestRegenerateRequestIdAndWipeDownstream) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("34.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(runtime_.snapshot_, featureEnabled("tracing.global_enabled",
                                             An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillByDefault(Return(true));

  {
    TestRequestHeaderMapImpl headers{{"x-envoy-downstream-service-cluster", "foo"},
                                     {"x-request-id", "will_be_regenerated"}};
    EXPECT_CALL(random_, uuid());

    EXPECT_CALL(runtime_.snapshot_,
                featureEnabled("tracing.client_enabled", testing::Matcher<uint64_t>(_)))
        .Times(0);
    EXPECT_EQ((MutateRequestRet{"34.0.0.1:0", false, Tracing::Reason::NotTraceable}),
              callMutateRequestHeaders(headers, Protocol::Http2));
    EXPECT_FALSE(headers.has(Headers::get().EnvoyDownstreamServiceCluster));
    EXPECT_FALSE(headers.has(Headers::get().EnvoyDownstreamServiceNode));
    // No changes to uuid as x-client-trace-id is missing.
    EXPECT_EQ(random_.uuid_, headers.get_(Headers::get().RequestId));
  }

  {
    // Runtime does not allow to make request traceable even though x-client-trace-id set.
    TestRequestHeaderMapImpl headers{{"x-envoy-downstream-service-cluster", "foo"},
                                     {"x-request-id", "will_be_regenerated"},
                                     {"x-client-trace-id", "trace-id"}};
    EXPECT_CALL(random_, uuid());
    EXPECT_CALL(runtime_.snapshot_, featureEnabled("tracing.client_enabled",
                                                   An<const envoy::type::v3::FractionalPercent&>()))
        .WillOnce(Return(false));

    EXPECT_EQ((MutateRequestRet{"34.0.0.1:0", false, Tracing::Reason::NotTraceable}),
              callMutateRequestHeaders(headers, Protocol::Http2));
    EXPECT_FALSE(headers.has(Headers::get().EnvoyDownstreamServiceCluster));
    EXPECT_EQ(random_.uuid_, headers.get_(Headers::get().RequestId));
  }

  {
    // Runtime is enabled for tracing and x-client-trace-id set.
    TestRequestHeaderMapImpl headers{{"x-envoy-downstream-service-cluster", "foo"},
                                     {"x-request-id", "will_be_regenerated"},
                                     {"x-client-trace-id", "trace-id"}};
    EXPECT_CALL(random_, uuid());
    EXPECT_CALL(runtime_.snapshot_, featureEnabled("tracing.client_enabled",
                                                   An<const envoy::type::v3::FractionalPercent&>()))
        .WillOnce(Return(true));

    EXPECT_EQ((MutateRequestRet{"34.0.0.1:0", false, Tracing::Reason::ClientForced}),
              callMutateRequestHeaders(headers, Protocol::Http2));
    EXPECT_FALSE(headers.has(Headers::get().EnvoyDownstreamServiceCluster));
    // Traceable (client trace) variant of random_.uuid_
    EXPECT_EQ("a121e9e1-feae-b136-9e0e-6fac343d56c9", headers.get_(Headers::get().RequestId));
  }
}

// This tests that an external request, but not an edge request (because not using remote address)
// does not overwrite x-request-id. This happens in the internal ingress case.
TEST_F(ConnectionManagerUtilityTest, ExternalRequestPreserveRequestIdAndDownstream) {
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(false));
  TestRequestHeaderMapImpl headers{{"x-envoy-downstream-service-cluster", "foo"},
                                   {"x-request-id", "id"},
                                   {"x-forwarded-for", "34.0.0.1"}};

  EXPECT_CALL(local_info_, nodeName()).Times(0);

  EXPECT_EQ((MutateRequestRet{"34.0.0.1:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ("foo", headers.get_(Headers::get().EnvoyDownstreamServiceCluster));
  EXPECT_FALSE(headers.has(Headers::get().EnvoyDownstreamServiceNode));
  EXPECT_EQ("id", headers.get_(Headers::get().RequestId));
}

// Verify that we don't overwrite user agent, but do set x-envoy-downstream-service-cluster
// correctly.
TEST_F(ConnectionManagerUtilityTest, UserAgentSetIncomingUserAgent) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));

  user_agent_ = "bar";
  TestRequestHeaderMapImpl headers{{"user-agent", "foo"},
                                   {"x-envoy-downstream-service-cluster", "foo"}};
  EXPECT_CALL(local_info_, nodeName()).WillOnce(ReturnRef(empty_node_));

  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_FALSE(headers.has(Headers::get().EnvoyDownstreamServiceNode));
  EXPECT_EQ("foo", headers.get_(Headers::get().UserAgent));
  EXPECT_EQ("bar", headers.get_(Headers::get().EnvoyDownstreamServiceCluster));
}

// Verify that we set both user agent and x-envoy-downstream-service-cluster.
TEST_F(ConnectionManagerUtilityTest, UserAgentSetNoIncomingUserAgent) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  user_agent_ = "bar";
  TestRequestHeaderMapImpl headers;

  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ("bar", headers.get_(Headers::get().UserAgent));
  EXPECT_EQ("bar", headers.get_(Headers::get().EnvoyDownstreamServiceCluster));
}

// Test different permutations of request-id generation.
TEST_F(ConnectionManagerUtilityTest, RequestIdGeneratedWhenItsNotPresent) {
  {
    TestRequestHeaderMapImpl headers{{":authority", "host"}, {":path", "/"}};
    EXPECT_CALL(random_, uuid()).WillOnce(Return("generated_uuid"));

    EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
              callMutateRequestHeaders(headers, Protocol::Http2));
    EXPECT_EQ("generated_uuid", headers.get_("x-request-id"));
  }

  {
    Random::RandomGeneratorImpl rand;
    TestRequestHeaderMapImpl headers{{"x-client-trace-id", "trace-id"}};
    const std::string uuid = rand.uuid();
    EXPECT_CALL(random_, uuid()).WillOnce(Return(uuid));

    EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
              callMutateRequestHeaders(headers, Protocol::Http2));
    // x-request-id should not be set to be traceable as it's not edge request
    EXPECT_EQ(uuid, headers.get_("x-request-id"));
  }
}

// Make sure we do not overwrite x-request-id if the request is internal.
TEST_F(ConnectionManagerUtilityTest, DoNotOverrideRequestIdIfPresentWhenInternalRequest) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"x-request-id", "original_request_id"}};
  EXPECT_CALL(random_, uuid()).Times(0);

  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ("original_request_id", headers.get_("x-request-id"));
}

// Make sure that we do overwrite x-request-id for "edge" external requests.
TEST_F(ConnectionManagerUtilityTest, OverrideRequestIdForExternalRequests) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("134.2.2.11"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"x-request-id", "original"}};
  EXPECT_CALL(random_, uuid()).WillOnce(Return("override"));

  EXPECT_EQ((MutateRequestRet{"134.2.2.11:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ("override", headers.get_("x-request-id"));
}

// A request that uses remote address and is from an external address should be treated as an
// external request with all internal only headers cleaned.
TEST_F(ConnectionManagerUtilityTest, ExternalAddressExternalRequestUseRemote) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("50.0.0.1"));
  EXPECT_CALL(config_, useRemoteAddress()).WillRepeatedly(Return(true));
  route_config_.internal_only_headers_.push_back(LowerCaseString("custom_header"));
  TestRequestHeaderMapImpl headers{{"x-envoy-decorator-operation", "foo"},
                                   {"x-envoy-downstream-service-cluster", "foo"},
                                   {"x-envoy-hedge-on-per-try-timeout", "foo"},
                                   {"x-envoy-retriable-status-codes", "123,456"},
                                   {"x-envoy-retry-on", "foo"},
                                   {"x-envoy-retry-grpc-on", "foo"},
                                   {"x-envoy-max-retries", "foo"},
                                   {"x-envoy-upstream-alt-stat-name", "foo"},
                                   {"x-envoy-upstream-rq-timeout-alt-response", "204"},
                                   {"x-envoy-upstream-rq-timeout-ms", "foo"},
                                   {"x-envoy-upstream-stream-duration-ms", "1"},
                                   {"x-envoy-expected-rq-timeout-ms", "10"},
                                   {"x-envoy-ip-tags", "bar"},
                                   {"x-envoy-original-url", "my_url"},
                                   {"x-envoy-original-path", "/my_path"},
                                   {"custom_header", "foo"}};

  EXPECT_EQ((MutateRequestRet{"50.0.0.1:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ("50.0.0.1", headers.get_("x-envoy-external-address"));
  EXPECT_FALSE(headers.has("x-envoy-decorator-operation"));
  EXPECT_FALSE(headers.has("x-envoy-downstream-service-cluster"));
  EXPECT_FALSE(headers.has("x-envoy-original-path"));
  EXPECT_FALSE(headers.has("x-envoy-hedge-on-per-try-timeout"));
  EXPECT_FALSE(headers.has("x-envoy-retriable-status-codes"));
  EXPECT_FALSE(headers.has("x-envoy-retry-on"));
  EXPECT_FALSE(headers.has("x-envoy-retry-grpc-on"));
  EXPECT_FALSE(headers.has("x-envoy-max-retries"));
  EXPECT_FALSE(headers.has("x-envoy-upstream-alt-stat-name"));
  EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-alt-response"));
  EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
  EXPECT_FALSE(headers.has("x-envoy-upstream-stream-duration-ms"));
  EXPECT_FALSE(headers.has("x-envoy-expected-rq-timeout-ms"));
  EXPECT_FALSE(headers.has("x-envoy-ip-tags"));
  EXPECT_FALSE(headers.has("x-envoy-original-url"));
  EXPECT_FALSE(headers.has("custom_header"));
}

// A request that does not use remote address and is from an external address should pull the
// external address from x-forwarded-for, and should not remove only-edge-sanitized headers.
TEST_F(ConnectionManagerUtilityTest, ExternalAddressExternalRequestDontUseRemote) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("50.0.0.1"));
  EXPECT_CALL(config_, useRemoteAddress()).WillRepeatedly(Return(false));
  route_config_.internal_only_headers_.push_back(LowerCaseString("custom_header"));
  TestRequestHeaderMapImpl headers{{"x-envoy-external-address", "60.0.0.1"},
                                   {"x-forwarded-for", "60.0.0.1"},
                                   {"x-envoy-decorator-operation", "foo"},
                                   {"x-envoy-downstream-service-cluster", "foo"},
                                   {"x-envoy-hedge-on-per-try-timeout", "foo"},
                                   {"x-envoy-retriable-status-codes", "123,456"},
                                   {"x-envoy-retry-on", "foo"},
                                   {"x-envoy-retry-grpc-on", "foo"},
                                   {"x-envoy-max-retries", "foo"},
                                   {"x-envoy-upstream-alt-stat-name", "foo"},
                                   {"x-envoy-upstream-rq-timeout-alt-response", "204"},
                                   {"x-envoy-upstream-rq-timeout-ms", "foo"},
                                   {"x-envoy-upstream-stream-duration-ms", "1"},
                                   {"x-envoy-expected-rq-timeout-ms", "10"},
                                   {"x-envoy-ip-tags", "bar"},
                                   {"x-envoy-original-url", "my_url"},
                                   {"x-envoy-original-path", "/my_path"},
                                   {"custom_header", "foo"}};

  EXPECT_EQ((MutateRequestRet{"60.0.0.1:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  // Expected external address is the one from the header, not the one from immediate upstream,
  // because useRemoteAddress is false.
  EXPECT_EQ("60.0.0.1", headers.get_("x-envoy-external-address"));
  EXPECT_EQ("60.0.0.1", headers.get_("x-forwarded-for"));
  EXPECT_TRUE(headers.has("x-envoy-decorator-operation"));
  EXPECT_TRUE(headers.has("x-envoy-downstream-service-cluster"));
  EXPECT_TRUE(headers.has("x-envoy-original-path"));
  EXPECT_FALSE(headers.has("x-envoy-hedge-on-per-try-timeout"));
  EXPECT_FALSE(headers.has("x-envoy-retriable-status-codes"));
  EXPECT_FALSE(headers.has("x-envoy-retry-on"));
  EXPECT_FALSE(headers.has("x-envoy-retry-grpc-on"));
  EXPECT_FALSE(headers.has("x-envoy-max-retries"));
  EXPECT_FALSE(headers.has("x-envoy-upstream-alt-stat-name"));
  EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-alt-response"));
  EXPECT_FALSE(headers.has("x-envoy-upstream-rq-timeout-ms"));
  EXPECT_FALSE(headers.has("x-envoy-upstream-stream-duration-ms"));
  EXPECT_FALSE(headers.has("x-envoy-expected-rq-timeout-ms"));
  EXPECT_FALSE(headers.has("x-envoy-ip-tags"));
  EXPECT_FALSE(headers.has("x-envoy-original-url"));
  EXPECT_FALSE(headers.has("custom_header"));
}

// x-envoy-upstream-stream-duration-ms is preserved for external requests when the runtime guard is
// disabled.
TEST_F(ConnectionManagerUtilityTest, ExternalRequestUpstreamStreamDurationRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.sanitize_upstream_stream_duration_header", "false"}});
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("50.0.0.1"));
  EXPECT_CALL(config_, useRemoteAddress()).WillRepeatedly(Return(true));
  TestRequestHeaderMapImpl headers{{"x-envoy-upstream-stream-duration-ms", "1"}};

  EXPECT_EQ((MutateRequestRet{"50.0.0.1:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ("1", headers.get_("x-envoy-upstream-stream-duration-ms"));
}

// x-envoy-upstream-stream-duration-ms is preserved for internal requests.
TEST_F(ConnectionManagerUtilityTest, InternalRequestPreservesUpstreamStreamDuration) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"x-envoy-upstream-stream-duration-ms", "1"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ("1", headers.get_("x-envoy-upstream-stream-duration-ms"));
}

// Verify that if XFF is invalid we fall back to remote address, even if it is a pipe.
TEST_F(ConnectionManagerUtilityTest, PipeAddressInvalidXFFtDontUseRemote) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      *Network::Address::PipeInstance::create("/blah"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(false));
  TestRequestHeaderMapImpl headers{{"x-forwarded-for", "blah"}};

  EXPECT_EQ((MutateRequestRet{"/blah", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_FALSE(headers.has("x-envoy-external-address"));
}

// Verify that we treat a request as external even if the direct remote is internal and XFF
// includes only internal addresses. Note that this is legacy behavior. See the comments
// in mutateRequestHeaders() for more info.
TEST_F(ConnectionManagerUtilityTest, AppendInternalAddressXffNotInternalRequest) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"x-forwarded-for", "10.0.0.2"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ("10.0.0.2,10.0.0.1", headers.get_("x-forwarded-for"));
}

// A request that is from an internal address and uses remote address should be an internal request.
// It should also preserve x-envoy-external-address.
TEST_F(ConnectionManagerUtilityTest, ExternalAddressInternalRequestUseRemote) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"x-envoy-external-address", "60.0.0.1"},
                                   {"x-envoy-expected-rq-timeout-ms", "10"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ("60.0.0.1", headers.get_("x-envoy-external-address"));
  EXPECT_EQ("10.0.0.1", headers.get_("x-forwarded-for"));
  EXPECT_EQ("10", headers.get_("x-envoy-expected-rq-timeout-ms"));
}

// Make sure we don't remove connection headers for WS requests.
TEST_F(ConnectionManagerUtilityTest, DoNotRemoveConnectionUpgradeForWebSocketRequests) {
  TestRequestHeaderMapImpl headers{{"connection", "upgrade"}, {"upgrade", "websocket"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http11));
  EXPECT_EQ("upgrade", headers.get_("connection"));
  EXPECT_EQ("websocket", headers.get_("upgrade"));
  // Content-Length header should not be added
  EXPECT_FALSE(headers.has("content-length"));
}

// Make sure we do remove connection headers for non-WS requests.
TEST_F(ConnectionManagerUtilityTest, RemoveConnectionUpgradeForNonWebSocketRequests) {
  TestRequestHeaderMapImpl headers{{"connection", "close"}, {"upgrade", "websocket"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http11));
  EXPECT_FALSE(headers.has("connection"));
  EXPECT_FALSE(headers.has("upgrade"));
}

// Test cleaning response headers.
TEST_F(ConnectionManagerUtilityTest, MutateResponseHeaders) {
  TestResponseHeaderMapImpl response_headers{
      {"connection", "foo"}, {"transfer-encoding", "foo"}, {"custom_header", "custom_value"}};
  TestRequestHeaderMapImpl request_headers{{"x-request-id", "request-id"}};

  ConnectionManagerUtility::mutateResponseHeaders(response_headers, &request_headers, config_, "",
                                                  connection_.stream_info_, node_id_);

  EXPECT_EQ(1UL, response_headers.size());
  EXPECT_EQ("custom_value", response_headers.get_("custom_header"));
  EXPECT_FALSE(response_headers.has("x-request-id"));
  EXPECT_FALSE(response_headers.has(Headers::get().Via));
}

// Make sure we don't remove connection headers on all Upgrade responses.
TEST_F(ConnectionManagerUtilityTest, DoNotRemoveConnectionUpgradeForWebSocketResponses) {
  TestRequestHeaderMapImpl request_headers{{"connection", "UpGrAdE"}, {"upgrade", "foo"}};
  TestResponseHeaderMapImpl response_headers{{":status", "101"},
                                             {"connection", "upgrade"},
                                             {"transfer-encoding", "foo"},
                                             {"upgrade", "bar"}};
  EXPECT_TRUE(Utility::isUpgrade(request_headers));
  EXPECT_TRUE(Utility::isUpgrade(response_headers));
  ConnectionManagerUtility::mutateResponseHeaders(response_headers, &request_headers, config_, "",
                                                  connection_.stream_info_, node_id_);

  EXPECT_EQ(3UL, response_headers.size()) << response_headers;
  EXPECT_EQ("upgrade", response_headers.get_("connection"));
  EXPECT_EQ("bar", response_headers.get_("upgrade"));
  EXPECT_EQ("101", response_headers.get_(":status"));
}

// Make sure we don't add a content-length header on Upgrade responses.
TEST_F(ConnectionManagerUtilityTest, DoNotAddConnectionLengthForWebSocket101Responses) {
  TestRequestHeaderMapImpl request_headers{{"connection", "UpGrAdE"}, {"upgrade", "foo"}};
  TestResponseHeaderMapImpl response_headers{
      {":status", "101"}, {"connection", "upgrade"}, {"upgrade", "bar"}};
  EXPECT_TRUE(Utility::isUpgrade(request_headers));
  EXPECT_TRUE(Utility::isUpgrade(response_headers));
  ConnectionManagerUtility::mutateResponseHeaders(response_headers, &request_headers, config_, "",
                                                  connection_.stream_info_, node_id_);

  EXPECT_EQ(3UL, response_headers.size()) << response_headers;
  EXPECT_EQ("upgrade", response_headers.get_("connection"));
  EXPECT_EQ("bar", response_headers.get_("upgrade"));
  EXPECT_EQ("101", response_headers.get_(":status"));
}

TEST_F(ConnectionManagerUtilityTest, ClearUpgradeHeadersForNonUpgradeRequests) {
  // Test clearing non-upgrade request and response headers
  {
    TestRequestHeaderMapImpl request_headers{{"x-request-id", "request-id"}};
    TestResponseHeaderMapImpl response_headers{
        {"connection", "foo"}, {"transfer-encoding", "bar"}, {"custom_header", "custom_value"}};
    EXPECT_FALSE(Utility::isUpgrade(request_headers));
    EXPECT_FALSE(Utility::isUpgrade(response_headers));
    ConnectionManagerUtility::mutateResponseHeaders(response_headers, &request_headers, config_, "",
                                                    connection_.stream_info_, node_id_);

    EXPECT_EQ(1UL, response_headers.size()) << response_headers;
    EXPECT_EQ("custom_value", response_headers.get_("custom_header"));
  }

  // Test with the request headers not valid upgrade headers
  {
    TestRequestHeaderMapImpl request_headers{{"upgrade", "foo"}};
    TestResponseHeaderMapImpl response_headers{{"connection", "upgrade"},
                                               {"transfer-encoding", "eep"},
                                               {"upgrade", "foo"},
                                               {"custom_header", "custom_value"}};
    EXPECT_FALSE(Utility::isUpgrade(request_headers));
    EXPECT_TRUE(Utility::isUpgrade(response_headers));
    ConnectionManagerUtility::mutateResponseHeaders(response_headers, &request_headers, config_, "",
                                                    connection_.stream_info_, node_id_);

    EXPECT_EQ(1UL, response_headers.size()) << response_headers;
    EXPECT_EQ("custom_value", response_headers.get_("custom_header"));
  }

  // Test with the response headers not valid upgrade headers
  {
    TestRequestHeaderMapImpl request_headers{{"connection", "UpGrAdE"}, {"upgrade", "foo"}};
    TestResponseHeaderMapImpl response_headers{{"transfer-encoding", "foo"}, {"upgrade", "bar"}};
    EXPECT_TRUE(Utility::isUpgrade(request_headers));
    EXPECT_FALSE(Utility::isUpgrade(response_headers));
    ConnectionManagerUtility::mutateResponseHeaders(response_headers, &request_headers, config_, "",
                                                    connection_.stream_info_, node_id_);

    EXPECT_EQ(0UL, response_headers.size()) << response_headers;
  }
}

// Test that we correctly return x-request-id if we were requested to force a trace.
TEST_F(ConnectionManagerUtilityTest, MutateResponseHeadersReturnXRequestId) {
  TestResponseHeaderMapImpl response_headers;
  TestRequestHeaderMapImpl request_headers{{"x-request-id", "request-id"},
                                           {"x-envoy-force-trace", "true"}};

  EXPECT_CALL(*request_id_extension_,
              setInResponse(testing::Ref(response_headers), testing::Ref(request_headers)));
  ConnectionManagerUtility::mutateResponseHeaders(response_headers, &request_headers, config_, "",
                                                  connection_.stream_info_, node_id_);
  EXPECT_EQ("request-id", response_headers.get_("x-request-id"));
}

// Test that we do not return x-request-id if we were not requested to force a trace.
TEST_F(ConnectionManagerUtilityTest, SkipMutateResponseHeadersReturnXRequestId) {
  TestResponseHeaderMapImpl response_headers;
  TestRequestHeaderMapImpl request_headers{{"x-request-id", "request-id"}};

  EXPECT_CALL(*request_id_extension_,
              setInResponse(testing::Ref(response_headers), testing::Ref(request_headers)))
      .Times(0);
  ConnectionManagerUtility::mutateResponseHeaders(response_headers, &request_headers, config_, "",
                                                  connection_.stream_info_, node_id_);
  EXPECT_EQ("", response_headers.get_("x-request-id"));
}

// Test that we do return x-request-id if we were asked to always return it even if trace is not
// forced.
TEST_F(ConnectionManagerUtilityTest, AlwaysMutateResponseHeadersReturnXRequestId) {
  TestResponseHeaderMapImpl response_headers;
  TestRequestHeaderMapImpl request_headers{{"x-request-id", "request-id"}};

  EXPECT_CALL(*request_id_extension_,
              setInResponse(testing::Ref(response_headers), testing::Ref(request_headers)));
  ON_CALL(config_, alwaysSetRequestIdInResponse()).WillByDefault(Return(true));
  ConnectionManagerUtility::mutateResponseHeaders(response_headers, &request_headers, config_, "",
                                                  connection_.stream_info_, node_id_);
  EXPECT_EQ("request-id", response_headers.get_("x-request-id"));
}

// Test full sanitization of x-forwarded-client-cert.
TEST_F(ConnectionManagerUtilityTest, MtlsSanitizeClientCert) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::Sanitize));
  std::vector<Http::ClientCertDetailsType> details;
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers{{"x-forwarded-client-cert", "By=test;URI=abc;DNS=example.com"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_FALSE(headers.has("x-forwarded-client-cert"));
}

// Test that we sanitize and set x-forwarded-client-cert.
TEST_F(ConnectionManagerUtilityTest, MtlsForwardOnlyClientCert) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::ForwardOnly));
  std::vector<Http::ClientCertDetailsType> details;
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers{
      {"x-forwarded-client-cert", "By=test://foo.com/fe;URI=test://bar.com/be;DNS=example.com"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_TRUE(headers.has("x-forwarded-client-cert"));
  EXPECT_EQ("By=test://foo.com/fe;URI=test://bar.com/be;DNS=example.com",
            headers.get_("x-forwarded-client-cert"));
}

// The server (local) identity is test://foo.com/be and http://backend.foo.com. The client does not
// set XFCC.
TEST_F(ConnectionManagerUtilityTest, MtlsSetForwardClientCert) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  const std::vector<std::string> local_uri_sans{"test://foo.com/be", "http://backend.foo.com"};
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(local_uri_sans));
  std::string expected_sha("abcdefg");
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(expected_sha));
  const std::vector<std::string> peer_uri_sans{"test://foo.com/fe", "http://frontend.foo.com"};
  EXPECT_CALL(*ssl, uriSanPeerCertificate()).WillRepeatedly(Return(peer_uri_sans));
  std::string expected_pem("%3D%3Dabc%0Ade%3D");
  EXPECT_CALL(*ssl, urlEncodedPemEncodedPeerCertificate()).WillOnce(ReturnRef(expected_pem));
  std::string expected_chain_pem(expected_pem + "%3D%3Dlmn%0Aop%3D");
  EXPECT_CALL(*ssl, urlEncodedPemEncodedPeerCertificateChain())
      .WillOnce(ReturnRef(expected_chain_pem));
  std::vector<std::string> expected_dns = {"www.example.com"};
  EXPECT_CALL(*ssl, dnsSansPeerCertificate()).WillOnce(Return(expected_dns));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::AppendForward));
  std::vector<Http::ClientCertDetailsType> details = std::vector<Http::ClientCertDetailsType>();
  details.push_back(Http::ClientCertDetailsType::URI);
  details.push_back(Http::ClientCertDetailsType::Cert);
  details.push_back(Http::ClientCertDetailsType::Chain);
  details.push_back(Http::ClientCertDetailsType::DNS);
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers;

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_TRUE(headers.has("x-forwarded-client-cert"));
  EXPECT_EQ("By=test://foo.com/be;By=http://backend.foo.com;"
            "Hash=abcdefg;"
            "URI=test://foo.com/fe;URI=http://frontend.foo.com;"
            "Cert=\"%3D%3Dabc%0Ade%3D\";"
            "Chain=\"%3D%3Dabc%0Ade%3D%3D%3Dlmn%0Aop%3D\";"
            "DNS=www.example.com",
            headers.get_("x-forwarded-client-cert"));
}

// This test assumes the following scenario:
// The client identity is test://foo.com/fe and http://frontend.foo.com,
// and the server (local) identity is test://foo.com/be and http://backend.frontend.com.
// The client also sends the XFCC header with the authentication result of the previous hop.
TEST_F(ConnectionManagerUtilityTest, MtlsAppendForwardClientCert) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  const std::vector<std::string> local_uri_sans{"test://foo.com/be", "http://backend.foo.com"};
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(local_uri_sans));
  std::string expected_sha("abcdefg");
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(expected_sha));
  const std::vector<std::string> peer_uri_sans{"test://foo.com/fe", "http://frontend.foo.com"};
  EXPECT_CALL(*ssl, uriSanPeerCertificate()).WillRepeatedly(Return(peer_uri_sans));
  std::string expected_pem("%3D%3Dabc%0Ade%3D");
  EXPECT_CALL(*ssl, urlEncodedPemEncodedPeerCertificate()).WillOnce(ReturnRef(expected_pem));
  std::string expected_chain_pem(expected_pem + "%3D%3Dlmn%0Aop%3D");
  EXPECT_CALL(*ssl, urlEncodedPemEncodedPeerCertificateChain())
      .WillOnce(ReturnRef(expected_chain_pem));
  std::vector<std::string> expected_dns = {"www.example.com"};
  EXPECT_CALL(*ssl, dnsSansPeerCertificate()).WillOnce(Return(expected_dns));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::AppendForward));
  std::vector<Http::ClientCertDetailsType> details = std::vector<Http::ClientCertDetailsType>();
  details.push_back(Http::ClientCertDetailsType::URI);
  details.push_back(Http::ClientCertDetailsType::Cert);
  details.push_back(Http::ClientCertDetailsType::Chain);
  details.push_back(Http::ClientCertDetailsType::DNS);
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers{{"x-forwarded-client-cert",
                                    "By=test://foo.com/fe;By=http://frontend.foo.com;"
                                    "URI=test://bar.com/be;"
                                    "DNS=test.com;DNS=test.com"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_TRUE(headers.has("x-forwarded-client-cert"));
  EXPECT_EQ(
      "By=test://foo.com/fe;By=http://frontend.foo.com;URI=test://bar.com/"
      "be;DNS=test.com;DNS=test.com,"
      "By=test://foo.com/be;By=http://backend.foo.com;Hash=abcdefg;URI=test://foo.com/fe;URI=http:/"
      "/frontend.foo.com;"
      "Cert=\"%3D%3Dabc%0Ade%3D\";Chain=\"%3D%3Dabc%0Ade%3D%3D%3Dlmn%0Aop%3D\";DNS=www.example.com",
      headers.get_("x-forwarded-client-cert"));
}

// This test assumes the following scenario:
// The client identity is foo.com/fe, and the server (local) identity is foo.com/be. The client
// also sends the XFCC header with the authentication result of the previous hop, (bar.com/be
// calling foo.com/fe).
TEST_F(ConnectionManagerUtilityTest, MtlsAppendForwardClientCertLocalSanEmpty) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(std::vector<std::string>()));
  std::string expected_sha("abcdefg");
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(expected_sha));
  const std::vector<std::string> peer_uri_sans{"test://foo.com/fe"};
  EXPECT_CALL(*ssl, uriSanPeerCertificate()).WillRepeatedly(Return(peer_uri_sans));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::AppendForward));
  std::vector<Http::ClientCertDetailsType> details = std::vector<Http::ClientCertDetailsType>();
  details.push_back(Http::ClientCertDetailsType::URI);
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers{
      {"x-forwarded-client-cert", "By=test://foo.com/fe;Hash=xyz;URI=test://bar.com/be"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_TRUE(headers.has("x-forwarded-client-cert"));
  EXPECT_EQ("By=test://foo.com/fe;Hash=xyz;URI=test://bar.com/be,"
            "Hash=abcdefg;URI=test://foo.com/fe",
            headers.get_("x-forwarded-client-cert"));
}

// This test assumes the following scenario:
// The client identity is test://foo.com/fe and http://frontend.foo.com, and the server
// (local) identity is test://foo.com/be and http://backend.foo.com. The client
// also sends the XFCC header with the authentication result of the previous hop.
TEST_F(ConnectionManagerUtilityTest, MtlsSanitizeSetClientCert) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  const std::vector<std::string> local_uri_sans{"test://foo.com/be", "http://backend.foo.com"};
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(local_uri_sans));
  std::string expected_sha("abcdefg");
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(expected_sha));
  std::string peer_subject("/C=US/ST=CA/L=San Francisco/OU=Lyft/CN=test.lyft.com");
  EXPECT_CALL(*ssl, subjectPeerCertificate()).WillOnce(ReturnRef(peer_subject));
  const std::vector<std::string> peer_uri_sans{"test://foo.com/fe", "http://frontend.foo.com"};
  EXPECT_CALL(*ssl, uriSanPeerCertificate()).WillRepeatedly(Return(peer_uri_sans));
  std::string expected_pem("abcde=");
  EXPECT_CALL(*ssl, urlEncodedPemEncodedPeerCertificate()).WillOnce(ReturnRef(expected_pem));
  std::string expected_chain_pem(expected_pem + "lmnop=");
  EXPECT_CALL(*ssl, urlEncodedPemEncodedPeerCertificateChain())
      .WillOnce(ReturnRef(expected_chain_pem));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::SanitizeSet));
  std::vector<Http::ClientCertDetailsType> details = std::vector<Http::ClientCertDetailsType>();
  details.push_back(Http::ClientCertDetailsType::Subject);
  details.push_back(Http::ClientCertDetailsType::URI);
  details.push_back(Http::ClientCertDetailsType::Cert);
  details.push_back(Http::ClientCertDetailsType::Chain);
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers{
      {"x-forwarded-client-cert", "By=test://foo.com/fe;URI=test://bar.com/be"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_TRUE(headers.has("x-forwarded-client-cert"));
  EXPECT_EQ(
      "By=test://foo.com/be;By=http://backend.foo.com;Hash=abcdefg;Subject=\"/C=US/ST=CA/L=San "
      "Francisco/OU=Lyft/CN=test.lyft.com\";URI=test://foo.com/fe;URI=http://frontend.foo.com;"
      "Cert=\"abcde=\";Chain=\"abcde=lmnop=\"",
      headers.get_("x-forwarded-client-cert"));
}

// Verify the Issuer of the client cert is forwarded in the XFCC header when requested.
TEST_F(ConnectionManagerUtilityTest, MtlsSanitizeSetClientCertWithIssuer) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  const std::vector<std::string> local_uri_sans{"test://foo.com/be"};
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(local_uri_sans));
  std::string expected_sha("abcdefg");
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(expected_sha));
  std::string peer_subject("/C=US/ST=CA/L=San Francisco/OU=Lyft/CN=test.lyft.com");
  EXPECT_CALL(*ssl, subjectPeerCertificate()).WillOnce(ReturnRef(peer_subject));
  std::string peer_issuer("/C=US/ST=CA/L=San Francisco/OU=Lyft/CN=Test CA");
  EXPECT_CALL(*ssl, issuerPeerCertificate()).WillOnce(ReturnRef(peer_issuer));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::SanitizeSet));
  std::vector<Http::ClientCertDetailsType> details = {Http::ClientCertDetailsType::Subject,
                                                      Http::ClientCertDetailsType::Issuer};
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers;

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_TRUE(headers.has("x-forwarded-client-cert"));
  EXPECT_EQ("By=test://foo.com/be;Hash=abcdefg;Subject=\"/C=US/ST=CA/L=San "
            "Francisco/OU=Lyft/CN=test.lyft.com\";Issuer=\"/C=US/ST=CA/L=San "
            "Francisco/OU=Lyft/CN=Test CA\"",
            headers.get_("x-forwarded-client-cert"));
}

// This test assumes the following scenario:
// The client identity is foo.com/fe, and the server (local) identity is foo.com/be. The client
// also sends the XFCC header with the authentication result of the previous hop, (bar.com/be
// calling foo.com/fe).
TEST_F(ConnectionManagerUtilityTest, MtlsSanitizeSetClientCertPeerSanEmpty) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  const std::vector<std::string> local_uri_sans{"test://foo.com/be"};
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(local_uri_sans));
  std::string expected_sha("abcdefg");
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(expected_sha));
  std::string peer_subject = "/C=US/ST=CA/L=San Francisco/OU=Lyft/CN=test.lyft.com";
  EXPECT_CALL(*ssl, subjectPeerCertificate()).WillOnce(ReturnRef(peer_subject));
  EXPECT_CALL(*ssl, uriSanPeerCertificate()).WillRepeatedly(Return(std::vector<std::string>()));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::SanitizeSet));
  std::vector<Http::ClientCertDetailsType> details = std::vector<Http::ClientCertDetailsType>();
  details.push_back(Http::ClientCertDetailsType::Subject);
  details.push_back(Http::ClientCertDetailsType::URI);
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers{
      {"x-forwarded-client-cert", "By=test://foo.com/fe;URI=test://bar.com/be"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_TRUE(headers.has("x-forwarded-client-cert"));
  EXPECT_EQ("By=test://foo.com/be;Hash=abcdefg;Subject=\"/C=US/ST=CA/L=San "
            "Francisco/OU=Lyft/CN=test.lyft.com\";URI=",
            headers.get_("x-forwarded-client-cert"));
}

// forward_only, append_forward and sanitize_set are only effective in mTLS connection.
TEST_F(ConnectionManagerUtilityTest, TlsSanitizeClientCertWhenForward) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(false));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::ForwardOnly));
  std::vector<Http::ClientCertDetailsType> details;
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers{{"x-forwarded-client-cert", "By=test;URI=abc"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_FALSE(headers.has("x-forwarded-client-cert"));
}

// always_forward_only works regardless whether the connection is TLS/mTLS.
TEST_F(ConnectionManagerUtilityTest, TlsAlwaysForwardOnlyClientCert) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(false));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::AlwaysForwardOnly));
  std::vector<Http::ClientCertDetailsType> details;
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers{
      {"x-forwarded-client-cert", "By=test://foo.com/fe;URI=test://bar.com/be"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_TRUE(headers.has("x-forwarded-client-cert"));
  EXPECT_EQ("By=test://foo.com/fe;URI=test://bar.com/be", headers.get_("x-forwarded-client-cert"));
}

// forward_only, append_forward and sanitize_set are only effective in mTLS connection.
TEST_F(ConnectionManagerUtilityTest, NonTlsSanitizeClientCertWhenForward) {
  ON_CALL(connection_, ssl()).WillByDefault(Return(nullptr));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::ForwardOnly));
  std::vector<Http::ClientCertDetailsType> details;
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers{{"x-forwarded-client-cert", "By=test;URI=abc"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_FALSE(headers.has("x-forwarded-client-cert"));
}

// always_forward_only works regardless whether the connection is TLS/mTLS.
TEST_F(ConnectionManagerUtilityTest, NonTlsAlwaysForwardClientCert) {
  ON_CALL(connection_, ssl()).WillByDefault(Return(nullptr));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::AlwaysForwardOnly));
  std::vector<Http::ClientCertDetailsType> details;
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers{
      {"x-forwarded-client-cert", "By=test://foo.com/fe;URI=test://bar.com/be"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_TRUE(headers.has("x-forwarded-client-cert"));
  EXPECT_EQ("By=test://foo.com/fe;URI=test://bar.com/be", headers.get_("x-forwarded-client-cert"));
}

// Test that forward_client_cert_matcher takes priority over static forward_client_cert_details.
// When the matcher matches, it should use the matched action's config instead of the static config.
TEST_F(ConnectionManagerUtilityTest, ForwardClientCertMatcherTakesPriority) {
  // Set up mTLS connection.
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  const std::vector<std::string> local_uri_sans{"test://foo.com/be"};
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(local_uri_sans));
  std::string expected_sha("abcdefg");
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(expected_sha));
  const std::vector<std::string> peer_uri_sans{"test://foo.com/fe"};
  EXPECT_CALL(*ssl, uriSanPeerCertificate()).WillRepeatedly(Return(peer_uri_sans));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));

  // Set static config to SANITIZE - this should be overridden by the matcher.
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::Sanitize));
  std::vector<Http::ClientCertDetailsType> static_details;
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(static_details));

  // Create a matcher that always returns APPEND_FORWARD with URI details.
  // Use on_no_match so it always matches.
  const std::string matcher_yaml = R"EOF(
on_no_match:
  action:
    name: forward_client_cert
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.ForwardClientCertConfig
      forward_client_cert_details: APPEND_FORWARD
      set_current_client_cert_details:
        uri: true
  )EOF";

  xds::type::matcher::v3::Matcher matcher_config;
  TestUtility::loadFromYaml(matcher_yaml, matcher_config);

  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  forward_client_cert_matcher_ =
      Extensions::NetworkFilters::HttpConnectionManager::createForwardClientCertMatcher(
          matcher_config, server_factory_context)
          .value();
  ON_CALL(Const(config_), forwardClientCertMatcher())
      .WillByDefault(ReturnRef(forward_client_cert_matcher_));

  // The client sends an existing XFCC header - with APPEND_FORWARD it should be appended to.
  TestRequestHeaderMapImpl headers{{"x-forwarded-client-cert", "By=test://bar.com/fe"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_TRUE(headers.has("x-forwarded-client-cert"));
  // If the static SANITIZE config was used, the header would be removed.
  // Instead, we expect APPEND_FORWARD behavior from the matcher - the original header
  // should be preserved and the new cert info appended.
  EXPECT_EQ("By=test://bar.com/fe,"
            "By=test://foo.com/be;Hash=abcdefg;URI=test://foo.com/fe",
            headers.get_("x-forwarded-client-cert"));
}

// Test that when forward_client_cert_matcher is configured but doesn't match,
// the static forward_client_cert_details config is used as fallback.
TEST_F(ConnectionManagerUtilityTest, ForwardClientCertMatcherFallbackToStatic) {
  // Set up mTLS connection.
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  const std::vector<std::string> local_uri_sans{"test://foo.com/be"};
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(local_uri_sans));
  std::string expected_sha("abcdefg");
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(expected_sha));
  const std::vector<std::string> peer_uri_sans{"test://foo.com/fe"};
  EXPECT_CALL(*ssl, uriSanPeerCertificate()).WillRepeatedly(Return(peer_uri_sans));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));

  // Set static config to SANITIZE_SET.
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::SanitizeSet));
  std::vector<Http::ClientCertDetailsType> static_details = {Http::ClientCertDetailsType::URI};
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(static_details));

  // Create a matcher that only matches path prefix /mtls - our request won't match.
  const std::string matcher_yaml = R"EOF(
matcher_list:
  matchers:
  - predicate:
      single_predicate:
        input:
          name: envoy.matching.inputs.request_headers
          typed_config:
            "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
            header_name: ":path"
        value_match:
          prefix: "/mtls"
    on_match:
      action:
        name: forward_client_cert
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.ForwardClientCertConfig
          forward_client_cert_details: FORWARD_ONLY
  )EOF";

  xds::type::matcher::v3::Matcher matcher_config;
  TestUtility::loadFromYaml(matcher_yaml, matcher_config);

  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  forward_client_cert_matcher_ =
      Extensions::NetworkFilters::HttpConnectionManager::createForwardClientCertMatcher(
          matcher_config, server_factory_context)
          .value();
  ON_CALL(Const(config_), forwardClientCertMatcher())
      .WillByDefault(ReturnRef(forward_client_cert_matcher_));

  // Request with path /api - won't match the /mtls prefix.
  TestRequestHeaderMapImpl headers{{":path", "/api"},
                                   {"x-forwarded-client-cert", "By=test://bar.com/fe"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_TRUE(headers.has("x-forwarded-client-cert"));
  // Since the matcher didn't match, fallback to static SANITIZE_SET - the header should be
  // replaced with the new cert info (not appended).
  EXPECT_EQ("By=test://foo.com/be;Hash=abcdefg;URI=test://foo.com/fe",
            headers.get_("x-forwarded-client-cert"));
}

TEST_F(ConnectionManagerUtilityTest, ForwardClientCertMatcherRejectsKeepMatching) {
  const std::string matcher_yaml = R"EOF(
matcher_list:
  matchers:
  - predicate:
      single_predicate:
        input:
          name: envoy.matching.inputs.request_headers
          typed_config:
            "@type": type.googleapis.com/envoy.type.matcher.v3.HttpRequestHeaderMatchInput
            header_name: ":path"
        value_match:
          prefix: "/mtls"
    on_match:
      keep_matching: true
      action:
        name: forward_client_cert
        typed_config:
          "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.ForwardClientCertConfig
          forward_client_cert_details: FORWARD_ONLY
  )EOF";

  xds::type::matcher::v3::Matcher matcher_config;
  TestUtility::loadFromYaml(matcher_yaml, matcher_config);

  NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  auto matcher_or_error =
      Extensions::NetworkFilters::HttpConnectionManager::createForwardClientCertMatcher(
          matcher_config, server_factory_context);
  EXPECT_FALSE(matcher_or_error.ok());
  EXPECT_EQ(matcher_or_error.status().code(), absl::StatusCode::kInvalidArgument);
  EXPECT_THAT(matcher_or_error.status().message(),
              testing::HasSubstr("keep_matching is not supported in this context"));
}

// JSON format: SanitizeSet produces a JSON array with one object.
TEST_F(ConnectionManagerUtilityTest, MtlsSanitizeSetClientCertJsonFormat) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  const std::vector<std::string> local_uri_sans{"test://foo.com/be", "http://backend.foo.com"};
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(local_uri_sans));
  std::string expected_sha("abcdefg");
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(expected_sha));
  std::string peer_subject("/C=US/ST=CA/L=San Francisco/OU=Lyft/CN=test.lyft.com");
  EXPECT_CALL(*ssl, subjectPeerCertificate()).WillOnce(ReturnRef(peer_subject));
  const std::vector<std::string> peer_uri_sans{"test://foo.com/fe", "http://frontend.foo.com"};
  EXPECT_CALL(*ssl, uriSanPeerCertificate()).WillRepeatedly(Return(peer_uri_sans));
  std::vector<std::string> expected_dns = {"www.example.com"};
  EXPECT_CALL(*ssl, dnsSansPeerCertificate()).WillOnce(Return(expected_dns));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::SanitizeSet));
  ON_CALL(config_, clientCertFormat()).WillByDefault(Return(Http::ClientCertFormat::Json));
  std::vector<Http::ClientCertDetailsType> details = {Http::ClientCertDetailsType::Subject,
                                                      Http::ClientCertDetailsType::URI,
                                                      Http::ClientCertDetailsType::DNS};
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  // Existing header should be replaced.
  TestRequestHeaderMapImpl headers{
      {"x-forwarded-client-cert", "By=test://old.com;URI=test://old.com"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ(R"([{"by":["test://foo.com/be","http://backend.foo.com"],"hash":"abcdefg",)"
            R"("subject":"/C=US/ST=CA/L=San Francisco/OU=Lyft/CN=test.lyft.com",)"
            R"("uri":["test://foo.com/fe","http://frontend.foo.com"],"dns":["www.example.com"]}])",
            headers.get_("x-forwarded-client-cert"));
}

// JSON format: the Issuer of the client cert is forwarded as the "issuer" field.
TEST_F(ConnectionManagerUtilityTest, MtlsSanitizeSetClientCertJsonFormatWithIssuer) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  const std::vector<std::string> local_uri_sans{"test://foo.com/be"};
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(local_uri_sans));
  std::string expected_sha("abcdefg");
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(expected_sha));
  std::string peer_subject("/C=US/ST=CA/L=San Francisco/OU=Lyft/CN=test.lyft.com");
  EXPECT_CALL(*ssl, subjectPeerCertificate()).WillOnce(ReturnRef(peer_subject));
  std::string peer_issuer("/C=US/ST=CA/L=San Francisco/OU=Lyft/CN=Test CA");
  EXPECT_CALL(*ssl, issuerPeerCertificate()).WillOnce(ReturnRef(peer_issuer));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::SanitizeSet));
  ON_CALL(config_, clientCertFormat()).WillByDefault(Return(Http::ClientCertFormat::Json));
  std::vector<Http::ClientCertDetailsType> details = {Http::ClientCertDetailsType::Subject,
                                                      Http::ClientCertDetailsType::Issuer};
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers;

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ(R"([{"by":["test://foo.com/be"],"hash":"abcdefg",)"
            R"("subject":"/C=US/ST=CA/L=San Francisco/OU=Lyft/CN=test.lyft.com",)"
            R"("issuer":"/C=US/ST=CA/L=San Francisco/OU=Lyft/CN=Test CA"}])",
            headers.get_("x-forwarded-client-cert"));
}

// JSON format: AppendForward with no existing header starts a new JSON array.
TEST_F(ConnectionManagerUtilityTest, MtlsAppendForwardClientCertJsonNoExisting) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  const std::vector<std::string> local_uri_sans{"test://foo.com/be"};
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(local_uri_sans));
  std::string expected_sha("abcdefg");
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(expected_sha));
  const std::vector<std::string> peer_uri_sans{"test://foo.com/fe"};
  EXPECT_CALL(*ssl, uriSanPeerCertificate()).WillRepeatedly(Return(peer_uri_sans));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::AppendForward));
  ON_CALL(config_, clientCertFormat()).WillByDefault(Return(Http::ClientCertFormat::Json));
  std::vector<Http::ClientCertDetailsType> details = {Http::ClientCertDetailsType::URI};
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers;

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ(R"([{"by":["test://foo.com/be"],"hash":"abcdefg","uri":["test://foo.com/fe"]}])",
            headers.get_("x-forwarded-client-cert"));
}

// JSON format: AppendForward with an existing JSON array appends a new object into the array.
TEST_F(ConnectionManagerUtilityTest, MtlsAppendForwardClientCertJsonExistingJson) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  const std::vector<std::string> local_uri_sans{"test://foo.com/be"};
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(local_uri_sans));
  std::string expected_sha("abcdefg");
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(expected_sha));
  const std::vector<std::string> peer_uri_sans{"test://foo.com/fe"};
  EXPECT_CALL(*ssl, uriSanPeerCertificate()).WillRepeatedly(Return(peer_uri_sans));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::AppendForward));
  // Configured format doesn't matter when existing header is JSON.
  ON_CALL(config_, clientCertFormat()).WillByDefault(Return(Http::ClientCertFormat::Text));
  std::vector<Http::ClientCertDetailsType> details = {Http::ClientCertDetailsType::URI};
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  // Existing value is a JSON array — auto-detected by [...]
  TestRequestHeaderMapImpl headers{
      {"x-forwarded-client-cert",
       R"([{"by":["test://bar.com/fe"],"hash":"xyz","uri":["test://bar.com/be"]}])"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ(R"([{"by":["test://bar.com/fe"],"hash":"xyz","uri":["test://bar.com/be"]},)"
            R"({"by":["test://foo.com/be"],"hash":"abcdefg","uri":["test://foo.com/fe"]}])",
            headers.get_("x-forwarded-client-cert"));
}

// JSON format: AppendForward with an existing text header appends as text (auto-detection).
TEST_F(ConnectionManagerUtilityTest, MtlsAppendForwardClientCertJsonExistingText) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  const std::vector<std::string> local_uri_sans{"test://foo.com/be"};
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(local_uri_sans));
  std::string expected_sha("abcdefg");
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(expected_sha));
  const std::vector<std::string> peer_uri_sans{"test://foo.com/fe"};
  EXPECT_CALL(*ssl, uriSanPeerCertificate()).WillRepeatedly(Return(peer_uri_sans));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::AppendForward));
  // Configured format is JSON, but existing header is text — should use text.
  ON_CALL(config_, clientCertFormat()).WillByDefault(Return(Http::ClientCertFormat::Json));
  std::vector<Http::ClientCertDetailsType> details = {Http::ClientCertDetailsType::URI};
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers{
      {"x-forwarded-client-cert", "By=test://bar.com/fe;Hash=xyz;URI=test://bar.com/be"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  // Auto-detected as text, so uses text append with ',' delimiter.
  EXPECT_EQ("By=test://bar.com/fe;Hash=xyz;URI=test://bar.com/be,"
            "By=test://foo.com/be;Hash=abcdefg;URI=test://foo.com/fe",
            headers.get_("x-forwarded-client-cert"));
}

// JSON format: Values containing reserved JSON characters (quotes, backslashes) are escaped
// by the JSON streamer, and the output contains no characters invalid in HTTP header values.
TEST_F(ConnectionManagerUtilityTest, MtlsSanitizeSetClientCertJsonEscaping) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  const std::vector<std::string> local_uri_sans{"test://foo.com/be"};
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(local_uri_sans));
  // Hash with backslashes and quotes.
  std::string expected_sha(R"(abc"def\ghi)");
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(expected_sha));
  // Subject with quotes, backslashes, and other special characters.
  std::string peer_subject(R"(/CN="test\server"/O=Org)");
  EXPECT_CALL(*ssl, subjectPeerCertificate()).WillOnce(ReturnRef(peer_subject));
  const std::vector<std::string> peer_uri_sans{R"(spiffe://cluster.local/ns/"quoted")"};
  EXPECT_CALL(*ssl, uriSanPeerCertificate()).WillRepeatedly(Return(peer_uri_sans));
  std::vector<std::string> expected_dns = {R"(host"with"quotes.com)", R"(back\slash.com)"};
  EXPECT_CALL(*ssl, dnsSansPeerCertificate()).WillOnce(Return(expected_dns));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::SanitizeSet));
  ON_CALL(config_, clientCertFormat()).WillByDefault(Return(Http::ClientCertFormat::Json));
  std::vector<Http::ClientCertDetailsType> details = {Http::ClientCertDetailsType::Subject,
                                                      Http::ClientCertDetailsType::URI,
                                                      Http::ClientCertDetailsType::DNS};
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers;

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  const std::string result = headers.get_("x-forwarded-client-cert");

  // Verify the JSON has properly escaped quotes and backslashes.
  EXPECT_EQ(R"([{"by":["test://foo.com/be"],"hash":"abc\"def\\ghi",)"
            R"("subject":"/CN=\"test\\server\"/O=Org",)"
            R"("uri":["spiffe://cluster.local/ns/\"quoted\""],)"
            R"("dns":["host\"with\"quotes.com","back\\slash.com"]}])",
            result);

  // Verify no characters invalid in HTTP header values (no \r, \n, \0).
  EXPECT_EQ(std::string::npos, result.find('\r'));
  EXPECT_EQ(std::string::npos, result.find('\n'));
  EXPECT_EQ(std::string::npos, result.find('\0'));
  // Verify all characters are visible ASCII or space (valid HTTP header value octets).
  for (char c : result) {
    EXPECT_TRUE((c >= 0x20 && c <= 0x7E) || c == '\t')
        << "Invalid header value character: 0x" << std::hex << static_cast<int>(c);
  }
}

// JSON format: Cert and chain values with special characters are properly escaped.
TEST_F(ConnectionManagerUtilityTest, MtlsSanitizeSetClientCertJsonCertEscaping) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  const std::vector<std::string> local_uri_sans{"test://foo.com/be"};
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(local_uri_sans));
  std::string expected_sha("abc");
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(expected_sha));
  // PEM with characters that need JSON escaping.
  std::string expected_pem(R"(MIIB"cert\data"==)");
  EXPECT_CALL(*ssl, pemEncodedPeerCertificate()).WillOnce(ReturnRef(expected_pem));
  // Raw PEM strings (not URL-encoded) — the JSON serializer handles escaping.
  const std::vector<std::string> expected_chain_pems{
      "-----BEGIN CERTIFICATE-----\nMIIB\"leaf\"\n-----END CERTIFICATE-----\n",
      "-----BEGIN CERTIFICATE-----\nMIIB\\intermediate\n-----END CERTIFICATE-----\n"};
  EXPECT_CALL(*ssl, pemEncodedPeerCertificateChain()).WillOnce(Return(expected_chain_pems));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::SanitizeSet));
  ON_CALL(config_, clientCertFormat()).WillByDefault(Return(Http::ClientCertFormat::Json));
  std::vector<Http::ClientCertDetailsType> details = {Http::ClientCertDetailsType::Cert,
                                                      Http::ClientCertDetailsType::Chain};
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers;

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ(R"([{"by":["test://foo.com/be"],"hash":"abc",)"
            R"("cert":"MIIB\"cert\\data\"==",)"
            R"("chain":["-----BEGIN CERTIFICATE-----\nMIIB\"leaf\"\n-----END CERTIFICATE-----\n",)"
            R"("-----BEGIN CERTIFICATE-----\nMIIB\\intermediate\n-----END CERTIFICATE-----\n"]}])",
            headers.get_("x-forwarded-client-cert"));
}

// JSON format: Verify that JSON escaping makes a roundtrip correctly by parsing the output and
// comparing parsed values byte-for-byte with the original inputs. Uses AppendForward with an
// existing JSON header to also verify that the append produces valid JSON.
TEST_F(ConnectionManagerUtilityTest, MtlsSanitizeSetClientCertJsonRoundtrip) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  // URIs with special characters, including unprintable/control and high ASCII values.
  const std::vector<std::string> local_uri_sans{
      std::string("spiffe://cluster.local/ns/\"quoted\"/sa/back\\slash\x01\x7f")};
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(local_uri_sans));
  std::string expected_sha("abc\"def\\ghi");
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(expected_sha));
  // Subject with quotes, backslashes, null byte, and control characters.
  std::string peer_subject;
  peer_subject = "/CN=\"test\\server\"/O=Org";
  peer_subject.push_back('\x00');
  peer_subject += "with\x1fnull";
  EXPECT_CALL(*ssl, subjectPeerCertificate()).WillOnce(ReturnRef(peer_subject));
  const std::vector<std::string> peer_uri_sans{
      std::string("spiffe://cluster.local/ns/\x01\x1f\x7f")};
  EXPECT_CALL(*ssl, uriSanPeerCertificate()).WillRepeatedly(Return(peer_uri_sans));
  std::vector<std::string> expected_dns = {std::string("host\x02with\x03ctrl.com"),
                                           std::string("mal\xc0\xfficious.com"), "back\\slash.com"};
  EXPECT_CALL(*ssl, dnsSansPeerCertificate()).WillOnce(Return(expected_dns));
  // Cert PEM with quotes, backslashes, and newlines.
  std::string expected_pem(
      "-----BEGIN CERTIFICATE-----\nMIIB\"cert\\data\"\n-----END CERTIFICATE-----\n");
  EXPECT_CALL(*ssl, pemEncodedPeerCertificate()).WillOnce(ReturnRef(expected_pem));
  // Chain with raw PEM strings containing special characters.
  const std::vector<std::string> expected_chain_pems{
      "-----BEGIN CERTIFICATE-----\nMIIB\"leaf\"\n-----END CERTIFICATE-----\n",
      "-----BEGIN CERTIFICATE-----\nMIIB\\intermediate\n-----END CERTIFICATE-----\n"};
  EXPECT_CALL(*ssl, pemEncodedPeerCertificateChain()).WillOnce(Return(expected_chain_pems));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::AppendForward));
  ON_CALL(config_, clientCertFormat()).WillByDefault(Return(Http::ClientCertFormat::Json));
  std::vector<Http::ClientCertDetailsType> details = {
      Http::ClientCertDetailsType::Subject, Http::ClientCertDetailsType::URI,
      Http::ClientCertDetailsType::DNS, Http::ClientCertDetailsType::Cert,
      Http::ClientCertDetailsType::Chain};
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  // Existing JSON array with one object — the append should splice a new object into the array.
  const std::string existing_by = "test://existing.com/be";
  const std::string existing_hash = "existinghash";
  const std::string existing_uri = "test://existing.com/fe";
  TestRequestHeaderMapImpl headers{
      {"x-forwarded-client-cert", R"([{"by":[")" + existing_by + R"("],"hash":")" + existing_hash +
                                      R"(","uri":[")" + existing_uri + R"("]}])"}};

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  const std::string result = headers.get_("x-forwarded-client-cert");

  // Parse the JSON output — this verifies the result is valid JSON, including after the append.
  auto json_or = Json::Factory::loadFromString(result);
  ASSERT_OK(json_or);
  auto array = json_or.value()->asObjectArray();
  ASSERT_OK(array);
  ASSERT_EQ(2, array.value().size());

  // Verify the existing (first) object survived the append intact.
  auto& first = array.value()[0];
  auto first_by = first->getStringArray("by");
  ASSERT_OK(first_by);
  ASSERT_EQ(1, first_by.value().size());
  EXPECT_EQ(existing_by, first_by.value()[0]);
  EXPECT_EQ(existing_hash, first->getString("hash").value());
  auto first_uri = first->getStringArray("uri");
  ASSERT_OK(first_uri);
  ASSERT_EQ(1, first_uri.value().size());
  EXPECT_EQ(existing_uri, first_uri.value()[0]);

  // Verify the appended (second) object has all values byte-for-byte identical to inputs.
  auto& obj = array.value()[1];

  auto by = obj->getStringArray("by");
  ASSERT_OK(by);
  ASSERT_EQ(local_uri_sans.size(), by.value().size());
  for (size_t i = 0; i < local_uri_sans.size(); i++) {
    EXPECT_EQ(local_uri_sans[i], by.value()[i]);
  }

  auto hash = obj->getString("hash");
  ASSERT_THAT(hash, IsOkAndHolds(expected_sha));

  auto subject = obj->getString("subject");
  ASSERT_THAT(subject, IsOkAndHolds(peer_subject));

  auto uri = obj->getStringArray("uri");
  ASSERT_OK(uri);
  ASSERT_EQ(peer_uri_sans.size(), uri.value().size());
  for (size_t i = 0; i < peer_uri_sans.size(); i++) {
    EXPECT_EQ(peer_uri_sans[i], uri.value()[i]);
  }

  auto dns = obj->getStringArray("dns");
  ASSERT_OK(dns);
  ASSERT_EQ(expected_dns.size(), dns.value().size());
  // Control characters (< 0x80) roundtrip correctly: the JSON serializer escapes them as \u00XX
  // and the parser decodes them back to the same single byte.
  EXPECT_EQ(expected_dns[0], dns.value()[0]);
  // Bytes >= 0x80 do NOT roundtrip byte-for-byte. The JSON serializer escapes \xC0 as \u00c0, and
  // the JSON parser decodes U+00C0 as the UTF-8 two-byte sequence \xC3\x80. This is expected:
  // JSON is a UTF-8 format, and these raw bytes (from a malformed certificate violating the
  // IA5String spec) are interpreted as Unicode code points. The text format has the same issue in
  // the other direction — raw bytes > 0x80 are placed directly in the HTTP header value, which
  // violates the HTTP spec.
  EXPECT_EQ(std::string("mal\xc3\x80\xc3\xbficious.com"), dns.value()[1]);
  EXPECT_EQ(expected_dns[2], dns.value()[2]);

  auto cert = obj->getString("cert");
  ASSERT_THAT(cert, IsOkAndHolds(expected_pem));

  auto chain = obj->getStringArray("chain");
  ASSERT_OK(chain);
  ASSERT_EQ(expected_chain_pems.size(), chain.value().size());
  for (size_t i = 0; i < expected_chain_pems.size(); i++) {
    EXPECT_EQ(expected_chain_pems[i], chain.value()[i]);
  }
}

// JSON format: Empty optional fields are omitted from the JSON output.
TEST_F(ConnectionManagerUtilityTest, MtlsSanitizeSetClientCertJsonMinimal) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(std::vector<std::string>()));
  std::string empty_sha;
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(empty_sha));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::SanitizeSet));
  ON_CALL(config_, clientCertFormat()).WillByDefault(Return(Http::ClientCertFormat::Json));
  std::vector<Http::ClientCertDetailsType> details;
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers;

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  // No by, hash, or details — empty JSON object in array.
  EXPECT_EQ("[{}]", headers.get_("x-forwarded-client-cert"));
}

// JSON format: All detail fields requested but all data is empty — produces an empty JSON object.
TEST_F(ConnectionManagerUtilityTest, MtlsSanitizeSetClientCertJsonAllDetailsEmpty) {
  auto ssl = std::make_shared<NiceMock<Ssl::MockConnectionInfo>>();
  ON_CALL(*ssl, peerCertificatePresented()).WillByDefault(Return(true));
  EXPECT_CALL(*ssl, uriSanLocalCertificate()).WillOnce(Return(std::vector<std::string>()));
  std::string empty_sha;
  EXPECT_CALL(*ssl, sha256PeerCertificateDigest()).WillOnce(ReturnRef(empty_sha));
  std::string empty_cert;
  EXPECT_CALL(*ssl, pemEncodedPeerCertificate()).WillOnce(ReturnRef(empty_cert));
  EXPECT_CALL(*ssl, pemEncodedPeerCertificateChain())
      .WillOnce(Return(absl::Span<const std::string>()));
  std::string empty_subject;
  EXPECT_CALL(*ssl, subjectPeerCertificate()).WillOnce(ReturnRef(empty_subject));
  EXPECT_CALL(*ssl, uriSanPeerCertificate()).WillRepeatedly(Return(std::vector<std::string>()));
  EXPECT_CALL(*ssl, dnsSansPeerCertificate()).WillOnce(Return(std::vector<std::string>()));
  ON_CALL(connection_, ssl()).WillByDefault(Return(ssl));
  ON_CALL(config_, forwardClientCert())
      .WillByDefault(Return(Http::ForwardClientCertType::SanitizeSet));
  ON_CALL(config_, clientCertFormat()).WillByDefault(Return(Http::ClientCertFormat::Json));
  std::vector<Http::ClientCertDetailsType> details = {
      Http::ClientCertDetailsType::Cert, Http::ClientCertDetailsType::Chain,
      Http::ClientCertDetailsType::Subject, Http::ClientCertDetailsType::URI,
      Http::ClientCertDetailsType::DNS};
  ON_CALL(config_, setCurrentClientCertDetails()).WillByDefault(ReturnRef(details));
  TestRequestHeaderMapImpl headers;

  EXPECT_EQ((MutateRequestRet{"10.0.0.3:50000", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  // All fields are empty — by, hash, and all details omitted — produces empty JSON object.
  EXPECT_EQ("[{}]", headers.get_("x-forwarded-client-cert"));
}

// Sampling, global on.
TEST_F(ConnectionManagerUtilityTest, RandomSamplingWhenGlobalSet) {
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.random_sampling", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(true));
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.global_enabled", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(true));

  Http::TestRequestHeaderMapImpl request_headers{
      {"x-request-id", "125a4afb-6f55-44ba-ad80-413f09f48a28"}};
  EXPECT_CALL(*request_id_extension_,
              setTraceReason(testing::Ref(request_headers), Tracing::Reason::Sampling));
  callMutateRequestHeaders(request_headers, Protocol::Http2);

  EXPECT_EQ(Tracing::Reason::Sampling, request_id_extension_->getTraceReason(request_headers));
}

// Parent sampling is only allowed for requests that random sampling did not select and that pass
// overall sampling.
TEST_F(ConnectionManagerUtilityTest, ParentSamplingAllowedOnlyAfterRandomSamplingMiss) {
  struct TestCase {
    bool random_sampled;
    bool overall_sampled;
    Tracing::Reason expected_reason;
    bool expected_allowed;
  };
  const std::vector<TestCase> test_cases = {
      {true, true, Tracing::Reason::Sampling, false},
      {true, false, Tracing::Reason::NotTraceable, false},
      {false, true, Tracing::Reason::NotTraceable, true},
      {false, false, Tracing::Reason::NotTraceable, false},
  };
  for (const auto& test_case : test_cases) {
    EXPECT_CALL(runtime_.snapshot_,
                featureEnabled("tracing.random_sampling",
                               An<const envoy::type::v3::FractionalPercent&>(), _))
        .WillOnce(Return(test_case.random_sampled));
    EXPECT_CALL(runtime_.snapshot_,
                featureEnabled("tracing.global_enabled",
                               An<const envoy::type::v3::FractionalPercent&>(), _))
        .WillOnce(Return(test_case.overall_sampled));

    Http::TestRequestHeaderMapImpl request_headers{
        {"x-request-id", "125a4afb-6f55-44ba-ad80-413f09f48a28"}};
    bool parent_sampling_allowed = !test_case.expected_allowed;
    EXPECT_EQ(test_case.expected_reason,
              ConnectionManagerUtility::mutateTracingRequestHeader(
                  request_headers, runtime_, config_, &route_, &parent_sampling_allowed));
    EXPECT_EQ(test_case.expected_allowed, parent_sampling_allowed);
  }
}

// A request ID marked as not traceable by a previous hop does not record why, so the request is
// evaluated again like a request that was not traced yet.
TEST_F(ConnectionManagerUtilityTest, ParentSamplingForRequestIdMarkedNotTraceableByPreviousHop) {
  Http::TestRequestHeaderMapImpl request_headers{
      {"x-request-id", "125a4afb-6f55-44ba-ad80-413f09f48a28"}};
  request_id_extension_->setTraceReason(request_headers, Tracing::Reason::NotTraceable);
  ASSERT_EQ(Tracing::Reason::NotTraceable, request_id_extension_->getTraceReason(request_headers));

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.random_sampling", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(false));
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.global_enabled", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(true));
  bool parent_sampling_allowed = false;
  EXPECT_EQ(Tracing::Reason::NotTraceable,
            ConnectionManagerUtility::mutateTracingRequestHeader(
                request_headers, runtime_, config_, &route_, &parent_sampling_allowed));
  EXPECT_TRUE(parent_sampling_allowed);
}

// A request with x-client-trace-id that is rejected by client sampling is an explicit rejection,
// even if random sampling did not select it either.
TEST_F(ConnectionManagerUtilityTest, ParentSamplingNotAllowedAfterClientSamplingRejection) {
  EXPECT_CALL(runtime_.snapshot_, featureEnabled("tracing.client_enabled",
                                                 An<const envoy::type::v3::FractionalPercent&>()))
      .WillOnce(Return(false));
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.random_sampling", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(false));
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.global_enabled", An<const envoy::type::v3::FractionalPercent&>(), _))
      .Times(0);

  Http::TestRequestHeaderMapImpl request_headers{
      {"x-request-id", "125a4afb-6f55-44ba-ad80-413f09f48a28"},
      {"x-client-trace-id", "f4dca0a9-12c7-4307-8002-969403baf480"}};
  bool parent_sampling_allowed = true;
  EXPECT_EQ(Tracing::Reason::NotTraceable,
            ConnectionManagerUtility::mutateTracingRequestHeader(
                request_headers, runtime_, config_, &route_, &parent_sampling_allowed));
  EXPECT_FALSE(parent_sampling_allowed);
}

// Without a usable request ID no sampling decision is computed, so parent sampling is not
// allowed.
TEST_F(ConnectionManagerUtilityTest, ParentSamplingNotAllowedWithoutValidRequestId) {
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.global_enabled", An<const envoy::type::v3::FractionalPercent&>(), _))
      .Times(0);
  for (const auto& request_id : std::vector<std::string>{"", "not-a-uuid"}) {
    Http::TestRequestHeaderMapImpl request_headers;
    if (!request_id.empty()) {
      request_headers.setRequestId(request_id);
    }
    bool parent_sampling_allowed = true;
    EXPECT_EQ(Tracing::Reason::NotTraceable,
              ConnectionManagerUtility::mutateTracingRequestHeader(
                  request_headers, runtime_, config_, &route_, &parent_sampling_allowed));
    EXPECT_FALSE(parent_sampling_allowed);
  }
}

// The request ID only needs to be usable for random sampling. A request ID that is not a UUID, such
// as 32 hex digits without hyphens, can follow its parent like a UUID.
TEST_F(ConnectionManagerUtilityTest, ParentSamplingAllowedWithNonUuidRequestId) {
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.random_sampling", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(false));
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.global_enabled", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(true));

  Http::TestRequestHeaderMapImpl request_headers{
      {"x-request-id", "125a4afb6f5544baad80413f09f48a28"}};
  ASSERT_TRUE(request_id_extension_->getInteger(request_headers).has_value());
  bool parent_sampling_allowed = false;
  EXPECT_EQ(Tracing::Reason::NotTraceable,
            ConnectionManagerUtility::mutateTracingRequestHeader(
                request_headers, runtime_, config_, &route_, &parent_sampling_allowed));
  EXPECT_TRUE(parent_sampling_allowed);
}

// When the request ID is not used for sampling, every request is traced and overall sampling is
// not applied, so parent sampling is not needed.
TEST_F(ConnectionManagerUtilityTest, ParentSamplingNotAllowedWithoutRequestIdSampling) {
  EXPECT_CALL(*request_id_extension_, useRequestIdForTraceSampling()).WillOnce(Return(false));
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.global_enabled", An<const envoy::type::v3::FractionalPercent&>(), _))
      .Times(0);

  Http::TestRequestHeaderMapImpl request_headers{
      {"x-request-id", "125a4afb-6f55-44ba-ad80-413f09f48a28"}};
  bool parent_sampling_allowed = true;
  EXPECT_EQ(Tracing::Reason::Sampling,
            ConnectionManagerUtility::mutateTracingRequestHeader(
                request_headers, runtime_, config_, &route_, &parent_sampling_allowed));
  EXPECT_FALSE(parent_sampling_allowed);
}

// Without the optional output, overall sampling is not evaluated for requests that were not
// selected by any sampling check, as before.
TEST_F(ConnectionManagerUtilityTest, OverallSamplingNotEvaluatedWithoutOutput) {
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.random_sampling", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(false));
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.global_enabled", An<const envoy::type::v3::FractionalPercent&>(), _))
      .Times(0);

  Http::TestRequestHeaderMapImpl request_headers{
      {"x-request-id", "125a4afb-6f55-44ba-ad80-413f09f48a28"}};
  EXPECT_EQ(Tracing::Reason::NotTraceable, ConnectionManagerUtility::mutateTracingRequestHeader(
                                               request_headers, runtime_, config_, &route_));
}

// Random and overall sampling are evaluated against the same value derived from the request ID, so
// overall sampling stays an upper limit on all traced requests. Only requests whose value is at
// least random_sampling and below overall_sampling may follow their parent.
TEST_F(ConnectionManagerUtilityTest, ParentSamplingUsesSameRequestIdValueAsRandomSampling) {
  // Evaluates the percentages like the runtime does when no override is set.
  ON_CALL(runtime_.snapshot_,
          featureEnabled(_, An<const envoy::type::v3::FractionalPercent&>(), An<uint64_t>()))
      .WillByDefault([](absl::string_view, const envoy::type::v3::FractionalPercent& percent,
                        uint64_t random_value) {
        EXPECT_EQ(envoy::type::v3::FractionalPercent::TEN_THOUSAND, percent.denominator());
        return random_value % 10000 < percent.numerator();
      });
  const auto set_sampling = [this](uint32_t random_sampling, uint32_t overall_sampling) {
    tracing_config_.random_sampling_.set_numerator(random_sampling);
    tracing_config_.random_sampling_.set_denominator(
        envoy::type::v3::FractionalPercent::TEN_THOUSAND);
    tracing_config_.overall_sampling_.set_numerator(overall_sampling);
    tracing_config_.overall_sampling_.set_denominator(
        envoy::type::v3::FractionalPercent::TEN_THOUSAND);
  };
  // The first 8 hex digits of the UUID give 500, 3000 and 7000 out of 10000.
  struct TestCase {
    std::string request_id;
    Tracing::Reason expected_reason;
    bool expected_allowed;
  };

  // random_sampling 10% and overall_sampling 50%.
  set_sampling(1000, 5000);
  for (const auto& test_case : std::vector<TestCase>{
           {"000001f4-6f55-44ba-ad80-413f09f48a28", Tracing::Reason::Sampling, false},
           {"00000bb8-6f55-44ba-ad80-413f09f48a28", Tracing::Reason::NotTraceable, true},
           {"00001b58-6f55-44ba-ad80-413f09f48a28", Tracing::Reason::NotTraceable, false},
       }) {
    Http::TestRequestHeaderMapImpl request_headers{{"x-request-id", test_case.request_id}};
    bool parent_sampling_allowed = !test_case.expected_allowed;
    EXPECT_EQ(test_case.expected_reason,
              ConnectionManagerUtility::mutateTracingRequestHeader(
                  request_headers, runtime_, config_, nullptr, &parent_sampling_allowed));
    EXPECT_EQ(test_case.expected_allowed, parent_sampling_allowed) << test_case.request_id;
  }

  // When overall_sampling is not above random_sampling, no request may follow its parent.
  set_sampling(5000, 1000);
  for (const auto& request_id : std::vector<std::string>{"00000bb8-6f55-44ba-ad80-413f09f48a28",
                                                         "00001b58-6f55-44ba-ad80-413f09f48a28"}) {
    Http::TestRequestHeaderMapImpl request_headers{{"x-request-id", request_id}};
    bool parent_sampling_allowed = true;
    EXPECT_EQ(Tracing::Reason::NotTraceable,
              ConnectionManagerUtility::mutateTracingRequestHeader(
                  request_headers, runtime_, config_, nullptr, &parent_sampling_allowed));
    EXPECT_FALSE(parent_sampling_allowed) << request_id;
  }
}

TEST_F(ConnectionManagerUtilityTest, SamplingWithoutRouteOverride) {
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.random_sampling", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(true));
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.global_enabled", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(true));

  Http::TestRequestHeaderMapImpl request_headers{
      {"x-request-id", "125a4afb-6f55-44ba-ad80-413f09f48a28"}};
  EXPECT_CALL(*request_id_extension_,
              setTraceReason(testing::Ref(request_headers), Tracing::Reason::Sampling));
  callMutateRequestHeaders(request_headers, Protocol::Http2);

  EXPECT_EQ(Tracing::Reason::Sampling, request_id_extension_->getTraceReason(request_headers));
}

TEST_F(ConnectionManagerUtilityTest, CheckSamplingDecisionWithBypassSamplingWithRequestId) {
  EXPECT_CALL(*request_id_extension_, useRequestIdForTraceSampling()).WillOnce(Return(false));
  Http::TestRequestHeaderMapImpl request_headers{
      {"x-request-id", "125a4afb-6f55-44ba-ad80-413f09f48a28"}};
  const auto ret = callMutateRequestHeaders(request_headers, Protocol::Http2);
  EXPECT_EQ(Tracing::Reason::Sampling, ret.trace_reason_);
}

TEST_F(ConnectionManagerUtilityTest, SamplingWithRouteOverride) {
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.random_sampling", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(false));

  NiceMock<Router::MockRouteTracing> tracingConfig;
  EXPECT_CALL(route_, tracingConfig()).WillRepeatedly(Return(&tracingConfig));
  const envoy::type::v3::FractionalPercent percent;
  EXPECT_CALL(tracingConfig, getClientSampling()).WillRepeatedly(ReturnRef(percent));
  EXPECT_CALL(tracingConfig, getRandomSampling()).WillRepeatedly(ReturnRef(percent));
  EXPECT_CALL(tracingConfig, getOverallSampling()).WillRepeatedly(ReturnRef(percent));

  Http::TestRequestHeaderMapImpl request_headers{
      {"x-request-id", "125a4afb-6f55-44ba-ad80-413f09f48a28"}};
  callMutateRequestHeaders(request_headers, Protocol::Http2);

  EXPECT_EQ(Tracing::Reason::NotTraceable, request_id_extension_->getTraceReason(request_headers));
}

// Sampling must not be done on client traced.
TEST_F(ConnectionManagerUtilityTest, SamplingMustNotBeDoneOnClientTraced) {
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.random_sampling", An<const envoy::type::v3::FractionalPercent&>(), _))
      .Times(0);
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.global_enabled", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(true));

  // The x_request_id has TRACE_FORCED(a) set in the TRACE_BYTE_POSITION(14) character.
  Http::TestRequestHeaderMapImpl request_headers{
      {"x-request-id", "125a4afb-6f55-a4ba-ad80-413f09f48a28"}};
  EXPECT_CALL(*request_id_extension_, setTraceReason(_, _)).Times(0);
  callMutateRequestHeaders(request_headers, Protocol::Http2);

  EXPECT_EQ(Tracing::Reason::ServiceForced, request_id_extension_->getTraceReason(request_headers));
}

// Sampling, global off.
TEST_F(ConnectionManagerUtilityTest, NoTraceWhenSamplingSetButGlobalNotSet) {
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.random_sampling", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(true));
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.global_enabled", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(false));

  Http::TestRequestHeaderMapImpl request_headers{
      {"x-request-id", "125a4afb-6f55-44ba-ad80-413f09f48a28"}};
  EXPECT_CALL(*request_id_extension_,
              setTraceReason(testing::Ref(request_headers), Tracing::Reason::Sampling));
  EXPECT_CALL(*request_id_extension_,
              setTraceReason(testing::Ref(request_headers), Tracing::Reason::NotTraceable));
  callMutateRequestHeaders(request_headers, Protocol::Http2);

  EXPECT_EQ(Tracing::Reason::NotTraceable, request_id_extension_->getTraceReason(request_headers));
}

// Client, client enabled, global on.
TEST_F(ConnectionManagerUtilityTest, ClientSamplingWhenGlobalSet) {
  EXPECT_CALL(runtime_.snapshot_, featureEnabled("tracing.client_enabled",
                                                 An<const envoy::type::v3::FractionalPercent&>()))
      .WillOnce(Return(true));
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.global_enabled", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(true));

  Http::TestRequestHeaderMapImpl request_headers{
      {"x-client-trace-id", "f4dca0a9-12c7-4307-8002-969403baf480"},
      {"x-request-id", "125a4afb-6f55-44ba-ad80-413f09f48a28"}};
  EXPECT_CALL(*request_id_extension_,
              setTraceReason(testing::Ref(request_headers), Tracing::Reason::ClientForced));
  callMutateRequestHeaders(request_headers, Protocol::Http2);

  EXPECT_EQ(Tracing::Reason::ClientForced, request_id_extension_->getTraceReason(request_headers));
}

// Client, client disabled, global on.
TEST_F(ConnectionManagerUtilityTest, NoTraceWhenClientSamplingNotSetAndGlobalSet) {
  EXPECT_CALL(runtime_.snapshot_, featureEnabled("tracing.client_enabled",
                                                 An<const envoy::type::v3::FractionalPercent&>()))
      .WillOnce(Return(false));
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.random_sampling", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(false));

  Http::TestRequestHeaderMapImpl request_headers{
      {"x-client-trace-id", "f4dca0a9-12c7-4307-8002-969403baf480"},
      {"x-request-id", "125a4afb-6f55-44ba-ad80-413f09f48a28"}};
  EXPECT_CALL(*request_id_extension_, setTraceReason(_, _)).Times(0);
  callMutateRequestHeaders(request_headers, Protocol::Http2);

  EXPECT_EQ(Tracing::Reason::NotTraceable, request_id_extension_->getTraceReason(request_headers));
}

// Forced, global on.
TEST_F(ConnectionManagerUtilityTest, ForcedTracedWhenGlobalSet) {
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(false));
  // Internal request, make traceable.
  TestRequestHeaderMapImpl headers{{"x-forwarded-for", "10.0.0.1"},
                                   {"x-request-id", "125a4afb-6f55-44ba-ad80-413f09f48a28"},
                                   {"x-envoy-force-trace", "true"}};
  EXPECT_CALL(random_, uuid()).Times(0);
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.global_enabled", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(true));
  EXPECT_CALL(*request_id_extension_,
              setTraceReason(testing::Ref(headers), Tracing::Reason::ServiceForced));

  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::ServiceForced}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ(Tracing::Reason::ServiceForced, request_id_extension_->getTraceReason(headers));
}

// Forced, global off.
TEST_F(ConnectionManagerUtilityTest, NoTraceWhenForcedTracedButGlobalNotSet) {
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(false));
  // Internal request, make traceable.
  TestRequestHeaderMapImpl headers{{"x-forwarded-for", "10.0.0.1"},
                                   {"x-request-id", "125a4afb-6f55-44ba-ad80-413f09f48a28"},
                                   {"x-envoy-force-trace", "true"}};
  EXPECT_CALL(random_, uuid()).Times(0);
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.global_enabled", An<const envoy::type::v3::FractionalPercent&>(), _))
      .WillOnce(Return(false));
  EXPECT_CALL(*request_id_extension_,
              setTraceReason(testing::Ref(headers), Tracing::Reason::ServiceForced));
  EXPECT_CALL(*request_id_extension_,
              setTraceReason(testing::Ref(headers), Tracing::Reason::NotTraceable));

  EXPECT_EQ((MutateRequestRet{"10.0.0.1:0", true, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ(Tracing::Reason::NotTraceable, request_id_extension_->getTraceReason(headers));
}

// Forced, global on, broken uuid.
TEST_F(ConnectionManagerUtilityTest, NoTraceOnBrokenUuid) {
  Http::TestRequestHeaderMapImpl request_headers{{"x-envoy-force-trace", "true"},
                                                 {"x-request-id", "bb"}};
  EXPECT_CALL(*request_id_extension_, setTraceReason(_, _)).Times(0);
  callMutateRequestHeaders(request_headers, Protocol::Http2);

  EXPECT_EQ(Tracing::Reason::NotTraceable, request_id_extension_->getTraceReason(request_headers));
}

// Signed request IDs are malformed and must not participate in trace sampling.
TEST_F(ConnectionManagerUtilityTest, NoTraceOnSignedRequestId) {
  Http::TestRequestHeaderMapImpl request_headers{
      {"x-request-id", "-1aaaaaa-6f55-44ba-ad80-413f09f48a28"}};

  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.random_sampling", An<const envoy::type::v3::FractionalPercent&>(), _))
      .Times(0);
  EXPECT_CALL(
      runtime_.snapshot_,
      featureEnabled("tracing.global_enabled", An<const envoy::type::v3::FractionalPercent&>(), _))
      .Times(0);
  EXPECT_CALL(*request_id_extension_, setTraceReason(_, _)).Times(0);

  callMutateRequestHeaders(request_headers, Protocol::Http2);
  EXPECT_EQ(Tracing::Reason::NotTraceable, request_id_extension_->getTraceReason(request_headers));
}

TEST_F(ConnectionManagerUtilityTest, RemovesProxyResponseHeaders) {
  Http::TestRequestHeaderMapImpl request_headers{{}};
  Http::TestResponseHeaderMapImpl response_headers{{"keep-alive", "timeout=60"},
                                                   {"proxy-connection", "proxy-header"}};
  EXPECT_CALL(*request_id_extension_, setTraceReason(_, _)).Times(0);
  ConnectionManagerUtility::mutateResponseHeaders(response_headers, &request_headers, config_, "",
                                                  connection_.stream_info_, node_id_);

  EXPECT_EQ(Tracing::Reason::NotTraceable, request_id_extension_->getTraceReason(request_headers));

  EXPECT_FALSE(response_headers.has("keep-alive"));
  EXPECT_FALSE(response_headers.has("proxy-connection"));
}

// Verify that when preserve_downstream_keepalive is enabled, Keep-Alive headers
// are preserved by mutateResponseHeaders for HTTP/1.1 downstream connections.
TEST_F(ConnectionManagerUtilityTest, PreserveUserAddedKeepAlive) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.preserve_downstream_keepalive", "true"}});

  ON_CALL(connection_.stream_info_, protocol()).WillByDefault(Return(Http::Protocol::Http11));

  Http::TestRequestHeaderMapImpl request_headers{{}};
  Http::TestResponseHeaderMapImpl response_headers{{"keep-alive", "timeout=70"}};
  ConnectionManagerUtility::mutateResponseHeaders(response_headers, &request_headers, config_, "",
                                                  connection_.stream_info_, node_id_);

  // Keep-Alive should be preserved when the runtime flag is enabled and downstream is HTTP/1.1.
  EXPECT_TRUE(response_headers.has("keep-alive"));
  EXPECT_EQ("timeout=70", response_headers.get_("keep-alive"));
}

// Verify that when preserve_downstream_keepalive is disabled, Keep-Alive is still removed.
TEST_F(ConnectionManagerUtilityTest, RemoveKeepAliveWhenFlagDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.preserve_downstream_keepalive", "false"}});

  ON_CALL(connection_.stream_info_, protocol()).WillByDefault(Return(Http::Protocol::Http11));

  Http::TestRequestHeaderMapImpl request_headers{{}};
  Http::TestResponseHeaderMapImpl response_headers{{"keep-alive", "timeout=70"},
                                                   {"proxy-connection", "proxy-header"}};
  ConnectionManagerUtility::mutateResponseHeaders(response_headers, &request_headers, config_, "",
                                                  connection_.stream_info_, node_id_);

  EXPECT_FALSE(response_headers.has("keep-alive"));
  EXPECT_FALSE(response_headers.has("proxy-connection"));
}

// Verify that Keep-Alive is always stripped for HTTP/2 downstream, even with
// preserve_downstream_keepalive enabled (Keep-Alive is an HTTP/1.1 concept).
TEST_F(ConnectionManagerUtilityTest, RemoveKeepAliveForHttp2Downstream) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.preserve_downstream_keepalive", "true"}});

  ON_CALL(connection_.stream_info_, protocol()).WillByDefault(Return(Http::Protocol::Http2));

  Http::TestRequestHeaderMapImpl request_headers{{}};
  Http::TestResponseHeaderMapImpl response_headers{{"keep-alive", "timeout=70"}};
  ConnectionManagerUtility::mutateResponseHeaders(response_headers, &request_headers, config_, "",
                                                  connection_.stream_info_, node_id_);

  // Keep-Alive must be stripped for HTTP/2 downstream regardless of the runtime flag.
  EXPECT_FALSE(response_headers.has("keep-alive"));
}

// maybeNormalizePath() returns true with an empty path.
TEST_F(ConnectionManagerUtilityTest, SanitizeEmptyPath) {
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(false));
  TestRequestHeaderMapImpl original_headers;

  TestRequestHeaderMapImpl header_map(original_headers);
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Continue,
            ConnectionManagerUtility::maybeNormalizePath(header_map, config_));
  EXPECT_EQ(original_headers, header_map);
}

// maybeNormalizePath() does nothing by default.
TEST_F(ConnectionManagerUtilityTest, SanitizePathDefaultOff) {
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(false));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz/../a");

  TestRequestHeaderMapImpl header_map(original_headers);
  ConnectionManagerUtility::maybeNormalizePath(header_map, config_);
  EXPECT_EQ(original_headers, header_map);
}

// maybeNormalizePath() leaves already normal paths alone.
TEST_F(ConnectionManagerUtilityTest, SanitizePathNormalPath) {
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz");

  TestRequestHeaderMapImpl header_map(original_headers);
  ConnectionManagerUtility::maybeNormalizePath(header_map, config_);
  EXPECT_EQ(original_headers, header_map);
}

// maybeNormalizePath() normalizes relative paths.
TEST_F(ConnectionManagerUtilityTest, SanitizePathRelativePAth) {
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz/../abc");

  TestRequestHeaderMapImpl header_map(original_headers);
  ConnectionManagerUtility::maybeNormalizePath(header_map, config_);
  EXPECT_EQ(header_map.getPathValue(), "/abc");
}

// Verify that %2E is decoded as the . character before normalization
TEST_F(ConnectionManagerUtilityTest, SanitizePathDotsDecoded) {
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz/%2e./abc");

  TestRequestHeaderMapImpl header_map(original_headers);
  ConnectionManagerUtility::maybeNormalizePath(header_map, config_);
  EXPECT_EQ(header_map.getPathValue(), "/abc");
}

TEST_F(ConnectionManagerUtilityTest, SanitizePathRelativePathWithParameters) {
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz/..;foo=bar/abc");

  TestRequestHeaderMapImpl header_map(original_headers);
  ConnectionManagerUtility::maybeNormalizePath(header_map, config_);
  EXPECT_EQ(header_map.getPathValue(), "/abc");
}

TEST_F(ConnectionManagerUtilityTest, SanitizeDotSegmentsWithParameters) {
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz/.;foo=bar/abc");

  TestRequestHeaderMapImpl header_map(original_headers);
  ConnectionManagerUtility::maybeNormalizePath(header_map, config_);
  EXPECT_EQ(header_map.getPathValue(), "/xyz/abc");
}

TEST_F(ConnectionManagerUtilityTest, SanitizeDotAndDotDotSegmentsWithParameters) {
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath(
      "/.;aa=bb/..;/xyz/.;foo=bar/abc/.;fff,bbb/remove;me=yes/.;skip/..;try=again/lastone;true/.;");

  TestRequestHeaderMapImpl header_map(original_headers);
  ConnectionManagerUtility::maybeNormalizePath(header_map, config_);
  EXPECT_EQ(header_map.getPathValue(), "/xyz/abc/lastone;true/");
}

TEST_F(ConnectionManagerUtilityTest, SanitizePathRelativePathWithParametersDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.strip_dotdot_segments_with_parameters", "false"}});
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz/..;foo=bar/abc");

  TestRequestHeaderMapImpl header_map(original_headers);
  ConnectionManagerUtility::maybeNormalizePath(header_map, config_);
  EXPECT_EQ(header_map.getPathValue(), "/xyz/..;foo=bar/abc");
}

// Verify that %25 is NOT decoded as the % character per
// https://datatracker.ietf.org/doc/html/rfc3986#section-2.4
TEST_F(ConnectionManagerUtilityTest, EncodedPercentIsNotDecoded) {
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz/%252e./abc");

  TestRequestHeaderMapImpl header_map(original_headers);
  ConnectionManagerUtility::maybeNormalizePath(header_map, config_);
  EXPECT_EQ(header_map.getPathValue(), "/xyz/%252e./abc");
}

// maybeNormalizePath() does not touch adjacent slashes by default.
TEST_F(ConnectionManagerUtilityTest, MergeSlashesDefaultOff) {
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(true));
  ON_CALL(config_, shouldMergeSlashes()).WillByDefault(Return(false));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz///abc");

  TestRequestHeaderMapImpl header_map(original_headers);
  ConnectionManagerUtility::maybeNormalizePath(header_map, config_);
  EXPECT_EQ(header_map.getPathValue(), "/xyz///abc");
}

// maybeNormalizePath() merges adjacent slashes.
TEST_F(ConnectionManagerUtilityTest, MergeSlashes) {
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(true));
  ON_CALL(config_, shouldMergeSlashes()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz///abc");

  TestRequestHeaderMapImpl header_map(original_headers);
  ConnectionManagerUtility::maybeNormalizePath(header_map, config_);
  EXPECT_EQ(header_map.getPathValue(), "/xyz/abc");
}

// maybeNormalizePath() merges adjacent slashes if normalization if off.
TEST_F(ConnectionManagerUtilityTest, MergeSlashesWithoutNormalization) {
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(false));
  ON_CALL(config_, shouldMergeSlashes()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz/..//abc");

  TestRequestHeaderMapImpl header_map(original_headers);
  ConnectionManagerUtility::maybeNormalizePath(header_map, config_);
  EXPECT_EQ(header_map.getPathValue(), "/xyz/../abc");
}

// maybeNormalizeHost() removes port part from host header.
TEST_F(ConnectionManagerUtilityTest, RemovePort) {
  ON_CALL(config_, stripPortType()).WillByDefault(Return(Http::StripPortType::MatchingHost));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setHost("host:443");

  TestRequestHeaderMapImpl header_map(original_headers);
  ConnectionManagerUtility::maybeNormalizeHost(header_map, config_, 443);
  EXPECT_EQ(header_map.getHostValue(), "host");

  ON_CALL(config_, stripPortType()).WillByDefault(Return(Http::StripPortType::Any));
  TestRequestHeaderMapImpl original_headers_any;
  original_headers_any.setHost("host:9999");

  TestRequestHeaderMapImpl header_map_any(original_headers_any);
  ConnectionManagerUtility::maybeNormalizeHost(header_map_any, config_, 7777);
  EXPECT_EQ(header_map_any.getHostValue(), "host");

  ON_CALL(config_, stripPortType()).WillByDefault(Return(Http::StripPortType::None));
  TestRequestHeaderMapImpl original_headers_none;
  original_headers_none.setHost("host:9999");

  TestRequestHeaderMapImpl header_map_none(original_headers_none);
  ConnectionManagerUtility::maybeNormalizeHost(header_map_none, config_, 0);
  EXPECT_EQ(header_map_none.getHostValue(), "host:9999");
}

// maybeNormalizeHost() removes trailing dot of host from host header.
TEST_F(ConnectionManagerUtilityTest, RemoveTrailingDot) {
  ON_CALL(config_, shouldStripTrailingHostDot()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setHost("host.");

  TestRequestHeaderMapImpl header_map(original_headers);
  ConnectionManagerUtility::maybeNormalizeHost(header_map, config_, 0);
  EXPECT_EQ(header_map.getHostValue(), "host");

  ON_CALL(config_, stripPortType()).WillByDefault(Return(Http::StripPortType::None));
  ON_CALL(config_, shouldStripTrailingHostDot()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl original_headers_with_port;
  original_headers_with_port.setHost("host.:443");

  TestRequestHeaderMapImpl header_map_with_port(original_headers_with_port);
  ConnectionManagerUtility::maybeNormalizeHost(header_map_with_port, config_, 443);
  EXPECT_EQ(header_map_with_port.getHostValue(), "host:443");

  ON_CALL(config_, stripPortType()).WillByDefault(Return(Http::StripPortType::MatchingHost));
  ON_CALL(config_, shouldStripTrailingHostDot()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl original_headers_strip_port;
  original_headers_strip_port.setHost("host.:443");

  TestRequestHeaderMapImpl header_map_strip_port(original_headers_strip_port);
  ConnectionManagerUtility::maybeNormalizeHost(header_map_strip_port, config_, 443);
  EXPECT_EQ(header_map_strip_port.getHostValue(), "host");

  ON_CALL(config_, shouldStripTrailingHostDot()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl original_headers_no_dot;
  original_headers_no_dot.setHost("host");

  TestRequestHeaderMapImpl header_map_no_dot(original_headers_no_dot);
  ConnectionManagerUtility::maybeNormalizeHost(header_map_no_dot, config_, 0);
  EXPECT_EQ(header_map_no_dot.getHostValue(), "host");

  ON_CALL(config_, shouldStripTrailingHostDot()).WillByDefault(Return(false));
  TestRequestHeaderMapImpl original_headers_none;
  original_headers_none.setHost("host.");

  TestRequestHeaderMapImpl header_map_none(original_headers_none);
  ConnectionManagerUtility::maybeNormalizeHost(header_map_none, config_, 0);
  EXPECT_EQ(header_map_none.getHostValue(), "host.");
}

// maybeNormalizePath() does not touch escaped slashes when configured to KEEP_UNCHANGED.
TEST_F(ConnectionManagerUtilityTest, KeepEscapedSlashesWhenConfigured) {
  ON_CALL(config_, pathWithEscapedSlashesAction())
      .WillByDefault(Return(envoy::extensions::filters::network::http_connection_manager::v3::
                                HttpConnectionManager::KEEP_UNCHANGED));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz%2fabc%5Cqrt");

  TestRequestHeaderMapImpl header_map(original_headers);
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Continue,
            ConnectionManagerUtility::maybeNormalizePath(header_map, config_));
  EXPECT_EQ(header_map.getPathValue(), "/xyz%2fabc%5Cqrt");
}

// maybeNormalizePath() returns REJECT if %2F or %5C was detected and configured to REJECT.
TEST_F(ConnectionManagerUtilityTest, RejectIfEscapedSlashesPresentAndConfiguredToReject) {
  ON_CALL(config_, pathWithEscapedSlashesAction())
      .WillByDefault(Return(envoy::extensions::filters::network::http_connection_manager::v3::
                                HttpConnectionManager::REJECT_REQUEST));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz%2F..//abc");

  TestRequestHeaderMapImpl header_map(original_headers);
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Reject,
            ConnectionManagerUtility::maybeNormalizePath(header_map, config_));

  original_headers.setPath("/xyz%5c..//abc");
  header_map = original_headers;
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Reject,
            ConnectionManagerUtility::maybeNormalizePath(header_map, config_));
}

// maybeNormalizePath() returns CONTINUE if escaped slashes were NOT present and configured to
// REJECT.
TEST_F(ConnectionManagerUtilityTest, RejectIfEscapedSlashesNotPresentAndConfiguredToReject) {
  ON_CALL(config_, pathWithEscapedSlashesAction())
      .WillByDefault(Return(envoy::extensions::filters::network::http_connection_manager::v3::
                                HttpConnectionManager::REJECT_REQUEST));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz%EA/abc");

  TestRequestHeaderMapImpl header_map(original_headers);
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Continue,
            ConnectionManagerUtility::maybeNormalizePath(header_map, config_));
  EXPECT_EQ(header_map.getPathValue(), "/xyz%EA/abc");
}

// maybeNormalizePath() returns REDIRECT if escaped slashes were detected and configured to
// REDIRECT.
TEST_F(ConnectionManagerUtilityTest, RedirectIfEscapedSlashesPresentAndConfiguredToRedirect) {
  ON_CALL(config_, pathWithEscapedSlashesAction())
      .WillByDefault(Return(envoy::extensions::filters::network::http_connection_manager::v3::
                                HttpConnectionManager::UNESCAPE_AND_REDIRECT));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz%2F../%5cabc");

  TestRequestHeaderMapImpl header_map(original_headers);
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Redirect,
            ConnectionManagerUtility::maybeNormalizePath(header_map, config_));
  EXPECT_EQ(header_map.getPathValue(), "/xyz/../\\abc");
}

// maybeNormalizePath() returns CONTINUE if escaped slashes were NOT present and configured to
// REDIRECT.
TEST_F(ConnectionManagerUtilityTest, ContinueIfEscapedSlashesNotFoundAndConfiguredToRedirect) {
  ON_CALL(config_, pathWithEscapedSlashesAction())
      .WillByDefault(Return(envoy::extensions::filters::network::http_connection_manager::v3::
                                HttpConnectionManager::UNESCAPE_AND_REDIRECT));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz%30..//abc");

  TestRequestHeaderMapImpl header_map(original_headers);
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Continue,
            ConnectionManagerUtility::maybeNormalizePath(header_map, config_));
  EXPECT_EQ(header_map.getPathValue(), "/xyz%30..//abc");
}

// maybeNormalizePath() returns CONTINUE if escaped slashes were detected and configured to
// UNESCAPE_AND_FORWARD.
TEST_F(ConnectionManagerUtilityTest, ContinueIfEscapedSlashesPresentAndConfiguredToUnescape) {
  ON_CALL(config_, pathWithEscapedSlashesAction())
      .WillByDefault(Return(envoy::extensions::filters::network::http_connection_manager::v3::
                                HttpConnectionManager::UNESCAPE_AND_FORWARD));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz%2F../%5Cabc");

  TestRequestHeaderMapImpl header_map(original_headers);
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Continue,
            ConnectionManagerUtility::maybeNormalizePath(header_map, config_));
  EXPECT_EQ(header_map.getPathValue(), "/xyz/../\\abc");
}

// maybeNormalizePath() performs both slash unescaping and Chromium URL normalization.
TEST_F(ConnectionManagerUtilityTest, UnescapeSlashesAndChromiumNormalization) {
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(true));
  ON_CALL(config_, pathWithEscapedSlashesAction())
      .WillByDefault(Return(envoy::extensions::filters::network::http_connection_manager::v3::
                                HttpConnectionManager::UNESCAPE_AND_FORWARD));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz%2f../%5Cabc");

  TestRequestHeaderMapImpl header_map(original_headers);
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Continue,
            ConnectionManagerUtility::maybeNormalizePath(header_map, config_));
  // Chromium URL path normalization converts \ to /
  EXPECT_EQ(header_map.getPathValue(), "//abc");
}

// maybeNormalizePath() rejects request when chromium normalization fails after unescaping slashes.
TEST_F(ConnectionManagerUtilityTest, UnescapeSlashesRedirectAndChromiumNormalizationFailure) {
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(true));
  ON_CALL(config_, pathWithEscapedSlashesAction())
      .WillByDefault(Return(envoy::extensions::filters::network::http_connection_manager::v3::
                                HttpConnectionManager::UNESCAPE_AND_REDIRECT));
  TestRequestHeaderMapImpl original_headers;
  // %00 is an invalid sequence in URL path and causes path normalization to fail.
  original_headers.setPath("/xyz%2f../%5Cabc%00");

  TestRequestHeaderMapImpl header_map(original_headers);
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Reject,
            ConnectionManagerUtility::maybeNormalizePath(header_map, config_));
}

// maybeNormalizePath() performs both unescaping and merging slashes when configured.
TEST_F(ConnectionManagerUtilityTest, UnescapeAndMergeSlashes) {
  ON_CALL(config_, shouldMergeSlashes()).WillByDefault(Return(true));
  ON_CALL(config_, pathWithEscapedSlashesAction())
      .WillByDefault(Return(envoy::extensions::filters::network::http_connection_manager::v3::
                                HttpConnectionManager::UNESCAPE_AND_REDIRECT));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz%2f/..//abc%5C%5c");

  TestRequestHeaderMapImpl header_map(original_headers);
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Redirect,
            ConnectionManagerUtility::maybeNormalizePath(header_map, config_));
  // Envoy does not merge back slashes
  EXPECT_EQ(header_map.getPathValue(), "/xyz/../abc\\\\");
}

// maybeNormalizePath() performs all path transformations.
TEST_F(ConnectionManagerUtilityTest, AllNormalizations) {
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(true));
  ON_CALL(config_, shouldMergeSlashes()).WillByDefault(Return(true));
  ON_CALL(config_, pathWithEscapedSlashesAction())
      .WillByDefault(Return(envoy::extensions::filters::network::http_connection_manager::v3::
                                HttpConnectionManager::UNESCAPE_AND_FORWARD));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz%2f..%5c/%2Fabc");

  TestRequestHeaderMapImpl header_map(original_headers);
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Continue,
            ConnectionManagerUtility::maybeNormalizePath(header_map, config_));
  EXPECT_EQ(header_map.getPathValue(), "/abc");
}

// maybeNormalizePath() redirects because of escaped slashes after all other transformations.
TEST_F(ConnectionManagerUtilityTest, RedirectAfterAllOtherNormalizations) {
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(true));
  ON_CALL(config_, shouldMergeSlashes()).WillByDefault(Return(true));
  ON_CALL(config_, pathWithEscapedSlashesAction())
      .WillByDefault(Return(envoy::extensions::filters::network::http_connection_manager::v3::
                                HttpConnectionManager::UNESCAPE_AND_REDIRECT));
  TestRequestHeaderMapImpl original_headers;
  original_headers.setPath("/xyz%2f..%5c/%2Fabc");

  TestRequestHeaderMapImpl header_map(original_headers);
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Redirect,
            ConnectionManagerUtility::maybeNormalizePath(header_map, config_));
  EXPECT_EQ(header_map.getPathValue(), "/abc");
}

// test preserve_external_request_id true does not reset the passed requestId if passed
TEST_F(ConnectionManagerUtilityTest, PreserveExternalRequestId) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("134.2.2.11"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, preserveExternalRequestId()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"x-request-id", "my-request-id"},
                                   {"x-forwarded-for", "198.51.100.1"}};
  EXPECT_CALL(*request_id_extension_, set(testing::Ref(headers), true, true));
  EXPECT_EQ((MutateRequestRet{"134.2.2.11:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_CALL(random_, uuid()).Times(0);
  EXPECT_EQ("my-request-id", headers.get_("x-request-id"));
}

// test preserve_external_request_id true but generates new request id when not passed
TEST_F(ConnectionManagerUtilityTest, PreseverExternalRequestIdNoReqId) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("134.2.2.11"));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, preserveExternalRequestId()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"x-forwarded-for", "198.51.100.1"}};
  EXPECT_CALL(*request_id_extension_, set(testing::Ref(headers), true, true));
  EXPECT_EQ((MutateRequestRet{"134.2.2.11:0", false, Tracing::Reason::NotTraceable}),
            callMutateRequestHeaders(headers, Protocol::Http2));
  EXPECT_EQ(random_.uuid_, headers.get_(Headers::get().RequestId));
}

// test preserve_external_request_id true and no edge_request passing requestId should keep the
// requestID
TEST_F(ConnectionManagerUtilityTest, PreserveExternalRequestIdNoEdgeRequestKeepRequestId) {
  ON_CALL(config_, preserveExternalRequestId()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers{{"x-request-id", "myReqId"}};
  EXPECT_CALL(*request_id_extension_, set(testing::Ref(headers), false, true));
  callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ("myReqId", headers.get_(Headers::get().RequestId));
}

// test preserve_external_request_id true and no edge_request not passing requestId should generate
// new request id
TEST_F(ConnectionManagerUtilityTest, PreserveExternalRequestIdNoEdgeRequestGenerateNewRequestId) {
  ON_CALL(config_, preserveExternalRequestId()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl headers;
  EXPECT_CALL(*request_id_extension_, set(testing::Ref(headers), false, true));
  callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ(random_.uuid_, headers.get_(Headers::get().RequestId));
}

// Test preserve_external_request_id false and edge_request true.
TEST_F(ConnectionManagerUtilityTest, NoPreserveExternalRequestIdEdgeRequestGenerateRequestId) {
  ON_CALL(config_, preserveExternalRequestId()).WillByDefault(Return(false));
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("134.2.2.11"));

  // with request id
  {
    ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
    TestRequestHeaderMapImpl headers{{"x-forwarded-for", "198.51.100.1"},
                                     {"x-request-id", "my-request-id"}};
    EXPECT_CALL(*request_id_extension_, set(testing::Ref(headers), true, false));
    EXPECT_EQ((MutateRequestRet{"134.2.2.11:0", false, Tracing::Reason::NotTraceable}),
              callMutateRequestHeaders(headers, Protocol::Http2));
    EXPECT_EQ(random_.uuid_, headers.get_(Headers::get().RequestId));
  }

  // with no request id
  {
    TestRequestHeaderMapImpl headers{{"x-forwarded-for", "198.51.100.1"}};
    EXPECT_CALL(*request_id_extension_, set(testing::Ref(headers), true, false));
    EXPECT_EQ((MutateRequestRet{"134.2.2.11:0", false, Tracing::Reason::NotTraceable}),
              callMutateRequestHeaders(headers, Protocol::Http2));
    EXPECT_EQ(random_.uuid_, headers.get_(Headers::get().RequestId));
  }
}

// Test preserve_external_request_id false and edge_request false.
TEST_F(ConnectionManagerUtilityTest, NoPreserveExternalRequestIdNoEdgeRequest) {
  ON_CALL(config_, preserveExternalRequestId()).WillByDefault(Return(false));

  // with no request id
  {
    TestRequestHeaderMapImpl headers;
    EXPECT_CALL(*request_id_extension_, set(testing::Ref(headers), false, false));
    callMutateRequestHeaders(headers, Protocol::Http2);
    EXPECT_EQ(random_.uuid_, headers.get_(Headers::get().RequestId));
  }

  // with request id
  {
    TestRequestHeaderMapImpl headers{{"x-request-id", "my-request-id"}};
    EXPECT_CALL(*request_id_extension_, set(testing::Ref(headers), false, false));
    callMutateRequestHeaders(headers, Protocol::Http2);
    EXPECT_EQ("my-request-id", headers.get_(Headers::get().RequestId));
  }
}

// Test detecting the original IP via a header (no rejection if it fails).
TEST_F(ConnectionManagerUtilityTest, OriginalIPDetectionExtension) {
  const std::string header_name = "x-cdn-detected-ip";
  auto detection_extension = getCustomHeaderExtension(header_name);
  const std::vector<Http::OriginalIPDetectionSharedPtr> extensions = {detection_extension};

  ON_CALL(config_, originalIpDetectionExtensions()).WillByDefault(ReturnRef(extensions));
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(false));

  // Header is present.
  {
    TestRequestHeaderMapImpl headers{{header_name, "2.1.3.4"}};
    auto ret = callMutateRequestHeaders(headers, Protocol::Http11);
    EXPECT_EQ(ret.downstream_address_, "2.1.3.4:0");
    EXPECT_EQ(ret.reject_request_, std::nullopt);
  }

  // Header missing -- fallbacks to default behavior.
  {
    TestRequestHeaderMapImpl headers;
    auto ret = callMutateRequestHeaders(headers, Protocol::Http11);
    EXPECT_EQ(ret.downstream_address_, "10.0.0.3:50000");
    EXPECT_EQ(ret.reject_request_, std::nullopt);
  }
}

TEST_F(ConnectionManagerUtilityTest, RejectPathWithFragmentByDefault) {
  TestRequestHeaderMapImpl header_map{{":path", "/foo/bar#boom"}};
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Reject,
            ConnectionManagerUtility::maybeNormalizePath(header_map, config_));

  TestRequestHeaderMapImpl header_map_just_fragment{{":path", "#boom"}};
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Reject,
            ConnectionManagerUtility::maybeNormalizePath(header_map_just_fragment, config_));

  // Percent encoded # should not cause rejection
  TestRequestHeaderMapImpl header_map_with_percent_23{{":path", "/foo/bar/../%23boom"}};
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Continue,
            ConnectionManagerUtility::maybeNormalizePath(header_map_with_percent_23, config_));
  EXPECT_EQ(header_map_with_percent_23.getPathValue(), "/foo/bar/../%23boom");

  // With normalization enabled the %23 should not be decoded
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(true));
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Continue,
            ConnectionManagerUtility::maybeNormalizePath(header_map_with_percent_23, config_));
  // Path normalization should collapse /../
  EXPECT_EQ(header_map_with_percent_23.getPathValue(), "/foo/%23boom");
}

TEST_F(ConnectionManagerUtilityTest, DropFragmentFromPathWithOverride) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.http_reject_path_with_fragment", "false"}});

  TestRequestHeaderMapImpl header_map{{":path", "/foo/bar#boom"}};
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Continue,
            ConnectionManagerUtility::maybeNormalizePath(header_map, config_));
  EXPECT_EQ(header_map.getPathValue(), "/foo/bar");

  TestRequestHeaderMapImpl header_map_just_fragment{{":path", "#"}};
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Continue,
            ConnectionManagerUtility::maybeNormalizePath(header_map_just_fragment, config_));
  EXPECT_EQ(header_map_just_fragment.getPathValue(), "");

  TestRequestHeaderMapImpl header_map_just_fragment2{{":path", "/#"}};
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Continue,
            ConnectionManagerUtility::maybeNormalizePath(header_map_just_fragment2, config_));
  EXPECT_EQ(header_map_just_fragment2.getPathValue(), "/");

  TestRequestHeaderMapImpl header_map_with_empty_fragment{{":path", "/foo/baz/#"}};
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Continue,
            ConnectionManagerUtility::maybeNormalizePath(header_map_with_empty_fragment, config_));
  EXPECT_EQ(header_map_with_empty_fragment.getPathValue(), "/foo/baz/");

  // Check that normalization does not "see" stripped path
  ON_CALL(config_, shouldNormalizePath()).WillByDefault(Return(true));
  TestRequestHeaderMapImpl header_map_with_fragment2{{":path", "/foo/../baz/#fragment"}};
  EXPECT_EQ(ConnectionManagerUtility::NormalizePathAction::Continue,
            ConnectionManagerUtility::maybeNormalizePath(header_map_with_fragment2, config_));
  EXPECT_EQ(header_map_with_fragment2.getPathValue(), "/baz/");
}

// Verify when append_x_forwarded_port is turned on, the x-forwarded-port header should be appended.
TEST_F(ConnectionManagerUtilityTest, AppendXForwardedPort) {
  ON_CALL(config_, appendXForwardedPort()).WillByDefault(Return(true));
  connection_.stream_info_.downstream_connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 8080));
  TestRequestHeaderMapImpl headers;

  callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ("8080", headers.getForwardedPortValue());
}

// Verify when append_x_forwarded_port is not turned on, the x-forwarded-port header should not be
// appended.
TEST_F(ConnectionManagerUtilityTest, DoNotAppendXForwardedPort) {
  ON_CALL(config_, appendXForwardedPort()).WillByDefault(Return(false));
  connection_.stream_info_.downstream_connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 8080));
  TestRequestHeaderMapImpl headers;

  callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ("", headers.getForwardedPortValue());
}

// Verify when the x-forwarded-port header has been set, the x-forwarded-port header should not be
// appended.
TEST_F(ConnectionManagerUtilityTest, IgnoreAppendingXForwardedPortIfHasBeenSet) {
  ON_CALL(config_, appendXForwardedPort()).WillByDefault(Return(true));
  connection_.stream_info_.downstream_connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 8080));
  TestRequestHeaderMapImpl headers{{"x-forwarded-port", "8081"}};

  callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ("8081", headers.getForwardedPortValue());
}

// Verify when append_x_forwarded_port is turned on, the x-forwarded-port header from trusted hop
// will be preserved.
TEST_F(ConnectionManagerUtilityTest, PreserveXForwardedPortFromTrustedHop) {
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(1));
  ON_CALL(config_, appendXForwardedPort()).WillByDefault(Return(true));
  connection_.stream_info_.downstream_connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 8080));
  TestRequestHeaderMapImpl headers{{"x-forwarded-port", "80"}};

  callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ("80", headers.getForwardedPortValue());
}

// Verify when append_x_forwarded_port is turned on, the x-forwarded-port header from untrusted hop
// will be overwritten.
TEST_F(ConnectionManagerUtilityTest, OverwriteXForwardedPortFromUntrustedHop) {
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(0));
  ON_CALL(config_, appendXForwardedPort()).WillByDefault(Return(true));
  connection_.stream_info_.downstream_connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 8080));
  TestRequestHeaderMapImpl headers{{"x-forwarded-port", "80"}};

  callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ("8080", headers.getForwardedPortValue());
}

// Verify when append_x_forwarded_port is not turned on, the x-forwarded-port header from untrusted
// hop will not be overwritten.
TEST_F(ConnectionManagerUtilityTest, DoNotOverwriteXForwardedPortFromUntrustedHop) {
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(0));
  ON_CALL(config_, appendXForwardedPort()).WillByDefault(Return(false));
  connection_.stream_info_.downstream_connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 8080));
  TestRequestHeaderMapImpl headers{{"x-forwarded-port", "80"}};

  callMutateRequestHeaders(headers, Protocol::Http2);
  EXPECT_EQ("80", headers.getForwardedPortValue());
}

// Verify when TE header is present, the value should be preserved only if it's equal to "trailers".
TEST_F(ConnectionManagerUtilityTest, KeepTrailersTEHeaderSimple) {
  TestRequestHeaderMapImpl headers{{"te", "trailers"}};
  callMutateRequestHeaders(headers, Protocol::Http2);

  EXPECT_EQ("trailers", headers.getTEValue());
}

// Verify when TE header is present, the value should be preserved only if it contains "trailers".
TEST_F(ConnectionManagerUtilityTest, KeepTrailersTEHeaderMultipleValuesAndWeigthted) {
  TestRequestHeaderMapImpl headers{{"te", "chunked;q=0.8  ,  trailers  ,deflate  "}};
  callMutateRequestHeaders(headers, Protocol::Http2);

  EXPECT_EQ("trailers", headers.getTEValue());
}

// Verify when TE header is present, the value should be discarded if it doesn't contains
// "trailers".
TEST_F(ConnectionManagerUtilityTest, DiscardTEHeaderWithoutTrailers) {
  TestRequestHeaderMapImpl headers{{"te", "gzip"}};
  callMutateRequestHeaders(headers, Protocol::Http2);

  EXPECT_EQ("", headers.getTEValue());
}

// Verify that x-forwarded-proto is set to https when PROXY protocol destination port is 443.
TEST_F(ConnectionManagerUtilityTest, ForwardedProtoFromProxyProtocolPort443) {
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(0));
  // Configure port 443 as HTTPS destination port.
  config_.https_destination_ports_ = {443, 8443};
  config_.http_destination_ports_ = {80, 8080};

  // Set local address as restored (simulating PROXY protocol) with port 443.
  connection_.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1", 443));
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("12.12.12.12"));

  TestRequestHeaderMapImpl headers;
  callMutateRequestHeaders(headers, Protocol::Http2);

  // Even though connection is not TLS, x-forwarded-proto should be https due to PROXY protocol
  // destination port.
  EXPECT_EQ("https", headers.getForwardedProtoValue());
}

// Verify that x-forwarded-proto is set to http when PROXY protocol destination port is 80.
TEST_F(ConnectionManagerUtilityTest, ForwardedProtoFromProxyProtocolPort80) {
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(0));
  // Configure port mappings.
  config_.https_destination_ports_ = {443};
  config_.http_destination_ports_ = {80};

  // Set local address as restored (simulating PROXY protocol) with port 80.
  connection_.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1", 80));
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("12.12.12.12"));

  TestRequestHeaderMapImpl headers;
  callMutateRequestHeaders(headers, Protocol::Http2);

  EXPECT_EQ("http", headers.getForwardedProtoValue());
}

// Verify that x-forwarded-proto falls back to TLS status when port is not in the mapping.
TEST_F(ConnectionManagerUtilityTest, ForwardedProtoFromProxyProtocolPortNotInMapping) {
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(0));
  // Configure port mappings without 8443.
  config_.https_destination_ports_ = {443};
  config_.http_destination_ports_ = {80};

  // Set local address as restored with a port not in the mapping (8443).
  connection_.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1", 8443));
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("12.12.12.12"));

  TestRequestHeaderMapImpl headers;
  callMutateRequestHeaders(headers, Protocol::Http2);

  // Should fall back to connection TLS status (http since not TLS).
  EXPECT_EQ("http", headers.getForwardedProtoValue());
}

// Verify that the feature is disabled when the mapping is empty.
TEST_F(ConnectionManagerUtilityTest, ForwardedProtoFromProxyProtocolDisabledWhenEmpty) {
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(0));
  // Empty mappings (default) - feature disabled.

  // Set local address as restored with port 443.
  connection_.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1", 443));
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("12.12.12.12"));

  TestRequestHeaderMapImpl headers;
  callMutateRequestHeaders(headers, Protocol::Http2);

  // Should use connection TLS status (http since not TLS).
  EXPECT_EQ("http", headers.getForwardedProtoValue());
}

// Verify that the feature only applies when local address is restored (PROXY protocol).
TEST_F(ConnectionManagerUtilityTest, ForwardedProtoFromProxyProtocolNotRestoredAddress) {
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(0));
  // Configure port mappings.
  config_.https_destination_ports_ = {443};
  config_.http_destination_ports_ = {80};

  // Set local address without restoring (not from PROXY protocol).
  connection_.stream_info_.downstream_connection_info_provider_->setLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1", 443));
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("12.12.12.12"));

  TestRequestHeaderMapImpl headers;
  callMutateRequestHeaders(headers, Protocol::Http2);

  // Should use connection TLS status since address was not restored.
  EXPECT_EQ("http", headers.getForwardedProtoValue());
}

// Verify x-forwarded-proto from PROXY protocol with custom port (e.g., 8443 for https).
TEST_F(ConnectionManagerUtilityTest, ForwardedProtoFromProxyProtocolCustomPort) {
  ON_CALL(config_, useRemoteAddress()).WillByDefault(Return(true));
  ON_CALL(config_, xffNumTrustedHops()).WillByDefault(Return(0));
  // Configure custom port mapping.
  config_.https_destination_ports_ = {443, 8443};
  config_.http_destination_ports_ = {80};

  // Set local address as restored with custom HTTPS port.
  connection_.stream_info_.downstream_connection_info_provider_->restoreLocalAddress(
      std::make_shared<Network::Address::Ipv4Instance>("10.0.0.1", 8443));
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("12.12.12.12"));

  TestRequestHeaderMapImpl headers;
  callMutateRequestHeaders(headers, Protocol::Http2);

  EXPECT_EQ("https", headers.getForwardedProtoValue());
}

} // namespace Http
} // namespace Envoy
