#include <cstdint>
#include <iostream>
#include <string>
#include <tuple>

#include "envoy/buffer/buffer.h"
#include "envoy/http/codec.h"
#include "envoy/http/header_validator_errors.h"
#include "envoy/stats/scope.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/utility.h"
#include "source/common/http/codes.h"
#include "source/common/http/exception.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/http/http2/codec_impl.h"
#include "source/common/network/address_impl.h"
#include "source/extensions/http/header_validators/envoy_default/http2_header_validator.h"

#include "test/common/http/common.h"
#include "test/common/http/http2/http2_frame.h"
#include "test/common/memory/memory_test_utility.h"
#include "test/common/stats/stat_test_utility.h"
#include "test/mocks/http/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/printers.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/utility.h"

#include "codec_impl_test_util.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "quiche/http2/adapter/nghttp2_adapter.h"

using ::Envoy::StatusHelpers::HasStatusMessage;
using ::Envoy::StatusHelpers::IsOk;
using testing::_;
using testing::AnyNumber;
using testing::Assign;
using testing::AtLeast;
using testing::Contains;
using testing::ElementsAre;
using testing::EndsWith;
using testing::Eq;
using testing::Ge;
using testing::HasSubstr;
using testing::InSequence;
using testing::NiceMock;
using ::testing::Not;
using testing::Return;
using testing::StartsWith;

namespace Envoy {
namespace Http {
namespace Http2 {

namespace {

// Tests in this suite observe request headers produced by the codec
// by returning a MockRequestDecoder object in the newStream callback.
// For tests runs with Universal Header Validator (UHV) enabled, some checks and transformations
// have moved from the codec to UHV, and for tests that verify behaviors that were moved to UHV this
// shim class is required instead of plain MockRequestDecoder.
// The shim is transparent when UHV is disabled (header_validator_ == nullptr) and simply defers to
// the MockRequestDecoder::decodeHeaders() method. With UHV enabled it invokes UHV's
// validateRequestHeaderMap() method. This will validate and apply transformations expected by the
// test, before passing it to the base class MockRequestDecoder::decodeHeaders() method. If UHV
// validation fails it calls the `sendLocalReply` on the decoder, indicating validation error. This
// class also handles behavior specific to the H/2 codec, where it resets requests with headers
// containing underscores (when configured), instead of sending 400. See
// https://github.com/envoyproxy/envoy/issues/24466
class MockRequestDecoderShimWithUhv : public Http::MockRequestDecoder {
public:
  MockRequestDecoderShimWithUhv() = default;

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
      if (failure_details != UhvResponseCodeDetail::get().InvalidUnderscore) {
        sendLocalReply(Http::Code::BadRequest, Http::CodeUtility::toString(Http::Code::BadRequest),
                       nullptr, std::nullopt, failure_details);
      }
      response_encoder_->getStream().resetStream(Http::StreamResetReason::LocalReset);
      // These tests assume that connection is not closed on protocol errors
    } else {
      MockRequestDecoder::decodeHeaders(std::move(headers), end_stream);
    }
  }

private:
  Http::ServerHeaderValidator* header_validator_{nullptr};
  Http::ResponseEncoder* response_encoder_{nullptr};
};
} // namespace

enum class Http2Impl {
  Nghttp2,
  Oghttp2,
};

using Http2SettingsTuple = ::testing::tuple<uint32_t, uint32_t, uint32_t, uint32_t>;
using Http2SettingsTestParam = ::testing::tuple<Http2SettingsTuple, Http2SettingsTuple, Http2Impl>;
namespace CommonUtility = ::Envoy::Http2::Utility;

class Http2CodecImplTestFixture {
public:
  static bool slowContainsStreamId(int id, ConnectionImpl& connection) {
    return connection.slowContainsStreamId(id);
  }
  static uint64_t glitchScore(ConnectionImpl& connection) {
    return connection.protocol_constraints_.glitchScore();
  }
  static std::vector<uint32_t> getActiveStreamsIds(ConnectionImpl& connection) {
    std::vector<uint32_t> stream_ids;
    for (auto& stream : connection.active_streams_) {
      stream_ids.push_back(stream->stream_id_);
    }
    return stream_ids;
  }

  static std::unique_ptr<ConnectionImpl::Http2Options>
  createHttp2Options(const envoy::config::core::v3::Http2ProtocolOptions& http2_options,
                     uint32_t max_headers_kb) {
    return std::make_unique<ConnectionImpl::Http2Options>(http2_options, max_headers_kb);
  }

  static Http2SettingsTuple smallWindowHttp2Settings() {
    return std::make_tuple(CommonUtility::OptionsLimits::DEFAULT_HPACK_TABLE_SIZE,
                           CommonUtility::OptionsLimits::DEFAULT_MAX_CONCURRENT_STREAMS,
                           CommonUtility::OptionsLimits::MIN_INITIAL_STREAM_WINDOW_SIZE,
                           CommonUtility::OptionsLimits::MIN_INITIAL_CONNECTION_WINDOW_SIZE);
  }

  struct ClientCodecError : public std::runtime_error {
    ClientCodecError(Http::Status&& status)
        : std::runtime_error(std::string(status.message())), status_(std::move(status)) {}
    const char* what() const noexcept override { return status_.message().data(); }
    const Http::Status status_;
  };

  struct ServerCodecError : public std::runtime_error {
    ServerCodecError(Http::Status&& status)
        : std::runtime_error(std::string(status.message())), status_(std::move(status)) {}
    const char* what() const noexcept override { return status_.message().data(); }
    const Http::Status status_;
  };

  struct ConnectionWrapper {
    explicit ConnectionWrapper(ConnectionImpl* connection) : connection_(connection) {}

    // Drives dispatch, which involves processing incoming bytes and sending pending frames.
    void driveDispatch() {
      while (canDispatch()) {
        status_ = connection_->dispatch(buffer_);
      }
    }

    // Returns true if there are bytes to send or receive, and the connection is in good state.
    bool canDispatch() const {
      return (buffer_.length() > 0 || connection_->wantsToWrite()) && status_.ok();
    }

    bool dispatching_{};
    Buffer::OwnedImpl buffer_;
    ConnectionImpl* connection_{};
    Http::Status status_;
  };

  enum SettingsTupleIndex {
    HpackTableSize = 0,
    MaxConcurrentStreams,
    InitialStreamWindowSize,
    InitialConnectionWindowSize
  };

  Http2CodecImplTestFixture() = default;
  Http2CodecImplTestFixture(Http2SettingsTuple client_settings, Http2SettingsTuple server_settings,
                            Http2Impl http2_implementation)
      : client_settings_(client_settings), server_settings_(server_settings),
        http2_implementation_(http2_implementation) {
    // Make sure we explicitly test for stream flush timer creation.
    EXPECT_CALL(client_connection_.dispatcher_, createTimer_(_)).Times(0);
    EXPECT_CALL(server_connection_.dispatcher_, createTimer_(_)).Times(0);
  }
  virtual ~Http2CodecImplTestFixture() {
    client_connection_.dispatcher_.clearDeferredDeleteList();
    if (client_ != nullptr) {
      client_.reset();
      EXPECT_EQ(0, TestUtility::findGauge(client_stats_store_, "http2.streams_active")->value());
      EXPECT_EQ(0,
                TestUtility::findGauge(client_stats_store_, "http2.pending_send_bytes")->value());
    }
    server_connection_.dispatcher_.clearDeferredDeleteList();
    if (server_ != nullptr) {
      server_.reset();
      EXPECT_EQ(0, TestUtility::findGauge(server_stats_store_, "http2.streams_active")->value());
      EXPECT_EQ(0,
                TestUtility::findGauge(server_stats_store_, "http2.pending_send_bytes")->value());
    }

    // Ensure that tests driveToCompletion(). Some tests set `expect_buffered_data_on_teardown_` to
    // indicate that they purposefully leave buffered data.
    if (client_wrapper_ != nullptr && server_wrapper_ != nullptr) {
      if (expect_buffered_data_on_teardown_) {
        EXPECT_TRUE(client_wrapper_->buffer_.length() > 0 || server_wrapper_->buffer_.length() > 0);
      } else {
        EXPECT_EQ(client_wrapper_->buffer_.length(), 0);
        EXPECT_EQ(server_wrapper_->buffer_.length(), 0);
      }
    }
  }

  void setupHttp2Overrides() {
    switch (http2_implementation_) {
    case Http2Impl::Nghttp2:
      scoped_runtime_.mergeValues({{"envoy.reloadable_features.http2_use_oghttp2", "false"}});
      break;
    case Http2Impl::Oghttp2:
      scoped_runtime_.mergeValues({{"envoy.reloadable_features.http2_use_oghttp2", "true"}});
      break;
    }
  }

  static Status onConnBeginHeaders(ConnectionImpl* conn, int stream_id) {
    return conn->onBeginHeaders(stream_id);
  }

  virtual void initialize() {
    setupHttp2Overrides();
    http2OptionsFromTuple(client_http2_options_, client_settings_);
    http2OptionsFromTuple(server_http2_options_, server_settings_);
    client_ = std::make_unique<TestClientConnectionImpl>(
        client_connection_, client_callbacks_, *client_stats_store_.rootScope(),
        client_http2_options_, random_, max_request_headers_kb_, max_response_headers_count_,
        ProdNghttp2SessionFactory::get());
    client_wrapper_ = std::make_unique<ConnectionWrapper>(client_.get());
    server_ = std::make_unique<TestServerConnectionImpl>(
        server_connection_, server_callbacks_, *server_stats_store_.rootScope(),
        server_http2_options_, random_, max_request_headers_kb_, max_request_headers_count_,
        headers_with_underscores_action_, runtime_);
    server_wrapper_ = std::make_unique<ConnectionWrapper>(server_.get());
    createHeaderValidator();
    request_encoder_ = &client_->newStream(response_decoder_);
    setupDefaultMocks();
    driveToCompletion();

    EXPECT_CALL(server_callbacks_, newStream(_, _))
        .Times(AnyNumber())
        .WillRepeatedly([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
          response_encoder_ = &encoder;
          encoder.getStream().addCallbacks(server_stream_callbacks_);
          encoder.getStream().registerCodecEventCallbacks(&server_codec_event_callbacks_);
          encoder.getStream().setFlushTimeout(std::chrono::milliseconds(30000));
          request_decoder_.setResponseEncoder(response_encoder_);
          return request_decoder_;
        });
    EXPECT_CALL(server_codec_event_callbacks_, onCodecEncodeComplete())
        .Times(::testing::AnyNumber());

    ON_CALL(server_connection_.dispatcher_, trackedObjectStackIsEmpty())
        .WillByDefault(Return(true));
  }

  void setupRequestDecoderMock(MockRequestDecoder& request_decoder) {
    EXPECT_CALL(request_decoder, getRequestDecoderHandle()).WillRepeatedly([&request_decoder]() {
      auto handle = std::make_unique<NiceMock<MockRequestDecoderHandle>>();
      ON_CALL(*handle, get()).WillByDefault(Return(OptRef<RequestDecoder>(request_decoder)));
      return handle;
    });
  }

  void setupDefaultMocks() {
    ON_CALL(client_connection_, write(_, _))
        .WillByDefault([&](Buffer::Instance& data, bool) -> void {
          if (corrupt_metadata_frame_) {
            corruptMetadataFramePayload(data);
          }
          server_wrapper_->buffer_.add(data);
        });
    ON_CALL(server_connection_, write(_, _))
        .WillByDefault(
            [&](Buffer::Instance& data, bool) -> void { client_wrapper_->buffer_.add(data); });
    // Set to the small read size (reads are suggested to be 16k aligned).
    ON_CALL(server_connection_, bufferLimit()).WillByDefault(Return(16 * 1024));
    setupRequestDecoderMock(request_decoder_);
  }

  void http2OptionsFromTuple(envoy::config::core::v3::Http2ProtocolOptions& options,
                             const std::optional<const Http2SettingsTuple>& tp) {
    options.mutable_hpack_table_size()->set_value(
        (tp.has_value()) ? ::testing::get<SettingsTupleIndex::HpackTableSize>(*tp)
                         : CommonUtility::OptionsLimits::DEFAULT_HPACK_TABLE_SIZE);
    options.mutable_max_concurrent_streams()->set_value(
        (tp.has_value()) ? ::testing::get<SettingsTupleIndex::MaxConcurrentStreams>(*tp)
                         : CommonUtility::OptionsLimits::DEFAULT_MAX_CONCURRENT_STREAMS);
    options.mutable_initial_stream_window_size()->set_value(
        (tp.has_value()) ? ::testing::get<SettingsTupleIndex::InitialStreamWindowSize>(*tp)
                         : CommonUtility::OptionsLimits::DEFAULT_INITIAL_STREAM_WINDOW_SIZE);
    options.mutable_initial_connection_window_size()->set_value(
        (tp.has_value()) ? ::testing::get<SettingsTupleIndex::InitialConnectionWindowSize>(*tp)
                         : CommonUtility::OptionsLimits::DEFAULT_INITIAL_CONNECTION_WINDOW_SIZE);
    options.set_allow_metadata(allow_metadata_);
    options.mutable_override_stream_error_on_invalid_http_message()->set_value(
        stream_error_on_invalid_http_messaging_);
    options.mutable_max_outbound_frames()->set_value(max_outbound_frames_);
    options.mutable_max_outbound_control_frames()->set_value(max_outbound_control_frames_);
    options.mutable_max_consecutive_inbound_frames_with_empty_payload()->set_value(
        max_consecutive_inbound_frames_with_empty_payload_);
    options.mutable_max_inbound_priority_frames_per_stream()->set_value(
        max_inbound_priority_frames_per_stream_);
    options.mutable_max_inbound_window_update_frames_per_data_frame_sent()->set_value(
        max_inbound_window_update_frames_per_data_frame_sent_);
    if (glitch_threshold_ != 0) {
      options.mutable_glitch_threshold()->set_value(glitch_threshold_);
    }
  }

  // corruptMetadataFramePayload assumes data contains at least 10 bytes of the beginning of a
  // frame.
  void corruptMetadataFramePayload(Buffer::Instance& data) {
    const size_t length = data.length();
    const size_t corrupt_start = 10;
    if (length < corrupt_start || length > METADATA_MAX_PAYLOAD_SIZE) {
      ENVOY_LOG_MISC(error, "data size too big or too small");
      return;
    }
    corruptAtOffset(data, corrupt_start, 0xff);
  }

  void corruptAtOffset(Buffer::Instance& data, size_t index, char new_value) {
    if (data.length() == 0) {
      return;
    }
    reinterpret_cast<uint8_t*>(data.linearize(data.length()))[index % data.length()] = new_value;
  }

  void expectDetailsRequest(const absl::string_view details) {
    EXPECT_EQ(details, request_encoder_->getStream().responseDetails());
  }

  void expectDetailsResponse(const absl::string_view details) {
    EXPECT_EQ(details, response_encoder_->getStream().responseDetails());
  }

  template <typename T>
  uint32_t getStreamReceiveWindowLimit(std::unique_ptr<T>& connection, int32_t stream_id) {
    return connection->adapter()->GetStreamReceiveWindowLimit(stream_id);
  }

  template <typename T>
  uint32_t getStreamReceiveWindowSize(std::unique_ptr<T>& connection, int32_t stream_id) {
    return connection->adapter()->GetStreamReceiveWindowSize(stream_id);
  }

  template <typename T>
  uint32_t getStreamSendWindowSize(std::unique_ptr<T>& connection, int32_t stream_id) {
    return connection->adapter()->GetStreamSendWindowSize(stream_id);
  }

  template <typename T> uint32_t getSendWindowSize(std::unique_ptr<T>& connection) {
    return connection->adapter()->GetSendWindowSize();
  }

  template <typename T>
  void submitSettings(std::unique_ptr<T>& connection,
                      const std::list<std::pair<uint16_t, uint32_t>>& settings_values) {
    std::vector<http2::adapter::Http2Setting> settings;
    for (const auto& setting_pair : settings_values) {
      settings.push_back({setting_pair.first, setting_pair.second});
    }
    connection->adapter()->SubmitSettings(settings);
  }

  template <typename T> int getHpackEncoderDynamicTableSize(std::unique_ptr<T>& connection) {
    return connection->adapter()->GetHpackEncoderDynamicTableSize();
  }

  template <typename T> int getHpackDecoderDynamicTableSize(std::unique_ptr<T>& connection) {
    return connection->adapter()->GetHpackDecoderDynamicTableSize();
  }

  template <typename T> void submitPing(std::unique_ptr<T>& connection, uint32_t ping_id) {
    connection->adapter()->SubmitPing(ping_id);
  }

  void driveClient() { client_wrapper_->driveDispatch(); }
  void driveServer() { server_wrapper_->driveDispatch(); }

  void driveToCompletion() {
    while (client_wrapper_->canDispatch() || server_wrapper_->canDispatch()) {
      driveClient();
      driveServer();
    }
  }

  // Only safe to call when using the wrapped nghttp2 codec implementation.
  size_t getClientDataSourcesSize() {
    return reinterpret_cast<http2::adapter::NgHttp2Adapter&>(
               *client_wrapper_->connection_->adapter_)
        .sources_size();
  }

  // Only safe to call when using the wrapped nghttp2 codec implementation.
  size_t getServerDataSourcesSize() {
    return reinterpret_cast<http2::adapter::NgHttp2Adapter&>(
               *server_wrapper_->connection_->adapter_)
        .sources_size();
  }

  void createHeaderValidator() {
#ifdef ENVOY_ENABLE_UHV
    header_validator_config_.set_headers_with_underscores_action(
        static_cast<::envoy::extensions::http::header_validators::envoy_default::v3::
                        HeaderValidatorConfig::HeadersWithUnderscoresAction>(
            headers_with_underscores_action_));
    header_validator_ = std::make_unique<
        Extensions::Http::HeaderValidators::EnvoyDefault::ServerHttp2HeaderValidator>(
        header_validator_config_, Protocol::Http2, server_->http2CodecStats(),
        header_validator_config_overrides_);
    request_decoder_.setHeaderValidator(header_validator_.get());
#endif
  }

  NiceMock<Runtime::MockLoader> runtime_;
  TestScopedRuntime scoped_runtime_;
  std::optional<const Http2SettingsTuple> client_settings_;
  std::optional<const Http2SettingsTuple> server_settings_;
  Http2Impl http2_implementation_ = Http2Impl::Nghttp2;
  bool allow_metadata_ = false;
  bool stream_error_on_invalid_http_messaging_ = false;
  Stats::TestUtil::TestStore client_stats_store_;
  envoy::config::core::v3::Http2ProtocolOptions client_http2_options_;
  NiceMock<Network::MockConnection> client_connection_;
  MockConnectionCallbacks client_callbacks_;
  std::unique_ptr<TestClientConnectionImpl> client_;
  std::unique_ptr<ConnectionWrapper> client_wrapper_;
  Stats::TestUtil::TestStore server_stats_store_;
  envoy::config::core::v3::Http2ProtocolOptions server_http2_options_;
  NiceMock<Random::MockRandomGenerator> random_;
  NiceMock<Network::MockConnection> server_connection_;
  MockServerConnectionCallbacks server_callbacks_;
  std::unique_ptr<TestServerConnectionImpl> server_;
  std::unique_ptr<ConnectionWrapper> server_wrapper_;
  MockResponseDecoder response_decoder_;
  RequestEncoder* request_encoder_;
  MockRequestDecoderShimWithUhv request_decoder_;
  ResponseEncoder* response_encoder_{};
  MockStreamCallbacks server_stream_callbacks_;
  MockCodecEventCallbacks server_codec_event_callbacks_;
  // Corrupt a metadata frame payload.
  bool corrupt_metadata_frame_ = false;
  bool expect_buffered_data_on_teardown_ = false;

  uint32_t max_request_headers_kb_ = Http::DEFAULT_MAX_REQUEST_HEADERS_KB;
  uint32_t max_request_headers_count_ = Http::DEFAULT_MAX_HEADERS_COUNT;
  uint32_t max_response_headers_count_ = Http::DEFAULT_MAX_HEADERS_COUNT;
  uint32_t max_outbound_frames_ = CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES;
  uint32_t max_outbound_control_frames_ =
      CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_CONTROL_FRAMES;
  uint32_t max_consecutive_inbound_frames_with_empty_payload_ =
      CommonUtility::OptionsLimits::DEFAULT_MAX_CONSECUTIVE_INBOUND_FRAMES_WITH_EMPTY_PAYLOAD;
  uint32_t max_inbound_priority_frames_per_stream_ =
      CommonUtility::OptionsLimits::DEFAULT_MAX_INBOUND_PRIORITY_FRAMES_PER_STREAM;
  uint32_t max_inbound_window_update_frames_per_data_frame_sent_ =
      CommonUtility::OptionsLimits::DEFAULT_MAX_INBOUND_WINDOW_UPDATE_FRAMES_PER_DATA_FRAME_SENT;
  // Set on both the client and the server options when not 0.
  uint32_t glitch_threshold_ = 0;
  envoy::config::core::v3::HttpProtocolOptions::HeadersWithUnderscoresAction
      headers_with_underscores_action_{envoy::config::core::v3::HttpProtocolOptions::ALLOW};
  envoy::extensions::http::header_validators::envoy_default::v3::HeaderValidatorConfig
      header_validator_config_;
  ServerHeaderValidatorPtr header_validator_;
  Extensions::Http::HeaderValidators::EnvoyDefault::ConfigOverrides
      header_validator_config_overrides_;
};

class Http2CodecImplTest : public ::testing::TestWithParam<Http2SettingsTestParam>,
                           protected Http2CodecImplTestFixture {
public:
  Http2CodecImplTest()
      : Http2CodecImplTestFixture(::testing::get<0>(GetParam()), ::testing::get<1>(GetParam()),
                                  ::testing::get<2>(GetParam())) {}

protected:
  void priorityFlood() {
    initialize();

    TestRequestHeaderMapImpl request_headers;
    HttpTestUtility::addDefaultHeaders(request_headers);
    request_headers.setMethod("POST");
    EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
    EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
    driveToCompletion();

    // HTTP/2 codec adds 1 to the number of active streams when computing PRIORITY frames limit
    constexpr uint32_t max_allowed =
        2 * CommonUtility::OptionsLimits::DEFAULT_MAX_INBOUND_PRIORITY_FRAMES_PER_STREAM;
    for (uint32_t i = 0; i < max_allowed + 1; ++i) {
      client_->adapter()->SubmitPriorityForStream(1, 0, 10, false);
    }
  }

  void windowUpdateFlood() {
    initialize();

    TestRequestHeaderMapImpl request_headers;
    HttpTestUtility::addDefaultHeaders(request_headers);
    EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
    EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
    driveToCompletion();

    // Send one DATA frame back
    EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
    EXPECT_CALL(response_decoder_, decodeData(_, false));
    TestResponseHeaderMapImpl response_headers{{":status", "200"}};
    response_encoder_->encodeHeaders(response_headers, false);
    Buffer::OwnedImpl data("0");
    EXPECT_NO_THROW(response_encoder_->encodeData(data, false));
    driveToCompletion();

    // See the limit formula in the
    // `Envoy::Http::Http2::ProtocolConstraints::checkInboundFrameLimits()' method.
    constexpr uint32_t max_allowed =
        5 + 2 * (1 + CommonUtility::OptionsLimits::
                             DEFAULT_MAX_INBOUND_WINDOW_UPDATE_FRAMES_PER_DATA_FRAME_SENT *
                         1);
    for (uint32_t i = 0; i < max_allowed + 1; ++i) {
      client_->adapter()->SubmitWindowUpdate(1, 1);
    }
  }

  void emptyDataFlood(Buffer::OwnedImpl& data) {
    initialize();

    TestRequestHeaderMapImpl request_headers;
    HttpTestUtility::addDefaultHeaders(request_headers);
    request_headers.setMethod("POST");
    EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
    EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
    driveToCompletion();

    // HTTP/2 codec does not send empty DATA frames with no END_STREAM flag.
    // To make this work, send raw bytes representing empty DATA frames bypassing client codec.
    Http2Frame emptyDataFrame = Http2Frame::makeEmptyDataFrame(Http2Frame::makeClientStreamId(0));
    constexpr uint32_t max_allowed =
        CommonUtility::OptionsLimits::DEFAULT_MAX_CONSECUTIVE_INBOUND_FRAMES_WITH_EMPTY_PAYLOAD;
    for (uint32_t i = 0; i < max_allowed + 1; ++i) {
      data.add(emptyDataFrame.data(), emptyDataFrame.size());
    }
  }

  void setHeaderStringUnvalidated(HeaderString& header_string, absl::string_view value) {
    header_string.setCopyUnvalidatedForTestOnly(value);
  }

  bool skipForUhv() {
#ifdef ENVOY_ENABLE_UHV
    if (http2_implementation_ == Http2Impl::Oghttp2) {
      initialize();
      return true;
    }
#endif

    return false;
  }
};

TEST_P(Http2CodecImplTest, DisallowObsTextBehaviorDisallow) {
  if (skipForUhv() || http2_implementation_ != Http2Impl::Oghttp2) {
    return;
  }

  // With disallow_obs_text = true, the request is rejected.
  server_http2_options_.mutable_disallow_obs_text()->set_value(true);
  initialize();

  InSequence s;
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);

  HeaderString header_name;
  header_name.setCopy("custom-header");
  HeaderString header_value;
  setHeaderStringUnvalidated(header_value, "foo\x80");
  request_headers.addViaMove(std::move(header_name), std::move(header_value));

  // We don't expect onResetStream because the error might be detected before the stream is fully
  // established on the server.
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();
  EXPECT_THAT(server_wrapper_->status_, Not(IsOk()));
  // Drain the buffer as we expect a connection error and some data might be left.
  server_wrapper_->buffer_.drain(server_wrapper_->buffer_.length());
}

TEST_P(Http2CodecImplTest, DisallowObsTextBehaviorAllow) {
  if (skipForUhv() || http2_implementation_ != Http2Impl::Oghttp2) {
    return;
  }

  // With disallow_obs_text = false, the request is accepted.
  server_http2_options_.mutable_disallow_obs_text()->set_value(false);
  initialize();

  InSequence s;
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);

  HeaderString header_name;
  header_name.setCopy("custom-header");
  HeaderString header_value;
  setHeaderStringUnvalidated(header_value, "foo\x80");
  request_headers.addViaMove(std::move(header_name), std::move(header_value));

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();
  EXPECT_OK(server_wrapper_->status_);
}

TEST_P(Http2CodecImplTest, SimpleRequestResponse) {
  initialize();

  const StreamInfo::BytesMeterSharedPtr send_meter = request_encoder_->getStream().bytesMeter();
  EXPECT_EQ(send_meter->headerBytesSent(), 0);
  EXPECT_EQ(send_meter->decompressedHeaderBytesSent(), 0);
  EXPECT_EQ(send_meter->headerBytesReceived(), 0);
  EXPECT_EQ(send_meter->decompressedHeaderBytesReceived(), 0);

  InSequence s;
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  request_headers.setMethod("POST");

  // Encode request headers.
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));

  // Verify BytesMeter send-side metrics.
  EXPECT_GT(send_meter->headerBytesSent(), 0);
  EXPECT_GE(send_meter->decompressedHeaderBytesSent(), send_meter->headerBytesSent());

  // Queue request body.
  Buffer::OwnedImpl request_body(std::string(1024, 'a'));
  request_encoder_->encodeData(request_body, true);

  // Flush request body.
  EXPECT_CALL(request_decoder_, decodeData(_, true)).Times(AtLeast(1));
  driveToCompletion();

  // Verify BytesMeter receive-side metrics.
  EXPECT_GT(response_encoder_->getStream().bytesMeter()->headerBytesReceived(), 0);
  EXPECT_GE(response_encoder_->getStream().bytesMeter()->decompressedHeaderBytesReceived(),
            response_encoder_->getStream().bytesMeter()->headerBytesReceived());

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};

  // Encode response headers.
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  response_encoder_->encodeHeaders(response_headers, false);

  // Queue response body.
  Buffer::OwnedImpl response_body(std::string(1024, 'b'));
  response_encoder_->encodeData(response_body, true);

  // Flush response body.
  EXPECT_CALL(response_decoder_, decodeData(_, true)).Times(AtLeast(1));
  driveToCompletion();

  EXPECT_OK(client_wrapper_->status_);
  EXPECT_OK(server_wrapper_->status_);

  if (http2_implementation_ == Http2Impl::Nghttp2) {
    // Regression test for issue #19761.
    EXPECT_EQ(0, getClientDataSourcesSize());
    EXPECT_EQ(0, getServerDataSourcesSize());
  }
}

TEST_P(Http2CodecImplTest, ClientUnexpectedHeaders) {
  initialize();

  Http::Status status = Http2CodecImplTestFixture::onConnBeginHeaders(client_.get(), 3);
  EXPECT_THAT(status, HasStatusMessage(testing::HasSubstr("stream 3 is already gone")));
}

TEST_P(Http2CodecImplTest, ShutdownNotice) {
  initialize();
  EXPECT_EQ(std::nullopt, request_encoder_->http1StreamEncoderOptions());

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  ASSERT_EQ(0, server_stats_store_.counter("http2.goaway_sent").value());
  EXPECT_CALL(client_callbacks_, onGoAway(_));
  server_->shutdownNotice();
  server_->goAway();
  EXPECT_EQ(1, server_stats_store_.counter("http2.goaway_sent").value());

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, true));
  response_encoder_->encodeHeaders(response_headers, true);
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, ProtocolStreamId) {
  allow_metadata_ = true;
  initialize();

  std::vector<uint32_t> expected_stream_ids;
  uint32_t expected_stream_id = 1;
  for (int i = 0; i < 10; ++i) {
    RequestEncoder* request_encoder =
        i == 0 ? request_encoder_ : &client_->newStream(response_decoder_);
    TestRequestHeaderMapImpl request_headers;
    HttpTestUtility::addDefaultHeaders(request_headers);
    EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
    EXPECT_OK(request_encoder->encodeHeaders(request_headers, false));
    driveToCompletion();

    expected_stream_ids.insert(expected_stream_ids.begin(), expected_stream_id);
    EXPECT_THAT(request_encoder->getStream().codecStreamId(), Eq(expected_stream_id));
    EXPECT_THAT(getActiveStreamsIds(*client_), Eq(expected_stream_ids));
    EXPECT_THAT(getActiveStreamsIds(*server_), Eq(expected_stream_ids));
    expected_stream_id += 2;
  }
}

TEST_P(Http2CodecImplTest, ProtocolErrorForTest) {
  initialize();
  EXPECT_EQ(std::nullopt, request_encoder_->http1StreamEncoderOptions());

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  EXPECT_CALL(client_callbacks_, onGoAway(Http::GoAwayErrorCode::Other));

  // We have to dynamic cast because protocolErrorForTest() is intentionally not on the
  // Connection API.
  ServerConnectionImpl* raw_server = dynamic_cast<ServerConnectionImpl*>(server_.get());
  ASSERT(raw_server != nullptr);
  EXPECT_EQ(StatusCode::CodecProtocolError, getStatusCode(raw_server->protocolErrorForTest()));
  driveToCompletion();
}

// 100 response followed by 200 results in a [decode1xxHeaders, decodeHeaders] sequence.
TEST_P(Http2CodecImplTest, ContinueHeaders) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  TestResponseHeaderMapImpl continue_headers{{":status", "100"}};
  EXPECT_CALL(response_decoder_, decode1xxHeaders_(_));
  response_encoder_->encode1xxHeaders(continue_headers);
  driveToCompletion();

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, true));
  response_encoder_->encodeHeaders(response_headers, true);
  driveToCompletion();
};

// nghttp2 rejects trailers with :status.
TEST_P(Http2CodecImplTest, TrailerStatus) {
  if (skipForUhv()) {
    return;
  }

  expect_buffered_data_on_teardown_ = true;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  EXPECT_TRUE(Http2CodecImplTestFixture::slowContainsStreamId(1, *client_));
  EXPECT_FALSE(Http2CodecImplTestFixture::slowContainsStreamId(100, *client_));

  TestResponseHeaderMapImpl continue_headers{{":status", "100"}};
  EXPECT_CALL(response_decoder_, decode1xxHeaders_(_));
  response_encoder_->encode1xxHeaders(continue_headers);
  driveToCompletion();

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  response_encoder_->encodeHeaders(response_headers, false);
  driveToCompletion();

  // nghttp2 doesn't allow :status in trailers
  response_encoder_->encode1xxHeaders(continue_headers);
  driveToCompletion();
  EXPECT_THAT(client_wrapper_->status_, Not(IsOk()));
  EXPECT_TRUE(isCodecProtocolError(client_wrapper_->status_));
  EXPECT_EQ(1, client_stats_store_.counter("http2.rx_messaging_error").value());
};

// Multiple 100 responses are passed to the response encoder (who is responsible for coalescing).
TEST_P(Http2CodecImplTest, MultipleContinueHeaders) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  TestResponseHeaderMapImpl continue_headers{{":status", "100"}};
  EXPECT_CALL(response_decoder_, decode1xxHeaders_(_));
  response_encoder_->encode1xxHeaders(continue_headers);
  driveToCompletion();
  EXPECT_CALL(response_decoder_, decode1xxHeaders_(_));
  response_encoder_->encode1xxHeaders(continue_headers);
  driveToCompletion();

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, true));
  response_encoder_->encodeHeaders(response_headers, true);
  driveToCompletion();
};

// 105 headers etc. are passed to the response encoder (who is responsibly for deciding to
// upgrade, ignore, etc.).
TEST_P(Http2CodecImplTest, Unsupported1xxHeader) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  TestResponseHeaderMapImpl other_headers{{":status", "105"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  response_encoder_->encodeHeaders(other_headers, false);
  driveToCompletion();
};

// nghttp2 treats 101 inside an HTTP/2 stream as an invalid HTTP header field.
TEST_P(Http2CodecImplTest, Invalid101SwitchingProtocols) {
  if (skipForUhv()) {
    return;
  }

  expect_buffered_data_on_teardown_ = true;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  TestResponseHeaderMapImpl upgrade_headers{{":status", "101"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, _)).Times(0);
  response_encoder_->encodeHeaders(upgrade_headers, false);
  driveToCompletion();
  EXPECT_THAT(client_wrapper_->status_, Not(IsOk()));
  EXPECT_TRUE(isCodecProtocolError(client_wrapper_->status_));
  EXPECT_EQ(1, client_stats_store_.counter("http2.rx_messaging_error").value());
}

TEST_P(Http2CodecImplTest, InvalidContinueWithFin) {
  expect_buffered_data_on_teardown_ = true;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  TestResponseHeaderMapImpl continue_headers{{":status", "100"}};
  response_encoder_->encodeHeaders(continue_headers, true);
  driveToCompletion();
  EXPECT_THAT(client_wrapper_->status_, Not(IsOk()));
  EXPECT_TRUE(isCodecProtocolError(client_wrapper_->status_));
  EXPECT_EQ(1, client_stats_store_.counter("http2.rx_messaging_error").value());
}

TEST_P(Http2CodecImplTest, InvalidContinueWithFinAllowed) {
  stream_error_on_invalid_http_messaging_ = true;
  initialize();

  MockStreamCallbacks request_callbacks;
  request_encoder_->getStream().addCallbacks(request_callbacks);

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  EXPECT_CALL(request_callbacks, onResetStream(StreamResetReason::ProtocolError, _));
  TestResponseHeaderMapImpl continue_headers{{":status", "100"}};
  response_encoder_->encodeHeaders(continue_headers, true);
  driveToCompletion();
  EXPECT_OK(client_wrapper_->status_);

  EXPECT_EQ(1, client_stats_store_.counter("http2.rx_messaging_error").value());
  expectDetailsRequest("http2.violation.of.messaging.rule");
}

TEST_P(Http2CodecImplTest, CodecHasCorrectStreamErrorIfFalse) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  EXPECT_FALSE(response_encoder_->streamErrorOnInvalidHttpMessage());
}

TEST_P(Http2CodecImplTest, CodecHasCorrectStreamErrorIfTrue) {
  stream_error_on_invalid_http_messaging_ = true;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  EXPECT_TRUE(response_encoder_->streamErrorOnInvalidHttpMessage());
}

TEST_P(Http2CodecImplTest, InvalidRepeatContinue) {
  expect_buffered_data_on_teardown_ = true;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  TestResponseHeaderMapImpl continue_headers{{":status", "100"}};
  EXPECT_CALL(response_decoder_, decode1xxHeaders_(_));
  response_encoder_->encode1xxHeaders(continue_headers);
  driveToCompletion();

  response_encoder_->encodeHeaders(continue_headers, true);
  driveToCompletion();
  EXPECT_THAT(client_wrapper_->status_, Not(IsOk()));
  EXPECT_TRUE(isCodecProtocolError(client_wrapper_->status_));
  EXPECT_EQ(1, client_stats_store_.counter("http2.rx_messaging_error").value());
};

TEST_P(Http2CodecImplTest, InvalidRepeatContinueAllowed) {
  stream_error_on_invalid_http_messaging_ = true;
  initialize();

  MockStreamCallbacks request_callbacks;
  request_encoder_->getStream().addCallbacks(request_callbacks);

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  TestResponseHeaderMapImpl continue_headers{{":status", "100"}};
  EXPECT_CALL(response_decoder_, decode1xxHeaders_(_));
  response_encoder_->encode1xxHeaders(continue_headers);
  driveToCompletion();

  EXPECT_CALL(request_callbacks, onResetStream(StreamResetReason::ProtocolError, _));
  response_encoder_->encodeHeaders(continue_headers, true);
  driveToCompletion();
  EXPECT_OK(client_wrapper_->status_);

  EXPECT_EQ(1, client_stats_store_.counter("http2.rx_messaging_error").value());
  expectDetailsRequest("http2.violation.of.messaging.rule");
};

TEST_P(Http2CodecImplTest, Invalid204WithContentLength) {
  if (skipForUhv()) {
    return;
  }

  expect_buffered_data_on_teardown_ = true;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  TestResponseHeaderMapImpl response_headers{{":status", "204"}, {"content-length", "3"}};
  // What follows is a hack to get headers that should span into continuation frames. The default
  // maximum frame size is 16K. We will add 3,000 headers that will take us above this size and
  // not easily compress with HPACK. (I confirmed this generates 26,468 bytes of header data
  // which should contain a continuation.)
  for (unsigned i = 1; i < 3000; i++) {
    response_headers.addCopy(std::to_string(i), std::to_string(i));
  }

  response_encoder_->encodeHeaders(response_headers, false);
  if (http2_implementation_ == Http2Impl::Oghttp2) {
    driveToCompletion();
  } else {
    EXPECT_LOG_CONTAINS(
        "debug",
        "Invalid HTTP header field was received: frame type: 1, stream: 1, name: [content-length], "
        "value: [3]",
        driveToCompletion());
  }
  EXPECT_THAT(client_wrapper_->status_, Not(IsOk()));
  EXPECT_TRUE(isCodecProtocolError(client_wrapper_->status_));
  EXPECT_EQ(1, client_stats_store_.counter("http2.rx_messaging_error").value());
};

TEST_P(Http2CodecImplTest, Invalid204WithContentLengthAllowed) {
  if (skipForUhv()) {
    return;
  }

  stream_error_on_invalid_http_messaging_ = true;
  initialize();

  MockStreamCallbacks request_callbacks;
  request_encoder_->getStream().addCallbacks(request_callbacks);

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  TestResponseHeaderMapImpl response_headers{{":status", "204"}, {"content-length", "3"}};
  // What follows is a hack to get headers that should span into continuation frames. The default
  // maximum frame size is 16K. We will add 3,000 headers that will take us above this size and
  // not easily compress with HPACK. (I confirmed this generates 26,468 bytes of header data
  // which should contain a continuation.)
  for (int i = 1; i < 3000; i++) {
    response_headers.addCopy(std::to_string(i), std::to_string(i));
  }

  EXPECT_CALL(request_callbacks, onResetStream(StreamResetReason::ProtocolError, _));
  EXPECT_CALL(server_stream_callbacks_, onResetStream(StreamResetReason::ProtocolError, _));
  response_encoder_->encodeHeaders(response_headers, false);
  driveToCompletion();
  EXPECT_OK(client_wrapper_->status_);

  EXPECT_EQ(1, client_stats_store_.counter("http2.rx_messaging_error").value());
  expectDetailsRequest("http2.invalid.header.field");
};

TEST_P(Http2CodecImplTest, RefusedStreamReset) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  MockStreamCallbacks callbacks;
  request_encoder_->getStream().addCallbacks(callbacks);
  EXPECT_CALL(server_stream_callbacks_,
              onResetStream(StreamResetReason::LocalRefusedStreamReset, _));
  EXPECT_CALL(callbacks, onResetStream(StreamResetReason::RemoteRefusedStreamReset, _));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
  response_encoder_->getStream().resetStream(StreamResetReason::LocalRefusedStreamReset);
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, ResetBeforeHeadersSent) {
  initialize();

  EXPECT_EQ(1, TestUtility::findGauge(client_stats_store_, "http2.streams_active")->value());
  request_encoder_->getStream().resetStream(StreamResetReason::LocalReset);
  EXPECT_EQ(0, TestUtility::findGauge(client_stats_store_, "http2.streams_active")->value());
}

// A connection-level reset on an internal listener connection passes the connection's transport
// failure reason to client stream reset callbacks.
TEST_P(Http2CodecImplTest, InternalListenerConnectionResetReportsFailureReason) {
  initialize();
  client_connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::EnvoyInternalInstance>("internal_listener"));
  ON_CALL(client_connection_, transportFailureReason()).WillByDefault(Return("connection failure"));

  for (const auto reason :
       {StreamResetReason::ConnectionTermination, StreamResetReason::LocalConnectionFailure,
        StreamResetReason::RemoteConnectionFailure}) {
    MockResponseDecoder response_decoder;
    Http::RequestEncoder& request_encoder = client_->newStream(response_decoder);
    MockStreamCallbacks callbacks;
    request_encoder.getStream().addCallbacks(callbacks);
    EXPECT_CALL(callbacks, onResetStream(reason, "connection failure"));
    request_encoder.getStream().resetStream(reason);
  }
}

TEST_P(Http2CodecImplTest, InternalListenerStreamResetIgnoresFailureReason) {
  initialize();
  client_connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::EnvoyInternalInstance>("internal_listener"));
  ON_CALL(client_connection_, transportFailureReason()).WillByDefault(Return("connection failure"));

  MockStreamCallbacks callbacks;
  request_encoder_->getStream().addCallbacks(callbacks);
  EXPECT_CALL(callbacks, onResetStream(StreamResetReason::LocalReset, ""));
  request_encoder_->getStream().resetStream(StreamResetReason::LocalReset);
}

TEST_P(Http2CodecImplTest, NonInternalConnectionResetIgnoresFailureReason) {
  initialize();
  client_connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::Ipv4Instance>("127.0.0.1", 80));
  ON_CALL(client_connection_, transportFailureReason()).WillByDefault(Return("connection failure"));

  MockStreamCallbacks callbacks;
  request_encoder_->getStream().addCallbacks(callbacks);
  EXPECT_CALL(callbacks, onResetStream(StreamResetReason::ConnectionTermination, ""));
  request_encoder_->getStream().resetStream(StreamResetReason::ConnectionTermination);
}

TEST_P(Http2CodecImplTest, InternalListenerConnectionResetRuntimeGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.internal_listener_propagate_close_details", "false"}});
  initialize();
  client_connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::EnvoyInternalInstance>("internal_listener"));
  ON_CALL(client_connection_, transportFailureReason()).WillByDefault(Return("connection failure"));

  MockStreamCallbacks callbacks;
  request_encoder_->getStream().addCallbacks(callbacks);
  EXPECT_CALL(callbacks, onResetStream(StreamResetReason::ConnectionTermination, ""));
  request_encoder_->getStream().resetStream(StreamResetReason::ConnectionTermination);
}

// Server-side streams do not propagate transportFailureReason on reset, even over an internal
// listener connection.
TEST_P(Http2CodecImplTest, InternalListenerServerStreamResetIgnoresFailureReason) {
  initialize();
  server_connection_.stream_info_.downstream_connection_info_provider_->setRemoteAddress(
      std::make_shared<Network::Address::EnvoyInternalInstance>("internal_listener"));
  ON_CALL(server_connection_, transportFailureReason()).WillByDefault(Return("connection failure"));

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  EXPECT_CALL(server_stream_callbacks_,
              onResetStream(StreamResetReason::ConnectionTermination, ""));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
  response_encoder_->getStream().resetStream(StreamResetReason::ConnectionTermination);
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, InvalidHeadersFrameMissing) {
  initialize();
#ifdef ENVOY_ENABLE_UHV
  // The check for required headers is done by UHV. When UHV is enabled this test
  // is superseded by CodecClientTest.ResponseHeaderValidationFails and
  // DownstreamProtocolIntegrationTest.DownstreamRequestWithFaultyFilter tests.
  return;
#endif

  const auto status = request_encoder_->encodeHeaders(TestRequestHeaderMapImpl{}, true);
  driveToCompletion();

  EXPECT_THAT(status, HasStatusMessage(testing::HasSubstr("missing required")));
}

TEST_P(Http2CodecImplTest, VerifyHeaderMapMaxSizeLimits) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  TestRequestHeaderMapImpl expected_request_headers{
      {}, max_request_headers_kb_, max_request_headers_count_};
  HttpTestUtility::addDefaultHeaders(expected_request_headers);
  EXPECT_CALL(request_decoder_,
              decodeHeaders_(HeaderMapEqualWithMaxSize(&expected_request_headers), false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();
  EXPECT_CALL(request_decoder_, decodeData(_, false));
  Buffer::OwnedImpl hello("hello");
  request_encoder_->encodeData(hello, false);
  driveToCompletion();

  TestRequestTrailerMapImpl request_trailers{{"trailing", "header"}};
  TestRequestTrailerMapImpl expected_request_trailers{
      {{"trailing", "header"}}, max_request_headers_kb_, max_request_headers_count_};
  EXPECT_CALL(request_decoder_,
              decodeTrailers_(HeaderMapEqualWithMaxSize(&expected_request_trailers)));
  request_encoder_->encodeTrailers(request_trailers);
  driveToCompletion();

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  TestResponseHeaderMapImpl expected_response_headers{
      {{":status", "200"}}, max_request_headers_kb_, max_request_headers_count_};
  EXPECT_CALL(response_decoder_,
              decodeHeaders_(HeaderMapEqualWithMaxSize(&expected_response_headers), false));
  response_encoder_->encodeHeaders(response_headers, false);
  driveToCompletion();
  EXPECT_CALL(response_decoder_, decodeData(_, false));
  Buffer::OwnedImpl world("world");
  response_encoder_->encodeData(world, false);
  driveToCompletion();

  TestResponseTrailerMapImpl response_trailers{{"trailing", "header"}};
  TestResponseTrailerMapImpl expected_response_trailers{
      {{"trailing", "header"}}, max_request_headers_kb_, max_request_headers_count_};
  EXPECT_CALL(response_decoder_,
              decodeTrailers_(HeaderMapEqualWithMaxSize(&expected_response_trailers)));
  response_encoder_->encodeTrailers(response_trailers);
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, TrailingHeaders) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();
  EXPECT_CALL(request_decoder_, decodeData(_, false));
  Buffer::OwnedImpl hello("hello");
  request_encoder_->encodeData(hello, false);
  driveToCompletion();
  EXPECT_CALL(request_decoder_, decodeTrailers_(_));
  request_encoder_->encodeTrailers(TestRequestTrailerMapImpl{{"trailing", "header"}});
  driveToCompletion();

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  response_encoder_->encodeHeaders(response_headers, false);
  driveToCompletion();
  EXPECT_CALL(response_decoder_, decodeData(_, false));
  Buffer::OwnedImpl world("world");
  response_encoder_->encodeData(world, false);
  driveToCompletion();
  EXPECT_CALL(response_decoder_, decodeTrailers_(_));
  response_encoder_->encodeTrailers(TestResponseTrailerMapImpl{{"trailing", "header"}});
  driveToCompletion();
}

// When having empty trailers, codec submits empty buffer and end_stream instead.
TEST_P(Http2CodecImplTest, IgnoreTrailingEmptyHeaders) {
  initialize();

  Buffer::OwnedImpl empty_buffer;

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();
  EXPECT_CALL(request_decoder_, decodeData(_, false));
  Buffer::OwnedImpl hello("hello");
  request_encoder_->encodeData(hello, false);
  driveToCompletion();
  EXPECT_CALL(request_decoder_, decodeData(BufferEqual(&empty_buffer), true));
  request_encoder_->encodeTrailers(TestRequestTrailerMapImpl{});
  driveToCompletion();

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  response_encoder_->encodeHeaders(response_headers, false);
  driveToCompletion();
  EXPECT_CALL(response_decoder_, decodeData(_, false));
  Buffer::OwnedImpl world("world");
  response_encoder_->encodeData(world, false);
  driveToCompletion();
  EXPECT_CALL(response_decoder_, decodeData(BufferEqual(&empty_buffer), true));
  response_encoder_->encodeTrailers(TestResponseTrailerMapImpl{});
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, TrailingHeadersLargeClientBody) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  EXPECT_CALL(request_decoder_, decodeData(_, false)).Times(AtLeast(1));
  Buffer::OwnedImpl body(std::string(1024 * 512, 'a'));
  request_encoder_->encodeData(body, false);
  request_encoder_->encodeTrailers(TestRequestTrailerMapImpl{{"trailing", "header"}});
  // Only drive the client so we can make sure we don't get any window updates.
  driveClient();

  // Flush pending data.
  EXPECT_CALL(request_decoder_, decodeTrailers_(_));
  driveToCompletion();
  EXPECT_OK(server_wrapper_->status_);

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  response_encoder_->encodeHeaders(response_headers, false);
  driveToCompletion();
  EXPECT_CALL(response_decoder_, decodeData(_, false));
  Buffer::OwnedImpl world("world");
  response_encoder_->encodeData(world, false);
  driveToCompletion();
  EXPECT_CALL(response_decoder_, decodeTrailers_(_));
  response_encoder_->encodeTrailers(TestResponseTrailerMapImpl{{"trailing", "header"}});
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, SmallMetadataVecTest) {
  allow_metadata_ = true;
  initialize();

  // Generates a valid stream_id by sending a request header.
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  MetadataMapVector metadata_map_vector;
  const int size = 10;
  for (int i = 0; i < size; i++) {
    MetadataMap metadata_map = {
        {"header_key1", "header_value1"},
        {"header_key2", "header_value2"},
        {"header_key3", "header_value3"},
        {"header_key4", "header_value4"},
    };
    MetadataMapPtr metadata_map_ptr = std::make_unique<MetadataMap>(metadata_map);
    metadata_map_vector.push_back(std::move(metadata_map_ptr));
  }

  EXPECT_CALL(request_decoder_, decodeMetadata_(_)).Times(size);
  request_encoder_->encodeMetadata(metadata_map_vector);
  driveToCompletion();

  EXPECT_CALL(response_decoder_, decodeMetadata_(_)).Times(size);
  response_encoder_->encodeMetadata(metadata_map_vector);
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, LargeMetadataVecTest) {
  allow_metadata_ = true;
  initialize();

  // Generates a valid stream_id by sending a request header.
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  MetadataMapVector metadata_map_vector;
  const int size = 10;
  for (int i = 0; i < size; i++) {
    MetadataMap metadata_map = {
        {"header_key1", std::string(50 * 1024, 'a')},
    };
    MetadataMapPtr metadata_map_ptr = std::make_unique<MetadataMap>(metadata_map);
    metadata_map_vector.push_back(std::move(metadata_map_ptr));
  }

  EXPECT_CALL(request_decoder_, decodeMetadata_(_)).Times(size);
  request_encoder_->encodeMetadata(metadata_map_vector);
  driveToCompletion();

  EXPECT_CALL(response_decoder_, decodeMetadata_(_)).Times(size);
  response_encoder_->encodeMetadata(metadata_map_vector);
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, BadMetadataVecReceivedTest) {
  allow_metadata_ = true;
  expect_buffered_data_on_teardown_ = true;
  initialize();

  // Generates a valid stream_id by sending a request header.
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  MetadataMap metadata_map = {
      {"header_key1", "header_value1"},
      {"header_key2", "header_value2"},
      {"header_key3", "header_value3"},
      {"header_key4", "header_value4"},
  };
  MetadataMapPtr metadata_map_ptr = std::make_unique<MetadataMap>(metadata_map);
  MetadataMapVector metadata_map_vector;
  metadata_map_vector.push_back(std::move(metadata_map_ptr));

  corrupt_metadata_frame_ = true;
  request_encoder_->encodeMetadata(metadata_map_vector);
  driveToCompletion();
  // The error is detected by the server codec.
  EXPECT_THAT(server_wrapper_->status_, HasStatusMessage("The user callback function failed"));
  EXPECT_TRUE(isCodecProtocolError(server_wrapper_->status_));
}

// Encode response metadata while dispatching request data from the client, so
// that nghttp2 can't fill the metadata frames' payloads until dispatching
// is finished.
TEST_P(Http2CodecImplTest, EncodeMetadataWhileDispatchingTest) {
  allow_metadata_ = true;
  initialize();

  MetadataMapVector metadata_map_vector;
  const int size = 10;
  for (int i = 0; i < size; i++) {
    MetadataMap metadata_map = {
        {"header_key1", "header_value1"},
        {"header_key2", "header_value2"},
        {"header_key3", "header_value3"},
        {"header_key4", "header_value4"},
    };
    MetadataMapPtr metadata_map_ptr = std::make_unique<MetadataMap>(metadata_map);
    metadata_map_vector.push_back(std::move(metadata_map_ptr));
  }

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true)).WillOnce([&]() -> void {
    response_encoder_->encodeMetadata(metadata_map_vector);
  });
  EXPECT_CALL(response_decoder_, decodeMetadata_(_)).Times(size);
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();
}

// Verifies that metadata is not decoded after the stream ended.
TEST_P(Http2CodecImplTest, NoMetadataEndStreamTest) {
  allow_metadata_ = true;
  initialize();

  // Generates a valid stream_id by sending a request header, and end stream.
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  const MetadataMap metadata_map = {{"header_key1", "header_value1"}};
  MetadataMapPtr metadata_map_ptr = std::make_unique<MetadataMap>(metadata_map);
  MetadataMapVector metadata_map_vector;
  metadata_map_vector.push_back(std::move(metadata_map_ptr));

  // The metadata decoding will not be called after the stream has ended.
  EXPECT_CALL(request_decoder_, decodeMetadata_(_)).Times(0);
  request_encoder_->encodeMetadata(metadata_map_vector);
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, ConnectionMetadataIsSentToServer) {
  allow_metadata_ = true;
  initialize();
  MetadataMapVector metadata_vector;
  MetadataMap metadata_map = {{"key", "value"}};
  metadata_vector.emplace_back(std::make_unique<MetadataMap>(metadata_map));

  EXPECT_CALL(server_callbacks_, onMetadata(_))
      .Times(1)
      .WillOnce([&](MetadataMapPtr&& metadata_map_ptr) {
        EXPECT_EQ(metadata_map_ptr->size(), 1);
        EXPECT_EQ(metadata_map_ptr->at("key"), "value");
      });
  client_->encodeMetadata(metadata_vector);
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, ConnectionMetadataInterleavedWithStreamData) {
  allow_metadata_ = true;
  initialize();

  MetadataMapVector metadata_vector;
  MetadataMap metadata_map = {{"key", "value"}};
  metadata_vector.emplace_back(std::make_unique<MetadataMap>(metadata_map));

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true)).WillOnce([&]() {
    server_->encodeMetadata(metadata_vector);
  });
  EXPECT_CALL(client_callbacks_, onMetadata(_))
      .Times(1)
      .WillOnce([&](MetadataMapPtr&& metadata_map_ptr) {
        EXPECT_EQ(metadata_map_ptr->size(), 1);
        EXPECT_EQ(metadata_map_ptr->at("key"), "value");
      });

  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  EXPECT_CALL(server_callbacks_, onMetadata(_))
      .Times(1)
      .WillOnce([&](MetadataMapPtr&& metadata_map_ptr) {
        EXPECT_EQ(metadata_map_ptr->size(), 1);
        EXPECT_EQ(metadata_map_ptr->at("key"), "value");
      });
  client_->encodeMetadata(metadata_vector);
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, ConnectionMetadataExceedsMax) {
  allow_metadata_ = true;
  server_http2_options_.mutable_max_metadata_size()->set_value(10);
  expect_buffered_data_on_teardown_ = true;
  initialize();

  MetadataMapVector metadata_vector;
  MetadataMap metadata_map = {{"key", std::string(100, 'a')}};
  metadata_vector.emplace_back(std::make_unique<MetadataMap>(metadata_map));

  EXPECT_CALL(server_callbacks_, onMetadata(_)).Times(0);
  client_->encodeMetadata(metadata_vector);
  driveToCompletion();

  EXPECT_TRUE(isCodecProtocolError(server_wrapper_->status_));
}

TEST_P(Http2CodecImplTest, ConnectionMetadataMultipleMaps) {
  allow_metadata_ = true;
  initialize();

  size_t sz{5};
  MetadataMapVector metadata_vector;
  for (size_t i = 0; i < sz; i++) {
    MetadataMap metadata_map = {{"key", std::to_string(i)}};
    metadata_vector.emplace_back(std::make_unique<MetadataMap>(metadata_map));
  }

  size_t cur{0};
  EXPECT_CALL(server_callbacks_, onMetadata(_))
      .Times(sz)
      .WillRepeatedly([&](MetadataMapPtr&& metadata_map_ptr) {
        EXPECT_EQ(metadata_map_ptr->size(), 1);
        EXPECT_EQ(metadata_map_ptr->at("key"), std::to_string(cur++));
      });
  client_->encodeMetadata(metadata_vector);
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, ConnectionMetadataLargeVec) {
  allow_metadata_ = true;
  initialize();

  size_t sz{10};
  MetadataMapVector metadata_vector;
  for (size_t i = 0; i < sz; i++) {
    MetadataMap metadata_map = {{"key", std::string(50 * 1024, 'a')}};
    metadata_vector.emplace_back(std::make_unique<MetadataMap>(metadata_map));
  }

  EXPECT_CALL(server_callbacks_, onMetadata(_))
      .Times(sz)
      .WillRepeatedly([&](MetadataMapPtr&& metadata_map_ptr) {
        EXPECT_EQ(metadata_map_ptr->size(), 1);
        EXPECT_EQ(metadata_map_ptr->at("key"), std::string(50 * 1024, 'a'));
      });
  client_->encodeMetadata(metadata_vector);
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, ConnectionMetadataIsDroppedWhenNotAllowed) {
  allow_metadata_ = false;
  initialize();

  MetadataMapVector metadata_vector;
  MetadataMap metadata_map = {{"key", "value"}};
  metadata_vector.emplace_back(std::make_unique<MetadataMap>(metadata_map));

  EXPECT_LOG_CONTAINS("debug", "metadata not allowed on this connection",
                      client_->encodeMetadata(metadata_vector));
  driveToCompletion();
  EXPECT_EQ(client_stats_store_.counter("http2.metadata_dropped").value(), 1);
}

TEST_P(Http2CodecImplTest, ConnectionMetadataEmptyMapIsIgnored) {
  allow_metadata_ = true;
  initialize();

  const Http::MetadataMap empty_metadata_map;
  const Http2Frame empty_metadata_frame = Http2Frame::makeMetadataFrameFromMetadataMap(
      0, empty_metadata_map, Http2Frame::MetadataFlags::EndMetadata);
  Buffer::OwnedImpl buffer(std::string(empty_metadata_frame.begin(), empty_metadata_frame.end()));

  EXPECT_CALL(server_callbacks_, onMetadata(_)).Times(0);
  client_connection_.write(buffer, false);
  driveToCompletion();
  EXPECT_EQ(server_stats_store_.counter("http2.metadata_empty_frames").value(), 1);
}

// Validate the keepalive PINGs are sent and received correctly.
TEST_P(Http2CodecImplTest, ConnectionKeepalive) {
  expect_buffered_data_on_teardown_ = true;
  constexpr uint32_t interval_ms = 100;
  constexpr uint32_t timeout_ms = 200;
  client_http2_options_.mutable_connection_keepalive()->mutable_interval()->set_nanos(interval_ms *
                                                                                      1000 * 1000);
  client_http2_options_.mutable_connection_keepalive()->mutable_timeout()->set_nanos(timeout_ms *
                                                                                     1000 * 1000);
  client_http2_options_.mutable_connection_keepalive()->mutable_interval_jitter()->set_value(0);
  auto timeout_timer = new NiceMock<Event::MockTimer>(&client_connection_.dispatcher_);
  auto send_timer = new NiceMock<Event::MockTimer>(&client_connection_.dispatcher_);
  EXPECT_CALL(*timeout_timer, disableTimer());
  EXPECT_CALL(*send_timer, enableTimer(std::chrono::milliseconds(interval_ms), _));
  initialize();

  // Trigger sending a PING, and validate that an ACK is received based on the timeout timer
  // being disabled and the interval being re-enabled.
  EXPECT_CALL(*timeout_timer, enableTimer(std::chrono::milliseconds(timeout_ms), _));
  EXPECT_CALL(*timeout_timer, disableTimer()); // This indicates that an ACK was received.
  EXPECT_CALL(*send_timer, enableTimer(std::chrono::milliseconds(interval_ms), _));
  send_timer->invokeCallback();
  driveToCompletion();

  // Re-enable the timeout timer by sending a PING without allowing it to be received and acked.
  // Test that a timeout closes the connection.
  EXPECT_CALL(*timeout_timer, enableTimer(std::chrono::milliseconds(timeout_ms), _));
  EXPECT_CALL(*timeout_timer, disableTimer()).Times(0); // This indicates that no ACK was received.
  send_timer->invokeCallback();
  driveClient();
  EXPECT_CALL(client_connection_, close(Network::ConnectionCloseType::NoFlush, _));
  timeout_timer->invokeCallback();
}

// Verify that extending the timeout is performed when a frame is received.
TEST_P(Http2CodecImplTest, KeepaliveTimeoutDelay) {
  constexpr uint32_t interval_ms = 100;
  constexpr uint32_t timeout_ms = 200;
  client_http2_options_.mutable_connection_keepalive()->mutable_interval()->set_nanos(interval_ms *
                                                                                      1000 * 1000);
  client_http2_options_.mutable_connection_keepalive()->mutable_timeout()->set_nanos(timeout_ms *
                                                                                     1000 * 1000);
  client_http2_options_.mutable_connection_keepalive()->mutable_interval_jitter()->set_value(0);
  auto timeout_timer = new NiceMock<Event::MockTimer>(&client_connection_.dispatcher_);
  auto send_timer = new NiceMock<Event::MockTimer>(&client_connection_.dispatcher_);
  EXPECT_CALL(*timeout_timer, disableTimer());
  EXPECT_CALL(*send_timer, enableTimer(std::chrono::milliseconds(interval_ms), _));
  initialize();
  InSequence s;

  // Initiate a request.
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  // Now send a ping.
  EXPECT_CALL(*timeout_timer, enableTimer(std::chrono::milliseconds(timeout_ms), _));
  send_timer->invokeCallback();

  // Send the response and make sure the keepalive timeout is extended. After the response is
  // received the ACK will come in and reset.
  EXPECT_CALL(*timeout_timer, enableTimer(std::chrono::milliseconds(timeout_ms), _));
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, true));
  EXPECT_CALL(*timeout_timer, disableTimer()); // This indicates that an ACK was received.
  EXPECT_CALL(*send_timer, enableTimer(std::chrono::milliseconds(interval_ms), _));
  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  response_encoder_->encodeHeaders(response_headers, true);
  driveToCompletion();
}

// Validate that jitter is added as expected based on configuration.
TEST_P(Http2CodecImplTest, ConnectionKeepaliveJitter) {
  client_http2_options_.mutable_connection_keepalive()->mutable_interval()->set_seconds(1);
  client_http2_options_.mutable_connection_keepalive()->mutable_timeout()->set_seconds(1);
  client_http2_options_.mutable_connection_keepalive()->mutable_interval_jitter()->set_value(10);
  /*auto timeout_timer = */ new NiceMock<Event::MockTimer>(&client_connection_.dispatcher_);
  auto send_timer = new NiceMock<Event::MockTimer>(&client_connection_.dispatcher_);

  constexpr std::chrono::milliseconds min_expected(1000);
  constexpr std::chrono::milliseconds max_expected(1099); // 1000ms + 10%
  std::chrono::milliseconds min_observed(5000);
  std::chrono::milliseconds max_observed(0);
  EXPECT_CALL(*send_timer, enableTimer(_, _))
      .WillRepeatedly([&](const std::chrono::milliseconds& ms, const ScopeTrackedObject*) {
        send_timer->enabled_ = true;
        EXPECT_GE(ms, std::chrono::milliseconds(1000));
        EXPECT_LE(ms, std::chrono::milliseconds(1100));
        max_observed = std::max(max_observed, ms);
        min_observed = std::min(min_observed, ms);
      });
  initialize();
  ASSERT_TRUE(send_timer->enabled());

  for (uint64_t i = 0; i < 250; i++) {
    EXPECT_CALL(random_, random()).WillOnce(Return(i));
    ASSERT_TRUE(send_timer->enabled());
    send_timer->invokeCallback();
    driveToCompletion();
  }

  EXPECT_EQ(min_observed.count(), min_expected.count());
  EXPECT_EQ(max_observed.count(), max_expected.count());
}

TEST_P(Http2CodecImplTest, EarlyReset) {
  initialize();

  // Reset the stream before sending headers to make sure this corner case is handled.
  request_encoder_->getStream().resetStream(StreamResetReason::LocalReset);
}

TEST_P(Http2CodecImplTest, IdlePing) {
  client_http2_options_.mutable_connection_keepalive()
      ->mutable_connection_idle_interval()
      ->set_seconds(1);
  client_http2_options_.mutable_connection_keepalive()->mutable_timeout()->set_seconds(1);
  client_http2_options_.mutable_connection_keepalive()->mutable_interval_jitter()->set_value(10);
  auto timeout_timer = new NiceMock<Event::MockTimer>(&client_connection_.dispatcher_);

  initialize();

  // Given the initial stream is close to connection establishment, no ping is
  // sent.
  EXPECT_CALL(*timeout_timer, enableTimer(_, _)).Times(0);
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  // Advance time past 1s. This time the ping should be sent, and the timeout
  // alarm enabled.
  RequestEncoder* request_encoder2 = &client_->newStream(response_decoder_);
  client_connection_.dispatcher_.globalTimeSystem().advanceTimeAsyncImpl(std::chrono::seconds(2));
  EXPECT_CALL(*timeout_timer, enableTimer(_, _)).Times(0);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder2->encodeHeaders(request_headers, true));
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, DumpsStreamlessConnectionWithoutAllocatingMemory) {
  initialize();
  std::array<char, 2048> buffer;
  OutputBufferStream ostream{buffer.data(), buffer.size()};

  Memory::TestUtil::MemoryTest memory_test;
  server_->dumpState(ostream, 1);

  EXPECT_MEMORY_EQ(memory_test.consumedBytes(), 0);
  // Check the entire dump to ensure correct formating.
  // This test might be a little brittle because of this, and hence in the other
  // dump tests we focus on the particular substring of interest.
  EXPECT_THAT(ostream.contents(), StartsWith("  Http2::ConnectionImpl"));
  EXPECT_THAT(
      ostream.contents(),
      HasSubstr(
          "max_headers_kb_: 60, max_headers_count_: 100, "
          "per_stream_buffer_limit_: 16777216, allow_metadata_: 0, "
          "stream_error_on_invalid_http_messaging_: 0, is_outbound_flood_monitored_control_frame_: "
          "0, dispatching_: 0, raised_goaway_: 0, glitch_close_pending_: 0, "
          "glitch_close_last_stream_id_: 0, pending_deferred_reset_streams_.size(): 0\n"
          "  &protocol_constraints_: \n"
          "    ProtocolConstraints"));
  EXPECT_THAT(
      ostream.contents(),
      EndsWith("outbound_frames_: 0, max_outbound_frames_: 10000, "
               "outbound_control_frames_: 0, max_outbound_control_frames_: 1000, "
               "consecutive_inbound_frames_with_empty_payload_: 0, "
               "max_consecutive_inbound_frames_with_empty_payload_: 1, opened_streams_: 0, "
               "active_streams_: 0, inbound_priority_frames_: 0, "
               "max_inbound_priority_frames_per_stream_: 100, "
               "inbound_window_update_frames_: 1, outbound_data_frames_: 0, "
               "max_inbound_window_update_frames_per_data_frame_sent_: 10, glitch_score_: 0, "
               "glitch_threshold_: 0, glitch_drain_score_: 0, glitch_drain_sent_: 0, "
               "header_block_continuation_frames_: 0, header_block_length_: 0\n"
               "  Number of active streams: 0, current_stream_id_: null Dumping 0 Active Streams:\n"
               "  current_slice_: null\n"));
}

TEST_P(Http2CodecImplTest, ShouldDumpActiveStreamsWithoutAllocatingMemory) {
  initialize();
  MockStreamCallbacks callbacks;
  request_encoder_->getStream().addCallbacks(callbacks);

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  TestRequestHeaderMapImpl expected_headers;
  HttpTestUtility::addDefaultHeaders(expected_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, true));
  response_encoder_->encodeHeaders(response_headers, true);
  driveToCompletion();

  // Dump server
  {
    std::array<char, 2048> buffer;
    OutputBufferStream ostream{buffer.data(), buffer.size()};
    // Check no memory allocated.
    Memory::TestUtil::MemoryTest memory_test;
    server_->dumpState(ostream, 1);
    EXPECT_MEMORY_EQ(memory_test.consumedBytes(), 0);
    // Check contents for active stream, local_end_stream_, trailers to encode and header map.
    EXPECT_THAT(
        ostream.contents(),
        HasSubstr(
            "Number of active streams: 1, current_stream_id_: null Dumping 1 Active Streams:\n"
            "  stream: \n"
            "    ConnectionImpl::StreamImpl"));
    EXPECT_THAT(ostream.contents(), HasSubstr("local_end_stream_: 1"));
    EXPECT_THAT(ostream.contents(),
                HasSubstr("pending_trailers_to_encode_:     null\n"
                          "    absl::get<RequestHeaderMapSharedPtr>(headers_or_trailers_): \n"
                          "      ':scheme', 'http'\n"
                          "      ':method', 'GET'\n"
                          "      ':authority', 'host'\n"
                          "      ':path', '/'\n"
                          "  current_slice_: null"));
  }

  // Dump client
  {
    std::array<char, 2048> buffer;
    OutputBufferStream ostream{buffer.data(), buffer.size()};
    // Check no memory allocated.
    Memory::TestUtil::MemoryTest memory_test;
    client_->dumpState(ostream, 1);
    EXPECT_MEMORY_EQ(memory_test.consumedBytes(), 0);

    // Check contents for active stream, local_end_stream_, trailers to encode and header map.
    EXPECT_THAT(
        ostream.contents(),
        HasSubstr(
            "Number of active streams: 1, current_stream_id_: null Dumping 1 Active Streams:\n"
            "  stream: \n"
            "    ConnectionImpl::StreamImpl"));
    EXPECT_THAT(ostream.contents(), HasSubstr("local_end_stream_: 0"));
    EXPECT_THAT(ostream.contents(),
                HasSubstr("pending_trailers_to_encode_:     null\n"
                          "    absl::get<ResponseHeaderMapPtr>(headers_or_trailers_): \n"
                          "      ':status', '200'\n"
                          "  current_slice_: null"));
  }
}

TEST_P(Http2CodecImplTest, ShouldDumpCurrentSliceWithoutAllocatingMemory) {
  initialize();
  std::array<char, 2048> buffer;
  OutputBufferStream ostream{buffer.data(), buffer.size()};
  MockStreamCallbacks callbacks;
  request_encoder_->getStream().addCallbacks(callbacks);

  // Send headers
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  TestRequestHeaderMapImpl expected_headers;
  HttpTestUtility::addDefaultHeaders(expected_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  // Send data payload, dump buffer as decoding data
  EXPECT_CALL(request_decoder_, decodeData(_, false)).WillOnce([&](Buffer::Instance&, bool) {
    // dumpState here while we had a current slice of data. No Memory should be
    // allocated.
    Memory::TestUtil::MemoryTest memory_test;
    server_->dumpState(ostream, 1);
    EXPECT_MEMORY_EQ(memory_test.consumedBytes(), 0);
  });
  Buffer::OwnedImpl hello("hello envoy");
  request_encoder_->encodeData(hello, false);
  driveToCompletion();

  // Check contents for the current slice information
  {
    EXPECT_THAT(
        ostream.contents(),
        EndsWith(
            "current slice length: 20 contents: \"\\0\\0\\v\\0\\0\\0\\0\\0\x1hello envoy\"\n"));
  }
}

TEST_P(Http2CodecImplTest, ClientConnectionShouldDumpCorrespondingRequestWithoutAllocatingMemory) {
  initialize();
  // Replace the request_encoder to use the UpstreamToDownstream
  // as it would if we weren't using as many mocks.
  Router::MockUpstreamToDownstream upstream_to_downstream;
  request_encoder_ = &client_->newStream(upstream_to_downstream);

  std::array<char, 2048> buffer;
  OutputBufferStream ostream{buffer.data(), buffer.size()};
  MockStreamCallbacks callbacks;
  request_encoder_->getStream().addCallbacks(callbacks);

  // Send headers
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  TestRequestHeaderMapImpl expected_headers;
  HttpTestUtility::addDefaultHeaders(expected_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  // Prepare for state dump.
  EXPECT_CALL(upstream_to_downstream, dumpState(_, _));

  EXPECT_CALL(upstream_to_downstream, decodeHeaders(_, false)).WillOnce([&]() {
    // dumpState here while decodingHeaders in the client. This means we're
    // working on a particular stream, whose corresponding request, we'll dump.
    // No Memory should be allocated.
    Memory::TestUtil::MemoryTest memory_test;
    client_->dumpState(ostream, 1);
    EXPECT_MEMORY_EQ(memory_test.consumedBytes(), 0);
  });

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  response_encoder_->encodeHeaders(response_headers, false);
  driveToCompletion();

  // Check contents for the corresponding downstream request.
  EXPECT_THAT(
      ostream.contents(),
      HasSubstr("Number of active streams: 2, current_stream_id_: 1 Dumping current stream:\n"
                "  stream: \n"
                "    ConnectionImpl::StreamImpl"));
  EXPECT_THAT(ostream.contents(),
              HasSubstr("Dumping corresponding downstream request for upstream stream 1:\n"));
}

TEST_P(Http2CodecImplTest, ShouldRestoreCrashDumpInfoWhenHandlingDeferredProcessing) {
  // We must initialize before dtor, otherwise we'll touch uninitialized
  // members in dtor.
  initialize();

  std::array<char, 2048> buffer;
  OutputBufferStream ostream{buffer.data(), buffer.size()};

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  // Force the stream to buffer data at the receiving codec.
  server_->getStream(1)->readDisable(true);
  Buffer::OwnedImpl first_part(std::string(1024, 'a'));
  request_encoder_->encodeData(first_part, true);
  driveToCompletion();

  auto* process_buffered_data_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);
  EXPECT_FALSE(process_buffered_data_callback->enabled_);

  server_->getStream(1)->readDisable(false);
  EXPECT_TRUE(process_buffered_data_callback->enabled_);

  EXPECT_CALL(server_connection_.dispatcher_, pushTrackedObject(_))
      .WillOnce([&](const ScopeTrackedObject* tracked_object) {
        EXPECT_CALL(server_connection_, dumpState(_, _)).WillOnce([&](std::ostream& os, int) {
          os << "Network Connection info would be dumped...\n";
        });
        tracked_object->dumpState(ostream, 1);
      });
  EXPECT_CALL(request_decoder_, decodeData(_, true));

  process_buffered_data_callback->invokeCallback();

  // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
  EXPECT_THAT(ostream.contents(), HasSubstr("Http2::ConnectionImpl "));
  EXPECT_THAT(ostream.contents(),
              HasSubstr("Dumping current stream:\n  stream: \n    ConnectionImpl::StreamImpl"));
  EXPECT_THAT(ostream.contents(), HasSubstr("Network Connection info would be dumped..."));
}

TEST_P(Http2CodecImplTest, CodecClientEnvoyBugsIfCodecEventCallbacksSet) {
  initialize();

  EXPECT_ENVOY_BUG(request_encoder_->getStream().registerCodecEventCallbacks(nullptr),
                   "CodecEventCallbacks for HTTP2 client stream unimplemented.");
}

class Http2CodecImplDeferredResetTest : public Http2CodecImplTest {};

TEST_P(Http2CodecImplDeferredResetTest, NoDeferredResetForClientStreams) {
  initialize();

  InSequence s;

  MockStreamCallbacks client_stream_callbacks;
  request_encoder_->getStream().addCallbacks(client_stream_callbacks);

  // Encode headers, encode data and send reset stream from the call stack of decodeHeaders in
  // order to delay sendPendingFrames processing in those calls until the end of dispatch. The
  // call to resetStream goes down the regular reset path for client streams; the pending outbound
  // header and data for the reset stream are discarded immediately.
  EXPECT_CALL(request_decoder_, decodeData(_, _)).Times(0);
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveClient();

  // Dispatch server. We expect to see some data.
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false)).WillOnce([&]() -> void {
    TestResponseHeaderMapImpl response_headers{{":status", "200"}};
    response_encoder_->encodeHeaders(response_headers, false);
  });
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, _)).WillOnce([&]() -> void {
    Buffer::OwnedImpl body(std::string(1024 * 1024, 'a'));
    EXPECT_CALL(client_stream_callbacks, onAboveWriteBufferHighWatermark()).Times(AnyNumber());
    request_encoder_->encodeData(body, true);
    EXPECT_CALL(client_stream_callbacks, onResetStream(StreamResetReason::LocalReset, _));
    EXPECT_CALL(server_stream_callbacks_, onResetStream(StreamResetReason::RemoteReset, _));
    request_encoder_->getStream().resetStream(StreamResetReason::LocalReset);
  });

  EXPECT_NE(0, server_wrapper_->buffer_.length());
  driveToCompletion();
  EXPECT_OK(server_wrapper_->status_);
  EXPECT_EQ(0, server_wrapper_->buffer_.length());
}

TEST_P(Http2CodecImplDeferredResetTest, DeferredResetServerIfLocalEndStreamBeforeReset) {
  initialize();

  InSequence s;

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false)).WillOnce([&]() {
    // Encode headers, encode data and send reset stream from the call stack of decodeHeaders in
    // order to delay sendPendingFrames processing in those calls until the end of dispatch. The
    // delayed sendPendingFrames processing allows us to verify that resetStream calls go down the
    // deferred reset path if there are pending data frames with local end_stream set.
    TestResponseHeaderMapImpl response_headers{{":status", "200"}};
    response_encoder_->encodeHeaders(response_headers, false);
    Buffer::OwnedImpl body(std::string(32 * 1024, 'a'));
    EXPECT_CALL(server_stream_callbacks_, onAboveWriteBufferHighWatermark()).Times(AnyNumber());
    auto flush_timer = new Event::MockTimer();
    EXPECT_CALL(server_connection_.dispatcher_,
                createScaledTypedTimer_(Event::ScaledTimerType::HttpDownstreamStreamFlush, _))
        .WillOnce([flush_timer](Event::ScaledTimerType, Event::TimerCb cb) {
          flush_timer->callback_ = cb;
          return flush_timer;
        });
    EXPECT_CALL(*flush_timer, enableTimer(std::chrono::milliseconds(30000), _));
    response_encoder_->encodeData(body, true);
    EXPECT_CALL(server_stream_callbacks_, onResetStream(StreamResetReason::LocalReset, _));
    EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
    EXPECT_CALL(*flush_timer, disableTimer());
    response_encoder_->getStream().resetStream(StreamResetReason::LocalReset);
  });
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  // Drive the client once to send the headers to the server, and drive the server once to encode
  // the HEADERS, DATA, and RST_STREAM as described above.
  driveClient();
  driveServer();

  MockStreamCallbacks client_stream_callbacks;
  request_encoder_->getStream().addCallbacks(client_stream_callbacks);
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  EXPECT_CALL(response_decoder_, decodeData(_, false)).Times(AnyNumber());
  EXPECT_CALL(response_decoder_, decodeData(_, true));
  EXPECT_CALL(client_stream_callbacks, onResetStream(StreamResetReason::RemoteResetNoError, _));
  driveToCompletion();
  EXPECT_OK(client_wrapper_->status_);
}

// With `http2_deferred_reset_waits_for_end_stream` disabled, the deferred reset is sent as soon as
// the window is exhausted and the remaining data frames are dropped.
TEST_P(Http2CodecImplDeferredResetTest,
       LargeDataDeferredResetServerIfLocalEndStreamBeforeResetRuntimeDisabled) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.http2_deferred_reset_waits_for_end_stream", "false"}});
  initialize();

  InSequence s;

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false)).WillOnce([&]() {
    // Encode headers, encode data and send reset stream from the call stack of decodeHeaders in
    // order to delay sendPendingFrames processing in those calls until the end of dispatch. The
    // delayed sendPendingFrames processing allows us to verify that resetStream calls go down the
    // deferred reset path if there are pending data frames with local end_stream set.
    TestResponseHeaderMapImpl response_headers{{":status", "200"}};
    response_encoder_->encodeHeaders(response_headers, false);
    Buffer::OwnedImpl body(std::string(1024 * 1024, 'a'));
    EXPECT_CALL(server_stream_callbacks_, onAboveWriteBufferHighWatermark()).Times(AnyNumber());
    auto flush_timer = new Event::MockTimer();
    EXPECT_CALL(server_connection_.dispatcher_,
                createScaledTypedTimer_(Event::ScaledTimerType::HttpDownstreamStreamFlush, _))
        .WillOnce([flush_timer](Event::ScaledTimerType, Event::TimerCb cb) {
          flush_timer->callback_ = cb;
          return flush_timer;
        });
    EXPECT_CALL(*flush_timer, enableTimer(std::chrono::milliseconds(30000), _));
    response_encoder_->encodeData(body, true);
    EXPECT_CALL(server_stream_callbacks_, onResetStream(StreamResetReason::LocalReset, _));
    EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
    EXPECT_CALL(*flush_timer, disableTimer());
    response_encoder_->getStream().resetStream(StreamResetReason::LocalReset);
  });
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  // Drive the client once to send the headers to the server, and drive the server once to encode
  // the HEADERS, DATA, and RST_STREAM as described above.
  driveClient();
  driveServer();

  MockStreamCallbacks client_stream_callbacks;
  request_encoder_->getStream().addCallbacks(client_stream_callbacks);
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  EXPECT_CALL(response_decoder_, decodeData(_, false)).Times(AnyNumber());
  EXPECT_CALL(client_stream_callbacks, onResetStream(StreamResetReason::RemoteReset, _));
  driveToCompletion();
  EXPECT_OK(client_wrapper_->status_);
}

// The deferred reset waits until the data frames blocked by flow control have been sent, so the
// whole body reaches the client before the stream is reset with NO_ERROR.
TEST_P(Http2CodecImplDeferredResetTest, LargeDataDeferredResetServerIfLocalEndStreamBeforeReset) {
  initialize();

  const uint64_t body_size = 1024 * 1024;
  Event::MockTimer* flush_timer = nullptr;
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false)).WillOnce([&]() {
    TestResponseHeaderMapImpl response_headers{{":status", "200"}};
    response_encoder_->encodeHeaders(response_headers, false);
    Buffer::OwnedImpl body(std::string(body_size, 'a'));
    EXPECT_CALL(server_stream_callbacks_, onAboveWriteBufferHighWatermark()).Times(AnyNumber());
    EXPECT_CALL(server_stream_callbacks_, onBelowWriteBufferLowWatermark()).Times(AnyNumber());
    flush_timer = new Event::MockTimer();
    EXPECT_CALL(server_connection_.dispatcher_,
                createScaledTypedTimer_(Event::ScaledTimerType::HttpDownstreamStreamFlush, _))
        .WillOnce([flush_timer](Event::ScaledTimerType, Event::TimerCb cb) {
          flush_timer->callback_ = cb;
          return flush_timer;
        });
    EXPECT_CALL(*flush_timer, enableTimer(std::chrono::milliseconds(30000), _));
    response_encoder_->encodeData(body, true);
    EXPECT_CALL(server_stream_callbacks_, onResetStream(StreamResetReason::LocalReset, _));
    response_encoder_->getStream().resetStream(StreamResetReason::LocalReset);
  });
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveClient();
  driveServer();
  // The window is exhausted, so the reset is still pending.
  EXPECT_EQ(0, server_stats_store_.counter("http2.tx_reset").value());

  MockStreamCallbacks client_stream_callbacks;
  request_encoder_->getStream().addCallbacks(client_stream_callbacks);
  uint64_t received = 0;
  auto count_data = [&received](Buffer::Instance& data, bool) { received += data.length(); };
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  EXPECT_CALL(response_decoder_, decodeData(_, false))
      .Times(AnyNumber())
      .WillRepeatedly(count_data);
  EXPECT_CALL(response_decoder_, decodeData(_, true)).WillOnce(count_data);
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
  EXPECT_CALL(*flush_timer, disableTimer());
  EXPECT_CALL(client_stream_callbacks, onResetStream(StreamResetReason::RemoteResetNoError, _));
  driveToCompletion();
  EXPECT_OK(client_wrapper_->status_);
  EXPECT_EQ(body_size, received);
  EXPECT_EQ(1, server_stats_store_.counter("http2.tx_reset").value());
  EXPECT_EQ(0, server_stats_store_.counter("http2.tx_flush_timeout").value());
}

// A deferred reset that waits for window is still bounded by the stream flush timeout, which
// sends a single reset.
TEST_P(Http2CodecImplDeferredResetTest, LargeDataDeferredResetServerFlushTimeout) {
  initialize();

  MockStreamCallbacks client_stream_callbacks;
  request_encoder_->getStream().addCallbacks(client_stream_callbacks);
  auto flush_timer = new NiceMock<Event::MockTimer>();
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false)).WillOnce([&]() {
    TestResponseHeaderMapImpl response_headers{{":status", "200"}};
    response_encoder_->encodeHeaders(response_headers, false);
    Buffer::OwnedImpl body(std::string(1024 * 1024, 'a'));
    EXPECT_CALL(server_stream_callbacks_, onAboveWriteBufferHighWatermark()).Times(AnyNumber());
    EXPECT_CALL(server_connection_.dispatcher_,
                createScaledTypedTimer_(Event::ScaledTimerType::HttpDownstreamStreamFlush, _))
        .WillOnce([flush_timer](Event::ScaledTimerType, Event::TimerCb cb) {
          flush_timer->callback_ = cb;
          return flush_timer;
        });
    response_encoder_->encodeData(body, true);
    EXPECT_CALL(server_stream_callbacks_, onResetStream(StreamResetReason::LocalReset, _));
    response_encoder_->getStream().resetStream(StreamResetReason::LocalReset);
  });
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  // Drive the client only once after the server, so no WINDOW_UPDATE reaches the server.
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  EXPECT_CALL(response_decoder_, decodeData(_, false)).Times(AnyNumber());
  driveClient();
  driveServer();
  driveClient();
  EXPECT_EQ(0, server_stats_store_.counter("http2.tx_reset").value());

  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
  EXPECT_CALL(client_stream_callbacks, onResetStream(StreamResetReason::RemoteReset, _));
  flush_timer->invokeCallback();
  driveToCompletion();
  EXPECT_OK(client_wrapper_->status_);
  EXPECT_EQ(1, server_stats_store_.counter("http2.tx_reset").value());
  EXPECT_EQ(1, server_stats_store_.counter("http2.tx_flush_timeout").value());
}

// Same as above, but the stream ends with empty trailers while the body waits for window.
TEST_P(Http2CodecImplDeferredResetTest, LargeDataEmptyTrailersDeferredResetServerFlushTimeout) {
  initialize();

  MockStreamCallbacks client_stream_callbacks;
  request_encoder_->getStream().addCallbacks(client_stream_callbacks);
  auto flush_timer = new NiceMock<Event::MockTimer>();
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false)).WillOnce([&]() {
    TestResponseHeaderMapImpl response_headers{{":status", "200"}};
    response_encoder_->encodeHeaders(response_headers, false);
    Buffer::OwnedImpl body(std::string(1024 * 1024, 'a'));
    EXPECT_CALL(server_stream_callbacks_, onAboveWriteBufferHighWatermark()).Times(AnyNumber());
    response_encoder_->encodeData(body, false);
    EXPECT_CALL(server_connection_.dispatcher_,
                createScaledTypedTimer_(Event::ScaledTimerType::HttpDownstreamStreamFlush, _))
        .WillOnce([flush_timer](Event::ScaledTimerType, Event::TimerCb cb) {
          flush_timer->callback_ = cb;
          return flush_timer;
        });
    response_encoder_->encodeTrailers(TestResponseTrailerMapImpl{});
    EXPECT_CALL(server_stream_callbacks_, onResetStream(StreamResetReason::LocalReset, _));
    response_encoder_->getStream().resetStream(StreamResetReason::LocalReset);
  });
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  EXPECT_CALL(response_decoder_, decodeData(_, false)).Times(AnyNumber());
  driveClient();
  driveServer();
  driveClient();
  EXPECT_EQ(0, server_stats_store_.counter("http2.tx_reset").value());

  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
  EXPECT_CALL(client_stream_callbacks, onResetStream(StreamResetReason::RemoteReset, _));
  flush_timer->invokeCallback();
  driveToCompletion();
  EXPECT_OK(client_wrapper_->status_);
  EXPECT_EQ(1, server_stats_store_.counter("http2.tx_reset").value());
  EXPECT_EQ(1, server_stats_store_.counter("http2.tx_flush_timeout").value());
}

// With `http2_deferred_reset_waits_for_end_stream` disabled, empty trailers do not arm the flush
// timer.
TEST_P(Http2CodecImplDeferredResetTest, LargeDataEmptyTrailersNoFlushTimerWithoutWaitForEndStream) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.http2_deferred_reset_waits_for_end_stream", "false"}});
  initialize();

  EXPECT_CALL(server_connection_.dispatcher_,
              createScaledTypedTimer_(Event::ScaledTimerType::HttpDownstreamStreamFlush, _))
      .Times(0);
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false)).WillOnce([&]() {
    TestResponseHeaderMapImpl response_headers{{":status", "200"}};
    response_encoder_->encodeHeaders(response_headers, false);
    Buffer::OwnedImpl body(std::string(1024 * 1024, 'a'));
    EXPECT_CALL(server_stream_callbacks_, onAboveWriteBufferHighWatermark()).Times(AnyNumber());
    EXPECT_CALL(server_stream_callbacks_, onBelowWriteBufferLowWatermark()).Times(AnyNumber());
    response_encoder_->encodeData(body, false);
    response_encoder_->encodeTrailers(TestResponseTrailerMapImpl{});
  });
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  EXPECT_CALL(response_decoder_, decodeData(_, false)).Times(AnyNumber());
  EXPECT_CALL(response_decoder_, decodeData(_, true));
  driveToCompletion();
}

TEST_P(Http2CodecImplDeferredResetTest, NoDeferredResetServerIfResetBeforeLocalEndStream) {
  initialize();

  InSequence s;

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false)).WillOnce([&]() {
    // Encode headers, encode data and send reset stream from the call stack of decodeHeaders in
    // order to delay sendPendingFrames processing in those calls until the end of dispatch. The
    // call to resetStream goes down the regular reset path since local end_stream is not set; the
    // pending outbound header and data for the reset stream are discarded immediately.
    TestResponseHeaderMapImpl response_headers{{":status", "200"}};
    response_encoder_->encodeHeaders(response_headers, false);
    Buffer::OwnedImpl body(std::string(1024 * 1024, 'a'));
    EXPECT_CALL(server_stream_callbacks_, onAboveWriteBufferHighWatermark()).Times(AnyNumber());
    response_encoder_->encodeData(body, false);
    EXPECT_CALL(server_stream_callbacks_, onResetStream(StreamResetReason::LocalReset, _));
    EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
    response_encoder_->getStream().resetStream(StreamResetReason::LocalReset);
  });
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  // Drive the client once to send the headers to the server, and drive the server once to encode
  // the HEADERS, DATA, and RST_STREAM as described above.
  driveClient();
  driveServer();

  MockStreamCallbacks client_stream_callbacks;
  request_encoder_->getStream().addCallbacks(client_stream_callbacks);
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, _)).Times(0);
  EXPECT_CALL(response_decoder_, decodeData(_, _)).Times(0);
  EXPECT_CALL(client_stream_callbacks, onResetStream(StreamResetReason::RemoteReset, _));
  driveToCompletion();
  EXPECT_OK(client_wrapper_->status_);
}

// Uses a large connection window, so that a stream whose window the client does not open cannot
// block the other streams.
class Http2CodecImplDeferredResetMultiStreamTest : public Http2CodecImplTest {};

// Two streams wait for a deferred reset. The client opens the window of the first stream only, so
// only the first stream sends END_STREAM and is reset.
TEST_P(Http2CodecImplDeferredResetMultiStreamTest, OnlyStreamWithEndStreamSentIsReset) {
  scoped_runtime_.mergeValues(
      {{"envoy.reloadable_features.http2_deferred_reset_waits_for_end_stream", "true"}});
  initialize();
  EXPECT_CALL(server_connection_.dispatcher_,
              createScaledTypedTimer_(Event::ScaledTimerType::HttpDownstreamStreamFlush, _))
      .Times(2)
      .WillRepeatedly(
          [](Event::ScaledTimerType, Event::TimerCb) { return new NiceMock<Event::MockTimer>(); });

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();
  ResponseEncoder* response_encoder1 = response_encoder_;

  MockResponseDecoder response_decoder2;
  RequestEncoder* request_encoder2 = &client_->newStream(response_decoder2);
  ResponseEncoder* response_encoder2 = nullptr;
  MockStreamCallbacks server_stream_callbacks2;
  NiceMock<MockCodecEventCallbacks> server_codec_event_callbacks2;
  MockRequestDecoder request_decoder2;
  setupRequestDecoderMock(request_decoder2);
  EXPECT_CALL(server_callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder2 = &encoder;
        encoder.getStream().addCallbacks(server_stream_callbacks2);
        encoder.getStream().registerCodecEventCallbacks(&server_codec_event_callbacks2);
        encoder.getStream().setFlushTimeout(std::chrono::milliseconds(30000));
        return request_decoder2;
      });
  EXPECT_CALL(request_decoder2, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder2->encodeHeaders(request_headers, false));
  driveToCompletion();
  ASSERT_NE(nullptr, response_encoder2);

  // The client does not consume the data of the second stream, so it sends no WINDOW_UPDATE for
  // that stream.
  request_encoder2->getStream().readDisable(true);

  MockStreamCallbacks client_stream_callbacks1;
  request_encoder_->getStream().addCallbacks(client_stream_callbacks1);
  MockStreamCallbacks client_stream_callbacks2;
  request_encoder2->getStream().addCallbacks(client_stream_callbacks2);

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  for (auto [response_encoder, server_stream_callbacks] :
       {std::pair<ResponseEncoder*, MockStreamCallbacks*>{response_encoder1,
                                                          &server_stream_callbacks_},
        std::pair<ResponseEncoder*, MockStreamCallbacks*>{response_encoder2,
                                                          &server_stream_callbacks2}}) {
    response_encoder->encodeHeaders(response_headers, false);
    EXPECT_CALL(*server_stream_callbacks, onAboveWriteBufferHighWatermark()).Times(AnyNumber());
    Buffer::OwnedImpl body(std::string(1024 * 1024, 'a'));
    response_encoder->encodeData(body, true);
    EXPECT_CALL(*server_stream_callbacks, onResetStream(StreamResetReason::LocalReset, _));
    response_encoder->getStream().resetStream(StreamResetReason::LocalReset);
  }

  uint64_t received1 = 0;
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  EXPECT_CALL(response_decoder_, decodeData(_, _))
      .WillRepeatedly([&](Buffer::Instance& data, bool) { received1 += data.length(); });
  EXPECT_CALL(client_stream_callbacks1, onResetStream(StreamResetReason::RemoteResetNoError, _));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
  EXPECT_CALL(response_decoder2, decodeHeaders_(_, false)).Times(AnyNumber());
  EXPECT_CALL(response_decoder2, decodeData(_, false)).Times(AnyNumber());
  EXPECT_CALL(response_decoder2, decodeData(_, true)).Times(0);
  EXPECT_CALL(client_stream_callbacks2, onResetStream(_, _)).Times(0);
  driveToCompletion();
  EXPECT_EQ(1024 * 1024, received1);
  EXPECT_EQ(1, server_stats_store_.counter("http2.tx_reset").value());
  EXPECT_FALSE(server_->getStream(3)->local_end_stream_sent_);
  testing::Mock::VerifyAndClearExpectations(&response_decoder2);
  testing::Mock::VerifyAndClearExpectations(&client_stream_callbacks2);

  // The client opens the window of the second stream. That stream completes and is reset.
  uint64_t received2 = 0;
  EXPECT_CALL(response_decoder2, decodeData(_, _))
      .WillRepeatedly([&](Buffer::Instance& data, bool) { received2 += data.length(); });
  // The stream owns the callback and frees it when it closes after the reset.
  bool stream2_reset = false;
  EXPECT_CALL(client_stream_callbacks2, onResetStream(StreamResetReason::RemoteResetNoError, _))
      .WillOnce(Assign(&stream2_reset, true));
  ON_CALL(client_connection_.dispatcher_, trackedObjectStackIsEmpty()).WillByDefault(Return(true));
  auto* process_buffered_data_callback =
      new NiceMock<Event::MockSchedulableCallback>(&client_connection_.dispatcher_);
  request_encoder2->getStream().readDisable(false);
  while (!stream2_reset && process_buffered_data_callback->enabled_) {
    process_buffered_data_callback->invokeCallback();
    driveToCompletion();
  }
  EXPECT_EQ(1024 * 1024, received2);
  EXPECT_EQ(2, server_stats_store_.counter("http2.tx_reset").value());
  EXPECT_OK(client_wrapper_->status_);
}

class Http2CodecImplFlowControlTest : public Http2CodecImplTest {};

// Back up the pending_sent_data_ buffer in the client connection and make sure the watermarks fire
// as expected.
//
// This also tests the readDisable logic in StreamImpl, verifying that h2 bytes are consumed
// when the stream has readDisable(true) called.
TEST_P(Http2CodecImplFlowControlTest, TestFlowControlInPendingSendData) {
  initialize();
  MockStreamCallbacks callbacks;
  request_encoder_->getStream().addCallbacks(callbacks);

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  TestRequestHeaderMapImpl expected_headers;
  HttpTestUtility::addDefaultHeaders(expected_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  // Force the server stream to be read disabled. This will cause it to stop sending window
  // updates to the client.
  server_->getStream(1)->readDisable(true);
  EXPECT_EQ(1, TestUtility::findGauge(client_stats_store_, "http2.streams_active")->value());
  EXPECT_EQ(1, TestUtility::findGauge(server_stats_store_, "http2.streams_active")->value());

  uint32_t initial_stream_window = getStreamReceiveWindowLimit(client_, 1);
  // If this limit is changed, this test will fail due to the initial large writes being divided
  // into more than 4 frames. Fast fail here with this explanatory comment.
  ASSERT_EQ(65535, initial_stream_window);
  // Make sure the limits were configured properly in test set up.
  EXPECT_EQ(initial_stream_window, server_->getStream(1)->bufferLimit());
  EXPECT_EQ(initial_stream_window, client_->getStream(1)->bufferLimit());

  // One large write gets broken into smaller frames.
  EXPECT_CALL(request_decoder_, decodeData(_, false)).Times(AnyNumber());
  Buffer::OwnedImpl long_data(std::string(initial_stream_window, 'a'));
  request_encoder_->encodeData(long_data, false);
  driveToCompletion();

  // Verify that the window is full. The client will not send more data to the server for this
  // stream.
  EXPECT_EQ(0, getStreamReceiveWindowSize(server_, 1));
  EXPECT_EQ(0, getStreamSendWindowSize(client_, 1));
  EXPECT_EQ(initial_stream_window, server_->getStream(1)->unconsumed_bytes_);

  // Now that the flow control window is full, further data causes the send buffer to back up.
  Buffer::OwnedImpl more_long_data(std::string(initial_stream_window, 'a'));
  request_encoder_->encodeData(more_long_data, false);
  driveToCompletion();
  EXPECT_EQ(initial_stream_window, client_->getStream(1)->pending_send_data_->length());
  EXPECT_EQ(initial_stream_window,
            TestUtility::findGauge(client_stats_store_, "http2.pending_send_bytes")->value());
  EXPECT_EQ(initial_stream_window, server_->getStream(1)->unconsumed_bytes_);

  // If we go over the limit, the stream callbacks should fire.
  EXPECT_CALL(callbacks, onAboveWriteBufferHighWatermark());
  Buffer::OwnedImpl last_byte("!");
  request_encoder_->encodeData(last_byte, false);
  driveToCompletion();
  EXPECT_EQ(initial_stream_window + 1, client_->getStream(1)->pending_send_data_->length());
  EXPECT_EQ(initial_stream_window + 1,
            TestUtility::findGauge(client_stats_store_, "http2.pending_send_bytes")->value());

  // Now create a second stream on the connection.
  MockResponseDecoder response_decoder2;
  RequestEncoder* request_encoder2 = &client_->newStream(response_decoder_);
  StreamEncoder* response_encoder2;
  MockStreamCallbacks server_stream_callbacks2;
  MockRequestDecoder request_decoder2;
  setupRequestDecoderMock(request_decoder2);
  // When the server stream is created it should check the status of the
  // underlying connection. Pretend it is overrun.
  EXPECT_CALL(server_connection_, aboveHighWatermark()).WillOnce(Return(true));
  EXPECT_CALL(server_stream_callbacks2, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(server_callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder2 = &encoder;
        encoder.getStream().addCallbacks(server_stream_callbacks2);
        return request_decoder2;
      });
  EXPECT_CALL(request_decoder2, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder2->encodeHeaders(request_headers, false));
  driveToCompletion();

  // Add the stream callbacks belatedly. On creation the stream should have
  // been noticed that the connection was backed up. Any new subscriber to
  // stream callbacks should get a callback when they addCallbacks.
  MockStreamCallbacks callbacks2;
  EXPECT_CALL(callbacks2, onAboveWriteBufferHighWatermark());
  request_encoder_->getStream().addCallbacks(callbacks2);

  // Add a third callback to make testing removal mid-watermark call below more interesting.
  MockStreamCallbacks callbacks3;
  EXPECT_CALL(callbacks3, onAboveWriteBufferHighWatermark());
  request_encoder_->getStream().addCallbacks(callbacks3);

  // Now unblock the server's stream. This will cause the bytes to be consumed, flow control
  // updates to be sent, and the client to flush all queued data.
  // For bonus corner case coverage, remove callback2 in the middle of runLowWatermarkCallbacks()
  // and ensure it is not called.
  NiceMock<Event::MockSchedulableCallback>* process_buffered_data_callback{nullptr};
  process_buffered_data_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);

  EXPECT_CALL(callbacks, onBelowWriteBufferLowWatermark()).WillOnce([&]() -> void {
    request_encoder_->getStream().removeCallbacks(callbacks2);
  });
  EXPECT_CALL(callbacks2, onBelowWriteBufferLowWatermark()).Times(0);
  EXPECT_CALL(callbacks3, onBelowWriteBufferLowWatermark());

  // NOLINTNEXTLINE(clang-analyzer-core.NullDereference)
  EXPECT_FALSE(process_buffered_data_callback->enabled_);

  server_->getStream(1)->readDisable(false);
  driveToCompletion();

  // Drain queued data for us to process, we should have over a window worth
  // of data.
  ASSERT(process_buffered_data_callback != nullptr);
  EXPECT_TRUE(process_buffered_data_callback->enabled());
  while (process_buffered_data_callback->enabled()) {
    process_buffered_data_callback->invokeCallback();
  }
  // Allow client to send last bit of data that was pending.
  driveToCompletion();

  EXPECT_EQ(0, client_->getStream(1)->pending_send_data_->length());
  EXPECT_EQ(0, TestUtility::findGauge(client_stats_store_, "http2.pending_send_bytes")->value());
  // The extra 1 byte sent won't trigger another window update, so the final window should be the
  // initial window minus the last 1 byte flush from the client to server.
  EXPECT_EQ(initial_stream_window - 1, getStreamReceiveWindowSize(server_, 1));
  EXPECT_EQ(initial_stream_window - 1, getStreamSendWindowSize(client_, 1));
}

// Set up the same asTestFlowControlInPendingSendData, but tears the stream down with an early reset
// once the flow control window is full up.
TEST_P(Http2CodecImplFlowControlTest, EarlyResetRestoresWindow) {
  initialize();
  MockStreamCallbacks callbacks;
  request_encoder_->getStream().addCallbacks(callbacks);

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  TestRequestHeaderMapImpl expected_headers;
  HttpTestUtility::addDefaultHeaders(expected_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  // Force the server stream to be read disabled. This will cause it to stop sending window
  // updates to the client.
  server_->getStream(1)->readDisable(true);

  uint32_t initial_stream_window = getStreamReceiveWindowLimit(client_, 1);
  uint32_t initial_connection_window = getSendWindowSize(client_);
  // If this limit is changed, this test will fail due to the initial large writes being divided
  // into more than 4 frames. Fast fail here with this explanatory comment.
  ASSERT_EQ(65535, initial_stream_window);
  // One large write may get broken into smaller frames.
  EXPECT_CALL(request_decoder_, decodeData(_, false)).Times(AnyNumber());
  Buffer::OwnedImpl long_data(std::string(initial_stream_window, 'a'));
  // The one giant write will cause the buffer to go over the limit, then drain and go back under
  // the limit.
  request_encoder_->encodeData(long_data, false);
  driveToCompletion();

  // Verify that the window is full. The client will not send more data to the server for this
  // stream.
  EXPECT_EQ(0, getStreamReceiveWindowSize(server_, 1));
  EXPECT_EQ(0, getStreamSendWindowSize(client_, 1));
  EXPECT_EQ(initial_stream_window, server_->getStream(1)->unconsumed_bytes_);
  EXPECT_GT(initial_connection_window, getSendWindowSize(client_));

  EXPECT_CALL(server_stream_callbacks_,
              onResetStream(StreamResetReason::LocalRefusedStreamReset, _));
  EXPECT_CALL(callbacks, onAboveWriteBufferHighWatermark()).Times(0);
  EXPECT_CALL(callbacks, onBelowWriteBufferLowWatermark()).Times(0);
  EXPECT_CALL(server_stream_callbacks_, onAboveWriteBufferHighWatermark()).Times(0);
  EXPECT_CALL(server_stream_callbacks_, onBelowWriteBufferLowWatermark()).Times(0);
  EXPECT_CALL(callbacks, onResetStream(StreamResetReason::RemoteRefusedStreamReset, _))
      .WillOnce([&](StreamResetReason, absl::string_view) -> void {
        // Test the case where the reset callbacks cause the socket to fill up,
        // causing the underlying connection to back up. Given the stream is
        // being destroyed the watermark callbacks should not fire (mocks for Times(0)
        // above)
        client_->onUnderlyingConnectionAboveWriteBufferHighWatermark();
        client_->onUnderlyingConnectionBelowWriteBufferLowWatermark();
        server_->onUnderlyingConnectionAboveWriteBufferHighWatermark();
        server_->onUnderlyingConnectionBelowWriteBufferLowWatermark();
      });

  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
  response_encoder_->getStream().resetStream(StreamResetReason::LocalRefusedStreamReset);
  driveToCompletion();

  // Regression test that the window is consumed even if the stream is destroyed early.
  EXPECT_EQ(initial_connection_window, getSendWindowSize(client_));
}

// Test the HTTP2 pending_recv_data_ buffer going over and under watermark limits.
TEST_P(Http2CodecImplFlowControlTest, FlowControlInPendingRecvData) {
  initialize();
  MockStreamCallbacks callbacks;

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  TestRequestHeaderMapImpl expected_headers;
  HttpTestUtility::addDefaultHeaders(expected_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  const uint32_t initial_stream_window = getStreamReceiveWindowLimit(server_, 1);
  // If this limit is changed, this test will fail due to the initial large writes being divided
  // into more than 4 frames. Fast fail here with this explanatory comment.
  ASSERT_EQ(initial_stream_window, 65535);

  // Set artificially small watermarks to make the recv buffer easy to overrun. In production,
  // the recv buffer can be overrun by a client that negotiates a larger
  // SETTINGS_MAX_FRAME_SIZE but there's no current easy way to tweak that in
  // envoy (without sending raw HTTP/2 frames) so we lower the buffer limit instead.
  server_->getStream(1)->setWriteBufferWatermarks(20);

  EXPECT_CALL(request_decoder_, decodeData(_, false));
  Buffer::OwnedImpl data(std::string(40, 'a'));
  request_encoder_->encodeData(data, false);
  driveToCompletion();

  // Set this back to the initial window size to test with read disable.
  server_->getStream(1)->setWriteBufferWatermarks(initial_stream_window);

  // Fill remainder of window.
  server_->getStream(1)->readDisable(true);
  Buffer::OwnedImpl data2(std::string(65495, 'a'));

  // Writes will be deferred.
  request_encoder_->encodeData(data2, false);
  driveToCompletion();

  // When read disabled we should not send window updates on receiving data.
  EXPECT_EQ(getStreamReceiveWindowSize(server_, 1), 0);

  NiceMock<Event::MockSchedulableCallback>* process_buffered_data_callback{nullptr};
  process_buffered_data_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);

  // We should send window update when read enabled and not over
  // pending recv buffer high watermark.
  server_->getStream(1)->readDisable(false);
  driveToCompletion();
  EXPECT_EQ(getStreamReceiveWindowSize(server_, 1), initial_stream_window);

  if (process_buffered_data_callback != nullptr) {
    EXPECT_TRUE(process_buffered_data_callback->enabled());
    EXPECT_CALL(request_decoder_, decodeData(_, false));
    process_buffered_data_callback->invokeCallback();
  }
}

// Test that pending_recv_data_ buffer is bounded with defer processing
// as it's not transitory as when we eagerly serialize to the connection
// output buffer.
TEST_P(Http2CodecImplFlowControlTest, PendingRecvBufferBoundedWhenDeferProcessing) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  TestRequestHeaderMapImpl expected_headers;
  HttpTestUtility::addDefaultHeaders(expected_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  const uint32_t initial_stream_window = getStreamReceiveWindowLimit(server_, 1);
  ASSERT_EQ(initial_stream_window, 65535);

  server_->getStream(1)->readDisable(true);

  // Writes will be deferred
  Buffer::OwnedImpl data(std::string(initial_stream_window, 'a'));
  request_encoder_->encodeData(data, false);
  driveToCompletion();

  // When read disabled we should not send window updates on receiving data.
  EXPECT_EQ(getStreamReceiveWindowSize(server_, 1), 0);

  // Toggling read disable, enable will grant additional window as we're not
  // above high watermark.
  auto* process_buffered_data_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);
  server_->getStream(1)->readDisable(false);
  EXPECT_TRUE(process_buffered_data_callback->enabled());
  driveToCompletion();
  EXPECT_EQ(getStreamReceiveWindowSize(server_, 1), initial_stream_window);

  // Fill up the window granted.
  server_->getStream(1)->readDisable(true);
  Buffer::OwnedImpl data2(std::string(initial_stream_window, 'a'));
  request_encoder_->encodeData(data2, false);
  driveToCompletion();
  EXPECT_EQ(getStreamReceiveWindowSize(server_, 1), 0);

  // Toggling read disable shouldn't grant window as we're over the watermark.
  for (int i = 0; i < 5; ++i) {
    server_->getStream(1)->readDisable(false);
    driveToCompletion();
    EXPECT_EQ(getStreamReceiveWindowSize(server_, 1), 0);
    server_->getStream(1)->readDisable(true);
  }
}

// Verify that DATA the client receives on a stream it already reset is returned to the
// connection flow-control window. If it is not, the window drains and every later stream on the
// connection stalls after its response headers.
// See https://github.com/envoyproxy/envoy/issues/36188 and
// https://github.com/envoyproxy/envoy/issues/40085.
TEST_P(Http2CodecImplFlowControlTest, DataAfterClientResetReturnsConnectionWindow) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true)).Times(AnyNumber());
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false)).Times(AnyNumber());
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _)).Times(AnyNumber());
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset()).Times(AnyNumber());

  // Send twice the connection window on streams that the client resets while the server's
  // response body is in flight.
  const uint32_t initial_connection_window = getSendWindowSize(server_);
  ASSERT_EQ(65535, initial_connection_window);
  const uint32_t body_size = 16 * 1024;
  for (uint32_t sent = 0; sent < 2 * initial_connection_window; sent += body_size) {
    EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
    driveToCompletion();
    response_encoder_->encodeHeaders(response_headers, false);
    driveToCompletion();

    // The client's RST_STREAM is still in flight when the server sends the body.
    request_encoder_->getStream().resetStream(StreamResetReason::LocalReset);
    Buffer::OwnedImpl body(std::string(body_size, 'a'));
    response_encoder_->encodeData(body, false);
    driveToCompletion();

    request_encoder_ = &client_->newStream(response_decoder_);
  }
  EXPECT_GT(getSendWindowSize(server_), 0);

  // A new stream on the same connection still gets its body and trailers.
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();
  response_encoder_->encodeHeaders(response_headers, false);
  Buffer::OwnedImpl body("hello");
  response_encoder_->encodeData(body, false);
  response_encoder_->encodeTrailers(TestResponseTrailerMapImpl{{"grpc-status", "0"}});
  EXPECT_CALL(response_decoder_, decodeData(_, false));
  EXPECT_CALL(response_decoder_, decodeTrailers_(_));
  driveToCompletion();
  EXPECT_OK(client_wrapper_->status_);
  EXPECT_OK(server_wrapper_->status_);
}

// Verify that we create and disable the stream flush timer when trailers follow a stream that
// does not have enough window.
TEST_P(Http2CodecImplFlowControlTest, TrailingHeadersLargeServerBody) {
  initialize();

  InSequence s;
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  response_encoder_->encodeHeaders(response_headers, false);
  driveToCompletion();
  EXPECT_CALL(server_stream_callbacks_, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(response_decoder_, decodeData(_, false)).Times(AtLeast(1));
  Buffer::OwnedImpl body(std::string(1024 * 1024, 'a'));
  response_encoder_->encodeData(body, false);
  // Drive the server once to send some encoded data, and drive the client once to receive part of
  // that data. Do not drive further in order to avoid sending a WINDOW_UPDATE from client to
  // server, intentionally exhausting the window.
  driveServer();
  driveClient();
  auto flush_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(server_connection_.dispatcher_,
              createScaledTypedTimer_(Event::ScaledTimerType::HttpDownstreamStreamFlush, _))
      .WillOnce([flush_timer](Event::ScaledTimerType, Event::TimerCb cb) {
        flush_timer->callback_ = cb;
        return flush_timer;
      });
  EXPECT_CALL(*flush_timer, enableTimer(std::chrono::milliseconds(30000), _));
  response_encoder_->encodeTrailers(TestResponseTrailerMapImpl{{"trailing", "header"}});

  // Now drive the response to completion, allowing a WINDOW_UPDATE from client to server. The
  // client decodes more data, the server is finally able to send trailers (disabling the flush
  // timer), and the client decodes any remaining data and trailers.
  EXPECT_CALL(response_decoder_, decodeData(_, false)).Times(AtLeast(1));
  EXPECT_CALL(*flush_timer, disableTimer());
  EXPECT_CALL(response_decoder_, decodeData(_, false)).Times(AnyNumber());
  EXPECT_CALL(response_decoder_, decodeTrailers_(_));
  driveToCompletion();
  EXPECT_OK(server_wrapper_->status_);
  EXPECT_EQ(0, server_stats_store_.counter("http2.tx_flush_timeout").value());
}

// Verify that trailers are sent when the body exactly exhausts the stream window, leaving
// nothing pending in the codec when the trailers are encoded.
// See https://github.com/envoyproxy/envoy/issues/40821.
TEST_P(Http2CodecImplFlowControlTest, TrailersAfterBodyFillingStreamWindow) {
  initialize();

  InSequence s;
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  response_encoder_->encodeHeaders(response_headers, false);
  driveToCompletion();

  // The client does not read the body yet, so it sends no WINDOW_UPDATE.
  const uint32_t initial_stream_window = getStreamReceiveWindowLimit(client_, 1);
  ASSERT_EQ(65535, initial_stream_window);
  Buffer::OwnedImpl body(std::string(initial_stream_window, 'a'));
  response_encoder_->encodeData(body, false);
  EXPECT_EQ(0, getStreamSendWindowSize(server_, 1));
  EXPECT_EQ(0, server_->getStream(1)->pending_send_data_->length());

  response_encoder_->encodeTrailers(TestResponseTrailerMapImpl{{"trailing", "header"}});

  EXPECT_CALL(response_decoder_, decodeData(_, false)).Times(AtLeast(1));
  EXPECT_CALL(response_decoder_, decodeTrailers_(_));
  driveToCompletion();
  EXPECT_OK(server_wrapper_->status_);
  EXPECT_OK(client_wrapper_->status_);
}

// Verify that we create and handle the stream flush timeout when trailers follow a stream that
// does not have enough window.
TEST_P(Http2CodecImplFlowControlTest, TrailingHeadersLargeServerBodyFlushTimeout) {
  initialize();

  InSequence s;
  MockStreamCallbacks client_stream_callbacks;
  request_encoder_->getStream().addCallbacks(client_stream_callbacks);
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  response_encoder_->encodeHeaders(response_headers, false);
  driveToCompletion();
  EXPECT_CALL(server_stream_callbacks_, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(response_decoder_, decodeData(_, false)).Times(AtLeast(1));
  auto flush_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(server_connection_.dispatcher_,
              createScaledTypedTimer_(Event::ScaledTimerType::HttpDownstreamStreamFlush, _))
      .WillOnce([flush_timer](Event::ScaledTimerType, Event::TimerCb cb) {
        flush_timer->callback_ = cb;
        return flush_timer;
      });
  EXPECT_CALL(*flush_timer, enableTimer(std::chrono::milliseconds(30000), _));
  Buffer::OwnedImpl body(std::string(1024 * 1024, 'a'));
  response_encoder_->encodeData(body, false);
  // Drive the server once to send some encoded data, and drive the client once to receive part of
  // that data. Do not drive further in order to avoid sending a WINDOW_UPDATE from client to
  // server, intentionally exhausting the window.
  driveServer();
  driveClient();
  response_encoder_->encodeTrailers(TestResponseTrailerMapImpl{{"trailing", "header"}});

  // Invoke a stream flush timeout. Make sure we don't get a reset locally for higher layers but
  // we do get a reset on the client.
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _)).Times(0);
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
  EXPECT_CALL(client_stream_callbacks, onResetStream(StreamResetReason::RemoteReset, _));
  ENVOY_LOG_MISC(debug, "invoke callback");
  flush_timer->invokeCallback();
  driveToCompletion();
  EXPECT_EQ(1, server_stats_store_.counter("http2.tx_flush_timeout").value());
}

// Verify that we create and handle the stream flush timeout when there is a large body that
// does not have enough window.
TEST_P(Http2CodecImplFlowControlTest, LargeServerBodyFlushTimeout) {
  initialize();

  InSequence s;
  MockStreamCallbacks client_stream_callbacks;
  request_encoder_->getStream().addCallbacks(client_stream_callbacks);
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  response_encoder_->encodeHeaders(response_headers, false);
  driveToCompletion();

  // The server enables the flush timer under encodeData(). The client then decodes some data.
  auto flush_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(server_connection_.dispatcher_,
              createScaledTypedTimer_(Event::ScaledTimerType::HttpDownstreamStreamFlush, _))
      .WillOnce([flush_timer](Event::ScaledTimerType, Event::TimerCb cb) {
        flush_timer->callback_ = cb;
        return flush_timer;
      });
  EXPECT_CALL(*flush_timer, enableTimer(std::chrono::milliseconds(30000), _));
  EXPECT_CALL(response_decoder_, decodeData(_, false)).Times(AtLeast(1));
  Buffer::OwnedImpl body(std::string(1024 * 1024, 'a'));
  response_encoder_->encodeData(body, true);
  // Drive the server once to send some encoded data, and drive the client once to receive part of
  // that data. Do not drive further in order to avoid sending a WINDOW_UPDATE from client to
  // server, intentionally exhausting the window.
  driveServer();
  driveClient();

  // Invoke a stream flush timeout. Make sure we don't get a reset locally for higher layers but
  // we do get a reset on the client.
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _)).Times(0);
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
  EXPECT_CALL(client_stream_callbacks, onResetStream(StreamResetReason::RemoteReset, _));
  flush_timer->invokeCallback();
  driveToCompletion();
  EXPECT_EQ(1, server_stats_store_.counter("http2.tx_flush_timeout").value());
}

// Verify that when an incoming protocol error races with a stream flush timeout we correctly
// disable the flush timeout and do not attempt to reset the stream.
TEST_P(Http2CodecImplFlowControlTest, LargeServerBodyFlushTimeoutAfterGoaway) {
  initialize();

  InSequence s;
  MockStreamCallbacks client_stream_callbacks;
  request_encoder_->getStream().addCallbacks(client_stream_callbacks);
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  response_encoder_->encodeHeaders(response_headers, false);
  driveToCompletion();

  // The server enables the flush timer under encodeData(). The client then decodes some data.
  auto flush_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(server_connection_.dispatcher_,
              createScaledTypedTimer_(Event::ScaledTimerType::HttpDownstreamStreamFlush, _))
      .WillOnce([flush_timer](Event::ScaledTimerType, Event::TimerCb cb) {
        flush_timer->callback_ = cb;
        return flush_timer;
      });
  EXPECT_CALL(*flush_timer, enableTimer(std::chrono::milliseconds(30000), _));
  EXPECT_CALL(response_decoder_, decodeData(_, false)).Times(AtLeast(1));
  Buffer::OwnedImpl body(std::string(1024 * 1024, 'a'));
  response_encoder_->encodeData(body, true);
  // Drive the server once to send some encoded data, and drive the client once to receive part of
  // that data. Do not drive further in order to avoid sending a WINDOW_UPDATE from client to
  // server, intentionally exhausting the window.
  driveServer();
  driveClient();

  // Force a protocol error.
  server_wrapper_->buffer_.add("this should cause a protocol error");
  EXPECT_CALL(*flush_timer, disableTimer());
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _)).Times(0);
  EXPECT_CALL(client_callbacks_, onGoAway(_));
  driveToCompletion();
  EXPECT_THAT(server_wrapper_->status_, Not(IsOk()));
  EXPECT_EQ(0, server_stats_store_.counter("http2.tx_flush_timeout").value());
}

// Verify detection of downstream outbound frame queue by the WINDOW_UPDATE frames
// sent when codec resumes reading.
TEST_P(Http2CodecImplFlowControlTest, WindowUpdateOnReadResumingFlood) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  TestRequestHeaderMapImpl expected_headers;
  HttpTestUtility::addDefaultHeaders(expected_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  int frame_count = 0;
  Buffer::OwnedImpl buffer;
  ON_CALL(server_connection_, write(_, _))
      .WillByDefault([&buffer, &frame_count](Buffer::Instance& frame, bool) {
        ++frame_count;
        buffer.move(frame);
      });

  // Force the server stream to be read disabled. This will cause it to stop sending window
  // updates to the client.
  server_->getStream(1)->readDisable(true);

  uint32_t initial_stream_window = getStreamReceiveWindowLimit(client_, 1);
  // If this limit is changed, this test will fail due to the initial large writes being divided
  // into more than 4 frames. Fast fail here with this explanatory comment.
  ASSERT_EQ(65535, initial_stream_window);
  // Make sure the limits were configured properly in test set up.
  EXPECT_EQ(initial_stream_window, server_->getStream(1)->bufferLimit());
  EXPECT_EQ(initial_stream_window, client_->getStream(1)->bufferLimit());

  // One large write gets broken into smaller frames.
  EXPECT_CALL(request_decoder_, decodeData(_, false)).Times(AnyNumber());
  Buffer::OwnedImpl long_data(std::string(initial_stream_window / 2, 'a'));
  request_encoder_->encodeData(long_data, false);
  driveToCompletion();

  EXPECT_EQ(initial_stream_window / 2, server_->getStream(1)->unconsumed_bytes_);

  // pre-fill downstream outbound frame queue
  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  response_encoder_->encodeHeaders(response_headers, false);
  driveToCompletion();
  // Account for the single HEADERS frame above and pre-fill outbound queue with 1 byte DATA frames
  for (uint32_t i = 0; i < CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES - 2; ++i) {
    Buffer::OwnedImpl data("0");
    EXPECT_NO_THROW(response_encoder_->encodeData(data, false));
  }
  driveToCompletion();

  auto* violation_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);

  EXPECT_FALSE(violation_callback->enabled_);

  NiceMock<Event::MockSchedulableCallback>* process_buffered_data_callback{nullptr};
  process_buffered_data_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);

  EXPECT_FALSE(process_buffered_data_callback->enabled_);

  // Now unblock the server's stream. This will cause the bytes to be consumed, 2 flow control
  // updates to be sent, and overflow outbound frame queue.
  server_->getStream(1)->readDisable(false);
  driveToCompletion();

  EXPECT_TRUE(violation_callback->enabled_);
  EXPECT_TRUE(process_buffered_data_callback->enabled_);
  EXPECT_CALL(server_connection_, close(Envoy::Network::ConnectionCloseType::NoFlush, _));
  violation_callback->invokeCallback();

  EXPECT_EQ(frame_count, CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES + 1);
  EXPECT_EQ(1, server_stats_store_.counter("http2.outbound_flood").value());
}

// Verify detection of outbound queue flooding by the RST_STREAM frame sent by the pending flush
// timeout.
TEST_P(Http2CodecImplFlowControlTest, RstStreamOnPendingFlushTimeoutFlood) {
  // This test sets initial stream window to 65535 bytes.
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  int frame_count = 0;
  Buffer::OwnedImpl buffer;
  ON_CALL(server_connection_, write(_, _))
      .WillByDefault([&buffer, &frame_count](Buffer::Instance& frame, bool) {
        ++frame_count;
        buffer.move(frame);
      });

  auto* violation_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  response_encoder_->encodeHeaders(response_headers, false);
  driveToCompletion();
  // Account for the single HEADERS frame above and pre-fill outbound queue with 6 byte DATA frames
  for (uint32_t i = 0; i < CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES - 2; ++i) {
    Buffer::OwnedImpl data(std::string(6, '0'));
    EXPECT_NO_THROW(response_encoder_->encodeData(data, false));
  }
  driveToCompletion();

  // client stream windows should have 5535 bytes left and the next frame should overflow it.
  // nghttp2 sends 1 DATA frame for the remainder of the client window and it should make
  // outbound frame queue 1 away from overflow.
  auto flush_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(server_connection_.dispatcher_,
              createScaledTypedTimer_(Event::ScaledTimerType::HttpDownstreamStreamFlush, _))
      .WillOnce([flush_timer](Event::ScaledTimerType, Event::TimerCb cb) {
        flush_timer->callback_ = cb;
        return flush_timer;
      });
  EXPECT_CALL(*flush_timer, enableTimer(std::chrono::milliseconds(30000), _));
  Buffer::OwnedImpl large_body(std::string(6 * 1024, '1'));
  response_encoder_->encodeData(large_body, true);
  driveToCompletion();

  EXPECT_FALSE(violation_callback->enabled_);
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());

  // Pending flush timeout causes RST_STREAM to be sent and overflow the outbound frame queue.
  flush_timer->invokeCallback();
  driveToCompletion();

  EXPECT_TRUE(violation_callback->enabled_);
  EXPECT_CALL(server_connection_, close(Envoy::Network::ConnectionCloseType::NoFlush, _));
  violation_callback->invokeCallback();

  EXPECT_EQ(1, server_stats_store_.counter("http2.tx_flush_timeout").value());
  EXPECT_EQ(frame_count, CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES + 1);
  EXPECT_EQ(1, server_stats_store_.counter("http2.outbound_flood").value());
}

TEST_P(Http2CodecImplTest, WatermarkUnderEndStream) {
  initialize();
  MockStreamCallbacks callbacks;
  request_encoder_->getStream().addCallbacks(callbacks);

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  // The 'true' on encodeData will set local_end_stream_ on the client but not
  // the server. Verify that client watermark callbacks will not be called, but
  // server callbacks may be called by simulating connection overflow on both
  // ends.
  EXPECT_CALL(callbacks, onAboveWriteBufferHighWatermark()).Times(0);
  EXPECT_CALL(callbacks, onBelowWriteBufferLowWatermark()).Times(0);
  EXPECT_CALL(server_stream_callbacks_, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(server_stream_callbacks_, onBelowWriteBufferLowWatermark());
  EXPECT_CALL(request_decoder_, decodeData(_, true)).WillOnce([&]() -> void {
    client_->onUnderlyingConnectionAboveWriteBufferHighWatermark();
    client_->onUnderlyingConnectionBelowWriteBufferLowWatermark();
    server_->onUnderlyingConnectionAboveWriteBufferHighWatermark();
    server_->onUnderlyingConnectionBelowWriteBufferLowWatermark();
  });
  Buffer::OwnedImpl hello("hello");
  request_encoder_->encodeData(hello, true);
  driveToCompletion();

  // The 'true' on encodeData will set local_end_stream_ on the server. Verify
  // that neither client nor server watermark callbacks will be called again.
  EXPECT_CALL(callbacks, onAboveWriteBufferHighWatermark()).Times(0);
  EXPECT_CALL(callbacks, onBelowWriteBufferLowWatermark()).Times(0);
  EXPECT_CALL(server_stream_callbacks_, onAboveWriteBufferHighWatermark()).Times(0);
  EXPECT_CALL(server_stream_callbacks_, onBelowWriteBufferLowWatermark()).Times(0);
  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(HeaderMapEqual(&response_headers), true))
      .WillOnce([&]() -> void {
        client_->onUnderlyingConnectionAboveWriteBufferHighWatermark();
        client_->onUnderlyingConnectionBelowWriteBufferLowWatermark();
        server_->onUnderlyingConnectionAboveWriteBufferHighWatermark();
        server_->onUnderlyingConnectionBelowWriteBufferLowWatermark();
      });
  response_encoder_->encodeHeaders(response_headers, true);
  driveToCompletion();
}

class Http2CodecImplStreamLimitTest : public Http2CodecImplTest {};

// Regression test for issue #3076.
//
// TODO(PiotrSikora): add tests that exercise both scenarios: before and after receiving
// the HTTP/2 SETTINGS frame.
TEST_P(Http2CodecImplStreamLimitTest, MaxClientStreams) {
  http2OptionsFromTuple(client_http2_options_, ::testing::get<0>(GetParam()));
  http2OptionsFromTuple(server_http2_options_, ::testing::get<1>(GetParam()));
  client_ = std::make_unique<TestClientConnectionImpl>(
      client_connection_, client_callbacks_, *client_stats_store_.rootScope(),
      client_http2_options_, random_, max_request_headers_kb_, max_response_headers_count_,
      ProdNghttp2SessionFactory::get());
  client_wrapper_ = std::make_unique<ConnectionWrapper>(client_.get());
  server_ = std::make_unique<TestServerConnectionImpl>(
      server_connection_, server_callbacks_, *server_stats_store_.rootScope(),
      server_http2_options_, random_, max_request_headers_kb_, max_request_headers_count_,
      headers_with_underscores_action_);
  server_wrapper_ = std::make_unique<ConnectionWrapper>(server_.get());
  setupDefaultMocks();
  driveToCompletion();
  for (int i = 0; i < 101; ++i) {
    request_encoder_ = &client_->newStream(response_decoder_);
    EXPECT_CALL(server_callbacks_, newStream(_, _))
        .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
          response_encoder_ = &encoder;
          encoder.getStream().addCallbacks(server_stream_callbacks_);
          return request_decoder_;
        });

    TestRequestHeaderMapImpl request_headers;
    HttpTestUtility::addDefaultHeaders(request_headers);
    EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
    EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
    driveToCompletion();
  }
}

TEST_P(Http2CodecImplStreamLimitTest, LazyDecreaseMaxConcurrentStreamsConsumeError) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  // This causes the next stream creation to fail with a "invalid frame: Stream was refused" error.
  submitSettings(server_, {{NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 1}});

  request_encoder_ = &client_->newStream(response_decoder_);
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  EXPECT_EQ(1, server_stats_store_.counter("http2.stream_refused_errors").value());
  EXPECT_EQ(1, server_stats_store_.counter("http2.tx_reset").value());
  EXPECT_EQ(1, TestUtility::findGauge(client_stats_store_, "http2.streams_active")->value());
  EXPECT_EQ(1, TestUtility::findGauge(server_stats_store_, "http2.streams_active")->value());
  // The server codec should not fail since the error is "consumed".
  EXPECT_OK(server_wrapper_->status_);
}

#define HTTP2SETTINGS_SMALL_WINDOW_COMBINE                                                         \
  ::testing::Combine(                                                                              \
      ::testing::Values(CommonUtility::OptionsLimits::DEFAULT_HPACK_TABLE_SIZE),                   \
      ::testing::Values(CommonUtility::OptionsLimits::DEFAULT_MAX_CONCURRENT_STREAMS),             \
      ::testing::Values(CommonUtility::OptionsLimits::MIN_INITIAL_STREAM_WINDOW_SIZE),             \
      ::testing::Values(CommonUtility::OptionsLimits::MIN_INITIAL_CONNECTION_WINDOW_SIZE))

// Deferred reset tests use only small windows so that we can test certain conditions.
INSTANTIATE_TEST_SUITE_P(
    Http2CodecImplDeferredResetTest, Http2CodecImplDeferredResetTest,
    ::testing::Combine(HTTP2SETTINGS_SMALL_WINDOW_COMBINE, HTTP2SETTINGS_SMALL_WINDOW_COMBINE,
                       ::testing::Values(Http2Impl::Nghttp2, Http2Impl::Oghttp2)));

INSTANTIATE_TEST_SUITE_P(
    Http2CodecImplDeferredResetMultiStreamTest, Http2CodecImplDeferredResetMultiStreamTest,
    ::testing::Combine(
        ::testing::Combine(
            ::testing::Values(CommonUtility::OptionsLimits::DEFAULT_HPACK_TABLE_SIZE),
            ::testing::Values(CommonUtility::OptionsLimits::DEFAULT_MAX_CONCURRENT_STREAMS),
            ::testing::Values(CommonUtility::OptionsLimits::MIN_INITIAL_STREAM_WINDOW_SIZE),
            ::testing::Values(
                CommonUtility::OptionsLimits::DEFAULT_INITIAL_CONNECTION_WINDOW_SIZE)),
        HTTP2SETTINGS_SMALL_WINDOW_COMBINE,
        ::testing::Values(Http2Impl::Nghttp2, Http2Impl::Oghttp2)));

// Flow control tests only use only small windows so that we can test certain conditions.
INSTANTIATE_TEST_SUITE_P(
    Http2CodecImplFlowControlTest, Http2CodecImplFlowControlTest,
    ::testing::Combine(HTTP2SETTINGS_SMALL_WINDOW_COMBINE, HTTP2SETTINGS_SMALL_WINDOW_COMBINE,
                       ::testing::Values(Http2Impl::Nghttp2, Http2Impl::Oghttp2)));

// we separate default/edge cases here to avoid combinatorial explosion
#define HTTP2SETTINGS_DEFAULT_COMBINE                                                              \
  ::testing::Combine(                                                                              \
      ::testing::Values(CommonUtility::OptionsLimits::DEFAULT_HPACK_TABLE_SIZE),                   \
      ::testing::Values(CommonUtility::OptionsLimits::DEFAULT_MAX_CONCURRENT_STREAMS),             \
      ::testing::Values(CommonUtility::OptionsLimits::DEFAULT_INITIAL_STREAM_WINDOW_SIZE),         \
      ::testing::Values(CommonUtility::OptionsLimits::DEFAULT_INITIAL_CONNECTION_WINDOW_SIZE))

// Stream limit test only uses the default values because not all combinations of
// edge settings allow for the number of streams needed by the test.
INSTANTIATE_TEST_SUITE_P(
    Http2CodecImplStreamLimitTest, Http2CodecImplStreamLimitTest,
    ::testing::Combine(HTTP2SETTINGS_DEFAULT_COMBINE, HTTP2SETTINGS_DEFAULT_COMBINE,
                       ::testing::Values(Http2Impl::Nghttp2, Http2Impl::Oghttp2)));

INSTANTIATE_TEST_SUITE_P(
    Http2CodecImplTestDefaultSettings, Http2CodecImplTest,
    ::testing::Combine(HTTP2SETTINGS_DEFAULT_COMBINE, HTTP2SETTINGS_DEFAULT_COMBINE,
                       ::testing::Values(Http2Impl::Nghttp2, Http2Impl::Oghttp2)));

#define HTTP2SETTINGS_EDGE_COMBINE                                                                 \
  ::testing::Combine(                                                                              \
      ::testing::Values(CommonUtility::OptionsLimits::MIN_HPACK_TABLE_SIZE,                        \
                        CommonUtility::OptionsLimits::MAX_HPACK_TABLE_SIZE),                       \
      ::testing::Values(CommonUtility::OptionsLimits::MIN_MAX_CONCURRENT_STREAMS,                  \
                        CommonUtility::OptionsLimits::MAX_MAX_CONCURRENT_STREAMS),                 \
      ::testing::Values(CommonUtility::OptionsLimits::MIN_INITIAL_STREAM_WINDOW_SIZE,              \
                        CommonUtility::OptionsLimits::MAX_INITIAL_STREAM_WINDOW_SIZE),             \
      ::testing::Values(CommonUtility::OptionsLimits::MIN_INITIAL_CONNECTION_WINDOW_SIZE,          \
                        CommonUtility::OptionsLimits::MAX_INITIAL_CONNECTION_WINDOW_SIZE))

// Make sure we have coverage for high and low values for various combinations and permutations
// of HTTP settings in at least one test fixture.
// Use with caution as any test using this runs 255 times.
using Http2CodecImplTestAll = Http2CodecImplTest;

INSTANTIATE_TEST_SUITE_P(
    Http2CodecImplTestDefaultSettings, Http2CodecImplTestAll,
    ::testing::Combine(HTTP2SETTINGS_DEFAULT_COMBINE, HTTP2SETTINGS_DEFAULT_COMBINE,
                       ::testing::Values(Http2Impl::Nghttp2, Http2Impl::Oghttp2)));
INSTANTIATE_TEST_SUITE_P(Http2CodecImplTestEdgeSettings, Http2CodecImplTestAll,
                         ::testing::Combine(HTTP2SETTINGS_EDGE_COMBINE, HTTP2SETTINGS_EDGE_COMBINE,
                                            ::testing::Values(Http2Impl::Nghttp2,
                                                              Http2Impl::Oghttp2)));

TEST(Http2CodecUtility, reconstituteCrumbledCookies) {
  {
    HeaderString key;
    HeaderString value;
    HeaderString cookies;
    EXPECT_FALSE(Utility::reconstituteCrumbledCookies(key, value, cookies));
    EXPECT_TRUE(cookies.empty());
  }

  {
    HeaderString key(Headers::get().ContentLength);
    HeaderString value;
    value.setInteger(5);
    HeaderString cookies;
    EXPECT_FALSE(Utility::reconstituteCrumbledCookies(key, value, cookies));
    EXPECT_TRUE(cookies.empty());
  }

  {
    HeaderString key(Headers::get().Cookie);
    HeaderString value;
    value.setCopy("a=b", 3);
    HeaderString cookies;
    EXPECT_TRUE(Utility::reconstituteCrumbledCookies(key, value, cookies));
    EXPECT_EQ(cookies, "a=b");

    HeaderString key2(Headers::get().Cookie);
    HeaderString value2;
    value2.setCopy("c=d", 3);
    EXPECT_TRUE(Utility::reconstituteCrumbledCookies(key2, value2, cookies));
    EXPECT_EQ(cookies, "a=b; c=d");
  }
}

// Verify that well-known header names use references to static strings and not copies.
TEST(Http2CodecUtility, staticHeaderNameOptimization) {
  // Test common HTTP/2 pseudo-headers.
  {
    HeaderString method_header(Headers::get().Method);
    HeaderString path_header(Headers::get().Path);
    HeaderString status_header(Headers::get().Status);
    HeaderString authority_header(Headers::get().Host);
    HeaderString scheme_header(Headers::get().Scheme);

    // Verify these are references (not copies).
    EXPECT_TRUE(method_header.isReference());
    EXPECT_TRUE(path_header.isReference());
    EXPECT_TRUE(status_header.isReference());
    EXPECT_TRUE(authority_header.isReference());
    EXPECT_TRUE(scheme_header.isReference());

    // Verify the string values are correct.
    EXPECT_EQ(method_header.getStringView(), ":method");
    EXPECT_EQ(path_header.getStringView(), ":path");
    EXPECT_EQ(status_header.getStringView(), ":status");
    EXPECT_EQ(authority_header.getStringView(), ":authority");
    EXPECT_EQ(scheme_header.getStringView(), ":scheme");
  }

  // Test common request headers.
  {
    HeaderString content_type_header(Headers::get().ContentType);
    HeaderString content_length_header(Headers::get().ContentLength);
    HeaderString user_agent_header(Headers::get().UserAgent);

    EXPECT_TRUE(content_type_header.isReference());
    EXPECT_TRUE(content_length_header.isReference());
    EXPECT_TRUE(user_agent_header.isReference());

    EXPECT_EQ(content_type_header.getStringView(), "content-type");
    EXPECT_EQ(content_length_header.getStringView(), "content-length");
    EXPECT_EQ(user_agent_header.getStringView(), "user-agent");
  }

  // Test that custom headers without static mappings are copied.
  {
    HeaderString custom_header;
    custom_header.setCopy("x-custom-header", 15);

    EXPECT_FALSE(custom_header.isReference());
    EXPECT_EQ(custom_header.getStringView(), "x-custom-header");
  }

  // Test that when using setReference directly with a static string, it works correctly.
  {
    HeaderString ref_header;
    ref_header.setReference(Headers::get().UserAgent.get());

    EXPECT_TRUE(ref_header.isReference());
    EXPECT_EQ(ref_header.getStringView(), "user-agent");
  }
}

MATCHER_P(HasValue, m, "") {
  if (!arg.has_value()) {
    *result_listener << "does not contain a value";
    return false;
  }
  const auto& value = arg.value();
  return ExplainMatchResult(m, value, result_listener);
};

class Http2CustomSettingsTestBase : public Http2CodecImplTestFixture {
public:
  struct SettingsParameter {
    uint16_t identifier;
    uint32_t value;
  };

  Http2CustomSettingsTestBase(Http2SettingsTuple client_settings,
                              Http2SettingsTuple server_settings, Http2Impl http2_implementation,
                              bool validate_client)
      : Http2CodecImplTestFixture(client_settings, server_settings, http2_implementation),
        validate_client_(validate_client) {}

  ~Http2CustomSettingsTestBase() override = default;

  // Sets the custom settings parameters specified by |parameters| in the |options| proto.
  void setHttp2CustomSettingsParameters(envoy::config::core::v3::Http2ProtocolOptions& options,
                                        std::vector<SettingsParameter> parameters) {
    for (const auto& parameter : parameters) {
      envoy::config::core::v3::Http2ProtocolOptions::SettingsParameter* custom_param =
          options.mutable_custom_settings_parameters()->Add();
      custom_param->mutable_identifier()->set_value(parameter.identifier);
      custom_param->mutable_value()->set_value(parameter.value);
    }
  }

  // Returns the Http2ProtocolOptions proto which specifies the settings parameters to be sent to
  // the endpoint being validated.
  envoy::config::core::v3::Http2ProtocolOptions& getCustomOptions() {
    return validate_client_ ? server_http2_options_ : client_http2_options_;
  }

  // Returns the endpoint being validated.
  const TestCodecSettingsProvider& getSettingsProvider() {
    if (validate_client_) {
      return *client_;
    }
    return *server_;
  }

  // Returns the settings tuple which specifies a subset of the settings parameters to be sent to
  // the endpoint being validated.
  const Http2SettingsTuple& getSettingsTuple() {
    ASSERT(client_settings_.has_value() && server_settings_.has_value());
    return validate_client_ ? *server_settings_ : *client_settings_;
  }

protected:
  bool validate_client_{false};
};

class Http2CustomSettingsTest
    : public Http2CustomSettingsTestBase,
      public ::testing::TestWithParam<
          ::testing::tuple<Http2SettingsTuple, Http2SettingsTuple, Http2Impl, bool>> {
public:
  Http2CustomSettingsTest()
      : Http2CustomSettingsTestBase(::testing::get<0>(GetParam()), ::testing::get<1>(GetParam()),
                                    ::testing::get<2>(GetParam()), ::testing::get<3>(GetParam())) {}
};
INSTANTIATE_TEST_SUITE_P(
    Http2CodecImplTestEdgeSettings, Http2CustomSettingsTest,
    ::testing::Combine(HTTP2SETTINGS_DEFAULT_COMBINE, HTTP2SETTINGS_DEFAULT_COMBINE,
                       ::testing::Values(Http2Impl::Nghttp2, Http2Impl::Oghttp2),
                       ::testing::Bool()));

// Validates that custom parameters (those which are not explicitly named in the
// envoy::config::core::v3::Http2ProtocolOptions proto) are properly sent and processed by
// client and server connections.
TEST_P(Http2CustomSettingsTest, UserDefinedSettings) {
  std::vector<SettingsParameter> custom_parameters{{0x10, 10}, {0x11, 20}};
  setHttp2CustomSettingsParameters(getCustomOptions(), custom_parameters);
  initialize();
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();
  uint32_t hpack_table_size =
      ::testing::get<SettingsTupleIndex::HpackTableSize>(getSettingsTuple());
  if (hpack_table_size != NGHTTP2_DEFAULT_HEADER_TABLE_SIZE) {
    EXPECT_THAT(
        getSettingsProvider().getRemoteSettingsParameterValue(NGHTTP2_SETTINGS_HEADER_TABLE_SIZE),
        HasValue(hpack_table_size));
  }
  uint32_t max_concurrent_streams =
      ::testing::get<SettingsTupleIndex::MaxConcurrentStreams>(getSettingsTuple());
  if (max_concurrent_streams != NGHTTP2_INITIAL_MAX_CONCURRENT_STREAMS) {
    EXPECT_THAT(getSettingsProvider().getRemoteSettingsParameterValue(
                    NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS),
                HasValue(max_concurrent_streams));
  }
  uint32_t initial_stream_window_size =
      ::testing::get<SettingsTupleIndex::InitialStreamWindowSize>(getSettingsTuple());
  if (max_concurrent_streams != NGHTTP2_INITIAL_WINDOW_SIZE) {
    EXPECT_THAT(
        getSettingsProvider().getRemoteSettingsParameterValue(NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE),
        HasValue(initial_stream_window_size));
  }
  // Validate that custom parameters are received by the endpoint (client or server) under
  // test.
  for (const auto& parameter : custom_parameters) {
    EXPECT_THAT(getSettingsProvider().getRemoteSettingsParameterValue(parameter.identifier),
                HasValue(parameter.value));
  }
}

// Tests request headers whose size is larger than the default limit of 60K.
TEST_P(Http2CodecImplTest, LargeRequestHeadersInvokeResetStream) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  std::string long_string = std::string(63 * 1024, 'q');
  request_headers.addCopy("big", long_string);
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();
}

// Large request headers are accepted when max limit configured.
TEST_P(Http2CodecImplTest, LargeRequestHeadersAccepted) {
  max_request_headers_kb_ = 64;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  std::string long_string = std::string(63 * 1024, 'q');
  request_headers.addCopy("big", long_string);

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _));
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _)).Times(0);
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();
}

// Tests request headers with name containing underscore are dropped when the option is set to drop
// header.
TEST_P(Http2CodecImplTest, HeaderNameWithUnderscoreAreDropped) {
  headers_with_underscores_action_ = envoy::config::core::v3::HttpProtocolOptions::DROP_HEADER;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  TestRequestHeaderMapImpl expected_headers(request_headers);
  request_headers.addCopy("bad_header", "something");
  EXPECT_CALL(request_decoder_, decodeHeaders_(HeaderMapEqual(&expected_headers), _));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();
  EXPECT_EQ(1, server_stats_store_.counter("http2.dropped_headers_with_underscores").value());
}

// Tests that request with header names containing underscore are rejected when the option is set to
// reject request.
TEST_P(Http2CodecImplTest, HeaderNameWithUnderscoreAreRejected) {
  headers_with_underscores_action_ = envoy::config::core::v3::HttpProtocolOptions::REJECT_REQUEST;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  request_headers.addCopy("bad_header", "something");

  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();
  EXPECT_EQ(
      1,
      server_stats_store_.counter("http2.requests_rejected_with_underscores_in_headers").value());
}

// Tests request headers with name containing underscore are allowed when the option is set to
// allow.
TEST_P(Http2CodecImplTest, HeaderNameWithUnderscoreAllowed) {
  headers_with_underscores_action_ = envoy::config::core::v3::HttpProtocolOptions::ALLOW;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  request_headers.addCopy("bad_header", "something");
  TestRequestHeaderMapImpl expected_headers(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(HeaderMapEqual(&expected_headers), _));
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _)).Times(0);
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();
  EXPECT_EQ(0, server_stats_store_.counter("http2.dropped_headers_with_underscores").value());
}

// This is the HTTP/2 variant of the HTTP/1 regression test for CVE-2019-18801.
// Large method headers should not trigger ASSERTs or ASAN. The underlying issue
// in CVE-2019-18801 only affected the HTTP/1 encoder, but we include a test
// here for belt-and-braces. This also demonstrates that the HTTP/2 codec will
// accept arbitrary :method headers, unlike the HTTP/1 codec (see
// Http1ServerConnectionImplTest.RejectInvalidMethod for comparison).
TEST_P(Http2CodecImplTest, LargeMethodRequestEncode) {
  max_request_headers_kb_ = 80;
  initialize();

  const std::string long_method = std::string(79 * 1024, 'a');
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  request_headers.setReferenceKey(Headers::get().Method, long_method);
  EXPECT_CALL(request_decoder_, decodeHeaders_(HeaderMapEqual(&request_headers), false));
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _)).Times(0);
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();
}

// Tests stream reset when the number of request headers exceeds the default maximum of 100.
TEST_P(Http2CodecImplTest, ManyRequestHeadersInvokeResetStream) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  for (int i = 0; i < 100; i++) {
    request_headers.addCopy(std::to_string(i), "");
  }
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();
}

// Tests stream reset when the size of request headers (including cookies)
// exceeds the limit.
TEST_P(Http2CodecImplTest, HeaderListSizeTooLargeWithCookies) {
  max_request_headers_kb_ = 5;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  // Add many small cookies that exceed the limit in total
  for (int i = 0; i < 60; i++) {
    request_headers.addCopy("cookie", std::string(100, 'a'));
  }

  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());

  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  if (http2_implementation_ != Http2Impl::Oghttp2) {
    // oghttp2 resets the stream from within the codec
    EXPECT_EQ(1, server_stats_store_.counter("http2.header_list_size_too_large").value());
  }
}

// Tests stream reset when the size of request headers (excluding cookies)
// exceeds the limit.
TEST_P(Http2CodecImplTest, HeaderListSizeTooLargeWithoutCookies) {
  max_request_headers_kb_ = 5;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  // Add many small headers that exceed the limit in total
  for (int i = 0; i < 60; i++) {
    request_headers.addCopy(std::to_string(i), std::string(100, 'a'));
  }

  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());

  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  if (http2_implementation_ != Http2Impl::Oghttp2) {
    // oghttp2 resets the stream from within the codec
    EXPECT_EQ(1, server_stats_store_.counter("http2.header_list_size_too_large").value());
  }
}

// Tests stream reset when a duplicated host header pushes total header size over the limit.
TEST_P(Http2CodecImplTest, HeaderListSizeTooLargeWithDiscardedHostHeader) {
  expect_buffered_data_on_teardown_ = true;
  max_request_headers_kb_ = 2;
  initialize();
  driveToCompletion();

  std::string large_host(2000, 'a');
  Http2Frame request = Http2Frame::makeRequest(Http2Frame::makeClientStreamId(0), "one.example.com",
                                               "/path", {{"host", large_host}});

  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());

  Buffer::OwnedImpl data;
  data.add(request.data(), request.size());
  // dispatch() is private in ServerConnectionImpl but public in base ConnectionImpl
  EXPECT_THAT(static_cast<ConnectionImpl*>(server_.get())->dispatch(data), IsOk());

  if (http2_implementation_ != Http2Impl::Oghttp2) {
    EXPECT_EQ(1, server_stats_store_.counter("http2.header_list_size_too_large").value());
  }
}

// Tests stream reset when a duplicated host header pushes total header count over the limit.
TEST_P(Http2CodecImplTest, TooManyHeadersWithDiscardedHostHeader) {
  expect_buffered_data_on_teardown_ = true;
  max_request_headers_count_ = 4;
  max_request_headers_kb_ = 100; // High size limit so only count limit is triggered
  initialize();
  driveToCompletion();

  // Http2Frame::makeRequest creates 4 headers (:method, :scheme, :path, :authority).
  // Adding "host" header makes total header count 5, exceeding the limit of 4.
  Http2Frame request = Http2Frame::makeRequest(Http2Frame::makeClientStreamId(0), "one.example.com",
                                               "/path", {{"host", "two.example.com"}});

  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());

  Buffer::OwnedImpl data;
  data.add(request.data(), request.size());
  // dispatch() is private in ServerConnectionImpl but public in base ConnectionImpl
  EXPECT_THAT(static_cast<ConnectionImpl*>(server_.get())->dispatch(data), IsOk());

  EXPECT_EQ(1, server_stats_store_.counter("http2.header_overflow").value());
}

TEST_P(Http2CodecImplTest, HeaderListSizeTooLargeWithDiscardedHostHeaderAllowedWithOverride) {
  if (http2_implementation_ == Http2Impl::Oghttp2) {
    // Oghttp2 resets due to its own check of header map size limits.
    GTEST_SKIP();
  }
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.http2_track_size_of_dropped_host_header", "false"}});
  max_request_headers_kb_ = 2;
  initialize();
  driveToCompletion();

  std::string large_host(2000, 'a');
  Http2Frame request = Http2Frame::makeRequest(Http2Frame::makeClientStreamId(0), "one.example.com",
                                               "/path", {{"host", large_host}});

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _)).Times(0);
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset()).Times(0);

  Buffer::OwnedImpl data;
  data.add(request.data(), request.size());
  // dispatch() is private in ServerConnectionImpl but public in base ConnectionImpl
  EXPECT_THAT(static_cast<ConnectionImpl*>(server_.get())->dispatch(data), IsOk());

  EXPECT_EQ(0, server_stats_store_.counter("http2.header_list_size_too_large").value());
}

// Tests stream reset when a duplicated host header pushes total header count over the limit.
TEST_P(Http2CodecImplTest, TooManyHeadersWithDiscardedHostHeaderAllowedWithOverride) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.http2_track_size_of_dropped_host_header", "false"}});
  max_request_headers_count_ = 4;
  max_request_headers_kb_ = 100; // High size limit so only count limit is triggered
  initialize();
  driveToCompletion();

  // Http2Frame::makeRequest creates 4 headers (:method, :scheme, :path, :authority).
  // Adding "host" header makes total header count 5, exceeding the limit of 4.
  Http2Frame request = Http2Frame::makeRequest(Http2Frame::makeClientStreamId(0), "one.example.com",
                                               "/path", {{"host", "two.example.com"}});

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _)).Times(0);
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset()).Times(0);

  Buffer::OwnedImpl data;
  data.add(request.data(), request.size());
  // dispatch() is private in ServerConnectionImpl but public in base ConnectionImpl
  EXPECT_THAT(static_cast<ConnectionImpl*>(server_.get())->dispatch(data), IsOk());

  EXPECT_EQ(0, server_stats_store_.counter("http2.header_overflow").value());
}

// Tests that max number of request headers is configurable.
TEST_P(Http2CodecImplTest, ManyRequestHeadersAccepted) {
  max_request_headers_count_ = 150;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  for (int i = 0; i < 145; i++) {
    request_headers.addCopy(std::to_string(i), "");
  }
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _));
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _)).Times(0);
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();
}

// Tests that max number of response headers is configurable.
TEST_P(Http2CodecImplTest, ManyResponseHeadersAccepted) {
  max_response_headers_count_ = 110;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  TestResponseHeaderMapImpl response_headers{{":status", "200"}, {"compression", "test"}};
  for (int i = 0; i < 105; i++) {
    response_headers.addCopy(std::to_string(i), "");
  }
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, true));
  response_encoder_->encodeHeaders(response_headers, true);
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, LargeRequestHeadersAtLimitAccepted) {
  uint32_t codec_limit_kb = 64;
  max_request_headers_kb_ = codec_limit_kb;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  std::string key = "big";
  uint32_t head_room = 77;
  uint32_t long_string_length =
      codec_limit_kb * 1024 - request_headers.byteSize() - key.length() - head_room;
  std::string long_string = std::string(long_string_length, 'q');
  request_headers.addCopy(key, long_string);

  // The amount of data sent to the codec is not equivalent to the size of the
  // request headers that Envoy computes, as the codec limits based on the
  // entire http2 frame. The exact head room needed (76) was found through iteration.
  ASSERT_EQ(request_headers.byteSize() + head_room, codec_limit_kb * 1024);

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, LargeRequestHeadersOverDefaultCodecLibraryLimit) {
  max_request_headers_kb_ = 66;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  std::string long_string = std::string(65 * 1024, 'q');
  request_headers.addCopy("big", long_string);

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _));
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _)).Times(0);
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, LargeRequestHeadersExceedPerHeaderLimit) {
  if (http2_implementation_ == Http2Impl::Oghttp2) {
    // The new HTTP/2 library does not have a hard-coded per-header limit.
    initialize();
    return;
  }

  // The name-value pair max is set by NGHTTP2_HD_MAX_NV in lib/nghttp2_hd.h to 64KB, and
  // creates a per-request header limit for us in h2. Note that the nghttp2
  // calculated byte size will differ from envoy due to H2 compression and frames.

  max_request_headers_kb_ = 81;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  std::string long_string = std::string(80 * 1024, 'q');
  request_headers.addCopy("big", long_string);

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _)).Times(0);
  EXPECT_CALL(client_callbacks_, onGoAway(_));
  ASSERT_EQ(0, server_stats_store_.counter("http2.goaway_sent").value());
  server_->shutdownNotice();
  server_->goAway();
  EXPECT_EQ(1, server_stats_store_.counter("http2.goaway_sent").value());

  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, LargeRequestHeadersAcceptedWithIncreasedPerHeaderLimit) {
  if (http2_implementation_ == Http2Impl::Oghttp2) {
    // max_header_field_size_kb only applies to nghttp2.
    initialize();
    return;
  }

  // Use the same 80 KB 'q' header that exceeds the default 64 KB wire limit in
  // LargeRequestHeadersExceedPerHeaderLimit, but configure max_header_field_size_kb to 128 KB
  // so that the inflater accepts it.
  max_request_headers_kb_ = 128;
  server_http2_options_.mutable_max_header_field_size_kb()->set_value(128);
  client_http2_options_.mutable_max_header_field_size_kb()->set_value(128);
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  std::string long_string = std::string(80 * 1024, 'q');
  request_headers.addCopy("big", long_string);

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _));
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _)).Times(0);
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, ManyLargeRequestHeadersUnderPerHeaderLimit) {
  max_request_headers_kb_ = 81;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  std::string long_string = std::string(1024, 'q');
  for (int i = 0; i < 80; i++) {
    request_headers.addCopy(std::to_string(i), long_string);
  }

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _));
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _)).Times(0);
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, LargeRequestHeadersAtMaxConfigurable) {
  max_request_headers_kb_ = 8192;
  max_request_headers_count_ = 150;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  std::string long_string = std::string(63 * 1024, 'q');
  for (int i = 0; i < 129; i++) {
    request_headers.addCopy(std::to_string(i), long_string);
  }

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _));
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _)).Times(0);
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();
}

// Note this is Http2CodecImplTestAll not Http2CodecImplTest, to test
// compression with min and max HPACK table size.
TEST_P(Http2CodecImplTestAll, TestCodecHeaderCompression) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  TestResponseHeaderMapImpl response_headers{{":status", "200"}, {"compression", "test"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, true));
  response_encoder_->encodeHeaders(response_headers, true);
  driveToCompletion();

  // Sanity check to verify that state of encoders and decoders matches.
  EXPECT_EQ(getHpackEncoderDynamicTableSize(server_), getHpackDecoderDynamicTableSize(client_));
  EXPECT_EQ(getHpackEncoderDynamicTableSize(client_), getHpackDecoderDynamicTableSize(server_));

  // Verify that headers are compressed only when both client and server advertise table size
  // > 0:
  if (client_http2_options_.hpack_table_size().value() &&
      server_http2_options_.hpack_table_size().value()) {
    EXPECT_NE(0, getHpackEncoderDynamicTableSize(client_));
    EXPECT_NE(0, getHpackEncoderDynamicTableSize(server_));
  } else {
    EXPECT_EQ(0, getHpackEncoderDynamicTableSize(client_));
    EXPECT_EQ(0, getHpackEncoderDynamicTableSize(server_));
  }
}

TEST_P(Http2CodecImplTest, TestCanDisableHuffmanEncoding) {
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  request_headers.addCopy("x-well-compressable-header", std::string(1000, 'a'));

  // Create a connection with huffman disabled.
  client_http2_options_.mutable_enable_huffman_encoding()->set_value(false);
  initialize();

  std::string buffer_without_huffman;
  ON_CALL(client_connection_, write(_, _))
      .WillByDefault([&buffer_without_huffman, this](Buffer::Instance& data, bool) -> void {
        buffer_without_huffman.append(data.toString());
        server_wrapper_->buffer_.add(data);
      });

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  ASSERT_EQ(client_wrapper_->buffer_.length(), 0);
  ASSERT_EQ(server_wrapper_->buffer_.length(), 0);

  // Create a connection with huffman enabled.
  client_http2_options_.mutable_enable_huffman_encoding()->set_value(true);
  NiceMock<Network::MockConnection> client_connection2;
  MockConnectionCallbacks client_callbacks2;
  client_ = std::make_unique<TestClientConnectionImpl>(
      client_connection2, client_callbacks2, *client_stats_store_.rootScope(),
      client_http2_options_, random_, max_request_headers_kb_, max_response_headers_count_,
      ProdNghttp2SessionFactory::get());
  client_wrapper_ = std::make_unique<ConnectionWrapper>(client_.get());

  NiceMock<Network::MockConnection> server_connection2;
  MockServerConnectionCallbacks server_callbacks2;

  server_ = std::make_unique<TestServerConnectionImpl>(
      server_connection2, server_callbacks2, *server_stats_store_.rootScope(),
      server_http2_options_, random_, max_request_headers_kb_, max_request_headers_count_,
      headers_with_underscores_action_);
  server_wrapper_ = std::make_unique<ConnectionWrapper>(server_.get());

  // Setup connection mocks for the second connection
  ON_CALL(server_connection2, write(_, _))
      .WillByDefault(
          [this](Buffer::Instance& data, bool) -> void { client_wrapper_->buffer_.add(data); });
  ON_CALL(client_connection2, write(_, _))
      .WillByDefault(
          [this](Buffer::Instance& data, bool) -> void { server_wrapper_->buffer_.add(data); });

  driveToCompletion();

  // Set up stream for the second connection
  MockResponseDecoder response_decoder2;
  auto request_encoder2 = &client_->newStream(response_decoder2);
  ResponseEncoder* response_encoder2 = nullptr;
  MockStreamCallbacks server_stream_callbacks2;
  MockCodecEventCallbacks server_codec_event_callbacks2;
  MockRequestDecoder request_decoder2;
  setupRequestDecoderMock(request_decoder2);

  EXPECT_CALL(server_callbacks2, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder2 = &encoder;
        encoder.getStream().addCallbacks(server_stream_callbacks2);
        encoder.getStream().registerCodecEventCallbacks(&server_codec_event_callbacks2);
        encoder.getStream().setFlushTimeout(std::chrono::milliseconds(30000));
        return request_decoder2;
      });

  // Capture the header frame encoded.
  std::string buffer_with_huffman;
  ON_CALL(client_connection2, write(_, _))
      .WillByDefault([this, &buffer_with_huffman](Buffer::Instance& data, bool) -> void {
        server_wrapper_->buffer_.add(data);
        buffer_with_huffman.append(data.toString());
      });

  // Encode headers with Huffman encoding
  EXPECT_CALL(request_decoder2, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder2->encodeHeaders(request_headers, true));

  // Drive to completion
  driveToCompletion();

  // Verify that the two encoded buffers are different
  EXPECT_NE(buffer_without_huffman, buffer_with_huffman);

  // Huffman encoding is smaller with these particular headers.
  EXPECT_GT(buffer_without_huffman.length(), 0);
  EXPECT_GT(buffer_with_huffman.length(), 0);
  EXPECT_GT(buffer_without_huffman.length(), buffer_with_huffman.length());
}

// Verify that codec detects PING flood
TEST_P(Http2CodecImplTest, PingFlood) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  // Send one frame above the outbound control queue size limit
  for (uint32_t i = 0; i < CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_CONTROL_FRAMES + 1;
       ++i) {
    submitPing(client_, i);
  }

  int ack_count = 0;
  Buffer::OwnedImpl buffer;
  ON_CALL(server_connection_, write(_, _))
      .WillByDefault([&buffer, &ack_count](Buffer::Instance& frame, bool) {
        ++ack_count;
        buffer.move(frame);
      });

  driveToCompletion();
  // The PING flood is detected by the server codec.
  EXPECT_THAT(server_wrapper_->status_,
              HasStatusMessage("Too many control frames in the outbound queue."));
  EXPECT_TRUE(isBufferFloodError(server_wrapper_->status_));
  EXPECT_EQ(1, server_stats_store_.counter("http2.outbound_control_flood").value());
}

// Verify that codec allows PING flood when mitigation is disabled
TEST_P(Http2CodecImplTest, PingFloodMitigationDisabled) {
  max_outbound_control_frames_ = 2147483647;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  // Send one frame above the outbound control queue size limit
  for (uint32_t i = 0; i < CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_CONTROL_FRAMES + 1;
       ++i) {
    submitPing(client_, i);
  }

  EXPECT_CALL(server_connection_, write(_, _))
      .Times(CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_CONTROL_FRAMES + 1);
  EXPECT_NO_THROW(driveToCompletion());
}

// Verify that outbound control frame counter decreases when send buffer is drained
TEST_P(Http2CodecImplTest, PingFloodCounterReset) {
  // Ping frames are 17 bytes each so 240 full frames and a partial frame fit in the current min
  // size for buffer slices. Setting the limit to 2x+1 the number that fits in a single slice allows
  // the logic below that verifies drain and overflow thresholds.
  static const int kMaxOutboundControlFrames = 481;
  max_outbound_control_frames_ = kMaxOutboundControlFrames;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  for (int i = 0; i < kMaxOutboundControlFrames; ++i) {
    submitPing(client_, i);
  }

  int ack_count = 0;
  Buffer::OwnedImpl buffer;
  ON_CALL(server_connection_, write(_, _))
      .WillByDefault([&buffer, &ack_count](Buffer::Instance& frame, bool) {
        ++ack_count;
        buffer.move(frame);
      });

  // We should be 1 frame under the control frame flood mitigation threshold.
  EXPECT_NO_THROW(driveToCompletion());
  EXPECT_EQ(ack_count, kMaxOutboundControlFrames);

  // Drain floor(kMaxOutboundFrames / 2) slices from the send buffer
  buffer.drain(buffer.length() / 2);

  // Send floor(kMaxOutboundFrames / 2) more pings.
  for (int i = 0; i < kMaxOutboundControlFrames / 2; ++i) {
    submitPing(client_, i);
  }
  // The number of outbound frames should be half of max so the connection should not be
  // terminated.
  EXPECT_NO_THROW(driveToCompletion());
  EXPECT_EQ(ack_count, kMaxOutboundControlFrames + kMaxOutboundControlFrames / 2);

  // 1 more ping frame should overflow the outbound frame limit.
  submitPing(client_, 0);
  driveToCompletion();
  // The server codec should fail when it gets 1 PING too many.
  EXPECT_THAT(server_wrapper_->status_,
              HasStatusMessage("Too many control frames in the outbound queue."));
  EXPECT_TRUE(isBufferFloodError(server_wrapper_->status_));
}

// verify that an upstream local reset counts toward the total outbound frame limit
TEST_P(Http2CodecImplTest, ClientLocalResetCountsTowardOutboundFrameLimit) {
  max_outbound_frames_ = 1;
  initialize();

  Buffer::OwnedImpl buffer;
  ON_CALL(client_connection_, write(_, _)).WillByDefault([&buffer](Buffer::Instance& frame, bool) {
    buffer.move(frame);
  });
  auto* violation_callback =
      new NiceMock<Event::MockSchedulableCallback>(&client_connection_.dispatcher_);

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  ASSERT_OK(request_encoder_->encodeHeaders(request_headers, false));
  EXPECT_FALSE(violation_callback->enabled_);

  request_encoder_->getStream().resetStream(StreamResetReason::LocalReset);

  const auto& stats = client_->http2CodecStats();
  EXPECT_TRUE(violation_callback->enabled_);
  EXPECT_EQ(1, stats.tx_reset_.value());
  EXPECT_EQ(1, stats.outbound_flood_.value());
  EXPECT_EQ(0, stats.outbound_control_frames_active_.value());
}

// verify that protocol errors and codec-generated resets count toward the control frame limit
TEST_P(Http2CodecImplTest, ClientProtocolResetsCountTowardOutboundControlFrameLimit) {
  initialize();

  Buffer::OwnedImpl buffer;
  ON_CALL(client_connection_, write(_, _)).WillByDefault([&buffer](Buffer::Instance& frame, bool) {
    buffer.move(frame);
  });

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  ASSERT_OK(request_encoder_->encodeHeaders(request_headers, false));
  request_encoder_->getStream().resetStream(StreamResetReason::ProtocolError);

  const auto& stats = client_->http2CodecStats();
  EXPECT_EQ(1, stats.outbound_control_frames_active_.value());

  auto& encoder = client_->newStream(response_decoder_);
  ASSERT_OK(encoder.encodeHeaders(request_headers, false));
  const auto stream_id = encoder.getStream().codecStreamId();
  ASSERT_TRUE(stream_id.has_value());
  client_->adapter()->SubmitRst(stream_id.value(), http2::adapter::Http2ErrorCode::PROTOCOL_ERROR);
  ASSERT_OK(client_->sendPendingFrames());

  EXPECT_EQ(2, stats.tx_reset_.value());
  EXPECT_EQ(2, stats.outbound_control_frames_active_.value());
}

// Verify that codec detects flood of outbound HEADER frames
TEST_P(Http2CodecImplTest, ResponseHeadersFlood) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  int frame_count = 0;
  Buffer::OwnedImpl buffer;
  ON_CALL(server_connection_, write(_, _))
      .WillByDefault([&buffer, &frame_count](Buffer::Instance& frame, bool) {
        ++frame_count;
        buffer.move(frame);
      });

  auto* violation_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);
  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  for (uint32_t i = 0; i < CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES + 1; ++i) {
    EXPECT_NO_THROW(response_encoder_->encodeHeaders(response_headers, false));
  }
  EXPECT_NO_THROW(driveToCompletion());

  EXPECT_TRUE(violation_callback->enabled_);
  EXPECT_CALL(server_connection_, close(Envoy::Network::ConnectionCloseType::NoFlush, _));
  violation_callback->invokeCallback();

  EXPECT_EQ(frame_count, CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES + 1);
  EXPECT_EQ(1, server_stats_store_.counter("http2.outbound_flood").value());
}

// Verify that codec detects flood of outbound DATA frames
TEST_P(Http2CodecImplTest, ResponseDataFlood) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  int frame_count = 0;
  Buffer::OwnedImpl buffer;
  ON_CALL(server_connection_, write(_, _))
      .WillByDefault([&buffer, &frame_count](Buffer::Instance& frame, bool) {
        ++frame_count;
        buffer.move(frame);
      });

  auto* violation_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  response_encoder_->encodeHeaders(response_headers, false);
  // Account for the single HEADERS frame above
  for (uint32_t i = 0; i < CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES; ++i) {
    Buffer::OwnedImpl data("0");
    EXPECT_NO_THROW(response_encoder_->encodeData(data, false));
  }
  EXPECT_NO_THROW(driveToCompletion());

  EXPECT_TRUE(violation_callback->enabled_);
  EXPECT_CALL(server_connection_, close(Envoy::Network::ConnectionCloseType::NoFlush, _));
  violation_callback->invokeCallback();

  EXPECT_EQ(frame_count, CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES + 1);
  EXPECT_EQ(1, server_stats_store_.counter("http2.outbound_flood").value());
}

// Verify that codec allows outbound DATA flood when mitigation is disabled
TEST_P(Http2CodecImplTest, ResponseDataFloodMitigationDisabled) {
  max_outbound_control_frames_ = 2147483647;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  // +2 is to account for HEADERS and PING ACK, that is used to trigger mitigation
  EXPECT_CALL(server_connection_, write(_, _))
      .Times(CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES + 2);
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  EXPECT_CALL(response_decoder_, decodeData(_, false))
      .Times(CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES);
  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  response_encoder_->encodeHeaders(response_headers, false);
  // Account for the single HEADERS frame above
  for (uint32_t i = 0; i < CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES; ++i) {
    Buffer::OwnedImpl data("0");
    EXPECT_NO_THROW(response_encoder_->encodeData(data, false));
  }
  EXPECT_NO_THROW(driveToCompletion());
  // Presently flood mitigation is done only when processing downstream data
  // So we need to send stream from downstream client to trigger mitigation
  submitPing(client_, 0);
  EXPECT_NO_THROW(driveToCompletion());
}

// Verify that outbound frame counter decreases when send buffer is drained
TEST_P(Http2CodecImplTest, ResponseDataFloodCounterReset) {
  static const int kMaxOutboundFrames = 100;
  max_outbound_frames_ = kMaxOutboundFrames;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  int frame_count = 0;
  Buffer::OwnedImpl buffer;
  ON_CALL(server_connection_, write(_, _))
      .WillByDefault([&buffer, &frame_count](Buffer::Instance& frame, bool) {
        ++frame_count;
        buffer.move(frame);
      });

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  response_encoder_->encodeHeaders(response_headers, false);
  // Account for the single HEADERS frame above
  for (uint32_t i = 0; i < kMaxOutboundFrames - 1; ++i) {
    Buffer::OwnedImpl data("0");
    EXPECT_NO_THROW(response_encoder_->encodeData(data, false));
  }
  EXPECT_NO_THROW(driveToCompletion());

  EXPECT_EQ(frame_count, kMaxOutboundFrames);
  // Drain kMaxOutboundFrames / 2 slices from the send buffer
  buffer.drain(buffer.length() / 2);

  auto* violation_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);

  for (uint32_t i = 0; i < kMaxOutboundFrames / 2 + 1; ++i) {
    Buffer::OwnedImpl data("0");
    EXPECT_NO_THROW(response_encoder_->encodeData(data, false));
  }
  EXPECT_NO_THROW(driveToCompletion());

  EXPECT_TRUE(violation_callback->enabled_);
  EXPECT_CALL(server_connection_, close(Envoy::Network::ConnectionCloseType::NoFlush, _));
  violation_callback->invokeCallback();
}

// Verify that control frames are added to the counter of outbound frames of all types.
TEST_P(Http2CodecImplTest, PingStacksWithDataFlood) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  int frame_count = 0;
  Buffer::OwnedImpl buffer;
  ON_CALL(server_connection_, write(_, _))
      .WillByDefault([&buffer, &frame_count](Buffer::Instance& frame, bool) {
        ++frame_count;
        buffer.move(frame);
      });

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  response_encoder_->encodeHeaders(response_headers, false);
  // Account for the single HEADERS frame above
  for (uint32_t i = 0; i < CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES - 1; ++i) {
    Buffer::OwnedImpl data("0");
    EXPECT_NO_THROW(response_encoder_->encodeData(data, false));
  }
  EXPECT_NO_THROW(driveToCompletion());
  // Send one PING frame above the outbound queue size limit
  submitPing(client_, 0);
  driveToCompletion();
  // The server codec should fail when it gets 1 frame too many.
  EXPECT_THAT(server_wrapper_->status_, HasStatusMessage("Too many frames in the outbound queue."));
  EXPECT_TRUE(isBufferFloodError(server_wrapper_->status_));

  EXPECT_EQ(1, server_stats_store_.counter("http2.outbound_flood").value());
}

// Verify that codec detects flood of outbound trailers
TEST_P(Http2CodecImplTest, ResponseTrailersFlood) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  int frame_count = 0;
  Buffer::OwnedImpl buffer;
  ON_CALL(server_connection_, write(_, _))
      .WillByDefault([&buffer, &frame_count](Buffer::Instance& frame, bool) {
        ++frame_count;
        buffer.move(frame);
      });

  auto* violation_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  response_encoder_->encodeHeaders(response_headers, false);
  // Account for the single HEADERS frame above
  for (uint32_t i = 0; i < CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES - 1; ++i) {
    Buffer::OwnedImpl data("0");
    EXPECT_NO_THROW(response_encoder_->encodeData(data, false));
  }
  EXPECT_NO_THROW(driveToCompletion());

  EXPECT_FALSE(violation_callback->enabled_);
  EXPECT_NO_THROW(response_encoder_->encodeTrailers(TestResponseTrailerMapImpl{{"foo", "bar"}}));
  EXPECT_NO_THROW(driveToCompletion());

  EXPECT_TRUE(violation_callback->enabled_);
  EXPECT_CALL(server_connection_, close(Envoy::Network::ConnectionCloseType::NoFlush, _));
  violation_callback->invokeCallback();

  EXPECT_EQ(frame_count, CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES + 1);
  EXPECT_EQ(1, server_stats_store_.counter("http2.outbound_flood").value());
}

// Verify that codec detects flood of outbound METADATA frames
TEST_P(Http2CodecImplTest, MetadataFlood) {
  allow_metadata_ = true;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  int frame_count = 0;
  Buffer::OwnedImpl buffer;
  ON_CALL(server_connection_, write(_, _))
      .WillByDefault([&buffer, &frame_count](Buffer::Instance& frame, bool) {
        ++frame_count;
        buffer.move(frame);
      });

  auto* violation_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  response_encoder_->encodeHeaders(response_headers, false);
  // Account for the single HEADERS frame above
  for (uint32_t i = 0; i < CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES - 1; ++i) {
    Buffer::OwnedImpl data("0");
    EXPECT_NO_THROW(response_encoder_->encodeData(data, false));
  }
  EXPECT_NO_THROW(driveToCompletion());

  EXPECT_FALSE(violation_callback->enabled_);

  MetadataMapVector metadata_map_vector;
  MetadataMap metadata_map = {
      {"header_key1", "header_value1"},
      {"header_key2", "header_value2"},
  };
  MetadataMapPtr metadata_map_ptr = std::make_unique<MetadataMap>(metadata_map);
  metadata_map_vector.push_back(std::move(metadata_map_ptr));

  response_encoder_->encodeMetadata(metadata_map_vector);
  driveToCompletion();

  EXPECT_TRUE(violation_callback->enabled_);
  EXPECT_CALL(server_connection_, close(Envoy::Network::ConnectionCloseType::NoFlush, _));
  violation_callback->invokeCallback();

  EXPECT_EQ(frame_count, CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES + 1);
  EXPECT_EQ(1, server_stats_store_.counter("http2.outbound_flood").value());
}

TEST_P(Http2CodecImplTest, PriorityFloodOverride) {
  max_inbound_priority_frames_per_stream_ = 2147483647;

  priorityFlood();
  EXPECT_NO_THROW(driveToCompletion());
}

TEST_P(Http2CodecImplTest, WindowUpdateFlood) {
  expect_buffered_data_on_teardown_ = true;
  windowUpdateFlood();
  driveToCompletion();
  // The server codec should fail when it gets 1 WINDOW_UPDATE frame too many.
  EXPECT_THAT(server_wrapper_->status_, HasStatusMessage("Too many WINDOW_UPDATE frames"));
  EXPECT_TRUE(isBufferFloodError(server_wrapper_->status_));
}

TEST_P(Http2CodecImplTest, WindowUpdateFloodOverride) {
  max_inbound_window_update_frames_per_data_frame_sent_ = 2147483647;
  windowUpdateFlood();
  EXPECT_NO_THROW(driveToCompletion());
}

TEST_P(Http2CodecImplTest, DataFrameWithPadding) {
  initialize();
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  request_headers.setMethod("POST");
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();
  Http2Frame dataFrame = Http2Frame::makeDataFrameWithPadding(Http2Frame::makeClientStreamId(0),
                                                              "some data with padding", 193);
  Buffer::OwnedImpl data;
  data.add(dataFrame.data(), dataFrame.size());
  server_wrapper_->buffer_.add(std::move(data));
  EXPECT_CALL(request_decoder_, decodeData(_, false));
  driveToCompletion();
  const Http::Status& status = server_wrapper_->status_;
  EXPECT_OK(status);
}

TEST_P(Http2CodecImplTest, EmptyDataFlood) {
  expect_buffered_data_on_teardown_ = true;
  Buffer::OwnedImpl data;
  emptyDataFlood(data);
  server_wrapper_->buffer_.add(std::move(data));
  EXPECT_CALL(request_decoder_, decodeData(_, false));
  driveToCompletion();
  const Http::Status& status = server_wrapper_->status_;
  EXPECT_THAT(status, HasStatusMessage("Too many consecutive frames with an empty payload"));
  EXPECT_TRUE(isInboundFramesWithEmptyPayloadError(status));
}

TEST_P(Http2CodecImplTest, EmptyDataFloodOverride) {
  max_consecutive_inbound_frames_with_empty_payload_ = 2147483647;
  Buffer::OwnedImpl data;
  emptyDataFlood(data);
  server_wrapper_->buffer_.add(std::move(data));
  EXPECT_CALL(request_decoder_, decodeData(_, false))
      .Times(
          CommonUtility::OptionsLimits::DEFAULT_MAX_CONSECUTIVE_INBOUND_FRAMES_WITH_EMPTY_PAYLOAD +
          1);
  driveToCompletion();
  EXPECT_OK(server_wrapper_->status_);
}

// Verify that codec detects flood of outbound frames caused by goAway() method
TEST_P(Http2CodecImplTest, GoAwayCausesOutboundFlood) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  int frame_count = 0;
  Buffer::OwnedImpl buffer;
  ON_CALL(server_connection_, write(_, _))
      .WillByDefault([&buffer, &frame_count](Buffer::Instance& frame, bool) {
        ++frame_count;
        buffer.move(frame);
      });

  auto* violation_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  response_encoder_->encodeHeaders(response_headers, false);
  // Account for the single HEADERS frame above
  for (uint32_t i = 0; i < CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES - 1; ++i) {
    Buffer::OwnedImpl data("0");
    EXPECT_NO_THROW(response_encoder_->encodeData(data, false));
  }
  EXPECT_NO_THROW(driveToCompletion());

  EXPECT_FALSE(violation_callback->enabled_);

  server_->goAway();
  driveToCompletion();

  EXPECT_TRUE(violation_callback->enabled_);
  EXPECT_CALL(server_connection_, close(Envoy::Network::ConnectionCloseType::NoFlush, _));
  violation_callback->invokeCallback();

  EXPECT_EQ(frame_count, CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES + 1);
  EXPECT_EQ(1, server_stats_store_.counter("http2.outbound_flood").value());
}

// Verify that codec detects flood of outbound frames caused by shutdownNotice() method
TEST_P(Http2CodecImplTest, ShutdownNoticeCausesOutboundFlood) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  int frame_count = 0;
  Buffer::OwnedImpl buffer;
  ON_CALL(server_connection_, write(_, _))
      .WillByDefault([&buffer, &frame_count](Buffer::Instance& frame, bool) {
        ++frame_count;
        buffer.move(frame);
      });

  auto* violation_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  response_encoder_->encodeHeaders(response_headers, false);
  // Account for the single HEADERS frame above
  for (uint32_t i = 0; i < CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES - 1; ++i) {
    Buffer::OwnedImpl data("0");
    EXPECT_NO_THROW(response_encoder_->encodeData(data, false));
  }
  EXPECT_NO_THROW(driveToCompletion());

  EXPECT_FALSE(violation_callback->enabled_);

  server_->shutdownNotice();
  driveToCompletion();

  EXPECT_TRUE(violation_callback->enabled_);
  EXPECT_CALL(server_connection_, close(Envoy::Network::ConnectionCloseType::NoFlush, _));
  violation_callback->invokeCallback();

  EXPECT_EQ(frame_count, CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES + 1);
  EXPECT_EQ(1, server_stats_store_.counter("http2.outbound_flood").value());
}

// Verify that codec detects flood of outbound PING frames caused by the keep alive timer
TEST_P(Http2CodecImplTest, KeepAliveCausesOutboundFlood) {
  // set-up server to send PING frames
  constexpr uint32_t interval_ms = 100;
  constexpr uint32_t timeout_ms = 200;
  server_http2_options_.mutable_connection_keepalive()->mutable_interval()->set_nanos(interval_ms *
                                                                                      1000 * 1000);
  server_http2_options_.mutable_connection_keepalive()->mutable_timeout()->set_nanos(timeout_ms *
                                                                                     1000 * 1000);
  server_http2_options_.mutable_connection_keepalive()->mutable_interval_jitter()->set_value(0);
  auto timeout_timer = new NiceMock<Event::MockTimer>(&server_connection_.dispatcher_);
  auto send_timer = new NiceMock<Event::MockTimer>(&server_connection_.dispatcher_);
  EXPECT_CALL(*timeout_timer, disableTimer());
  EXPECT_CALL(*send_timer, enableTimer(std::chrono::milliseconds(interval_ms), _));

  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  int frame_count = 0;
  Buffer::OwnedImpl buffer;
  ON_CALL(server_connection_, write(_, _))
      .WillByDefault([&buffer, &frame_count](Buffer::Instance& frame, bool) {
        ++frame_count;
        buffer.move(frame);
      });

  auto* violation_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  response_encoder_->encodeHeaders(response_headers, false);
  // Pre-fill outbound frame queue 1 away from overflow (account for the single HEADERS frame above)
  for (uint32_t i = 0; i < CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES - 1; ++i) {
    Buffer::OwnedImpl data("0");
    EXPECT_NO_THROW(response_encoder_->encodeData(data, false));
  }
  EXPECT_NO_THROW(driveToCompletion());

  EXPECT_FALSE(violation_callback->enabled_);

  // Trigger sending a PING, which should overflow the outbound frame queue and cause
  // client to be disconnected
  send_timer->invokeCallback();

  EXPECT_TRUE(violation_callback->enabled_);
  EXPECT_CALL(server_connection_, close(Envoy::Network::ConnectionCloseType::NoFlush, _));
  violation_callback->invokeCallback();

  EXPECT_EQ(frame_count, CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES + 1);
  EXPECT_EQ(1, server_stats_store_.counter("http2.outbound_flood").value());
}

// Verify that codec detects flood of RST_STREAM frame caused by resetStream() method
TEST_P(Http2CodecImplTest, ResetStreamCausesOutboundFlood) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  int frame_count = 0;
  Buffer::OwnedImpl buffer;
  ON_CALL(server_connection_, write(_, _))
      .WillByDefault([&buffer, &frame_count](Buffer::Instance& frame, bool) {
        ++frame_count;
        buffer.move(frame);
      });

  auto* violation_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);

  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  response_encoder_->encodeHeaders(response_headers, false);
  // Account for the single HEADERS frame above
  for (uint32_t i = 0; i < CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES - 1; ++i) {
    Buffer::OwnedImpl data("0");
    EXPECT_NO_THROW(response_encoder_->encodeData(data, false));
  }
  EXPECT_NO_THROW(driveToCompletion());

  EXPECT_FALSE(violation_callback->enabled_);
  EXPECT_CALL(server_stream_callbacks_, onResetStream(StreamResetReason::RemoteReset, _));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());

  server_->getStream(1)->resetStream(StreamResetReason::RemoteReset);

  EXPECT_TRUE(violation_callback->enabled_);
  EXPECT_CALL(server_connection_, close(Envoy::Network::ConnectionCloseType::NoFlush, _));
  violation_callback->invokeCallback();

  EXPECT_EQ(frame_count, CommonUtility::OptionsLimits::DEFAULT_MAX_OUTBOUND_FRAMES + 1);
  EXPECT_EQ(1, server_stats_store_.counter("http2.outbound_flood").value());
}

TEST_P(Http2CodecImplTest, ConnectTest) {
  client_http2_options_.set_allow_connect(true);
  server_http2_options_.set_allow_connect(true);
  initialize();
#ifdef ENVOY_ENABLE_UHV
  // TODO(#26490) : this test needs UHV for both client and server
  return;
#endif
  MockStreamCallbacks callbacks;
  request_encoder_->getStream().addCallbacks(callbacks);

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  request_headers.setReferenceKey(Headers::get().Method, Http::Headers::get().MethodValues.Connect);
  request_headers.setReferenceKey(Headers::get().Protocol, "bytestream");
  TestRequestHeaderMapImpl expected_headers;
  expected_headers.setReferenceKey(Headers::get().Host, "host");
  expected_headers.setReferenceKey(Headers::get().Method,
                                   Http::Headers::get().MethodValues.Connect);
  EXPECT_CALL(request_decoder_, decodeHeaders_(HeaderMapEqual(&expected_headers), false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  EXPECT_CALL(callbacks, onResetStream(StreamResetReason::ConnectError, _));
  EXPECT_CALL(server_stream_callbacks_, onResetStream(StreamResetReason::ConnectError, _));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
  response_encoder_->getStream().resetStream(StreamResetReason::ConnectError);
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, ShouldWaitForDeferredBodyToProcessBeforeProcessingTrailers) {
  // We must initialize before dtor, otherwise we'll touch uninitialized
  // members in dtor.
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  // Force the stream to buffer data at the receiving codec.
  server_->getStream(1)->readDisable(true);
  const uint32_t request_body_size = 1024 * 512;
  Buffer::OwnedImpl body(std::string(request_body_size, 'a'));
  request_encoder_->encodeData(body, false);
  driveToCompletion();

  // Now re-enable the stream, and try dispatching trailers to the server.
  // It should buffer those trailers until the buffered data is processed
  // from the callback below.
  auto* process_buffered_data_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);
  EXPECT_FALSE(process_buffered_data_callback->enabled());

  server_->getStream(1)->readDisable(false);

  EXPECT_TRUE(process_buffered_data_callback->enabled());

  // Trailers should be buffered by the codec since there is unprocessed body.
  // Hence we shouldn't invoke decodeTrailers yet.
  EXPECT_CALL(request_decoder_, decodeTrailers_(_)).Times(0);
  request_encoder_->encodeTrailers(TestRequestTrailerMapImpl{{"trailing", "header"}});
  driveToCompletion();

  // Now invoke the deferred processing callback.
  {
    const int num_iterations_before_trailers_processed =
        (request_body_size / server_connection_.bufferLimit()) - 1;
    ASSERT_GT(num_iterations_before_trailers_processed, 0);
    InSequence seq;
    for (int i = 0; i < num_iterations_before_trailers_processed; ++i) {
      EXPECT_CALL(request_decoder_, decodeData(_, false));
      EXPECT_CALL(request_decoder_, decodeTrailers_(_)).Times(0);
      process_buffered_data_callback->invokeCallback();
      EXPECT_TRUE(process_buffered_data_callback->enabled());
    }

    // Now we should process trailers as all data has been decoded.
    EXPECT_CALL(request_decoder_, decodeData(_, false));
    EXPECT_CALL(request_decoder_, decodeTrailers_(_));
    process_buffered_data_callback->invokeCallback();
    EXPECT_FALSE(process_buffered_data_callback->enabled());
  }
}

TEST_P(Http2CodecImplTest, ShouldBufferDeferredBodyNoEndstream) {
  // We must initialize before dtor, otherwise we'll touch uninitialized
  // members in dtor.
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  // Force the stream to buffer data at the receiving codec.
  server_->getStream(1)->readDisable(true);
  Buffer::OwnedImpl body(std::string(1024 * 512, 'a'));
  request_encoder_->encodeData(body, false);
  driveToCompletion();

  // Now re-enable the stream, we should just flush the buffered data without
  // end stream to the upstream.
  auto* process_buffered_data_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);
  EXPECT_FALSE(process_buffered_data_callback->enabled_);

  server_->getStream(1)->readDisable(false);

  EXPECT_TRUE(process_buffered_data_callback->enabled_);

  // Now invoke the deferred processing callback.
  {
    InSequence seq;
    EXPECT_CALL(request_decoder_, decodeData(_, false));
    process_buffered_data_callback->invokeCallback();
  }

  // Dispatch potential frames from server, for example, the window update frames.
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, ShouldBufferDeferredBodyWithEndStream) {
  // We must initialize before dtor, otherwise we'll touch uninitialized
  // members in dtor.
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  // Force the stream to buffer data at the receiving codec.
  server_->getStream(1)->readDisable(true);
  Buffer::OwnedImpl first_part(std::string(1024, 'a'));
  request_encoder_->encodeData(first_part, false);
  driveToCompletion();

  // Finish request in subsequent call.
  Buffer::OwnedImpl final_part(std::string(1024, 'a'));
  request_encoder_->encodeData(final_part, true);
  driveToCompletion();

  auto* process_buffered_data_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);
  EXPECT_FALSE(process_buffered_data_callback->enabled_);

  server_->getStream(1)->readDisable(false);

  EXPECT_TRUE(process_buffered_data_callback->enabled_);

  // Now invoke the deferred processing callback.
  {
    InSequence seq;
    EXPECT_CALL(request_decoder_, decodeData(_, true));
    process_buffered_data_callback->invokeCallback();
  }
}

TEST_P(Http2CodecImplTest,
       ShouldGracefullyHandleBufferedDataConsumedByNetworkEventInsteadOfCallback) {
  // We must initialize before dtor, otherwise we'll touch uninitialized
  // members in dtor.
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  // Force the stream to buffer data at the receiving codec.
  server_->getStream(1)->readDisable(true);
  Buffer::OwnedImpl body(std::string(10000, 'a'));
  request_encoder_->encodeData(body, false);
  driveToCompletion();

  auto* process_buffered_data_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);
  EXPECT_FALSE(process_buffered_data_callback->enabled_);
  server_->getStream(1)->readDisable(false);
  EXPECT_TRUE(process_buffered_data_callback->enabled_);

  // Scoop the buffered data instead by this call to encodeData.
  EXPECT_CALL(request_decoder_, decodeData(_, true));
  request_encoder_->encodeData(body, true);
  driveToCompletion();

  // Deferred processing callback should have nothing to consume.
  {
    InSequence seq;
    EXPECT_CALL(request_decoder_, decodeData(_, _)).Times(0);
    EXPECT_CALL(request_decoder_, decodeTrailers_(_)).Times(0);
    process_buffered_data_callback->invokeCallback();
  }
}

TEST_P(Http2CodecImplTest, CanHandleMultipleBufferedDataProcessingOnAStream) {
  // We must initialize before dtor, otherwise we'll touch uninitialized
  // members in dtor.
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  auto* process_buffered_data_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);

  for (int i = 0; i < 10; ++i) {
    // Repeatedly back up, clearing with the deferred processing callback.
    const bool end_stream = i == 9;
    server_->getStream(1)->readDisable(true);
    Buffer::OwnedImpl body(std::string(1024, 'a'));
    request_encoder_->encodeData(body, end_stream);
    driveToCompletion();

    EXPECT_FALSE(process_buffered_data_callback->enabled_);
    server_->getStream(1)->readDisable(false);
    EXPECT_TRUE(process_buffered_data_callback->enabled_);

    {
      InSequence seq;
      EXPECT_CALL(request_decoder_, decodeData(_, end_stream));
      process_buffered_data_callback->invokeCallback();
      EXPECT_FALSE(process_buffered_data_callback->enabled_);
    }
  }
}

TEST_P(Http2CodecImplTest,
       ShouldOnlyScheduledDeferredProcessingCallbackIfHasBufferedBodyOrTrailers) {
  // We must initialize before dtor, otherwise we'll touch uninitialized
  // members in dtor.
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  auto* process_buffered_data_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);
  EXPECT_FALSE(process_buffered_data_callback->enabled_);
  server_->getStream(1)->readDisable(true);

  // Transitioning to read enabled, since no data pending shouldn't schedule
  // a processing callback.
  server_->getStream(1)->readDisable(false);
  EXPECT_FALSE(process_buffered_data_callback->enabled_);

  server_->getStream(1)->readDisable(true);
  const uint32_t request_body_size = 1024 * 512;
  Buffer::OwnedImpl body(std::string(request_body_size, 'a'));
  request_encoder_->encodeData(body, false);
  driveToCompletion();

  // Transitioning to read enable with data pending should lead to scheduling
  // a processing callback.
  EXPECT_FALSE(process_buffered_data_callback->enabled_);
  server_->getStream(1)->readDisable(false);
  EXPECT_TRUE(process_buffered_data_callback->enabled_);

  // Now invoke the deferred processing callback until we drain buffered data.
  {
    InSequence seq;
    int num_iterations_to_drain_data = request_body_size / server_connection_.bufferLimit();
    for (int i = 0; i < num_iterations_to_drain_data; ++i) {
      EXPECT_CALL(request_decoder_, decodeData(_, false));
      process_buffered_data_callback->invokeCallback();
      if (i == num_iterations_to_drain_data - 1) {
        EXPECT_FALSE(process_buffered_data_callback->enabled());
      } else {
        EXPECT_TRUE(process_buffered_data_callback->enabled());
      }
    }
  }

  // Enable and disable, since no data nothing should be scheduled.
  server_->getStream(1)->readDisable(true);
  server_->getStream(1)->readDisable(false);
  EXPECT_FALSE(process_buffered_data_callback->enabled_);

  server_->getStream(1)->readDisable(true);
  // Send trailers, when we transition to read enabled we should schedule.
  request_encoder_->encodeTrailers(TestRequestTrailerMapImpl{{"trailing", "header"}});
  driveToCompletion();
  server_->getStream(1)->readDisable(false);
  EXPECT_TRUE(process_buffered_data_callback->enabled_);

  // Now invoke the deferred processing callback.
  {
    InSequence seq;
    EXPECT_CALL(request_decoder_, decodeTrailers_(_));
    process_buffered_data_callback->invokeCallback();
    // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
    EXPECT_FALSE(process_buffered_data_callback->enabled_);
  }
}

TEST_P(Http2CodecImplTest, ShouldTrackWhichStreamLeastRecentlyEncodedIfDeferProcessingEnabled) {
  allow_metadata_ = true;

  // We must initialize before dtor, otherwise we'll touch uninitialized
  // members in dtor.
  initialize();

  // Check headers
  RequestEncoder* request_encoder1 = request_encoder_;
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder1->encodeHeaders(request_headers, false));
  driveToCompletion();
  // The stream just created should be the only active stream.
  EXPECT_THAT(getActiveStreamsIds(*client_), ElementsAre(1));
  EXPECT_THAT(getActiveStreamsIds(*server_), ElementsAre(1));
  ResponseEncoder* response_encoder1 = response_encoder_;

  RequestEncoder* request_encoder2 = &client_->newStream(response_decoder_);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder2->encodeHeaders(request_headers, false));
  driveToCompletion();
  // The newest stream created should come first as on the client
  // side we most recently encoded on the http2 connection with
  // that stream.
  EXPECT_THAT(getActiveStreamsIds(*client_), ElementsAre(3, 1));
  // On the server side (where no encoding has yet been done), we
  // just have prepended streams to the list.
  EXPECT_THAT(getActiveStreamsIds(*server_), ElementsAre(3, 1));

  // Check body
  Buffer::OwnedImpl body{"some data"};
  EXPECT_CALL(request_decoder_, decodeData(_, false));
  request_encoder1->encodeData(body, false);
  driveToCompletion();
  // The first request should be at the front of the active streams list as it
  // just encoded above.
  EXPECT_THAT(getActiveStreamsIds(*client_), ElementsAre(1, 3));

  // Check metadata
  MetadataMapVector metadata_map_vector;
  const MetadataMap metadata_map = {
      {"header_key1", "header_value1"},
  };
  metadata_map_vector.push_back(std::make_unique<MetadataMap>(metadata_map));

  EXPECT_CALL(request_decoder_, decodeMetadata_(_));
  request_encoder2->encodeMetadata(metadata_map_vector);
  driveToCompletion();
  // The second request should be at the front of the active streams list as it
  // just encoded above.
  EXPECT_THAT(getActiveStreamsIds(*client_), ElementsAre(3, 1));

  // Check trailers
  EXPECT_CALL(request_decoder_, decodeTrailers_(_));
  request_encoder1->encodeTrailers(TestRequestTrailerMapImpl{{"trailing", "header"}});
  driveToCompletion();
  // The first request should be at the front of the active streams list as it
  // just encoded above.
  EXPECT_THAT(getActiveStreamsIds(*client_), ElementsAre(1, 3));

  // Check headers from server side
  TestResponseHeaderMapImpl response_headers{{":status", "200"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  response_encoder1->encodeHeaders(response_headers, false);
  driveToCompletion();
  // The first response should be at the front of the active streams list as it
  // just encoded above.
  EXPECT_THAT(getActiveStreamsIds(*server_), ElementsAre(1, 3));
}

// Regression test for reentrant encoding during connection-level watermark callbacks. The callback
// fanout must tolerate an encode operation reordering active_streams_ while still notifying every
// stream exactly once in the original order.
TEST_P(Http2CodecImplTest, LowWatermarkCallbackCanReorderActiveStreams) {
  initialize();

  RequestEncoder* request_encoder1 = request_encoder_;
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder1->encodeHeaders(request_headers, false));
  driveToCompletion();

  RequestEncoder* request_encoder2 = &client_->newStream(response_decoder_);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder2->encodeHeaders(request_headers, false));
  driveToCompletion();

  RequestEncoder* request_encoder3 = &client_->newStream(response_decoder_);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder3->encodeHeaders(request_headers, false));
  driveToCompletion();

  EXPECT_THAT(getActiveStreamsIds(*client_), ElementsAre(5, 3, 1));

  MockStreamCallbacks callbacks1;
  MockStreamCallbacks callbacks2;
  MockStreamCallbacks callbacks3;
  request_encoder1->getStream().addCallbacks(callbacks1);
  request_encoder2->getStream().addCallbacks(callbacks2);
  request_encoder3->getStream().addCallbacks(callbacks3);

  Buffer::OwnedImpl high_watermark_data("a");
  EXPECT_CALL(request_decoder_, decodeData(_, false));
  EXPECT_CALL(callbacks1, onAboveWriteBufferHighWatermark()).WillOnce([&]() {
    request_encoder1->encodeData(high_watermark_data, false);
  });
  EXPECT_CALL(callbacks2, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(callbacks3, onAboveWriteBufferHighWatermark());
  client_->onUnderlyingConnectionAboveWriteBufferHighWatermark();
  EXPECT_THAT(getActiveStreamsIds(*client_), ElementsAre(1, 5, 3));
  driveToCompletion();

  Buffer::OwnedImpl low_watermark_data("a");
  EXPECT_CALL(request_decoder_, decodeData(_, false));
  EXPECT_CALL(callbacks2, onBelowWriteBufferLowWatermark()).WillOnce([&]() {
    request_encoder2->encodeData(low_watermark_data, false);
  });
  EXPECT_CALL(callbacks1, onBelowWriteBufferLowWatermark());
  EXPECT_CALL(callbacks3, onBelowWriteBufferLowWatermark());
  client_->onUnderlyingConnectionBelowWriteBufferLowWatermark();
  EXPECT_THAT(getActiveStreamsIds(*client_), ElementsAre(3, 1, 5));
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, ChunksLargeBodyDuringDeferredProcessing) {
  server_settings_.emplace(smallWindowHttp2Settings());
  // We must initialize before dtor, otherwise we'll touch uninitialized
  // members in dtor.
  initialize();

  // Start request
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  // Check buffer assumptions
  uint32_t initial_stream_window = getStreamReceiveWindowLimit(server_, 1);
  ASSERT_EQ(initial_stream_window, 65535);
  EXPECT_EQ(server_->getStream(1)->bufferLimit(), initial_stream_window);
  uint32_t chunk_size = server_connection_.bufferLimit();
  ASSERT_EQ(chunk_size, 16384);

  // Fill the receive buffer with over a chunk of data.
  server_->getStream(1)->readDisable(true);
  Buffer::OwnedImpl body(std::string(initial_stream_window, 'a'));
  request_encoder_->encodeData(body, false);
  double data_to_drain = initial_stream_window;
  driveToCompletion();

  // Read enable to grant additional window to the other side.
  auto* process_buffered_data_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);
  server_->getStream(1)->readDisable(false);
  driveToCompletion();

  // Read disable without the stream having a chance to drain,
  // allowing us to accumulate more than chunk size in buffer.
  server_->getStream(1)->readDisable(true);
  body.add(std::string(10000, 'a'));
  data_to_drain += 10000;
  request_encoder_->encodeData(body, true);
  driveToCompletion();

  // Process chunk
  server_->getStream(1)->readDisable(false);
  {
    InSequence seq;
    // Drain data
    int num_iterations_to_drain_data = std::ceil(data_to_drain / server_connection_.bufferLimit());
    for (int i = 0; i < num_iterations_to_drain_data - 1; ++i) {
      // Check chunking, should not send the end stream.
      EXPECT_CALL(request_decoder_, decodeData(_, false))
          .WillRepeatedly([chunk_size](Buffer::Instance& buffer, bool) {
            EXPECT_EQ(buffer.length(), chunk_size);
          });
      process_buffered_data_callback->invokeCallback();
      // Should schedule another call since we still have data to drain.
      EXPECT_TRUE(process_buffered_data_callback->enabled_);
    }

    EXPECT_CALL(request_decoder_, decodeData(_, true));
    process_buffered_data_callback->invokeCallback();
    // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
    EXPECT_FALSE(process_buffered_data_callback->enabled_);
  }
}

TEST_P(Http2CodecImplTest, ChunkingCanOccurFromFdEvent) {
  server_settings_.emplace(smallWindowHttp2Settings());
  // We must initialize before dtor, otherwise we'll touch uninitialized
  // members in dtor.
  initialize();

  // Start request
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  // Check buffer assumptions
  uint32_t initial_stream_window = getStreamReceiveWindowLimit(server_, 1);
  ASSERT_EQ(initial_stream_window, 65535);
  EXPECT_EQ(server_->getStream(1)->bufferLimit(), initial_stream_window);
  uint32_t chunk_size = server_connection_.bufferLimit();
  ASSERT_EQ(chunk_size, 16384);

  // Fill the receive buffer with over a stream window worth of data.
  server_->getStream(1)->readDisable(true);
  Buffer::OwnedImpl body(std::string(initial_stream_window, 'a'));
  request_encoder_->encodeData(body, false);
  double data_to_drain = initial_stream_window;
  driveToCompletion();

  // Read enable to grant additional window to the other side.
  // The allocated callback will be owned by the stream when read enabled.
  auto* process_buffered_data_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);
  server_->getStream(1)->readDisable(false);
  driveToCompletion();

  {
    InSequence seq;
    body.add(std::string(10000, 'a'));
    data_to_drain += 10000;
    // Check chunking, should not send the end stream.
    EXPECT_CALL(request_decoder_, decodeData(_, false))
        .WillRepeatedly([chunk_size, &data_to_drain](Buffer::Instance& buffer, bool) {
          EXPECT_EQ(buffer.length(), chunk_size);
          data_to_drain -= buffer.length();
        });
    request_encoder_->encodeData(body, true);
    driveToCompletion();

    // Drain data
    int num_iterations_to_drain_data = std::ceil(data_to_drain / server_connection_.bufferLimit());
    for (int i = 0; i < num_iterations_to_drain_data; ++i) {
      if (i == num_iterations_to_drain_data - 1) {
        EXPECT_CALL(request_decoder_, decodeData(_, true));
        process_buffered_data_callback->invokeCallback();
        EXPECT_FALSE(process_buffered_data_callback->enabled());
      } else {
        process_buffered_data_callback->invokeCallback();
        EXPECT_TRUE(process_buffered_data_callback->enabled());
      }
    }
  }
} // NOLINT(clang-analyzer-cplusplus.NewDeleteLeaks)

TEST_P(Http2CodecImplTest, ChunkProcessingShouldNotScheduleIfReadDisabled) {
  server_settings_.emplace(smallWindowHttp2Settings());
  // We must initialize before dtor, otherwise we'll touch uninitialized
  // members in dtor.
  initialize();

  // Start request
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  // Check buffer assumptions
  uint32_t initial_stream_window = getStreamReceiveWindowLimit(server_, 1);
  ASSERT_EQ(initial_stream_window, 65535);
  EXPECT_EQ(server_->getStream(1)->bufferLimit(), initial_stream_window);
  uint32_t chunk_size = server_connection_.bufferLimit();
  ASSERT_EQ(chunk_size, 16384);

  // Fill the receive buffer with over a chunk of data.
  server_->getStream(1)->readDisable(true);
  Buffer::OwnedImpl body(std::string(initial_stream_window, 'a'));
  request_encoder_->encodeData(body, false);
  driveToCompletion();

  // Read enable to grant additional window to the other side.
  auto* process_buffered_data_callback =
      new NiceMock<Event::MockSchedulableCallback>(&server_connection_.dispatcher_);
  server_->getStream(1)->readDisable(false);
  driveToCompletion();

  // Read disable without the stream having a chance to drain,
  // allowing us to accumulate more than chunk size in buffer.
  server_->getStream(1)->readDisable(true);
  body.add(std::string(10000, 'a'));
  request_encoder_->encodeData(body, true);
  driveToCompletion();

  // Process chunk
  server_->getStream(1)->readDisable(false);
  {
    InSequence seq;
    // Check chunking, should not send the end stream.
    EXPECT_CALL(request_decoder_, decodeData(_, false))
        .WillOnce([&](Buffer::Instance& buffer, bool) {
          EXPECT_EQ(buffer.length(), chunk_size);
          server_->getStream(1)->readDisable(true);
        });
    process_buffered_data_callback->invokeCallback();

    // Should not have schedule another call since we read disabled during
    // decoding the other chunk.
    EXPECT_FALSE(process_buffered_data_callback->enabled());

    // Read enable to process final chunk.
    server_->getStream(1)->readDisable(false);
    EXPECT_TRUE(process_buffered_data_callback->enabled());
  }
}

TEST_P(Http2CodecImplTest, ServerDispatchLoadShedPointCanCauseServerToSendGoAway) {
  Runtime::maybeSetRuntimeGuard("envoy.reloadable_features.http2_fix_goaway_loadshed_point", false);
  initialize();
  ASSERT_EQ(0, server_stats_store_.counter("http2.goaway_sent").value());

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(server_->server_go_away_on_dispatch, shouldShedLoad()).WillOnce(Return(true));
  EXPECT_CALL(client_callbacks_, onGoAway(_));

  if (http2_implementation_ == Http2Impl::Oghttp2) {
    EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
    EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  } else {
    // nghttp2 does not raise the headers to the decoder.
    EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  }
  driveToCompletion();

  EXPECT_EQ(1, server_stats_store_.counter("http2.goaway_sent").value());
}

TEST_P(Http2CodecImplTest, ServerDispatchLoadShedPointSendGoAwayAndClose) {
  Runtime::maybeSetRuntimeGuard("envoy.reloadable_features.http2_fix_goaway_loadshed_point", false);
  expect_buffered_data_on_teardown_ = true;

  initialize();
  ASSERT_EQ(0, server_stats_store_.counter("http2.goaway_sent").value());

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(server_->server_go_away_and_close_on_dispatch, shouldShedLoad())
      .WillOnce(Return(true));
  EXPECT_CALL(client_callbacks_, onGoAway(_));

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _)).Times(0);
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));

  driveToCompletion();

  EXPECT_EQ(1, server_stats_store_.counter("http2.goaway_sent").value());
}

TEST_P(Http2CodecImplTest, ServerDispatchLoadShedPointsAreOnlyConsultedOncePerDispatch) {
  Runtime::maybeSetRuntimeGuard("envoy.reloadable_features.http2_fix_goaway_loadshed_point", false);

  initialize();

  int times_shed_load_goaway_invoked = 0;
  EXPECT_CALL(server_->server_go_away_on_dispatch, shouldShedLoad())
      .WillRepeatedly([&times_shed_load_goaway_invoked]() {
        ++times_shed_load_goaway_invoked;
        return false;
      });
  int times_shed_load_goaway_and_close_invoked = 0;
  EXPECT_CALL(server_->server_go_away_and_close_on_dispatch, shouldShedLoad())
      .WillRepeatedly([&times_shed_load_goaway_and_close_invoked]() {
        ++times_shed_load_goaway_and_close_invoked;
        return false;
      });

  // Drive new streams to be created within a single server dispatch.
  const int num_streams_to_create = 20;
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);

  std::vector<RequestEncoder*> request_encoders;
  std::vector<ResponseEncoder*> response_encoders;
  request_encoders.reserve(num_streams_to_create);
  response_encoders.reserve(num_streams_to_create);
  for (int i = 0; i < num_streams_to_create; ++i) {
    request_encoders.push_back(&client_->newStream(response_decoder_));
    EXPECT_CALL(server_callbacks_, newStream(_, _))
        .WillRepeatedly([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
          response_encoders.push_back(&encoder);
          encoder.getStream().addCallbacks(server_stream_callbacks_);
          return request_decoder_;
        });

    EXPECT_OK(request_encoders[i]->encodeHeaders(request_headers, true));
  }

  // All the newly created streams are queued in the connection buffer.
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true)).Times(num_streams_to_create);
  driveToCompletion();
  EXPECT_EQ(1, times_shed_load_goaway_invoked);
  EXPECT_EQ(1, times_shed_load_goaway_and_close_invoked);
  EXPECT_EQ(0, server_stats_store_.counter("http2.goaway_sent").value());
}

TEST_P(Http2CodecImplTest, ServerBeginHeadersLoadShedPointResetsStream) {
  initialize();
  ASSERT_EQ(0, server_stats_store_.counter("http2.stream_refused_errors").value());

  MockStreamCallbacks client_stream_callbacks;
  request_encoder_->getStream().addCallbacks(client_stream_callbacks);

  EXPECT_CALL(server_->server_reset_stream_on_begin_headers, shouldShedLoad())
      .WillOnce(Return(true));
  EXPECT_CALL(client_stream_callbacks,
              onResetStream(StreamResetReason::RemoteRefusedStreamReset, _));

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  EXPECT_EQ(1, server_stats_store_.counter("http2.stream_refused_errors").value());

  // Verify that the connection remains alive and a subsequent request is admitted when
  // shouldShedLoad() returns false.
  MockResponseDecoder response_decoder2;
  RequestEncoder* request_encoder2 = &client_->newStream(response_decoder2);
  MockStreamCallbacks client_stream_callbacks2;
  request_encoder2->getStream().addCallbacks(client_stream_callbacks2);

  EXPECT_CALL(server_->server_reset_stream_on_begin_headers, shouldShedLoad())
      .WillOnce(Return(false));
  EXPECT_CALL(server_callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder_ = &encoder;
        encoder.getStream().addCallbacks(server_stream_callbacks_);
        return request_decoder_;
      });
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true)).WillOnce([&]() -> void {
    TestResponseHeaderMapImpl response_headers{{":status", "200"}};
    response_encoder_->encodeHeaders(response_headers, true);
  });
  EXPECT_CALL(response_decoder2, decodeHeaders_(_, true));

  EXPECT_OK(request_encoder2->encodeHeaders(request_headers, true));
  driveToCompletion();

  EXPECT_EQ(1, server_stats_store_.counter("http2.stream_refused_errors").value());
}

TEST_P(Http2CodecImplTest, CheckHeaderPaddedWhitespaceValidation) {
  // Per https://datatracker.ietf.org/doc/html/rfc9113#section-8.2.1,
  // leading & trailing whitespace characters in headers are not valid, but this is a new
  // validation and may break existing deployments.
  stream_error_on_invalid_http_messaging_ = true;
  initialize();

  std::string header_value{" foo "};
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  HeaderString header_string("bar");
  setHeaderStringUnvalidated(header_string, header_value);
  request_headers.addViaMove(HeaderString(absl::string_view("bar")), std::move(header_string));

  MockResponseDecoder response_decoder;
  RequestEncoder* request_encoder = &client_->newStream(response_decoder);
  StreamEncoder* response_encoder;
  MockStreamCallbacks server_stream_callbacks;
  MockRequestDecoder request_decoder;

  setupRequestDecoderMock(request_decoder);
  EXPECT_CALL(server_callbacks_, newStream(_, _))
      .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        response_encoder = &encoder;
        encoder.getStream().addCallbacks(server_stream_callbacks);
        return request_decoder;
      });

  // Codec should accept request with padded header value
  EXPECT_CALL(request_decoder, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder->encodeHeaders(request_headers, true));
  EXPECT_CALL(server_stream_callbacks, onResetStream(_, _)).Times(0);
  driveToCompletion();
}

TEST_P(Http2CodecImplTest, CheckHeaderValueValidation) {
  // Valid characters in HTTP headers per https://www.rfc-editor.org/rfc/rfc7230#section-3.2
  // However this does not allow obsolete line folding
  static const int ValidHeaderValueChars[] = {
      0 /* NUL  */, 0 /* SOH  */, 0 /* STX  */, 0 /* ETX  */,
      0 /* EOT  */, 0 /* ENQ  */, 0 /* ACK  */, 0 /* BEL  */,
      0 /* BS   */, 1 /* HT   */, 0 /* LF   */, 0 /* VT   */,
      0 /* FF   */, 0 /* CR   */, 0 /* SO   */, 0 /* SI   */,
      0 /* DLE  */, 0 /* DC1  */, 0 /* DC2  */, 0 /* DC3  */,
      0 /* DC4  */, 0 /* NAK  */, 0 /* SYN  */, 0 /* ETB  */,
      0 /* CAN  */, 0 /* EM   */, 0 /* SUB  */, 0 /* ESC  */,
      0 /* FS   */, 0 /* GS   */, 0 /* RS   */, 0 /* US   */,
      1 /* SPC  */, 1 /* !    */, 1 /* "    */, 1 /* #    */,
      1 /* $    */, 1 /* %    */, 1 /* &    */, 1 /* '    */,
      1 /* (    */, 1 /* )    */, 1 /* *    */, 1 /* +    */,
      1 /* ,    */, 1 /* -    */, 1 /* . */,    1 /* /    */,
      1 /* 0    */, 1 /* 1    */, 1 /* 2    */, 1 /* 3    */,
      1 /* 4    */, 1 /* 5    */, 1 /* 6    */, 1 /* 7    */,
      1 /* 8    */, 1 /* 9    */, 1 /* :    */, 1 /* ;    */,
      1 /* <    */, 1 /* =    */, 1 /* >    */, 1 /* ?    */,
      1 /* @    */, 1 /* A    */, 1 /* B    */, 1 /* C    */,
      1 /* D    */, 1 /* E    */, 1 /* F    */, 1 /* G    */,
      1 /* H    */, 1 /* I    */, 1 /* J    */, 1 /* K    */,
      1 /* L    */, 1 /* M    */, 1 /* N    */, 1 /* O    */,
      1 /* P    */, 1 /* Q    */, 1 /* R    */, 1 /* S    */,
      1 /* T    */, 1 /* U    */, 1 /* V    */, 1 /* W    */,
      1 /* X    */, 1 /* Y    */, 1 /* Z    */, 1 /* [    */,
      1 /* \    */, 1 /* ]    */, 1 /* ^    */, 1 /* _    */,
      1 /* `    */, 1 /* a    */, 1 /* b    */, 1 /* c    */,
      1 /* d    */, 1 /* e    */, 1 /* f    */, 1 /* g    */,
      1 /* h    */, 1 /* i    */, 1 /* j    */, 1 /* k    */,
      1 /* l    */, 1 /* m    */, 1 /* n    */, 1 /* o    */,
      1 /* p    */, 1 /* q    */, 1 /* r    */, 1 /* s    */,
      1 /* t    */, 1 /* u    */, 1 /* v    */, 1 /* w    */,
      1 /* x    */, 1 /* y    */, 1 /* z    */, 1 /* {    */,
      1 /* |    */, 1 /* }    */, 1 /* ~    */, 0 /* DEL  */,
      1 /* 0x80 */, 1 /* 0x81 */, 1 /* 0x82 */, 1 /* 0x83 */,
      1 /* 0x84 */, 1 /* 0x85 */, 1 /* 0x86 */, 1 /* 0x87 */,
      1 /* 0x88 */, 1 /* 0x89 */, 1 /* 0x8a */, 1 /* 0x8b */,
      1 /* 0x8c */, 1 /* 0x8d */, 1 /* 0x8e */, 1 /* 0x8f */,
      1 /* 0x90 */, 1 /* 0x91 */, 1 /* 0x92 */, 1 /* 0x93 */,
      1 /* 0x94 */, 1 /* 0x95 */, 1 /* 0x96 */, 1 /* 0x97 */,
      1 /* 0x98 */, 1 /* 0x99 */, 1 /* 0x9a */, 1 /* 0x9b */,
      1 /* 0x9c */, 1 /* 0x9d */, 1 /* 0x9e */, 1 /* 0x9f */,
      1 /* 0xa0 */, 1 /* 0xa1 */, 1 /* 0xa2 */, 1 /* 0xa3 */,
      1 /* 0xa4 */, 1 /* 0xa5 */, 1 /* 0xa6 */, 1 /* 0xa7 */,
      1 /* 0xa8 */, 1 /* 0xa9 */, 1 /* 0xaa */, 1 /* 0xab */,
      1 /* 0xac */, 1 /* 0xad */, 1 /* 0xae */, 1 /* 0xaf */,
      1 /* 0xb0 */, 1 /* 0xb1 */, 1 /* 0xb2 */, 1 /* 0xb3 */,
      1 /* 0xb4 */, 1 /* 0xb5 */, 1 /* 0xb6 */, 1 /* 0xb7 */,
      1 /* 0xb8 */, 1 /* 0xb9 */, 1 /* 0xba */, 1 /* 0xbb */,
      1 /* 0xbc */, 1 /* 0xbd */, 1 /* 0xbe */, 1 /* 0xbf */,
      1 /* 0xc0 */, 1 /* 0xc1 */, 1 /* 0xc2 */, 1 /* 0xc3 */,
      1 /* 0xc4 */, 1 /* 0xc5 */, 1 /* 0xc6 */, 1 /* 0xc7 */,
      1 /* 0xc8 */, 1 /* 0xc9 */, 1 /* 0xca */, 1 /* 0xcb */,
      1 /* 0xcc */, 1 /* 0xcd */, 1 /* 0xce */, 1 /* 0xcf */,
      1 /* 0xd0 */, 1 /* 0xd1 */, 1 /* 0xd2 */, 1 /* 0xd3 */,
      1 /* 0xd4 */, 1 /* 0xd5 */, 1 /* 0xd6 */, 1 /* 0xd7 */,
      1 /* 0xd8 */, 1 /* 0xd9 */, 1 /* 0xda */, 1 /* 0xdb */,
      1 /* 0xdc */, 1 /* 0xdd */, 1 /* 0xde */, 1 /* 0xdf */,
      1 /* 0xe0 */, 1 /* 0xe1 */, 1 /* 0xe2 */, 1 /* 0xe3 */,
      1 /* 0xe4 */, 1 /* 0xe5 */, 1 /* 0xe6 */, 1 /* 0xe7 */,
      1 /* 0xe8 */, 1 /* 0xe9 */, 1 /* 0xea */, 1 /* 0xeb */,
      1 /* 0xec */, 1 /* 0xed */, 1 /* 0xee */, 1 /* 0xef */,
      1 /* 0xf0 */, 1 /* 0xf1 */, 1 /* 0xf2 */, 1 /* 0xf3 */,
      1 /* 0xf4 */, 1 /* 0xf5 */, 1 /* 0xf6 */, 1 /* 0xf7 */,
      1 /* 0xf8 */, 1 /* 0xf9 */, 1 /* 0xfa */, 1 /* 0xfb */,
      1 /* 0xfc */, 1 /* 0xfd */, 1 /* 0xfe */, 1 /* 0xff */
  };

  stream_error_on_invalid_http_messaging_ = true;

  setupRequestDecoderMock(request_decoder_);
  initialize();

#ifdef ENVOY_ENABLE_UHV
  // With UHV the client codec does not validate the headers it encodes (UHV does it before
  // encoding), so the invalid values reach the server codec, which rejects them.
  constexpr bool kClientValidatesEncodedHeaders = false;
  // UHV does not appear to reject some header value chars.
  if (http2_implementation_ == Http2Impl::Oghttp2) {
    GTEST_SKIP();
  }
#else
  // The client codec rejects invalid header keys and values in encodeHeaders().
  constexpr bool kClientValidatesEncodedHeaders = true;
#endif

  // Change one character in the header value and verify that codec correctly
  // accepts or rejects based on the table above.
  std::string header_value{"aaaaaaaa"};
  for (int i = 0; i <= 0xff; ++i) {
    if (i == 0 && http2_implementation_ == Http2Impl::Oghttp2) {
      // oghttp2 fails this specific case for now.
      continue;
    }

    TestRequestHeaderMapImpl request_headers;
    HttpTestUtility::addDefaultHeaders(request_headers);
    header_value[2] = static_cast<char>(i);

    SCOPED_TRACE(absl::StrCat("header value: [", absl::CEscape(header_value), "]"));

    HeaderString header_string("a");
    setHeaderStringUnvalidated(header_string, header_value);
    request_headers.addViaMove(HeaderString(absl::string_view("foo")), std::move(header_string));

    MockResponseDecoder response_decoder;
    RequestEncoder* request_encoder = &client_->newStream(response_decoder);
    StreamEncoder* response_encoder;
    MockStreamCallbacks server_stream_callbacks;
    MockRequestDecoder request_decoder;

    if (!ValidHeaderValueChars[i] && kClientValidatesEncodedHeaders) {
      // The client codec rejects the invalid header value in encodeHeaders(), so nothing is
      // written and the server never sees a new stream.
      EXPECT_THAT(request_encoder->encodeHeaders(request_headers, true),
                  HasStatusMessage(testing::HasSubstr("invalid header value for: foo")));
      driveToCompletion();
      continue;
    }

    setupRequestDecoderMock(request_decoder);
    EXPECT_CALL(server_callbacks_, newStream(_, _))
        .WillOnce([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
          response_encoder = &encoder;
          encoder.getStream().addCallbacks(server_stream_callbacks);
          return request_decoder;
        });

    // Codec should reject request with invalid header value and not call decodeHeaders
    // on the receiving side.
    EXPECT_CALL(request_decoder, decodeHeaders_(_, true)).Times(ValidHeaderValueChars[i]);
    if (!ValidHeaderValueChars[i]) {
      // Also invalid requests are expected to be reset
      EXPECT_CALL(server_stream_callbacks, onResetStream(StreamResetReason::LocalReset, _));
    }
    EXPECT_OK(request_encoder->encodeHeaders(request_headers, true));
    driveToCompletion();
  }
}

TEST_P(Http2CodecImplTest, BadResponseHeader) {
  initialize();
#ifdef ENVOY_ENABLE_UHV
  // TODO(#26490): this test needs UHV for both client and server codecs
  return;
#endif

  InSequence s;
  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  request_headers.setMethod("POST");

  // Encode request headers.
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  // { is illegal in header name
  TestResponseHeaderMapImpl response_headers{{":status", "200"}, {"foo{bar", "baz"}};

  // Encode response headers.
#ifdef ENVOY_ENABLE_UHV
  // Header validation is done by the CodecClient after header map is fully parsed.
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, _))
      .WillOnce([this](ResponseHeaderMapPtr& headers, bool) -> void {
        auto result = header_validator_->validateResponseHeaders(*headers);
        ASSERT_FALSE(result.ok());
      });
#else
  // The decodeHeaders on the client side will not be called due to protocol error
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, _)).Times(0);
  // Since the client coded will trigger a protocol error, its buffer
  // will not be fully drained
  expect_buffered_data_on_teardown_ = true;
#endif
  response_encoder_->encodeHeaders(response_headers, true);

  driveToCompletion();

#ifdef ENVOY_ENABLE_UHV
  // In case of UHV dispatching frames will be successful and connection is closed
  // by the codec client.
  EXPECT_OK(client_wrapper_->status_);
  EXPECT_EQ(1, server_stats_store_.counter("http2.rx_messaging_error").value());
#else
  EXPECT_THAT(client_wrapper_->status_, Not(IsOk()));
  EXPECT_TRUE(isCodecProtocolError(client_wrapper_->status_));
  EXPECT_EQ(1, client_stats_store_.counter("http2.rx_messaging_error").value());
#endif
  EXPECT_OK(server_wrapper_->status_);
}

// A request with a pseudo-header after a regular header is malformed (RFC 9113 section 8.3).
TEST_P(Http2CodecImplTest, PseudoHeaderAfterRegularHeaderInRequest) {
  initialize();
  driveToCompletion();

  const Http2Frame request = Http2Frame::makeHeadersFrameWithHeaders(
      Http2Frame::makeClientStreamId(0), {{":method", "GET"},
                                          {":scheme", "http"},
                                          {":authority", "example.com"},
                                          {"x-a", "b"},
                                          {":path", "/"}});

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _)).Times(0);
  Buffer::OwnedImpl data;
  data.add(request.data(), request.size());
  // dispatch() is private in ServerConnectionImpl but public in base ConnectionImpl
  const Status status = static_cast<ConnectionImpl*>(server_.get())->dispatch(data);
  EXPECT_THAT(status, Not(IsOk()));
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(1, server_stats_store_.counter("http2.rx_messaging_error").value());
}

// With stream_error_on_invalid_http_message, only the malformed request's stream is reset.
TEST_P(Http2CodecImplTest, PseudoHeaderAfterRegularHeaderInRequestStreamError) {
  expect_buffered_data_on_teardown_ = true;
  stream_error_on_invalid_http_messaging_ = true;
  initialize();
  driveToCompletion();

  const Http2Frame request = Http2Frame::makeHeadersFrameWithHeaders(
      Http2Frame::makeClientStreamId(0), {{":method", "GET"},
                                          {":scheme", "http"},
                                          {"x-a", "b"},
                                          {":authority", "example.com"},
                                          {":path", "/"}});

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _)).Times(0);
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
  Buffer::OwnedImpl data;
  data.add(request.data(), request.size());
  // dispatch() is private in ServerConnectionImpl but public in base ConnectionImpl
  EXPECT_OK(static_cast<ConnectionImpl*>(server_.get())->dispatch(data));
  EXPECT_EQ(1, server_stats_store_.counter("http2.rx_messaging_error").value());
}

// A response with a pseudo-header after a regular header is malformed (RFC 9113 section 8.3).
TEST_P(Http2CodecImplTest, PseudoHeaderAfterRegularHeaderInResponse) {
  expect_buffered_data_on_teardown_ = true;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  const Http2Frame response = Http2Frame::makeHeadersFrameWithHeaders(
      Http2Frame::makeClientStreamId(0), {{"x-r", "1"}, {":status", "200"}});

  EXPECT_CALL(response_decoder_, decodeHeaders_(_, _)).Times(0);
  client_wrapper_->buffer_.add(response.data(), response.size());
  driveToCompletion();
  EXPECT_THAT(client_wrapper_->status_, Not(IsOk()));
  EXPECT_TRUE(isCodecProtocolError(client_wrapper_->status_));
  EXPECT_EQ(1, client_stats_store_.counter("http2.rx_messaging_error").value());
}

// The ordering check applies to each header block separately: the final response headers start
// with :status even though the 1xx headers ended with a regular header.
TEST_P(Http2CodecImplTest, PseudoHeaderOrderCheckedPerHeaderBlock) {
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  TestResponseHeaderMapImpl continue_headers{{":status", "100"}, {"x-c", "1"}};
  EXPECT_CALL(response_decoder_, decode1xxHeaders_(_));
  response_encoder_->encode1xxHeaders(continue_headers);
  driveToCompletion();

  TestResponseHeaderMapImpl response_headers{{":status", "200"}, {"x-r", "1"}};
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, false));
  response_encoder_->encodeHeaders(response_headers, false);
  driveToCompletion();

  TestResponseTrailerMapImpl response_trailers{{"x-t", "1"}};
  EXPECT_CALL(response_decoder_, decodeTrailers_(_));
  response_encoder_->encodeTrailers(response_trailers);
  driveToCompletion();
  EXPECT_OK(client_wrapper_->status_);
  EXPECT_EQ(0, client_stats_store_.counter("http2.rx_messaging_error").value());
}

// With the runtime guard disabled, oghttp2 accepts the out-of-order request as before. nghttp2
// always rejects it.
TEST_P(Http2CodecImplTest, PseudoHeaderAfterRegularHeaderAllowedWithRuntimeGuardDisabled) {
  if (http2_implementation_ != Http2Impl::Oghttp2) {
    GTEST_SKIP();
  }
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.http2_reject_pseudo_header_after_regular_header", "false"}});
  initialize();
  driveToCompletion();

  const Http2Frame request = Http2Frame::makeHeadersFrameWithHeaders(
      Http2Frame::makeClientStreamId(0), {{":method", "GET"},
                                          {":scheme", "http"},
                                          {":authority", "example.com"},
                                          {"x-a", "b"},
                                          {":path", "/"}});

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  Buffer::OwnedImpl data;
  data.add(request.data(), request.size());
  // dispatch() is private in ServerConnectionImpl but public in base ConnectionImpl
  EXPECT_OK(static_cast<ConnectionImpl*>(server_.get())->dispatch(data));
  EXPECT_EQ(0, server_stats_store_.counter("http2.rx_messaging_error").value());
}

class Http2CodecGlitchScoreTest : public Http2CodecImplTest {
protected:
  // dispatch() is private in ServerConnectionImpl but public in base ConnectionImpl.
  Status dispatchToServer(const std::vector<Http2Frame>& frames) {
    Buffer::OwnedImpl data;
    for (const Http2Frame& frame : frames) {
      data.add(frame.data(), frame.size());
    }
    return static_cast<ConnectionImpl*>(server_.get())->dispatch(data);
  }

  uint64_t serverGlitchScore() { return glitchScore(*server_); }

  // A request with a pseudo-header after a regular header, which is malformed.
  static Http2Frame invalidRequest(uint32_t index) {
    return Http2Frame::makeHeadersFrameWithHeaders(Http2Frame::makeClientStreamId(index),
                                                   {{":method", "GET"},
                                                    {":scheme", "http"},
                                                    {"x-a", "b"},
                                                    {":authority", "example.com"},
                                                    {":path", "/"}});
  }

  // Splits the header block of `frame` into a HEADERS frame of `fragment_length` bytes and
  // `continuations` CONTINUATION frames, each of `fragment_length` bytes but the last, which
  // carries the rest.
  static std::vector<Http2Frame> splitHeaderBlock(const Http2Frame& frame, uint32_t index,
                                                  uint32_t continuations,
                                                  size_t fragment_length = 1) {
    const std::string block = std::string(frame).substr(Http2Frame::HeaderSize);
    EXPECT_GT(block.size(), continuations * fragment_length);
    const uint32_t stream_id = Http2Frame::makeClientStreamId(index);
    std::vector<Http2Frame> frames;
    frames.push_back(Http2Frame::makeRawFrame(Http2Frame::Type::Headers,
                                              orFlags(Http2Frame::HeadersFlags::EndStream),
                                              stream_id, block.substr(0, fragment_length)));
    for (uint32_t i = 1; i < continuations; ++i) {
      frames.push_back(
          Http2Frame::makeRawFrame(Http2Frame::Type::Continuation, 0, stream_id,
                                   block.substr(i * fragment_length, fragment_length)));
    }
    frames.push_back(Http2Frame::makeRawFrame(
        Http2Frame::Type::Continuation, orFlags(Http2Frame::HeadersFlags::EndHeaders), stream_id,
        block.substr(continuations * fragment_length)));
    return frames;
  }

  struct GoAway {
    uint32_t last_stream_id;
    uint32_t error_code;
  };

  // Returns each GOAWAY frame the server wrote that the client has not read.
  std::vector<GoAway> serverGoAways() {
    std::vector<GoAway> go_aways;
    for (const Http2Frame& frame : serverFrames()) {
      if (frame.type() == Http2Frame::Type::GoAway && frame.payloadSize() >= 8) {
        go_aways.push_back({read32(frame, 0) & 0x7fffffff, read32(frame, 4)});
      }
    }
    return go_aways;
  }

  // Returns the stream ID and the error code of each RST_STREAM frame the server wrote that the
  // client has not read.
  std::vector<std::pair<uint32_t, uint32_t>> serverResets() {
    std::vector<std::pair<uint32_t, uint32_t>> resets;
    for (const Http2Frame& frame : serverFrames()) {
      if (frame.type() == Http2Frame::Type::RstStream && frame.payloadSize() >= 4) {
        resets.emplace_back(frame.streamId(), read32(frame, 0));
      }
    }
    return resets;
  }

  // Returns each frame the server wrote that the client has not read.
  std::vector<Http2Frame> serverFrames() {
    const std::string bytes = client_wrapper_->buffer_.toString();
    std::vector<Http2Frame> frames;
    size_t offset = 0;
    while (offset + Http2Frame::HeaderSize <= bytes.size()) {
      Http2Frame frame;
      frame.setHeader(absl::string_view(bytes).substr(offset));
      offset += Http2Frame::HeaderSize;
      if (offset + frame.payloadSize() > bytes.size()) {
        ADD_FAILURE() << "partial frame in the server output";
        break;
      }
      if (frame.payloadSize() > 0) {
        frame.setPayload(absl::string_view(bytes).substr(offset));
        offset += frame.payloadSize();
      }
      frames.push_back(std::move(frame));
    }
    return frames;
  }

  // Reads the 32-bit big-endian integer at `offset` in the payload of `frame`.
  static uint32_t read32(const Http2Frame& frame, size_t offset) {
    const uint8_t* p = frame.data() + Http2Frame::HeaderSize + offset;
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
  }

  std::vector<uint32_t> serverGoAwayErrorCodes() {
    std::vector<uint32_t> error_codes;
    for (const GoAway& go_away : serverGoAways()) {
      error_codes.push_back(go_away.error_code);
    }
    return error_codes;
  }

  void expectAnyResets() {
    EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _)).Times(AnyNumber());
    EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset()).Times(AnyNumber());
  }

  // Counts the drain requests and answers each as the connection manager does, with a shutdown
  // notice submitted from inside the codec callback that asked for the drain.
  void countDrains(int& drains) {
    EXPECT_CALL(server_callbacks_, onDrainRequested()).WillRepeatedly([this, &drains]() {
      ++drains;
      server_->shutdownNotice();
      return true;
    });
  }

  static constexpr uint32_t NoError = static_cast<uint32_t>(Http2Frame::ErrorCode::NoError);
  static constexpr uint32_t EnhanceYourCalm =
      static_cast<uint32_t>(Http2Frame::ErrorCode::EnhanceYourCalm);
  static constexpr uint32_t RefusedStream =
      static_cast<uint32_t>(Http2Frame::ErrorCode::RefusedStream);
};

INSTANTIATE_TEST_SUITE_P(
    Http2CodecGlitchScoreTest, Http2CodecGlitchScoreTest,
    ::testing::Combine(HTTP2SETTINGS_DEFAULT_COMBINE, HTTP2SETTINGS_DEFAULT_COMBINE,
                       ::testing::Values(Http2Impl::Nghttp2, Http2Impl::Oghttp2)));

// Invalid requests reset only their own streams under the override. The glitch score counts each,
// asks for a drain once at three quarters of the threshold and closes with ENHANCE_YOUR_CALM at
// the threshold.
TEST_P(Http2CodecGlitchScoreTest, InvalidMessagesDrainThenClose) {
  expect_buffered_data_on_teardown_ = true;
  stream_error_on_invalid_http_messaging_ = true;
  glitch_threshold_ = 4;
  initialize();
  driveToCompletion();

  int drains = 0;
  countDrains(drains);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _)).Times(0);
  expectAnyResets();

  // The drain score is (3 * 4 + 1) / 4 = 3.
  EXPECT_OK(dispatchToServer({invalidRequest(0)}));
  EXPECT_EQ(1, serverGlitchScore());
  EXPECT_OK(dispatchToServer({invalidRequest(1)}));
  EXPECT_EQ(2, serverGlitchScore());
  EXPECT_EQ(0, drains);
  EXPECT_EQ(0, server_stats_store_.counter("http2.glitch_drain").value());

  EXPECT_OK(dispatchToServer({invalidRequest(2)}));
  EXPECT_EQ(3, serverGlitchScore());
  EXPECT_EQ(1, drains);
  EXPECT_EQ(1, server_stats_store_.counter("http2.glitch_drain").value());
  EXPECT_EQ(0, server_stats_store_.counter("http2.glitch_flood").value());
  EXPECT_THAT(serverGoAwayErrorCodes(), ElementsAre(NoError));

  const Status status = dispatchToServer({invalidRequest(3)});
  EXPECT_TRUE(isBufferFloodError(status));
  EXPECT_THAT(status, HasStatusMessage("Too many glitches"));
  EXPECT_EQ(4, serverGlitchScore());
  EXPECT_EQ(1, drains);
  EXPECT_EQ(1, server_stats_store_.counter("http2.glitch_drain").value());
  EXPECT_EQ(1, server_stats_store_.counter("http2.glitch_flood").value());
  EXPECT_EQ(1, server_stats_store_.counter("http2.goaway_sent").value());
  EXPECT_EQ(4, server_stats_store_.counter("http2.rx_messaging_error").value());
  EXPECT_THAT(serverGoAwayErrorCodes(), ElementsAre(NoError, EnhanceYourCalm));
}

// A drain request that finds the connection already draining is not counted.
TEST_P(Http2CodecGlitchScoreTest, DrainOfDrainingConnectionNotCounted) {
  expect_buffered_data_on_teardown_ = true;
  stream_error_on_invalid_http_messaging_ = true;
  glitch_threshold_ = 2;
  initialize();
  driveToCompletion();

  EXPECT_CALL(server_callbacks_, onDrainRequested()).WillOnce(Return(false));
  expectAnyResets();
  EXPECT_OK(dispatchToServer({invalidRequest(0)}));
  EXPECT_EQ(1, serverGlitchScore());
  EXPECT_EQ(0, server_stats_store_.counter("http2.glitch_drain").value());
  // The codec leaves the drain's GOAWAY to the callee, which sent none.
  EXPECT_THAT(serverGoAwayErrorCodes(), ElementsAre());
}

// A drain and a close in one input: the drain's GOAWAY goes out before the close's.
TEST_P(Http2CodecGlitchScoreTest, DrainAndCloseInOneInput) {
  expect_buffered_data_on_teardown_ = true;
  stream_error_on_invalid_http_messaging_ = true;
  glitch_threshold_ = 2;
  initialize();
  driveToCompletion();

  // The connection manager answers a drain request with a shutdown notice.
  EXPECT_CALL(server_callbacks_, onDrainRequested()).WillOnce([this]() {
    server_->shutdownNotice();
    return true;
  });
  expectAnyResets();
  // The drain score is (3 * 2 + 1) / 4 = 1.
  EXPECT_TRUE(isBufferFloodError(dispatchToServer({invalidRequest(0), invalidRequest(1)})));
  EXPECT_EQ(1, server_stats_store_.counter("http2.glitch_drain").value());
  EXPECT_EQ(1, server_stats_store_.counter("http2.glitch_flood").value());
  EXPECT_THAT(serverGoAwayErrorCodes(), ElementsAre(NoError, EnhanceYourCalm));
}

// Without the option the connection keeps no score.
TEST_P(Http2CodecGlitchScoreTest, UnsetCountsNothing) {
  expect_buffered_data_on_teardown_ = true;
  stream_error_on_invalid_http_messaging_ = true;
  initialize();
  driveToCompletion();

  EXPECT_CALL(server_callbacks_, onDrainRequested()).Times(0);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _)).Times(0);
  expectAnyResets();

  for (uint32_t i = 0; i < 20; ++i) {
    EXPECT_OK(dispatchToServer({invalidRequest(i)}));
  }
  EXPECT_EQ(0, serverGlitchScore());
  EXPECT_EQ(20, server_stats_store_.counter("http2.rx_messaging_error").value());
  EXPECT_EQ(0, server_stats_store_.counter("http2.glitch_drain").value());
  EXPECT_EQ(0, server_stats_store_.counter("http2.glitch_flood").value());
  EXPECT_THAT(serverGoAwayErrorCodes(), ElementsAre());
}

// Without the override an invalid message closes the connection, and the score does not count it.
TEST_P(Http2CodecGlitchScoreTest, InvalidMessageWithoutOverrideNotCounted) {
  glitch_threshold_ = 2;
  initialize();
  driveToCompletion();

  EXPECT_CALL(server_callbacks_, onDrainRequested()).Times(0);
  expectAnyResets();
  const Status status = dispatchToServer({invalidRequest(0)});
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(0, serverGlitchScore());
  EXPECT_EQ(1, server_stats_store_.counter("http2.rx_messaging_error").value());
  EXPECT_EQ(0, server_stats_store_.counter("http2.glitch_flood").value());
}

// Once the score reaches the threshold, the rest of the input opens no stream, and the GOAWAY
// names the last stream received before the close.
TEST_P(Http2CodecGlitchScoreTest, CloseRefusesLaterStreams) {
  expect_buffered_data_on_teardown_ = true;
  stream_error_on_invalid_http_messaging_ = true;
  glitch_threshold_ = 1;
  initialize();
  driveToCompletion();

  EXPECT_CALL(server_callbacks_, onDrainRequested()).Times(0);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _)).Times(0);
  expectAnyResets();
  // Only the invalid request's stream reaches the connection manager.
  int new_streams = 0;
  EXPECT_CALL(server_callbacks_, newStream(_, _))
      .WillRepeatedly([&](ResponseEncoder& encoder, bool) -> RequestDecoder& {
        ++new_streams;
        encoder.getStream().addCallbacks(server_stream_callbacks_);
        return request_decoder_;
      });

  const Status status = dispatchToServer(
      {invalidRequest(0),
       Http2Frame::makeRequest(Http2Frame::makeClientStreamId(1), "example.com", "/")});
  EXPECT_TRUE(isBufferFloodError(status));
  EXPECT_EQ(1, new_streams);
  EXPECT_EQ(1, server_stats_store_.counter("http2.glitch_flood").value());
  const std::vector<GoAway> go_aways = serverGoAways();
  ASSERT_EQ(1, go_aways.size());
  EXPECT_EQ(EnhanceYourCalm, go_aways[0].error_code);
  EXPECT_EQ(Http2Frame::makeClientStreamId(0), go_aways[0].last_stream_id);
}

// The stream whose header block crosses the threshold is reset without decoding its headers.
TEST_P(Http2CodecGlitchScoreTest, CloseResetsStreamThatCrossesThreshold) {
  expect_buffered_data_on_teardown_ = true;
  glitch_threshold_ = 2;
  initialize();
  driveToCompletion();

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _)).Times(0);
  EXPECT_CALL(server_stream_callbacks_, onResetStream(StreamResetReason::LocalReset, _));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset()).Times(AnyNumber());

  // 17 CONTINUATION frames weigh 2, which reaches the threshold before the headers decode.
  const Http2Frame request = Http2Frame::makeRequest(
      Http2Frame::makeClientStreamId(0), "example.com", "/", {{"x-pad", std::string(40, 'a')}});
  EXPECT_TRUE(isBufferFloodError(dispatchToServer(splitHeaderBlock(request, 0, 17))));
  EXPECT_EQ(2, serverGlitchScore());
  expectDetailsResponse("http2.too_many_glitches");
}

// After the threshold, an open stream gets no more data from the same input.
TEST_P(Http2CodecGlitchScoreTest, CloseStopsDataOfOpenStream) {
  expect_buffered_data_on_teardown_ = true;
  stream_error_on_invalid_http_messaging_ = true;
  glitch_threshold_ = 2;
  initialize();
  driveToCompletion();

  int drains = 0;
  countDrains(drains);
  expectAnyResets();
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(dispatchToServer(
      {Http2Frame::makePostRequest(Http2Frame::makeClientStreamId(0), "example.com", "/")}));

  EXPECT_CALL(request_decoder_, decodeData(_, _)).Times(0);
  EXPECT_TRUE(isBufferFloodError(
      dispatchToServer({invalidRequest(1), invalidRequest(2),
                        Http2Frame::makeDataFrame(Http2Frame::makeClientStreamId(0), "body")})));
  EXPECT_EQ(1, drains);
}

// After the threshold, an open stream gets no more metadata from the same input.
TEST_P(Http2CodecGlitchScoreTest, CloseStopsMetadataOfOpenStream) {
  expect_buffered_data_on_teardown_ = true;
  allow_metadata_ = true;
  stream_error_on_invalid_http_messaging_ = true;
  glitch_threshold_ = 2;
  initialize();
  driveToCompletion();

  int drains = 0;
  countDrains(drains);
  expectAnyResets();
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(dispatchToServer(
      {Http2Frame::makePostRequest(Http2Frame::makeClientStreamId(0), "example.com", "/")}));

  MetadataMap metadata = {{"key", "value"}};
  EXPECT_CALL(request_decoder_, decodeMetadata_(_)).Times(0);
  EXPECT_TRUE(isBufferFloodError(dispatchToServer(
      {invalidRequest(1), invalidRequest(2),
       Http2Frame::makeMetadataFrameFromMetadataMap(Http2Frame::makeClientStreamId(0), metadata,
                                                    Http2Frame::MetadataFlags::EndMetadata)})));
  EXPECT_EQ(1, drains);
  // The metadata is dropped without a reset, which the connection close makes instead.
  const auto resets = serverResets();
  EXPECT_THAT(resets, Contains(testing::Pair(Http2Frame::makeClientStreamId(1), _)));
  for (const auto& reset : resets) {
    EXPECT_NE(Http2Frame::makeClientStreamId(0), reset.first);
  }
}

// After the threshold, connection-level metadata from the same input is dropped.
TEST_P(Http2CodecGlitchScoreTest, CloseDropsConnectionMetadata) {
  expect_buffered_data_on_teardown_ = true;
  allow_metadata_ = true;
  stream_error_on_invalid_http_messaging_ = true;
  glitch_threshold_ = 2;
  initialize();
  driveToCompletion();

  int drains = 0;
  countDrains(drains);
  expectAnyResets();
  MetadataMap metadata = {{"key", "value"}};
  EXPECT_CALL(server_callbacks_, onMetadata(_)).Times(0);
  EXPECT_TRUE(isBufferFloodError(
      dispatchToServer({invalidRequest(0), invalidRequest(1),
                        Http2Frame::makeMetadataFrameFromMetadataMap(
                            0, metadata, Http2Frame::MetadataFlags::EndMetadata)})));
  EXPECT_EQ(1, drains);
}

// A stream refused for exceeding the concurrent stream limit adds one point.
TEST_P(Http2CodecGlitchScoreTest, RefusedStreamCounts) {
  glitch_threshold_ = 3;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();
  EXPECT_EQ(0, serverGlitchScore());

  // The next stream exceeds the limit before the client acknowledges it, and is refused.
  submitSettings(server_, {{NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 1}});
  request_encoder_ = &client_->newStream(response_decoder_);
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  EXPECT_EQ(1, server_stats_store_.counter("http2.stream_refused_errors").value());
  EXPECT_EQ(1, serverGlitchScore());
  EXPECT_OK(server_wrapper_->status_);
}

// A stream reset for exceeding the header count limit, or for a header name with an underscore,
// adds one point each.
TEST_P(Http2CodecGlitchScoreTest, HeaderRejectionResetsCount) {
  expect_buffered_data_on_teardown_ = true;
  max_request_headers_count_ = 5;
  headers_with_underscores_action_ = envoy::config::core::v3::HttpProtocolOptions::REJECT_REQUEST;
  glitch_threshold_ = 4;
  initialize();
  driveToCompletion();

  int drains = 0;
  countDrains(drains);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _)).Times(0);
  expectAnyResets();

  // Each request has six headers.
  EXPECT_OK(dispatchToServer({Http2Frame::makeRequest(
      Http2Frame::makeClientStreamId(0), "example.com", "/", {{"x-a", "b"}, {"x-b", "c"}})}));
  EXPECT_EQ(1, server_stats_store_.counter("http2.header_overflow").value());
  EXPECT_EQ(1, serverGlitchScore());
  EXPECT_OK(dispatchToServer({Http2Frame::makeRequest(
      Http2Frame::makeClientStreamId(1), "example.com", "/", {{"x-a", "b"}, {"x-b", "c"}})}));
  EXPECT_EQ(2, server_stats_store_.counter("http2.header_overflow").value());
  EXPECT_EQ(2, serverGlitchScore());
#ifndef ENVOY_ENABLE_UHV
  // The universal header validator checks underscores outside the codec.
  EXPECT_OK(dispatchToServer({Http2Frame::makeHeadersFrameWithHeaders(
      Http2Frame::makeClientStreamId(2), {{":method", "GET"},
                                          {":scheme", "http"},
                                          {":authority", "example.com"},
                                          {":path", "/"},
                                          {"bad_header", "x"}})}));
  EXPECT_EQ(
      1,
      server_stats_store_.counter("http2.requests_rejected_with_underscores_in_headers").value());
  EXPECT_EQ(3, serverGlitchScore());
  // The drain score is (3 * 4 + 1) / 4 = 3.
  EXPECT_EQ(1, drains);
  EXPECT_THAT(serverGoAwayErrorCodes(), ElementsAre(NoError));
#endif
}

// A header block with several headers past the count limit resets its stream once and adds one
// point, since the codec library reports no more headers of a stream it reset.
TEST_P(Http2CodecGlitchScoreTest, HeaderBlockPastLimitCountsOnce) {
  expect_buffered_data_on_teardown_ = true;
  max_request_headers_count_ = 5;
  glitch_threshold_ = 10;
  initialize();
  driveToCompletion();

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _)).Times(0);
  expectAnyResets();

  // Nine headers, four of them past the limit.
  EXPECT_OK(dispatchToServer({Http2Frame::makeRequest(
      Http2Frame::makeClientStreamId(0), "example.com", "/",
      {{"x-a", "b"}, {"x-b", "c"}, {"x-c", "d"}, {"x-d", "e"}, {"x-e", "f"}})}));
  EXPECT_EQ(1, serverGlitchScore());
}

// A header list over the size limit adds one point with nghttp2. oghttp2 resets the stream itself
// without telling the codec, so it is not counted there.
TEST_P(Http2CodecGlitchScoreTest, HeaderListSizeResetCountsWithNghttp2) {
  expect_buffered_data_on_teardown_ = true;
  max_request_headers_kb_ = 2;
  glitch_threshold_ = 3;
  initialize();
  driveToCompletion();

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _)).Times(0);
  expectAnyResets();

  EXPECT_OK(
      dispatchToServer({Http2Frame::makeRequest(Http2Frame::makeClientStreamId(0), "example.com",
                                                "/", {{"x-big", std::string(2000, 'a')}})}));
  EXPECT_EQ(http2_implementation_ == Http2Impl::Nghttp2 ? 1 : 0, serverGlitchScore());
}

// A header block split into more than four small CONTINUATION frames weighs one glitch per 16 of
// them, rounded up.
TEST_P(Http2CodecGlitchScoreTest, SplitHeaderBlockCounts) {
  expect_buffered_data_on_teardown_ = true;
  glitch_threshold_ = 4;
  initialize();
  driveToCompletion();

  int drains = 0;
  countDrains(drains);
  int decoded = 0;
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true)).WillRepeatedly([&decoded]() {
    ++decoded;
  });
  expectAnyResets();

  const Http2Frame request = Http2Frame::makeRequest(
      Http2Frame::makeClientStreamId(0), "example.com", "/", {{"x-pad", std::string(40, 'a')}});
  // Four CONTINUATION frames weigh nothing.
  EXPECT_OK(dispatchToServer(splitHeaderBlock(request, 0, 4)));
  EXPECT_EQ(0, serverGlitchScore());
  // Five CONTINUATION frames weigh 1.
  EXPECT_OK(dispatchToServer(splitHeaderBlock(request, 1, 5)));
  EXPECT_EQ(1, serverGlitchScore());
  // 17 CONTINUATION frames weigh 2, which reaches the drain score of (3 * 4 + 1) / 4 = 3.
  EXPECT_OK(dispatchToServer(splitHeaderBlock(request, 2, 17)));
  EXPECT_EQ(3, serverGlitchScore());
  EXPECT_EQ(1, drains);
  EXPECT_EQ(3, decoded);
  EXPECT_EQ(0, server_stats_store_.counter("http2.glitch_flood").value());
  EXPECT_THAT(serverGoAwayErrorCodes(), ElementsAre(NoError));
  // Five more reach the threshold, and that block's headers never decode.
  EXPECT_TRUE(isBufferFloodError(dispatchToServer(splitHeaderBlock(request, 3, 5))));
  EXPECT_EQ(4, serverGlitchScore());
  EXPECT_EQ(3, decoded);
  EXPECT_EQ(1, server_stats_store_.counter("http2.glitch_flood").value());
  EXPECT_THAT(serverGoAwayErrorCodes(), ElementsAre(NoError, EnhanceYourCalm));
}

// A header block adds no weight when the codec library stops passing it to Envoy before the frame
// that ends it, as it does once a header is rejected.
TEST_P(Http2CodecGlitchScoreTest, HeaderBlockRejectedBeforeItsLastFrameAddsNoWeight) {
  expect_buffered_data_on_teardown_ = true;
  max_request_headers_count_ = 1;
  glitch_threshold_ = 10;
  initialize();
  driveToCompletion();

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _)).Times(0);
  expectAnyResets();
  // The second header is past the limit and is rejected well before the last of the 17
  // CONTINUATION frames, which would weigh 2, so only the rejection counts.
  const Http2Frame request = Http2Frame::makeRequest(
      Http2Frame::makeClientStreamId(0), "example.com", "/", {{"x-a", "b"}, {"x-b", "c"}});
  EXPECT_OK(dispatchToServer(splitHeaderBlock(request, 0, 17)));
  EXPECT_EQ(1, server_stats_store_.counter("http2.header_overflow").value());
  EXPECT_EQ(1, serverGlitchScore());
}

// A header block whose rejected header is in the frame that ends it adds its weight, since the
// codec weighs the block when that frame arrives.
TEST_P(Http2CodecGlitchScoreTest, HeaderBlockRejectedInItsLastFrameAddsItsWeight) {
  expect_buffered_data_on_teardown_ = true;
  max_request_headers_count_ = 5;
  glitch_threshold_ = 10;
  initialize();
  driveToCompletion();

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _)).Times(0);
  expectAnyResets();
  // The sixth header is the last of the block, so the last frame carries its end. The 17
  // CONTINUATION frames weigh 2 and the rejection adds 1.
  const Http2Frame request = Http2Frame::makeRequest(
      Http2Frame::makeClientStreamId(0), "example.com", "/", {{"x-a", "b"}, {"x-b", "c"}});
  EXPECT_OK(dispatchToServer(splitHeaderBlock(request, 0, 17)));
  EXPECT_EQ(1, server_stats_store_.counter("http2.header_overflow").value());
  EXPECT_EQ(3, serverGlitchScore());
}

// A stream whose response ended but is still queued takes the deferred reset when more data
// arrives after the threshold. The close decodes no more data and sends the GOAWAY.
TEST_P(Http2CodecGlitchScoreTest, CloseWithDeferredResetOfQueuedResponse) {
  expect_buffered_data_on_teardown_ = true;
  stream_error_on_invalid_http_messaging_ = true;
  glitch_threshold_ = 1;
  initialize();
  driveToCompletion();

  expectAnyResets();
  Stream* queued_stream = nullptr;
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false)).WillOnce([&]() {
    // Encoded during dispatch, so the response stays queued until dispatch ends.
    queued_stream = &response_encoder_->getStream();
    TestResponseHeaderMapImpl response_headers{{":status", "200"}};
    response_encoder_->encodeHeaders(response_headers, false);
    Buffer::OwnedImpl body(std::string(1024, 'a'));
    response_encoder_->encodeData(body, true);
  });
  EXPECT_CALL(request_decoder_, decodeData(_, _)).Times(0);
  EXPECT_TRUE(isBufferFloodError(dispatchToServer(
      {Http2Frame::makePostRequest(Http2Frame::makeClientStreamId(0), "example.com", "/"),
       invalidRequest(1), Http2Frame::makeDataFrame(Http2Frame::makeClientStreamId(0), "body")})));
  // The stream is reset for the glitch score, and its deferred reset keeps it alive.
  ASSERT_NE(nullptr, queued_stream);
  EXPECT_EQ("http2.too_many_glitches", queued_stream->responseDetails());
  EXPECT_EQ(1, server_stats_store_.counter("http2.glitch_flood").value());
  EXPECT_THAT(serverGoAwayErrorCodes(), ElementsAre(EnhanceYourCalm));
}

// The GOAWAY of the close never raises the last stream ID of an earlier GOAWAY, even after the
// client sends a frame on a higher stream, which oghttp2 counts as received.
TEST_P(Http2CodecGlitchScoreTest, CloseGoAwayKeepsEarlierLastStreamId) {
  expect_buffered_data_on_teardown_ = true;
  glitch_threshold_ = 2;
  initialize();
  driveToCompletion();

  expectAnyResets();
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(dispatchToServer(
      {Http2Frame::makePostRequest(Http2Frame::makeClientStreamId(0), "example.com", "/")}));
  server_->goAway();

  // A PRIORITY frame on an idle stream past the GOAWAY, then trailers of the open stream split
  // into 17 CONTINUATION frames, which weigh 2 and reach the threshold.
  std::vector<Http2Frame> frames = {
      Http2Frame::makePriorityFrame(Http2Frame::makeClientStreamId(2), 0)};
  for (Http2Frame& frame :
       splitHeaderBlock(Http2Frame::makeHeadersFrameWithHeaders(Http2Frame::makeClientStreamId(0),
                                                                {{"x-pad", std::string(40, 'a')}}),
                        0, 17)) {
    frames.push_back(std::move(frame));
  }
  EXPECT_TRUE(isBufferFloodError(dispatchToServer(frames)));
  const std::vector<GoAway> go_aways = serverGoAways();
  ASSERT_EQ(2, go_aways.size());
  EXPECT_EQ(NoError, go_aways[0].error_code);
  EXPECT_EQ(Http2Frame::makeClientStreamId(0), go_aways[0].last_stream_id);
  EXPECT_EQ(EnhanceYourCalm, go_aways[1].error_code);
  EXPECT_EQ(go_aways[0].last_stream_id, go_aways[1].last_stream_id);
}

// A close that another flood check of the same input overtakes is counted as that flood only.
TEST_P(Http2CodecGlitchScoreTest, CloseOvertakenByFloodIsNotCounted) {
  stream_error_on_invalid_http_messaging_ = true;
  glitch_threshold_ = 1;
  initialize();
  driveToCompletion();

  expectAnyResets();
  // The invalid request reaches the threshold, and more PRIORITY frames than one opened stream
  // allows end the input as a PRIORITY flood.
  std::vector<Http2Frame> frames = {invalidRequest(0)};
  for (uint32_t i = 0;
       i < 2 * CommonUtility::OptionsLimits::DEFAULT_MAX_INBOUND_PRIORITY_FRAMES_PER_STREAM + 1;
       ++i) {
    frames.push_back(Http2Frame::makePriorityFrame(Http2Frame::makeClientStreamId(2), 0));
  }
  EXPECT_TRUE(isBufferFloodError(dispatchToServer(frames)));
  EXPECT_EQ(1, serverGlitchScore());
  EXPECT_EQ(1, server_stats_store_.counter("http2.inbound_priority_frames_flood").value());
  EXPECT_EQ(0, server_stats_store_.counter("http2.glitch_flood").value());
  EXPECT_THAT(serverGoAwayErrorCodes(), Not(Contains(EnhanceYourCalm)));
}

// A close that the connection manager makes while the glitch close sends its resets, such as the
// premature reset check's, is neither counted nor reported as a glitch flood.
TEST_P(Http2CodecGlitchScoreTest, ConnectionClosedWhileGlitchCloseSendsIsNotCounted) {
  expect_buffered_data_on_teardown_ = true;
  stream_error_on_invalid_http_messaging_ = true;
  glitch_threshold_ = 1;
  initialize();
  driveToCompletion();

  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset()).Times(AnyNumber());
  // The invalid stream closes once its reset is sent, after the input is decoded.
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _)).WillOnce([&]() {
    server_connection_.close(Network::ConnectionCloseType::Abort);
  });
  // The close is reported as a close while dispatching, and not as a glitch flood.
  const Status status = dispatchToServer({invalidRequest(0)});
  EXPECT_FALSE(isBufferFloodError(status));
  EXPECT_THAT(status, HasStatusMessage("Connection was closed while dispatching frames"));
  EXPECT_EQ(1, serverGlitchScore());
  EXPECT_EQ(Network::Connection::State::Closed, server_connection_.state());
  EXPECT_EQ(0, server_stats_store_.counter("http2.glitch_flood").value());
}

// After a peer GOAWAY, a close that the connection manager makes while the glitch close sends the
// reset of the last stream is still reported as a protocol error, which the connection manager
// closes on, and not as the graceful close the codec reports for a GOAWAY with no streams left.
TEST_P(Http2CodecGlitchScoreTest, ConnectionClosedAfterPeerGoAwayIsProtocolError) {
  expect_buffered_data_on_teardown_ = true;
  stream_error_on_invalid_http_messaging_ = true;
  glitch_threshold_ = 1;
  initialize();
  driveToCompletion();

  EXPECT_CALL(server_callbacks_, onGoAway(_));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset()).Times(AnyNumber());
  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _)).WillOnce([&]() {
    server_connection_.close(Network::ConnectionCloseType::Abort);
  });
  const Status status = dispatchToServer(
      {invalidRequest(0), Http2Frame::makeEmptyGoAwayFrame(0, Http2Frame::ErrorCode::NoError)});
  EXPECT_TRUE(isCodecProtocolError(status));
  EXPECT_EQ(1, serverGlitchScore());
  EXPECT_EQ(0, server_stats_store_.counter("http2.glitch_flood").value());
}

// The close happens at the end of the input slice that reaches the threshold, and the slices after
// it are not decoded.
TEST_P(Http2CodecGlitchScoreTest, CloseDecodesNoLaterSlice) {
  expect_buffered_data_on_teardown_ = true;
  stream_error_on_invalid_http_messaging_ = true;
  glitch_threshold_ = 1;
  initialize();
  driveToCompletion();

  expectAnyResets();
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _)).Times(0);
  Buffer::OwnedImpl data;
  data.appendSliceForTest(std::string(invalidRequest(0)));
  data.appendSliceForTest(
      std::string(Http2Frame::makeRequest(Http2Frame::makeClientStreamId(1), "example.com", "/")));
  ASSERT_EQ(2, data.getRawSlices().size());
  EXPECT_TRUE(isBufferFloodError(static_cast<ConnectionImpl*>(server_.get())->dispatch(data)));
  EXPECT_EQ(1, server_stats_store_.counter("http2.glitch_flood").value());
  EXPECT_THAT(serverResets(), Contains(testing::Pair(Http2Frame::makeClientStreamId(0), _)));
  // The stream of the second slice is neither created nor refused.
  for (const auto& reset : serverResets()) {
    EXPECT_NE(Http2Frame::makeClientStreamId(1), reset.first);
  }
}

// A stream opened after the close is refused on the wire, and its body reaches no decoder.
TEST_P(Http2CodecGlitchScoreTest, BodyOnStreamRefusedAfterCloseIsDropped) {
  expect_buffered_data_on_teardown_ = true;
  stream_error_on_invalid_http_messaging_ = true;
  glitch_threshold_ = 1;
  initialize();
  driveToCompletion();

  EXPECT_CALL(request_decoder_, decodeHeaders_(_, _)).Times(0);
  EXPECT_CALL(request_decoder_, decodeData(_, _)).Times(0);
  expectAnyResets();
  EXPECT_TRUE(isBufferFloodError(dispatchToServer(
      {invalidRequest(0),
       Http2Frame::makePostRequest(Http2Frame::makeClientStreamId(1), "example.com", "/"),
       Http2Frame::makeDataFrame(Http2Frame::makeClientStreamId(1), "body",
                                 Http2Frame::DataFlags::EndStream)})));
  EXPECT_THAT(serverResets(),
              Contains(std::make_pair(Http2Frame::makeClientStreamId(1), RefusedStream)));
}

// A client connection keeps no score even when its options set a threshold.
TEST_P(Http2CodecGlitchScoreTest, ClientKeepsNoScore) {
  glitch_threshold_ = 1;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, true));
  driveToCompletion();

  // The response's header block is split into 17 CONTINUATION frames.
  const Http2Frame response = Http2Frame::makeHeadersFrameWithHeaders(
      Http2Frame::makeClientStreamId(0), {{":status", "200"}, {"x-pad", std::string(40, 'a')}});
  Buffer::OwnedImpl data;
  for (const Http2Frame& frame : splitHeaderBlock(response, 0, 17)) {
    data.add(frame.data(), frame.size());
  }
  EXPECT_CALL(response_decoder_, decodeHeaders_(_, true));
  EXPECT_OK(static_cast<ConnectionImpl*>(client_.get())->dispatch(data));
  EXPECT_EQ(0, glitchScore(*client_));
  EXPECT_EQ(0, client_stats_store_.counter("http2.glitch_flood").value());
  driveToCompletion();
}

// Test client for H/2 METADATA frame edge cases.
class MetadataTestClientConnectionImpl : public TestClientConnectionImpl {
public:
  MetadataTestClientConnectionImpl(
      Network::Connection& connection, Http::ConnectionCallbacks& callbacks, Stats::Scope& scope,
      const envoy::config::core::v3::Http2ProtocolOptions& http2_options,
      Random::RandomGenerator& random, uint32_t max_request_headers_kb,
      uint32_t max_request_headers_count, Http2SessionFactory& http2_session_factory)
      : TestClientConnectionImpl(connection, callbacks, scope, http2_options, random,
                                 max_request_headers_kb, max_request_headers_count,
                                 http2_session_factory) {}

  // Overrides TestClientConnectionImpl::submitMetadata().
  bool submitMetadata(const MetadataMapVector& metadata_map_vector, int32_t stream_id) override {
    // Creates metadata payload.
    auto sources = encoder_.createSources(metadata_map_vector);
    for (auto& source : sources) {
      adapter()->SubmitMetadata(stream_id, 16 * 1024, std::move(source));
    }
    int result = adapter()->Send();
    return result == 0;
  }

protected:
  NewMetadataEncoder encoder_;
};

class Http2CodecMetadataTest : public Http2CodecImplTestFixture, public ::testing::Test {
public:
  Http2CodecMetadataTest() = default;

protected:
  void initialize() override {
    setupHttp2Overrides();
    allow_metadata_ = true;
    http2OptionsFromTuple(client_http2_options_, client_settings_);
    http2OptionsFromTuple(server_http2_options_, server_settings_);
    client_ = std::make_unique<MetadataTestClientConnectionImpl>(
        client_connection_, client_callbacks_, *client_stats_store_.rootScope(),
        client_http2_options_, random_, max_request_headers_kb_, max_response_headers_count_,
        http2_session_factory_);
    client_wrapper_ = std::make_unique<ConnectionWrapper>(client_.get());
    // SETTINGS are required as part of the preface.
    submitSettings(client_, {});
    server_ = std::make_unique<TestServerConnectionImpl>(
        server_connection_, server_callbacks_, *server_stats_store_.rootScope(),
        server_http2_options_, random_, max_request_headers_kb_, max_request_headers_count_,
        headers_with_underscores_action_);
    server_wrapper_ = std::make_unique<ConnectionWrapper>(server_.get());
    setupDefaultMocks();
    driveToCompletion();
  }

private:
  ProdNghttp2SessionFactory http2_session_factory_;
};

// Validates noop handling of METADATA frames without a known stream ID.
// This is required per RFC 7540, section 5.1.1, which states that stream ID = 0 can be used for
// "connection control" messages, and per the H2 METADATA spec (source/docs/h2_metadata.md), which
// states that these frames can be received prior to the headers.
TEST_F(Http2CodecMetadataTest, UnknownStreamId) {
  initialize();
  MetadataMap metadata_map = {{"key", "value"}};
  MetadataMapVector metadata_vector;
  metadata_vector.emplace_back(std::make_unique<MetadataMap>(metadata_map));
  EXPECT_TRUE(client_->submitMetadata(metadata_vector, 1000));
  driveToCompletion();
}

TEST(CodecChoiceTest, ProtocolOptionExplicitlySet) {
  NiceMock<Network::MockConnection> client_connection;
  MockConnectionCallbacks client_callbacks;
  TestScopedRuntime scoped_runtime;
  Stats::TestUtil::TestStore client_stats_store;
  NiceMock<Random::MockRandomGenerator> random;
  envoy::config::core::v3::Http2ProtocolOptions http2_options;
  http2_options.mutable_hpack_table_size()->set_value(
      CommonUtility::OptionsLimits::DEFAULT_HPACK_TABLE_SIZE);
  http2_options.mutable_max_concurrent_streams()->set_value(
      CommonUtility::OptionsLimits::DEFAULT_MAX_CONCURRENT_STREAMS);
  http2_options.mutable_initial_stream_window_size()->set_value(
      CommonUtility::OptionsLimits::DEFAULT_INITIAL_STREAM_WINDOW_SIZE);
  http2_options.mutable_initial_connection_window_size()->set_value(
      CommonUtility::OptionsLimits::DEFAULT_INITIAL_CONNECTION_WINDOW_SIZE);
  uint32_t max_request_headers_kb = Http::DEFAULT_MAX_REQUEST_HEADERS_KB;
  uint32_t max_response_headers_count = Http::DEFAULT_MAX_HEADERS_COUNT;

  http2_options.mutable_use_oghttp2_codec()->set_value(true);
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http2_use_oghttp2", "false"}});

  auto client = std::make_unique<TestClientConnectionImpl>(
      client_connection, client_callbacks, *client_stats_store.rootScope(), http2_options, random,
      max_request_headers_kb, max_response_headers_count, ProdNghttp2SessionFactory::get());

  // The protocol option takes precedence over the runtime feature.
  EXPECT_TRUE(client->useOghttp2Library());

  http2_options.mutable_use_oghttp2_codec()->set_value(false);

  auto client2 = std::make_unique<TestClientConnectionImpl>(
      client_connection, client_callbacks, *client_stats_store.rootScope(), http2_options, random,
      max_request_headers_kb, max_response_headers_count, ProdNghttp2SessionFactory::get());

  EXPECT_FALSE(client2->useOghttp2Library());
}

TEST(CodecChoiceTest, ProtocolOptionNotSpecified) {
  NiceMock<Network::MockConnection> client_connection;
  MockConnectionCallbacks client_callbacks;
  Stats::TestUtil::TestStore client_stats_store;
  NiceMock<Random::MockRandomGenerator> random;
  envoy::config::core::v3::Http2ProtocolOptions http2_options;
  http2_options.mutable_hpack_table_size()->set_value(
      CommonUtility::OptionsLimits::DEFAULT_HPACK_TABLE_SIZE);
  http2_options.mutable_max_concurrent_streams()->set_value(
      CommonUtility::OptionsLimits::DEFAULT_MAX_CONCURRENT_STREAMS);
  http2_options.mutable_initial_stream_window_size()->set_value(
      CommonUtility::OptionsLimits::DEFAULT_INITIAL_STREAM_WINDOW_SIZE);
  http2_options.mutable_initial_connection_window_size()->set_value(
      CommonUtility::OptionsLimits::DEFAULT_INITIAL_CONNECTION_WINDOW_SIZE);
  uint32_t max_request_headers_kb = Http::DEFAULT_MAX_REQUEST_HEADERS_KB;
  uint32_t max_response_headers_count = Http::DEFAULT_MAX_HEADERS_COUNT;

  ASSERT_FALSE(http2_options.has_use_oghttp2_codec());
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.http2_use_oghttp2", "true"}});

  auto client = std::make_unique<TestClientConnectionImpl>(
      client_connection, client_callbacks, *client_stats_store.rootScope(), http2_options, random,
      max_request_headers_kb, max_response_headers_count, ProdNghttp2SessionFactory::get());

  // Since no protocol option is specified, the runtime feature is used.
  EXPECT_TRUE(client->useOghttp2Library());

  scoped_runtime.mergeValues({{"envoy.reloadable_features.http2_use_oghttp2", "false"}});

  auto client2 = std::make_unique<TestClientConnectionImpl>(
      client_connection, client_callbacks, *client_stats_store.rootScope(), http2_options, random,
      max_request_headers_kb, max_response_headers_count, ProdNghttp2SessionFactory::get());

  EXPECT_FALSE(client2->useOghttp2Library());
}

TEST_P(Http2CodecImplTest, DownstreamRequestCookieSizeLimit) {
  EXPECT_CALL(runtime_.snapshot_,
              getInteger("envoy.reloadable_features.http2_max_cookies_size_in_kb", 0))
      .WillRepeatedly(Return(1)); // 1 KB limit
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  request_headers.addCopy("cookie", std::string(1025, 'a')); // Exceeds 1KB

  EXPECT_CALL(server_stream_callbacks_, onResetStream(_, _));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());

  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  if (http2_implementation_ != Http2Impl::Oghttp2) {
    EXPECT_EQ(1, server_stats_store_.counter("http2.cookies_total_bytes_too_large").value());
  }
}

#ifdef NDEBUG
// These tests send invalid request and response header names which violate ASSERT while creating
// such request/response headers. So they can only be run in NDEBUG mode.
TEST_P(Http2CodecImplTest, InvalidHeadersFrameInvalid) {
  initialize();

  {
    const auto status = request_encoder_->encodeHeaders(
        TestRequestHeaderMapImpl{{":path", "/"}, {":method", "GET"}, {"x-foo\r\n", "/"}}, true);
    EXPECT_THAT(status, HasStatusMessage(testing::HasSubstr("invalid header name: x-foo\\r\\n")));
  }

  {
    const auto status = request_encoder_->encodeHeaders(
        TestRequestHeaderMapImpl{{":path", "/"}, {":method", "GET"}, {"x-foo", "hello\r\nGET"}},
        true);
    EXPECT_THAT(status, HasStatusMessage(testing::HasSubstr("invalid header value for: x-foo")));
  }
}
#endif

TEST_P(Http2CodecImplTest, HeaderListSizeTooLargeHistogram) {
  Runtime::maybeSetRuntimeGuard("envoy.reloadable_features.http2_record_histograms", true);
  Runtime::maybeSetRuntimeGuard("envoy.reloadable_features.http2_include_cookies_in_limits", false);
  max_request_headers_kb_ = 5;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  for (int i = 0; i < 60; i++) {
    request_headers.addCopy("cookie", std::string(100, 'a'));
  }

  // Request should succeed since cookie size is not counted toward size limit.
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  std::vector<uint64_t> header_sizes =
      server_stats_store_.histogramValues("http2.header_list_size", false);
  EXPECT_EQ(header_sizes.size(), 1);
  EXPECT_THAT(header_sizes, ElementsAre(Ge(6000)));
}

TEST_P(Http2CodecImplTest, CookieSizeHistogram) {
  Runtime::maybeSetRuntimeGuard("envoy.reloadable_features.http2_record_histograms", true);
  Runtime::maybeSetRuntimeGuard("envoy.reloadable_features.http2_include_cookies_in_limits", false);
  max_request_headers_kb_ = 5;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  for (int i = 0; i < 60; i++) {
    request_headers.addCopy("cookie", std::string(100, 'a'));
  }

  // Request should succeed since cookie size is not counted toward size limit.
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  auto cookie_sizes = server_stats_store_.histogramValues("http2.cookie_size", false);
  EXPECT_EQ(cookie_sizes.size(), 1);
  EXPECT_THAT(cookie_sizes, ElementsAre(Ge(6000)));
}

TEST_P(Http2CodecImplTest, TooManyHeadersHistogram) {
  Runtime::maybeSetRuntimeGuard("envoy.reloadable_features.http2_record_histograms", true);
  Runtime::maybeSetRuntimeGuard("envoy.reloadable_features.http2_include_cookies_in_limits", false);
  max_request_headers_count_ = 10;
  max_request_headers_kb_ = 100;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  for (int i = 0; i < 10; i++) {
    request_headers.addCopy(absl::StrCat("header", i), "value");
  }

  EXPECT_CALL(server_stream_callbacks_, onResetStream(StreamResetReason::RemoteReset, _));
  EXPECT_CALL(server_codec_event_callbacks_, onCodecLowLevelReset());
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  auto header_counts = server_stats_store_.histogramValues("http2.header_count", false);
  EXPECT_EQ(header_counts.size(), 1);
  EXPECT_THAT(header_counts, ElementsAre(Ge(10)));
}

TEST_P(Http2CodecImplTest, TooManyCookiesHistogram) {
  Runtime::maybeSetRuntimeGuard("envoy.reloadable_features.http2_record_histograms", true);
  Runtime::maybeSetRuntimeGuard("envoy.reloadable_features.http2_include_cookies_in_limits", false);
  max_request_headers_count_ = 10;
  max_request_headers_kb_ = 100;
  initialize();

  TestRequestHeaderMapImpl request_headers;
  HttpTestUtility::addDefaultHeaders(request_headers);
  for (int i = 0; i < 10; i++) {
    request_headers.addCopy("cookie", "value");
  }

  // Request should succeed since cookie size is not counted toward size limit.
  EXPECT_CALL(request_decoder_, decodeHeaders_(_, false));
  EXPECT_OK(request_encoder_->encodeHeaders(request_headers, false));
  driveToCompletion();

  std::vector<uint64_t> cookie_counts =
      server_stats_store_.histogramValues("http2.cookie_count", false);
  EXPECT_EQ(cookie_counts.size(), 1);
  EXPECT_THAT(cookie_counts, ElementsAre(Ge(10)));
}

// Verify that the nghttp2 RST_STREAM rate limiter is configurable via stream_reset_burst and
// stream_reset_rate. When the burst budget is exhausted by incoming RST_STREAM frames, the server
// should send GOAWAY and close the connection.
TEST_P(Http2CodecImplTest, StreamResetRateLimitConfigurable) {
  if (http2_implementation_ == Http2Impl::Oghttp2) {
    // stream_reset_burst/rate only apply to nghttp2.
    initialize();
    return;
  }

  // Set a very small burst so it is exhausted after a few RST_STREAM frames.
  const uint32_t burst = 5;
  server_http2_options_.mutable_stream_reset_burst()->set_value(burst);
  server_http2_options_.mutable_stream_reset_rate()->set_value(0);
  initialize();

  // Send `burst + 1` streams that the client immediately resets. Each reset sends a RST_STREAM
  // to the server and drains one token from its rate-limiter bucket.
  for (uint32_t i = 0; i < burst + 1; ++i) {
    MockResponseDecoder response_decoder;
    RequestEncoder* encoder = (i == 0) ? request_encoder_ : &client_->newStream(response_decoder);

    TestRequestHeaderMapImpl request_headers;
    HttpTestUtility::addDefaultHeaders(request_headers);
    EXPECT_CALL(request_decoder_, decodeHeaders_(_, false)).RetiresOnSaturation();
    EXPECT_OK(encoder->encodeHeaders(request_headers, false));
    driveToCompletion();

    MockStreamCallbacks client_stream_callbacks;
    encoder->getStream().addCallbacks(client_stream_callbacks);
    EXPECT_CALL(server_stream_callbacks_, onResetStream(StreamResetReason::RemoteReset, _))
        .RetiresOnSaturation();
    EXPECT_CALL(client_stream_callbacks, onResetStream(StreamResetReason::LocalReset, _))
        .RetiresOnSaturation();
    encoder->getStream().resetStream(StreamResetReason::LocalReset);
    // On the last reset the burst is exhausted: nghttp2 sends GOAWAY synchronously during
    // driveToCompletion, so the expectation must be registered before the drive runs.
    if (i == burst) {
      EXPECT_CALL(client_callbacks_, onGoAway(Http::GoAwayErrorCode::Other));
    }
    driveToCompletion();
  }
}

TEST_P(Http2CodecImplTest, TrackCodecConnections) {
  initialize();

  std::string active_impl = (http2_implementation_ == Http2Impl::Oghttp2) ? "oghttp2" : "nghttp2";
  std::string inactive_impl = (http2_implementation_ == Http2Impl::Oghttp2) ? "nghttp2" : "oghttp2";

  // Client stats store: Envoy acts as client, so only upstream should have counts for active_impl.
  EXPECT_EQ(1,
            client_stats_store_.counter("http2." + active_impl + "_upstream_connections").value());
  EXPECT_EQ(
      0, client_stats_store_.counter("http2." + inactive_impl + "_upstream_connections").value());

  // Server stats store: Envoy acts as server, so only downstream should have counts for
  // active_impl.
  EXPECT_EQ(
      1, server_stats_store_.counter("http2." + active_impl + "_downstream_connections").value());
  EXPECT_EQ(
      0, server_stats_store_.counter("http2." + inactive_impl + "_downstream_connections").value());
}

} // namespace Http2
} // namespace Http
} // namespace Envoy
