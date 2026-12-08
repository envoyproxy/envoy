#include "source/common/buffer/buffer_impl.h"
#include "source/common/network/io_socket_error_impl.h"
#include "source/common/network/raw_buffer_socket.h"
#include "source/common/network/transport_socket_options_impl.h"

#include "test/mocks/network/io_handle.h"
#include "test/mocks/network/mocks.h"
#include "test/test_common/network_utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::ByMove;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace Network {

TEST(RawBufferSocketFactory, RawBufferSocketFactory) {
  UpstreamTransportSocketFactoryPtr factory = Envoy::Network::Test::createRawBufferSocketFactory();
  EXPECT_FALSE(factory->implementsSecureTransport());
  std::vector<uint8_t> keys;
  factory->hashKey(keys, nullptr);
  EXPECT_EQ(keys.size(), 0);
  auto options = std::make_shared<TransportSocketOptionsImpl>("server");
  factory->hashKey(keys, options);
  EXPECT_GT(keys.size(), 0);
}

// A read or a write on a socket that the kernel aborted fails with ECONNABORTED, which ends the
// connection as a reset like ECONNRESET, so a proxy resets the other leg too.
class RawBufferSocketAbortedTest : public testing::Test {
protected:
  RawBufferSocketAbortedTest() {
    ON_CALL(callbacks_, ioHandle()).WillByDefault(ReturnRef(io_handle_));
    socket_.setTransportSocketCallbacks(callbacks_);
  }

  static Api::IoCallUint64Result abortedResult() {
#ifdef WIN32
    return {0, IoSocketError::create(WSAECONNABORTED)};
#else
    return {0, IoSocketError::create(ECONNABORTED)};
#endif
  }

  testing::StrictMock<MockIoHandle> io_handle_;
  NiceMock<MockTransportSocketCallbacks> callbacks_;
  RawBufferSocket socket_;
};

TEST_F(RawBufferSocketAbortedTest, ReadReportsConnectionReset) {
  EXPECT_CALL(io_handle_, read(_, _)).WillOnce(Return(ByMove(abortedResult())));
  Buffer::OwnedImpl buffer;
  const IoResult result = socket_.doRead(buffer);
  EXPECT_EQ(PostIoAction::Close, result.action_);
  EXPECT_EQ(Api::IoError::IoErrorCode::ConnectionReset, result.err_code_);
}

TEST_F(RawBufferSocketAbortedTest, WriteReportsConnectionReset) {
  EXPECT_CALL(io_handle_, write(_)).WillOnce(Return(ByMove(abortedResult())));
  Buffer::OwnedImpl buffer("data");
  const IoResult result = socket_.doWrite(buffer, false);
  EXPECT_EQ(PostIoAction::Close, result.action_);
  EXPECT_EQ(Api::IoError::IoErrorCode::ConnectionReset, result.err_code_);
}

} // namespace Network
} // namespace Envoy
