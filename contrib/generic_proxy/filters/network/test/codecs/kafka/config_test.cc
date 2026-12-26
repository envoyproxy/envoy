#include <cstdint>
#include <memory>
#include <optional>

#include "test/extensions/filters/network/generic_proxy/mocks/codec.h"
#include "test/mocks/network/connection.h"

#include "contrib/generic_proxy/filters/network/source/codecs/kafka/config.h"
#include "contrib/kafka/filters/network/source/external/requests.h"
#include "contrib/kafka/filters/network/source/external/responses.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace GenericProxy {
namespace Codec {
namespace Kafka {
namespace {

using testing::NiceMock;

TEST(KafkaCodecTest, SimpleFrameTest) {

  {
    auto request =
        std::make_shared<NetworkFilters::Kafka::Request<NetworkFilters::Kafka::FetchRequest>>(
            NetworkFilters::Kafka::RequestHeader(NetworkFilters::Kafka::FETCH_REQUEST_API_KEY, 0, 3,
                                                 std::nullopt),
            NetworkFilters::Kafka::FetchRequest({}, {}, {}, {}));

    KafkaRequestFrame frame(request);
    EXPECT_EQ(frame.frameFlags().streamId(), 3);
  }

  {
    KafkaResponseFrame frame(nullptr);
    EXPECT_EQ(frame.protocol(), "kafka");
    EXPECT_EQ(frame.frameFlags().streamId(), 0);
  }

  {
    auto response =
        std::make_shared<NetworkFilters::Kafka::Response<NetworkFilters::Kafka::FetchResponse>>(
            NetworkFilters::Kafka::ResponseMetadata(NetworkFilters::Kafka::FETCH_REQUEST_API_KEY, 0,
                                                    3),
            NetworkFilters::Kafka::FetchResponse({}, {}));

    KafkaResponseFrame frame(response);
    EXPECT_EQ(frame.frameFlags().streamId(), 3);
  }
}

TEST(KafkaCodecTest, KafkaRequestCallbacksTest) {
  NiceMock<GenericProxy::MockServerCodecCallbacks> callbacks;
  NiceMock<Network::MockServerConnection> mock_connection;
  ON_CALL(callbacks, connection())
      .WillByDefault(testing::Return(makeOptRef<Network::Connection>(mock_connection)));

  KafkaRequestCallbacks request_callbacks(callbacks);

  {
    EXPECT_CALL(callbacks, onDecodingSuccess(_, _));

    auto request =
        std::make_shared<NetworkFilters::Kafka::Request<NetworkFilters::Kafka::FetchRequest>>(
            NetworkFilters::Kafka::RequestHeader(NetworkFilters::Kafka::FETCH_REQUEST_API_KEY, 0, 3,
                                                 std::nullopt),
            NetworkFilters::Kafka::FetchRequest({}, {}, {}, {}));

    request_callbacks.onMessage(request);
  }

  {
    EXPECT_CALL(callbacks, onDecodingFailure(_));
    request_callbacks.onFailedParse(nullptr);
  }
}

TEST(KafkaCodecTest, KafkaResponseCallbacksTest) {
  NiceMock<GenericProxy::MockClientCodecCallbacks> callbacks;
  NiceMock<Network::MockClientConnection> mock_connection;
  ON_CALL(callbacks, connection())
      .WillByDefault(testing::Return(makeOptRef<Network::Connection>(mock_connection)));

  KafkaResponseCallbacks response_callbacks(callbacks);

  {
    EXPECT_CALL(callbacks, onDecodingSuccess(_, _));

    auto response =
        std::make_shared<NetworkFilters::Kafka::Response<NetworkFilters::Kafka::FetchResponse>>(
            NetworkFilters::Kafka::ResponseMetadata(NetworkFilters::Kafka::FETCH_REQUEST_API_KEY, 0,
                                                    3),
            NetworkFilters::Kafka::FetchResponse({}, {}));

    response_callbacks.onMessage(response);
  }

  {
    EXPECT_CALL(callbacks, onDecodingFailure(_));
    response_callbacks.onFailedParse(nullptr);
  }
}

TEST(KafkaCodecTest, KafkaServerCodecTest) {
  NiceMock<GenericProxy::MockServerCodecCallbacks> callbacks;
  NiceMock<Network::MockServerConnection> mock_connection;
  ON_CALL(callbacks, connection())
      .WillByDefault(testing::Return(makeOptRef<Network::Connection>(mock_connection)));

  KafkaServerCodec server_codec;
  server_codec.setCodecCallbacks(callbacks);

  {
    // Test respond() method.

    auto request =
        std::make_shared<NetworkFilters::Kafka::Request<NetworkFilters::Kafka::FetchRequest>>(
            NetworkFilters::Kafka::RequestHeader(NetworkFilters::Kafka::FETCH_REQUEST_API_KEY, 0, 3,
                                                 std::nullopt),
            NetworkFilters::Kafka::FetchRequest({}, {}, {}, {}));

    KafkaRequestFrame frame(request);
    auto local_response = server_codec.respond(absl::OkStatus(), "", frame);

    EXPECT_NE(local_response, nullptr);
    EXPECT_EQ(dynamic_cast<KafkaResponseFrame*>(local_response.get())->response_, nullptr);
  }

  {
    // Test decode() method.
    ON_CALL(mock_connection, bufferLimit()).WillByDefault(testing::Return(1024 * 1024));
    EXPECT_CALL(callbacks, onDecodingSuccess(_, _))
        .WillOnce([](RequestHeaderFramePtr request, std::optional<StartTime>) {
          EXPECT_EQ(dynamic_cast<KafkaRequestFrame*>(request.get())
                        ->request_->request_header_.correlation_id_,
                    3);
        });

    auto request =
        std::make_shared<NetworkFilters::Kafka::Request<NetworkFilters::Kafka::FetchRequest>>(
            NetworkFilters::Kafka::RequestHeader(NetworkFilters::Kafka::FETCH_REQUEST_API_KEY, 0, 3,
                                                 std::nullopt),
            NetworkFilters::Kafka::FetchRequest({}, {}, {}, {}));

    Buffer::OwnedImpl buffer;
    const uint32_t size = htobe32(request->computeSize());
    buffer.add(&size, sizeof(size)); // Encode data length.

    request->encode(buffer);
    server_codec.decode(buffer, false);
  }

  {
    // Test decode buffer limit.
    ON_CALL(mock_connection, bufferLimit()).WillByDefault(testing::Return(4));
    EXPECT_CALL(callbacks, onDecodingFailure(_));
    auto request =
        std::make_shared<NetworkFilters::Kafka::Request<NetworkFilters::Kafka::FetchRequest>>(
            NetworkFilters::Kafka::RequestHeader(NetworkFilters::Kafka::FETCH_REQUEST_API_KEY, 0, 3,
                                                 std::nullopt),
            NetworkFilters::Kafka::FetchRequest({}, {}, {}, {}));

    Buffer::OwnedImpl buffer;
    const uint32_t size = htobe32(request->computeSize());
    buffer.add(&size, sizeof(size)); // Encode data length.

    request->encode(buffer);
    server_codec.decode(buffer, false);
  }

  {
    // Test encode() method with non-response frame.

    NiceMock<GenericProxy::MockEncodingContext> encoding_context;

    auto request =
        std::make_shared<NetworkFilters::Kafka::Request<NetworkFilters::Kafka::FetchRequest>>(
            NetworkFilters::Kafka::RequestHeader(NetworkFilters::Kafka::FETCH_REQUEST_API_KEY, 0, 3,
                                                 std::nullopt),
            NetworkFilters::Kafka::FetchRequest({}, {}, {}, {}));
    KafkaRequestFrame request_frame(request);

    auto status_or = server_codec.encode(request_frame, encoding_context);
    EXPECT_FALSE(status_or.ok());
    EXPECT_EQ(status_or.status().message(), "Invalid response frame type");
  }

  {
    // Test encode() method without actual response.

    NiceMock<GenericProxy::MockEncodingContext> encoding_context;

    KafkaResponseFrame response_frame(nullptr);

    auto status_or = server_codec.encode(response_frame, encoding_context);
    EXPECT_FALSE(status_or.ok());
    EXPECT_EQ(status_or.status().message(), "Invalid empty response frame");
  }

  {
    // Test encode() method with response.

    NiceMock<GenericProxy::MockEncodingContext> encoding_context;

    auto response =
        std::make_shared<NetworkFilters::Kafka::Response<NetworkFilters::Kafka::FetchResponse>>(
            NetworkFilters::Kafka::ResponseMetadata(NetworkFilters::Kafka::FETCH_REQUEST_API_KEY, 0,
                                                    3),
            NetworkFilters::Kafka::FetchResponse({}, {}));

    KafkaResponseFrame response_frame(response);

    Envoy::Buffer::OwnedImpl dst_buffer;
    const uint32_t size = htobe32(response->computeSize());
    dst_buffer.add(&size, sizeof(size)); // Encode data length.
    response->encode(dst_buffer);

    EXPECT_CALL(callbacks, writeToConnection(_)).WillOnce([&](Buffer::Instance& buffer) {
      EXPECT_EQ(buffer.toString(), dst_buffer.toString());
      buffer.drain(buffer.length());
    });
    EXPECT_TRUE(server_codec.encode(response_frame, encoding_context).ok());
  }
}

TEST(KafkaCodecTest, KafkaServerCodecInvalidRequest) {
  NiceMock<GenericProxy::MockServerCodecCallbacks> callbacks;
  NiceMock<Network::MockServerConnection> mock_connection;
  ON_CALL(callbacks, connection())
      .WillByDefault(testing::Return(makeOptRef<Network::Connection>(mock_connection)));
  ON_CALL(mock_connection, bufferLimit()).WillByDefault(testing::Return(1024 * 1024));

  KafkaServerCodec server_codec;
  server_codec.setCodecCallbacks(callbacks);

  Buffer::OwnedImpl buffer;
  buffer.writeBEInt<int32_t>(10); // Request length.
  buffer.writeBEInt<int16_t>(NetworkFilters::Kafka::FETCH_REQUEST_API_KEY);
  buffer.writeBEInt<int16_t>(0);  // API version.
  buffer.writeBEInt<int32_t>(3);  // Correlation id.
  buffer.writeBEInt<int16_t>(-2); // Invalid length of the client id.

  EXPECT_CALL(callbacks, onDecodingSuccess(_, _)).Times(0);
  EXPECT_CALL(callbacks, onDecodingFailure(_));
  server_codec.decode(buffer, false);
  EXPECT_EQ(0, server_codec.request_buffer_.length());
}

TEST(KafkaCodecTest, KafkaClientCodecUnexpectedResponse) {
  NiceMock<GenericProxy::MockClientCodecCallbacks> callbacks;
  NiceMock<Network::MockClientConnection> mock_connection;
  ON_CALL(callbacks, connection())
      .WillByDefault(testing::Return(makeOptRef<Network::Connection>(mock_connection)));
  ON_CALL(mock_connection, bufferLimit()).WillByDefault(testing::Return(1024 * 1024));

  KafkaClientCodec client_codec;
  client_codec.setCodecCallbacks(callbacks);

  Buffer::OwnedImpl buffer;
  buffer.writeBEInt<int32_t>(4);  // Response length.
  buffer.writeBEInt<int32_t>(99); // Correlation id without a request.

  EXPECT_CALL(callbacks, onDecodingSuccess(_, _)).Times(0);
  EXPECT_CALL(callbacks, onDecodingFailure(_));
  client_codec.decode(buffer, false);
  EXPECT_EQ(0, client_codec.response_buffer_.length());
}

TEST(KafkaCodecTest, KafkaClientCodecTest) {
  NiceMock<GenericProxy::MockClientCodecCallbacks> callbacks;
  NiceMock<Network::MockClientConnection> mock_connection;
  ON_CALL(callbacks, connection())
      .WillByDefault(testing::Return(makeOptRef<Network::Connection>(mock_connection)));

  KafkaClientCodec client_codec;
  client_codec.setCodecCallbacks(callbacks);

  {
    // Test decode() method.
    ON_CALL(mock_connection, bufferLimit()).WillByDefault(testing::Return(1024 * 1024));
    EXPECT_CALL(callbacks, onDecodingSuccess(_, _))
        .WillOnce([](ResponseHeaderFramePtr response, std::optional<StartTime>) {
          EXPECT_EQ(dynamic_cast<KafkaResponseFrame*>(response.get())
                        ->response_->metadata_.correlation_id_,
                    3);
        });

    auto response =
        std::make_shared<NetworkFilters::Kafka::Response<NetworkFilters::Kafka::FetchResponse>>(
            NetworkFilters::Kafka::ResponseMetadata(NetworkFilters::Kafka::FETCH_REQUEST_API_KEY, 0,
                                                    3),
            NetworkFilters::Kafka::FetchResponse({}, {}));

    Buffer::OwnedImpl buffer;
    const uint32_t size = htobe32(response->computeSize());
    buffer.add(&size, sizeof(size)); // Encode data length.

    response->encode(buffer);

    client_codec.response_decoder_->expectResponse(3, 0, 0);
    client_codec.decode(buffer, false);
  }

  {
    // Test decode buffer limit.
    ON_CALL(mock_connection, bufferLimit()).WillByDefault(testing::Return(4));
    EXPECT_CALL(callbacks, onDecodingFailure(_));
    auto response =
        std::make_shared<NetworkFilters::Kafka::Response<NetworkFilters::Kafka::FetchResponse>>(
            NetworkFilters::Kafka::ResponseMetadata(NetworkFilters::Kafka::FETCH_REQUEST_API_KEY, 0,
                                                    3),
            NetworkFilters::Kafka::FetchResponse({}, {}));

    Buffer::OwnedImpl buffer;
    const uint32_t size = htobe32(response->computeSize());
    buffer.add(&size, sizeof(size)); // Encode data length.

    response->encode(buffer);
    client_codec.decode(buffer, false);
  }

  {
    // Test encode() method with non-request frame.

    NiceMock<GenericProxy::MockEncodingContext> encoding_context;

    auto response =
        std::make_shared<NetworkFilters::Kafka::Response<NetworkFilters::Kafka::FetchResponse>>(
            NetworkFilters::Kafka::ResponseMetadata(NetworkFilters::Kafka::FETCH_REQUEST_API_KEY, 0,
                                                    3),
            NetworkFilters::Kafka::FetchResponse({}, {}));
    KafkaResponseFrame response_frame(response);

    auto status_or = client_codec.encode(response_frame, encoding_context);
    EXPECT_FALSE(status_or.ok());
    EXPECT_EQ(status_or.status().message(), "Invalid request frame type");
  }

  {
    // Test encode() method with request.

    NiceMock<GenericProxy::MockEncodingContext> encoding_context;

    auto request =
        std::make_shared<NetworkFilters::Kafka::Request<NetworkFilters::Kafka::FetchRequest>>(
            NetworkFilters::Kafka::RequestHeader(NetworkFilters::Kafka::FETCH_REQUEST_API_KEY, 0, 3,
                                                 std::nullopt),
            NetworkFilters::Kafka::FetchRequest({}, {}, {}, {}));

    KafkaRequestFrame request_frame(request);

    Envoy::Buffer::OwnedImpl dst_buffer;
    const uint32_t size = htobe32(request->computeSize());
    dst_buffer.add(&size, sizeof(size)); // Encode data length.
    request->encode(dst_buffer);

    EXPECT_CALL(callbacks, writeToConnection(_)).WillOnce([&](Buffer::Instance& buffer) {
      EXPECT_EQ(buffer.toString(), dst_buffer.toString());
      buffer.drain(buffer.length());
    });

    EXPECT_TRUE(client_codec.encode(request_frame, encoding_context).ok());
  }
}

} // namespace
} // namespace Kafka
} // namespace Codec
} // namespace GenericProxy
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy
