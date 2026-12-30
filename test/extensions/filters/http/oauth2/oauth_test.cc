#include <memory>
#include <optional>
#include <string>

#include "source/common/http/message_impl.h"
#include "source/common/protobuf/utility.h"
#include "source/common/stream_info/stream_id_provider_impl.h"
#include "source/extensions/filters/http/oauth2/oauth.h"
#include "source/extensions/filters/http/oauth2/oauth_client.h"

#include "test/mocks/http/mocks.h"
#include "test/mocks/server/mocks.h"
#include "test/mocks/upstream/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using namespace std::chrono_literals;

using testing::HasSubstr;

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace Oauth2 {

using testing::_;
using testing::NiceMock;
using testing::Return;

class MockCallbacks : public FilterCallbacks {
public:
  MOCK_METHOD(Http::FilterHeadersStatus, handleOAuthFailure,
              (const std::string& reason, const std::string& extra_details));
  MOCK_METHOD(void, onGetAccessTokenSuccess,
              (const std::string&, const std::string&, const std::string&, std::chrono::seconds));
  MOCK_METHOD(void, onRefreshAccessTokenSuccess,
              (const std::string&, const std::string&, const std::string&, std::chrono::seconds));
  MOCK_METHOD(Http::FilterHeadersStatus, onRefreshAccessTokenFailure, ());
};

class OAuth2ClientTest : public testing::Test {
public:
  OAuth2ClientTest()
      : mock_callbacks_(std::make_shared<MockCallbacks>()),
        request_(&cm_.thread_local_cluster_.async_client_) {
    uri_.set_cluster("auth");
    uri_.set_uri("auth.com/oauth/token");
    uri_.mutable_timeout()->set_seconds(1);
    cm_.initializeThreadLocalClusters({"auth"});

    client_ = std::make_shared<OAuth2ClientImpl>(cm_, uri_, nullptr, 0s);
  }

  ABSL_MUST_USE_RESULT
  AssertionResult popPendingCallback(std::function<void(Http::AsyncClient::Callbacks*)> func) {
    if (callbacks_.empty()) {
      return AssertionFailure() << "tried to pop callback from empty deque";
    }

    func(callbacks_.front());
    callbacks_.pop_front();
    return AssertionSuccess();
  }

  // Builds a client for the given token endpoint URI, dispatches an access token request, and
  // returns the value of the ":scheme" pseudo-header on the outgoing request (empty if unset).
  std::string schemeForTokenEndpointUri(const std::string& token_endpoint_uri) {
    NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
    envoy::config::core::v3::HttpUri uri;
    uri.set_cluster("auth");
    uri.set_uri(token_endpoint_uri);
    uri.mutable_timeout()->set_seconds(1);
    std::shared_ptr<OAuth2Client> client =
        std::make_shared<OAuth2ClientImpl>(cm_, uri, nullptr, 0s);
    client->setDecoderFilterCallbacks(decoder_callbacks);

    std::string scheme;
    EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
        .WillOnce(
            Invoke([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& cb,
                       const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
              scheme = std::string(message->headers().getSchemeValue());
              callbacks_.push_back(&cb);
              return &request_;
            }));

    // The request is left in flight; the client cancels it when destroyed at scope exit.
    EXPECT_CALL(request_, cancel());
    client->setCallbacks(*mock_callbacks_);
    client->asyncGetAccessToken("a", "b", "c", "d", "e");
    return scheme;
  }

  NiceMock<Upstream::MockClusterManager> cm_;
  std::shared_ptr<MockCallbacks> mock_callbacks_;
  Http::MockAsyncClientRequest request_;
  std::deque<Http::AsyncClient::Callbacks*> callbacks_;
  // The client holds a reference to the token endpoint, so it must outlive the client.
  envoy::config::core::v3::HttpUri uri_;
  std::shared_ptr<OAuth2Client> client_;
};

TEST_F(OAuth2ClientTest, RequestAccessTokenSuccess) {
  std::string json = R"EOF(
    {
      "access_token": "golden ticket",
      "expires_in": 1000
    }
    )EOF";
  Http::ResponseHeaderMapPtr mock_response_headers{new Http::TestResponseHeaderMapImpl{
      {Http::Headers::get().Status.get(), "200"},
      {Http::Headers::get().ContentType.get(), "application/json"},
  }};
  Http::ResponseMessagePtr mock_response(
      new Http::ResponseMessageImpl(std::move(mock_response_headers)));
  mock_response->body().add(json);

  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        EXPECT_EQ(Http::Headers::get().MethodValues.Post,
                  message->headers().Method()->value().getStringView());
        EXPECT_EQ(Http::Headers::get().ContentTypeValues.FormUrlEncoded,
                  message->headers().ContentType()->value().getStringView());
        EXPECT_NE("", message->headers().getContentLengthValue());
        EXPECT_TRUE(
            !message->headers().get(Http::CustomHeaders::get().Accept).empty() &&
            message->headers().get(Http::CustomHeaders::get().Accept)[0]->value().getStringView() ==
                Http::Headers::get().ContentTypeValues.Json);
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncGetAccessToken("a", "b", "c", "d", "e");
  EXPECT_EQ(1, callbacks_.size());
  EXPECT_CALL(*mock_callbacks_, onGetAccessTokenSuccess("golden ticket", _, _, 1000s));
  Http::MockAsyncClientRequest request(&cm_.thread_local_cluster_.async_client_);
  ASSERT_TRUE(popPendingCallback(
      [&](auto* callback) { callback->onSuccess(request, std::move(mock_response)); }));
}

// The token endpoint request carries ":scheme https" when the configured URI is https.
TEST_F(OAuth2ClientTest, SchemeHeaderSetFromHttpsUri) {
  EXPECT_LOG_CONTAINS("debug", "Dispatching OAuth request for access token.", {
    EXPECT_EQ("https", schemeForTokenEndpointUri("https://auth.com/oauth/token"));
  });
}

// The token endpoint request carries ":scheme http" when the configured URI is http.
TEST_F(OAuth2ClientTest, SchemeHeaderSetFromHttpUri) {
  EXPECT_LOG_CONTAINS("debug", "Dispatching OAuth request for access token.", {
    EXPECT_EQ("http", schemeForTokenEndpointUri("http://auth.com/oauth/token"));
  });
}

// A scheme-less configured URI leaves ":scheme" unset, preserving behavior for existing configs.
TEST_F(OAuth2ClientTest, SchemeHeaderNotSetForSchemelessUri) {
  EXPECT_LOG_CONTAINS("debug", "Dispatching OAuth request for access token.",
                      { EXPECT_EQ("", schemeForTokenEndpointUri("auth.com/oauth/token")); });
}

// With the runtime guard disabled, ":scheme" is left unset even for an https URI.
TEST_F(OAuth2ClientTest, SchemeHeaderNotSetWhenRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.oauth2_use_scheme_from_token_endpoint_uri", "false"}});
  EXPECT_LOG_CONTAINS("debug", "Dispatching OAuth request for access token.", {
    EXPECT_EQ("", schemeForTokenEndpointUri("https://auth.com/oauth/token"));
  });
}

TEST_F(OAuth2ClientTest, RequestAccessTokenMissingExpiresIn) {
  std::string json = R"EOF(
    {
      "access_token": "golden ticket"
    }
    )EOF";
  Http::ResponseHeaderMapPtr mock_response_headers{new Http::TestResponseHeaderMapImpl{
      {Http::Headers::get().Status.get(), "200"},
      {Http::Headers::get().ContentType.get(), "application/json"},
  }};
  Http::ResponseMessagePtr mock_response(
      new Http::ResponseMessageImpl(std::move(mock_response_headers)));
  mock_response->body().add(json);

  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncGetAccessToken("a", "b", "c", "d", "e");
  EXPECT_EQ(1, callbacks_.size());
  EXPECT_CALL(*mock_callbacks_, handleOAuthFailure(_, _))
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
  Http::MockAsyncClientRequest request(&cm_.thread_local_cluster_.async_client_);
  ASSERT_TRUE(popPendingCallback(
      [&](auto* callback) { callback->onSuccess(request, std::move(mock_response)); }));
}

TEST_F(OAuth2ClientTest, RequestAccessTokenDefaultExpiresIn) {
  std::string json = R"EOF(
    {
      "access_token": "golden ticket"
    }
    )EOF";
  Http::ResponseHeaderMapPtr mock_response_headers{new Http::TestResponseHeaderMapImpl{
      {Http::Headers::get().Status.get(), "200"},
      {Http::Headers::get().ContentType.get(), "application/json"},
  }};
  Http::ResponseMessagePtr mock_response(
      new Http::ResponseMessageImpl(std::move(mock_response_headers)));
  mock_response->body().add(json);

  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_ = std::make_shared<OAuth2ClientImpl>(cm_, uri_, nullptr, 2000s);
  client_->setCallbacks(*mock_callbacks_);
  client_->asyncGetAccessToken("a", "b", "c", "d", "e");
  EXPECT_EQ(1, callbacks_.size());
  EXPECT_CALL(*mock_callbacks_, onGetAccessTokenSuccess("golden ticket", _, _, 2000s));
  Http::MockAsyncClientRequest request(&cm_.thread_local_cluster_.async_client_);
  ASSERT_TRUE(popPendingCallback(
      [&](auto* callback) { callback->onSuccess(request, std::move(mock_response)); }));
}

TEST_F(OAuth2ClientTest, RequestAccessTokenIncompleteResponse) {
  std::string json = R"EOF(
    {
      "expires_in": 1000
    }
    )EOF";
  Http::ResponseHeaderMapPtr mock_response_headers{new Http::TestResponseHeaderMapImpl{
      {Http::Headers::get().Status.get(), "200"},
      {Http::Headers::get().ContentType.get(), "application/json"},
  }};
  Http::ResponseMessagePtr mock_response(
      new Http::ResponseMessageImpl(std::move(mock_response_headers)));
  mock_response->body().add(json);

  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncGetAccessToken("a", "b", "c", "d", "e");
  EXPECT_EQ(1, callbacks_.size());
  EXPECT_CALL(*mock_callbacks_, handleOAuthFailure(_, _))
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
  Http::MockAsyncClientRequest request(&cm_.thread_local_cluster_.async_client_);
  ASSERT_TRUE(popPendingCallback(
      [&](auto* callback) { callback->onSuccess(request, std::move(mock_response)); }));
}

TEST_F(OAuth2ClientTest, RequestAccessTokenErrorResponse) {
  Http::ResponseHeaderMapPtr mock_response_headers{new Http::TestResponseHeaderMapImpl{
      {Http::Headers::get().Status.get(), "500"},
      {Http::Headers::get().ContentType.get(), "application/json"},
  }};
  Http::ResponseMessagePtr mock_response(
      new Http::ResponseMessageImpl(std::move(mock_response_headers)));

  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncGetAccessToken("a", "b", "c", "d", "e");
  EXPECT_EQ(1, callbacks_.size());
  EXPECT_CALL(*mock_callbacks_, handleOAuthFailure(_, _))
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
  Http::MockAsyncClientRequest request(&cm_.thread_local_cluster_.async_client_);
  ASSERT_TRUE(popPendingCallback(
      [&](auto* callback) { callback->onSuccess(request, std::move(mock_response)); }));
}

TEST_F(OAuth2ClientTest, RequestAccessTokenInvalidResponse) {
  std::string json = R"EOF(
    {
      "expires_in": "some_string"
    }
    )EOF";
  Http::ResponseHeaderMapPtr mock_response_headers{new Http::TestResponseHeaderMapImpl{
      {Http::Headers::get().Status.get(), "200"},
      {Http::Headers::get().ContentType.get(), "application/json"},
  }};
  Http::ResponseMessagePtr mock_response(
      new Http::ResponseMessageImpl(std::move(mock_response_headers)));
  mock_response->body().add(json);

  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncGetAccessToken("a", "b", "c", "d", "e");
  EXPECT_EQ(1, callbacks_.size());
  EXPECT_CALL(*mock_callbacks_, handleOAuthFailure(_, _))
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
  Http::MockAsyncClientRequest request(&cm_.thread_local_cluster_.async_client_);
  ASSERT_TRUE(popPendingCallback(
      [&](auto* callback) { callback->onSuccess(request, std::move(mock_response)); }));
}

TEST_F(OAuth2ClientTest, RequestAccessTokenNetworkError) {
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncGetAccessToken("a", "b", "c", "d", "e");
  EXPECT_EQ(1, callbacks_.size());

  EXPECT_CALL(*mock_callbacks_, handleOAuthFailure(_, _))
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
  Http::MockAsyncClientRequest request(&cm_.thread_local_cluster_.async_client_);
  ASSERT_TRUE(popPendingCallback([&](auto* callback) {
    callback->onFailure(request, Http::AsyncClient::FailureReason::Reset);
  }));
}

TEST_F(OAuth2ClientTest, RequestAccessTokenUnhealthyUpstream) {
  Http::ResponseHeaderMapPtr mock_response_headers{new Http::TestResponseHeaderMapImpl{
      {Http::Headers::get().Status.get(), "503"},
  }};
  Http::ResponseMessagePtr mock_response(
      new Http::ResponseMessageImpl(std::move(mock_response_headers)));

  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        // if there is no healthy upstream, the request fails immediately
        cb.onSuccess(request_, std::move(mock_response));
        return nullptr;
      });

  client_->setCallbacks(*mock_callbacks_);
  EXPECT_CALL(*mock_callbacks_, handleOAuthFailure(_, _))
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
  client_->asyncGetAccessToken("a", "b", "c", "d", "e");
  EXPECT_EQ(client_->getState(), OAuth2Client::OAuthState::FailureStop);
}

TEST_F(OAuth2ClientTest, RequestAccessTokenSyncNetworkError) {
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        // send() calls onFailure synchronously (e.g. connection pool overflow)
        cb.onFailure(request_, Http::AsyncClient::FailureReason::Reset);
        return nullptr;
      });

  client_->setCallbacks(*mock_callbacks_);
  EXPECT_CALL(*mock_callbacks_, handleOAuthFailure(_, _))
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
  client_->asyncGetAccessToken("a", "b", "c", "d", "e");
  EXPECT_EQ(client_->getState(), OAuth2Client::OAuthState::FailureStop);
}

TEST_F(OAuth2ClientTest, RequestRefreshAccessTokenSuccess) {
  std::string json = R"EOF(
  {
    "access_token": "golden ticket",
    "expires_in": 1000
  }
  )EOF";
  Http::ResponseHeaderMapPtr mock_response_headers{new Http::TestResponseHeaderMapImpl{
      {Http::Headers::get().Status.get(), "200"},
      {Http::Headers::get().ContentType.get(), "application/json"},
  }};
  Http::ResponseMessagePtr mock_response(
      new Http::ResponseMessageImpl(std::move(mock_response_headers)));
  mock_response->body().add(json);

  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        EXPECT_EQ(Http::Headers::get().MethodValues.Post,
                  message->headers().Method()->value().getStringView());
        EXPECT_EQ(Http::Headers::get().ContentTypeValues.FormUrlEncoded,
                  message->headers().ContentType()->value().getStringView());
        EXPECT_NE("", message->headers().getContentLengthValue());
        EXPECT_TRUE(
            !message->headers().get(Http::CustomHeaders::get().Accept).empty() &&
            message->headers().get(Http::CustomHeaders::get().Accept)[0]->value().getStringView() ==
                Http::Headers::get().ContentTypeValues.Json);
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncRefreshAccessToken("a", "b", "c");
  EXPECT_EQ(1, callbacks_.size());
  EXPECT_CALL(*mock_callbacks_, onRefreshAccessTokenSuccess(_, _, _, _));
  Http::MockAsyncClientRequest request(&cm_.thread_local_cluster_.async_client_);
  ASSERT_TRUE(popPendingCallback(
      [&](auto* callback) { callback->onSuccess(request, std::move(mock_response)); }));
}

TEST_F(OAuth2ClientTest, RequestRefreshAccessTokenSuccessBasicAuthType) {
  std::string json = R"EOF(
{
  "access_token": "golden ticket",
  "expires_in": 1000
}
)EOF";
  Http::ResponseHeaderMapPtr mock_response_headers{new Http::TestResponseHeaderMapImpl{
      {Http::Headers::get().Status.get(), "200"},
      {Http::Headers::get().ContentType.get(), "application/json"},
  }};
  Http::ResponseMessagePtr mock_response(
      new Http::ResponseMessageImpl(std::move(mock_response_headers)));
  mock_response->body().add(json);

  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        EXPECT_EQ(Http::Headers::get().MethodValues.Post,
                  message->headers().Method()->value().getStringView());
        EXPECT_EQ(Http::Headers::get().ContentTypeValues.FormUrlEncoded,
                  message->headers().ContentType()->value().getStringView());
        EXPECT_NE("", message->headers().getContentLengthValue());
        EXPECT_TRUE(
            !message->headers().get(Http::CustomHeaders::get().Accept).empty() &&
            message->headers().get(Http::CustomHeaders::get().Accept)[0]->value().getStringView() ==
                Http::Headers::get().ContentTypeValues.Json);
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncRefreshAccessToken("a", "b", "c", AuthType::BasicAuth);
  EXPECT_EQ(1, callbacks_.size());
  EXPECT_CALL(*mock_callbacks_, onRefreshAccessTokenSuccess(_, _, _, _));
  Http::MockAsyncClientRequest request(&cm_.thread_local_cluster_.async_client_);
  ASSERT_TRUE(popPendingCallback(
      [&](auto* callback) { callback->onSuccess(request, std::move(mock_response)); }));
}

// Refresh tokens are commonly base64-ish and contain characters that are reserved in an
// x-www-form-urlencoded body. They must be encoded with the same reserved set as every other
// token endpoint request, including on the BASIC_AUTH path where the body carries no credentials.
TEST_F(OAuth2ClientTest, RequestRefreshAccessTokenBasicAuthEncodesRefreshToken) {
  EXPECT_CALL(request_, cancel()).Times(testing::AnyNumber());
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        EXPECT_EQ("grant_type=refresh_token&refresh_token=a%2Bb%2Fc%3D%26d",
                  message->bodyAsString());
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncRefreshAccessToken("a+b/c=&d", "client", "secret", AuthType::BasicAuth);
  EXPECT_EQ(1, callbacks_.size());
}

// When scopes are passed, the refresh request body carries a `scope` parameter after the
// credentials. Spaces (the RFC 6749 scope delimiter) and other reserved characters in scope
// values (such as Entra ID application ID URIs) must be form-encoded.
TEST_F(OAuth2ClientTest, RequestRefreshAccessTokenWithScopes) {
  EXPECT_CALL(request_, cancel()).Times(testing::AnyNumber());
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        EXPECT_EQ("grant_type=refresh_token&refresh_token=a&client_id=b&client_secret=c"
                  "&scope=openid%20offline_access%20https%3A%2F%2Fapp%2Faccess_as_user",
                  message->bodyAsString());
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncRefreshAccessToken("a", "b", "c", AuthType::UrlEncodedBody,
                                   "openid offline_access https://app/access_as_user");
  EXPECT_EQ(1, callbacks_.size());
}

// A literal `%` in a scope value must itself be percent-encoded. Otherwise the token endpoint
// form-decodes `%2F` to `/` and the refresh request asks for a different scope than the
// authorization request did.
TEST_F(OAuth2ClientTest, RequestRefreshAccessTokenWithScopesEncodesPercent) {
  EXPECT_CALL(request_, cancel()).Times(testing::AnyNumber());
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        EXPECT_EQ("grant_type=refresh_token&refresh_token=a&client_id=b&client_secret=c"
                  "&scope=https%3A%2F%2Fapp%2Ffiles%252Fread",
                  message->bodyAsString());
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncRefreshAccessToken("a", "b", "c", AuthType::UrlEncodedBody,
                                   "https://app/files%2Fread");
  EXPECT_EQ(1, callbacks_.size());
}

// The `scope` parameter is also appended on the BASIC_AUTH path, where the body carries no
// credentials.
TEST_F(OAuth2ClientTest, RequestRefreshAccessTokenBasicAuthWithScopes) {
  EXPECT_CALL(request_, cancel()).Times(testing::AnyNumber());
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        EXPECT_EQ("grant_type=refresh_token&refresh_token=a&scope=openid%20profile",
                  message->bodyAsString());
        EXPECT_FALSE(message->headers().get(Http::CustomHeaders::get().Authorization).empty());
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncRefreshAccessToken("a", "b", "c", AuthType::BasicAuth, "openid profile");
  EXPECT_EQ(1, callbacks_.size());
}

// Without scopes (the default), the refresh request body has no `scope` parameter.
TEST_F(OAuth2ClientTest, RequestRefreshAccessTokenWithoutScopes) {
  EXPECT_CALL(request_, cancel()).Times(testing::AnyNumber());
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        EXPECT_EQ("grant_type=refresh_token&refresh_token=a&client_id=b&client_secret=c",
                  message->bodyAsString());
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncRefreshAccessToken("a", "b", "c");
  EXPECT_EQ(1, callbacks_.size());
}

TEST_F(OAuth2ClientTest, RequestAccessTokenTlsClientAuthNoClientSecret) {
  EXPECT_CALL(request_, cancel()).Times(testing::AnyNumber());
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        const std::string body = message->body().toString();
        EXPECT_EQ(std::string::npos, body.find("client_secret="));
        EXPECT_THAT(body, HasSubstr("client_id=client_id"));
        EXPECT_TRUE(message->headers().get(Http::CustomHeaders::get().Authorization).empty());
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncGetAccessToken("auth_code", "client_id", "secret", "cb", "verifier",
                               AuthType::TlsClientAuth);
  EXPECT_EQ(1, callbacks_.size());
}

TEST_F(OAuth2ClientTest, RequestRefreshAccessTokenTlsClientAuthNoClientSecret) {
  EXPECT_CALL(request_, cancel()).Times(testing::AnyNumber());
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        const std::string body = message->body().toString();
        EXPECT_EQ(std::string::npos, body.find("client_secret="));
        EXPECT_THAT(body, HasSubstr("client_id=client_id"));
        EXPECT_TRUE(message->headers().get(Http::CustomHeaders::get().Authorization).empty());
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncRefreshAccessToken("refresh", "client_id", "secret", AuthType::TlsClientAuth);
  EXPECT_EQ(1, callbacks_.size());
}

TEST_F(OAuth2ClientTest, RequestRefreshAccessTokenErrorResponse) {
  Http::ResponseHeaderMapPtr mock_response_headers{new Http::TestResponseHeaderMapImpl{
      {Http::Headers::get().Status.get(), "500"},
      {Http::Headers::get().ContentType.get(), "application/json"},
  }};
  Http::ResponseMessagePtr mock_response(
      new Http::ResponseMessageImpl(std::move(mock_response_headers)));

  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncRefreshAccessToken("a", "b", "c");
  EXPECT_EQ(1, callbacks_.size());
  EXPECT_CALL(*mock_callbacks_, onRefreshAccessTokenFailure())
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
  Http::MockAsyncClientRequest request(&cm_.thread_local_cluster_.async_client_);
  ASSERT_TRUE(popPendingCallback(
      [&](auto* callback) { callback->onSuccess(request, std::move(mock_response)); }));
}

TEST_F(OAuth2ClientTest, RequestRefreshAccessTokenNetworkError) {
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncRefreshAccessToken("a", "b", "c");
  EXPECT_EQ(1, callbacks_.size());

  EXPECT_CALL(*mock_callbacks_, onRefreshAccessTokenFailure())
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
  Http::MockAsyncClientRequest request(&cm_.thread_local_cluster_.async_client_);
  ASSERT_TRUE(popPendingCallback([&](auto* callback) {
    callback->onFailure(request, Http::AsyncClient::FailureReason::Reset);
  }));
}

TEST_F(OAuth2ClientTest, RequestRefreshAccessTokenUnhealthyUpstream) {
  Http::ResponseHeaderMapPtr mock_response_headers{new Http::TestResponseHeaderMapImpl{
      {Http::Headers::get().Status.get(), "503"},
  }};
  Http::ResponseMessagePtr mock_response(
      new Http::ResponseMessageImpl(std::move(mock_response_headers)));

  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        // if there is no healthy upstream, the request fails immediately
        cb.onSuccess(request_, std::move(mock_response));
        return nullptr;
      });

  client_->setCallbacks(*mock_callbacks_);
  EXPECT_CALL(*mock_callbacks_, onRefreshAccessTokenFailure())
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
  client_->asyncRefreshAccessToken("a", "b", "c");
  EXPECT_EQ(client_->getState(), OAuth2Client::OAuthState::FailureStop);
}

TEST_F(OAuth2ClientTest, RequestRefreshAccessTokenUnhealthyUpstreamAllowFailed) {
  Http::ResponseHeaderMapPtr mock_response_headers{new Http::TestResponseHeaderMapImpl{
      {Http::Headers::get().Status.get(), "503"},
  }};
  Http::ResponseMessagePtr mock_response(
      new Http::ResponseMessageImpl(std::move(mock_response_headers)));

  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        cb.onSuccess(request_, std::move(mock_response));
        return nullptr;
      });

  client_->setCallbacks(*mock_callbacks_);
  EXPECT_CALL(*mock_callbacks_, onRefreshAccessTokenFailure())
      .WillOnce(Return(Http::FilterHeadersStatus::Continue));
  client_->asyncRefreshAccessToken("a", "b", "c");
  EXPECT_EQ(client_->getState(), OAuth2Client::OAuthState::FailureContinue);
}

TEST_F(OAuth2ClientTest, RequestRefreshAccessTokenSyncNetworkError) {
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        // send() calls onFailure synchronously (e.g. connection pool overflow)
        cb.onFailure(request_, Http::AsyncClient::FailureReason::Reset);
        return nullptr;
      });

  client_->setCallbacks(*mock_callbacks_);
  EXPECT_CALL(*mock_callbacks_, onRefreshAccessTokenFailure())
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
  client_->asyncRefreshAccessToken("a", "b", "c");
  EXPECT_EQ(client_->getState(), OAuth2Client::OAuthState::FailureStop);
}

TEST_F(OAuth2ClientTest, RequestRefreshAccessTokenSyncNetworkErrorAllowFailed) {
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        cb.onFailure(request_, Http::AsyncClient::FailureReason::Reset);
        return nullptr;
      });

  client_->setCallbacks(*mock_callbacks_);
  EXPECT_CALL(*mock_callbacks_, onRefreshAccessTokenFailure())
      .WillOnce(Return(Http::FilterHeadersStatus::Continue));
  client_->asyncRefreshAccessToken("a", "b", "c");
  EXPECT_EQ(client_->getState(), OAuth2Client::OAuthState::FailureContinue);
}

// Tests that when an async refresh token failure occurs on the allow-failed path,
// handleRefreshTokenFailure calls continueDecoding() since the request was already dispatched.
TEST_F(OAuth2ClientTest, RequestRefreshAccessTokenNetworkErrorAllowFailedContinueDecoding) {
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_.push_back(&cb);
        return &request_;
      });

  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks;
  client_->setDecoderFilterCallbacks(decoder_callbacks);
  client_->setCallbacks(*mock_callbacks_);
  client_->asyncRefreshAccessToken("a", "b", "c");
  EXPECT_EQ(1, callbacks_.size());

  EXPECT_CALL(*mock_callbacks_, onRefreshAccessTokenFailure())
      .WillOnce(Return(Http::FilterHeadersStatus::Continue));
  EXPECT_CALL(decoder_callbacks, continueDecoding());
  Http::MockAsyncClientRequest request(&cm_.thread_local_cluster_.async_client_);
  ASSERT_TRUE(popPendingCallback([&](auto* callback) {
    callback->onFailure(request, Http::AsyncClient::FailureReason::Reset);
  }));
}

class OAuth2ClientAssertionTest : public OAuth2ClientTest,
                                  public testing::WithParamInterface<AuthType> {};

INSTANTIATE_TEST_SUITE_P(AuthTypes, OAuth2ClientAssertionTest,
                         testing::Values(AuthType::PrivateKeyJwt, AuthType::ClientAssertion));

TEST_P(OAuth2ClientAssertionTest, RequestAccessTokenHasClientAssertion) {
  EXPECT_CALL(request_, cancel()).Times(testing::AnyNumber());
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        const std::string body = message->body().toString();
        EXPECT_EQ(std::string::npos, body.find("client_secret="));
        EXPECT_THAT(body, HasSubstr("client_id=client_id"));
        EXPECT_THAT(body, HasSubstr("client_assertion_type=urn%3Aietf%3Aparams%3Aoauth%3Aclient-"
                                    "assertion-type%3Ajwt-bearer"));
        EXPECT_THAT(body, HasSubstr("client_assertion=test.jwt.assertion%2B%2F%3D"));
        EXPECT_TRUE(message->headers().get(Http::CustomHeaders::get().Authorization).empty());
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncGetAccessToken("auth_code", "client_id", "test.jwt.assertion+/=", "cb", "verifier",
                               GetParam());
  EXPECT_EQ(1, callbacks_.size());
}

TEST_P(OAuth2ClientAssertionTest, RequestRefreshAccessTokenHasClientAssertion) {
  EXPECT_CALL(request_, cancel()).Times(testing::AnyNumber());
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        const std::string body = message->body().toString();
        EXPECT_EQ(std::string::npos, body.find("client_secret="));
        EXPECT_THAT(body, HasSubstr("client_id=client_id"));
        EXPECT_THAT(body, HasSubstr("client_assertion_type=urn%3Aietf%3Aparams%3Aoauth%3Aclient-"
                                    "assertion-type%3Ajwt-bearer"));
        EXPECT_THAT(body, HasSubstr("client_assertion=test.jwt.assertion%2B%2F%3D"));
        EXPECT_TRUE(message->headers().get(Http::CustomHeaders::get().Authorization).empty());
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncRefreshAccessToken("refresh", "client_id", "test.jwt.assertion+/=", GetParam());
  EXPECT_EQ(1, callbacks_.size());
}

TEST_F(OAuth2ClientTest, RequestRefreshAccessTokenNetworkErrorDoubleCallStateInvalid) {
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncRefreshAccessToken("a", "b", "c");
  EXPECT_EQ(1, callbacks_.size());

  EXPECT_CALL(*mock_callbacks_, onRefreshAccessTokenFailure())
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
  Http::MockAsyncClientRequest request(&cm_.thread_local_cluster_.async_client_);
  ASSERT_TRUE(popPendingCallback([&](auto* callback) {
    callback->onFailure(request, Http::AsyncClient::FailureReason::Reset);
    EXPECT_DEATH(callback->onFailure(request, Http::AsyncClient::FailureReason::Reset),
                 "Malformed oauth client state");
  }));
}

TEST_F(OAuth2ClientTest, NoCluster) {
  ON_CALL(cm_, getThreadLocalCluster("auth")).WillByDefault(Return(nullptr));
  client_->setCallbacks(*mock_callbacks_);
  EXPECT_CALL(*mock_callbacks_, handleOAuthFailure(_, _))
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
  client_->asyncGetAccessToken("a", "b", "c", "d", "e");
  EXPECT_EQ(client_->getState(), OAuth2Client::OAuthState::FailureStop);
  EXPECT_EQ(0, callbacks_.size());
}

TEST_F(OAuth2ClientTest, NoClusterRefreshToken) {
  ON_CALL(cm_, getThreadLocalCluster("auth")).WillByDefault(Return(nullptr));
  client_->setCallbacks(*mock_callbacks_);
  EXPECT_CALL(*mock_callbacks_, handleOAuthFailure(_, _))
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
  client_->asyncRefreshAccessToken("refresh", "b", "c");
  EXPECT_EQ(client_->getState(), OAuth2Client::OAuthState::FailureStop);
  EXPECT_EQ(0, callbacks_.size());
}

TEST_F(OAuth2ClientTest, NoClusterRefreshTokenAllowFailed) {
  ON_CALL(cm_, getThreadLocalCluster("auth")).WillByDefault(Return(nullptr));
  client_->setCallbacks(*mock_callbacks_);
  EXPECT_CALL(*mock_callbacks_, handleOAuthFailure(_, _))
      .WillOnce(Return(Http::FilterHeadersStatus::Continue));
  client_->asyncRefreshAccessToken("refresh", "b", "c");
  EXPECT_EQ(client_->getState(), OAuth2Client::OAuthState::FailureContinue);
  EXPECT_EQ(0, callbacks_.size());
}

TEST_F(OAuth2ClientTest, RequestAccessTokenRetryPolicy) {
  envoy::config::route::v3::RetryPolicy retry_policy;
  retry_policy.set_retry_on("5xx,reset");
  retry_policy.mutable_retry_back_off()->mutable_base_interval()->set_seconds(1);
  retry_policy.mutable_retry_back_off()->mutable_max_interval()->set_seconds(10);
  retry_policy.mutable_num_retries()->set_value(5);

  testing::NiceMock<Server::Configuration::MockServerFactoryContext> server_factory_context;
  auto parsed_retry_policy = Router::RetryPolicyImpl::create(
      retry_policy, ProtobufMessage::getNullValidationVisitor(), server_factory_context);

  client_ =
      std::make_shared<OAuth2ClientImpl>(cm_, uri_, std::move(parsed_retry_policy.value()), 2000s);

  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillOnce(
          [&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks&,
              const Http::AsyncClient::RequestOptions& options) -> Http::AsyncClient::Request* {
            EXPECT_TRUE(options.parsed_retry_policy != nullptr);
            EXPECT_TRUE(options.buffer_body_for_retry);
            EXPECT_EQ(options.parsed_retry_policy->numRetries(), 5);
            EXPECT_TRUE(options.parsed_retry_policy->baseInterval().has_value());
            EXPECT_TRUE(options.parsed_retry_policy->maxInterval().has_value());
            EXPECT_EQ(options.parsed_retry_policy->baseInterval().value().count(), 1 * 1000);
            EXPECT_EQ(options.parsed_retry_policy->maxInterval().value().count(), 10 * 1000);
            const auto retry_on = options.parsed_retry_policy->retryOn();
            EXPECT_TRUE(retry_on & Router::RetryPolicy::RETRY_ON_5XX);
            EXPECT_TRUE(retry_on & Router::RetryPolicy::RETRY_ON_RESET);
            return nullptr;
          });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncGetAccessToken("a", "b", "c", "d", "e");
}

TEST_F(OAuth2ClientTest, TestGetAccessTokenPlusInSecret) {
  EXPECT_CALL(request_, cancel()).Times(testing::AnyNumber());
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        const std::string body = message->body().toString();
        EXPECT_THAT(body, HasSubstr("client_secret=abc%2Bdef"));
        EXPECT_EQ(std::string::npos, body.find("client_secret=abc+def"));
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncGetAccessToken("auth_code", "client_id", "abc+def", "http://cb", "verifier");
  EXPECT_EQ(1, callbacks_.size());
}

TEST_F(OAuth2ClientTest, TestGetAccessTokenPlusInClientId) {
  EXPECT_CALL(request_, cancel()).Times(testing::AnyNumber());
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        const std::string body = message->body().toString();
        EXPECT_THAT(body, HasSubstr("client_id=id%2Btest"));
        EXPECT_EQ(std::string::npos, body.find("client_id=id+test"));
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncGetAccessToken("auth_code", "id+test", "secret", "http://cb", "verifier");
  EXPECT_EQ(1, callbacks_.size());
}

TEST_F(OAuth2ClientTest, TestRefreshAccessTokenPlusInRefreshToken) {
  EXPECT_CALL(request_, cancel()).Times(testing::AnyNumber());
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr& message, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        const std::string body = message->body().toString();
        EXPECT_THAT(body, HasSubstr("refresh_token=tok%2Ben"));
        EXPECT_EQ(std::string::npos, body.find("refresh_token=tok+en"));
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncRefreshAccessToken("tok+en", "client_id", "secret");
  EXPECT_EQ(1, callbacks_.size());
}

TEST_F(OAuth2ClientTest, CancelSuppressesLateOnSuccess) {
  EXPECT_CALL(request_, cancel());
  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncGetAccessToken("a", "b", "c", "d", "e");
  EXPECT_EQ(1, callbacks_.size());

  EXPECT_CALL(*mock_callbacks_, onGetAccessTokenSuccess(_, _, _, _)).Times(0);
  EXPECT_CALL(*mock_callbacks_, handleOAuthFailure(_, _)).Times(0);

  client_->cancel();

  std::string json = R"EOF(
    {
      "access_token": "late",
      "expires_in": 1000
    }
    )EOF";
  Http::ResponseHeaderMapPtr mock_response_headers{new Http::TestResponseHeaderMapImpl{
      {Http::Headers::get().Status.get(), "200"},
      {Http::Headers::get().ContentType.get(), "application/json"},
  }};
  Http::ResponseMessagePtr mock_response(
      new Http::ResponseMessageImpl(std::move(mock_response_headers)));
  mock_response->body().add(json);

  Http::MockAsyncClientRequest request(&cm_.thread_local_cluster_.async_client_);
  ASSERT_TRUE(popPendingCallback(
      [&](auto* callback) { callback->onSuccess(request, std::move(mock_response)); }));
}

// Test fixture that wires decoder filter callbacks carrying a stream request id, so the OAuth
// client's application log lines can be checked for the RequestId tag.
class OAuth2ClientLogTagsTest : public OAuth2ClientTest {
public:
  static constexpr absl::string_view RequestId = "a765d063-2c3d-4b19-92d4-4486a16e7f50";

  OAuth2ClientLogTagsTest() : id_provider_(std::string(RequestId)) {
    client_->setDecoderFilterCallbacks(decoder_callbacks_);
    client_->setCallbacks(*mock_callbacks_);
  }

  // Makes the stream report the request id above. Not called by the tests covering the case where
  // the stream has no request id provider.
  void setStreamRequestId() {
    EXPECT_CALL(decoder_callbacks_.stream_info_, getStreamIdProvider())
        .WillRepeatedly(Return(makeOptRef<const StreamInfo::StreamIdProvider>(id_provider_)));
  }

  // Queues the async client callback rather than completing the request inline.
  void expectQueuedRequest() {
    EXPECT_CALL(request_, cancel()).Times(testing::AnyNumber());
    EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
        .WillRepeatedly(
            [&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
              callbacks_.push_back(&cb);
              return &request_;
            });
  }

  static std::string expectedTag() { return absl::StrCat("\"RequestId\":\"", RequestId, "\""); }

  NiceMock<Http::MockStreamDecoderFilterCallbacks> decoder_callbacks_;
  StreamInfo::StreamIdProviderImpl id_provider_;
};

/**
 * Scenario: the client dispatches a token exchange request for an authorization code.
 *
 * Expected behavior: the dispatch log line carries a RequestId tag matching the stream's request
 * id, so it can be correlated with the access log and with the OAuth2 filter's own log lines.
 */
TEST_F(OAuth2ClientLogTagsTest, LogsRequestIdTagOnAccessTokenDispatch) {
  setStreamRequestId();
  expectQueuedRequest();

  EXPECT_LOG_CONTAINS("debug", expectedTag(),
                      { client_->asyncGetAccessToken("a", "b", "c", "d", "e"); });
}

/**
 * Scenario: the client dispatches a token exchange request using a refresh token.
 *
 * Expected behavior: the dispatch log line carries the RequestId tag.
 */
TEST_F(OAuth2ClientLogTagsTest, LogsRequestIdTagOnRefreshTokenDispatch) {
  setStreamRequestId();
  expectQueuedRequest();

  EXPECT_LOG_CONTAINS("debug", expectedTag(), { client_->asyncRefreshAccessToken("a", "b", "c"); });
}

/**
 * Scenario: the authorization server rejects the token exchange with a non-200 response.
 *
 * Expected behavior: the response code and response body log lines carry the RequestId tag.
 */
TEST_F(OAuth2ClientLogTagsTest, LogsRequestIdTagOnNonSuccessResponse) {
  setStreamRequestId();
  expectQueuedRequest();

  client_->asyncGetAccessToken("a", "b", "c", "d", "e");
  EXPECT_EQ(1, callbacks_.size());

  Http::ResponseHeaderMapPtr mock_response_headers{
      new Http::TestResponseHeaderMapImpl{{Http::Headers::get().Status.get(), "403"}}};
  Http::ResponseMessagePtr mock_response(
      new Http::ResponseMessageImpl(std::move(mock_response_headers)));
  mock_response->body().add("invalid_grant");

  EXPECT_CALL(*mock_callbacks_, handleOAuthFailure(_, _))
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));

  Http::MockAsyncClientRequest request(&cm_.thread_local_cluster_.async_client_);
  // The tags are serialized in map order (ConnectionId, RequestId, StreamId) ahead of the message,
  // so assert the tag and the tagged messages separately rather than as one substring.
  const ExpectedLogMessages expected{{"debug", expectedTag()},
                                     {"debug", "] Oauth response code: 403"},
                                     {"debug", "] Oauth response body: invalid_grant"}};
  EXPECT_LOG_CONTAINS_ALL_OF(expected, {
    ASSERT_TRUE(popPendingCallback(
        [&](auto* callback) { callback->onSuccess(request, std::move(mock_response)); }));
  });
}

/**
 * Scenario: the token exchange request fails at the transport level.
 *
 * Expected behavior: the failure log line carries the RequestId tag.
 */
TEST_F(OAuth2ClientLogTagsTest, LogsRequestIdTagOnRequestFailure) {
  setStreamRequestId();
  expectQueuedRequest();

  client_->asyncGetAccessToken("a", "b", "c", "d", "e");
  EXPECT_EQ(1, callbacks_.size());

  EXPECT_CALL(*mock_callbacks_, handleOAuthFailure(_, _))
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));

  Http::MockAsyncClientRequest request(&cm_.thread_local_cluster_.async_client_);
  EXPECT_LOG_CONTAINS("debug", expectedTag(), {
    ASSERT_TRUE(popPendingCallback([&](auto* callback) {
      callback->onFailure(request, Http::AsyncClient::FailureReason::Reset);
    }));
  });
}

/**
 * Scenario: the stream has no request id provider.
 *
 * Expected behavior: the client still logs, but the log line carries no RequestId tag.
 */
TEST_F(OAuth2ClientLogTagsTest, NoRequestIdTagWhenProviderAbsent) {
  // The default MockStreamInfo returns an empty StreamIdProvider, so no RequestId is emitted.
  expectQueuedRequest();

  EXPECT_LOG_NOT_CONTAINS("debug", "RequestId",
                          { client_->asyncGetAccessToken("a", "b", "c", "d", "e"); });
}

// A response without a :status header must not crash and must be handled as a failure.
TEST_F(OAuth2ClientTest, RequestAccessTokenNoStatus) {
  Http::ResponseHeaderMapPtr mock_response_headers{new Http::TestResponseHeaderMapImpl{
      {Http::Headers::get().ContentType.get(), "application/json"},
  }};
  Http::ResponseMessagePtr mock_response(
      new Http::ResponseMessageImpl(std::move(mock_response_headers)));

  EXPECT_CALL(cm_.thread_local_cluster_.async_client_, send_(_, _, _))
      .WillRepeatedly([&](Http::RequestMessagePtr&, Http::AsyncClient::Callbacks& cb,
                          const Http::AsyncClient::RequestOptions&) -> Http::AsyncClient::Request* {
        callbacks_.push_back(&cb);
        return &request_;
      });

  client_->setCallbacks(*mock_callbacks_);
  client_->asyncGetAccessToken("a", "b", "c", "d", "e");
  EXPECT_EQ(1, callbacks_.size());
  EXPECT_CALL(*mock_callbacks_, handleOAuthFailure(_, _))
      .WillOnce(Return(Http::FilterHeadersStatus::StopIteration));
  Http::MockAsyncClientRequest request(&cm_.thread_local_cluster_.async_client_);
  ASSERT_TRUE(popPendingCallback(
      [&](auto* callback) { callback->onSuccess(request, std::move(mock_response)); }));
}

} // namespace Oauth2
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy
