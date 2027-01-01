#include "source/common/common/hex.h"
#include "source/common/http/utility.h"
#include "source/common/network/io_socket_handle_impl.h"
#include "source/common/network/listener_filter_buffer_impl.h"
#include "source/extensions/filters/listener/http_inspector/http_inspector.h"

#include "test/mocks/api/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/threadsafe_singleton_injector.h"
#include "test/test_common/utility.h"

#include "gtest/gtest.h"

using testing::_;
using testing::InSequence;
using testing::NiceMock;
using testing::Return;
using testing::ReturnNew;
using testing::ReturnRef;
using testing::SaveArg;

namespace Envoy {
namespace Extensions {
namespace ListenerFilters {
namespace HttpInspector {
namespace {

// See https://github.com/envoyproxy/envoy/issues/21245.
enum class Http1ParserImpl {
  HttpParser, // http-parser from node.js
  BalsaParser // Balsa from QUICHE
};

// Allows pretty printed test names.
static std::string http1ParserImplToString(Http1ParserImpl impl) {
  switch (impl) {
  case Http1ParserImpl::HttpParser:
    return "HttpParser";
  case Http1ParserImpl::BalsaParser:
    return "BalsaParser";
  }
  return "UnknownHttp1Impl";
}

std::string testParamToString(const ::testing::TestParamInfo<Http1ParserImpl>& info) {
  return http1ParserImplToString(info.param);
}

class HttpInspectorTest : public testing::TestWithParam<Http1ParserImpl> {
public:
  HttpInspectorTest()
      : cfg_(std::make_shared<Config>(*store_.rootScope())),
        io_handle_(
            Network::SocketInterfaceImpl::makePlatformSpecificSocket(42, false, std::nullopt, {})),
        parser_impl_(GetParam()) {
    // Do not try to close fake socket descriptor.
    ON_CALL(os_sys_calls_, close(_)).WillByDefault(testing::Return(Api::SysCallIntResult{0, 0}));
  }

  void init() {
    if (parser_impl_ == Http1ParserImpl::BalsaParser) {
      scoped_runtime_.mergeValues(
          {{"envoy.reloadable_features.http_inspector_use_balsa_parser", "true"}});
    } else {
      scoped_runtime_.mergeValues(
          {{"envoy.reloadable_features.http_inspector_use_balsa_parser", "false"}});
    }

    filter_ = std::make_unique<Filter>(cfg_);

    EXPECT_CALL(cb_, socket()).WillRepeatedly(ReturnRef(socket_));
    EXPECT_CALL(socket_, detectedTransportProtocol()).WillRepeatedly(Return("raw_buffer"));
    EXPECT_CALL(cb_, dispatcher()).WillRepeatedly(ReturnRef(dispatcher_));
    EXPECT_CALL(testing::Const(socket_), ioHandle()).WillRepeatedly(ReturnRef(*io_handle_));
    EXPECT_CALL(socket_, ioHandle()).WillRepeatedly(ReturnRef(*io_handle_));
    EXPECT_CALL(dispatcher_,
                createFileEvent_(_, _, Event::PlatformDefaultTriggerType,
                                 Event::FileReadyType::Read | Event::FileReadyType::Closed))
        .WillOnce(
            DoAll(SaveArg<1>(&file_event_callback_), ReturnNew<NiceMock<Event::MockFileEvent>>()));
    buffer_ = std::make_unique<Network::ListenerFilterBufferImpl>(
        *io_handle_, dispatcher_, [](bool) {}, [](Network::ListenerFilterBuffer&) {},
        Config::DEFAULT_INITIAL_BUFFER_SIZE == 0, Config::DEFAULT_INITIAL_BUFFER_SIZE);
  }

  void testHttpInspectMultipleReadsNotFound(absl::string_view header, bool http2 = false) {
    init();
    const std::vector<uint8_t> data = Hex::decode(std::string(header));
    {
      InSequence s;

#ifdef WIN32
      EXPECT_CALL(os_sys_calls_, recv(_, _, _, _))
          .WillOnce(Return(Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN}));
      if (http2) {
        for (size_t i = 0; i < data.size(); i++) {
          EXPECT_CALL(os_sys_calls_, recv(_, _, _, _))
              .WillOnce(
                  [&data, i](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
                    ASSERT(length >= data.size());
                    memcpy(buffer, data.data() + i, 1);
                    return Api::SysCallSizeResult{ssize_t(1), 0};
                  })
              .WillOnce(Return(Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN}));
        }
      } else {
        for (size_t i = 0; i < header.size(); i++) {
          EXPECT_CALL(os_sys_calls_, recv(_, _, _, _))
              .WillOnce([&header, i](os_fd_t, void* buffer, size_t length,
                                     int) -> Api::SysCallSizeResult {
                ASSERT(length >= header.size());
                memcpy(buffer, header.data() + i, 1);
                return Api::SysCallSizeResult{ssize_t(1), 0};
              })
              .WillOnce(Return(Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN}));
        }
      }
#else
      EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK)).WillOnce([]() {
        return Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN};
      });
      if (http2) {
        for (size_t i = 1; i <= data.size(); i++) {
          EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK))
              .WillOnce(
                  [&data, i](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
                    ASSERT(length >= i);
                    memcpy(buffer, data.data(), i);
                    return Api::SysCallSizeResult{ssize_t(i), 0};
                  });
        }
      } else {
        for (size_t i = 1; i <= header.size(); i++) {
          EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK))
              .WillOnce([&header, i](os_fd_t, void* buffer, size_t length,
                                     int) -> Api::SysCallSizeResult {
                ASSERT(length >= i);
                memcpy(buffer, header.data(), i);
                return Api::SysCallSizeResult{ssize_t(i), 0};
              });
        }
      }
#endif
    }
    bool got_continue = false;
    EXPECT_CALL(socket_, setRequestedApplicationProtocols(_)).Times(0);
    auto accepted = filter_->onAccept(cb_);
    EXPECT_EQ(accepted, Network::FilterStatus::StopIteration);
    while (!got_continue) {
      ASSERT_OK(file_event_callback_(Event::FileReadyType::Read));
      auto status = filter_->onData(*buffer_);
      if (status == Network::FilterStatus::Continue) {
        got_continue = true;
      }
    }

    EXPECT_EQ(1, cfg_->stats().http_not_found_.value());
  }

  void testHttpInspectMultipleReadsFound(absl::string_view header, absl::string_view alpn) {
    init();
    const std::vector<absl::string_view> alpn_protos{alpn};
    const std::vector<uint8_t> data = Hex::decode(std::string(header));
    {
      InSequence s;

#ifdef WIN32
      EXPECT_CALL(os_sys_calls_, recv(_, _, _, _))
          .WillOnce(Return(Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN}));
      if (alpn == Http::Utility::AlpnNames::get().Http2c) {
        for (size_t i = 0; i < 24; i++) {
          EXPECT_CALL(os_sys_calls_, recv(_, _, _, _))
              .WillOnce(
                  [&data, i](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
                    ASSERT(length >= data.size());
                    memcpy(buffer, data.data() + i, 1);
                    return Api::SysCallSizeResult{ssize_t(1), 0};
                  })
              .WillOnce(Return(Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN}));
        }
      } else {
        for (size_t i = 0; i < header.size(); i++) {
          EXPECT_CALL(os_sys_calls_, recv(_, _, _, _))
              .WillOnce([&header, i](os_fd_t, void* buffer, size_t length,
                                     int) -> Api::SysCallSizeResult {
                ASSERT(length >= header.size());
                memcpy(buffer, header.data() + i, 1);
                return Api::SysCallSizeResult{ssize_t(1), 0};
              })
              .WillOnce(Return(Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN}));
        }
      }
#else
      EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK)).WillOnce([]() {
        return Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN};
      });

      if (alpn == Http::Utility::AlpnNames::get().Http2c) {
        for (size_t i = 0; i <= 24; i++) {
          EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK))
              .WillOnce(
                  [&data, i](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
                    ASSERT(length >= i);
                    memcpy(buffer, data.data(), i);
                    return Api::SysCallSizeResult{ssize_t(i), 0};
                  });
        }
      } else {
        for (size_t i = 0; i <= header.size(); i++) {
          EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK))
              .WillOnce([&header, i](os_fd_t, void* buffer, size_t length,
                                     int) -> Api::SysCallSizeResult {
                ASSERT(length >= i);
                memcpy(buffer, header.data(), i);
                return Api::SysCallSizeResult{ssize_t(i), 0};
              });
        }
      }
#endif
    }

    bool got_continue = false;
    EXPECT_CALL(socket_, setRequestedApplicationProtocols(alpn_protos));
    auto accepted = filter_->onAccept(cb_);
    EXPECT_EQ(accepted, Network::FilterStatus::StopIteration);
    while (!got_continue) {
      ASSERT_OK(file_event_callback_(Event::FileReadyType::Read));
      auto status = filter_->onData(*buffer_);
      if (status == Network::FilterStatus::Continue) {
        got_continue = true;
      }
    }
    if (alpn == Http::Utility::AlpnNames::get().Http11) {
      EXPECT_EQ(1, cfg_->stats().http11_found_.value());
    } else if (alpn == Http::Utility::AlpnNames::get().Http10) {
      EXPECT_EQ(1, cfg_->stats().http10_found_.value());
    } else if (alpn == Http::Utility::AlpnNames::get().Http2c) {
      EXPECT_EQ(1, cfg_->stats().http2_found_.value());
    } else {
      EXPECT_EQ(alpn, "unknow alpn");
    }
  }

  void testHttpInspectFound(absl::string_view header, absl::string_view alpn) {
    init();
    std::vector<uint8_t> data = Hex::decode(std::string(header));
#ifdef WIN32
    if (alpn == Http::Utility::AlpnNames::get().Http2c) {
      EXPECT_CALL(os_sys_calls_, recv(_, _, _, _))
          .WillOnce([&data](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
            ASSERT(length >= data.size());
            memcpy(buffer, data.data(), data.size());
            return Api::SysCallSizeResult{ssize_t(data.size()), 0};
          })
          .WillOnce(Return(Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN}));
    } else {
      EXPECT_CALL(os_sys_calls_, recv(_, _, _, _))
          .WillOnce([&header](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
            ASSERT(length >= header.size());
            memcpy(buffer, header.data(), header.size());
            return Api::SysCallSizeResult{ssize_t(header.size()), 0};
          })
          .WillOnce(Return(Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN}));
    }
#else
    if (alpn == Http::Utility::AlpnNames::get().Http2c) {
      EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK))
          .WillOnce([&data](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
            ASSERT(length >= data.size());
            memcpy(buffer, data.data(), data.size());
            return Api::SysCallSizeResult{ssize_t(data.size()), 0};
          });
    } else {
      EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK))
          .WillOnce([&header](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
            ASSERT(length >= header.size());
            memcpy(buffer, header.data(), header.size());
            return Api::SysCallSizeResult{ssize_t(header.size()), 0};
          });
    }
#endif
    const std::vector<absl::string_view> alpn_protos{alpn};

    EXPECT_CALL(socket_, setRequestedApplicationProtocols(alpn_protos));
    auto accepted = filter_->onAccept(cb_);
    EXPECT_EQ(accepted, Network::FilterStatus::StopIteration);
    ASSERT_OK(file_event_callback_(Event::FileReadyType::Read));
    auto status = filter_->onData(*buffer_);
    EXPECT_EQ(status, Network::FilterStatus::Continue);
    if (alpn == Http::Utility::AlpnNames::get().Http11) {
      EXPECT_EQ(1, cfg_->stats().http11_found_.value());
    } else if (alpn == Http::Utility::AlpnNames::get().Http10) {
      EXPECT_EQ(1, cfg_->stats().http10_found_.value());
    } else if (alpn == Http::Utility::AlpnNames::get().Http2c) {
      EXPECT_EQ(1, cfg_->stats().http2_found_.value());
    } else {
      EXPECT_EQ(alpn, "unknow alpn");
    }
  }

  void testHttpInspectNotFound(absl::string_view header, bool http2 = false) {
    init();
    std::vector<uint8_t> data = Hex::decode(std::string(header));
#ifdef WIN32
    if (http2) {
      EXPECT_CALL(os_sys_calls_, recv(_, _, _, _))
          .WillOnce([&data](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
            ASSERT(length >= data.size());
            memcpy(buffer, data.data(), data.size());
            return Api::SysCallSizeResult{ssize_t(data.size()), 0};
          })
          .WillOnce(Return(Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN}));
    } else {
      EXPECT_CALL(os_sys_calls_, recv(_, _, _, _))
          .WillOnce([&header](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
            ASSERT(length >= header.size());
            memcpy(buffer, header.data(), header.size());
            return Api::SysCallSizeResult{ssize_t(header.size()), 0};
          })
          .WillOnce(Return(Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN}));
    }
#else
    if (http2) {
      EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK))
          .WillOnce([&data](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
            ASSERT(length >= data.size());
            memcpy(buffer, data.data(), data.size());
            return Api::SysCallSizeResult{ssize_t(data.size()), 0};
          });
    } else {
      EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK))
          .WillOnce([&header](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
            ASSERT(length >= header.size());
            memcpy(buffer, header.data(), header.size());
            return Api::SysCallSizeResult{ssize_t(header.size()), 0};
          });
    }
#endif
    EXPECT_CALL(socket_, setRequestedApplicationProtocols(_)).Times(0);
    auto accepted = filter_->onAccept(cb_);
    EXPECT_EQ(accepted, Network::FilterStatus::StopIteration);
    ASSERT_OK(file_event_callback_(Event::FileReadyType::Read));
    auto status = filter_->onData(*buffer_);
    EXPECT_EQ(status, Network::FilterStatus::Continue);
    EXPECT_EQ(1, cfg_->stats().http_not_found_.value());
  }

  NiceMock<Api::MockOsSysCalls> os_sys_calls_;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls_{&os_sys_calls_};
  Stats::IsolatedStoreImpl store_;
  ConfigSharedPtr cfg_;
  std::unique_ptr<Filter> filter_;
  Network::MockListenerFilterCallbacks cb_;
  Network::MockConnectionSocket socket_;
  NiceMock<Event::MockDispatcher> dispatcher_;
  Event::FileReadyCb file_event_callback_;
  Network::IoHandlePtr io_handle_;
  std::unique_ptr<Network::ListenerFilterBufferImpl> buffer_;
  TestScopedRuntime scoped_runtime_;
  const Http1ParserImpl parser_impl_;
};

INSTANTIATE_TEST_SUITE_P(Parsers, HttpInspectorTest,
                         ::testing::Values(Http1ParserImpl::HttpParser,
                                           Http1ParserImpl::BalsaParser),
                         testParamToString);

TEST_P(HttpInspectorTest, SkipHttpInspectForTLS) {
  filter_ = std::make_unique<Filter>(cfg_);

  EXPECT_CALL(cb_, socket()).WillRepeatedly(ReturnRef(socket_));
  EXPECT_CALL(socket_, ioHandle()).WillRepeatedly(ReturnRef(*io_handle_));
  EXPECT_CALL(socket_, detectedTransportProtocol()).WillRepeatedly(Return("TLS"));
  EXPECT_EQ(filter_->onAccept(cb_), Network::FilterStatus::Continue);
}

TEST_P(HttpInspectorTest, InlineReadInspectHttp10) {
  const absl::string_view header =
      "GET /anything HTTP/1.0\r\nhost: google.com\r\nuser-agent: curl/7.64.0\r\naccept: "
      "*/*\r\nx-forwarded-proto: http\r\nx-request-id: "
      "a52df4a0-ed00-4a19-86a7-80e5049c6c84\r\nx-envoy-expected-rq-timeout-ms: "
      "15000\r\ncontent-length: 0\r\n\r\n";
  testHttpInspectFound(header, Http::Utility::AlpnNames::get().Http10);
}

TEST_P(HttpInspectorTest, InlineReadParseError) {
  const absl::string_view header =
      "NOT_A_LEGAL_PREFIX /anything HTTP/1.0\r\nhost: google.com\r\nuser-agent: "
      "curl/7.64.0\r\naccept: "
      "*/*\r\nx-forwarded-proto: http\r\nx-request-id: "
      "a52df4a0-ed00-4a19-86a7-80e5049c6c84\r\nx-envoy-expected-rq-timeout-ms: "
      "15000\r\ncontent-length: 0\r\n\r\n";
  if (parser_impl_ == Http1ParserImpl::BalsaParser) {
    testHttpInspectFound(header, Http::Utility::AlpnNames::get().Http10);
  } else {
    testHttpInspectNotFound(header);
  }
}

TEST_P(HttpInspectorTest, InspectHttp10) {
  const absl::string_view header =
      "GET /anything HTTP/1.0\r\nhost: google.com\r\nuser-agent: curl/7.64.0\r\naccept: "
      "*/*\r\nx-forwarded-proto: http\r\nx-request-id: "
      "a52df4a0-ed00-4a19-86a7-80e5049c6c84\r\nx-envoy-expected-rq-timeout-ms: "
      "15000\r\ncontent-length: 0\r\n\r\n";
  testHttpInspectFound(header, Http::Utility::AlpnNames::get().Http10);
}

TEST_P(HttpInspectorTest, InspectHttp11) {
  const absl::string_view header =
      "GET /anything HTTP/1.1\r\nhost: google.com\r\nuser-agent: curl/7.64.0\r\naccept: "
      "*/*\r\nx-forwarded-proto: http\r\nx-request-id: "
      "a52df4a0-ed00-4a19-86a7-80e5049c6c84\r\nx-envoy-expected-rq-timeout-ms: "
      "15000\r\ncontent-length: 0\r\n\r\n";
  testHttpInspectFound(header, Http::Utility::AlpnNames::get().Http11);
}

TEST_P(HttpInspectorTest, InspectHttp11WithNonEmptyRequestBody) {
  const absl::string_view header =
      "GET /anything HTTP/1.1\r\nhost: google.com\r\nuser-agent: curl/7.64.0\r\naccept: "
      "*/*\r\nx-forwarded-proto: http\r\nx-request-id: "
      "a52df4a0-ed00-4a19-86a7-80e5049c6c84\r\nx-envoy-expected-rq-timeout-ms: "
      "15000\r\ncontent-length: 3\r\n\r\nfoo";
  testHttpInspectFound(header, Http::Utility::AlpnNames::get().Http11);
}

TEST_P(HttpInspectorTest, ExtraSpaceInRequestLine) {
  const absl::string_view header = "GET  /anything  HTTP/1.1\r\n\r\n";
  testHttpInspectFound(header, Http::Utility::AlpnNames::get().Http11);
}

TEST_P(HttpInspectorTest, InvalidHttpMethod) {
  if (parser_impl_ == Http1ParserImpl::BalsaParser) {
    return;
  }
  const absl::string_view header = "BAD /anything HTTP/1.1";
  testHttpInspectNotFound(header);
}

TEST_P(HttpInspectorTest, JmxRmiBinaryPayload) {
  const absl::string_view header("\x4a\x52\x4d\x49\x00\x02\x4b", 7);
  testHttpInspectNotFound(header);
}

TEST_P(HttpInspectorTest, BinaryWithEmbeddedNul) {
  const absl::string_view header("\x4e\x00\x00\x00\x0a", 5);
  testHttpInspectNotFound(header);
}

TEST_P(HttpInspectorTest, HighBitBinaryPayload) {
  const char data[] = {static_cast<char>(0xff), static_cast<char>(0xfe), static_cast<char>(0xfd),
                       static_cast<char>(0xfc)};
  const absl::string_view header(data, sizeof(data));
  testHttpInspectNotFound(header);
}

TEST_P(HttpInspectorTest, ShortRequestLineFollowedByHeaderWithNonTokenChars) {
  const absl::string_view header = "GET / HTTP/1.1\r\nHost: example.com\r\n\r\n";
  testHttpInspectFound(header, Http::Utility::AlpnNames::get().Http11);
}

TEST_P(HttpInspectorTest, LeadingCrlfStillRejectedByExistingGuard) {
  const absl::string_view header = "\r\nGET / HTTP/1.1\r\n";
  testHttpInspectNotFound(header);
}

TEST_P(HttpInspectorTest, FastFailGuardDisabled) {
  if (parser_impl_ != Http1ParserImpl::BalsaParser) {
    return;
  }
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.http_inspector_fast_fail_invalid_method_bytes", "false"}});
  const absl::string_view header("\x4a\x52\x4d\x49\x00\x02\x4b\n", 8);
  testHttpInspectMultipleReadsNotFound(header);
}

TEST_P(HttpInspectorTest, FastFailGuardDisabledStall) {
  if (parser_impl_ != Http1ParserImpl::BalsaParser) {
    return;
  }
  // With the guard off, the beginning of an `LDAP` anonymous bind below (a
  // token byte followed by a whitespace `BER` length byte and more bytes the
  // parser treats as first-line separators) stalls inside the deferred
  // request-line validation: no island content and no line terminator ever
  // arrive, so the filter keeps waiting for more data.
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.http_inspector_fast_fail_invalid_method_bytes", "false"}});
  init();

  const char data[] = {0x30, 0x0c, 0x02, 0x01, 0x01};
#ifdef WIN32
  EXPECT_CALL(os_sys_calls_, recv(_, _, _, _))
      .WillOnce([&data](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
        ASSERT(length >= sizeof(data));
        memcpy(buffer, data, sizeof(data));
        return Api::SysCallSizeResult{ssize_t(sizeof(data)), 0};
      })
      .WillOnce(Return(Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN}));
#else
  EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK))
      .WillOnce([&data](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
        ASSERT(length >= sizeof(data));
        memcpy(buffer, data, sizeof(data));
        return Api::SysCallSizeResult{ssize_t(sizeof(data)), 0};
      })
      .WillRepeatedly(Return(Api::SysCallSizeResult{ssize_t(0), 0}));
#endif
  EXPECT_CALL(socket_, setRequestedApplicationProtocols(_)).Times(0);
  auto accepted = filter_->onAccept(cb_);
  EXPECT_EQ(accepted, Network::FilterStatus::StopIteration);
  ASSERT_OK(file_event_callback_(Event::FileReadyType::Read));
  auto status = filter_->onData(*buffer_);
  EXPECT_EQ(status, Network::FilterStatus::StopIteration);
  EXPECT_EQ(0, cfg_->stats().http_not_found_.value());
}

TEST_P(HttpInspectorTest, NonHttpPayloadAfterWhitespace) {
  // Regression test for https://github.com/envoyproxy/envoy/issues/49322:
  // an `LDAPv3` anonymous simple bind starts with a token byte followed by a
  // `BER` length byte that is ASCII whitespace, so it slipped through the
  // first-byte fast-fail and stalled the filter.
  const char data[] = {0x30,
                       0x0c,
                       0x02,
                       0x01,
                       0x01,
                       0x60,
                       0x07,
                       0x02,
                       0x01,
                       0x03,
                       0x04,
                       0x00,
                       static_cast<char>(0x80),
                       0x00};
  const absl::string_view header(data, sizeof(data));
  testHttpInspectNotFound(header);
}

TEST_P(HttpInspectorTest, NonHttpPayloadAfterSpaceSeparator) {
  // The same stall shape with a `BER` length byte that is an ASCII space.
  const char data[] = {
      0x30, 0x20, 0x02, 0x01, 0x01, 0x60, 0x1b, 0x02, 0x01, 0x03, 0x04,
      0x14, 0x63, 0x6e, 0x3d, 0x75, 0x73, 0x65, 0x72, 0x2c, 0x64, 0x63,
      0x3d, 0x65, 0x78, 0x61, 0x6d, 0x70, 0x6c, 0x65, 0x2c, 0x64, static_cast<char>(0x80),
      0x00};
  const absl::string_view header(data, sizeof(data));
  testHttpInspectNotFound(header);
}

TEST_P(HttpInspectorTest, NonHttpPayloadAfterAlphaTargetStart) {
  // The same shape but with an alpha byte after the whitespace run; it
  // passes the request-target start check and is rejected by the version
  // word check.
  const char data[] = {0x30,
                       0x0c,
                       0x02,
                       0x01,
                       0x01,
                       0x63,
                       0x07,
                       0x02,
                       0x01,
                       0x03,
                       0x04,
                       0x00,
                       static_cast<char>(0x80),
                       0x00};
  const absl::string_view header(data, sizeof(data));
  testHttpInspectNotFound(header);
}

TEST_P(HttpInspectorTest, NonHttpPayloadControlLength) {
  // Control case: the reporter's bind with a two-character `DN` has a `BER`
  // length byte that is not whitespace and already fast-failed.
  const char data[] = {0x30, 0x0e, 0x02, 0x01, 0x01,
                       0x60, 0x09, 0x02, 0x01, 0x03,
                       0x04, 0x02, 0x61, 0x62, static_cast<char>(0x80),
                       0x00};
  const absl::string_view header(data, sizeof(data));
  testHttpInspectNotFound(header);
}

TEST_P(HttpInspectorTest, SimpleRequestLineWithoutVersion) {
  // `method SP request-target` alone is a valid simple request and must
  // keep working.
  const absl::string_view header = "GET /index\r\n";
  testHttpInspectFound(header, Http::Utility::AlpnNames::get().Http10);
}

TEST_P(HttpInspectorTest, ConnectRequestWithIpv6Target) {
  // `CONNECT`'s authority-form target may start with '['; it must not be
  // fast-failed.
  const absl::string_view header = "CONNECT [::1]:443 HTTP/1.1\r\n";
  testHttpInspectFound(header, Http::Utility::AlpnNames::get().Http11);
}

TEST_P(HttpInspectorTest, OptionsAsteriskTarget) {
  const absl::string_view header = "OPTIONS * HTTP/1.1\r\n";
  testHttpInspectFound(header, Http::Utility::AlpnNames::get().Http11);
}

TEST_P(HttpInspectorTest, InvalidHttpRequestLine) {
  const absl::string_view header = "BAD /anything HTTP/1.1\r\n";
  if (parser_impl_ == Http1ParserImpl::BalsaParser) {
    testHttpInspectFound(header, Http::Utility::AlpnNames::get().Http11);
  } else {
    testHttpInspectNotFound(header);
  }
}

TEST_P(HttpInspectorTest, OldHttpProtocol) {
  const absl::string_view header = "GET /anything HTTP/0.9\r\n";
  testHttpInspectFound(header, Http::Utility::AlpnNames::get().Http10);
}

TEST_P(HttpInspectorTest, InvalidRequestLine) {
  const absl::string_view header = "GET /anything HTTP/1.1 BadRequestLine\r\n";
  testHttpInspectNotFound(header);
}

TEST_P(HttpInspectorTest, InvalidRequestLine2) {
  const absl::string_view header = "\r\n\r\n\r\n";
  testHttpInspectNotFound(header);
}

TEST_P(HttpInspectorTest, InvalidRequestLine3) {
  const absl::string_view header = "\r\n\r\n\r\n BAD";
  testHttpInspectNotFound(header);
}

TEST_P(HttpInspectorTest, InvalidRequestLine4) {
  const absl::string_view header = "\r\nGET /anything HTTP/1.1\r\n";
  testHttpInspectNotFound(header);
}

TEST_P(HttpInspectorTest, InspectHttp2) {
  const std::string header =
      "505249202a20485454502f322e300d0a0d0a534d0d0a0d0a00000c04000000000000041000000000020000000000"
      "00040800000000000fff000100007d010500000001418aa0e41d139d09b8f0000f048860757a4ce6aa660582867a"
      "8825b650c3abb8d2e053032a2f2a408df2b4a7b3c0ec90b22d5d8749ff839d29af4089f2b585ed6950958d279a18"
      "9e03f1ca5582265f59a75b0ac3111959c7e49004908db6e83f4096f2b16aee7f4b17cd65224b22d6765926a4a7b5"
      "2b528f840b60003f";
  testHttpInspectFound(header, Http::Utility::AlpnNames::get().Http2c);
}

TEST_P(HttpInspectorTest, InvalidConnectionPreface) {
  init();

  const std::string header = "505249202a20485454502f322e300d0a";
  std::vector<uint8_t> data = Hex::decode(std::string(header));
#ifdef WIN32
  EXPECT_CALL(os_sys_calls_, recv(_, _, _, _))
      .WillOnce([&data](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
        ASSERT(length >= data.size());
        memcpy(buffer, data.data(), data.size());
        return Api::SysCallSizeResult{ssize_t(data.size()), 0};
      })
      .WillOnce(Return(Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN}));
#else
  EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK))
      .WillOnce([&data](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
        ASSERT(length >= data.size());
        memcpy(buffer, data.data(), data.size());
        return Api::SysCallSizeResult{ssize_t(data.size()), 0};
      });
#endif
  EXPECT_CALL(socket_, setRequestedApplicationProtocols(_)).Times(0);
  auto accepted = filter_->onAccept(cb_);
  EXPECT_EQ(accepted, Network::FilterStatus::StopIteration);
  ASSERT_OK(file_event_callback_(Event::FileReadyType::Read));
  auto status = filter_->onData(*buffer_);
  EXPECT_EQ(status, Network::FilterStatus::StopIteration);
  EXPECT_EQ(0, cfg_->stats().http_not_found_.value());
}

TEST_P(HttpInspectorTest, MultipleReadsHttp2) {
  const std::string header =
      "505249202a20485454502f322e300d0a0d0a534d0d0a0d0a00000c04000000000000041000000000020000000000"
      "00040800000000000fff000100007d010500000001418aa0e41d139d09b8f0000f048860757a4ce6aa660582867a"
      "8825b650c3abb8d2e053032a2f2a408df2b4a7b3c0ec90b22d5d8749ff839d29af4089f2b585ed6950958d279a18"
      "9e03f1ca5582265f59a75b0ac3111959c7e49004908db6e83f4096f2b16aee7f4b17cd65224b22d6765926a4a7b5"
      "2b528f840b60003f";
  testHttpInspectMultipleReadsFound(header, Http::Utility::AlpnNames::get().Http2c);
}

TEST_P(HttpInspectorTest, MultipleReadsHttp2BadPreface) {
  if (parser_impl_ == Http1ParserImpl::BalsaParser) {
    return;
  }
  const std::string header = "505249202a20485454502f322e300d0a0d0c";
  testHttpInspectMultipleReadsNotFound(header, true);
}

TEST_P(HttpInspectorTest, MultipleReadsHttp1) {
  const absl::string_view data = "GET /anything HTTP/1.0\r\n";
  testHttpInspectMultipleReadsFound(data, Http::Utility::AlpnNames::get().Http10);
}

TEST_P(HttpInspectorTest, MultipleReadsHttp1IncompleteBadHeader) {
  if (parser_impl_ == Http1ParserImpl::BalsaParser) {
    return;
  }
  const absl::string_view data = "X";
  testHttpInspectMultipleReadsNotFound(data);
}

TEST_P(HttpInspectorTest, MultipleReadsHttp1BadProtocol) {
#ifdef ENVOY_ENABLE_UHV
  // permissive parsing
  return;
#endif

  if (parser_impl_ == Http1ParserImpl::BalsaParser) {
    return;
  }

  const std::string valid_header = "GET /index HTTP/1.1\r";
  //  offset:                       0         10
  const std::string truncate_header = valid_header.substr(0, 14).append("\r");
  testHttpInspectMultipleReadsNotFound(truncate_header);
}

TEST_P(HttpInspectorTest, Http1WithLargeRequestLine) {
  // Verify that the http inspector can detect http requests
  // with large request line even when they are split over
  // multiple recv calls.
  init();
  absl::string_view method = "GET", http = "/index HTTP/1.0\r\n";
  std::string spaces(Config::DEFAULT_INITIAL_BUFFER_SIZE - method.size() - http.size(), ' ');
  const std::string data = absl::StrCat(method, spaces, http);
  {
    InSequence s;
#ifdef WIN32
    EXPECT_CALL(os_sys_calls_, recv(_, _, _, _))
        .WillOnce(Return(Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN}));
#else
    EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK)).WillOnce([]() {
      return Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN};
    });
#endif

    uint64_t num_loops = Config::DEFAULT_INITIAL_BUFFER_SIZE;
#if defined(__has_feature) &&                                                                      \
    ((__has_feature(thread_sanitizer)) || (__has_feature(address_sanitizer)))
    num_loops = 2;
#endif

#ifdef WIN32
    auto ctr = std::make_shared<size_t>(0);
    auto copy_len = std::make_shared<size_t>(1);
    EXPECT_CALL(os_sys_calls_, recv(_, _, _, _))
        .Times(num_loops)
        .WillRepeatedly(
            [&data, ctr](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
              ASSERT(length >= 1);
              memcpy(buffer, data.data() + *ctr, 1);
              *ctr += 1;
              return Api::SysCallSizeResult{ssize_t(1), 0};
            });
#else
    auto ctr = std::make_shared<size_t>(1);
    EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK))
        .Times(num_loops)
        .WillRepeatedly([&data, ctr, num_loops](os_fd_t, void* buffer, size_t length,
                                                int) -> Api::SysCallSizeResult {
          size_t len = (*ctr);
          if (num_loops == 2) {
            ASSERT(*ctr != 3);
            len = size_t(Config::DEFAULT_INITIAL_BUFFER_SIZE / (3 - (*ctr)));
          }
          ASSERT(length >= len);
          memcpy(buffer, data.data(), len);
          *ctr += 1;
          return Api::SysCallSizeResult{ssize_t(len), 0};
        });
#endif
  }

  bool got_continue = false;
  const std::vector<absl::string_view> alpn_protos{Http::Utility::AlpnNames::get().Http10};
  EXPECT_CALL(socket_, setRequestedApplicationProtocols(alpn_protos));
  auto accepted = filter_->onAccept(cb_);
  EXPECT_EQ(accepted, Network::FilterStatus::StopIteration);
  while (!got_continue) {
    ASSERT_OK(file_event_callback_(Event::FileReadyType::Read));
    auto status = filter_->onData(*buffer_);
    if (status == Network::FilterStatus::Continue) {
      got_continue = true;
    }
  }
  EXPECT_EQ(1, cfg_->stats().http10_found_.value());
}

TEST_P(HttpInspectorTest, Http1WithLargeHeader) {
  init();
  absl::string_view request = "GET /index HTTP/1.0\r\nfield: ";
  //                           0                    21
  std::string value(Config::DEFAULT_INITIAL_BUFFER_SIZE - request.size(), 'a');
  const std::string data = absl::StrCat(request, value);

  {
    InSequence s;
#ifdef WIN32
    EXPECT_CALL(os_sys_calls_, recv(_, _, _, _))
        .WillOnce(Return(Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN}));
    for (size_t i = 0; i < 21; i++) {
      EXPECT_CALL(os_sys_calls_, recv(_, _, _, _))
          .WillOnce(
              [&data, i](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
                ASSERT(length >= 21);
                memcpy(buffer, data.data() + i, 1);
                return Api::SysCallSizeResult{ssize_t(1), 0};
              })
          .WillOnce(Return(Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN}));
    }
#else
    EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK)).WillOnce([]() {
      return Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN};
    });

    for (size_t i = 1; i <= 21; i++) {
      EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK))
          .WillOnce(
              [&data, i](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
                ASSERT(length >= data.size());
                memcpy(buffer, data.data(), i);
                return Api::SysCallSizeResult{ssize_t(i), 0};
              });
    }
#endif
  }

  bool got_continue = false;
  const std::vector<absl::string_view> alpn_protos{Http::Utility::AlpnNames::get().Http10};
  EXPECT_CALL(socket_, setRequestedApplicationProtocols(alpn_protos));
  auto accepted = filter_->onAccept(cb_);
  EXPECT_EQ(accepted, Network::FilterStatus::StopIteration);
  while (!got_continue) {
    ASSERT_OK(file_event_callback_(Event::FileReadyType::Read));
    auto status = filter_->onData(*buffer_);
    if (status == Network::FilterStatus::Continue) {
      got_continue = true;
    }
  }
  EXPECT_EQ(1, cfg_->stats().http10_found_.value());
}

TEST_P(HttpInspectorTest, HttpExceedMaxBufferSize) {
  absl::string_view method = "GET", http = "/index HTTP/1.0\r\n";
  std::string spaces(Config::MAX_INSPECT_SIZE, ' ');
  const std::string data = absl::StrCat(method, spaces, http);

  cfg_ = std::make_shared<Config>(*store_.rootScope());

  init();
  buffer_->resetCapacity(Config::MAX_INSPECT_SIZE);

#ifdef WIN32
  EXPECT_CALL(os_sys_calls_, readv(42, _, _))
      .WillOnce([&data](os_fd_t, const iovec* iov, int num_iov) -> Api::SysCallSizeResult {
        size_t total_copied = 0;
        for (int i = 0; i < num_iov && total_copied < data.size(); ++i) {
          const size_t amount_to_copy = std::min(iov[i].iov_len, data.size() - total_copied);
          memcpy(iov[i].iov_base, data.data() + total_copied, amount_to_copy);
          total_copied += amount_to_copy;
        }
        return Api::SysCallSizeResult{ssize_t(total_copied), 0};
      });
#else
  EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK))
      .WillOnce([&data](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
        const size_t amount_to_copy = std::min(length, data.size());
        memcpy(buffer, data.data(), amount_to_copy);
        return Api::SysCallSizeResult{ssize_t(amount_to_copy), 0};
      });
#endif

  EXPECT_OK(file_event_callback_(Event::FileReadyType::Read));

  auto accepted = filter_->onAccept(cb_);
  EXPECT_EQ(accepted, Network::FilterStatus::StopIteration);
  auto status = filter_->onData(*buffer_);
  EXPECT_EQ(Network::FilterStatus::StopIteration, status);
  EXPECT_EQ(1, cfg_->stats().read_error_.value());
  EXPECT_FALSE(io_handle_->isOpen());
}

TEST_P(HttpInspectorTest, HttpExceedInitialBufferSize) {
  uint32_t buffer_size = Config::DEFAULT_INITIAL_BUFFER_SIZE;

  absl::string_view method = "GET", http = "/index HTTP/1.0\r\n";

  // Want to test doubling a couple times.
  std::string spaces(buffer_size * 3, ' ');

  const std::string data = absl::StrCat(method, spaces, http);

  init();

#ifdef WIN32
  size_t offset = 0;
  EXPECT_CALL(os_sys_calls_, recv(42, _, _, 0))
      .WillRepeatedly(
          [&data, &offset](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
            if (offset >= data.size()) {
              return Api::SysCallSizeResult{ssize_t(-1), SOCKET_ERROR_AGAIN};
            }
            const size_t amount_to_copy = std::min(length, data.size() - offset);
            memcpy(buffer, data.data() + offset, amount_to_copy);
            offset += amount_to_copy;
            return Api::SysCallSizeResult{ssize_t(amount_to_copy), 0};
          });
#else
  EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK))
      .WillOnce([&data](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
        const size_t amount_to_copy = std::min(length, data.size());
        memcpy(buffer, data.data(), amount_to_copy);
        return Api::SysCallSizeResult{ssize_t(amount_to_copy), 0};
      });
#endif
  EXPECT_OK(file_event_callback_(Event::FileReadyType::Read));

  auto accepted = filter_->onAccept(cb_);
  EXPECT_EQ(accepted, Network::FilterStatus::StopIteration);
  auto status = filter_->onData(*buffer_);
  EXPECT_EQ(status, Network::FilterStatus::StopIteration);
  EXPECT_EQ(filter_->maxReadBytes(), 2 * buffer_size);
  buffer_size *= 2;
  buffer_->resetCapacity(buffer_size);

#ifndef WIN32
  EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK))
      .WillOnce([&data](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
        const size_t amount_to_copy = std::min(length, data.size());
        memcpy(buffer, data.data(), amount_to_copy);
        return Api::SysCallSizeResult{ssize_t(amount_to_copy), 0};
      });
#endif
  EXPECT_OK(file_event_callback_(Event::FileReadyType::Read));

  status = filter_->onData(*buffer_);
  EXPECT_EQ(status, Network::FilterStatus::StopIteration);
  EXPECT_EQ(filter_->maxReadBytes(), 2 * buffer_size);
  buffer_size *= 2;
  buffer_->resetCapacity(buffer_size);

#ifndef WIN32
  EXPECT_CALL(os_sys_calls_, recv(42, _, _, MSG_PEEK))
      .WillOnce([&data](os_fd_t, void* buffer, size_t length, int) -> Api::SysCallSizeResult {
        const size_t amount_to_copy = std::min(length, data.size());
        memcpy(buffer, data.data(), amount_to_copy);
        return Api::SysCallSizeResult{ssize_t(amount_to_copy), 0};
      });
#endif
  EXPECT_OK(file_event_callback_(Event::FileReadyType::Read));

  const std::vector<absl::string_view> alpn_protos{Http::Utility::AlpnNames::get().Http10};
  EXPECT_CALL(socket_, setRequestedApplicationProtocols(alpn_protos));

  status = filter_->onData(*buffer_);
  EXPECT_EQ(status, Network::FilterStatus::Continue);

  EXPECT_EQ(1, cfg_->stats().http10_found_.value());
}

} // namespace
} // namespace HttpInspector
} // namespace ListenerFilters
} // namespace Extensions
} // namespace Envoy
