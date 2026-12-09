#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "envoy/extensions/transport_sockets/starttls/v3/starttls.pb.h"
#include "envoy/extensions/transport_sockets/starttls/v3/starttls.pb.validate.h"
#include "envoy/network/connection.h"

#include "source/common/buffer/watermark_buffer.h"
#include "source/common/network/raw_buffer_socket.h"
#include "source/common/network/transport_socket_options_impl.h"
#include "source/extensions/transport_sockets/starttls/starttls_socket.h"

#include "test/mocks/network/io_handle.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/network/transport_socket.h"

namespace Envoy {
namespace Extensions {
namespace TransportSockets {
namespace StartTls {

using testing::_;
using testing::Invoke;
using testing::ReturnRef;

class StartTlsTransportSocketMock : public Network::MockTransportSocket {
public:
  MOCK_METHOD(void, Die, ());
  ~StartTlsTransportSocketMock() override { Die(); }
};

TEST(StartTlsTest, BasicSwitch) {
  Network::TransportSocketOptionsConstSharedPtr options =
      std::make_shared<Network::TransportSocketOptionsImpl>();
  NiceMock<Network::MockTransportSocketCallbacks> transport_callbacks;
  NiceMock<StartTlsTransportSocketMock>* raw_socket = new NiceMock<StartTlsTransportSocketMock>;
  Network::MockTransportSocket* ssl_socket = new Network::MockTransportSocket;
  Buffer::OwnedImpl buf;

  std::unique_ptr<StartTlsSocket> socket = std::make_unique<StartTlsSocket>(
      Network::TransportSocketPtr(raw_socket), Network::TransportSocketPtr(ssl_socket), options);
  socket->setTransportSocketCallbacks(transport_callbacks);

  // StartTls socket is initial clear-text state. All calls should be forwarded to raw socket.
  ASSERT_THAT(socket->protocol(), "starttls");
  EXPECT_CALL(*raw_socket, onConnected());
  EXPECT_CALL(*ssl_socket, onConnected()).Times(0);
  socket->onConnected();

  EXPECT_CALL(*raw_socket, failureReason());
  EXPECT_CALL(*ssl_socket, failureReason()).Times(0);
  socket->failureReason();

  EXPECT_CALL(*raw_socket, canFlushClose());
  EXPECT_CALL(*ssl_socket, canFlushClose()).Times(0);
  socket->canFlushClose();

  EXPECT_CALL(*raw_socket, configureInitialCongestionWindow(100, std::chrono::microseconds(123)));
  EXPECT_CALL(*ssl_socket, configureInitialCongestionWindow(_, _)).Times(0);
  socket->configureInitialCongestionWindow(100, std::chrono::microseconds(123));

  EXPECT_CALL(*raw_socket, ssl());
  EXPECT_CALL(*ssl_socket, ssl()).Times(0);
  socket->ssl();

  EXPECT_CALL(*raw_socket, closeSocket(Network::ConnectionEvent::RemoteClose, false));
  EXPECT_CALL(*ssl_socket, closeSocket(Network::ConnectionEvent::RemoteClose, false)).Times(0);
  socket->closeSocket(Network::ConnectionEvent::RemoteClose, false);

  EXPECT_CALL(*raw_socket, doRead(_));
  EXPECT_CALL(*ssl_socket, doRead(_)).Times(0);
  socket->doRead(buf);

  EXPECT_CALL(*raw_socket, doWrite(_, true));
  EXPECT_CALL(*ssl_socket, doWrite(_, true)).Times(0);
  socket->doWrite(buf, true);

  // Now switch to Tls. During the switch, the new socket should register for callbacks
  // and connect.
  EXPECT_CALL(*ssl_socket, ssl());
  EXPECT_CALL(*ssl_socket, setTransportSocketCallbacks(_));
  EXPECT_CALL(*ssl_socket, onConnected);
  // Make sure that raw socket is destructed.
  EXPECT_CALL(*raw_socket, Die);
  socket->startSecureTransport();

  // Calling again should do nothing: No subsequent registration for callbacks
  // and no onConnected.
  socket->startSecureTransport();

  // Now calls to all methods should be forwarded to ssl_socket.
  // raw_socket has been destructed when switch to tls happened.
  ASSERT_THAT(socket->protocol(), "starttls");
  EXPECT_CALL(*ssl_socket, onConnected());
  socket->onConnected();

  EXPECT_CALL(*ssl_socket, failureReason());
  socket->failureReason();

  EXPECT_CALL(*ssl_socket, canFlushClose());
  socket->canFlushClose();

  EXPECT_CALL(*ssl_socket, configureInitialCongestionWindow(200, std::chrono::microseconds(223)));
  socket->configureInitialCongestionWindow(200, std::chrono::microseconds(223));

  EXPECT_CALL(*ssl_socket, ssl());
  socket->ssl();

  EXPECT_CALL(*ssl_socket, closeSocket(Network::ConnectionEvent::RemoteClose, false));
  socket->closeSocket(Network::ConnectionEvent::RemoteClose, false);

  EXPECT_CALL(*ssl_socket, doRead(_));
  socket->doRead(buf);

  EXPECT_CALL(*ssl_socket, doWrite(_, true));
  socket->doWrite(buf, true);
}

TEST(StartTlsTest, CallbackProxy) {

  Network::TransportSocketOptionsConstSharedPtr options =
      std::make_shared<Network::TransportSocketOptionsImpl>();
  Network::MockTransportSocketCallbacks transport_callbacks;
  NiceMock<Network::MockTransportSocket>* raw_socket = new NiceMock<Network::MockTransportSocket>;
  NiceMock<Network::MockTransportSocket>* ssl_socket = new NiceMock<Network::MockTransportSocket>;

  std::unique_ptr<StartTlsSocket> socket = std::make_unique<StartTlsSocket>(
      Network::TransportSocketPtr(raw_socket), Network::TransportSocketPtr(ssl_socket), options);
  socket->setTransportSocketCallbacks(transport_callbacks);

  // This is an instance of the StartTlsSocket::CallbackProxy which wraps the above
  // transport_callbacks
  Network::TransportSocketCallbacks* proxy = raw_socket->callbacks_;

  // Verify raiseEvent logic

  // Connected should only called once. When ssl_socket takes over it also raises Connected,
  // which we don't want to propagate.
  EXPECT_CALL(transport_callbacks, raiseEvent(Network::ConnectionEvent::Connected));
  EXPECT_CALL(transport_callbacks, flushWriteBuffer);
  proxy->raiseEvent(Network::ConnectionEvent::Connected);
  proxy->raiseEvent(Network::ConnectionEvent::Connected);

  // Should get multiples of other events
  EXPECT_CALL(transport_callbacks, raiseEvent(Network::ConnectionEvent::RemoteClose)).Times(2);
  proxy->raiseEvent(Network::ConnectionEvent::RemoteClose);
  proxy->raiseEvent(Network::ConnectionEvent::RemoteClose);

  // Connected should get raised again after !Connected but only once
  EXPECT_CALL(transport_callbacks, raiseEvent(Network::ConnectionEvent::Connected));
  EXPECT_CALL(transport_callbacks, flushWriteBuffer);
  proxy->raiseEvent(Network::ConnectionEvent::Connected);
  proxy->raiseEvent(Network::ConnectionEvent::Connected);

  // Verify all the passthrough functions work

  Network::MockIoHandle handle;
  EXPECT_CALL(transport_callbacks, ioHandle()).WillOnce(testing::ReturnRef(handle));
  proxy->ioHandle();

  // Check const version of ioHandle
  EXPECT_CALL(testing::Const(transport_callbacks), ioHandle()).WillOnce(testing::ReturnRef(handle));
  static_cast<const Network::TransportSocketCallbacks*>(proxy)->ioHandle();

  Network::MockConnection connection;
  EXPECT_CALL(transport_callbacks, connection()).WillOnce(testing::ReturnRef(connection));
  proxy->connection();

  EXPECT_CALL(transport_callbacks, shouldDrainReadBuffer()).WillOnce(testing::Return(true));
  proxy->shouldDrainReadBuffer();

  EXPECT_CALL(transport_callbacks, setTransportSocketIsReadable());
  proxy->setTransportSocketIsReadable();

  EXPECT_CALL(transport_callbacks, flushWriteBuffer());
  proxy->flushWriteBuffer();
}

// A write that drains the connection's write buffer can fire the low watermark, and a connection
// callback may ask for the switch from there. The clear-text socket is still inside doWrite(), so
// the switch is refused and the write finishes on the clear-text socket.
TEST(StartTlsTest, RefusesSwitchRequestedDuringWrite) {
  NiceMock<Network::MockTransportSocketCallbacks> transport_callbacks;
  NiceMock<Network::MockIoHandle> io_handle;
  ON_CALL(transport_callbacks, ioHandle()).WillByDefault(ReturnRef(io_handle));
  NiceMock<StartTlsTransportSocketMock>* ssl_socket = new NiceMock<StartTlsTransportSocketMock>;

  auto socket = std::make_unique<StartTlsSocket>(std::make_unique<Network::RawBufferSocket>(),
                                                 Network::TransportSocketPtr(ssl_socket), nullptr);
  socket->setTransportSocketCallbacks(transport_callbacks);

  std::optional<bool> switched_during_write;
  Buffer::WatermarkBuffer buffer([&]() { switched_during_write = socket->startSecureTransport(); },
                                 []() {}, []() {});
  buffer.setWatermarks(100);
  buffer.add(std::string(150, 'a'));

  // The first write drains the buffer to its low watermark and leaves bytes queued, so the
  // clear-text socket writes again after the low watermark callback returns.
  EXPECT_CALL(io_handle, write(_))
      .WillOnce(Invoke([](Buffer::Instance& buf) {
        buf.drain(100);
        return Api::IoCallUint64Result(100, Api::IoError::none());
      }))
      .WillOnce(Invoke([](Buffer::Instance& buf) {
        buf.drain(50);
        return Api::IoCallUint64Result(50, Api::IoError::none());
      }));
  EXPECT_CALL(*ssl_socket, setTransportSocketCallbacks(_)).Times(0);
  EXPECT_CALL(*ssl_socket, onConnected()).Times(0);

  const Network::IoResult result = socket->doWrite(buffer, false);
  ASSERT_TRUE(switched_during_write.has_value());
  EXPECT_FALSE(switched_during_write.value());
  EXPECT_EQ(Network::PostIoAction::KeepOpen, result.action_);
  EXPECT_EQ(150, result.bytes_processed_);
  EXPECT_EQ(0, buffer.length());
  testing::Mock::VerifyAndClearExpectations(ssl_socket);

  // Once the write has returned, the switch goes ahead.
  EXPECT_CALL(*ssl_socket, setTransportSocketCallbacks(_));
  EXPECT_CALL(*ssl_socket, onConnected());
  EXPECT_TRUE(socket->startSecureTransport());
  EXPECT_CALL(*ssl_socket, doWrite(_, false));
  socket->doWrite(buffer, false);
}

// A callback can start a nested write, for example by flushing the write buffer, before it asks
// for the switch. The outer write is still running after the nested one returns, so the switch is
// still refused.
TEST(StartTlsTest, RefusesSwitchRequestedAfterNestedWrite) {
  NiceMock<Network::MockTransportSocketCallbacks> transport_callbacks;
  NiceMock<Network::MockIoHandle> io_handle;
  ON_CALL(transport_callbacks, ioHandle()).WillByDefault(ReturnRef(io_handle));
  NiceMock<StartTlsTransportSocketMock>* ssl_socket = new NiceMock<StartTlsTransportSocketMock>;

  auto socket = std::make_unique<StartTlsSocket>(std::make_unique<Network::RawBufferSocket>(),
                                                 Network::TransportSocketPtr(ssl_socket), nullptr);
  socket->setTransportSocketCallbacks(transport_callbacks);

  std::optional<bool> switched_during_write;
  Buffer::OwnedImpl nested_buffer;
  Buffer::WatermarkBuffer buffer(
      [&]() {
        socket->doWrite(nested_buffer, false);
        switched_during_write = socket->startSecureTransport();
      },
      []() {}, []() {});
  buffer.setWatermarks(100);
  buffer.add(std::string(150, 'a'));

  // One write empties the buffer, the most common way a write fires the low watermark. Without
  // the count the switch would go through here, and the clear-text socket would then read its
  // freed members only with trace logging on or the stream ending.
  EXPECT_CALL(io_handle, write(_)).WillOnce(Invoke([](Buffer::Instance& buf) {
    buf.drain(150);
    return Api::IoCallUint64Result(150, Api::IoError::none());
  }));
  EXPECT_CALL(*ssl_socket, setTransportSocketCallbacks(_)).Times(0);
  EXPECT_CALL(*ssl_socket, onConnected()).Times(0);

  const Network::IoResult result = socket->doWrite(buffer, false);
  ASSERT_TRUE(switched_during_write.has_value());
  EXPECT_FALSE(switched_during_write.value());
  EXPECT_EQ(150, result.bytes_processed_);
  testing::Mock::VerifyAndClearExpectations(ssl_socket);

  EXPECT_CALL(*ssl_socket, onConnected());
  EXPECT_TRUE(socket->startSecureTransport());
}

// The same request from a write that empties the buffer and ends the stream. The clear-text
// socket still shuts down the write side after the low watermark callback returns.
TEST(StartTlsTest, RefusesSwitchRequestedDuringFinalWrite) {
  NiceMock<Network::MockTransportSocketCallbacks> transport_callbacks;
  NiceMock<Network::MockIoHandle> io_handle;
  ON_CALL(transport_callbacks, ioHandle()).WillByDefault(ReturnRef(io_handle));
  NiceMock<StartTlsTransportSocketMock>* ssl_socket = new NiceMock<StartTlsTransportSocketMock>;

  auto socket = std::make_unique<StartTlsSocket>(std::make_unique<Network::RawBufferSocket>(),
                                                 Network::TransportSocketPtr(ssl_socket), nullptr);
  socket->setTransportSocketCallbacks(transport_callbacks);

  std::optional<bool> switched_during_write;
  Buffer::WatermarkBuffer buffer([&]() { switched_during_write = socket->startSecureTransport(); },
                                 []() {}, []() {});
  buffer.setWatermarks(100);
  buffer.add(std::string(150, 'a'));

  EXPECT_CALL(io_handle, write(_)).WillOnce(Invoke([](Buffer::Instance& buf) {
    buf.drain(150);
    return Api::IoCallUint64Result(150, Api::IoError::none());
  }));
  EXPECT_CALL(io_handle, shutdown(ENVOY_SHUT_WR));
  EXPECT_CALL(*ssl_socket, setTransportSocketCallbacks(_)).Times(0);
  EXPECT_CALL(*ssl_socket, onConnected()).Times(0);

  const Network::IoResult result = socket->doWrite(buffer, true);
  ASSERT_TRUE(switched_during_write.has_value());
  EXPECT_FALSE(switched_during_write.value());
  EXPECT_EQ(Network::PostIoAction::KeepOpen, result.action_);
  EXPECT_EQ(150, result.bytes_processed_);
}

// A switch requested while the clear-text socket reads is refused too, and allowed after the read.
TEST(StartTlsTest, RefusesSwitchRequestedDuringRead) {
  NiceMock<Network::MockTransportSocketCallbacks> transport_callbacks;
  NiceMock<StartTlsTransportSocketMock>* raw_socket = new NiceMock<StartTlsTransportSocketMock>;
  NiceMock<StartTlsTransportSocketMock>* ssl_socket = new NiceMock<StartTlsTransportSocketMock>;

  auto socket = std::make_unique<StartTlsSocket>(Network::TransportSocketPtr(raw_socket),
                                                 Network::TransportSocketPtr(ssl_socket), nullptr);
  socket->setTransportSocketCallbacks(transport_callbacks);

  Buffer::OwnedImpl buffer;
  std::optional<bool> switched_during_read;
  EXPECT_CALL(*raw_socket, doRead(_)).WillOnce(Invoke([&](Buffer::Instance&) {
    switched_during_read = socket->startSecureTransport();
    return Network::IoResult{Network::PostIoAction::KeepOpen, 0, false, std::nullopt};
  }));
  EXPECT_CALL(*ssl_socket, onConnected()).Times(0);
  EXPECT_CALL(*raw_socket, Die).Times(0);
  socket->doRead(buffer);
  ASSERT_TRUE(switched_during_read.has_value());
  EXPECT_FALSE(switched_during_read.value());
  testing::Mock::VerifyAndClearExpectations(raw_socket);
  testing::Mock::VerifyAndClearExpectations(ssl_socket);

  EXPECT_CALL(*ssl_socket, onConnected());
  EXPECT_CALL(*raw_socket, Die);
  EXPECT_TRUE(socket->startSecureTransport());
}

// The Connected event is not counted as a read or a write, so a callback can still switch from it.
// The clear-text socket raises the event as its last step and touches nothing after it.
TEST(StartTlsTest, AllowsSwitchRequestedFromConnectedEvent) {
  NiceMock<Network::MockTransportSocketCallbacks> transport_callbacks;
  NiceMock<StartTlsTransportSocketMock>* ssl_socket = new NiceMock<StartTlsTransportSocketMock>;

  auto socket = std::make_unique<StartTlsSocket>(std::make_unique<Network::RawBufferSocket>(),
                                                 Network::TransportSocketPtr(ssl_socket), nullptr);
  socket->setTransportSocketCallbacks(transport_callbacks);

  std::optional<bool> switched_on_connected;
  EXPECT_CALL(transport_callbacks, raiseEvent(Network::ConnectionEvent::Connected))
      .WillOnce(Invoke([&](Network::ConnectionEvent) {
        switched_on_connected = socket->startSecureTransport();
      }));
  EXPECT_CALL(*ssl_socket, setTransportSocketCallbacks(_));
  EXPECT_CALL(*ssl_socket, onConnected());
  socket->onConnected();
  ASSERT_TRUE(switched_on_connected.has_value());
  EXPECT_TRUE(switched_on_connected.value());
}

// Factory test.
TEST(StartTls, BasicFactoryTest) {
  NiceMock<Network::MockTransportSocketFactory>* raw_buffer_factory =
      new NiceMock<Network::MockTransportSocketFactory>;
  NiceMock<Network::MockTransportSocketFactory>* ssl_factory =
      new NiceMock<Network::MockTransportSocketFactory>;
  std::unique_ptr<StartTlsSocketFactory> factory = std::make_unique<StartTlsSocketFactory>(
      Network::UpstreamTransportSocketFactoryPtr(raw_buffer_factory),
      Network::UpstreamTransportSocketFactoryPtr(ssl_factory));
  ASSERT_FALSE(factory->implementsSecureTransport());
  ASSERT_EQ(factory->sslCtx(), ssl_factory->sslCtx());
  ASSERT_EQ(factory->clientContextConfig().has_value(),
            ssl_factory->clientContextConfig().has_value());
  std::vector<uint8_t> key;
  factory->hashKey(key, nullptr);
  EXPECT_EQ(0, key.size());
}

} // namespace StartTls
} // namespace TransportSockets
} // namespace Extensions
} // namespace Envoy
