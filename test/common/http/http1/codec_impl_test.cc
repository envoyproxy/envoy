#include <array>
#include <iostream>
#include <memory>
#include <string>

#include "envoy/buffer/buffer.h"
#include "envoy/event/dispatcher.h"
#include "envoy/extensions/http/header_validators/envoy_default/v3/header_validator.pb.h"
#include "envoy/http/codec.h"
#include "envoy/http/header_validator_errors.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/utility.h"
#include "source/common/http/exception.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/http1/codec_impl.h"
#include "source/common/http/http1/legacy_parser_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/runtime/runtime_impl.h"
#include "source/common/websocket/handshake.h"
#include "source/extensions/http/header_validators/envoy_default/http1_header_validator.h"

#include "test/common/memory/memory_test_utility.h"
#include "test/common/stats/stat_test_utility.h"
#include "test/mocks/buffer/mocks.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/server/overload_manager.h"
#include "test/mocks/server/server_factory_context.h"
#include "test/test_common/logging.h"
#include "test/test_common/printers.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "absl/strings/str_cat.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/string_view.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using ::Envoy::StatusHelpers::HasStatusMessage;
using ::Envoy::StatusHelpers::IsOk;
using testing::_;
using testing::HasSubstr;
using testing::InSequence;
using testing::NiceMock;
using ::testing::Not;
using testing::Return;
using testing::ReturnRef;
using testing::StartsWith;
using testing::StrictMock;

namespace Envoy {
namespace Http {
namespace {

void setupRequestDecoderMock(Http::MockRequestDecoder& request_decoder) {
  EXPECT_CALL(request_decoder, getRequestDecoderHandle()).WillRepeatedly([&request_decoder]() {
    auto handle = std::make_unique<NiceMock<Http::MockRequestDecoderHandle>>();
    ON_CALL(*handle, get()).WillByDefault(Return(OptRef<Http::RequestDecoder>(request_decoder)));
    return handle;
  });
}

constexpr absl::string_view kNullCharacter("\0", 1);

std::string createHeaderOrTrailerFragment(int num_headers) {
  // Create a header field with num_headers headers.
  std::string headers;
  for (int i = 0; i < num_headers; i++) {
    headers += "header" + std::to_string(i) + ": " + "\r\n";
  }
  return headers;
}

std::string createLargeHeaderFragment(int num_headers) {
  // Create a header field with num_headers headers with each header of size ~64 KiB.
  std::string headers;
  for (int i = 0; i < num_headers; i++) {
    headers += "header" + std::to_string(i) + ": " + std::string(64 * 1024, 'q') + "\r\n";
  }
  return headers;
}

Buffer::OwnedImpl createBufferWithNByteSlices(absl::string_view input, size_t max_slice_size) {
  Buffer::OwnedImpl buffer;
  for (size_t offset = 0; offset < input.size(); offset += max_slice_size) {
    buffer.appendSliceForTest(input.substr(offset, max_slice_size));
  }
  // Verify that the buffer contains the right number of slices.
  ASSERT(buffer.getRawSlices().size() == (input.size() + max_slice_size - 1) / max_slice_size);
  return buffer;
}

struct HTTPStringTestCase {
  const absl::string_view http_version_;
  const std::optional<absl::string_view> expected_error_;
};

// Tests in this suite observe request headers produced by the codec
// by returning a MockRequestDecoder object in the newStream callback.
// For tests runs with Universal Header Validator (UHV) enabled, some checks and transformations
// have moved from the codec to UHV, and for tests that verify behaviors that were moved to UHV this
// shim class is used instead of plain MockRequestDecoder.
// The shim is transparent when UHV is disabled (header_validator_ == nullptr) and simply defers to
// the MockRequestDecoder::decodeHeaders() method. With UHV enabled it invokes UHV's
// validateRequestHeaderMap() method. This will validate and apply transformations expected by the
// test, before passing it to the base class MockRequestDecoder::decodeHeaders() method. If UHV
// validation fails it calls the `sendLocalReply` on the decoder, indicating validation error.
class MockRequestDecoderShimWithUhv : public Http::MockRequestDecoder {
public:
  MockRequestDecoderShimWithUhv(Http::ServerHeaderValidator* header_validator,
                                Network::MockConnection& connection)
      : header_validator_(header_validator), connection_(connection) {
    setupRequestDecoderMock(*this);
  }

  void setResponseEncoder(Http::ResponseEncoder* response_encoder) {
    response_encoder_ = response_encoder;
  }
  void setHeaderValidator(Http::ServerHeaderValidator* header_validator) {
    header_validator_ = header_validator;
  }
  void decodeHeaders(Http::RequestHeaderMapSharedPtr&& headers, bool end_stream) override {
    if (header_validator_) {
      // Header validation is done by the HCM when header map is fully parsed.
      // This part approximates calling header validation and handling errors, in which case HCM
      // calls sendLocalReply and closes network connection (based on the
      // stream_error_on_invalid_http_message flag, which in this test is assumed to equal false).
      auto result = header_validator_->validateRequestHeaders(*headers);
      std::string failure_details(result.details());
      if (result.ok()) {
        auto transformation_result = header_validator_->transformRequestHeaders(*headers);
        if (transformation_result.ok()) {
          MockRequestDecoder::decodeHeaders(std::move(headers), end_stream);
          return;
        }
        failure_details = transformation_result.details();
      }
      Code response_code = failure_details == Http1ResponseCodeDetail::get().InvalidTransferEncoding
                               ? Code::NotImplemented
                               : Code::BadRequest;
      sendLocalReply(response_code, Http::CodeUtility::toString(response_code), nullptr,
                     std::nullopt, failure_details);
      if (response_encoder_) {
        response_encoder_->getStream().resetStream(Http::StreamResetReason::LocalReset);
      }
      connection_.state_ = Network::Connection::State::Closing;
    } else {
      MockRequestDecoder::decodeHeaders(std::move(headers), end_stream);
    }
  }

private:
  Http::ServerHeaderValidator* header_validator_;
  Network::MockConnection& connection_;
  Http::ResponseEncoder* response_encoder_{nullptr};
};
} // namespace

class Http1CodecTestBase : public ::testing::Test {
protected:
  Http1CodecTestBase() = default;

  Http::Http1::CodecStats& http1CodecStats() {
    return Http::Http1::CodecStats::atomicGet(http1_codec_stats_, *store_.rootScope());
  }

  NiceMock<Http1Settings> codec_settings_;
  Stats::TestUtil::TestStore store_;
  Http::Http1::CodecStats::AtomicPtr http1_codec_stats_;
  NiceMock<Server::MockOverloadManager> overload_manager_;
};

class LegacyParserServerConnectionImpl : public Http1::ServerConnectionImpl {
public:
  using Http1::ServerConnectionImpl::ServerConnectionImpl;

  void useLegacyParser() {
    parser_ = std::make_unique<Http1::LegacyHttpParserImpl>(Http1::MessageType::Request, this);
  }
};

class Http1ServerConnectionImplTest : public Http1CodecTestBase {
public:
  void initialize() {
    createHeaderValidator();
    codec_ = std::make_unique<Http1::ServerConnectionImpl>(
        connection_, http1CodecStats(), callbacks_, codec_settings_, max_request_headers_kb_,
        max_request_headers_count_, headers_with_underscores_action_, overload_manager_);
  }

  ~Http1ServerConnectionImplTest() override {
    // Run deletion as would happen on the dispatchers to avoid inversion of
    // lifetimes of dispatcher and connection.
    connection_.dispatcher_.to_delete_.clear();
  }

  NiceMock<Network::MockConnection> connection_;
  NiceMock<Http::MockServerConnectionCallbacks> callbacks_;
  Http::ServerConnectionPtr codec_;

  void expectHeadersTest(Protocol p, bool allow_absolute_url, Buffer::OwnedImpl& buffer,
                         TestRequestHeaderMapImpl& expected_headers);
  void expect400(Buffer::OwnedImpl& buffer, absl::string_view expected_details,
                 absl::string_view expected_message);
  void testRequestHeadersExceedLimit(std::string header_string, std::string error_message,
                                     absl::string_view details);
  void testTrailersExceedLimit(std::string trailer_string, std::string error_message,
                               bool enable_trailers, bool expect_error);
  void testRequestHeadersAccepted(std::string header_string);
  // Used to test if trailers are decoded/encoded
  void expectTrailersTest(bool enable_trailers);

  void testServerAllowChunkedContentLength(uint32_t content_length, bool allow_chunked_length);

  void testRequestWithValueExpectSuccess(absl::string_view value, absl::string_view expected_value);
  void testRequestWithValueExpectFailure(absl::string_view value,
                                         absl::string_view expected_error_details,
                                         absl::string_view expected_error_message);
  // Sends a request that uses obsolete line folding to a codec that rejects it, and checks the 400.
  void testObsFoldRejected(absl::string_view raw_request, bool body_decoded);
  // Sends a request whose first field line starts with whitespace, and checks the 400.
  void testWhitespaceLedFirstFieldLine(bool reject_obsolete_line_folding);

  // Send the request, and validate the received request headers.
  // Then send a response just to clean up.
  void
  sendAndValidateRequestAndSendResponse(absl::string_view raw_request,
                                        const TestRequestHeaderMapImpl& expected_request_headers) {
    Buffer::OwnedImpl buffer(raw_request);
    sendAndValidateRequestAndSendResponse(buffer, expected_request_headers);
  }

  void
  sendAndValidateRequestAndSendResponse(Buffer::Instance& buffer,
                                        const TestRequestHeaderMapImpl& expected_request_headers) {
    NiceMock<MockRequestDecoder> decoder;
    setupRequestDecoderMock(decoder);
    Http::ResponseEncoder* response_encoder = nullptr;
    EXPECT_CALL(callbacks_, newStream(_, _))
        .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
          response_encoder = &encoder;
          return decoder;
        });
    EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_request_headers), true));
    auto status = codec_->dispatch(buffer);
    EXPECT_OK(status);
    EXPECT_EQ(0U, buffer.length());
    const StreamInfo::BytesMeterSharedPtr meter = response_encoder->getStream().bytesMeter();
    // Verifies BytesMeter accounting for header bytes received.
    EXPECT_GT(meter->headerBytesReceived(), 0);
    EXPECT_GE(meter->decompressedHeaderBytesReceived(), meter->headerBytesReceived());

    response_encoder->encodeHeaders(TestResponseHeaderMapImpl{{":status", "200"}}, true);
    // Verifies BytesMeter accounting for header bytes sent.
    EXPECT_GT(meter->headerBytesSent(), 0);
    EXPECT_GE(meter->decompressedHeaderBytesSent(), meter->headerBytesSent());
  }

  void createHeaderValidator() {
    if (codec_settings_.allow_chunked_length_) {
      header_validator_config_.mutable_http1_protocol_options()->set_allow_chunked_length(true);
    }
    header_validator_config_.set_headers_with_underscores_action(
        static_cast<::envoy::extensions::http::header_validators::envoy_default::v3::
                        HeaderValidatorConfig::HeadersWithUnderscoresAction>(
            headers_with_underscores_action_));
    header_validator_ = std::make_unique<
        Extensions::Http::HeaderValidators::EnvoyDefault::ServerHttp1HeaderValidator>(
        header_validator_config_, Protocol::Http11, http1CodecStats(),
        header_validator_config_overrides_);
  }

protected:
  uint32_t max_request_headers_kb_{Http::DEFAULT_MAX_REQUEST_HEADERS_KB};
  uint32_t max_request_headers_count_{Http::DEFAULT_MAX_HEADERS_COUNT};
  envoy::config::core::v3::HttpProtocolOptions::HeadersWithUnderscoresAction
      headers_with_underscores_action_{envoy::config::core::v3::HttpProtocolOptions::ALLOW};
  envoy::extensions::http::header_validators::envoy_default::v3::HeaderValidatorConfig
      header_validator_config_;
  ServerHeaderValidatorPtr header_validator_;
  Extensions::Http::HeaderValidators::EnvoyDefault::ConfigOverrides
      header_validator_config_overrides_;
};

void Http1ServerConnectionImplTest::expect400(Buffer::OwnedImpl& buffer,
                                              absl::string_view expected_details,
                                              absl::string_view expected_message) {
  codec_settings_.allow_absolute_url_ = true;
  codec_ = std::make_unique<Http1::ServerConnectionImpl>(
      connection_, http1CodecStats(), callbacks_, codec_settings_, max_request_headers_kb_,
      max_request_headers_count_, envoy::config::core::v3::HttpProtocolOptions::ALLOW,
      overload_manager_);

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);
  InSequence sequence;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  EXPECT_CALL(decoder, sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, _));
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(Protocol::Http11, codec_->protocol());
  EXPECT_EQ(expected_details, response_encoder->getStream().responseDetails());
  EXPECT_EQ(expected_message, status.message());
}

void Http1ServerConnectionImplTest::expectHeadersTest(Protocol p, bool allow_absolute_url,
                                                      Buffer::OwnedImpl& buffer,
                                                      TestRequestHeaderMapImpl& expected_headers) {
  // Make a new 'codec' with the right settings
  if (allow_absolute_url) {
    codec_settings_.allow_absolute_url_ = allow_absolute_url;
    codec_ = std::make_unique<Http1::ServerConnectionImpl>(
        connection_, http1CodecStats(), callbacks_, codec_settings_, max_request_headers_kb_,
        max_request_headers_count_, envoy::config::core::v3::HttpProtocolOptions::ALLOW,
        overload_manager_);
  }

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), true));

  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());
  EXPECT_EQ(p, codec_->protocol());
}

void Http1ServerConnectionImplTest::expectTrailersTest(bool enable_trailers) {
  initialize();

  // Make a new 'codec' with the right settings
  if (enable_trailers) {
    codec_settings_.enable_trailers_ = enable_trailers;
    codec_ = std::make_unique<Http1::ServerConnectionImpl>(
        connection_, http1CodecStats(), callbacks_, codec_settings_, max_request_headers_kb_,
        max_request_headers_count_, envoy::config::core::v3::HttpProtocolOptions::ALLOW,
        overload_manager_);
  }

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  EXPECT_CALL(decoder, decodeHeaders_(_, false));

  Buffer::OwnedImpl expected_data("Hello World");
  if (enable_trailers) {
    // Verify that body data is delivered before trailers.
    EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));
    EXPECT_CALL(decoder, decodeTrailers_);
  } else {
    EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));
    EXPECT_CALL(decoder, decodeData(_, true));
  }

  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\ntransfer-encoding: chunked\r\n\r\n"
                           "6\r\nHello \r\n"
                           "5\r\nWorld\r\n"
                           "0\r\nhello: world\r\nsecond: header\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());
}

void Http1ServerConnectionImplTest::testTrailersExceedLimit(std::string trailer_string,
                                                            std::string error_message,
                                                            bool enable_trailers,
                                                            bool expect_error) {
  initialize();
  // Make a new 'codec' with the right settings
  codec_settings_.enable_trailers_ = enable_trailers;
  codec_ = std::make_unique<Http1::ServerConnectionImpl>(
      connection_, http1CodecStats(), callbacks_, codec_settings_, max_request_headers_kb_,
      max_request_headers_count_, envoy::config::core::v3::HttpProtocolOptions::ALLOW,
      overload_manager_);
  std::string exception_reason;
  NiceMock<MockRequestDecoder> decoder;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  if (expect_error) {
    EXPECT_CALL(decoder, decodeHeaders_(_, false));
    EXPECT_CALL(decoder, decodeData(_, false));
  } else {
    EXPECT_CALL(decoder, decodeData(_, false));
    EXPECT_CALL(decoder, decodeData(_, true));
  }

  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\n"
                           "Host: host\r\n"
                           "Transfer-Encoding: chunked\r\n\r\n"
                           "4\r\n"
                           "body\r\n0\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  buffer = Buffer::OwnedImpl(trailer_string);
  if (expect_error) {
    EXPECT_CALL(decoder, sendLocalReply(Http::Code::RequestHeaderFieldsTooLarge,
                                        "Request Header Fields Too Large", _, _, _));
    status = codec_->dispatch(buffer);
    EXPECT_TRUE(isCodecProtocolError(status));
    EXPECT_EQ(status.message(), error_message);
  } else {
    // If trailers are not enabled, we expect Envoy to simply skip over the large
    // trailers as if nothing has happened!
    status = codec_->dispatch(buffer);
    EXPECT_OK(status);
  }
}
void Http1ServerConnectionImplTest::testRequestHeadersExceedLimit(std::string header_string,
                                                                  std::string error_message,
                                                                  absl::string_view details) {
  initialize();

  std::string exception_reason;
  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  buffer = Buffer::OwnedImpl(header_string + "\r\n");
  EXPECT_CALL(decoder, sendLocalReply(_, _, _, _, _));
  status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), error_message);
  EXPECT_EQ(details, response_encoder->getStream().responseDetails());
}

void Http1ServerConnectionImplTest::testRequestHeadersAccepted(std::string header_string) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n");
  auto status = codec_->dispatch(buffer);
  buffer = Buffer::OwnedImpl(header_string + "\r\n");
  status = codec_->dispatch(buffer);
  EXPECT_OK(status);
}

void Http1ServerConnectionImplTest::testServerAllowChunkedContentLength(uint32_t content_length,
                                                                        bool allow_chunked_length) {
  codec_settings_.allow_chunked_length_ = allow_chunked_length;
  createHeaderValidator();
  codec_ = std::make_unique<Http1::ServerConnectionImpl>(
      connection_, http1CodecStats(), callbacks_, codec_settings_, max_request_headers_kb_,
      max_request_headers_count_, envoy::config::core::v3::HttpProtocolOptions::ALLOW,
      overload_manager_);

  MockRequestDecoderShimWithUhv decoder(header_validator_.get(), connection_);
  Http::ResponseEncoder* response_encoder = nullptr;

  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        decoder.setResponseEncoder(response_encoder);
        return decoder;
      });

  TestRequestHeaderMapImpl expected_headers{
      {":authority", "foo"},
      {":path", "/"},
      {":method", "POST"},
      {"transfer-encoding", "chunked"},
  };
  Buffer::OwnedImpl expected_data("Hello World");

  if (allow_chunked_length) {
    EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
    EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));
    EXPECT_CALL(decoder, decodeData(_, true));
  } else {
    EXPECT_CALL(decoder, decodeHeaders_(_, _)).Times(0);
    EXPECT_CALL(decoder, sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _,
                                        "http1.content_length_and_chunked_not_allowed"));
    EXPECT_CALL(decoder, decodeData(_, _)).Times(0);
  }

  Buffer::OwnedImpl buffer(fmt::format(
      "POST / HTTP/1.1\r\nHost: foo\r\ntransfer-encoding: chunked\r\ncontent-length: {}\r\n\r\n"
      "6\r\nHello \r\n"
      "5\r\nWorld\r\n"
      "0\r\n\r\n",
      content_length));

  auto status = codec_->dispatch(buffer);

  if (allow_chunked_length) {
    EXPECT_OK(status);
  } else {
#ifdef ENVOY_ENABLE_UHV
    // With header validator enabled, request and connection are rejected at the HCM level and
    // the codec no longer reports a parsing error from the dispatch call.
    EXPECT_OK(status);
#else
    EXPECT_TRUE(isCodecProtocolError(status));
    EXPECT_EQ(status.message(),
              "http/1.1 protocol error: both 'Content-Length' and 'Transfer-Encoding' are set.");
    EXPECT_EQ("http1.content_length_and_chunked_not_allowed",
              response_encoder->getStream().responseDetails());
#endif
  }
}

TEST_F(Http1ServerConnectionImplTest, EmptyHeader) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {"Test", ""},
      {"Hello", "World"},
      {":path", "/"},
      {":method", "GET"},
  };
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), true));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\nTest:\r\nHello: World\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());
}

// We support the identity encoding, but because it does not end in chunked encoding we reject it
// per RFC 7230 Section 3.3.3
TEST_F(Http1ServerConnectionImplTest, IdentityEncodingNoChunked) {
  initialize();

  MockRequestDecoderShimWithUhv decoder(header_validator_.get(), connection_);
  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\nHost: host\r\ntransfer-encoding: identity\r\n\r\n");
  EXPECT_CALL(decoder, sendLocalReply(Http::Code::NotImplemented, _, _, _,
                                      "http1.invalid_transfer_encoding"));
  auto status = codec_->dispatch(buffer);
#ifdef ENVOY_ENABLE_UHV
  EXPECT_OK(status);
#else
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: unsupported transfer encoding");
#endif
}

TEST_F(Http1ServerConnectionImplTest, UnsupportedEncoding) {
  initialize();

  MockRequestDecoderShimWithUhv decoder(header_validator_.get(), connection_);
  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\nHost: host\r\ntransfer-encoding: gzip\r\n\r\n");
  EXPECT_CALL(decoder, sendLocalReply(Http::Code::NotImplemented, _, _, _,
                                      "http1.invalid_transfer_encoding"));
  auto status = codec_->dispatch(buffer);
#ifdef ENVOY_ENABLE_UHV
  EXPECT_OK(status);
#else
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: unsupported transfer encoding");
#endif
}

// Verify that the optimization which moves large slices of body instead of copying them is working.
// Note that this test is validating a performance optimization, not a functional behavior
// requirement. If future changes to the codec make this test not pass, but do not regress
// performance of large HTTP body handling, this test can be changed or removed.
TEST_F(Http1ServerConnectionImplTest, LargeBodyOptimization) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  std::string post = "POST / HTTP/1.1\r\ncontent-length: 1000000\r\n\r\n";
  post += std::string(50000, '0');
  Buffer::OwnedImpl buffer = createBufferWithNByteSlices(post, 16384);

  // Remember the original buffer slices, but not the first one because it contains
  // non-body and will not have the optimization applied to it.
  auto original_slices = buffer.getRawSlices();
  original_slices.erase(original_slices.begin());

  EXPECT_CALL(decoder, decodeHeaders_(_, false));
  EXPECT_CALL(decoder, decodeData(_, false)).WillOnce([&](Buffer::Instance& body, bool) {
    auto end_slices = body.getRawSlices();
    end_slices.erase(end_slices.begin());
    EXPECT_EQ(original_slices, end_slices);
  });

  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());
}

// Regression test for checking if content length exists when all bits are set (e.g. 3).
TEST_F(Http1ServerConnectionImplTest, ContentLengthAllBitsSet) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {"content-length", "3"}, {":path", "/"}, {":method", "POST"}};
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false))
      .WillOnce([&](Http::RequestHeaderMapSharedPtr&, bool) -> void {
        connection_.state_ = Network::Connection::State::Closing;
      });
  EXPECT_CALL(decoder, decodeData(_, _)).Times(0);

  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\ncontent-length: 3\r\n\r\n123");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_NE(0U, buffer.length());
}

// Verify that data in the two body chunks is merged before the call to decodeData.
TEST_F(Http1ServerConnectionImplTest, ChunkedBody) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {":path", "/"},
      {":method", "POST"},
      {"transfer-encoding", "chunked"},
  };
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  Buffer::OwnedImpl expected_data("Hello World");
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));
  // Call to decodeData("", true) happens after.
  Buffer::OwnedImpl empty("");
  EXPECT_CALL(decoder, decodeData(BufferEqual(&empty), true));

  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\ntransfer-encoding: chunked\r\n\r\n"
                           "6\r\nHello \r\n"
                           "5\r\nWorld\r\n"
                           "0\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());
}

// Verify dispatch behavior when dispatching an incomplete chunk, and resumption of the parse via a
// second dispatch.
TEST_F(Http1ServerConnectionImplTest, ChunkedBodySplitOverTwoDispatches) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {":path", "/"},
      {":method", "POST"},
      {"transfer-encoding", "chunked"},
  };
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  Buffer::OwnedImpl expected_data1("Hello Worl");
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data1), false));

  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\ntransfer-encoding: chunked\r\n\r\n"
                           "6\r\nHello \r\n"
                           "5\r\nWorl");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());

  // Process the rest of the body and final chunk.
  Buffer::OwnedImpl expected_data2("d");
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data2), false));
  EXPECT_CALL(decoder, decodeData(_, true));

  Buffer::OwnedImpl buffer2("d\r\n"
                            "0\r\n\r\n");
  status = codec_->dispatch(buffer2);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer2.length());
}

// Verify that headers and chunked body are processed correctly and data is merged before the
// decodeData call even if delivered in a buffer that holds 1 byte per slice.
TEST_F(Http1ServerConnectionImplTest, ChunkedBodyFragmentedBuffer) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {":path", "/"},
      {":method", "POST"},
      {"transfer-encoding", "chunked"},
  };
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  Buffer::OwnedImpl expected_data("Hello World");
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));
  EXPECT_CALL(decoder, decodeData(_, true));

  Buffer::OwnedImpl buffer =
      createBufferWithNByteSlices("POST / HTTP/1.1\r\ntransfer-encoding: chunked\r\n\r\n"
                                  "6\r\nHello \r\n"
                                  "5\r\nWorld\r\n"
                                  "0\r\n\r\n",
                                  1);
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());
}

TEST_F(Http1ServerConnectionImplTest, ChunkedBodyCase) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {":path", "/"},
      {":method", "POST"},
      {"transfer-encoding", "Chunked"},
  };
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  Buffer::OwnedImpl expected_data("Hello World");
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));
  EXPECT_CALL(decoder, decodeData(_, true));

  Buffer::OwnedImpl buffer(
      "POST / HTTP/1.1\r\ntransfer-encoding: Chunked\r\n\r\nb\r\nHello World\r\n0\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());
}

// Verify that body dispatch does not happen after detecting a parse error processing a chunk
// header.
TEST_F(Http1ServerConnectionImplTest, InvalidChunkHeader) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {":path", "/"},
      {":method", "POST"},
      {"transfer-encoding", "chunked"},
  };
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  EXPECT_CALL(decoder, decodeData(_, _)).Times(0);

  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\ntransfer-encoding: chunked\r\n\r\n"
                           "6\r\nHello \r\n"
                           "invalid\r\nWorl");

  EXPECT_CALL(decoder, sendLocalReply(_, _, _, _, _));
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: HPE_INVALID_CHUNK_SIZE");
}

TEST_F(Http1ServerConnectionImplTest, IdentityAndChunkedBody) {
#ifdef ENVOY_ENABLE_UHV
  const bool strict = false;
#else
  const bool strict = true;
#endif

  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\nHost: host\r\ntransfer-encoding: "
                           "identity,chunked\r\n\r\nb\r\nHello World\r\n0\r\n\r\n");

  if (strict) {
    EXPECT_CALL(decoder, sendLocalReply(Http::Code::NotImplemented, _, _, _,
                                        "http1.invalid_transfer_encoding"));
  } else {
    EXPECT_CALL(decoder, decodeHeaders_(_, true));
  }

  auto status = codec_->dispatch(buffer);

  if (strict) {
    EXPECT_TRUE(isCodecProtocolError(status));
    EXPECT_THAT(status.message(), StartsWith("http/1.1 protocol error"));
  } else {
    EXPECT_OK(status);
  }
}

TEST_F(Http1ServerConnectionImplTest, HostWithLWS) {
  initialize();

  TestRequestHeaderMapImpl expected_headers{
      {":authority", "host"}, {":path", "/"}, {":method", "GET"}};

  // Regression test spaces before and after the host header value.
  sendAndValidateRequestAndSendResponse("GET / HTTP/1.1\r\nHost: host \r\n\r\n", expected_headers);

  // Regression test tabs before and after the host header value.
  sendAndValidateRequestAndSendResponse("GET / HTTP/1.1\r\nHost:	host	\r\n\r\n",
                                        expected_headers);

  // Regression test mixed spaces and tabs before and after the host header value.
  sendAndValidateRequestAndSendResponse(
      "GET / HTTP/1.1\r\nHost: 	 	  host		  	 \r\n\r\n", expected_headers);
}

// Regression test for https://github.com/envoyproxy/envoy/issues/10270. Linear whitespace at the
// beginning and end of a header value should be stripped. Whitespace in the middle should be
// preserved.
TEST_F(Http1ServerConnectionImplTest, InnerLWSIsPreserved) {
  initialize();

  // Header with many spaces surrounded by non-whitespace characters to ensure that dispatching is
  // split across multiple dispatch calls. The threshold used here comes from Envoy preferring 16KB
  // reads, but the important part is that the header value is split such that the pieces have
  // leading and trailing whitespace characters.
  const std::string header_value_with_inner_lws = "v" + std::string(32 * 1024, ' ') + "v";
  TestRequestHeaderMapImpl expected_headers{{":authority", "host"},
                                            {":path", "/"},
                                            {":method", "GET"},
                                            {"header_field", header_value_with_inner_lws}};

  {
    // Regression test spaces in the middle are preserved
    Buffer::OwnedImpl header_buffer = createBufferWithNByteSlices(
        "GET / HTTP/1.1\r\nHost: host\r\nheader_field: " + header_value_with_inner_lws + "\r\n\r\n",
        16 * 1024);
    EXPECT_EQ(3, header_buffer.getRawSlices().size());
    sendAndValidateRequestAndSendResponse(header_buffer, expected_headers);
  }

  {
    // Regression test spaces before and after are removed
    Buffer::OwnedImpl header_buffer = createBufferWithNByteSlices(
        "GET / HTTP/1.1\r\nHost: host\r\nheader_field:  " + header_value_with_inner_lws +
            "  \r\n\r\n",
        16 * 1024);
    EXPECT_EQ(3, header_buffer.getRawSlices().size());
    sendAndValidateRequestAndSendResponse(header_buffer, expected_headers);
  }
}

TEST_F(Http1ServerConnectionImplTest, CodecHasCorrectStreamErrorIfTrue) {
  codec_settings_.stream_error_on_invalid_http_message_ = true;
  codec_ = std::make_unique<Http1::ServerConnectionImpl>(
      connection_, http1CodecStats(), callbacks_, codec_settings_, max_request_headers_kb_,
      max_request_headers_count_, envoy::config::core::v3::HttpProtocolOptions::ALLOW,
      overload_manager_);

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n");
  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(response_encoder->streamErrorOnInvalidHttpMessage());
}

TEST_F(Http1ServerConnectionImplTest, CodecHasCorrectStreamErrorIfFalse) {
  codec_settings_.stream_error_on_invalid_http_message_ = false;
  codec_ = std::make_unique<Http1::ServerConnectionImpl>(
      connection_, http1CodecStats(), callbacks_, codec_settings_, max_request_headers_kb_,
      max_request_headers_count_, envoy::config::core::v3::HttpProtocolOptions::ALLOW,
      overload_manager_);

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n");
  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  auto status = codec_->dispatch(buffer);
  EXPECT_FALSE(response_encoder->streamErrorOnInvalidHttpMessage());
}

TEST_F(Http1ServerConnectionImplTest, CodecHasDefaultStreamErrorIfNotSet) {
  initialize();

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n");
  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  auto status = codec_->dispatch(buffer);
  EXPECT_FALSE(response_encoder->streamErrorOnInvalidHttpMessage());
}

TEST_F(Http1ServerConnectionImplTest, Http10) {
  codec_settings_.accept_http_10_ = true;
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{{":path", "/"}, {":method", "GET"}};
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), true));

  Buffer::OwnedImpl buffer("GET / HTTP/1.0\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());
  EXPECT_EQ(Protocol::Http10, codec_->protocol());
}

TEST_F(Http1ServerConnectionImplTest, ConnectWithoutAuthorityUsesHttp11WithLegacyParser) {
  codec_settings_.accept_http_10_ = true;
  auto legacy_codec = std::make_unique<LegacyParserServerConnectionImpl>(
      connection_, http1CodecStats(), callbacks_, codec_settings_, max_request_headers_kb_,
      max_request_headers_count_, headers_with_underscores_action_, overload_manager_);
  legacy_codec->useLegacyParser();
  codec_ = std::move(legacy_codec);

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });
  EXPECT_CALL(decoder,
              sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, "http1.codec_error"));

  Buffer::OwnedImpl buffer("CONNECT  HTTP/1.1\r\n"
                           "Host: foo.bar.com:80\r\n"
                           "foo: bar\r\n"
                           "baz: fuz\r\n"
                           "\r\n");
  const auto status = codec_->dispatch(buffer);

  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ("http/1.1 protocol error: HPE_INVALID_VERSION", status.message());
  EXPECT_EQ(Protocol::Http11, codec_->protocol());
  EXPECT_EQ("http1.codec_error", response_encoder->getStream().responseDetails());

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));
  response_encoder->encodeHeaders(TestResponseHeaderMapImpl{{":status", "400"}}, true);
  EXPECT_EQ("HTTP/1.1 400 Bad Request\r\ncontent-length: 0\r\n\r\n", output);
}

TEST_F(Http1ServerConnectionImplTest, Http10HostAdded) {
  codec_settings_.accept_http_10_ = true;
  codec_settings_.default_host_for_http_10_ = "example.com";
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {":path", "/"}, {":method", "GET"}, {":authority", "example.com"}};
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), true));

  Buffer::OwnedImpl buffer("GET / HTTP/1.0\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());
  EXPECT_EQ(Protocol::Http10, codec_->protocol());
}

TEST_F(Http1ServerConnectionImplTest, Http10AbsoluteNoOp) {
  codec_settings_.accept_http_10_ = true;
  initialize();

  TestRequestHeaderMapImpl expected_headers{{":path", "/"}, {":method", "GET"}};
  Buffer::OwnedImpl buffer("GET / HTTP/1.0\r\n\r\n");
  expectHeadersTest(Protocol::Http10, true, buffer, expected_headers);
}

TEST_F(Http1ServerConnectionImplTest, Http10Absolute) {
  codec_settings_.accept_http_10_ = true;
  initialize();

  TestRequestHeaderMapImpl expected_headers{{":authority", "www.somewhere.com"},
                                            {":scheme", "http"},
                                            {":path", "/foobar"},
                                            {":method", "GET"}};
  Buffer::OwnedImpl buffer("GET http://www.somewhere.com/foobar HTTP/1.0\r\n\r\n");
  expectHeadersTest(Protocol::Http10, true, buffer, expected_headers);
}

TEST_F(Http1ServerConnectionImplTest, Http10MultipleResponses) {
  codec_settings_.accept_http_10_ = true;
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);
  // Send a full HTTP/1.0 request and proxy a response.
  {
    Buffer::OwnedImpl buffer(
        "GET /foobar HTTP/1.0\r\nHost: www.somewhere.com\r\nconnection: keep-alive\r\n\r\n");
    Http::ResponseEncoder* response_encoder = nullptr;
    EXPECT_CALL(callbacks_, newStream(_, _))
        .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
          response_encoder = &encoder;
          return decoder;
        });

    EXPECT_CALL(decoder, decodeHeaders_(_, true));
    auto status = codec_->dispatch(buffer);
    EXPECT_OK(status);

    std::string output;
    ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));
    TestResponseHeaderMapImpl headers{{":status", "200"}};
    response_encoder->encodeHeaders(headers, true);
    EXPECT_EQ("HTTP/1.0 200 OK\r\ncontent-length: 0\r\n\r\n", output);
    EXPECT_EQ(Protocol::Http10, codec_->protocol());
  }

  // Now send an HTTP/1.1 request and make sure the protocol is tracked correctly.
  {
    Buffer::OwnedImpl buffer("GET /foobar HTTP/1.1\r\nHost: www.somewhere.com\r\n\r\n");

    EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
    EXPECT_CALL(decoder, decodeHeaders_(_, true));
    auto status = codec_->dispatch(buffer);
    EXPECT_OK(status);
    EXPECT_EQ(Protocol::Http11, codec_->protocol());
  }
}

TEST_F(Http1ServerConnectionImplTest, HttpVersion) {
  codec_settings_.accept_http_10_ = true;
  // SPELLCHECKER(off)
  HTTPStringTestCase kRequestHTTPStringTestCases[] = {{"", {}}, // HTTP/0.9 has no HTTP-version.
                                                      {"HTTP/1.0", {}},
                                                      {"HTTP/1.1", {}},
                                                      {"HTTP/9.1", {}},
                                                      {"aHTTP/1.1", "HPE_INVALID_VERSION"},
#ifdef ENVOY_ENABLE_UHV
                                                      {"HHTTP/1.1", "HPE_INVALID_VERSION"},
                                                      {"HTTPS/1.1", "HPE_INVALID_VERSION"},
#else
                                                      {"HHTTP/1.1", "HPE_INVALID_VERSION"},
                                                      {"HTTPS/1.1", "HPE_INVALID_VERSION"},
#endif
                                                      {"FTP/1.1", "HPE_INVALID_VERSION"},
                                                      {"HTTP/1.01", "HPE_INVALID_VERSION"},
                                                      {"HTTP/A.0", "HPE_INVALID_VERSION"}};
  // SPELLCHECKER(on)

  for (const auto& test_case : kRequestHTTPStringTestCases) {
    const std::optional<absl::string_view>& expected_error = test_case.expected_error_;
    initialize();

    MockRequestDecoder decoder;
    setupRequestDecoderMock(decoder);

    InSequence sequence;
    EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
    if (expected_error.has_value()) {
      EXPECT_CALL(decoder,
                  sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, "http1.codec_error"));
    } else {
      EXPECT_CALL(decoder, decodeHeaders_(_, true));
    }

    Buffer::OwnedImpl buffer(absl::StrCat("GET /", test_case.http_version_.empty() ? "" : " ",
                                          test_case.http_version_, "\r\n\r\n"));
    auto status = codec_->dispatch(buffer);

    if (expected_error.has_value()) {
      EXPECT_TRUE(isCodecProtocolError(status)) << test_case.http_version_;
      EXPECT_EQ(status.message(), absl::StrCat("http/1.1 protocol error: ", expected_error.value()))
          << test_case.http_version_;
    } else {
      EXPECT_OK(status) << test_case.http_version_;
    }
  }
}

TEST_F(Http1ServerConnectionImplTest, Http11AbsolutePath1) {
  initialize();

  TestRequestHeaderMapImpl expected_headers{
      {":authority", "www.somewhere.com"}, {":scheme", "http"}, {":path", "/"}, {":method", "GET"}};
  Buffer::OwnedImpl buffer("GET http://www.somewhere.com/ HTTP/1.1\r\nHost: bah\r\n\r\n");
  expectHeadersTest(Protocol::Http11, true, buffer, expected_headers);
}

TEST_F(Http1ServerConnectionImplTest, Http11AbsolutePath2) {
  initialize();

  TestRequestHeaderMapImpl expected_headers{{":authority", "www.somewhere.com"},
                                            {":scheme", "http"},
                                            {":path", "/foo/bar"},
                                            {":method", "GET"}};
  Buffer::OwnedImpl buffer("GET http://www.somewhere.com/foo/bar HTTP/1.1\r\nHost: bah\r\n\r\n");
  expectHeadersTest(Protocol::Http11, true, buffer, expected_headers);
}

TEST_F(Http1ServerConnectionImplTest, Http11AbsolutePathWithPort) {
  initialize();

  TestRequestHeaderMapImpl expected_headers{{":authority", "www.somewhere.com:4532"},
                                            {":scheme", "http"},
                                            {":path", "/foo/bar"},
                                            {":method", "GET"}};
  Buffer::OwnedImpl buffer(
      "GET http://www.somewhere.com:4532/foo/bar HTTP/1.1\r\nHost: bah\r\n\r\n");
  expectHeadersTest(Protocol::Http11, true, buffer, expected_headers);
}

TEST_F(Http1ServerConnectionImplTest, Http11AbsolutePathWithHttps) {
  initialize();

  TestRequestHeaderMapImpl expected_headers{{":authority", "www.somewhere.com"},
                                            {":scheme", "https"},
                                            {":path", "/foo/bar"},
                                            {":method", "GET"}};
  Buffer::OwnedImpl buffer("GET https://www.somewhere.com/foo/bar HTTP/1.1\r\nHost: bah\r\n\r\n");
  expectHeadersTest(Protocol::Http11, true, buffer, expected_headers);
}

TEST_F(Http1ServerConnectionImplTest, Http11AbsoluteEnabledNoOp) {
  initialize();

  TestRequestHeaderMapImpl expected_headers{
      {":authority", "bah"}, {":path", "/foo/bar"}, {":method", "GET"}};
  Buffer::OwnedImpl buffer("GET /foo/bar HTTP/1.1\r\nHost: bah\r\n\r\n");
  expectHeadersTest(Protocol::Http11, true, buffer, expected_headers);
}

TEST_F(Http1ServerConnectionImplTest, Http11InvalidRequest) {
  initialize();

  // Invalid because www.somewhere.com is not an absolute path nor an absolute url
  Buffer::OwnedImpl buffer("GET www.somewhere.com HTTP/1.1\r\nHost: bah\r\n\r\n");
  expect400(buffer, "http1.codec_error", "http/1.1 protocol error: HPE_INVALID_URL");
}

TEST_F(Http1ServerConnectionImplTest, Http11InvalidTrailerPost) {
  codec_settings_.enable_trailers_ = true;

  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  EXPECT_CALL(decoder, decodeHeaders_(_, false));
  // Verify that body is delivered as soon as the final chunk marker is found, even if an error is
  // found while processing trailers.
  Buffer::OwnedImpl expected_data("body");
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));

  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\n"
                           "Host: host\r\n"
                           "Transfer-Encoding: chunked\r\n\r\n"
                           "4\r\n"
                           "body\r\n0\r\n"
                           "badtrailer\r\n\r\n");

  EXPECT_CALL(decoder, sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, _));
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: HPE_INVALID_HEADER_TOKEN");
}

TEST_F(Http1ServerConnectionImplTest, Http11AbsolutePathNoSlash) {
  initialize();

  TestRequestHeaderMapImpl expected_headers{
      {":authority", "www.somewhere.com"}, {":scheme", "http"}, {":path", "/"}, {":method", "GET"}};
  Buffer::OwnedImpl buffer("GET http://www.somewhere.com HTTP/1.1\r\nHost: bah\r\n\r\n");
  expectHeadersTest(Protocol::Http11, true, buffer, expected_headers);
}

TEST_F(Http1ServerConnectionImplTest, Http11AbsolutePathBad) {
  initialize();

  Buffer::OwnedImpl buffer("GET * HTTP/1.1\r\nHost: bah\r\n\r\n");
  expect400(buffer, "http1.invalid_url", "http/1.1 protocol error: invalid url in request line");
}

TEST_F(Http1ServerConnectionImplTest, Http11AbsolutePortTooLarge) {
  initialize();

  Buffer::OwnedImpl buffer("GET http://foobar.com:1000000 HTTP/1.1\r\nHost: bah\r\n\r\n");
  expect400(buffer, "http1.invalid_url", "http/1.1 protocol error: invalid url in request line");
}

TEST_F(Http1ServerConnectionImplTest, SketchyConnectionHeader) {
  initialize();

  Buffer::OwnedImpl buffer(
      "GET / HTTP/1.1\r\nHost: bah\r\nConnection: a,b,c,d,e,f,g,h,i,j,k,l,m\r\n\r\n");
  expect400(buffer, "http1.connection_header_rejected", "Invalid nominated headers in Connection.");
}

TEST_F(Http1ServerConnectionImplTest, Http11RelativeOnly) {
  initialize();

  TestRequestHeaderMapImpl expected_headers{
      {":authority", "bah"}, {":path", "http://www.somewhere.com/"}, {":method", "GET"}};
  Buffer::OwnedImpl buffer("GET http://www.somewhere.com/ HTTP/1.1\r\nHost: bah\r\n\r\n");
  expectHeadersTest(Protocol::Http11, false, buffer, expected_headers);
}

TEST_F(Http1ServerConnectionImplTest, Http11Options) {
  initialize();

  TestRequestHeaderMapImpl expected_headers{
      {":authority", "www.somewhere.com"}, {":path", "*"}, {":method", "OPTIONS"}};
  Buffer::OwnedImpl buffer("OPTIONS * HTTP/1.1\r\nHost: www.somewhere.com\r\n\r\n");
  expectHeadersTest(Protocol::Http11, true, buffer, expected_headers);
}

TEST_F(Http1ServerConnectionImplTest, SimpleGet) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{{":path", "/"}, {":method", "GET"}};
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), true));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());
  EXPECT_EQ(Protocol::Http11, codec_->protocol());
}

TEST_F(Http1ServerConnectionImplTest, ProtocolStreamId) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  TestRequestHeaderMapImpl expected_headers{{":path", "/"}, {":method", "GET"}};
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), true));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_EQ(std::nullopt, response_encoder->getStream().codecStreamId());
}

// Test that if the stream is not created at the time an error is detected, it
// is created as part of sending the protocol error.
TEST_F(Http1ServerConnectionImplTest, BadRequestNoStream) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
  // Check that before any headers are parsed, requests do not look like HEAD or gRPC requests.
  EXPECT_CALL(decoder, sendLocalReply(_, _, _, _, _));

  Buffer::OwnedImpl buffer("bad\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
}

TEST_F(Http1ServerConnectionImplTest, RejectCustomMethod) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
  EXPECT_CALL(decoder, sendLocalReply(_, _, _, _, _));

  Buffer::OwnedImpl buffer("BAD / HTTP/1.1\r\n");
  auto status = codec_->dispatch(buffer);

  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: HPE_INVALID_METHOD");
}

TEST_F(Http1ServerConnectionImplTest, RejectInvalidCharacterInMethod) {
  codec_settings_.allow_custom_methods_ = true;
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
  EXPECT_CALL(decoder, sendLocalReply(_, _, _, _, _));

  Buffer::OwnedImpl buffer("B{}D / HTTP/1.1\r\n");
  auto status = codec_->dispatch(buffer);

  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: HPE_INVALID_METHOD");
}

TEST_F(Http1ServerConnectionImplTest, AllowCustomMethod) {

  codec_settings_.allow_custom_methods_ = true;
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  Buffer::OwnedImpl buffer("BAD / HTTP/1.1\r\n");
  auto status = codec_->dispatch(buffer);
  ASSERT_OK(status);

  TestRequestHeaderMapImpl expected_headers{
      {":authority", "example.com"}, {":path", "/"}, {":method", "BAD"}, {"foo", "bar"}};
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), true));

  Buffer::OwnedImpl headers("host: example.com\r\nfoo: bar\r\n\r\n");
  status = codec_->dispatch(headers);
  EXPECT_OK(status);
}

// The QUERY method of RFC 10008 is accepted without `allow_custom_methods`, and its mandatory
// request content is delivered to the decoder.
TEST_F(Http1ServerConnectionImplTest, QueryMethodWithContentLength) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{{":authority", "example.com"},
                                            {":path", "/search"},
                                            {":method", "QUERY"},
                                            {"content-type", "application/sql"},
                                            {"content-length", "9"}};
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));

  Buffer::OwnedImpl expected_data1("SELECT 1;");
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data1), false));

  Buffer::OwnedImpl expected_data2;
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data2), true));

  Buffer::OwnedImpl buffer("QUERY /search HTTP/1.1\r\nhost: example.com\r\n"
                           "content-type: application/sql\r\ncontent-length: 9\r\n\r\nSELECT 1;");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());
}

TEST_F(Http1ServerConnectionImplTest, BadRequestStartedStream) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  Buffer::OwnedImpl buffer("G");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);

  Buffer::OwnedImpl buffer2("g\r\n");
  EXPECT_CALL(decoder, sendLocalReply(_, _, _, _, _));
  status = codec_->dispatch(buffer2);
  EXPECT_TRUE(isCodecProtocolError(status));
}

TEST_F(Http1ServerConnectionImplTest, FloodProtection) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Buffer::OwnedImpl local_buffer;
  // Read a request and send a response, without draining the response from the
  // connection buffer. The first two should not cause problems.
  for (int i = 0; i < 2; ++i) {
    Http::ResponseEncoder* response_encoder = nullptr;
    EXPECT_CALL(callbacks_, newStream(_, _))
        .WillOnce([&](Http::ResponseEncoder& encoder, bool) -> Http::RequestDecoder& {
          response_encoder = &encoder;
          return decoder;
        });

    Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n\r\n");
    auto status = codec_->dispatch(buffer);
    EXPECT_OK(status);
    EXPECT_EQ(0U, buffer.length());

    // In most tests the write output is serialized to a buffer here it is
    // ignored to build up queued "end connection" sentinels.
    EXPECT_CALL(connection_, write(_, _))

        .WillOnce([&](Buffer::Instance& data, bool) -> void {
          // Move the response out of data while preserving the buffer fragment sentinels.
          local_buffer.move(data);
        });

    TestResponseHeaderMapImpl headers{{":status", "200"}};
    response_encoder->encodeHeaders(headers, true);
  }

  // Trying to accept a third request with two buffered responses in the queue should trigger flood
  // protection.
  {
    EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

    Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n\r\n");
    auto status = codec_->dispatch(buffer);
    EXPECT_TRUE(isBufferFloodError(status));
    EXPECT_EQ(status.message(), "Too many responses queued.");
    EXPECT_EQ(1, store_.counter("http1.response_flood").value());
  }
}

TEST_F(Http1ServerConnectionImplTest, HostHeaderTranslation) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {":authority", "hello"}, {":path", "/"}, {":method", "GET"}};
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), true));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\nHOST: hello\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());
}

// Ensures that requests with invalid HTTP header values are properly rejected
// when the runtime guard is enabled for the feature.
TEST_F(Http1ServerConnectionImplTest, HeaderInvalidCharsRejection) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });
  Buffer::OwnedImpl buffer(
      absl::StrCat("GET / HTTP/1.1\r\nHOST: h.com\r\nfoo: ", std::string(1, 3), "\r\n\r\n"));
  EXPECT_CALL(decoder, sendLocalReply(_, _, _, _, _));
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: header value contains invalid chars");
  EXPECT_EQ("http1.invalid_characters", response_encoder->getStream().responseDetails());
}

// Ensures that request headers with names containing the underscore character are allowed
// when the option is set to allow.
TEST_F(Http1ServerConnectionImplTest, HeaderNameWithUnderscoreAllowed) {
  headers_with_underscores_action_ = envoy::config::core::v3::HttpProtocolOptions::ALLOW;
  initialize();

  MockRequestDecoderShimWithUhv decoder(header_validator_.get(), connection_);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {":authority", "h.com"},
      {":path", "/"},
      {":method", "GET"},
      {"foo_bar", "bar"},
  };
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), true));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\nHOST: h.com\r\nfoo_bar: bar\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());
  EXPECT_EQ(0, store_.counter("http1.dropped_headers_with_underscores").value());
}

// Ensures that request headers with names containing the underscore character are dropped
// when the option is set to drop headers.
TEST_F(Http1ServerConnectionImplTest, HeaderNameWithUnderscoreAreDropped) {
  headers_with_underscores_action_ = envoy::config::core::v3::HttpProtocolOptions::DROP_HEADER;
  initialize();

  MockRequestDecoderShimWithUhv decoder(header_validator_.get(), connection_);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {":authority", "h.com"},
      {":path", "/"},
      {":method", "GET"},
  };
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), true));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\nHOST: h.com\r\nfoo_bar: bar\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());
  EXPECT_EQ(1, store_.counter("http1.dropped_headers_with_underscores").value());
}

// Ensures that request with header names containing the underscore character are rejected
// when the option is set to reject request.
TEST_F(Http1ServerConnectionImplTest, HeaderNameWithUnderscoreCauseRequestRejected) {
  headers_with_underscores_action_ = envoy::config::core::v3::HttpProtocolOptions::REJECT_REQUEST;
  initialize();

  MockRequestDecoderShimWithUhv decoder(header_validator_.get(), connection_);
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        decoder.setResponseEncoder(response_encoder);
        return decoder;
      });

  EXPECT_CALL(decoder, sendLocalReply(Http::Code::BadRequest, _, _, _, _));
  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\nHOST: h.com\r\nfoo_bar: bar\r\n\r\n");
  auto status = codec_->dispatch(buffer);
#ifdef ENVOY_ENABLE_UHV
  // With header validator enabled, request and connection are rejected at the HCM level and
  // the codec no longer reports a parsing error from the dispatch call.
  EXPECT_OK(status);
#else
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: header name contains underscores");
  EXPECT_EQ("http1.unexpected_underscore", response_encoder->getStream().responseDetails());
#endif
  EXPECT_EQ(1, store_.counter("http1.requests_rejected_with_underscores_in_headers").value());
}

TEST_F(Http1ServerConnectionImplTest, HeaderInvalidAuthority) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });
  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\nHOST: h.\"com\r\n\r\n");
  EXPECT_CALL(decoder, sendLocalReply(_, _, _, _, _));
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(),
            "http/1.1 protocol error: request headers failed spec compliance checks");
  EXPECT_EQ("http.invalid_authority", response_encoder->getStream().responseDetails());
}

// Mutate an HTTP GET with embedded NULs, this should always be rejected in some
// way (not necessarily with "head value contains NUL" though).
TEST_F(Http1ServerConnectionImplTest, HeaderMutateEmbeddedNul) {
  const absl::string_view example_input = "GET / HTTP/1.1\r\nHOST: h.com\r\nfoo: barbaz\r\n";

  for (size_t n = 0; n < example_input.size(); ++n) {
    initialize();

    MockRequestDecoder decoder;
    setupRequestDecoderMock(decoder);

    InSequence sequence;
    EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

    Buffer::OwnedImpl buffer(
        absl::StrCat(example_input.substr(0, n), kNullCharacter, example_input.substr(n), "\r\n"));
    EXPECT_CALL(decoder, sendLocalReply(_, _, _, _, _));
    auto status = codec_->dispatch(buffer);
    EXPECT_THAT(status, HasStatusMessage(testing::HasSubstr("http/1.1 protocol error:"))) << n;
    EXPECT_TRUE(isCodecProtocolError(status));
  }
}

// Mutate the trailers with an HTTP POST with embedded NULs.
// This should always be rejected.
TEST_F(Http1ServerConnectionImplTest, TrailerMutateEmbeddedNul) {
  codec_settings_.enable_trailers_ = true;

  const absl::string_view headers_and_body = "POST / HTTP/1.1\r\ntransfer-encoding: chunked\r\n\r\n"
                                             "6\r\nHello \r\n"
                                             "5\r\nWorld\r\n"
                                             "0\r\n";
  const absl::string_view trailers = "hello: world\r\nsecond: header\r\n";

  for (size_t n = 0; n < trailers.size(); ++n) {
    initialize();

    MockRequestDecoder decoder;
    setupRequestDecoderMock(decoder);

    InSequence sequence;
    EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

    Buffer::OwnedImpl buffer(absl::StrCat(headers_and_body, trailers.substr(0, n), kNullCharacter,
                                          trailers.substr(n), "\r\n"));
    EXPECT_CALL(decoder, decodeHeaders_).Times(testing::AnyNumber());
    EXPECT_CALL(decoder, decodeData).Times(testing::AnyNumber());
    EXPECT_CALL(decoder, sendLocalReply);
    auto status = codec_->dispatch(buffer);
    EXPECT_THAT(status, HasStatusMessage(testing::HasSubstr("http/1.1 protocol error:"))) << n;
    EXPECT_TRUE(isCodecProtocolError(status));
  }
}
// Mutate an HTTP GET with CR or LF. These can cause an error status or maybe
// result in a valid decodeHeaders(). In any case, the validHeaderString()
// ASSERTs should validate we never have any embedded CR or LF.
TEST_F(Http1ServerConnectionImplTest, HeaderMutateEmbeddedCRLF) {
  const std::string example_input = "GET / HTTP/1.1\r\nHOST: h.com\r\nfoo: barbaz\r\n";

  for (const char c : {'\r', '\n'}) {
    for (size_t n = 1; n < example_input.size(); ++n) {
      initialize();

      InSequence sequence;

      NiceMock<MockRequestDecoder> decoder;
      EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

      Buffer::OwnedImpl buffer(
          absl::StrCat(example_input.substr(0, n), std::string(1, c), example_input.substr(n)));
      // May or may not cause an error status, but should never trip on a debug ASSERT.
      auto status = codec_->dispatch(buffer);
    }
  }
}

TEST_F(Http1ServerConnectionImplTest, CloseDuringHeadersComplete) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {"content-length", "5"}, {":path", "/"}, {":method", "POST"}};
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false))
      .WillOnce([&](Http::RequestHeaderMapSharedPtr&, bool) -> void {
        connection_.state_ = Network::Connection::State::Closing;
      });
  EXPECT_CALL(decoder, decodeData(_, _)).Times(0);

  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\ncontent-length: 5\r\n\r\n12345");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_NE(0U, buffer.length());
}

TEST_F(Http1ServerConnectionImplTest, PostWithContentLength) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {"content-length", "5"}, {":path", "/"}, {":method", "POST"}};
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));

  Buffer::OwnedImpl expected_data1("12345");
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data1), false));

  Buffer::OwnedImpl expected_data2;
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data2), true));

  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\ncontent-length: 5\r\n\r\n12345");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());
}

// Verify that headers and body with content length are processed correctly and data is merged
// before the decodeData call even if delivered in a buffer that holds 1 byte per slice.
TEST_F(Http1ServerConnectionImplTest, PostWithContentLengthFragmentedBuffer) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {"content-length", "5"}, {":path", "/"}, {":method", "POST"}};
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));

  Buffer::OwnedImpl expected_data1("12345");
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data1), false));

  Buffer::OwnedImpl expected_data2;
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data2), true));

  Buffer::OwnedImpl buffer =
      createBufferWithNByteSlices("POST / HTTP/1.1\r\ncontent-length: 5\r\n\r\n12345", 1);
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());
}

TEST_F(Http1ServerConnectionImplTest, HeaderOnlyResponse) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestResponseHeaderMapImpl headers{{":status", "200"}};
  response_encoder->encodeHeaders(headers, true);
  EXPECT_EQ("HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n", output);
  EXPECT_EQ(Protocol::Http11, codec_->protocol());
}

// As with Http1ClientConnectionImplTest.LargeHeaderRequestEncode but validate
// the response encoder instead of request encoder.
TEST_F(Http1ServerConnectionImplTest, LargeHeaderResponseEncode) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  const std::string long_header_value = std::string(79 * 1024, 'a');
  TestResponseHeaderMapImpl headers{{":status", "200"}, {"foo", long_header_value}};
  response_encoder->encodeHeaders(headers, true);
  EXPECT_EQ("HTTP/1.1 200 OK\r\nfoo: " + long_header_value + "\r\ncontent-length: 0\r\n\r\n",
            output);
}

TEST_F(Http1ServerConnectionImplTest, HeaderOnlyResponseTrainProperHeaders) {
  codec_settings_.header_key_format_ = Http1Settings::HeaderKeyFormat::ProperCase;
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestResponseHeaderMapImpl headers{
      {":status", "200"}, {"some-header", "foo"}, {"some#header", "baz"}};
  response_encoder->encodeHeaders(headers, true);
  EXPECT_EQ("HTTP/1.1 200 OK\r\nSome-Header: foo\r\nSome#Header: baz\r\nContent-Length: 0\r\n\r\n",
            output);
}

TEST_F(Http1ServerConnectionImplTest, 304ResponseTransferEncodingNotAddedWhenContentLengthPresent) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\nif-none-match: \"1234567890\"\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestResponseHeaderMapImpl headers{
      {":status", "304"}, {"etag", "\"1234567890\""}, {"content-length", "123"}};
  response_encoder->encodeHeaders(headers, true);
  EXPECT_EQ("HTTP/1.1 304 Not Modified\r\netag: \"1234567890\"\r\ncontent-length: 123\r\n\r\n",
            output);
}

// Upstream response 304 without content-length header
// 304 Response does not need to have Transfer-Encoding added even it's allowed by RFC 7230,
// Section 3.3.1. Both GET and HEAD response are the same and consistent
TEST_F(Http1ServerConnectionImplTest,
       304ResponseTransferEncodingContentLengthNotAddedWhenContentLengthNotPresent) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .Times(2)
      .WillRepeatedly([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\nif-none-match: \"1234567890\"\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestResponseHeaderMapImpl headers{{":status", "304"}, {"etag", "\"1234567890\""}};
  response_encoder->encodeHeaders(headers, true);
  EXPECT_EQ("HTTP/1.1 304 Not Modified\r\netag: \"1234567890\"\r\n\r\n", output);

  buffer.add("HEAD / HTTP/1.1\r\nif-none-match: \"1234567890\"\r\n\r\n");
  status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());

  output.clear();
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  response_encoder->encodeHeaders(headers, true);
  EXPECT_EQ("HTTP/1.1 304 Not Modified\r\netag: \"1234567890\"\r\n\r\n", output);
}

TEST_F(Http1ServerConnectionImplTest, HeaderOnlyResponseWith204) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestResponseHeaderMapImpl headers{{":status", "204"}};
  response_encoder->encodeHeaders(headers, true);
  EXPECT_EQ("HTTP/1.1 204 No Content\r\n\r\n", output);
}

TEST_F(Http1ServerConnectionImplTest, HeaderOnlyResponseWith100Then200) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestResponseHeaderMapImpl continue_headers{{":status", "100"}};
  response_encoder->encode1xxHeaders(continue_headers);
  EXPECT_EQ("HTTP/1.1 100 Continue\r\n\r\n", output);
  output.clear();

  // Test the special case where we encode 100 headers (no content length may be
  // appended) then 200 headers (content length 0 will be appended).
  TestResponseHeaderMapImpl headers{{":status", "200"}};
  response_encoder->encodeHeaders(headers, true);
  EXPECT_EQ("HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n", output);
}

TEST_F(Http1ServerConnectionImplTest, MetadataTest) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });
  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());

  MetadataMap metadata_map = {{"key", "value"}};
  MetadataMapPtr metadata_map_ptr = std::make_unique<MetadataMap>(metadata_map);
  MetadataMapVector metadata_map_vector;
  metadata_map_vector.push_back(std::move(metadata_map_ptr));
  response_encoder->encodeMetadata(metadata_map_vector);
  EXPECT_EQ(1, store_.counter("http1.metadata_not_supported_error").value());
}

TEST_F(Http1ServerConnectionImplTest, ChunkedResponse) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault([&output](Buffer::Instance& data, bool) {
    // Verify that individual writes into the codec's output buffer were coalesced into a single
    // slice
    ASSERT_EQ(1, data.getRawSlices().size());
    output.append(data.toString());
    data.drain(data.length());
  });

  TestResponseHeaderMapImpl headers{{":status", "200"}};
  response_encoder->encodeHeaders(headers, false);

  Buffer::OwnedImpl data("Hello World");
  response_encoder->encodeData(data, true);

  EXPECT_EQ("HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\nb\r\nHello "
            "World\r\n0\r\n\r\n",
            output);
}

TEST_F(Http1ServerConnectionImplTest, VerifyRequestHeaderTrailerMapMaxLimits) {
  initialize();
  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);

  InSequence sequence;

  codec_settings_.allow_absolute_url_ = true;
  codec_settings_.enable_trailers_ = true;
  codec_ = std::make_unique<Http1::ServerConnectionImpl>(
      connection_, http1CodecStats(), callbacks_, codec_settings_, max_request_headers_kb_,
      max_request_headers_count_, envoy::config::core::v3::HttpProtocolOptions::ALLOW,
      overload_manager_);

  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
  TestRequestHeaderMapImpl expected_headers{
      {{":path", "/"}, {":method", "POST"}, {"transfer-encoding", "chunked"}},
      max_request_headers_kb_,
      max_request_headers_count_};
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqualWithMaxSize(&expected_headers), false));
  Buffer::OwnedImpl expected_data("Hello World");
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));

  TestRequestTrailerMapImpl expected_trailers{{{"hello", "world"}, {"second", "header"}},
                                              max_request_headers_kb_,
                                              max_request_headers_count_};
  EXPECT_CALL(decoder, decodeTrailers_(HeaderMapEqualWithMaxSize(&expected_trailers)));

  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\ntransfer-encoding: chunked\r\n\r\n"
                           "6\r\nHello \r\n"
                           "5\r\nWorld\r\n"
                           "0\r\nhello: world\r\nsecond: header\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
}

TEST_F(Http1ServerConnectionImplTest, ChunkedResponseWithTrailers) {
  codec_settings_.enable_trailers_ = true;
  initialize();
  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestResponseHeaderMapImpl headers{{":status", "200"}};
  response_encoder->encodeHeaders(headers, false);

  Buffer::OwnedImpl data("Hello World");
  response_encoder->encodeData(data, false);

  TestResponseTrailerMapImpl trailers{{"foo", "bar"}, {"foo", "baz"}};
  response_encoder->encodeTrailers(trailers);

  EXPECT_EQ("HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\nb\r\nHello "
            "World\r\n0\r\nfoo: bar\r\nfoo: baz\r\n\r\n",
            output);
}

TEST_F(Http1ServerConnectionImplTest, ContentLengthResponse) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestResponseHeaderMapImpl headers{{":status", "200"}, {"content-length", "11"}};
  response_encoder->encodeHeaders(headers, false);

  Buffer::OwnedImpl data("Hello World");
  response_encoder->encodeData(data, true);
  EXPECT_EQ("HTTP/1.1 200 OK\r\ncontent-length: 11\r\n\r\nHello World", output);
}

TEST_F(Http1ServerConnectionImplTest, HeadRequestResponse) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  Buffer::OwnedImpl buffer("HEAD / HTTP/1.1\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestResponseHeaderMapImpl headers{{":status", "200"}, {"content-length", "5"}};
  response_encoder->encodeHeaders(headers, true);
  EXPECT_EQ("HTTP/1.1 200 OK\r\ncontent-length: 5\r\n\r\n", output);
}

TEST_F(Http1ServerConnectionImplTest, HeadChunkedRequestResponse) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  Buffer::OwnedImpl buffer("HEAD / HTTP/1.1\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestResponseHeaderMapImpl headers{{":status", "200"}};
  response_encoder->encodeHeaders(headers, true);
  EXPECT_EQ("HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n", output);
}

TEST_F(Http1ServerConnectionImplTest, DoubleRequest) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .Times(2)
      .WillRepeatedly([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  std::string request("GET / HTTP/1.1\r\n\r\n");
  Buffer::OwnedImpl buffer(request);
  buffer.add(request);

  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(request.size(), buffer.length());

  response_encoder->encodeHeaders(TestResponseHeaderMapImpl{{":status", "200"}}, true);

  status = codec_->dispatch(buffer);
  EXPECT_EQ(0U, buffer.length());
}

TEST_F(Http1ServerConnectionImplTest, RequestWithTrailersDropped) { expectTrailersTest(false); }

TEST_F(Http1ServerConnectionImplTest, RequestWithTrailersKept) { expectTrailersTest(true); }

TEST_F(Http1ServerConnectionImplTest, IgnoreUpgradeH2c) {
  initialize();

  TestRequestHeaderMapImpl expected_headers{
      {":authority", "www.somewhere.com"}, {":scheme", "http"}, {":path", "/"}, {":method", "GET"}};
  Buffer::OwnedImpl buffer(
      "GET http://www.somewhere.com/ HTTP/1.1\r\nConnection: "
      "Upgrade, HTTP2-Settings\r\nUpgrade: h2c\r\nHTTP2-Settings: token64\r\nHost: bah\r\n\r\n");
  expectHeadersTest(Protocol::Http11, true, buffer, expected_headers);
}

TEST_F(Http1ServerConnectionImplTest, IgnoreUpgradeH2cClose) {
  initialize();

  TestRequestHeaderMapImpl expected_headers{{":authority", "www.somewhere.com"},
                                            {":scheme", "http"},
                                            {":path", "/"},
                                            {":method", "GET"},
                                            {"connection", "Close"}};
  Buffer::OwnedImpl buffer("GET http://www.somewhere.com/ HTTP/1.1\r\nConnection: "
                           "Upgrade, Close, HTTP2-Settings\r\nUpgrade: h2c\r\nHTTP2-Settings: "
                           "token64\r\nHost: bah\r\n\r\n");
  expectHeadersTest(Protocol::Http11, true, buffer, expected_headers);
}

TEST_F(Http1ServerConnectionImplTest, IgnoreUpgradeH2cCloseEtc) {
  initialize();

  TestRequestHeaderMapImpl expected_headers{{":authority", "www.somewhere.com"},
                                            {":scheme", "http"},
                                            {":path", "/"},
                                            {":method", "GET"},
                                            {"connection", "Close"}};
  Buffer::OwnedImpl buffer("GET http://www.somewhere.com/ HTTP/1.1\r\nConnection: "
                           "Upgrade, Close, HTTP2-Settings, Etc\r\nUpgrade: h2c\r\nHTTP2-Settings: "
                           "token64\r\nHost: bah\r\n\r\n");
  expectHeadersTest(Protocol::Http11, true, buffer, expected_headers);
}

TEST_F(Http1ServerConnectionImplTest, IgnoreSpecificTLSVersionUpgradeRequest) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  envoy::type::matcher::v3::StringMatcher matcher;
  matcher.set_exact("TLS/1.2");
  std::vector<Matchers::StringMatcherPtr> matchers;
  matchers.push_back(std::make_unique<Envoy::Matchers::StringMatcherImpl>(matcher, context));
  codec_settings_.ignore_upgrade_matchers_ =
      std::make_shared<const std::vector<Matchers::StringMatcherPtr>>(std::move(matchers));

  initialize();

  TestRequestHeaderMapImpl expected_headers{
      {":authority", "www.somewhere.com"}, {":scheme", "http"}, {":path", "/"}, {":method", "GET"}};
  Buffer::OwnedImpl buffer("GET http://www.somewhere.com/ HTTP/1.1\r\nConnection: Upgrade\r\n"
                           "Upgrade: TLS/1.2\r\nHost: bah\r\n\r\n");
  expectHeadersTest(Protocol::Http11, true, buffer, expected_headers);
}

TEST_F(Http1ServerConnectionImplTest, IgnorePrefixUpgradeRequest) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  envoy::type::matcher::v3::StringMatcher matcher;
  matcher.set_prefix("TLS/");
  std::vector<Matchers::StringMatcherPtr> matchers;
  matchers.push_back(std::make_unique<Envoy::Matchers::StringMatcherImpl>(matcher, context));
  codec_settings_.ignore_upgrade_matchers_ =
      std::make_shared<const std::vector<Matchers::StringMatcherPtr>>(std::move(matchers));

  initialize();

  TestRequestHeaderMapImpl expected_headers{
      {":authority", "www.somewhere.com"}, {":scheme", "http"}, {":path", "/"}, {":method", "GET"}};
  Buffer::OwnedImpl buffer("GET http://www.somewhere.com/ HTTP/1.1\r\nConnection: Upgrade\r\n"
                           "Upgrade: TLS/1.1, TLS/1.2\r\nHost: bah\r\n\r\n");
  expectHeadersTest(Protocol::Http11, true, buffer, expected_headers);
}

TEST_F(Http1ServerConnectionImplTest, PartialIgnoreUpgradeRequest) {
  NiceMock<Server::Configuration::MockServerFactoryContext> context;
  envoy::type::matcher::v3::StringMatcher matcher;
  matcher.set_exact("TLS/1.2");
  std::vector<Matchers::StringMatcherPtr> matchers;
  matchers.push_back(std::make_unique<Envoy::Matchers::StringMatcherImpl>(matcher, context));
  codec_settings_.ignore_upgrade_matchers_ =
      std::make_shared<const std::vector<Matchers::StringMatcherPtr>>(std::move(matchers));

  initialize();

  InSequence sequence;
  NiceMock<MockRequestDecoder> decoder;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {":path", "/"}, {":method", "GET"}, {"connection", "upgrade"}, {"upgrade", "TLS/1.1"}};
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));

  Buffer::OwnedImpl buffer(
      "GET / HTTP/1.1\r\nConnection: upgrade\r\nUpgrade: TLS/1.1, TLS/1.2\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
}

TEST_F(Http1ServerConnectionImplTest, NoIgnoreUpgradeRequest) {
  initialize();

  InSequence sequence;
  NiceMock<MockRequestDecoder> decoder;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {":path", "/"}, {":method", "GET"}, {"connection", "upgrade"}, {"upgrade", "TLS/1.2"}};
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  ;

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\nConnection: upgrade\r\nUpgrade: TLS/1.2\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
}

TEST_F(Http1ServerConnectionImplTest, UpgradeRequest) {
  initialize();

  InSequence sequence;
  NiceMock<MockRequestDecoder> decoder;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  EXPECT_CALL(decoder, decodeHeaders_(_, false));
  Buffer::OwnedImpl buffer(
      "POST / HTTP/1.1\r\nConnection: upgrade\r\nUpgrade: foo\r\ncontent-length:5\r\n\r\n");
  auto status = codec_->dispatch(buffer);

  Buffer::OwnedImpl expected_data1("12345");
  Buffer::OwnedImpl body("12345");
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data1), false));
  status = codec_->dispatch(body);

  Buffer::OwnedImpl expected_data2("abcd");
  Buffer::OwnedImpl websocket_payload("abcd");
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data2), false));
  status = codec_->dispatch(websocket_payload);
  EXPECT_OK(status);
}

TEST_F(Http1ServerConnectionImplTest, UpgradeRequestWithEarlyData) {
  initialize();

  InSequence sequence;
  NiceMock<MockRequestDecoder> decoder;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  Buffer::OwnedImpl expected_data("12345abcd");
  EXPECT_CALL(decoder, decodeHeaders_(_, false));
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));
  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\nConnection: upgrade\r\nUpgrade: "
                           "foo\r\ncontent-length:5\r\n\r\n12345abcd");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
}

TEST_F(Http1ServerConnectionImplTest, UpgradeRequestWithTEChunked) {
  initialize();

  InSequence sequence;
  NiceMock<MockRequestDecoder> decoder;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  // Even with T-E chunked, the data should neither be inspected for (the not
  // present in this unit test) chunks, but simply passed through.
  Buffer::OwnedImpl expected_data("12345abcd");
  EXPECT_CALL(decoder, decodeHeaders_(_, false));
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));
  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\nConnection: upgrade\r\nUpgrade: "
                           "foo\r\ntransfer-encoding: chunked\r\n\r\n12345abcd");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
}

TEST_F(Http1ServerConnectionImplTest, UpgradeRequestWithNoBody) {
  initialize();

  InSequence sequence;
  NiceMock<MockRequestDecoder> decoder;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  // Make sure we avoid the deferred_end_stream_headers_ optimization for
  // requests-with-no-body.
  Buffer::OwnedImpl expected_data("abcd");
  EXPECT_CALL(decoder, decodeHeaders_(_, false));
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));
  Buffer::OwnedImpl buffer(
      "GET / HTTP/1.1\r\nConnection: upgrade\r\nUpgrade: foo\r\ncontent-length: 0\r\n\r\nabcd");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
}

// Test that 101 upgrade responses do not contain content-length or transfer-encoding headers.
TEST_F(Http1ServerConnectionImplTest, UpgradeRequestResponseHeaders) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\nConnection: upgrade\r\nUpgrade: foo\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0U, buffer.length());

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestResponseHeaderMapImpl headers{{":status", "101"}};
  response_encoder->encodeHeaders(headers, false);
  EXPECT_EQ("HTTP/1.1 101 Switching Protocols\r\n\r\n", output);
}

TEST_F(Http1ServerConnectionImplTest, ConnectRequestNoContentLength) {
  initialize();

  InSequence sequence;
  NiceMock<MockRequestDecoder> decoder;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {":authority", "host:80"},
      {":method", "CONNECT"},
  };
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  Buffer::OwnedImpl buffer("CONNECT host:80 HTTP/1.1\r\n\r\n");
  auto status = codec_->dispatch(buffer);

  Buffer::OwnedImpl expected_data("abcd");
  Buffer::OwnedImpl connect_payload("abcd");
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));
  status = codec_->dispatch(connect_payload);
  EXPECT_OK(status);
}

// We use the absolute URL parsing code for CONNECT requests, but it does not
// actually allow absolute URLs.
TEST_F(Http1ServerConnectionImplTest, ConnectRequestAbsoluteURLNotallowed) {
  initialize();

  InSequence sequence;
  NiceMock<MockRequestDecoder> decoder;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  Buffer::OwnedImpl buffer("CONNECT http://host:80 HTTP/1.1\r\n\r\n");
  EXPECT_CALL(decoder, sendLocalReply(_, _, _, _, _));
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
}

TEST_F(Http1ServerConnectionImplTest, ConnectRequestWithEarlyData) {
  initialize();

  InSequence sequence;
  NiceMock<MockRequestDecoder> decoder;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  Buffer::OwnedImpl expected_data("abcd");
  EXPECT_CALL(decoder, decodeHeaders_(_, false));
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));
  Buffer::OwnedImpl buffer("CONNECT host:80 HTTP/1.1\r\n\r\nabcd");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
}

TEST_F(Http1ServerConnectionImplTest, ConnectRequestWithTEChunked) {
  initialize();

  MockRequestDecoderShimWithUhv decoder(header_validator_.get(), connection_);
  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        decoder.setResponseEncoder(&encoder);
        return decoder;
      });

  // Per https://tools.ietf.org/html/rfc7231#section-4.3.6 CONNECT with body has no defined
  // semantics: Envoy will reject chunked CONNECT requests.
#ifdef ENVOY_ENABLE_UHV
  EXPECT_CALL(decoder, sendLocalReply(Http::Code::BadRequest, _, _, _, _));
#else
  EXPECT_CALL(decoder, sendLocalReply(Http::Code::NotImplemented, _, _, _,
                                      "http1.invalid_transfer_encoding"));
#endif
  Buffer::OwnedImpl buffer(
      "CONNECT host:80 HTTP/1.1\r\ntransfer-encoding: chunked\r\n\r\n12345abcd");
  auto status = codec_->dispatch(buffer);
#ifdef ENVOY_ENABLE_UHV
  EXPECT_OK(status);
#else
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: unsupported transfer encoding");
#endif
}

TEST_F(Http1ServerConnectionImplTest, ConnectRequestWithNonZeroContentLength) {
  initialize();

  InSequence sequence;
  NiceMock<MockRequestDecoder> decoder;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  // Make sure we avoid the deferred_end_stream_headers_ optimization for
  // requests-with-no-body.
  Buffer::OwnedImpl buffer("CONNECT host:80 HTTP/1.1\r\ncontent-length: 1\r\n\r\nabcd");
  EXPECT_CALL(decoder, sendLocalReply(_, _, _, _, _));
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: unsupported content length");
}

TEST_F(Http1ServerConnectionImplTest, ConnectRequestWithZeroContentLength) {
  initialize();

  InSequence sequence;
  NiceMock<MockRequestDecoder> decoder;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  // Make sure we avoid the deferred_end_stream_headers_ optimization for
  // requests-with-no-body.
  Buffer::OwnedImpl expected_data("abcd");
  EXPECT_CALL(decoder, decodeHeaders_(_, false));
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));
  Buffer::OwnedImpl buffer("CONNECT host:80 HTTP/1.1\r\ncontent-length: 0\r\n\r\nabcd");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
}

TEST_F(Http1ServerConnectionImplTest, WatermarkTest) {
  EXPECT_CALL(connection_, bufferLimit()).WillOnce(Return(10));
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n\r\n");
  auto status = codec_->dispatch(buffer);

  Http::MockStreamCallbacks stream_callbacks;
  response_encoder->getStream().addCallbacks(stream_callbacks);

  // Fake a call from the underlying Network::Connection and verify the stream is notified.
  EXPECT_CALL(stream_callbacks, onAboveWriteBufferHighWatermark());
  static_cast<ServerConnection*>(codec_.get())
      ->onUnderlyingConnectionAboveWriteBufferHighWatermark();

  EXPECT_CALL(stream_callbacks, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(stream_callbacks, onBelowWriteBufferLowWatermark());
  TestResponseHeaderMapImpl headers{{":status", "200"}};
  response_encoder->encodeHeaders(headers, false);

  // Fake out the underlying Network::Connection buffer being drained.
  EXPECT_CALL(stream_callbacks, onBelowWriteBufferLowWatermark());
  static_cast<ServerConnection*>(codec_.get())
      ->onUnderlyingConnectionBelowWriteBufferLowWatermark();
}

TEST_F(Http1ServerConnectionImplTest, TestSmugglingDisallowChunkedContentLength0) {
  testServerAllowChunkedContentLength(0, false);
}
TEST_F(Http1ServerConnectionImplTest, TestSmugglingDisallowChunkedContentLength1) {
  // content-length less than POST body size
  testServerAllowChunkedContentLength(1, false);
}
TEST_F(Http1ServerConnectionImplTest, TestSmugglingDisallowChunkedContentLength100) {
  // content-length greater than POST body size
  testServerAllowChunkedContentLength(100, false);
}

TEST_F(Http1ServerConnectionImplTest, TestSmugglingAllowChunkedContentLength0) {
  testServerAllowChunkedContentLength(0, true);
}
TEST_F(Http1ServerConnectionImplTest, TestSmugglingAllowChunkedContentLength1) {
  // content-length less than POST body size
  testServerAllowChunkedContentLength(1, true);
}
TEST_F(Http1ServerConnectionImplTest, TestSmugglingAllowChunkedContentLength100) {
  // content-length greater than POST body size
  testServerAllowChunkedContentLength(100, true);
}

TEST_F(Http1ServerConnectionImplTest, LoadShedPointCanCloseConnectionOnDispatchOfNewStream) {
  Server::MockLoadShedPoint mock_abort_dispatch;
  EXPECT_CALL(overload_manager_, getLoadShedPoint(_)).WillOnce(Return(&mock_abort_dispatch));

  initialize();

  EXPECT_CALL(mock_abort_dispatch, shouldShedLoad()).WillOnce(Return(true));
  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
  EXPECT_CALL(decoder, sendLocalReply(_, _, _, _, _));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n\r\n");
  const auto status = codec_->dispatch(buffer);

  EXPECT_THAT(status, Not(IsOk()));
  EXPECT_TRUE(isEnvoyOverloadError(status));
}

TEST_F(Http1ServerConnectionImplTest, LoadShedPointForAlreadyResetStream) {
  InSequence sequence;

  Server::MockLoadShedPoint mock_abort_dispatch;
  EXPECT_CALL(overload_manager_, getLoadShedPoint(_)).WillOnce(Return(&mock_abort_dispatch));
  initialize();

  EXPECT_CALL(mock_abort_dispatch, shouldShedLoad()).WillOnce(Return(false));

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  Buffer::OwnedImpl request_line_buffer("GET / HTTP/1.1\r\n");
  auto status = codec_->dispatch(request_line_buffer);
  EXPECT_EQ(0, request_line_buffer.length());

  EXPECT_CALL(mock_abort_dispatch, shouldShedLoad()).WillRepeatedly(Return(true));
  Buffer::OwnedImpl headers_buffer("final-header: value\r\n\r\n");

  // The reset stream can be triggered in the middle of dispatching.
  connection_.dispatcher_.post(
      [&] { response_encoder->getStream().resetStream(StreamResetReason::LocalReset); });

  status = codec_->dispatch(headers_buffer);
  EXPECT_THAT(status, Not(IsOk()));
  EXPECT_TRUE(isEnvoyOverloadError(status));
}

TEST_F(Http1ServerConnectionImplTest, LoadShedPointCanCloseConnectionOnDispatchOfContinuingStream) {
  Server::MockLoadShedPoint mock_abort_dispatch;
  EXPECT_CALL(overload_manager_, getLoadShedPoint(_)).WillOnce(Return(&mock_abort_dispatch));

  initialize();

  EXPECT_CALL(mock_abort_dispatch, shouldShedLoad()).WillOnce(Return(false));
  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  Buffer::OwnedImpl request_line_buffer("GET / HTTP/1.1\r\n");
  auto status = codec_->dispatch(request_line_buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0, request_line_buffer.length());

  EXPECT_CALL(mock_abort_dispatch, shouldShedLoad()).WillOnce(Return(true));
  EXPECT_CALL(decoder, sendLocalReply(_, _, _, _, _));
  EXPECT_CALL(decoder, decodeHeaders_(_, true)).Times(0);
  Buffer::OwnedImpl headers_buffer("final-header: value\r\n\r\n");
  status = codec_->dispatch(headers_buffer);

  EXPECT_THAT(status, Not(IsOk()));
  EXPECT_TRUE(isEnvoyOverloadError(status));
}

class Http1ClientConnectionImplTest : public Http1CodecTestBase {
public:
  void initialize() {
    codec_ = std::make_unique<Http1::ClientConnectionImpl>(
        connection_, http1CodecStats(), callbacks_, codec_settings_, max_response_headers_kb_,
        max_response_headers_count_,
        /* passing_through_proxy=*/false);
  }

  void readDisableOnRequestEncoder(RequestEncoder* request_encoder, bool disable) {
    dynamic_cast<Http1::RequestEncoderImpl*>(request_encoder)->readDisable(disable);
  }

  NiceMock<Network::MockConnection> connection_;
  NiceMock<Http::MockConnectionCallbacks> callbacks_;
  Http::ClientConnectionPtr codec_;

  void testClientAllowChunkedContentLength(uint32_t content_length, bool allow_chunked_length);
  void testRequestWithValueExpectSuccess(absl::string_view value, absl::string_view expected_value);
  void testRequestWithValueExpectFailure(absl::string_view value,
                                         absl::string_view expected_error_message);
  std::string encodeWebsocketUpgrade(RequestEncoder& request_encoder,
                                     absl::string_view upgrade = "websocket",
                                     absl::string_view websocket_key = "");

protected:
  Stats::TestUtil::TestStore store_;
  uint32_t max_response_headers_count_{Http::DEFAULT_MAX_HEADERS_COUNT};
  uint32_t max_response_headers_kb_{Http::Http1::MAX_RESPONSE_HEADERS_KB};
};

void Http1ClientConnectionImplTest::testClientAllowChunkedContentLength(
    [[maybe_unused]] uint32_t content_length, [[maybe_unused]] bool allow_chunked_length) {
// Response validation is not implemented in UHV yet
#ifndef ENVOY_ENABLE_UHV
  codec_settings_.allow_chunked_length_ = allow_chunked_length;
  codec_ = std::make_unique<Http1::ClientConnectionImpl>(connection_, http1CodecStats(), callbacks_,
                                                         codec_settings_, max_response_headers_kb_,
                                                         max_response_headers_count_);

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);

  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  TestResponseHeaderMapImpl expected_headers{{":status", "200"}, {"transfer-encoding", "chunked"}};
  Buffer::OwnedImpl expected_data("Hello World");

  if (allow_chunked_length) {
    EXPECT_CALL(response_decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
    EXPECT_CALL(response_decoder, decodeData(BufferEqual(&expected_data), false));
    EXPECT_CALL(response_decoder, decodeData(_, true));
  } else {
    EXPECT_CALL(response_decoder, decodeHeaders_(_, _)).Times(0);
    EXPECT_CALL(response_decoder, decodeData(_, _)).Times(0);
  }

  Buffer::OwnedImpl buffer(
      fmt::format("HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\ncontent-length: {}\r\n\r\n"
                  "6\r\nHello \r\n"
                  "5\r\nWorld\r\n"
                  "0\r\n\r\n",
                  content_length));
  auto status = codec_->dispatch(buffer);

  if (allow_chunked_length) {
    EXPECT_OK(status);
  } else {
    EXPECT_TRUE(isCodecProtocolError(status));
    EXPECT_EQ(status.message(),
              "http/1.1 protocol error: both 'Content-Length' and 'Transfer-Encoding' are set.");
  };
#endif
}

TEST_F(Http1ClientConnectionImplTest, SimpleGet) {
  initialize();

  MockResponseDecoder response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));
  EXPECT_EQ("GET / HTTP/1.1\r\n\r\n", output);
}

TEST_F(Http1ClientConnectionImplTest, SimpleGetWithHeaderCasing) {
  codec_settings_.header_key_format_ = Http1Settings::HeaderKeyFormat::ProperCase;

  initialize();

  MockResponseDecoder response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {"my-custom-header", "hey"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));
  EXPECT_EQ("GET / HTTP/1.1\r\nMy-Custom-Header: hey\r\n\r\n", output);

  EXPECT_GT(request_encoder.getStream().bytesMeter()->headerBytesSent(), 0);
  EXPECT_GE(request_encoder.getStream().bytesMeter()->decompressedHeaderBytesSent(),
            request_encoder.getStream().bytesMeter()->headerBytesSent());
}

TEST_F(Http1ClientConnectionImplTest, FullyQualifiedGet) {
  codec_settings_.send_fully_qualified_url_ = true;
  initialize();

  MockResponseDecoder response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestRequestHeaderMapImpl headers{
      {":method", "GET"}, {":path", "/"}, {":scheme", "https"}, {":authority", "foo.com"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));
  EXPECT_EQ("GET https://foo.com/ HTTP/1.1\r\nhost: foo.com\r\n\r\n", output);
}

TEST_F(Http1ClientConnectionImplTest, FullyQualifiedGetMissingScheme) {
  codec_settings_.send_fully_qualified_url_ = true;
  initialize();

  MockResponseDecoder response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);

  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "foo.com"}};
  EXPECT_THAT(request_encoder.encodeHeaders(headers, true), Not(IsOk()));
}

TEST_F(Http1ClientConnectionImplTest, FullyQualifiedGetMissingHost) {
  codec_settings_.send_fully_qualified_url_ = true;
  initialize();

  MockResponseDecoder response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);

  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":scheme", "https"}};
  EXPECT_THAT(request_encoder.encodeHeaders(headers, true), Not(IsOk()));
}

TEST_F(Http1ClientConnectionImplTest, HostHeaderTranslate) {
  initialize();

  MockResponseDecoder response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));
  EXPECT_EQ("GET / HTTP/1.1\r\nhost: host\r\n\r\n", output);
}

TEST_F(Http1ClientConnectionImplTest, Reset) {
  initialize();

  MockResponseDecoder response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);

  Http::MockStreamCallbacks callbacks;
  request_encoder.getStream().addCallbacks(callbacks);
  EXPECT_CALL(callbacks, onResetStream(StreamResetReason::LocalReset, _));
  request_encoder.getStream().resetStream(StreamResetReason::LocalReset);
}

// A connection-level reset on an internal listener connection passes the connection's transport
// failure reason to stream reset callbacks.
TEST_F(Http1ClientConnectionImplTest, InternalListenerConnectionResetReportsFailureReason) {
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::EnvoyInternalInstance>("internal_listener"));
  ON_CALL(connection_, transportFailureReason()).WillByDefault(Return("connection failure"));

  for (const auto reason :
       {StreamResetReason::ConnectionTermination, StreamResetReason::LocalConnectionFailure,
        StreamResetReason::RemoteConnectionFailure}) {
    initialize();
    MockResponseDecoder response_decoder;
    Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
    Http::MockStreamCallbacks callbacks;
    request_encoder.getStream().addCallbacks(callbacks);
    EXPECT_CALL(callbacks, onResetStream(reason, "connection failure"));
    request_encoder.getStream().resetStream(reason);
  }
}

TEST_F(Http1ClientConnectionImplTest, InternalListenerStreamResetIgnoresFailureReason) {
  initialize();
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::EnvoyInternalInstance>("internal_listener"));
  ON_CALL(connection_, transportFailureReason()).WillByDefault(Return("connection failure"));

  MockResponseDecoder response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  Http::MockStreamCallbacks callbacks;
  request_encoder.getStream().addCallbacks(callbacks);
  EXPECT_CALL(callbacks, onResetStream(StreamResetReason::LocalReset, ""));
  request_encoder.getStream().resetStream(StreamResetReason::LocalReset);
}

TEST_F(Http1ClientConnectionImplTest, NonInternalConnectionResetIgnoresFailureReason) {
  initialize();
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 80));
  ON_CALL(connection_, transportFailureReason()).WillByDefault(Return("connection failure"));

  MockResponseDecoder response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  Http::MockStreamCallbacks callbacks;
  request_encoder.getStream().addCallbacks(callbacks);
  EXPECT_CALL(callbacks, onResetStream(StreamResetReason::ConnectionTermination, ""));
  request_encoder.getStream().resetStream(StreamResetReason::ConnectionTermination);
}

TEST_F(Http1ClientConnectionImplTest, InternalListenerConnectionResetRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.internal_listener_propagate_close_details", "false"}});
  initialize();
  connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::EnvoyInternalInstance>("internal_listener"));
  ON_CALL(connection_, transportFailureReason()).WillByDefault(Return("connection failure"));

  MockResponseDecoder response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  Http::MockStreamCallbacks callbacks;
  request_encoder.getStream().addCallbacks(callbacks);
  EXPECT_CALL(callbacks, onResetStream(StreamResetReason::ConnectionTermination, ""));
  request_encoder.getStream().resetStream(StreamResetReason::ConnectionTermination);
}

// Verify that we correctly enable reads on the connection when the final response is
// received.
TEST_F(Http1ClientConnectionImplTest, FlowControlReadDisabledReenable) {
  initialize();

  MockResponseDecoder response_decoder;
  auto* request_encoder = &codec_->newStream(response_decoder);
  // Manually read disable.
  EXPECT_CALL(connection_, readDisable(true)).Times(2);
  readDisableOnRequestEncoder(request_encoder, true);
  readDisableOnRequestEncoder(request_encoder, true);

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  // Request.
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder->encodeHeaders(headers, true));
  EXPECT_EQ("GET / HTTP/1.1\r\nhost: host\r\n\r\n", output);
  output.clear();

  // When the response is sent, the read disable should be unwound.
  EXPECT_CALL(connection_, readDisable(false)).Times(2);

  // Response.
  EXPECT_CALL(response_decoder, decodeHeaders_(_, true));
  Buffer::OwnedImpl response("HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_OK(status);
}

TEST_F(Http1ClientConnectionImplTest, PrematureResponse) {
  initialize();

  Buffer::OwnedImpl response("HTTP/1.1 408 Request Timeout\r\nConnection: Close\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_TRUE(isPrematureResponseError(status));
}

TEST_F(Http1ClientConnectionImplTest, EmptyBodyResponse503) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  EXPECT_CALL(response_decoder, decodeHeaders_(_, true));
  Buffer::OwnedImpl response("HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_OK(status);
}

TEST_F(Http1ClientConnectionImplTest, EmptyBodyResponse200) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  EXPECT_CALL(response_decoder, decodeHeaders_(_, true));
  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_OK(status);
}

TEST_F(Http1ClientConnectionImplTest, HeadRequest) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "HEAD"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  EXPECT_CALL(response_decoder, decodeHeaders_(_, true));
  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\nContent-Length: 20\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_OK(status);
}

TEST_F(Http1ClientConnectionImplTest, 204Response) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  EXPECT_CALL(response_decoder, decodeHeaders_(_, true));
  Buffer::OwnedImpl response("HTTP/1.1 204 OK\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_OK(status);
}

// 204 No Content with Content-Length is barred by RFC 7230, Section 3.3.2.
TEST_F(Http1ClientConnectionImplTest, 204ResponseContentLengthNotAllowed) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl response("HTTP/1.1 204 OK\r\nContent-Length: 20\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_THAT(status, Not(IsOk()));
}

// 204 No Content with Content-Length: 0 is technically barred by RFC 7230, Section 3.3.2, but we
// allow it.
TEST_F(Http1ClientConnectionImplTest, 204ResponseWithContentLength0) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  EXPECT_CALL(response_decoder, decodeHeaders_(_, true));
  Buffer::OwnedImpl response("HTTP/1.1 204 OK\r\nContent-Length: 0\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_OK(status);
}

// 204 No Content with Transfer-Encoding headers is barred by RFC 7230, Section 3.3.1.
TEST_F(Http1ClientConnectionImplTest, 204ResponseTransferEncodingNotAllowed) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl response("HTTP/1.1 204 OK\r\nTransfer-Encoding: chunked\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_THAT(status, Not(IsOk()));
}

// 100 response followed by 200 results in a [decode1xxHeaders, decodeHeaders] sequence.
TEST_F(Http1ClientConnectionImplTest, ContinueHeaders) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  EXPECT_CALL(response_decoder, decode1xxHeaders_(_));
  EXPECT_CALL(response_decoder, decodeData(_, _)).Times(0);
  Buffer::OwnedImpl initial_response("HTTP/1.1 100 Continue\r\n\r\n");
  auto status = codec_->dispatch(initial_response);
  EXPECT_OK(status);

  EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
  EXPECT_CALL(response_decoder, decodeData(_, _)).Times(0);
  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n\r\n");
  status = codec_->dispatch(response);
  EXPECT_OK(status);
}

// 102 response followed by 200 results in a [decode1xxHeaders, decodeHeaders] sequence.
TEST_F(Http1ClientConnectionImplTest, ProcessingHeaders) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  EXPECT_CALL(response_decoder, decode1xxHeaders_(_));
  EXPECT_CALL(response_decoder, decodeData(_, _)).Times(0);
  Buffer::OwnedImpl initial_response("HTTP/1.1 102 Processing\r\n\r\n");
  auto status = codec_->dispatch(initial_response);
  EXPECT_OK(status);

  EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
  EXPECT_CALL(response_decoder, decodeData(_, _)).Times(0);
  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n\r\n");
  status = codec_->dispatch(response);
  EXPECT_OK(status);
}

// 103 response followed by 200 results in a [decode1xxHeaders, decodeHeaders] sequence.
TEST_F(Http1ClientConnectionImplTest, EarlyHintHeaders) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  EXPECT_CALL(response_decoder, decode1xxHeaders_(_));
  EXPECT_CALL(response_decoder, decodeData(_, _)).Times(0);
  Buffer::OwnedImpl initial_response("HTTP/1.1 103 Early Hints\r\n\r\n");
  auto status = codec_->dispatch(initial_response);
  EXPECT_OK(status);

  EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
  EXPECT_CALL(response_decoder, decodeData(_, _)).Times(0);
  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n\r\n");
  status = codec_->dispatch(response);
  EXPECT_OK(status);
}

// 104 response followed by 200 results in a [decode1xxHeaders, decodeHeaders] sequence.
TEST_F(Http1ClientConnectionImplTest, UploadResumptionSupportedHeaders) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  // As per Resumable Uploads for HTTP draft, the upload-draft-interop-version header
  // must be passed through with 104 responses.
  EXPECT_CALL(response_decoder, decode1xxHeaders_(_)).WillOnce([&](ResponseHeaderMapPtr& headers) {
    EXPECT_EQ(headers->get(Http::LowerCaseString("upload-draft-interop-version")).size(), 1);
    EXPECT_EQ(headers->get(Http::LowerCaseString("upload-draft-interop-version"))[0]
                  ->value()
                  .getStringView(),
              "4");
  });
  EXPECT_CALL(response_decoder, decodeData(_, _)).Times(0);

  Buffer::OwnedImpl initial_response(
      "HTTP/1.1 104 Upload Resumption Supported\r\nUpload-Draft-Interop-Version: 4\r\n\r\n");
  auto status = codec_->dispatch(initial_response);
  EXPECT_OK(status);

  EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
  EXPECT_CALL(response_decoder, decodeData(_, _)).Times(0);

  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n\r\n");
  status = codec_->dispatch(response);
  EXPECT_OK(status);
}

// Multiple 100 responses are passed to the response encoder (who is responsible for coalescing).
TEST_F(Http1ClientConnectionImplTest, MultipleContinueHeaders) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  EXPECT_CALL(response_decoder, decode1xxHeaders_(_));
  EXPECT_CALL(response_decoder, decodeData(_, _)).Times(0);
  Buffer::OwnedImpl initial_response("HTTP/1.1 100 Continue\r\n\r\n");
  auto status = codec_->dispatch(initial_response);
  EXPECT_OK(status);

  EXPECT_CALL(response_decoder, decode1xxHeaders_(_));
  EXPECT_CALL(response_decoder, decodeData(_, _)).Times(0);
  Buffer::OwnedImpl another_100_response("HTTP/1.1 100 Continue\r\n\r\n");
  status = codec_->dispatch(another_100_response);
  EXPECT_OK(status);

  EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
  EXPECT_CALL(response_decoder, decodeData(_, _)).Times(0);
  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n\r\n");
  status = codec_->dispatch(response);
  EXPECT_OK(status);
}

TEST_F(Http1ClientConnectionImplTest, Unsupported1xxHeader) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
  Buffer::OwnedImpl response("HTTP/1.1 199 Unknown\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_OK(status);
}

// 101 Switching Protocol with Transfer-Encoding headers is barred by RFC 7230, Section 3.3.1.
TEST_F(Http1ClientConnectionImplTest, 101ResponseTransferEncodingNotAllowed) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl response(
      "HTTP/1.1 101 Switching Protocols\r\nTransfer-Encoding: chunked\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_THAT(status, Not(IsOk()));
}

TEST_F(Http1ClientConnectionImplTest, BadEncodeParams) {
#ifdef ENVOY_ENABLE_UHV
  // The check for required headers is done by UHV. When UHV is enabled this test
  // is superseded by CodecClientTest.ResponseHeaderValidationFails and
  // DownstreamProtocolIntegrationTest.DownstreamRequestWithFaultyFilter tests.
  return;
#endif
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;

  // Invalid outbound data errors are impossible to trigger in normal processing, since bad
  // downstream data would have been rejected by the codec, and erroneous filter processing would
  // cause a direct response by the filter manager. An invalid status is returned from new codecs
  // which protects against future extensions or header modifications after the filter chain. The
  // old codecs will still throw an exception (that presently will be uncaught in contexts like
  // sendLocalReply).
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  EXPECT_THAT(
      request_encoder.encodeHeaders(TestRequestHeaderMapImpl{{":path", "/"}}, true).message(),
      testing::HasSubstr("missing required"));
  EXPECT_THAT(
      request_encoder.encodeHeaders(TestRequestHeaderMapImpl{{":method", "GET"}}, true).message(),
      testing::HasSubstr("missing required"));
}

TEST_F(Http1ClientConnectionImplTest, ResponseWithTrailers) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n\r\ntransfer-encoding: chunked\r\n\r\nb\r\nHello "
                             "World\r\n0\r\nhello: world\r\nsecond: header\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_EQ(0UL, response.length());
  EXPECT_OK(status);
}

TEST_F(Http1ClientConnectionImplTest, GiantPath) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{
      {":method", "GET"}, {":path", "/" + std::string(16384, 'a')}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\nContent-Length: 20\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_OK(status);
}

TEST_F(Http1ClientConnectionImplTest, PrematureUpgradeResponse) {
  initialize();

  // make sure upgradeAllowed doesn't cause crashes if run with no pending response.
  Buffer::OwnedImpl response(
      "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: upgrade\r\nUpgrade: websocket\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_TRUE(isPrematureResponseError(status));
}

TEST_F(Http1ClientConnectionImplTest, UpgradeResponse) {
  initialize();

  InSequence s;

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"},
                                   {":path", "/"},
                                   {":authority", "host"},
                                   {"connection", "upgrade"},
                                   {"upgrade", "websocket"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  // Send upgrade headers
  EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
  Buffer::OwnedImpl response(
      "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: upgrade\r\nUpgrade: websocket\r\n\r\n");
  auto status = codec_->dispatch(response);

  // Send body payload
  Buffer::OwnedImpl expected_data1("12345");
  Buffer::OwnedImpl body("12345");
  EXPECT_CALL(response_decoder, decodeData(BufferEqual(&expected_data1), false));
  status = codec_->dispatch(body);

  // Send websocket payload
  Buffer::OwnedImpl expected_data2("abcd");
  Buffer::OwnedImpl websocket_payload("abcd");
  EXPECT_CALL(response_decoder, decodeData(BufferEqual(&expected_data2), false));
  status = codec_->dispatch(websocket_payload);
  EXPECT_OK(status);
}

// Same data as above, but make sure directDispatch immediately hands off any
// outstanding data.
TEST_F(Http1ClientConnectionImplTest, UpgradeResponseWithEarlyData) {
  initialize();

  InSequence s;

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"},
                                   {":path", "/"},
                                   {":authority", "host"},
                                   {"connection", "upgrade"},
                                   {"upgrade", "websocket"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  // Send upgrade headers
  EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
  Buffer::OwnedImpl expected_data("12345abcd");
  EXPECT_CALL(response_decoder, decodeData(BufferEqual(&expected_data), false));
  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: "
                             "upgrade\r\nUpgrade: websocket\r\n\r\n12345abcd");
  auto status = codec_->dispatch(response);
  EXPECT_OK(status);
}

TEST_F(Http1ClientConnectionImplTest, GeneratedWebsocketKeyIsValidatedAndAcceptStripped) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  const std::string key = encodeWebsocketUpgrade(codec_->newStream(response_decoder));
  EXPECT_EQ(key.size(), 24);

  EXPECT_CALL(response_decoder, decodeHeaders_(_, false))
      .WillOnce(Invoke([](ResponseHeaderMapPtr& headers, bool) {
        EXPECT_TRUE(headers->get(Http::Headers::get().SecWebSocketAccept).empty());
      }));
  Buffer::OwnedImpl response(absl::StrCat("HTTP/1.1 101 Switching Protocols\r\n"
                                          "Connection: Upgrade\r\nUpgrade: WebSocket\r\n"
                                          "Sec-WebSocket-Accept: ",
                                          WebSocket::computeAccept(key), "\r\n\r\n"));
  EXPECT_OK(codec_->dispatch(response));
}

TEST_F(Http1ClientConnectionImplTest, InvalidGeneratedWebsocketHandshake) {
  for (const absl::string_view response_headers : {
           "Connection: upgrade\r\nUpgrade: websocket\r\n"
           "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n",
           "Connection: upgrade\r\nUpgrade: websocket\r\n",
           "Connection: upgrade\r\nUpgrade: websocket\r\n{accept}{accept}",
           "Connection: upgrade\r\n{accept}",
           "Upgrade: websocket\r\n{accept}",
           "Connection: upgrade\r\nUpgrade: foo\r\n{accept}",
       }) {
    initialize();

    NiceMock<MockResponseDecoder> response_decoder;
    Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
    const std::string key = encodeWebsocketUpgrade(request_encoder);

    EXPECT_CALL(response_decoder, decodeHeaders_(_, _)).Times(0);
    Buffer::OwnedImpl response(absl::StrCat(
        "HTTP/1.1 101 Switching Protocols\r\n",
        absl::StrReplaceAll(response_headers,
                            {{"{accept}", absl::StrCat("Sec-WebSocket-Accept: ",
                                                       WebSocket::computeAccept(key), "\r\n")}}),
        "\r\n"));
    auto status = codec_->dispatch(response);
    EXPECT_TRUE(isCodecProtocolError(status)) << response_headers;
    EXPECT_EQ(request_encoder.getStream().responseDetails(), "http1.invalid_websocket_handshake");
  }
}

TEST_F(Http1ClientConnectionImplTest, RejectedGeneratedWebsocketUpgradeIsNotValidated) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  encodeWebsocketUpgrade(codec_->newStream(response_decoder));

  EXPECT_CALL(response_decoder, decodeHeaders_(_, true));
  Buffer::OwnedImpl response("HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n");
  EXPECT_OK(codec_->dispatch(response));
}

TEST_F(Http1ClientConnectionImplTest, ClientWebsocketKeyIsNotReplacedOrValidated) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  EXPECT_EQ(encodeWebsocketUpgrade(codec_->newStream(response_decoder), "websocket",
                                   "dGhlIHNhbXBsZSBub25jZQ=="),
            "dGhlIHNhbXBsZSBub25jZQ==");

  EXPECT_CALL(response_decoder, decodeHeaders_(_, false))
      .WillOnce(Invoke([](ResponseHeaderMapPtr& headers, bool) {
        EXPECT_EQ(headers->get(Http::Headers::get().SecWebSocketAccept).size(), 1);
      }));
  Buffer::OwnedImpl response("HTTP/1.1 101 Switching Protocols\r\nConnection: upgrade\r\n"
                             "Upgrade: websocket\r\nSec-WebSocket-Accept: not-the-accept\r\n\r\n");
  EXPECT_OK(codec_->dispatch(response));
}

TEST_F(Http1ClientConnectionImplTest, WebsocketKeyNotGeneratedForOtherUpgrades) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  EXPECT_EQ(encodeWebsocketUpgrade(codec_->newStream(response_decoder), "foo"), "");
}

TEST_F(Http1ClientConnectionImplTest, WebsocketKeyNotGeneratedWhenRuntimeDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.http1_synthesize_websocket_key", "false"}});
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  EXPECT_EQ(encodeWebsocketUpgrade(codec_->newStream(response_decoder)), "");

  EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
  Buffer::OwnedImpl response("HTTP/1.1 101 Switching Protocols\r\nConnection: upgrade\r\n"
                             "Upgrade: websocket\r\n\r\n");
  EXPECT_OK(codec_->dispatch(response));
}

// Encodes a websocket upgrade request and returns the sec-websocket-key written for it, if any.
std::string Http1ClientConnectionImplTest::encodeWebsocketUpgrade(RequestEncoder& request_encoder,
                                                                  absl::string_view upgrade,
                                                                  absl::string_view websocket_key) {
  std::string output;
  EXPECT_CALL(connection_, write(_, _)).WillOnce(AddBufferToString(&output));
  TestRequestHeaderMapImpl headers{{":method", "GET"},
                                   {":path", "/"},
                                   {":authority", "host"},
                                   {"connection", "upgrade"},
                                   {"upgrade", std::string(upgrade)}};
  if (!websocket_key.empty()) {
    headers.addCopy(Http::Headers::get().SecWebSocketKey, websocket_key);
  }
  EXPECT_OK(request_encoder.encodeHeaders(headers, false));

  constexpr absl::string_view key_prefix = "sec-websocket-key: ";
  const size_t key_start = output.find(key_prefix);
  if (key_start == std::string::npos) {
    return "";
  }
  const size_t value_start = key_start + key_prefix.size();
  return output.substr(value_start, output.find("\r\n", value_start) - value_start);
}

TEST_F(Http1ClientConnectionImplTest, ConnectResponse) {
  initialize();

  InSequence s;

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "CONNECT"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  // Send response headers
  EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n");
  auto status = codec_->dispatch(response);

  // Send body payload
  Buffer::OwnedImpl expected_data1("12345");
  Buffer::OwnedImpl body("12345");
  EXPECT_CALL(response_decoder, decodeData(BufferEqual(&expected_data1), false));
  status = codec_->dispatch(body);

  // Send connect payload
  Buffer::OwnedImpl expected_data2("abcd");
  Buffer::OwnedImpl connect_payload("abcd");
  EXPECT_CALL(response_decoder, decodeData(BufferEqual(&expected_data2), false));
  status = codec_->dispatch(connect_payload);
  EXPECT_OK(status);
}

// Same data as above, but make sure directDispatch immediately hands off any
// outstanding data.
TEST_F(Http1ClientConnectionImplTest, ConnectResponseWithEarlyData) {
  initialize();

  InSequence s;

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "CONNECT"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  // Send response headers and payload
  EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
  Buffer::OwnedImpl expected_data("12345abcd");
  EXPECT_CALL(response_decoder, decodeData(BufferEqual(&expected_data), false));
  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n\r\n12345abcd");
  auto status = codec_->dispatch(response);
  EXPECT_OK(status);
}

TEST_F(Http1ClientConnectionImplTest, ConnectRejected) {
  initialize();

  InSequence s;

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "CONNECT"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
  Buffer::OwnedImpl expected_data("12345abcd");
  EXPECT_CALL(response_decoder, decodeData(BufferEqual(&expected_data), false));
  Buffer::OwnedImpl response("HTTP/1.1 400 OK\r\n\r\n12345abcd");
  auto status = codec_->dispatch(response);
  EXPECT_OK(status);
}

TEST_F(Http1ClientConnectionImplTest, WatermarkTest) {
  EXPECT_CALL(connection_, bufferLimit()).WillOnce(Return(10));
  initialize();

  InSequence s;

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  Http::MockStreamCallbacks stream_callbacks;
  request_encoder.getStream().addCallbacks(stream_callbacks);

  // Fake a call from the underlying Network::Connection and verify the stream is notified.
  EXPECT_CALL(stream_callbacks, onAboveWriteBufferHighWatermark());
  static_cast<ClientConnection*>(codec_.get())
      ->onUnderlyingConnectionAboveWriteBufferHighWatermark();

  // Do a large write. This will result in the buffer temporarily going over the
  // high watermark and then draining.
  EXPECT_CALL(stream_callbacks, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(stream_callbacks, onBelowWriteBufferLowWatermark());
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  // Fake out the underlying Network::Connection buffer being drained.
  EXPECT_CALL(stream_callbacks, onBelowWriteBufferLowWatermark());
  static_cast<ClientConnection*>(codec_.get())
      ->onUnderlyingConnectionBelowWriteBufferLowWatermark();
}

// Regression test for https://github.com/envoyproxy/envoy/issues/3589. Upstream sends multiple
// responses to the same request. The request causes the write buffer to go above high
// watermark. When the 2nd response is received, we throw a premature response exception, and the
// caller attempts to close the connection. This causes the network connection to attempt to write
// pending data, even in the no flush scenario, which can cause us to go below low watermark
// which then raises callbacks for a stream that no longer exists.
TEST_F(Http1ClientConnectionImplTest, HighwatermarkMultipleResponses) {
  initialize();

  InSequence s;

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  Http::MockStreamCallbacks stream_callbacks;
  request_encoder.getStream().addCallbacks(stream_callbacks);

  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  // Fake a call from the underlying Network::Connection and verify the stream is notified.
  EXPECT_CALL(stream_callbacks, onAboveWriteBufferHighWatermark());
  static_cast<ClientConnection*>(codec_.get())
      ->onUnderlyingConnectionAboveWriteBufferHighWatermark();

  EXPECT_CALL(response_decoder, decodeHeaders_(_, true));
  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
  auto status = codec_->dispatch(response);

  Buffer::OwnedImpl response2("HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n");
  status = codec_->dispatch(response2);
  EXPECT_TRUE(isPrematureResponseError(status));

  // Fake a call for going below the low watermark. Make sure no stream callbacks get called.
  EXPECT_CALL(stream_callbacks, onBelowWriteBufferLowWatermark()).Times(0);
  static_cast<ClientConnection*>(codec_.get())
      ->onUnderlyingConnectionBelowWriteBufferLowWatermark();
}

// Regression test for https://github.com/envoyproxy/envoy/issues/10655. Make sure we correctly
// handle going below low watermark when closing the connection during a completion callback.
TEST_F(Http1ClientConnectionImplTest, LowWatermarkDuringClose) {
  initialize();

  InSequence s;

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  Http::MockStreamCallbacks stream_callbacks;
  request_encoder.getStream().addCallbacks(stream_callbacks);

  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  // Fake a call from the underlying Network::Connection and verify the stream is notified.
  EXPECT_CALL(stream_callbacks, onAboveWriteBufferHighWatermark());
  static_cast<ClientConnection*>(codec_.get())
      ->onUnderlyingConnectionAboveWriteBufferHighWatermark();

  EXPECT_CALL(response_decoder, decodeHeaders_(_, true)).WillOnce([&](ResponseHeaderMapPtr&, bool) {
    // Fake a call for going below the low watermark. Make sure no stream callbacks get called.
    EXPECT_CALL(stream_callbacks, onBelowWriteBufferLowWatermark()).Times(0);
    static_cast<ClientConnection*>(codec_.get())
        ->onUnderlyingConnectionBelowWriteBufferLowWatermark();
  });
  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_OK(status);
}

TEST_F(Http1ServerConnectionImplTest, LargeTrailersRejected) {
  // Default limit of 60 KiB
  std::string long_string = "big: " + std::string(60 * 1024, 'q') + "\r\n\r\n\r\n";
  testTrailersExceedLimit(/*trailer_string*/ long_string,
                          /*error_message*/ "http/1.1 protocol error: trailers size exceeds limit",
                          /*enable_trailers*/ true,
                          /*expect_error*/ true);
}

// Test that long trailer fields are consistently rejected.
TEST_F(Http1ServerConnectionImplTest, LargeTrailerFieldRejected) {
  // Construct partial headers with a long field name that exceeds the default limit of 60KiB.
  std::string long_string = "bigfield" + std::string(60 * 1024, 'q');
  testTrailersExceedLimit(/*trailer_string*/ long_string,
                          /*error_message*/ "http/1.1 protocol error: trailers size exceeds limit",
                          /*enable_trailers*/ true,
                          /*expect_error*/ true);
}

// Tests that the default limit for the number of request headers is 100.
TEST_F(Http1ServerConnectionImplTest, ManyTrailersRejected) {
  // Send a request with 101 headers.
  testTrailersExceedLimit(/*trailer_string*/ createHeaderOrTrailerFragment(101) + "\r\n\r\n",
                          /*error_message*/ "http/1.1 protocol error: trailers count exceeds limit",
                          /*enable_trailers*/ true,
                          /*expect_error*/ true);
}

// Test if trailers which should be rejected are rejected even if trailers are disabled.
TEST_F(Http1ServerConnectionImplTest, LargeTrailersRejectedEvenWhenDisabled) {
  // Send overly long trailers.
  std::string long_string = "big: " + std::string(60 * 1024, 'q') + "\r\n\r\n\r\n";
  testTrailersExceedLimit(/*trailer_string*/ long_string,
                          /*error_message*/ "http/1.1 protocol error: trailers size exceeds limit",
                          /*enable_trailers*/ false,
                          /* expect_error */ true);
}

TEST_F(Http1ServerConnectionImplTest, LargeTrailerFieldRejectedEvenWhenDisabled) {
  // Send one overly long trailer.
  std::string long_string = "bigfield" + std::string(60 * 1024, 'q') + ": value\r\n\r\n\r\n";
  testTrailersExceedLimit(/*trailer_string*/ long_string,
                          /*error_message*/ "http/1.1 protocol error: trailers size exceeds limit",
                          /*enable_trailers*/ false,
                          /* expect_error */ true);
}

// Tests that the default limit for the number of request headers is 100.
TEST_F(Http1ServerConnectionImplTest, ManyTrailersIgnored) {
  // Send a request with 101 headers.
  testTrailersExceedLimit(/*trailer_string*/ createHeaderOrTrailerFragment(101) + "\r\n\r\n",
                          /*error_message*/ "http/1.1 protocol error: trailers count exceeds limit",
                          /*enable_trailers*/ false, /* expect_error */ false);
}

TEST_F(Http1ServerConnectionImplTest, LargeRequestUrlRejected) {
  initialize();

  std::string exception_reason;
  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  // Default limit of 60 KiB
  std::string long_url = "/" + std::string(60 * 1024, 'q');
  Buffer::OwnedImpl buffer("GET " + long_url + " HTTP/1.1\r\n");

  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: headers size exceeds limit");
  EXPECT_EQ("http1.headers_too_large", response_encoder->getStream().responseDetails());
}

TEST_F(Http1ServerConnectionImplTest, LargeRequestHeadersRejected) {
  // Default limit of 60 KiB
  std::string long_string = "big: " + std::string(60 * 1024, 'q') + "\r\n";
  testRequestHeadersExceedLimit(long_string, "http/1.1 protocol error: headers size exceeds limit",
                                "http1.headers_too_large");
}

TEST_F(Http1ServerConnectionImplTest, LargeRequestHeadersRejectedBeyondMaxConfigurable) {
  max_request_headers_kb_ = 8192;
  std::string long_string = "big: " + std::string(8193 * 1024, 'q') + "\r\n";
  testRequestHeadersExceedLimit(long_string, "http/1.1 protocol error: headers size exceeds limit",
                                "http1.headers_too_large");
}

// Tests that the default limit for the number of request headers is 100.
TEST_F(Http1ServerConnectionImplTest, ManyRequestHeadersRejected) {
  // Send a request with 101 headers.
  testRequestHeadersExceedLimit(createHeaderOrTrailerFragment(101),
                                "http/1.1 protocol error: headers count exceeds limit",
                                "http1.too_many_headers");
}

TEST_F(Http1ServerConnectionImplTest, LargeRequestHeadersSplitRejected) {
  // Default limit of 60 KiB
  initialize();

  std::string exception_reason;
  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });
  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n");
  auto status = codec_->dispatch(buffer);

  std::string long_string = std::string(1024, 'q');
  for (int i = 0; i < 59; i++) {
    buffer = Buffer::OwnedImpl(fmt::format("big: {}\r\n", long_string));
    status = codec_->dispatch(buffer);
  }
  // the 60th 1kb header should induce overflow
  buffer = Buffer::OwnedImpl(fmt::format("big: {}\r\n", long_string));
  EXPECT_CALL(decoder, sendLocalReply(_, _, _, _, _));
  status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: headers size exceeds limit");
  EXPECT_EQ("http1.headers_too_large", response_encoder->getStream().responseDetails());
}

TEST_F(Http1ServerConnectionImplTest, LargeRequestHeadersSplitRejectedMaxConfigurable) {
  max_request_headers_kb_ = 8192;
  max_request_headers_count_ = 150;
  initialize();

  std::string exception_reason;
  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });
  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n");
  auto status = codec_->dispatch(buffer);

  std::string long_string = std::string(64 * 1024, 'q');
  for (int i = 0; i < 127; i++) {
    buffer = Buffer::OwnedImpl(fmt::format("big: {}\r\n", long_string));
    status = codec_->dispatch(buffer);
  }
  // the 128th 64kb header should induce overflow
  buffer = Buffer::OwnedImpl(fmt::format("big: {}\r\n", long_string));
  EXPECT_CALL(decoder, sendLocalReply(_, _, _, _, _));
  status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: headers size exceeds limit");
  EXPECT_EQ("http1.headers_too_large", response_encoder->getStream().responseDetails());
}

// Tests that the 101th request header causes overflow with the default max number of request
// headers.
TEST_F(Http1ServerConnectionImplTest, ManyRequestHeadersSplitRejected) {
  // Default limit of 100.
  initialize();

  std::string exception_reason;
  NiceMock<MockRequestDecoder> decoder;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n");
  auto status = codec_->dispatch(buffer);

  // Dispatch 100 headers.
  buffer = Buffer::OwnedImpl(createHeaderOrTrailerFragment(100));
  status = codec_->dispatch(buffer);

  // The final 101th header should induce overflow.
  buffer = Buffer::OwnedImpl("header101:\r\n\r\n");
  EXPECT_CALL(decoder, sendLocalReply(_, _, _, _, _));
  status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: headers count exceeds limit");
}

TEST_F(Http1ServerConnectionImplTest, LargeRequestHeadersAccepted) {
  max_request_headers_kb_ = 4096;
  std::string long_string = "big: " + std::string(1024 * 1024, 'q') + "\r\n";
  testRequestHeadersAccepted(long_string);
}

TEST_F(Http1ServerConnectionImplTest, LargeRequestHeadersAcceptedMaxConfigurable) {
  max_request_headers_kb_ = 8192;
  std::string long_string = "big: " + std::string(8191 * 1024, 'q') + "\r\n";
  testRequestHeadersAccepted(long_string);
}

// Tests that the number of request headers is configurable.
TEST_F(Http1ServerConnectionImplTest, ManyRequestHeadersAccepted) {
  max_request_headers_count_ = 150;
  // Create a request with 150 headers.
  testRequestHeadersAccepted(createHeaderOrTrailerFragment(150));
}

TEST_F(Http1ServerConnectionImplTest, ManyLargeRequestHeadersAccepted) {
  max_request_headers_kb_ = 8192;
  // Create a request with 64 headers, each header of size ~64 KiB. Total size ~4MB.
  testRequestHeadersAccepted(createLargeHeaderFragment(64));
}

TEST_F(Http1ServerConnectionImplTest, RuntimeLazyReadDisableTest) {
  // No readDisable for normal non-piped HTTP request.
  {
    initialize();

    NiceMock<MockRequestDecoder> decoder;
    Http::ResponseEncoder* response_encoder = nullptr;
    EXPECT_CALL(callbacks_, newStream(_, _))
        .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
          response_encoder = &encoder;
          return decoder;
        });

    EXPECT_CALL(decoder, decodeHeaders_(_, true));
    EXPECT_CALL(decoder, decodeData(_, _)).Times(0);

    EXPECT_CALL(connection_, readDisable(true)).Times(0);

    Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\nhost: a.com\r\n\r\n");
    auto status = codec_->dispatch(buffer);
    EXPECT_OK(status);

    std::string output;
    ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));
    TestResponseHeaderMapImpl headers{{":status", "200"}};
    response_encoder->encodeHeaders(headers, true);
    EXPECT_EQ("HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n", output);

    EXPECT_CALL(connection_, readDisable(false)).Times(0);
    // Delete active request.
    connection_.dispatcher_.clearDeferredDeleteList();
  }
}

// Tests the scenario where the client sends pipelined requests and the requests reach Envoy at the
// same time.
TEST_F(Http1ServerConnectionImplTest, PipedRequestWithSingleEvent) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  EXPECT_CALL(decoder, decodeHeaders_(_, true));
  EXPECT_CALL(decoder, decodeData(_, _)).Times(0);

  EXPECT_CALL(connection_, readDisable(true));

  Buffer::OwnedImpl buffer(
      "GET / HTTP/1.1\r\nhost: a.com\r\n\r\nGET / HTTP/1.1\r\nhost: b.com\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));
  TestResponseHeaderMapImpl headers{{":status", "200"}};
  response_encoder->encodeHeaders(headers, true);
  EXPECT_EQ("HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n", output);

  EXPECT_CALL(connection_, readDisable(false));
  // Delete active request to re-enable connection reading.
  connection_.dispatcher_.clearDeferredDeleteList();
}

// Tests the scenario where the client sends pipelined requests. The second request reaches Envoy
// before the end of the first request.
TEST_F(Http1ServerConnectionImplTest, PipedRequestWithMutipleEvent) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  EXPECT_CALL(decoder, decodeHeaders_(_, true));
  EXPECT_CALL(decoder, decodeData(_, _)).Times(0);

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\nhost: a.com\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);

  Buffer::OwnedImpl second_buffer("GET / HTTP/1.1\r\nhost: a.com\r\n\r\n");

  // Second request before first request complete will disable downstream connection reading.
  EXPECT_CALL(connection_, readDisable(true));
  auto second_status = codec_->dispatch(second_buffer);
  EXPECT_OK(second_status);
  // The second request will no be consumed.
  EXPECT_TRUE(second_buffer.length() != 0);

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));
  TestResponseHeaderMapImpl headers{{":status", "200"}};
  response_encoder->encodeHeaders(headers, true);
  EXPECT_EQ("HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n", output);

  EXPECT_CALL(connection_, readDisable(false));
  // Delete active request to re-enable connection reading.
  connection_.dispatcher_.clearDeferredDeleteList();
}

TEST_F(Http1ServerConnectionImplTest, Utf8Path) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);
  Buffer::OwnedImpl buffer("GET /δ¶/δt/pope?q=1#narf HXXP/1.1\r\n\r\n");
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  EXPECT_CALL(decoder, sendLocalReply(_, _, _, _, _));
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
}

// Tests that incomplete response headers of 80 kB header value fails.
TEST_F(Http1ClientConnectionImplTest, ResponseHeadersWithLargeValueRejected) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl buffer("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  std::string long_header = "big: " + std::string(80 * 1024, 'q');
  buffer = Buffer::OwnedImpl(long_header);
  status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: headers size exceeds limit");
}

// Tests that incomplete response headers with a 80 kB header field fails.
TEST_F(Http1ClientConnectionImplTest, ResponseHeadersWithLargeFieldRejected) {
  initialize();

  NiceMock<MockRequestDecoder> decoder;
  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl buffer("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  std::string long_header = "big: " + std::string(80 * 1024, 'q');
  buffer = Buffer::OwnedImpl(long_header);
  status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: headers size exceeds limit");
}

// Tests that the size of response headers for HTTP/1 must be under 80 kB.
TEST_F(Http1ClientConnectionImplTest, LargeResponseHeadersAccepted) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl buffer("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  std::string long_header = "big: " + std::string(79 * 1024, 'q') + "\r\n";
  buffer = Buffer::OwnedImpl(long_header);
  status = codec_->dispatch(buffer);
  EXPECT_OK(status);
}

// Tests that the size of response headers for HTTP/1 can be configured higher than the default of
// 80kB.
TEST_F(Http1ClientConnectionImplTest, LargeResponseHeadersAcceptedConfigurable) {
  constexpr uint32_t size_limit_kb = 85;
  max_response_headers_kb_ = size_limit_kb;
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl buffer("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  std::string long_header = "big: " + std::string((size_limit_kb - 1) * 1024, 'q') + "\r\n";
  buffer = Buffer::OwnedImpl(long_header);
  status = codec_->dispatch(buffer);
  EXPECT_OK(status);
}

// Regression test for CVE-2019-18801. Large method headers should not trigger
// ASSERTs or ASAN, which they previously did.
TEST_F(Http1ClientConnectionImplTest, LargeMethodRequestEncode) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  const std::string long_method = std::string(79 * 1024, 'a');
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{
      {":method", long_method}, {":path", "/"}, {":authority", "host"}};
  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));
  EXPECT_EQ(long_method + " / HTTP/1.1\r\nhost: host\r\ncontent-length: 0\r\n\r\n", output);
}

// As with LargeMethodEncode, but for the path header. This was not an issue
// in CVE-2019-18801, but the related code does explicit size calculations on
// both path and method (these are the two distinguished headers). So,
// belt-and-braces.
TEST_F(Http1ClientConnectionImplTest, LargePathRequestEncode) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  const std::string long_path = std::string(79 * 1024, '/');
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{
      {":method", "GET"}, {":path", long_path}, {":authority", "host"}};
  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));
  EXPECT_EQ("GET " + long_path + " HTTP/1.1\r\nhost: host\r\n\r\n", output);
}

// As with LargeMethodEncode, but for an arbitrary header. This was not an issue
// in CVE-2019-18801.
TEST_F(Http1ClientConnectionImplTest, LargeHeaderRequestEncode) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  const std::string long_header_value = std::string(79 * 1024, 'a');
  TestRequestHeaderMapImpl headers{
      {":method", "GET"}, {"foo", long_header_value}, {":path", "/"}, {":authority", "host"}};
  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));
  EXPECT_EQ("GET / HTTP/1.1\r\nhost: host\r\nfoo: " + long_header_value + "\r\n\r\n", output);
}

// Exception called when the number of response headers exceeds the default value of 100.
TEST_F(Http1ClientConnectionImplTest, ManyResponseHeadersRejected) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl buffer("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n");
  auto status = codec_->dispatch(buffer);
  buffer = Buffer::OwnedImpl(createHeaderOrTrailerFragment(101) + "\r\n");

  status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: headers count exceeds limit");
}

// Tests that the number of response headers is configurable.
TEST_F(Http1ClientConnectionImplTest, ManyResponseHeadersAccepted) {
  max_response_headers_count_ = 152;

  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl buffer("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n");
  auto status = codec_->dispatch(buffer);
  // Response already contains one header.
  buffer = Buffer::OwnedImpl(createHeaderOrTrailerFragment(150) + "\r\n");
  status = codec_->dispatch(buffer);
  EXPECT_OK(status);
}

TEST_F(Http1ClientConnectionImplTest, TestResponseSplit0) {
  testClientAllowChunkedContentLength(0, false);
}

TEST_F(Http1ClientConnectionImplTest, TestResponseSplit1) {
  testClientAllowChunkedContentLength(1, false);
}

TEST_F(Http1ClientConnectionImplTest, TestResponseSplit100) {
  testClientAllowChunkedContentLength(100, false);
}

TEST_F(Http1ClientConnectionImplTest, TestResponseSplitAllowChunkedLength0) {
  testClientAllowChunkedContentLength(0, true);
}

TEST_F(Http1ClientConnectionImplTest, TestResponseSplitAllowChunkedLength1) {
  testClientAllowChunkedContentLength(1, true);
}

TEST_F(Http1ClientConnectionImplTest, TestResponseSplitAllowChunkedLength100) {
  testClientAllowChunkedContentLength(100, true);
}

TEST_F(Http1ClientConnectionImplTest, VerifyResponseHeaderTrailerMapMaxLimits) {
  codec_settings_.allow_chunked_length_ = true;
  codec_settings_.enable_trailers_ = true;
  codec_ = std::make_unique<Http1::ClientConnectionImpl>(connection_, http1CodecStats(), callbacks_,
                                                         codec_settings_, max_response_headers_kb_,
                                                         max_response_headers_count_);

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  TestResponseHeaderMapImpl expected_headers{{{":status", "200"}, {"transfer-encoding", "chunked"}},
                                             Http1::MAX_RESPONSE_HEADERS_KB,
                                             max_response_headers_count_};
  Buffer::OwnedImpl expected_data("Hello World");

  EXPECT_CALL(response_decoder,
              decodeHeaders_(HeaderMapEqualWithMaxSize(&expected_headers), false));
  EXPECT_CALL(response_decoder, decodeData(BufferEqual(&expected_data), false));
  TestResponseTrailerMapImpl expected_trailers{{{"hello", "world"}, {"second", "header"}},
                                               Http1::MAX_RESPONSE_HEADERS_KB,
                                               max_response_headers_count_};
  EXPECT_CALL(response_decoder, decodeTrailers_(HeaderMapEqualWithMaxSize(&expected_trailers)));

  Buffer::OwnedImpl buffer("HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n"
                           "6\r\nHello \r\n"
                           "5\r\nWorld\r\n"
                           "0\r\nhello: world\r\nsecond: header\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
}

TEST_F(Http1ClientConnectionImplTest,
       ShouldDumpParsedAndPartialHeadersWithoutAllocatingMemoryIfProcessingHeaders) {
  initialize();

  // Send request and dispatch response without headers completed.
  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\nserver: foo\r\nContent-Length: 8\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_EQ(0UL, response.length());
  EXPECT_OK(status);

  Memory::TestUtil::MemoryTest memory_test;
  std::array<char, 1024> buffer;
  OutputBufferStream ostream{buffer.data(), buffer.size()};
  dynamic_cast<Http1::ClientConnectionImpl*>(codec_.get())->dumpState(ostream, 0);
  EXPECT_MEMORY_EQ(memory_test.consumedBytes(), 0);
}

TEST_F(Http1ClientConnectionImplTest, ShouldDumpDispatchBufferWithoutAllocatingMemory) {
  initialize();

  // Send request
  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  // Send response; dumpState while parsing response.
  std::array<char, 1024> buffer;
  OutputBufferStream ostream{buffer.data(), buffer.size()};
  EXPECT_CALL(response_decoder, decodeData(_, _))
      .WillOnce([&](Buffer::Instance&, bool) {
        // dumpState here before buffers are drained. No memory should be allocated.
        Memory::TestUtil::MemoryTest memory_test;
        dynamic_cast<Http1::ClientConnectionImpl*>(codec_.get())->dumpState(ostream, 0);
        EXPECT_MEMORY_EQ(memory_test.consumedBytes(), 0);
      })
      .WillOnce([]() {});

  // Dump the body
  // Set content length to enable us to dumpState before
  // buffers are drained. Only the first slice should be dumped.
  Buffer::OwnedImpl response;
  response.appendSliceForTest("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nHello");
  response.appendSliceForTest("GarbageDataShouldNotBeDumped");
  auto status = codec_->dispatch(response);
  // Client codec complains about extraneous data.
  EXPECT_EQ(response.length(), 28UL);
  EXPECT_THAT(status, Not(IsOk()));

  // Check for body data.
  EXPECT_THAT(ostream.contents(), HasSubstr("buffered_body_.length(): 5, header_parsing_state_: "
                                            "Done"));
}

TEST_F(Http1ClientConnectionImplTest, ShouldDumpCorrespondingRequestWithoutAllocatingMemory) {
  initialize();

  // Send request
  Router::MockUpstreamToDownstream upstream_to_downstream;
  Http::RequestEncoder& request_encoder = codec_->newStream(upstream_to_downstream);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  // Send response; dumpState while parsing response.
  std::array<char, 2048> buffer;
  OutputBufferStream ostream{buffer.data(), buffer.size()};

  // Expect dumpState call
  EXPECT_CALL(upstream_to_downstream, dumpState(_, _));

  EXPECT_CALL(upstream_to_downstream, decodeHeaders(_, _)).WillOnce([&]() {
    // dumpState here before buffers are drained. No memory should be allocated.
    Memory::TestUtil::MemoryTest memory_test;
    dynamic_cast<Http1::ClientConnectionImpl*>(codec_.get())->dumpState(ostream, 1);
    EXPECT_MEMORY_EQ(memory_test.consumedBytes(), 0);
  });

  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_EQ(response.length(), 0UL);
  EXPECT_OK(status);

  // Check contents for corresponding downstream request
  EXPECT_THAT(ostream.contents(), testing::HasSubstr("Dumping corresponding downstream request:"));
}

#ifdef NDEBUG
// These tests send invalid request and response header names which violate ASSERT while creating
// such request/response headers. So they can only be run in NDEBUG mode.
TEST_F(Http1ClientConnectionImplTest, BadEncodeInvalidParams) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;

  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  EXPECT_THAT(
      request_encoder
          .encodeHeaders(
              TestRequestHeaderMapImpl{{":path", "/"}, {":method", "GET"}, {"x-foo\r\n", "/"}},
              true)
          .message(),
      testing::HasSubstr("invalid header name: x-foo\\r\\n"));
  EXPECT_THAT(request_encoder
                  .encodeHeaders(TestRequestHeaderMapImpl{{":path", "/"},
                                                          {":method", "GET"},
                                                          {"x-foo", "hello\r\nGET"}},
                                 true)
                  .message(),
              testing::HasSubstr("invalid header value for: x-foo"));
}
#endif

// Test the URL validation logic of the Parser. This is executed as soon as the
// first line of the request is parsed. Note that the additional URL parsing
// code in ServerConnectionImpl::handlePath() is intentionally not exercised in
// this test. Http1Settings members like `allow_absolute_url` do not matter as
// they are not passed on to the Parser.

// SPELLCHECKER(off)
const char* kValidFirstLines[] = {
    "GET http://www.somewhere.com HTTP/1.1\r\n",
    "GET scheme://$,www]][-_..!~\'(&=+.com/path HTTP/1.1\r\n",
    "GET foo:///www.this.is.not.host.but.path.com HTTP/1.1\r\n",
    "GET http://www/* HTTP/1.1\r\n",
    "GET http://www?query HTTP/1.1\r\n",
    "GET http://www*?query HTTP/1.1\r\n",
    "GET http://?query?more##fragment??more#? HTTP/1.1\r\n",
    "GET http://@ HTTP/1.1\r\n",
    "GET http://@www@]@[]@?#?# HTTP/1.1\r\n",
    "GET http://* HTTP/1.1\r\n",
    "GET /path HTTP/1.1\r\n",
    "GET /path?query HTTP/1.1\r\n",
    "GET * HTTP/1.1\r\n",
    "GET ** HTTP/1.1\r\n",
    "GET *path@@/foo?# HTTP/1.1\r\n",
    "GET /@@path& HTTP/1.1\r\n",
    "GET http://host://this.is.path.com HTTP/1.1\r\n",
    "CONNECT www.somewhere.com HTTP/1.1\r\n",
    "CONNECT http://there.is.no.scheme.com HTTP/1.1\r\n",
};

const char* kInvalidFirstLines[] = {
    "GET www.somewhere.com HTTP/1.1\r\n",
    "GET http!://www.somewhere.com HTTP/1.1\r\n",
    "GET 0ttp:/\r\n",
    "GET http:/www.somewhere.com HTTP/1.1\r\n",
    "GET http:://www.somewhere.com HTTP/1.1\r\n",
    "GET http/somewhere HTTP/1.1\r\n",
    "GET http://www@@ HTTP/1.1\r\n",
    "GET http://www@w@w@@ HTTP/1.1\r\n",
    "GET http://www@]@[]@# HTTP/1.1\r\n",
    "GET http://www.hash#mark.com HTTP/1.1\r\n",
    "GET # HTTP/1.1\r\n",
    "GET ? HTTP/1.1\r\n",
    "GET ?query HTTP/1.1\r\n",
    "GET ?#query#@@ HTTP/1.1\r\n",
    "GET @ HTTP/1.1\r\n",
};
// SPELLCHECKER(on)

TEST_F(Http1ServerConnectionImplTest, ParseUrl) {
  for (const char* valid_first_line : kValidFirstLines) {
    initialize();

    StrictMock<MockRequestDecoder> decoder;
    setupRequestDecoderMock(decoder);
    EXPECT_CALL(decoder, decodeHeaders_(_, _)).Times(testing::AnyNumber());
    Http::ResponseEncoder* response_encoder = nullptr;
    EXPECT_CALL(callbacks_, newStream(_, _))
        .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
          response_encoder = &encoder;
          return decoder;
        });

    Buffer::OwnedImpl buffer(valid_first_line);
    auto status = codec_->dispatch(buffer);

    EXPECT_EQ(Protocol::Http11, codec_->protocol());
    EXPECT_OK(status) << valid_first_line;
    EXPECT_EQ("", status.message());
    EXPECT_EQ("", response_encoder->getStream().responseDetails());
  }

  for (const char* invalid_first_line : kInvalidFirstLines) {
    initialize();

    StrictMock<MockRequestDecoder> decoder;
    setupRequestDecoderMock(decoder);
    InSequence sequence;
    Http::ResponseEncoder* response_encoder = nullptr;
    EXPECT_CALL(callbacks_, newStream(_, _))
        .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
          response_encoder = &encoder;
          return decoder;
        });
    EXPECT_CALL(decoder, sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, _));

    Buffer::OwnedImpl buffer(invalid_first_line);
    auto status = codec_->dispatch(buffer);

    EXPECT_EQ(Protocol::Http11, codec_->protocol());
    EXPECT_TRUE(isCodecProtocolError(status)) << invalid_first_line;
    EXPECT_EQ("http/1.1 protocol error: HPE_INVALID_URL", status.message());
    EXPECT_EQ("http1.codec_error", response_encoder->getStream().responseDetails());
  }
}

// The client's HTTP parser does not have access to the request.
// Test that it determines the HTTP version based on the response correctly.
TEST_F(Http1ClientConnectionImplTest, ResponseHttpVersion) {
  for (Protocol http_version : {Protocol::Http10, Protocol::Http11}) {
    initialize();
    NiceMock<MockResponseDecoder> response_decoder;
    Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
    TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
    EXPECT_OK(request_encoder.encodeHeaders(headers, true));

    EXPECT_CALL(response_decoder, decodeHeaders_(_, true));
    Buffer::OwnedImpl response(http_version == Protocol::Http10
                                   ? "HTTP/1.0 200 OK\r\nContent-Length: 0\r\n\r\n"
                                   : "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
    auto status = codec_->dispatch(response);
    EXPECT_OK(status);
    EXPECT_EQ(http_version, codec_->protocol());
  }
}

TEST_F(Http1ClientConnectionImplTest, HttpVersion) {
  // SPELLCHECKER(off)
  HTTPStringTestCase kResponseHTTPStringTestCases[] = {{"HTTP/1.0", {}},
                                                       {"HTTP/1.1", {}},
                                                       {"HTTP/9.1", {}},
                                                       {"aHTTP/1.1", "HPE_INVALID_CONSTANT"},
#ifdef ENVOY_ENABLE_UHV
                                                       {"HHTTP/1.1", "HPE_INVALID_VERSION"},
                                                       {"HTTPS/1.1", "HPE_INVALID_VERSION"},
#else
                                                       {"HHTTP/1.1", "HPE_INVALID_VERSION"},
                                                       {"HTTPS/1.1", "HPE_INVALID_VERSION"},
#endif
                                                       {"FTP/1.1", "HPE_INVALID_CONSTANT"},
                                                       {"HTTP/1.01", "HPE_INVALID_VERSION"},
                                                       {"HTTP/A.0", "HPE_INVALID_VERSION"}};
  // SPELLCHECKER(on)

  for (const auto& test_case : kResponseHTTPStringTestCases) {
    const std::optional<absl::string_view>& expected_error = test_case.expected_error_;

    initialize();

    StrictMock<MockResponseDecoder> response_decoder;
    Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
    TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
    EXPECT_OK(request_encoder.encodeHeaders(headers, true));

    if (!expected_error.has_value()) {
      EXPECT_CALL(response_decoder, decodeHeaders_(_, true));
    }
    Buffer::OwnedImpl response(
        absl::StrCat(test_case.http_version_, " 200 OK\r\nContent-Length: 0\r\n\r\n"));
    auto status = codec_->dispatch(response);
    if (expected_error.has_value()) {
      EXPECT_TRUE(isCodecProtocolError(status)) << test_case.http_version_;
      EXPECT_EQ(status.message(), absl::StrCat("http/1.1 protocol error: ", expected_error.value()))
          << test_case.http_version_;
    } else {
      EXPECT_OK(status) << test_case.http_version_;
    }
  }
}

// 304 responses must not have a body.
TEST_F(Http1ClientConnectionImplTest, 304WithBody) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  EXPECT_CALL(response_decoder, decodeHeaders_(_, true));
  Buffer::OwnedImpl response("HTTP/1.1 304 Not Modified\r\n"
                             "Content-Length: 2\r\n"
                             "\r\n"
                             "blah");
  auto status = codec_->dispatch(response);
  EXPECT_THAT(status,
              HasStatusMessage("http/1.1 protocol error: extraneous data after response complete"));
}

// Receiving the first request byte results in a callbacks_->newStream() call.
TEST_F(Http1ServerConnectionImplTest, ValidMethodFirstCharacter) {
  initialize();

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  Buffer::OwnedImpl buffer1("G");
  auto status = codec_->dispatch(buffer1);
  EXPECT_OK(status);
  EXPECT_EQ(0u, buffer1.length());

  testing::Mock::VerifyAndClearExpectations(&callbacks_);

  EXPECT_CALL(decoder, decodeHeaders_(_, _));
  Buffer::OwnedImpl buffer2("ET / HTTP/1.1\r\n\r\n");
  status = codec_->dispatch(buffer2);
  EXPECT_OK(status);
  EXPECT_EQ(0u, buffer2.length());
}

// Receiving a first byte that cannot start a valid response is an error.
TEST_F(Http1ClientConnectionImplTest, InvalidResponseFirstCharacter) {
  initialize();

  StrictMock<MockResponseDecoder> response_decoder;
  // A valid response must start with "HTTP".
  Buffer::OwnedImpl buffer("I");
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: HPE_INVALID_CONSTANT");
  EXPECT_EQ(1u, buffer.length());
}

// A first read of zero bytes when parsing a request is ignored.
TEST_F(Http1ServerConnectionImplTest, FirstReadEOF) {
  initialize();
  // A read of zero bytes does not trigger creation of a new stream.
  EXPECT_CALL(callbacks_, newStream(_, _)).Times(0);

  Buffer::OwnedImpl empty;
  auto status = codec_->dispatch(empty);
  ASSERT_OK(status);

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  InSequence s;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n\r\n");
  EXPECT_CALL(decoder, decodeHeaders_(_, true));
  status = codec_->dispatch(buffer);
  EXPECT_EQ(0, buffer.length());
  EXPECT_OK(status);
}

// A first read of zero bytes when parsing a response is ignored.
TEST_F(Http1ClientConnectionImplTest, FirstReadEOF) {
  initialize();
  InSequence s;

  StrictMock<MockResponseDecoder> decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl empty;
  auto status = codec_->dispatch(empty);
  ASSERT_OK(status);

  Buffer::OwnedImpl buffer("HTTP/1.1 200 OK\r\n\r\nfoo");
  EXPECT_CALL(decoder, decodeHeaders_(_, false));
  EXPECT_CALL(decoder, decodeData(BufferString("foo"), false));
  status = codec_->dispatch(buffer);
  EXPECT_EQ(0, buffer.length());
  EXPECT_OK(status);
}

// A read of zero bytes during the first line of a request is an error.
TEST_F(Http1ServerConnectionImplTest, EOFDuringHeaders) {
  initialize();
  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  InSequence s;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });
  Buffer::OwnedImpl buffer("GET");
  auto status = codec_->dispatch(buffer);
  EXPECT_EQ(0, buffer.length());
  ASSERT_OK(status);

  EXPECT_CALL(decoder,
              sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, "http1.codec_error"));
  Buffer::OwnedImpl empty;
  status = codec_->dispatch(empty);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: HPE_INVALID_EOF_STATE");
  EXPECT_EQ("http1.codec_error", response_encoder->getStream().responseDetails());
}

// A read of zero bytes during the first line of a response is an error.
TEST_F(Http1ClientConnectionImplTest, EOFDuringHeaders) {
  initialize();
  InSequence s;

  StrictMock<MockResponseDecoder> decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl buffer("HTT");
  auto status = codec_->dispatch(buffer);
  EXPECT_EQ(0, buffer.length());
  ASSERT_OK(status);

  Buffer::OwnedImpl empty;
  status = codec_->dispatch(empty);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: HPE_INVALID_EOF_STATE");
}

// A read of zero bytes during chunked request body is an error.
TEST_F(Http1ServerConnectionImplTest, EOFDuringChunkedBody) {
  initialize();
  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  InSequence s;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  EXPECT_CALL(decoder, decodeHeaders_(_, false));
  EXPECT_CALL(decoder, decodeData(BufferString("foo"), false));
  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\n"
                           "transfer-encoding: chunked\r\n\r\n"
                           "9\r\n"
                           "foo");
  auto status = codec_->dispatch(buffer);
  EXPECT_EQ(0, buffer.length());
  ASSERT_OK(status);

  EXPECT_CALL(decoder,
              sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, "http1.codec_error"));
  Buffer::OwnedImpl empty;
  status = codec_->dispatch(empty);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: HPE_INVALID_EOF_STATE");
  EXPECT_EQ("http1.codec_error", response_encoder->getStream().responseDetails());
}

// A read of zero bytes during chunked response body is an error.
TEST_F(Http1ClientConnectionImplTest, EOFDuringChunkedBody) {
  initialize();
  InSequence s;

  StrictMock<MockResponseDecoder> decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  EXPECT_CALL(decoder, decodeHeaders_(_, false));
  EXPECT_CALL(decoder, decodeData(BufferString("foo"), false));
  Buffer::OwnedImpl buffer("HTTP/1.1 200 OK\r\n"
                           "transfer-encoding: chunked\r\n\r\n"
                           "9\r\n"
                           "foo");
  auto status = codec_->dispatch(buffer);
  EXPECT_EQ(0, buffer.length());
  ASSERT_OK(status);

  Buffer::OwnedImpl empty;
  status = codec_->dispatch(empty);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: HPE_INVALID_EOF_STATE");
}

// A read of zero bytes before Content-Length bytes of request body are read is an error.
TEST_F(Http1ServerConnectionImplTest, EOFDuringContentLengthBody) {
  initialize();
  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  InSequence s;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  EXPECT_CALL(decoder, decodeHeaders_(_, false));
  EXPECT_CALL(decoder, decodeData(BufferString("foo"), false));
  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\n"
                           "content-length: 9\r\n\r\n"
                           "foo");
  auto status = codec_->dispatch(buffer);
  EXPECT_EQ(0, buffer.length());
  ASSERT_OK(status);

  EXPECT_CALL(decoder,
              sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, "http1.codec_error"));
  Buffer::OwnedImpl empty;
  status = codec_->dispatch(empty);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: HPE_INVALID_EOF_STATE");
  EXPECT_EQ("http1.codec_error", response_encoder->getStream().responseDetails());
}

// A read of zero bytes before Content-Length bytes of response body are read is an error.
TEST_F(Http1ClientConnectionImplTest, EOFDuringContentLengthBody) {
  initialize();
  InSequence s;

  StrictMock<MockResponseDecoder> decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  EXPECT_CALL(decoder, decodeHeaders_(_, false));
  EXPECT_CALL(decoder, decodeData(BufferString("foo"), false));
  Buffer::OwnedImpl buffer("HTTP/1.1 200 OK\r\n"
                           "content-length: 9\r\n\r\n"
                           "foo");
  auto status = codec_->dispatch(buffer);
  EXPECT_EQ(0, buffer.length());
  ASSERT_OK(status);

  Buffer::OwnedImpl empty;
  status = codec_->dispatch(empty);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: HPE_INVALID_EOF_STATE");
}

// Do not signal an error upon receiving a request with a method requiring a
// body but without a Content-Length (or Transfer-Encoding: chunked) header.
TEST_F(Http1ServerConnectionImplTest, NoContentLengthRequest) {
  initialize();
  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  InSequence s;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });

  EXPECT_CALL(decoder, decodeHeaders_(_, true));
  constexpr absl::string_view kFirstLine = "POST / HTTP/1.1\r\n\r\n";
  constexpr absl::string_view kBody = "foo";

  Buffer::OwnedImpl buffer(absl::StrCat(kFirstLine, kBody));
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  // The received body is ignored.
  EXPECT_EQ(kBody.length(), buffer.length());
}

// Regression test for #24557: A read of zero bytes can signal the end of response body if there is
// no Content-Length header. A subsequent response should be properly parsed.
TEST_F(Http1ClientConnectionImplTest, NoContentLengthResponse) {
  initialize();
  InSequence s;

  const std::string kResponseWithBody("HTTP/1.1 200 OK\r\n\r\nfoo");

  {
    StrictMock<MockResponseDecoder> decoder;
    Http::RequestEncoder& request_encoder = codec_->newStream(decoder);
    TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
    EXPECT_OK(request_encoder.encodeHeaders(headers, true));

    EXPECT_CALL(decoder, decodeHeaders_(_, false));
    EXPECT_CALL(decoder, decodeData(BufferString("foo"), false));
    Buffer::OwnedImpl buffer(kResponseWithBody);
    auto status = codec_->dispatch(buffer);

    EXPECT_CALL(decoder, decodeData(BufferString(""), true));
    Buffer::OwnedImpl empty;
    status = codec_->dispatch(empty);
    ASSERT_OK(status);
  }

  {
    StrictMock<MockResponseDecoder> decoder;
    Http::RequestEncoder& request_encoder = codec_->newStream(decoder);
    TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
    EXPECT_OK(request_encoder.encodeHeaders(headers, true));

    EXPECT_CALL(decoder, decodeHeaders_(_, false));
    EXPECT_CALL(decoder, decodeData(BufferString("foo"), false));

    Buffer::OwnedImpl buffer(kResponseWithBody);
    auto status = codec_->dispatch(buffer);
    EXPECT_EQ(0, buffer.length());
    ASSERT_OK(status);

    EXPECT_CALL(decoder, decodeData(BufferString(""), true));
    Buffer::OwnedImpl empty;
    status = codec_->dispatch(empty);
    EXPECT_OK(status);
  }
}

TEST_F(Http1ClientConnectionImplTest, DecoderDestroyedBeforeMessageComplete) {
  initialize();

  auto response_decoder = std::make_unique<StrictMock<MockResponseDecoder>>();
  Http::RequestEncoder& request_encoder = codec_->newStream(*response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  EXPECT_CALL(*response_decoder, decodeHeaders_(_, false));
  EXPECT_CALL(*response_decoder, decodeData(BufferString("hello"), false));

  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                             "5\r\nhello\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_OK(status);

  // Destroy the decoder!
  response_decoder.reset();

  // Send final chunk. This triggers onMessageCompleteBase.
  Buffer::OwnedImpl final_chunk("0\r\n\r\n");
  EXPECT_ENVOY_BUG(status = codec_->dispatch(final_chunk),
                   "ResponseDecoder is null in onMessageCompleteBase");
  EXPECT_OK(status);
}

TEST_F(Http1ServerConnectionImplTest, RequestDecoderDestroyedBeforeMessageComplete) {
  initialize();

  StrictMock<MockRequestDecoder> decoder;
  auto* handle = new NiceMock<Http::MockRequestDecoderHandle>();
  auto handle_ptr = std::unique_ptr<Http::MockRequestDecoderHandle>(handle);

  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
  EXPECT_CALL(decoder, getRequestDecoderHandle())
      .WillOnce(Return(testing::ByMove(std::move(handle_ptr))));

  EXPECT_CALL(*handle, get()).WillRepeatedly(Return(OptRef<Http::RequestDecoder>(decoder)));

  Buffer::OwnedImpl headers_buffer(
      "GET / HTTP/1.1\r\nHost: host\r\nTransfer-Encoding: chunked\r\n\r\n");

  EXPECT_CALL(decoder, decodeHeaders_(_, false));

  auto status = codec_->dispatch(headers_buffer);
  EXPECT_OK(status);

  EXPECT_CALL(*handle, get()).WillRepeatedly(Return(OptRef<Http::RequestDecoder>{}));

  Buffer::OwnedImpl final_chunk("0\r\n\r\n");

  EXPECT_ENVOY_BUG(status = codec_->dispatch(final_chunk),
                   "request_decoder_handle_ is null in onMessageCompleteBase");
  EXPECT_OK(status);
}

// Regression test for https://github.com/envoyproxy/envoy/issues/25458.
TEST_F(Http1ServerConnectionImplTest, EmptyFieldName) {
  initialize();
  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  InSequence s;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });
  EXPECT_CALL(decoder,
              sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, "http1.codec_error"));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n"
                           ": value-for-empty-key\r\n"
                           "Host: host\r\n\r\n");

  auto status = codec_->dispatch(buffer);

  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ("http1.codec_error", response_encoder->getStream().responseDetails());

  EXPECT_EQ(status.message(), "http/1.1 protocol error: INVALID_HEADER_FORMAT");
}

// Multiple Transfer-Encoding request headers are not allowed, regardless of their value.
TEST_F(Http1ServerConnectionImplTest, MultipleTransferEncoding) {
  initialize();
  MockRequestDecoderShimWithUhv decoder(header_validator_.get(), connection_);
  InSequence s;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        decoder.setResponseEncoder(&encoder);
        return decoder;
      });
  EXPECT_CALL(decoder, sendLocalReply(Http::Code::NotImplemented, "Not Implemented", _, _,
                                      "http1.invalid_transfer_encoding"));
  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\nHost: foo.bar\r\n"
                           "Transfer-Encoding: chunked\r\n"
                           "Transfer-Encoding: chunked\r\n"
                           "\r\n");

  auto status = codec_->dispatch(buffer);

#ifdef ENVOY_ENABLE_UHV
  EXPECT_OK(status);
#else
  EXPECT_TRUE(isCodecProtocolError(status));

  EXPECT_EQ("http1.invalid_transfer_encoding", response_encoder->getStream().responseDetails());
  EXPECT_EQ(status.message(), "http/1.1 protocol error: unsupported transfer encoding");
#endif
}

TEST_F(Http1ServerConnectionImplTest, Http10Rejected) {
  initialize();
  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  InSequence s;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });
  EXPECT_CALL(decoder, sendLocalReply(Http::Code::UpgradeRequired, _, _, _, "low_version"));

  Buffer::OwnedImpl buffer("GET / HTTP/1.0\r\n\r\n");

  auto status = codec_->dispatch(buffer);

  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ("low_version", response_encoder->getStream().responseDetails());

  EXPECT_THAT(status.message(), StartsWith("Upgrade required"));
}

TEST_F(Http1ClientConnectionImplTest, SeparatorInHeaderName) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n"
                             "fo[o: bar\r\n"
                             "\r\n");
  auto status = codec_->dispatch(response);

  EXPECT_THAT(status, HasStatusMessage("http/1.1 protocol error: INVALID_HEADER_NAME_CHARACTER"));
}

TEST_F(Http1ServerConnectionImplTest, SeparatorInHeaderName) {
  initialize();

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
  EXPECT_CALL(decoder,
              sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, "http1.codec_error"));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n"
                           "fo[o: bar\r\n"
                           "\r\n");
  auto status = codec_->dispatch(buffer);

  EXPECT_THAT(status, HasStatusMessage("http/1.1 protocol error: INVALID_HEADER_NAME_CHARACTER"));
}

// BalsaParser always rejects a header name with space. HttpParser only rejects
// it in strict mode, which is disabled when ENVOY_ENABLE_UHV is defined.
TEST_F(Http1ClientConnectionImplTest, SpaceInHeaderNameRejected) {

  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n"
                             "fo o: bar\r\n"
                             "\r\n");
  auto status = codec_->dispatch(response);

  EXPECT_THAT(status, HasStatusMessage("http/1.1 protocol error: INVALID_HEADER_NAME_CHARACTER"));
}

TEST_F(Http1ServerConnectionImplTest, SpaceInHeaderName) {

  initialize();

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  EXPECT_CALL(decoder,
              sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, "http1.codec_error"));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n"
                           "fo o: bar\r\n"
                           "\r\n");
  auto status = codec_->dispatch(buffer);

  EXPECT_THAT(status, HasStatusMessage("http/1.1 protocol error: INVALID_HEADER_NAME_CHARACTER"));
}

TEST_F(Http1ClientConnectionImplTest, ExtendedAsciiInHeaderName) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  // SPELLCHECKER(off)
  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n"
                             "föö: bar\r\n"
                             "\r\n");
  // SPELLCHECKER(on)
  auto status = codec_->dispatch(response);
  EXPECT_THAT(status, HasStatusMessage("http/1.1 protocol error: HPE_INVALID_HEADER_TOKEN"));
}

TEST_F(Http1ServerConnectionImplTest, ExtendedAsciiInHeaderName) {
  initialize();

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
  EXPECT_CALL(decoder,
              sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, "http1.codec_error"));

  // SPELLCHECKER(off)
  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n"
                           "föö: bar\r\n"
                           "\r\n");
  // SPELLCHECKER(on)
  auto status = codec_->dispatch(buffer);
  EXPECT_THAT(status, HasStatusMessage("http/1.1 protocol error: HPE_INVALID_HEADER_TOKEN"));
}

TEST_F(Http1ClientConnectionImplTest, Char22InHeaderValue) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n"
                             "foo: \022\r\n"
                             "\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_THAT(status,
              HasStatusMessage("http/1.1 protocol error: header value contains invalid chars"));
}

TEST_F(Http1ServerConnectionImplTest, Char22InHeaderValue) {
  initialize();

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
  EXPECT_CALL(decoder, sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _,
                                      "http1.invalid_characters"));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n"
                           "foo: \022\r\n"
                           "\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_THAT(status,
              HasStatusMessage("http/1.1 protocol error: header value contains invalid chars"));
}

namespace {

struct ByteOutcome {
  // Empty when the message decodes.
  std::string error_message;
  std::string details;
  std::string value;
};

// The outcome of a header or trailer line `key: a<c>b`. LF ends the line early, leaving `b` as a
// line with no colon. CR is stripped. Every other byte the HTTP/1.1 field-value grammar allows
// (HTAB, SP, VCHAR and obs-text, RFC 9110 section 5.5) passes through, and the rest are invalid.
ByteOutcome expectedByteOutcome(const unsigned char c, absl::string_view missing_colon_error) {
  if (c == '\n') {
    return {std::string(missing_colon_error), "http1.codec_error", ""};
  }
  if (c == '\r') {
    return {"", "", "ab"};
  }
  if (c == '\t' || (c >= 0x20 && c != 0x7f)) {
    return {"", "", absl::StrCat("a", std::string(1, c), "b")};
  }
  return {"header value contains invalid chars", "http1.invalid_characters", ""};
}

std::string keyValue(const HeaderMap& headers) {
  const auto result = headers.get(LowerCaseString("key"));
  return result.empty() ? "" : std::string(result[0]->value().getStringView());
}

} // namespace

TEST_F(Http1ServerConnectionImplTest, HeaderValueEveryByte) {
  for (int i = 0; i <= 0xff; ++i) {
    const unsigned char c = i;
    SCOPED_TRACE(absl::StrCat("byte 0x", absl::Hex(i, absl::kZeroPad2)));
    const ByteOutcome expected = expectedByteOutcome(c, "HEADER_MISSING_COLON");
    initialize();

    NiceMock<MockRequestDecoder> decoder;
    setupRequestDecoderMock(decoder);
    Http::ResponseEncoder* response_encoder = nullptr;
    EXPECT_CALL(callbacks_, newStream(_, _))
        .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
          response_encoder = &encoder;
          return decoder;
        });
    std::string decoded_value;
    ON_CALL(decoder, decodeHeaders_(_, _))
        .WillByDefault(
            [&](RequestHeaderMapSharedPtr& headers, bool) { decoded_value = keyValue(*headers); });
    EXPECT_CALL(decoder,
                sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, expected.details))
        .Times(expected.error_message.empty() ? 0 : 1);

    Buffer::OwnedImpl buffer(
        absl::StrCat("GET / HTTP/1.1\r\nkey: a", std::string(1, c), "b\r\n\r\n"));
    const Status status = codec_->dispatch(buffer);
    if (expected.error_message.empty()) {
      EXPECT_OK(status);
      EXPECT_EQ(expected.value, decoded_value);
    } else {
      EXPECT_THAT(status, HasStatusMessage(
                              absl::StrCat("http/1.1 protocol error: ", expected.error_message)));
      EXPECT_EQ(expected.details, response_encoder->getStream().responseDetails());
    }
  }
}

TEST_F(Http1ServerConnectionImplTest, TrailerValueEveryByte) {
  codec_settings_.enable_trailers_ = true;
  for (int i = 0; i <= 0xff; ++i) {
    const unsigned char c = i;
    SCOPED_TRACE(absl::StrCat("byte 0x", absl::Hex(i, absl::kZeroPad2)));
    const ByteOutcome expected = expectedByteOutcome(c, "HPE_INVALID_HEADER_TOKEN");
    initialize();

    NiceMock<MockRequestDecoder> decoder;
    setupRequestDecoderMock(decoder);
    Http::ResponseEncoder* response_encoder = nullptr;
    EXPECT_CALL(callbacks_, newStream(_, _))
        .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
          response_encoder = &encoder;
          return decoder;
        });
    std::string decoded_value;
    ON_CALL(decoder, decodeTrailers_(_)).WillByDefault([&](RequestTrailerMapPtr& trailers) {
      decoded_value = keyValue(*trailers);
    });
    EXPECT_CALL(decoder,
                sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, expected.details))
        .Times(expected.error_message.empty() ? 0 : 1);

    Buffer::OwnedImpl buffer(absl::StrCat("POST / HTTP/1.1\r\ntransfer-encoding: chunked\r\n\r\n"
                                          "5\r\nHello\r\n0\r\nkey: a",
                                          std::string(1, c), "b\r\n\r\n"));
    const Status status = codec_->dispatch(buffer);
    if (expected.error_message.empty()) {
      EXPECT_OK(status);
      EXPECT_EQ(expected.value, decoded_value);
    } else {
      EXPECT_THAT(status, HasStatusMessage(
                              absl::StrCat("http/1.1 protocol error: ", expected.error_message)));
      EXPECT_EQ(expected.details, response_encoder->getStream().responseDetails());
    }
  }
}

TEST_F(Http1ClientConnectionImplTest, HeaderValueEveryByte) {
  for (int i = 0; i <= 0xff; ++i) {
    const unsigned char c = i;
    SCOPED_TRACE(absl::StrCat("byte 0x", absl::Hex(i, absl::kZeroPad2)));
    const ByteOutcome expected = expectedByteOutcome(c, "HEADER_MISSING_COLON");
    initialize();

    NiceMock<MockResponseDecoder> response_decoder;
    Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
    TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
    EXPECT_OK(request_encoder.encodeHeaders(headers, true));
    std::string decoded_value;
    ON_CALL(response_decoder, decodeHeaders_(_, _))
        .WillByDefault(
            [&](ResponseHeaderMapPtr& headers, bool) { decoded_value = keyValue(*headers); });

    Buffer::OwnedImpl response(absl::StrCat("HTTP/1.1 200 OK\r\nkey: a", std::string(1, c),
                                            "b\r\ncontent-length: 0\r\n\r\n"));
    const Status status = codec_->dispatch(response);
    if (expected.error_message.empty()) {
      EXPECT_OK(status);
      EXPECT_EQ(expected.value, decoded_value);
    } else {
      EXPECT_THAT(status, HasStatusMessage(
                              absl::StrCat("http/1.1 protocol error: ", expected.error_message)));
    }
  }
}

TEST_F(Http1ClientConnectionImplTest, TrailerValueEveryByte) {
  codec_settings_.enable_trailers_ = true;
  for (int i = 0; i <= 0xff; ++i) {
    const unsigned char c = i;
    SCOPED_TRACE(absl::StrCat("byte 0x", absl::Hex(i, absl::kZeroPad2)));
    const ByteOutcome expected = expectedByteOutcome(c, "HPE_INVALID_HEADER_TOKEN");
    initialize();

    NiceMock<MockResponseDecoder> response_decoder;
    Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
    TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
    EXPECT_OK(request_encoder.encodeHeaders(headers, true));
    std::string decoded_value;
    ON_CALL(response_decoder, decodeTrailers_(_))
        .WillByDefault(
            [&](ResponseTrailerMapPtr& trailers) { decoded_value = keyValue(*trailers); });

    Buffer::OwnedImpl response(absl::StrCat("HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n"
                                            "5\r\nHello\r\n0\r\nkey: a",
                                            std::string(1, c), "b\r\n\r\n"));
    const Status status = codec_->dispatch(response);
    if (expected.error_message.empty()) {
      EXPECT_OK(status);
      EXPECT_EQ(expected.value, decoded_value);
    } else {
      EXPECT_THAT(status, HasStatusMessage(
                              absl::StrCat("http/1.1 protocol error: ", expected.error_message)));
    }
  }
}

TEST_F(Http1ClientConnectionImplTest, MultipleContentLength) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n"
                             "Content-Length: 3\r\n"
                             "Content-Length: 3\r\n"
                             "\r\n"
                             "foo\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_THAT(status, HasStatusMessage("http/1.1 protocol error: HPE_UNEXPECTED_CONTENT_LENGTH"));
}

TEST_F(Http1ServerConnectionImplTest, MultipleContentLength) {
  initialize();

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
  EXPECT_CALL(decoder,
              sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, "http1.codec_error"));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n"
                           "Content-Length: 3\r\n"
                           "Content-Length: 3\r\n"
                           "\r\n"
                           "foo\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_THAT(status, HasStatusMessage("http/1.1 protocol error: HPE_UNEXPECTED_CONTENT_LENGTH"));
}

TEST_F(Http1ClientConnectionImplTest, MalformedTrailerLine) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));
  EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
  EXPECT_CALL(response_decoder, decodeData(BufferString("foo"), false));

  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n"
                             "transfer-encoding: chunked\r\n"
                             "\r\n"
                             "3\r\n"
                             "foo\r\n"
                             "0\r\n"
                             "invalid-trailer-line\r\n\r\n");

  auto status = codec_->dispatch(response);
  EXPECT_THAT(status, HasStatusMessage("http/1.1 protocol error: HPE_INVALID_HEADER_TOKEN"));
}

TEST_F(Http1ClientConnectionImplTest, InvalidCharacterInTrailerName) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
  EXPECT_CALL(response_decoder, decodeData(BufferString("foo"), false));

  // SPELLCHECKER(off)
  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n"
                             "transfer-encoding: chunked\r\n"
                             "\r\n"
                             "3\r\n"
                             "foo\r\n"
                             "0\r\n"
                             "föö: bar\r\n\r\n");
  // SPELLCHECKER(on)

  auto status = codec_->dispatch(response);
  EXPECT_THAT(status, HasStatusMessage("http/1.1 protocol error: HPE_INVALID_HEADER_TOKEN"));
}

// When receiving a message with obsolete line folding, `obs-fold` should be replaced by one or more
// SP characters, see RFC9110 Section 5.5:
// https://www.rfc-editor.org/rfc/rfc9112.html#name-obsolete-line-folding.
// However, both http-parser and BalsaParser simply strips the `\r\n`, and keeps the SP or TAB at
// the beginning of the next line.
TEST_F(Http1ServerConnectionImplTest, ObsFold) {
  // SPELLCHECKER(off)
  initialize();

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {":path", "/"},
      {":method", "GET"},
      {"multi-line-header", "foo  bar\t\tbaz"},
  };
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), true));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n"
                           "Multi-Line-Header: \r\n  foo\r\n  bar\r\n\t\tbaz\r\n"
                           "\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  // SPELLCHECKER(on)
}

TEST_F(Http1ClientConnectionImplTest, ObsFold) {
  // SPELLCHECKER(off)
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  TestRequestHeaderMapImpl expected_headers{
      {":status", "200"},
      {"multi-line-header", "foo  bar\t\tbaz"},
      {"content-length", "0"},
  };
  EXPECT_CALL(response_decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), true));

  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n"
                             "Multi-Line-Header: \r\n  foo\r\n  bar\r\n\t\tbaz\r\n"
                             "Content-Length: 0\r\n"
                             "\r\n");

  auto status = codec_->dispatch(response);
  EXPECT_OK(status);
  EXPECT_EQ(1, http1CodecStats().obsolete_line_folding_.value());
  // SPELLCHECKER(on)
}

void Http1ServerConnectionImplTest::testObsFoldRejected(absl::string_view raw_request,
                                                        bool body_decoded) {
  codec_settings_.reject_obsolete_line_folding_ = true;
  initialize();

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  InSequence sequence;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });
  Buffer::OwnedImpl expected_data("body");
  if (body_decoded) {
    EXPECT_CALL(decoder, decodeHeaders_(_, false));
    EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));
  }
  EXPECT_CALL(decoder, sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _,
                                      "http1.obsolete_line_folding"));

  Buffer::OwnedImpl buffer(raw_request);
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: obsolete line folding");
  ASSERT_NE(nullptr, response_encoder);
  EXPECT_EQ("http1.obsolete_line_folding", response_encoder->getStream().responseDetails());
  EXPECT_EQ(1, store_.counter("http1.obsolete_line_folding").value());
}

// With `reject_obsolete_line_folding`, a request header continued on a line that starts with a
// space is rejected with a 400 before any headers are decoded.
TEST_F(Http1ServerConnectionImplTest, RejectObsFoldWithSpaceInRequestHeaders) {
  testObsFoldRejected("GET / HTTP/1.1\r\n"
                      "Host: host\r\n"
                      "Multi-Line-Header: foo\r\n"
                      " bar\r\n\r\n",
                      false);
}

// The same for a continuation line that starts with a horizontal tab.
TEST_F(Http1ServerConnectionImplTest, RejectObsFoldWithTabInRequestHeaders) {
  testObsFoldRejected("GET / HTTP/1.1\r\n"
                      "Host: host\r\n"
                      "Multi-Line-Header: foo\r\n"
                      "\tbar\r\n\r\n",
                      false);
}

constexpr absl::string_view kChunkedRequestWithFoldedTrailer = "POST / HTTP/1.1\r\n"
                                                               "Host: host\r\n"
                                                               "Transfer-Encoding: chunked\r\n\r\n"
                                                               "4\r\n"
                                                               "body\r\n"
                                                               "0\r\n"
                                                               "Multi-Line-Trailer: foo\r\n"
                                                               " bar\r\n\r\n";

// With `reject_obsolete_line_folding`, a folded trailer is rejected after the body is decoded.
TEST_F(Http1ServerConnectionImplTest, RejectObsFoldInKeptRequestTrailers) {
  codec_settings_.enable_trailers_ = true;
  testObsFoldRejected(kChunkedRequestWithFoldedTrailer, true);
}

// The same when the codec drops trailers, since it still parses them.
TEST_F(Http1ServerConnectionImplTest, RejectObsFoldInDroppedRequestTrailers) {
  codec_settings_.enable_trailers_ = false;
  testObsFoldRejected(kChunkedRequestWithFoldedTrailer, true);
}

// A folded header in a request with a body is rejected before the body reaches the decoder.
TEST_F(Http1ServerConnectionImplTest, RejectObsFoldInRequestHeadersWithBody) {
  testObsFoldRejected("POST / HTTP/1.1\r\n"
                      "Host: host\r\n"
                      "Content-Length: 4\r\n"
                      "Multi-Line-Header: foo\r\n"
                      " bar\r\n\r\n"
                      "body",
                      false);
}

// A message that already failed, here on an invalid method, keeps its own error.
TEST_F(Http1ServerConnectionImplTest, RejectObsFoldKeepsEarlierError) {
  codec_settings_.reject_obsolete_line_folding_ = true;
  initialize();

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });
  EXPECT_CALL(decoder,
              sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, "http1.codec_error"));

  Buffer::OwnedImpl buffer("INVALID / HTTP/1.1\r\n"
                           "Host: host\r\n"
                           "Multi-Line-Header: foo\r\n"
                           " bar\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: HPE_INVALID_METHOD");
  ASSERT_NE(nullptr, response_encoder);
  EXPECT_EQ("http1.codec_error", response_encoder->getStream().responseDetails());
  EXPECT_EQ(1, store_.counter("http1.obsolete_line_folding").value());
}

// An error the parser finds later in the same header block, here a conflicting `Content-Length`,
// replaces the folding error, and the request gets a 400 with that error's detail.
TEST_F(Http1ServerConnectionImplTest, RejectObsFoldGivesWayToLaterError) {
  codec_settings_.reject_obsolete_line_folding_ = true;
  initialize();

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });
  EXPECT_CALL(decoder,
              sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, "http1.codec_error"));

  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\n"
                           "Host: host\r\n"
                           "Multi-Line-Header: foo\r\n"
                           " bar\r\n"
                           "Content-Length: 4\r\n"
                           "Content-Length: 5\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: HPE_UNEXPECTED_CONTENT_LENGTH");
  ASSERT_NE(nullptr, response_encoder);
  EXPECT_EQ("http1.codec_error", response_encoder->getStream().responseDetails());
  EXPECT_EQ(1, store_.counter("http1.obsolete_line_folding").value());
}

// With `reject_obsolete_line_folding`, a folded request trailer that arrives after the response
// started fails the stream with no local reply.
TEST_F(Http1ServerConnectionImplTest, RejectObsFoldInRequestTrailersAfterResponseStarted) {
  codec_settings_.enable_trailers_ = true;
  codec_settings_.reject_obsolete_line_folding_ = true;
  initialize();

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  InSequence sequence;
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });
  EXPECT_CALL(decoder, decodeHeaders_(_, false)).WillOnce([&](RequestHeaderMapSharedPtr&, bool) {
    response_encoder->encodeHeaders(TestResponseHeaderMapImpl{{":status", "200"}}, false);
  });
  Buffer::OwnedImpl expected_data("body");
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));

  Buffer::OwnedImpl buffer(kChunkedRequestWithFoldedTrailer);
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: obsolete line folding");
  EXPECT_EQ("http1.obsolete_line_folding", response_encoder->getStream().responseDetails());
  EXPECT_EQ(1, store_.counter("http1.obsolete_line_folding").value());
}

// By default a folded trailer is joined into one value, as a folded header is.
TEST_F(Http1ServerConnectionImplTest, ObsFoldInTrailers) {
  codec_settings_.enable_trailers_ = true;
  initialize();

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
  EXPECT_CALL(decoder, decodeHeaders_(_, false));
  Buffer::OwnedImpl expected_data("body");
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));
  TestRequestTrailerMapImpl expected_trailers{{"multi-line-trailer", "foo bar"}};
  EXPECT_CALL(decoder, decodeTrailers_(HeaderMapEqual(&expected_trailers)));

  Buffer::OwnedImpl buffer(kChunkedRequestWithFoldedTrailer);
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(1, store_.counter("http1.obsolete_line_folding").value());
}

// With the option off, the counter counts each message that uses folding once, however many of
// its lines are folded.
TEST_F(Http1ServerConnectionImplTest, ObsFoldCountedOncePerMessage) {
  initialize();

  // Each request must parse, or the next dispatch on the failed codec would abort the binary.
  const auto dispatch_and_respond = [&](absl::string_view raw_request,
                                        const TestRequestHeaderMapImpl& expected_headers) {
    NiceMock<MockRequestDecoder> decoder;
    setupRequestDecoderMock(decoder);
    Http::ResponseEncoder* response_encoder = nullptr;
    EXPECT_CALL(callbacks_, newStream(_, _))
        .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
          response_encoder = &encoder;
          return decoder;
        });
    EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), true));
    Buffer::OwnedImpl buffer(raw_request);
    ASSERT_OK(codec_->dispatch(buffer));
    ASSERT_NE(nullptr, response_encoder);
    response_encoder->encodeHeaders(TestResponseHeaderMapImpl{{":status", "200"}}, true);
  };

  const TestRequestHeaderMapImpl three_folded_lines{
      {":path", "/"}, {":method", "GET"}, {"multi-line-header", "foo  bar\t\tbaz"}};
  ASSERT_NO_FATAL_FAILURE(dispatch_and_respond(
      "GET / HTTP/1.1\r\nMulti-Line-Header: \r\n  foo\r\n  bar\r\n\t\tbaz\r\n\r\n",
      three_folded_lines));
  EXPECT_EQ(1, store_.counter("http1.obsolete_line_folding").value());

  const TestRequestHeaderMapImpl no_folded_line{
      {":path", "/"}, {":method", "GET"}, {"plain-header", "foo"}};
  ASSERT_NO_FATAL_FAILURE(
      dispatch_and_respond("GET / HTTP/1.1\r\nPlain-Header: foo\r\n\r\n", no_folded_line));
  EXPECT_EQ(1, store_.counter("http1.obsolete_line_folding").value());

  const TestRequestHeaderMapImpl one_folded_line{
      {":path", "/"}, {":method", "GET"}, {"multi-line-header", "foo bar"}};
  ASSERT_NO_FATAL_FAILURE(dispatch_and_respond(
      "GET / HTTP/1.1\r\nMulti-Line-Header: foo\r\n bar\r\n\r\n", one_folded_line));
  EXPECT_EQ(2, store_.counter("http1.obsolete_line_folding").value());
}

// With the option off, a message that folds both a header and a trailer counts once.
TEST_F(Http1ServerConnectionImplTest, ObsFoldInHeadersAndTrailersCountedOnce) {
  codec_settings_.enable_trailers_ = true;
  initialize();

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
  TestRequestHeaderMapImpl expected_headers{{":path", "/"},
                                            {":method", "POST"},
                                            {"transfer-encoding", "chunked"},
                                            {"multi-line-header", "foo bar"}};
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  Buffer::OwnedImpl expected_data("body");
  EXPECT_CALL(decoder, decodeData(BufferEqual(&expected_data), false));
  TestRequestTrailerMapImpl expected_trailers{{"multi-line-trailer", "foo bar"}};
  EXPECT_CALL(decoder, decodeTrailers_(HeaderMapEqual(&expected_trailers)));

  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\n"
                           "Transfer-Encoding: chunked\r\n"
                           "Multi-Line-Header: foo\r\n"
                           " bar\r\n\r\n"
                           "4\r\n"
                           "body\r\n"
                           "0\r\n"
                           "Multi-Line-Trailer: foo\r\n"
                           " bar\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(1, store_.counter("http1.obsolete_line_folding").value());
}

void Http1ServerConnectionImplTest::testWhitespaceLedFirstFieldLine(
    bool reject_obsolete_line_folding) {
  codec_settings_.reject_obsolete_line_folding_ = reject_obsolete_line_folding;
  initialize();

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });
  EXPECT_CALL(decoder,
              sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, "http1.codec_error"));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n"
                           " Foo: bar\r\n"
                           "Host: host\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: INVALID_HEADER_NAME_CHARACTER");
  ASSERT_NE(nullptr, response_encoder);
  EXPECT_EQ("http1.codec_error", response_encoder->getStream().responseDetails());
  EXPECT_EQ(0, store_.counter("http1.obsolete_line_folding").value());
}

// A first field line that starts with whitespace has no line before it to continue, so its name
// is rejected for the space it starts with rather than as obsolete line folding, with the option
// off.
TEST_F(Http1ServerConnectionImplTest, WhitespaceLedFirstFieldLine) {
  testWhitespaceLedFirstFieldLine(false);
}

// The same with the option on.
TEST_F(Http1ServerConnectionImplTest, WhitespaceLedFirstFieldLineWithRejectObsFold) {
  testWhitespaceLedFirstFieldLine(true);
}

// `reject_obsolete_line_folding` leaves other header format errors on their own details.
TEST_F(Http1ServerConnectionImplTest, RejectObsFoldKeepsEmptyFieldNameDetails) {
  codec_settings_.reject_obsolete_line_folding_ = true;
  initialize();

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  Http::ResponseEncoder* response_encoder = nullptr;
  EXPECT_CALL(callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        return decoder;
      });
  EXPECT_CALL(decoder,
              sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, "http1.codec_error"));

  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n"
                           ": value-for-empty-key\r\n"
                           "Host: host\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: INVALID_HEADER_FORMAT");
  ASSERT_NE(nullptr, response_encoder);
  EXPECT_EQ("http1.codec_error", response_encoder->getStream().responseDetails());
  EXPECT_EQ(0, store_.counter("http1.obsolete_line_folding").value());
}

// With `reject_obsolete_line_folding`, a response with a folded header fails as a protocol error
// and none of its headers reach the response decoder.
TEST_F(Http1ClientConnectionImplTest, RejectObsFoldInResponseHeaders) {
  codec_settings_.reject_obsolete_line_folding_ = true;
  initialize();

  StrictMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n"
                             "Multi-Line-Header: foo\r\n"
                             "\tbar\r\n"
                             "Content-Length: 0\r\n"
                             "\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: obsolete line folding");
  EXPECT_EQ("http1.obsolete_line_folding", request_encoder.getStream().responseDetails());
  EXPECT_EQ(1, http1CodecStats().obsolete_line_folding_.value());
}

// With `reject_obsolete_line_folding`, a folded interim response fails as a protocol error before
// it reaches the response decoder.
TEST_F(Http1ClientConnectionImplTest, RejectObsFoldInInformationalResponse) {
  codec_settings_.reject_obsolete_line_folding_ = true;
  initialize();

  StrictMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl response("HTTP/1.1 100 Continue\r\n"
                             "Multi-Line-Header: foo\r\n"
                             " bar\r\n\r\n"
                             "HTTP/1.1 200 OK\r\n"
                             "Content-Length: 0\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: obsolete line folding");
  EXPECT_EQ("http1.obsolete_line_folding", request_encoder.getStream().responseDetails());
  EXPECT_EQ(1, http1CodecStats().obsolete_line_folding_.value());
}

// With `reject_obsolete_line_folding`, a response with a folded trailer fails as a protocol error
// after its headers and body are decoded, and the trailers never reach the response decoder.
TEST_F(Http1ClientConnectionImplTest, RejectObsFoldInResponseTrailers) {
  codec_settings_.enable_trailers_ = true;
  codec_settings_.reject_obsolete_line_folding_ = true;
  initialize();

  StrictMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  InSequence sequence;
  EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
  Buffer::OwnedImpl expected_data("body");
  EXPECT_CALL(response_decoder, decodeData(BufferEqual(&expected_data), false));

  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n"
                             "Transfer-Encoding: chunked\r\n\r\n"
                             "4\r\n"
                             "body\r\n"
                             "0\r\n"
                             "Multi-Line-Trailer: foo\r\n"
                             " bar\r\n\r\n");
  auto status = codec_->dispatch(response);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: obsolete line folding");
  EXPECT_EQ("http1.obsolete_line_folding", request_encoder.getStream().responseDetails());
  EXPECT_EQ(1, http1CodecStats().obsolete_line_folding_.value());
}

// With `reject_obsolete_line_folding`, a response that the parser warns about for another reason,
// here a body delimited by the end of the connection, is still decoded.
TEST_F(Http1ClientConnectionImplTest, RejectObsFoldAcceptsOtherParserWarnings) {
  codec_settings_.reject_obsolete_line_folding_ = true;
  initialize();

  StrictMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  TestResponseHeaderMapImpl expected_headers{{":status", "200"}};
  EXPECT_CALL(response_decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  Buffer::OwnedImpl expected_data("body");
  EXPECT_CALL(response_decoder, decodeData(BufferEqual(&expected_data), false));

  Buffer::OwnedImpl response("HTTP/1.1 200 OK\r\n\r\nbody");
  auto status = codec_->dispatch(response);
  EXPECT_OK(status);
  EXPECT_EQ(0, http1CodecStats().obsolete_line_folding_.value());
}

void Http1ServerConnectionImplTest::testRequestWithValueExpectSuccess(
    absl::string_view value, absl::string_view expected_value) {
  initialize();

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  TestRequestHeaderMapImpl expected_headers{
      {":path", "/"},
      {":method", "GET"},
      {"key", std::string(expected_value)},
  };
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), true));

  Buffer::OwnedImpl buffer(absl::StrCat("GET / HTTP/1.1\r\n"
                                        "key: ",
                                        value, "\r\n\r\n"));
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
}

void Http1ServerConnectionImplTest::testRequestWithValueExpectFailure(
    absl::string_view value, absl::string_view expected_error_details,
    absl::string_view expected_error_message) {
  initialize();

  StrictMock<MockRequestDecoder> decoder;
  setupRequestDecoderMock(decoder);
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
  EXPECT_CALL(decoder,
              sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, expected_error_details));

  Buffer::OwnedImpl buffer(absl::StrCat("GET / HTTP/1.1\r\n"
                                        "key: ",
                                        value, "\r\n\r\n"));
  auto status = codec_->dispatch(buffer);
  EXPECT_THAT(status,
              HasStatusMessage(absl::StrCat("http/1.1 protocol error: ", expected_error_message)));
}

TEST_F(Http1ServerConnectionImplTest, ValueStartsWithNullCharacter) {
  const std::string value = absl::StrCat(kNullCharacter, "value starts with null character");

  testRequestWithValueExpectFailure(value, "http1.invalid_characters",
                                    "header value contains invalid chars");
}

TEST_F(Http1ServerConnectionImplTest, ValueWithNullCharacterInTheMiddle) {
  const std::string value =
      absl::StrCat("value has", kNullCharacter, "null character in the middle");

  testRequestWithValueExpectFailure(value, "http1.invalid_characters",
                                    "header value contains invalid chars");
}

TEST_F(Http1ServerConnectionImplTest, ValueEndsWithNullCharacter) {
  const std::string value = absl::StrCat("value ends in null character", kNullCharacter);

  testRequestWithValueExpectFailure(value, "http1.invalid_characters",
                                    "header value contains invalid chars");
}

TEST_F(Http1ServerConnectionImplTest, ObsFoldContinuationLineWithInvalidCharacter) {
  for (const absl::string_view invalid : {absl::string_view("\x7f"), kNullCharacter}) {
    SCOPED_TRACE(absl::StrCat("byte 0x", absl::Hex(invalid[0], absl::kZeroPad2)));
    testRequestWithValueExpectFailure(absl::StrCat("foo\r\n b", invalid, "r"),
                                      "http1.invalid_characters",
                                      "header value contains invalid chars");
  }
}

TEST_F(Http1ServerConnectionImplTest, ValueStartsWithCR) {
  const absl::string_view value = "\r value starts with carriage return";

  const absl::string_view expected_value = "value starts with carriage return";
  testRequestWithValueExpectSuccess(value, expected_value);
}

TEST_F(Http1ServerConnectionImplTest, ValueWithCRInTheMiddle) {
  const absl::string_view value = "value has \r carriage return in the middle";

  const absl::string_view expected_value = "value has  carriage return in the middle";
  testRequestWithValueExpectSuccess(value, expected_value);
}

TEST_F(Http1ServerConnectionImplTest, ValueEndsWithCR) {
  const absl::string_view value = "value ends in carriage return \r";

  const absl::string_view expected_value = "value ends in carriage return";
  testRequestWithValueExpectSuccess(value, expected_value);
}

TEST_F(Http1ServerConnectionImplTest, ValueStartsWithLF) {
  const absl::string_view value = "\n value starts with line feed";
  const absl::string_view expected_value = "value starts with line feed";
  testRequestWithValueExpectSuccess(value, expected_value);
}

TEST_F(Http1ServerConnectionImplTest, ValueWithLFInTheMiddle) {
  const absl::string_view value = "value has \n line feed in the middle";
  const absl::string_view expected_value = "value has  line feed in the middle";
  testRequestWithValueExpectSuccess(value, expected_value);
}

TEST_F(Http1ServerConnectionImplTest, ValueEndsWithLF) {
  const absl::string_view value = "value ends in line feed \n";
  const absl::string_view expected_value = "value ends in line feed";
  testRequestWithValueExpectSuccess(value, expected_value);
}

void Http1ClientConnectionImplTest::testRequestWithValueExpectSuccess(
    absl::string_view value, absl::string_view expected_value) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  TestResponseHeaderMapImpl expected_headers{
      {":status", "200"},
      {"key", std::string(expected_value)},
  };
  EXPECT_CALL(response_decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));

  Buffer::OwnedImpl response(absl::StrCat("HTTP/1.1 200 OK\r\n"
                                          "key: ",
                                          value, "\r\n\r\n"));
  auto status = codec_->dispatch(response);
  EXPECT_OK(status);
}

void Http1ClientConnectionImplTest::testRequestWithValueExpectFailure(
    absl::string_view value, absl::string_view expected_error_message) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", "/"}, {":authority", "host"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  Buffer::OwnedImpl response(absl::StrCat("HTTP/1.1 200 OK\r\n"
                                          "key: ",
                                          value, "\r\n\r\n"));
  auto status = codec_->dispatch(response);
  EXPECT_THAT(status,
              HasStatusMessage(absl::StrCat("http/1.1 protocol error: ", expected_error_message)));
}

TEST_F(Http1ClientConnectionImplTest, ValueStartsWithNullCharacter) {
  const std::string value = absl::StrCat(kNullCharacter, "value starts with null character");

  testRequestWithValueExpectFailure(value, "header value contains invalid chars");
}

TEST_F(Http1ClientConnectionImplTest, ValueWithNullCharacterInTheMiddle) {
  const std::string value =
      absl::StrCat("value has", kNullCharacter, "null character in the middle");

  testRequestWithValueExpectFailure(value, "header value contains invalid chars");
}

TEST_F(Http1ClientConnectionImplTest, ValueEndsWithNullCharacter) {
  const std::string value = absl::StrCat("value ends in null character", kNullCharacter);

  testRequestWithValueExpectFailure(value, "header value contains invalid chars");
}

TEST_F(Http1ClientConnectionImplTest, ValueStartsWithCR) {
  const absl::string_view value = "\r value starts with carriage return";

  const absl::string_view expected_value = "value starts with carriage return";
  testRequestWithValueExpectSuccess(value, expected_value);
}

TEST_F(Http1ClientConnectionImplTest, ValueWithCRInTheMiddle) {
  const absl::string_view value = "value has \r carriage return in the middle";

  const absl::string_view expected_value = "value has  carriage return in the middle";
  testRequestWithValueExpectSuccess(value, expected_value);
}

TEST_F(Http1ClientConnectionImplTest, ValueEndsWithCR) {
  const absl::string_view value = "value ends in carriage return \r";

  const absl::string_view expected_value = "value ends in carriage return";
  testRequestWithValueExpectSuccess(value, expected_value);
}

TEST_F(Http1ClientConnectionImplTest, ValueStartsWithLF) {
  const absl::string_view value = "\n value starts with line feed";
  const absl::string_view expected_value = "value starts with line feed";
  testRequestWithValueExpectSuccess(value, expected_value);
}

TEST_F(Http1ClientConnectionImplTest, ValueWithLFInTheMiddle) {
  const absl::string_view value = "value has \n line feed in the middle";
  const absl::string_view expected_value = "value has  line feed in the middle";
  testRequestWithValueExpectSuccess(value, expected_value);
}

TEST_F(Http1ClientConnectionImplTest, ValueEndsWithLF) {
  const absl::string_view value = "value ends in line feed \n";
  const absl::string_view expected_value = "value ends in line feed";
  testRequestWithValueExpectSuccess(value, expected_value);
}

// The request line must have SP separators; CR is forbidden:
// https://www.rfc-editor.org/rfc/rfc9112.html#section-3
TEST_F(Http1ServerConnectionImplTest, FirstLineInvalidCR) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);
  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {":path", "/"},
      {":method", "GET"},
  };
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), true));

  Buffer::OwnedImpl buffer("GET /\rHTTP/1.1\r\n\r\n");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0u, buffer.length());
}

// The status line must have SP separators; CR is forbidden:
// https://www.rfc-editor.org/rfc/rfc9112.html#section-4
TEST_F(Http1ClientConnectionImplTest, FirstLineInvalidCR) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{
      {":method", "GET"},
      {":path", "/"},
      {":authority", "host"},
  };
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  TestResponseHeaderMapImpl expected_headers{
      {":status", "200"},
      {"content-length", "5"},
  };
  EXPECT_CALL(response_decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  EXPECT_CALL(response_decoder, decodeData(BufferString("hello"), false));
  EXPECT_CALL(response_decoder, decodeData(BufferString(""), true));

  Buffer::OwnedImpl buffer("HTTP/1.1 200\rOK\r\ncontent-length: 5\r\n\r\n"
                           "hello");
  auto status = codec_->dispatch(buffer);
  EXPECT_OK(status);
  EXPECT_EQ(0u, buffer.length());
}

// Field name must not contain CR:
// https://www.rfc-editor.org/rfc/rfc9110#section-5.1
TEST_F(Http1ServerConnectionImplTest, HeaderNameInvalidCR) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);
  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
  EXPECT_CALL(decoder,
              sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, "http1.codec_error"));

  // SPELLCHECKER(off)
  Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\nfo\ro: bar\r\n\r\n");
  // SPELLCHECKER(on)
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: INVALID_HEADER_NAME_CHARACTER");
}

// Field name must not contain CR:
// https://www.rfc-editor.org/rfc/rfc9110#section-5.1
TEST_F(Http1ClientConnectionImplTest, HeaderNameInvalidCR) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{
      {":method", "GET"},
      {":path", "/"},
      {":authority", "host"},
  };
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  // SPELLCHECKER(off)
  Buffer::OwnedImpl buffer("HTTP/1.1 200 OK\r\nfo\ro: bar\r\n\r\n");
  // SPELLCHECKER(on)
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: INVALID_HEADER_NAME_CHARACTER");
}

// The ';' between chunk length and chunk extension may be surrounded by space
// or TAB, but CR is forbidden:
// https://www.rfc-editor.org/rfc/rfc9112.html#section-7.1.1
// https://www.rfc-editor.org/rfc/rfc9110.html#section-5.6.3
TEST_F(Http1ServerConnectionImplTest, ChunkExtensionInvalidCR) {
  initialize();

  MockRequestDecoder decoder;
  setupRequestDecoderMock(decoder);
  InSequence sequence;
  EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));

  TestRequestHeaderMapImpl expected_headers{
      {":path", "/"},
      {":method", "POST"},
      {"transfer-encoding", "chunked"},
  };
  EXPECT_CALL(decoder, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  EXPECT_CALL(decoder,
              sendLocalReply(Http::Code::BadRequest, "Bad Request", _, _, "http1.codec_error"));

  // SPELLCHECKER(off)
  Buffer::OwnedImpl buffer("POST / HTTP/1.1\r\ntransfer-encoding: chunked\r\n\r\n"
                           "6;\ra\r\nHello \r\n"
                           "5\r\nWorld\r\n"
                           "0\r\n\r\n");
  // SPELLCHECKER(on)
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: INVALID_CHUNK_EXTENSION");
}

// The ';' between chunk length and chunk extension may be surrounded by space
// or TAB, but CR is forbidden:
// https://www.rfc-editor.org/rfc/rfc9112.html#section-7.1.1
// https://www.rfc-editor.org/rfc/rfc9110.html#section-5.6.3
TEST_F(Http1ClientConnectionImplTest, ChunkExtensionInvalidCR) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
  TestRequestHeaderMapImpl headers{
      {":method", "GET"},
      {":path", "/"},
      {":authority", "host"},
  };
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));

  // SPELLCHECKER(off)
  Buffer::OwnedImpl buffer("HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n"
                           "6;\ra\r\nHello \r\n"
                           "5\r\nWorld\r\n"
                           "0\r\n\r\n");
  // SPELLCHECKER(on)
  auto status = codec_->dispatch(buffer);
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(status.message(), "http/1.1 protocol error: INVALID_CHUNK_EXTENSION");
}

// If the first request contains a "Connection: close" header, then BalsaParser
// happily parses it.
TEST_F(Http1ServerConnectionImplTest, RequestAfterConnectionClose) {
  initialize();

  {
    Http::ResponseEncoder* response_encoder = nullptr;
    MockRequestDecoder decoder;
    setupRequestDecoderMock(decoder);
    EXPECT_CALL(callbacks_, newStream(_, _))
        .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
          response_encoder = &encoder;
          return decoder;
        });
    EXPECT_CALL(decoder, decodeHeaders_(_, true));

    Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n"
                             "connection: close\r\n\r\n");
    auto status = codec_->dispatch(buffer);
    EXPECT_OK(status);
    EXPECT_EQ(0u, buffer.length());

    TestResponseHeaderMapImpl response_headers{{":status", "200"}};
    response_encoder->encodeHeaders(response_headers, true);
  }

  {
    MockRequestDecoder decoder;
    setupRequestDecoderMock(decoder);
    EXPECT_CALL(callbacks_, newStream(_, _)).WillOnce(ReturnRef(decoder));
    EXPECT_CALL(decoder, decodeHeaders_(_, true));

    Buffer::OwnedImpl buffer("GET / HTTP/1.1\r\n\r\n");
    auto status = codec_->dispatch(buffer);
    EXPECT_OK(status);
    EXPECT_EQ(Protocol::Http11, codec_->protocol());
  }
}

// If a "Connection: close" header is received in the first response, and then a second request is
// sent, then http-parser in strict mode correctly signals an error upon receiving the second
// response, but BalsaParser happily parses it.
TEST_F(Http1ClientConnectionImplTest, RequestAfterConnectionClose) {
  initialize();

  {
    NiceMock<MockResponseDecoder> response_decoder;
    Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
    TestRequestHeaderMapImpl request_headers{
        {":method", "GET"}, {":path", "/"}, {":authority", "host"}};
    EXPECT_OK(request_encoder.encodeHeaders(request_headers, true));

    EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
    EXPECT_CALL(response_decoder, decodeData(BufferString("foo"), false));
    EXPECT_CALL(response_decoder, decodeData(BufferString(""), true));

    Buffer::OwnedImpl buffer("HTTP/1.1 200 OK\r\n"
                             "content-length: 3\r\n"
                             "connection: close\r\n\r\n"
                             "foo");
    auto status = codec_->dispatch(buffer);
    EXPECT_OK(status);
    EXPECT_EQ(0u, buffer.length());
  }

  {
    NiceMock<MockResponseDecoder> response_decoder;
    Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);
    TestRequestHeaderMapImpl request_headers{
        {":method", "GET"}, {":path", "/"}, {":authority", "host"}};
    EXPECT_OK(request_encoder.encodeHeaders(request_headers, true));

    EXPECT_CALL(response_decoder, decodeHeaders_(_, false));
    EXPECT_CALL(response_decoder, decodeData(BufferString("bar"), false));
    EXPECT_CALL(response_decoder, decodeData(BufferString(""), true));

    Buffer::OwnedImpl buffer("HTTP/1.1 200 OK\r\n"
                             "content-length: 3\r\n"
                             "\r\n"
                             "bar");
    auto status = codec_->dispatch(buffer);
    EXPECT_OK(status);
    EXPECT_EQ(0u, buffer.length());
  }
}

// Empty pseudo-header values are serialized as-is rather than crashing or being rejected: the
// encoder only hardens the header accessing and keeps the previous pass-through behavior so
// that deliberately invalid requests (e.g. from tests) can still be sent.
TEST_F(Http1ClientConnectionImplTest, EncodeHeadersEmptyMethod) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestRequestHeaderMapImpl headers{{":method", ""}, {":path", "/"}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));
  // The empty method does not match any of the body-less methods, so an explicit
  // content-length is added.
  EXPECT_EQ(" / HTTP/1.1\r\ncontent-length: 0\r\n\r\n", output);
}

TEST_F(Http1ClientConnectionImplTest, EncodeHeadersEmptyPath) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestRequestHeaderMapImpl headers{{":method", "GET"}, {":path", ""}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));
  EXPECT_EQ("GET  HTTP/1.1\r\n\r\n", output);
}

TEST_F(Http1ClientConnectionImplTest, EncodeHeadersConnectEmptyAuthority) {
  initialize();

  NiceMock<MockResponseDecoder> response_decoder;
  Http::RequestEncoder& request_encoder = codec_->newStream(response_decoder);

  std::string output;
  ON_CALL(connection_, write(_, _)).WillByDefault(AddBufferToString(&output));

  TestRequestHeaderMapImpl headers{{":method", "CONNECT"}, {":authority", ""}};
  EXPECT_OK(request_encoder.encodeHeaders(headers, true));
  EXPECT_EQ("CONNECT  HTTP/1.1\r\nhost: \r\n\r\n", output);
}

} // namespace Http
} // namespace Envoy
