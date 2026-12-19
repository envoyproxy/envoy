#include <memory>
#include <string>

#include "source/common/buffer/buffer_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/connection_impl.h"
#include "source/common/network/io_socket_handle_impl.h"
#include "source/common/network/listen_socket_impl.h"
#include "source/common/network/raw_buffer_socket.h"
#include "source/common/network/utility.h"
#include "source/extensions/io_socket/user_space/io_handle_impl.h"

#include "test/mocks/network/mocks.h"
#include "test/test_common/test_runtime.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::NiceMock;

namespace Envoy {
namespace Extensions {
namespace IoSocket {
namespace UserSpace {
namespace {

// This class verifies client connection can be established with user space socket.
class InternalClientConnectionImplTest : public testing::Test {
public:
  InternalClientConnectionImplTest()
      : api_(Api::createApiForTest()), dispatcher_(api_->allocateDispatcher("test_thread")) {}

  void SetUp() override {
    std::tie(io_handle_, io_handle_peer_) = IoHandleFactory::createIoHandlePair();
    local_addr_ = *io_handle_->localAddress();
    remote_addr_ = *io_handle_->peerAddress();
  }
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  std::unique_ptr<IoHandleImpl> io_handle_;
  std::unique_ptr<IoHandleImpl> io_handle_peer_;
  Network::MockConnectionCallbacks connection_callbacks;
  std::unique_ptr<Network::ClientConnectionImpl> client_;
  Network::Address::InstanceConstSharedPtr local_addr_;
  Network::Address::InstanceConstSharedPtr remote_addr_;
};

TEST_F(InternalClientConnectionImplTest, Basic) {
  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->connect();
  client_->noDelay(true);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  client_->close(Network::ConnectionCloseType::NoFlush);
}

TEST_F(InternalClientConnectionImplTest, ConnectCallbacksAreInvoked) {
  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);
  EXPECT_CALL(connection_callbacks, onEvent(_))
      .WillOnce([&](Network::ConnectionEvent event) -> void {
        EXPECT_EQ(event, Network::ConnectionEvent::Connected);
        dispatcher_->exit();
      });
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));

  client_->close(Network::ConnectionCloseType::NoFlush);
}

TEST_F(InternalClientConnectionImplTest, ConnectFailed) {
  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  io_handle_peer_->close();
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose));
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  client_->close(Network::ConnectionCloseType::NoFlush);
}

class InternalFlushWriteConnectionImplTest : public InternalClientConnectionImplTest,
                                             public testing::WithParamInterface<bool> {
public:
  void TearDown() override {
    if (client_ && client_->state() != Network::Connection::State::Closed) {
      client_->removeConnectionCallbacks(connection_callbacks);
      client_->close(Network::ConnectionCloseType::NoFlush);
    }
  }
};

TEST_P(InternalFlushWriteConnectionImplTest, FlushWriteCompletesWhenBlockedPeerCloses) {
  // The write wakeup must work with and without read-side reset emulation.
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues({{"envoy.reloadable_features.enable_send_rst_on_user_space_socket",
                               GetParam() ? "true" : "false"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->enableHalfClose(true);
  client_->addConnectionCallbacks(connection_callbacks);
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected));
  client_->connect();
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  // Fill the peer directly, then queue a separate write in ConnectionImpl. This avoids relying
  // on OS buffering or on the number of event-loop iterations needed to produce backpressure.
  io_handle_peer_->setWatermarks(128);
  Buffer::OwnedImpl initial_data(std::string(256, 'a'));
  ASSERT_TRUE(client_->ioHandle().write(initial_data).ok());
  ASSERT_FALSE(io_handle_peer_->canReceiveData());

  auto pending_write_drained = std::make_shared<bool>(false);
  Buffer::OwnedImpl pending_data("pending response");
  pending_data.addDrainTracker([pending_write_drained]() { *pending_write_drained = true; });
  client_->write(pending_data, false);
  client_->close(Network::ConnectionCloseType::FlushWrite);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  ASSERT_EQ(Network::Connection::State::Closing, client_->state());
  EXPECT_FALSE(*pending_write_drained);

  // Half-close makes CloseAfterFlush listen only for Write. Closing the peer must wake that
  // blocked write even though its EOF/reset notification cannot deliver a Read event here.
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose));
  ASSERT_TRUE(io_handle_peer_->close().ok());
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(Network::Connection::State::Closed, client_->state());
  EXPECT_TRUE(*pending_write_drained);
  EXPECT_EQ(GetParam() ? StreamInfo::DetectedCloseType::RemoteReset
                       : StreamInfo::DetectedCloseType::Normal,
            client_->detectedCloseType());
}

INSTANTIATE_TEST_SUITE_P(ResetEmulation, InternalFlushWriteConnectionImplTest, testing::Bool());

TEST_F(InternalClientConnectionImplTest, AbortResetEmitsConnectionResetToPeerGuardEnabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  client_->close(Network::ConnectionCloseType::AbortReset);

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_peer_->read(read_buf, 1024);
  EXPECT_FALSE(read_res.ok());
  ASSERT_NE(nullptr, read_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, read_res.err_->getErrorCode());
}

TEST_F(InternalClientConnectionImplTest, AbortResetEmitsEofToPeerGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "false"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  client_->close(Network::ConnectionCloseType::AbortReset);

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_peer_->read(read_buf, 1024);
  EXPECT_TRUE(read_res.ok());
  EXPECT_EQ(0, read_res.return_value_);
  EXPECT_EQ(nullptr, read_res.err_);
}

class InternalAbortResetConnectionImplTest : public InternalClientConnectionImplTest,
                                             public testing::WithParamInterface<bool> {
public:
  void TearDown() override {
    if (client_ && client_->state() != Network::Connection::State::Closed) {
      client_->removeConnectionCallbacks(connection_callbacks);
      client_->close(Network::ConnectionCloseType::NoFlush);
    }
  }
};

TEST_P(InternalAbortResetConnectionImplTest, AbortResetDeliversPendingDataBeforeRemoteReset) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->enableHalfClose(GetParam());
  auto read_filter = std::make_shared<NiceMock<Network::MockReadFilter>>();
  client_->addReadFilter(read_filter);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  const std::string early_response =
      "HTTP/1.1 413 Payload Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  Buffer::OwnedImpl buf_to_write(early_response);
  ASSERT_TRUE(io_handle_peer_->write(buf_to_write).ok());
  io_handle_peer_->setAbortiveClose();
  io_handle_peer_->close();

  std::string received;
  {
    testing::InSequence s;
    EXPECT_CALL(*read_filter, onData(_, false))
        .WillOnce([&](Buffer::Instance& data, bool) -> Network::FilterStatus {
          received.append(data.toString());
          data.drain(data.length());
          return Network::FilterStatus::Continue;
        });
    EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
        .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  }
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(early_response, received);
  EXPECT_EQ(StreamInfo::DetectedCloseType::RemoteReset, client_->detectedCloseType());
}

TEST_P(InternalAbortResetConnectionImplTest,
       AbortResetDeliversMultiChunkPendingDataBeforeRemoteReset) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"}});

  constexpr uint32_t buffer_limit = 64 * 1024;
  constexpr size_t payload_size = 2 * buffer_limit;
  std::string payload(payload_size, '\0');
  for (size_t i = 0; i < payload_size; ++i) {
    payload[i] = static_cast<char>('a' + (i % 26));
  }

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->enableHalfClose(GetParam());
  // Bound the read buffer to half the payload so reading spans multiple dispatcher iterations,
  // including yielding once the receive buffer hits 0 bytes right before observing ECONNRESET.
  client_->setBufferLimits(buffer_limit);
  auto read_filter = std::make_shared<NiceMock<Network::MockReadFilter>>();
  client_->addReadFilter(read_filter);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  Buffer::OwnedImpl buf_to_write(payload);
  while (buf_to_write.length() > 0) {
    auto write_res = io_handle_peer_->write(buf_to_write);
    ASSERT_TRUE(write_res.ok());
    ASSERT_GT(write_res.return_value_, 0);
  }
  io_handle_peer_->setAbortiveClose();
  io_handle_peer_->close();

  std::string received;
  received.reserve(payload_size);
  {
    testing::InSequence s;
    EXPECT_CALL(*read_filter, onData(_, false))
        .Times(testing::AtLeast(2))
        .WillRepeatedly([&](Buffer::Instance& data, bool) -> Network::FilterStatus {
          received.append(data.toString());
          data.drain(data.length());
          return Network::FilterStatus::Continue;
        });
    EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
        .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  }
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(payload, received);
  EXPECT_EQ(StreamInfo::DetectedCloseType::RemoteReset, client_->detectedCloseType());
}

TEST_P(InternalAbortResetConnectionImplTest, AbortResetDropsPendingDataWhenDrainGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"},
       {"envoy.reloadable_features.user_space_socket_read_pending_data_before_rst", "false"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->enableHalfClose(GetParam());
  auto read_filter = std::make_shared<NiceMock<Network::MockReadFilter>>();
  client_->addReadFilter(read_filter);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  const std::string early_response =
      "HTTP/1.1 413 Payload Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  Buffer::OwnedImpl buf_to_write(early_response);
  ASSERT_TRUE(io_handle_peer_->write(buf_to_write).ok());
  io_handle_peer_->setAbortiveClose();
  io_handle_peer_->close();

  EXPECT_CALL(*read_filter, onData(_, _)).Times(0);
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(StreamInfo::DetectedCloseType::RemoteReset, client_->detectedCloseType());
}

INSTANTIATE_TEST_SUITE_P(HalfClose, InternalAbortResetConnectionImplTest, testing::Bool());

// With half-close enabled and the feature on, a peer full close delivers all pending data with
// end_stream=true first and then fires a normal RemoteClose. Without end_stream=true, consumers
// like Http::Tcp::TcpUpstream reset the stream with INTERNAL_ERROR; without RemoteClose,
// half-close peers over internal_listener leak until idle timeout.
TEST_F(InternalClientConnectionImplTest, HalfCloseEnabledPeerFullClosePropagatesRemoteClose) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->enableHalfClose(true);
  auto read_filter = std::make_shared<NiceMock<Network::MockReadFilter>>();
  client_->addReadFilter(read_filter);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  Buffer::OwnedImpl payload("hello");
  ASSERT_TRUE(io_handle_peer_->write(payload).ok());
  io_handle_peer_->close();

  testing::InSequence s;
  EXPECT_CALL(*read_filter, onData(testing::_, true))
      .WillOnce([](Buffer::Instance& data, bool) -> Network::FilterStatus {
        EXPECT_EQ("hello", data.toString());
        data.drain(data.length());
        return Network::FilterStatus::StopIteration;
      });
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(StreamInfo::DetectedCloseType::Normal, client_->detectedCloseType());
}

// Two-turn schedule: peer writes data + shutdown(WR) on turn 1 (delivering end_stream=true while
// keeping the connection open), then calls close() on turn 2. Even if a filter leaves data in
// read_buffer_, turn 2 must not duplicate end_stream or hit ASSERT(read_buffer_size == 0), and
// must close cleanly as DetectedCloseType::Normal.
TEST_F(InternalClientConnectionImplTest,
       HalfCloseEnabledPeerFullCloseAfterEofReadEmitsCleanRemoteClose) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->enableHalfClose(true);
  auto read_filter = std::make_shared<NiceMock<Network::MockReadFilter>>();
  client_->addReadFilter(read_filter);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  Buffer::OwnedImpl payload("hello");
  ASSERT_TRUE(io_handle_peer_->write(payload).ok());
  io_handle_peer_->shutdown(ENVOY_SHUT_WR);
  EXPECT_CALL(*read_filter, onData(testing::_, true))
      .WillOnce([](Buffer::Instance& data, bool) -> Network::FilterStatus {
        EXPECT_EQ("hello", data.toString());
        return Network::FilterStatus::StopIteration;
      });
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose)).Times(0);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_CALL(*read_filter, onData(testing::_, testing::_)).Times(0);
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  io_handle_peer_->close();
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(StreamInfo::DetectedCloseType::Normal, client_->detectedCloseType());
}

// Backpressure preservation: if reading is disabled when the peer writes data and calls close(),
// Closed event observation must not destroy unread data; resuming reads must deliver payload with
// end_stream=true first, followed by a normal RemoteClose.
TEST_F(InternalClientConnectionImplTest,
       HalfCloseEnabledReadDisabledPeerFullCloseDeliversDataOnResume) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->enableHalfClose(true);
  auto read_filter = std::make_shared<NiceMock<Network::MockReadFilter>>();
  client_->addReadFilter(read_filter);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  client_->readDisable(true);
  Buffer::OwnedImpl payload("hello");
  ASSERT_TRUE(io_handle_peer_->write(payload).ok());
  io_handle_peer_->close();

  // Because enable_half_close_ is true, Closed events while read-disabled must not bypass queued
  // unread bytes and drop the payload.
  EXPECT_CALL(*read_filter, onData(testing::_, testing::_)).Times(0);
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose)).Times(0);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  testing::InSequence s;
  EXPECT_CALL(*read_filter, onData(testing::_, true))
      .WillOnce([](Buffer::Instance& data, bool) -> Network::FilterStatus {
        EXPECT_EQ("hello", data.toString());
        data.drain(data.length());
        return Network::FilterStatus::StopIteration;
      });
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  client_->readDisable(false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(StreamInfo::DetectedCloseType::Normal, client_->detectedCloseType());
}

// Feature off: legacy half-close behavior preserved. No RemoteClose on peer full close.
// Guards that the runtime flag actually gates the new behavior.
TEST_F(InternalClientConnectionImplTest, HalfCloseEnabledPeerFullCloseLegacyBehavior) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "false"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->enableHalfClose(true);
  auto read_filter = std::make_shared<NiceMock<Network::MockReadFilter>>();
  client_->addReadFilter(read_filter);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // With the feature off, the peer full close reads as a half-close: no RemoteClose.
  io_handle_peer_->close();
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose)).Times(0);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  client_->close(Network::ConnectionCloseType::NoFlush);
}

// Feature on, peer shutdown(WR) only: still observed as half-close, NOT RemoteClose.
// Guards against regression on legitimate half-close patterns through internal_listener.
TEST_F(InternalClientConnectionImplTest, HalfCloseEnabledPeerShutdownWritePreservesHalfClose) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->enableHalfClose(true);
  auto read_filter = std::make_shared<NiceMock<Network::MockReadFilter>>();
  client_->addReadFilter(read_filter);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Peer half-closes (shutdown(WR)) instead of fully closing. RemoteClose must not fire.
  io_handle_peer_->shutdown(ENVOY_SHUT_WR);
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose)).Times(0);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  client_->close(Network::ConnectionCloseType::NoFlush);
}

// Feature on: shutdown(WR) (write with end_stream=true), followed by peer calling close(). The
// peer's close completes a graceful four-way shutdown (bothSidesHalfClosed()). The connection
// terminates with RemoteClose and DetectedCloseType::Normal.
TEST_F(InternalClientConnectionImplTest,
       HalfCloseEnabledShutdownWriteThenPeerCloseEmitsCleanRemoteClose) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->enableHalfClose(true);
  auto read_filter = std::make_shared<NiceMock<Network::MockReadFilter>>();
  client_->addReadFilter(read_filter);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Client half-closes its write side.
  Buffer::OwnedImpl empty_buf;
  client_->write(empty_buf, /*end_stream=*/true);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_TRUE(io_handle_peer_->hasReceivedEof());

  // Peer then fully closes. Because client already sent EOF, this completes the graceful
  // four-way shutdown. The connection must fire RemoteClose with DetectedCloseType::Normal.
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  io_handle_peer_->close();
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(StreamInfo::DetectedCloseType::Normal, client_->detectedCloseType());
}

TEST_F(InternalClientConnectionImplTest, PeerCloseWithUnreadDataEmitsRemoteResetGuardEnabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "true"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  Buffer::OwnedImpl payload("hello");
  client_->write(payload, /*end_stream=*/false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  ASSERT_EQ(5, io_handle_peer_->getReceiveBuffer()->length());

  // Peer closes without reading the buffered data, which must propagate an RST to the client.
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  io_handle_peer_->close();
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(StreamInfo::DetectedCloseType::RemoteReset, client_->detectedCloseType());
}

TEST_F(InternalClientConnectionImplTest, PeerCloseWithUnreadDataEmitsNormalCloseGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"},
       {"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "false"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  Buffer::OwnedImpl payload("hello");
  client_->write(payload, /*end_stream=*/false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  ASSERT_EQ(5, io_handle_peer_->getReceiveBuffer()->length());

  // With the runtime guard disabled, peer close with unread data emits a normal EOF close.
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  io_handle_peer_->close();
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(StreamInfo::DetectedCloseType::Normal, client_->detectedCloseType());
}

TEST_F(InternalClientConnectionImplTest, HalfCloseEnabledPeerCloseWithUnreadDataEmitsRemoteReset) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "true"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->enableHalfClose(true);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  Buffer::OwnedImpl payload("hello");
  client_->write(payload, /*end_stream=*/false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  ASSERT_EQ(5, io_handle_peer_->getReceiveBuffer()->length());

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  io_handle_peer_->close();
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(StreamInfo::DetectedCloseType::RemoteReset, client_->detectedCloseType());
}

TEST_F(InternalClientConnectionImplTest,
       ClientCloseWithUnreadDataEmitsConnectionResetToPeerGuardEnabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "true"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Disable reads so data written by the peer stays unread in the client's receive buffer.
  client_->readDisable(true);
  Buffer::OwnedImpl payload("hello");
  ASSERT_TRUE(io_handle_peer_->write(payload).ok());
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::LocalClose));
  client_->close(Network::ConnectionCloseType::NoFlush);

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_peer_->read(read_buf, 1024);
  EXPECT_FALSE(read_res.ok());
  ASSERT_NE(nullptr, read_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, read_res.err_->getErrorCode());
}

TEST_F(InternalClientConnectionImplTest,
       PeerCloseWithUnreadDataDeliversBufferedResponseBeforeRemoteReset) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "true"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  auto read_filter = std::make_shared<NiceMock<Network::MockReadFilter>>();
  client_->addReadFilter(read_filter);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Client writes unread request data; peer writes an early response and closes without reading.
  Buffer::OwnedImpl req("unread request body");
  client_->write(req, /*end_stream=*/false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  ASSERT_EQ(19, io_handle_peer_->getReceiveBuffer()->length());

  const std::string early_response =
      "HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  Buffer::OwnedImpl resp(early_response);
  ASSERT_TRUE(io_handle_peer_->write(resp).ok());
  io_handle_peer_->close();

  std::string received;
  {
    testing::InSequence s;
    EXPECT_CALL(*read_filter, onData(_, false))
        .WillOnce([&](Buffer::Instance& data, bool) -> Network::FilterStatus {
          received.append(data.toString());
          data.drain(data.length());
          return Network::FilterStatus::Continue;
        });
    EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
        .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  }
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(early_response, received);
  EXPECT_EQ(StreamInfo::DetectedCloseType::RemoteReset, client_->detectedCloseType());
}

TEST_F(InternalClientConnectionImplTest,
       PeerCloseWithUnreadDataWhileWriteBackpressuredEmitsRemoteReset) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "true"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Fill the peer's receive buffer past its high watermark so a subsequent write stays queued in
  // client_'s write_buffer_ when the peer closes.
  io_handle_peer_->setWatermarks(128);
  Buffer::OwnedImpl initial_data(std::string(256, 'a'));
  client_->write(initial_data, /*end_stream=*/false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  ASSERT_FALSE(io_handle_peer_->canReceiveData());

  Buffer::OwnedImpl queued_data("more");
  client_->write(queued_data, /*end_stream=*/false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  ASSERT_EQ(Network::Connection::State::Open, client_->state());

  // ConnectionImpl::onFileEvent runs onWriteReady() before onReadReady(); write() must return
  // ECONNRESET so a write-blocked client still observes RemoteReset.
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  io_handle_peer_->close();
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(StreamInfo::DetectedCloseType::RemoteReset, client_->detectedCloseType());
}

TEST_F(InternalClientConnectionImplTest,
       PeerCloseWithUnreadDataAfterShutdownWriteWhileBackpressuredEmitsNormalClose) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"},
       {"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "true"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->enableHalfClose(true);
  auto read_filter = std::make_shared<NiceMock<Network::MockReadFilter>>();
  client_->addReadFilter(read_filter);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Peer half-closes its write side (moving client_ into CLOSE_WAIT).
  EXPECT_CALL(*read_filter, onData(_, true))
      .WillOnce([](Buffer::Instance&, bool) -> Network::FilterStatus {
        return Network::FilterStatus::Continue;
      });
  EXPECT_EQ(0, io_handle_peer_->shutdown(ENVOY_SHUT_WR).return_value_);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  // Client fills peer's receive buffer and queues more data in write_buffer_.
  io_handle_peer_->setWatermarks(128);
  Buffer::OwnedImpl initial_data(std::string(256, 'a'));
  client_->write(initial_data, /*end_stream=*/false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  ASSERT_FALSE(io_handle_peer_->canReceiveData());

  Buffer::OwnedImpl queued_data("more");
  client_->write(queued_data, /*end_stream=*/false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  // Peer closes with unread data after shutdown(WR): in CLOSE_WAIT, write() returns EPIPE and
  // read() returns EOF, so client_ closes cleanly as DetectedCloseType::Normal.
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  io_handle_peer_->close();
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(StreamInfo::DetectedCloseType::Normal, client_->detectedCloseType());
}

TEST_F(InternalClientConnectionImplTest,
       PeerCloseWithUnreadDataEmitsNormalWhenSendRstGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "false"},
       {"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "true"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  Buffer::OwnedImpl payload("hello");
  client_->write(payload, /*end_stream=*/false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  ASSERT_EQ(5, io_handle_peer_->getReceiveBuffer()->length());

  // With enable_send_rst_on_user_space_socket disabled, unread-data close stays Normal even when
  // user_space_socket_rst_on_unread_data is enabled.
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  io_handle_peer_->close();
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(StreamInfo::DetectedCloseType::Normal, client_->detectedCloseType());
}

TEST_F(InternalClientConnectionImplTest, AbortResetWhileBackpressuredEmitsNormalGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"},
       {"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "false"}});

  client_ = std::make_unique<Network::ClientConnectionImpl>(
      *dispatcher_,
      std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle_), local_addr_,
                                                      remote_addr_),
      nullptr, std::make_unique<Network::RawBufferSocket>(), nullptr, nullptr);
  client_->addConnectionCallbacks(connection_callbacks);
  client_->connect();
  client_->noDelay(true);

  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::Connected))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Fill the peer's receive buffer so a subsequent write stays queued in write_buffer_.
  io_handle_peer_->setWatermarks(128);
  Buffer::OwnedImpl initial_data(std::string(256, 'a'));
  client_->write(initial_data, /*end_stream=*/false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  ASSERT_FALSE(io_handle_peer_->canReceiveData());

  Buffer::OwnedImpl queued_data("more");
  client_->write(queued_data, /*end_stream=*/false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  ASSERT_EQ(Network::Connection::State::Open, client_->state());

  // With user_space_socket_rst_on_unread_data disabled, write() keeps returning InvalidArgument
  // on an explicit AbortReset so a write-blocked client retains the prior Normal close type.
  EXPECT_CALL(connection_callbacks, onEvent(Network::ConnectionEvent::RemoteClose))
      .WillOnce([&](Network::ConnectionEvent) -> void { dispatcher_->exit(); });
  io_handle_peer_->setAbortiveClose();
  io_handle_peer_->close();
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(StreamInfo::DetectedCloseType::Normal, client_->detectedCloseType());
}
} // namespace
} // namespace UserSpace
} // namespace IoSocket
} // namespace Extensions
} // namespace Envoy
