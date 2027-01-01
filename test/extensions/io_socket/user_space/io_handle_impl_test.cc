#include "envoy/buffer/buffer.h"
#include "envoy/event/file_event.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/stream_info/filter_state_impl.h"
#include "source/extensions/io_socket/user_space/io_handle_impl.h"

#include "test/mocks/event/mocks.h"
#include "test/test_common/logging.h"
#include "test/test_common/struct_matchers.h"
#include "test/test_common/test_runtime.h"

#include "absl/container/fixed_array.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::Contains;
using testing::NiceMock;
using testing::Pair;

namespace Envoy {
namespace Extensions {
namespace IoSocket {
namespace UserSpace {
namespace {

constexpr int CONNECTED = 0;

MATCHER(IsInvalidAddress, "") {
  return arg.err_->getErrorCode() == Api::IoError::IoErrorCode::NoSupport;
}

MATCHER(IsNotSupportedResult, "") { return arg.errno_ == SOCKET_ERROR_NOT_SUP; }

ABSL_MUST_USE_RESULT std::pair<Buffer::Slice, Buffer::RawSlice> allocateOneSlice(uint64_t size) {
  Buffer::Slice mutable_slice(size, nullptr);
  auto slice = mutable_slice.reserve(size);
  EXPECT_NE(nullptr, slice.mem_);
  EXPECT_EQ(size, slice.len_);
  return {std::move(mutable_slice), slice};
}

class MockFileEventCallback {
public:
  MOCK_METHOD(void, called, (uint32_t arg));
};

class IoHandleImplTest : public testing::Test {
public:
  IoHandleImplTest() : buf_(1024) {
    std::tie(io_handle_, io_handle_peer_) = IoHandleFactory::createIoHandlePair();
  }

  NiceMock<Event::MockDispatcher> dispatcher_;
  MockFileEventCallback cb_;
  std::unique_ptr<IoHandleImpl> io_handle_;
  std::unique_ptr<IoHandleImpl> io_handle_peer_;
  absl::FixedArray<char> buf_;
};

TEST_F(IoHandleImplTest, InterfaceName) { ASSERT_FALSE(io_handle_->interfaceName().has_value()); }

// Test recv side effects.
TEST_F(IoHandleImplTest, BasicRecv) {
  Buffer::OwnedImpl buf_to_write("0123456789");
  io_handle_peer_->write(buf_to_write);
  {
    auto result = io_handle_->recv(buf_.data(), buf_.size(), 0);
    ASSERT_EQ(10, result.return_value_);
    ASSERT_EQ("0123456789", absl::string_view(buf_.data(), result.return_value_));
  }
  {
    auto result = io_handle_->recv(buf_.data(), buf_.size(), 0);
    // `EAGAIN`.
    EXPECT_FALSE(result.ok());
    EXPECT_EQ(Api::IoError::IoErrorCode::Again, result.err_->getErrorCode());
  }
  {
    io_handle_->setEof();
    auto result = io_handle_->recv(buf_.data(), buf_.size(), 0);
    EXPECT_TRUE(result.ok());
  }
}

// Test recv side effects.
TEST_F(IoHandleImplTest, RecvPeek) {
  Buffer::OwnedImpl buf_to_write("0123456789");
  io_handle_peer_->write(buf_to_write);
  {
    ::memset(buf_.data(), 1, buf_.size());
    auto result = io_handle_->recv(buf_.data(), 5, MSG_PEEK);
    ASSERT_EQ(5, result.return_value_);
    ASSERT_EQ("01234", absl::string_view(buf_.data(), result.return_value_));
    // The data beyond the boundary is untouched.
    ASSERT_EQ(std::string(buf_.size() - 5, 1), absl::string_view(buf_.data() + 5, buf_.size() - 5));
  }
  {
    auto result = io_handle_->recv(buf_.data(), buf_.size(), MSG_PEEK);
    ASSERT_EQ(10, result.return_value_);
    ASSERT_EQ("0123456789", absl::string_view(buf_.data(), result.return_value_));
  }
  {
    // Drain the pending buffer.
    auto recv_result = io_handle_->recv(buf_.data(), buf_.size(), 0);
    EXPECT_TRUE(recv_result.ok());
    EXPECT_EQ(10, recv_result.return_value_);
    ASSERT_EQ("0123456789", absl::string_view(buf_.data(), recv_result.return_value_));
    auto peek_result = io_handle_->recv(buf_.data(), buf_.size(), 0);
    // `EAGAIN`.
    EXPECT_FALSE(peek_result.ok());
    EXPECT_EQ(Api::IoError::IoErrorCode::Again, peek_result.err_->getErrorCode());
  }
  {
    // Peek upon shutdown.
    io_handle_->setEof();
    auto result = io_handle_->recv(buf_.data(), buf_.size(), MSG_PEEK);
    EXPECT_EQ(0, result.return_value_);
    ASSERT(result.ok());
  }
}

TEST_F(IoHandleImplTest, RecvPeekWhenPendingDataButShutdown) {
  Buffer::OwnedImpl buf_to_write("0123456789");
  io_handle_peer_->write(buf_to_write);
  auto result = io_handle_->recv(buf_.data(), buf_.size(), MSG_PEEK);
  ASSERT_EQ(10, result.return_value_);
  ASSERT_EQ("0123456789", absl::string_view(buf_.data(), result.return_value_));
}

TEST_F(IoHandleImplTest, MultipleRecvDrain) {
  Buffer::OwnedImpl buf_to_write("abcd");
  io_handle_peer_->write(buf_to_write);
  {
    auto result = io_handle_->recv(buf_.data(), 1, 0);
    EXPECT_TRUE(result.ok());
    EXPECT_EQ(1, result.return_value_);
    EXPECT_EQ("a", absl::string_view(buf_.data(), 1));
  }
  {
    auto result = io_handle_->recv(buf_.data(), buf_.size(), 0);
    EXPECT_TRUE(result.ok());
    EXPECT_EQ(3, result.return_value_);

    EXPECT_EQ("bcd", absl::string_view(buf_.data(), 3));
    EXPECT_EQ(0, io_handle_->getReceiveBuffer()->length());
  }
}

// Test read side effects.
TEST_F(IoHandleImplTest, ReadEmpty) {
  Buffer::OwnedImpl buf;
  auto result = io_handle_->read(buf, 10);
  EXPECT_FALSE(result.ok());
  EXPECT_EQ(Api::IoError::IoErrorCode::Again, result.err_->getErrorCode());
  io_handle_->setEof();
  result = io_handle_->read(buf, 10);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(0, result.return_value_);
}

// Read allows max_length value 0 and returns no error.
TEST_F(IoHandleImplTest, ReadWhileProvidingNoCapacity) {
  Buffer::OwnedImpl buf;
  std::optional<uint64_t> max_length_opt{0};
  auto result = io_handle_->read(buf, max_length_opt);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(0, result.return_value_);
}

// Test read side effects.
TEST_F(IoHandleImplTest, ReadContent) {
  Buffer::OwnedImpl buf_to_write("abcdefg");
  io_handle_peer_->write(buf_to_write);

  Buffer::OwnedImpl buf;
  auto result = io_handle_->read(buf, 3);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(3, result.return_value_);
  ASSERT_EQ(3, buf.length());
  ASSERT_EQ(4, io_handle_->getReceiveBuffer()->length());
  result = io_handle_->read(buf, 10);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(4, result.return_value_);
  ASSERT_EQ(7, buf.length());
  ASSERT_EQ(0, io_handle_->getReceiveBuffer()->length());
}

TEST_F(IoHandleImplTest, WriteClearsDrainTrackers) {
  Buffer::OwnedImpl buf_to_write("abcdefg");
  {
    bool called = false;
    // This drain tracker should be called as soon as the write happens; not on read.
    buf_to_write.addDrainTracker([&called]() { called = true; });
    io_handle_peer_->write(buf_to_write);
    EXPECT_TRUE(called);
  }
  // Now the drain tracker refers to a stack variable that no longer exists. If the drain tracker
  // is called subsequently, this will fail in ASan.
  Buffer::OwnedImpl buf;
  auto result = io_handle_->read(buf, 10);
  ASSERT_TRUE(result.ok());
  ASSERT_EQ(7, result.return_value_);
}

// Test read throttling on watermark buffer.
TEST_F(IoHandleImplTest, ReadThrottling) {
  {
    // Prepare data to read.
    Buffer::OwnedImpl buf_to_write(std::string(13 * FRAGMENT_SIZE, 'a'));
    while (buf_to_write.length() > 0) {
      io_handle_peer_->write(buf_to_write);
    }
  }
  Buffer::OwnedImpl unlimited_buf;
  {
    // Read at most 8 * FRAGMENT_SIZE to unlimited buffer.
    auto result0 = io_handle_->read(unlimited_buf, std::nullopt);
    EXPECT_TRUE(result0.ok());
    EXPECT_EQ(result0.return_value_, 8 * FRAGMENT_SIZE);
    EXPECT_EQ(unlimited_buf.length(), 8 * FRAGMENT_SIZE);
    EXPECT_EQ(unlimited_buf.toString(), std::string(8 * FRAGMENT_SIZE, 'a'));
  }

  Buffer::WatermarkBuffer buf([]() {}, []() {}, []() {});
  buf.setWatermarks(FRAGMENT_SIZE + 1);
  {
    // Verify that read() populates the buf to high watermark.
    auto result = io_handle_->read(buf, 8 * FRAGMENT_SIZE + 1);
    EXPECT_TRUE(result.ok());
    EXPECT_EQ(result.return_value_, FRAGMENT_SIZE + 1);
    EXPECT_EQ(buf.length(), FRAGMENT_SIZE + 1);
    EXPECT_FALSE(buf.highWatermarkTriggered());
    EXPECT_EQ(buf.toString(), std::string(FRAGMENT_SIZE + 1, 'a'));
  }

  {
    // Verify that read returns FRAGMENT_SIZE if the buf is over high watermark.
    auto result1 = io_handle_->read(buf, 8 * FRAGMENT_SIZE + 1);
    EXPECT_TRUE(result1.ok());
    EXPECT_EQ(result1.return_value_, FRAGMENT_SIZE);
    EXPECT_EQ(buf.length(), 2 * FRAGMENT_SIZE + 1);
    EXPECT_TRUE(buf.highWatermarkTriggered());
    EXPECT_EQ(buf.toString(), std::string(2 * FRAGMENT_SIZE + 1, 'a'));
  }
  {
    // Verify that read() returns FRAGMENT_SIZE bytes if the prepared buf is 1 byte away from high
    // watermark. The buf highWatermarkTriggered is true before the read.
    buf.drain(FRAGMENT_SIZE + 1);
    EXPECT_EQ(buf.length(), buf.highWatermark() - 1);
    EXPECT_TRUE(buf.highWatermarkTriggered());
    auto result2 = io_handle_->read(buf, 8 * FRAGMENT_SIZE + 1);
    EXPECT_TRUE(result2.ok());
    EXPECT_EQ(result2.return_value_, FRAGMENT_SIZE);
    EXPECT_TRUE(buf.highWatermarkTriggered());
    EXPECT_EQ(buf.toString(), std::string(buf.highWatermark() - 1 + FRAGMENT_SIZE, 'a'));
  }
  {
    // Verify that read() returns FRAGMENT_SIZE bytes if the prepared buf is 1 byte away from high
    // watermark. The buf highWatermarkTriggered is false before the read.
    buf.drain(buf.length());
    buf.add(std::string(buf.highWatermark() - 1, 'a'));
    EXPECT_EQ(buf.length(), buf.highWatermark() - 1);
    // Buffer is populated from below low watermark to high watermark - 1, so the high watermark is
    // not triggered yet.
    EXPECT_FALSE(buf.highWatermarkTriggered());
    auto result3 = io_handle_->read(buf, 8 * FRAGMENT_SIZE + 1);
    EXPECT_TRUE(result3.ok());
    EXPECT_EQ(result3.return_value_, FRAGMENT_SIZE);
    EXPECT_TRUE(buf.highWatermarkTriggered());
    EXPECT_EQ(buf.toString(), std::string(buf.highWatermark() - 1 + FRAGMENT_SIZE, 'a'));
  }
}

// Test readv behavior.
TEST_F(IoHandleImplTest, BasicReadv) {
  Buffer::OwnedImpl buf_to_write("abc");
  io_handle_peer_->write(buf_to_write);

  Buffer::OwnedImpl buf;
  auto reservation = buf.reserveSingleSlice(1024);
  auto slice = reservation.slice();
  auto result = io_handle_->readv(1024, &slice, 1);

  EXPECT_TRUE(result.ok());
  EXPECT_EQ(3, result.return_value_);

  result = io_handle_->readv(1024, &slice, 1);

  EXPECT_FALSE(result.ok());
  EXPECT_EQ(Api::IoError::IoErrorCode::Again, result.err_->getErrorCode());

  io_handle_->setEof();
  result = io_handle_->readv(1024, &slice, 1);
  // EOF
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(0, result.return_value_);
}

// Test readv on slices.
TEST_F(IoHandleImplTest, ReadvMultiSlices) {
  Buffer::OwnedImpl buf_to_write(std::string(1024, 'a'));
  io_handle_peer_->write(buf_to_write);

  char full_frag[1024];
  Buffer::RawSlice slices[2] = {{full_frag, 512}, {full_frag + 512, 512}};

  auto result = io_handle_->readv(1024, slices, 2);

  EXPECT_EQ(absl::string_view(full_frag, 1024), std::string(1024, 'a'));
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(1024, result.return_value_);
}

TEST_F(IoHandleImplTest, FlowControl) {
  io_handle_->setWatermarks(128);
  EXPECT_FALSE(io_handle_->isReadable());
  EXPECT_TRUE(io_handle_->canReceiveData());

  // Populate the data for io_handle_.
  Buffer::OwnedImpl buffer(std::string(256, 'a'));
  io_handle_peer_->write(buffer);

  EXPECT_TRUE(io_handle_->isReadable());
  EXPECT_FALSE(io_handle_->canReceiveData());

  bool writable_flipped = false;
  // During the repeated recv, the writable flag must switch to true.
  auto& internal_buffer = *io_handle_->getReceiveBuffer();
  while (internal_buffer.length() > 0) {
    SCOPED_TRACE(internal_buffer.length());
    ENVOY_LOG_MISC(debug, "internal buffer length = {}", internal_buffer.length());
    EXPECT_TRUE(io_handle_->isReadable());
    bool writable = io_handle_->canReceiveData();
    ENVOY_LOG_MISC(debug, "internal buffer length = {}, writable = {}", internal_buffer.length(),
                   writable);
    if (writable) {
      writable_flipped = true;
    } else {
      ASSERT_FALSE(writable_flipped);
    }
    auto result = io_handle_->recv(buf_.data(), 32, 0);
    EXPECT_TRUE(result.ok());
    EXPECT_EQ(32, result.return_value_);
  }
  ASSERT_EQ(0, internal_buffer.length());
  ASSERT_TRUE(writable_flipped);

  // Finally the buffer is empty.
  EXPECT_FALSE(io_handle_->isReadable());
  EXPECT_TRUE(io_handle_->canReceiveData());
}

// Consistent with other IoHandle: allow write empty data when handle is closed.
TEST_F(IoHandleImplTest, NoErrorWriteZeroDataToClosedIoHandle) {
  io_handle_->close();
  {
    Buffer::OwnedImpl buf;
    auto result = io_handle_->write(buf);
    ASSERT_EQ(0, result.return_value_);
    ASSERT(result.ok());
  }
  {
    Buffer::RawSlice slice{nullptr, 0};
    auto result = io_handle_->writev(&slice, 1);
    ASSERT_EQ(0, result.return_value_);
    ASSERT(result.ok());
  }
}

TEST_F(IoHandleImplTest, ErrorOnClosedIoHandle) {
  io_handle_->close();
  {
    auto [guard, slice] = allocateOneSlice(1024);
    auto result = io_handle_->recv(slice.mem_, slice.len_, 0);
    ASSERT(!result.ok());
    ASSERT_EQ(Api::IoError::IoErrorCode::BadFd, result.err_->getErrorCode());
  }
  {
    Buffer::OwnedImpl buf;
    auto result = io_handle_->read(buf, 10);
    ASSERT(!result.ok());
    ASSERT_EQ(Api::IoError::IoErrorCode::BadFd, result.err_->getErrorCode());
  }
  {
    auto [guard, slice] = allocateOneSlice(1024);
    auto result = io_handle_->readv(1024, &slice, 1);
    ASSERT(!result.ok());
    ASSERT_EQ(Api::IoError::IoErrorCode::BadFd, result.err_->getErrorCode());
  }
  {
    Buffer::OwnedImpl buf("0123456789");
    auto result = io_handle_->write(buf);
    ASSERT(!result.ok());
    ASSERT_EQ(Api::IoError::IoErrorCode::BadFd, result.err_->getErrorCode());
  }
  {
    Buffer::OwnedImpl buf("0123456789");
    auto slices = buf.getRawSlices();
    ASSERT(!slices.empty());
    auto result = io_handle_->writev(slices.data(), slices.size());
    ASSERT(!result.ok());
    ASSERT_EQ(Api::IoError::IoErrorCode::BadFd, result.err_->getErrorCode());
  }
}

TEST_F(IoHandleImplTest, RepeatedShutdownWR) {
  EXPECT_EQ(io_handle_peer_->shutdown(ENVOY_SHUT_WR).return_value_, 0);
  EXPECT_EQ(io_handle_peer_->shutdown(ENVOY_SHUT_WR).return_value_, 0);
}

TEST_F(IoHandleImplTest, ShutDownOptionsNotSupported) {
  ASSERT_DEBUG_DEATH(io_handle_peer_->shutdown(ENVOY_SHUT_RD), "");
  ASSERT_DEBUG_DEATH(io_handle_peer_->shutdown(ENVOY_SHUT_RDWR), "");
}

// This test is ensure the memory created by BufferFragment won't be released
// after the write.
TEST_F(IoHandleImplTest, WriteBufferFragement) {
  Buffer::OwnedImpl buf("a");
  bool released = false;
  auto buf_frag = Buffer::OwnedBufferFragmentImpl::create(
      std::string(255, 'b'), [&released](const Buffer::OwnedBufferFragmentImpl* fragment) {
        released = true;
        delete fragment;
      });
  buf.addBufferFragment(*buf_frag.release());

  auto result = io_handle_->write(buf);
  EXPECT_FALSE(released);
  EXPECT_EQ(0, buf.length());
  io_handle_peer_->read(buf, std::nullopt);
  buf.drain(buf.length());
  EXPECT_TRUE(released);
}

TEST_F(IoHandleImplTest, WriteByMove) {
  Buffer::OwnedImpl buf("0123456789");
  auto result = io_handle_peer_->write(buf);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(10, result.return_value_);
  EXPECT_EQ("0123456789", io_handle_->getReceiveBuffer()->toString());
  EXPECT_EQ(0, buf.length());
}

// Test write return error code. Ignoring the side effect of event scheduling.
TEST_F(IoHandleImplTest, WriteAgain) {
  // Populate write destination with massive data so as to not writable.
  io_handle_peer_->setWatermarks(128);
  Buffer::OwnedImpl pending_data(std::string(256, 'a'));
  io_handle_->write(pending_data);
  EXPECT_FALSE(io_handle_peer_->canReceiveData());

  Buffer::OwnedImpl buf("0123456789");
  auto result = io_handle_->write(buf);
  ASSERT_EQ(result.err_->getErrorCode(), Api::IoError::IoErrorCode::Again);
  EXPECT_EQ(10, buf.length());
}

TEST_F(IoHandleImplTest, PartialWrite) {
  const uint64_t INITIAL_SIZE = 4 * FRAGMENT_SIZE;
  io_handle_peer_->setWatermarks(FRAGMENT_SIZE + 1);

  Buffer::OwnedImpl pending_data(std::string(INITIAL_SIZE, 'a'));

  {
    // Write until high watermark. The write bytes reaches high watermark value but high watermark
    // is not triggered.
    auto result = io_handle_->write(pending_data);
    EXPECT_TRUE(result.ok());
    EXPECT_EQ(result.return_value_, FRAGMENT_SIZE + 1);
    EXPECT_EQ(pending_data.length(), INITIAL_SIZE - (FRAGMENT_SIZE + 1));
    EXPECT_TRUE(io_handle_peer_->canReceiveData());
    EXPECT_EQ(io_handle_peer_->getReceiveBuffer()->toString(), std::string(FRAGMENT_SIZE + 1, 'a'));
  }
  {
    // Write another fragment since when high watermark is reached.
    auto result1 = io_handle_->write(pending_data);
    EXPECT_TRUE(result1.ok());
    EXPECT_EQ(result1.return_value_, FRAGMENT_SIZE);
    EXPECT_EQ(pending_data.length(), INITIAL_SIZE - (FRAGMENT_SIZE + 1) - FRAGMENT_SIZE);
    EXPECT_FALSE(io_handle_peer_->canReceiveData());
    EXPECT_EQ(io_handle_peer_->getReceiveBuffer()->toString(),
              std::string(2 * FRAGMENT_SIZE + 1, 'a'));
  }
  {
    // Confirm that the further write return `EAGAIN`.
    auto result2 = io_handle_->write(pending_data);
    ASSERT_EQ(result2.err_->getErrorCode(), Api::IoError::IoErrorCode::Again);
    ASSERT_EQ(result2.return_value_, 0);
  }
  {
    // Make the peer writable again.
    Buffer::OwnedImpl black_hole_buffer;
    auto result_drain =
        io_handle_peer_->read(black_hole_buffer, FRAGMENT_SIZE + FRAGMENT_SIZE / 2 + 2);
    ASSERT_EQ(result_drain.return_value_, FRAGMENT_SIZE + FRAGMENT_SIZE / 2 + 2);
    EXPECT_TRUE(io_handle_peer_->canReceiveData());
  }
  {
    // The buffer in peer is less than FRAGMENT_SIZE away from high watermark. Write a FRAGMENT_SIZE
    // anyway.
    auto len = io_handle_peer_->getReceiveBuffer()->length();
    EXPECT_LT(io_handle_peer_->getReceiveBuffer()->highWatermark() - len, FRAGMENT_SIZE);
    EXPECT_GT(pending_data.length(), FRAGMENT_SIZE);
    auto result3 = io_handle_->write(pending_data);
    EXPECT_EQ(result3.return_value_, FRAGMENT_SIZE);
    EXPECT_FALSE(io_handle_peer_->canReceiveData());
    EXPECT_EQ(io_handle_peer_->getReceiveBuffer()->toString(),
              std::string(len + FRAGMENT_SIZE, 'a'));
  }
}

TEST_F(IoHandleImplTest, WriteErrorAfterShutdown) {
  Buffer::OwnedImpl buf("0123456789");
  // Write after shutdown.
  io_handle_->shutdown(ENVOY_SHUT_WR);
  auto result = io_handle_->write(buf);
  ASSERT_EQ(result.err_->getErrorCode(), Api::IoError::IoErrorCode::InvalidArgument);
  EXPECT_EQ(10, buf.length());
}

TEST_F(IoHandleImplTest, WriteErrorAfterClose) {
  Buffer::OwnedImpl buf("0123456789");
  io_handle_peer_->close();
  EXPECT_TRUE(io_handle_->isOpen());
  auto result = io_handle_->write(buf);
  ASSERT_EQ(result.err_->getErrorCode(), Api::IoError::IoErrorCode::InvalidArgument);
}

// Test writev return error code. Ignoring the side effect of event scheduling.
TEST_F(IoHandleImplTest, WritevAgain) {
  Buffer::OwnedImpl buf_to_write(std::string(256, ' '));
  io_handle_->write(buf_to_write);
  auto [guard, slice] = allocateOneSlice(128);
  io_handle_peer_->setWatermarks(128);
  auto result = io_handle_->writev(&slice, 1);
  ASSERT_EQ(result.err_->getErrorCode(), Api::IoError::IoErrorCode::Again);
}

TEST_F(IoHandleImplTest, PartialWritev) {
  io_handle_peer_->setWatermarks(128);
  Buffer::OwnedImpl pending_data("a");
  auto long_frag = Buffer::OwnedBufferFragmentImpl::create(
      std::string(255, 'b'),
      [](const Buffer::OwnedBufferFragmentImpl* fragment) { delete fragment; });
  auto tail_frag = Buffer::OwnedBufferFragmentImpl::create(
      "ccc", [](const Buffer::OwnedBufferFragmentImpl* fragment) { delete fragment; });
  pending_data.addBufferFragment(*long_frag.release());
  pending_data.addBufferFragment(*tail_frag.release());

  // Partial write: the first two slices are moved because the second slice move reaches the high
  // watermark.
  auto slices = pending_data.getRawSlices();
  EXPECT_EQ(3, slices.size());
  auto result = io_handle_->writev(slices.data(), slices.size());
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(result.return_value_, 256);
  pending_data.drain(result.return_value_);
  EXPECT_EQ(pending_data.length(), 3);
  EXPECT_FALSE(io_handle_peer_->canReceiveData());

  // Confirm that the further write return `EAGAIN`.
  auto slices2 = pending_data.getRawSlices();
  auto result2 = io_handle_->writev(slices2.data(), slices2.size());
  ASSERT_EQ(result2.err_->getErrorCode(), Api::IoError::IoErrorCode::Again);

  // Make the peer writable again.
  Buffer::OwnedImpl black_hole_buffer;
  io_handle_peer_->read(black_hole_buffer, 10240);
  EXPECT_TRUE(io_handle_peer_->canReceiveData());
  auto slices3 = pending_data.getRawSlices();
  auto result3 = io_handle_->writev(slices3.data(), slices3.size());
  EXPECT_EQ(result3.return_value_, 3);
  pending_data.drain(result3.return_value_);
  EXPECT_EQ(0, pending_data.length());
}

TEST_F(IoHandleImplTest, WritevErrorAfterShutdown) {
  auto [guard, slice] = allocateOneSlice(128);
  // Writev after shutdown.
  io_handle_->shutdown(ENVOY_SHUT_WR);
  auto result = io_handle_->writev(&slice, 1);
  ASSERT_EQ(result.err_->getErrorCode(), Api::IoError::IoErrorCode::InvalidArgument);
}

TEST_F(IoHandleImplTest, WritevErrorAfterClose) {
  auto [guard, slice] = allocateOneSlice(1024);
  // Close the peer.
  io_handle_peer_->close();
  EXPECT_TRUE(io_handle_->isOpen());
  auto result = io_handle_->writev(&slice, 1);
  ASSERT_EQ(result.err_->getErrorCode(), Api::IoError::IoErrorCode::InvalidArgument);
}

TEST_F(IoHandleImplTest, WritevToPeer) {
  std::string raw_data("0123456789");
  absl::InlinedVector<Buffer::RawSlice, 4> slices{
      // Contains 1 byte.
      Buffer::RawSlice{static_cast<void*>(raw_data.data()), 1},
      // Contains 0 byte.
      Buffer::RawSlice{nullptr, 1},
      // Contains 0 byte.
      Buffer::RawSlice{raw_data.data() + 1, 0},
      // Contains 2 byte.
      Buffer::RawSlice{raw_data.data() + 1, 2},
  };
  io_handle_peer_->writev(slices.data(), slices.size());
  EXPECT_EQ(3, io_handle_->getReceiveBuffer()->length());
  EXPECT_EQ("012", io_handle_->getReceiveBuffer()->toString());
}

TEST_F(IoHandleImplTest, EventScheduleBasic) {
  auto schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  io_handle_->initializeFileEvent(
      dispatcher_,
      [this](uint32_t events) {
        cb_.called(events);
        return absl::OkStatus();
      },
      Event::FileTriggerType::Edge, Event::FileReadyType::Read | Event::FileReadyType::Write);

  EXPECT_TRUE(schedulable_cb->enabled_);
  EXPECT_CALL(cb_, called(Event::FileReadyType::Write));
  schedulable_cb->invokeCallback();
  EXPECT_FALSE(schedulable_cb->enabled_);

  io_handle_->resetFileEvents();
}

TEST_F(IoHandleImplTest, SetEnabledTriggerEventSchedule) {
  auto schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  {
    SCOPED_TRACE("enable read but no readable.");
    io_handle_->initializeFileEvent(
        dispatcher_,
        [this](uint32_t events) {
          cb_.called(events);
          return absl::OkStatus();
        },
        Event::FileTriggerType::Edge, Event::FileReadyType::Read);
    // There is no data available to read, so no read will be scheduled.
    EXPECT_FALSE(schedulable_cb->enabled_);
  }
  {
    SCOPED_TRACE("enable readwrite but only writable.");
    io_handle_->enableFileEvents(Event::FileReadyType::Read | Event::FileReadyType::Write);
    EXPECT_TRUE(schedulable_cb->enabled_);
    EXPECT_CALL(cb_, called(Event::FileReadyType::Write));
    schedulable_cb->invokeCallback();
    ASSERT_FALSE(schedulable_cb->enabled_);
  }
  {
    SCOPED_TRACE("enable write and writable.");
    io_handle_->enableFileEvents(Event::FileReadyType::Write);
    EXPECT_TRUE(schedulable_cb->enabled_);
    EXPECT_CALL(cb_, called(Event::FileReadyType::Write));
    schedulable_cb->invokeCallback();
    ASSERT_FALSE(schedulable_cb->enabled_);
  }
  // Close io_handle_ first to prevent events originated from peer close.
  io_handle_->close();
  io_handle_peer_->close();
}

TEST_F(IoHandleImplTest, ReadAndWriteAreEdgeTriggered) {
  auto schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  io_handle_->initializeFileEvent(
      dispatcher_,
      [this](uint32_t events) {
        cb_.called(events);
        return absl::OkStatus();
      },
      Event::FileTriggerType::Edge, Event::FileReadyType::Read | Event::FileReadyType::Write);
  ASSERT_TRUE(schedulable_cb->enabled_);
  EXPECT_CALL(cb_, called(Event::FileReadyType::Write));
  schedulable_cb->invokeCallback();
  ASSERT_FALSE(schedulable_cb->enabled_);

  Buffer::OwnedImpl buf("abcd");
  io_handle_peer_->write(buf);
  EXPECT_TRUE(schedulable_cb->enabled_);
  EXPECT_CALL(cb_, called(Event::FileReadyType::Read));
  schedulable_cb->invokeCallback();
  ASSERT_FALSE(schedulable_cb->enabled_);

  // Drain 1 bytes.
  auto result = io_handle_->recv(buf_.data(), 1, 0);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(1, result.return_value_);
  ASSERT_FALSE(schedulable_cb->enabled_);

  io_handle_->resetFileEvents();
}

TEST_F(IoHandleImplTest, DisablingEventsDisablesScheduling) {
  auto schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  io_handle_->initializeFileEvent(
      dispatcher_,
      [this](uint32_t events) {
        cb_.called(events);
        return absl::OkStatus();
      },
      Event::FileTriggerType::Edge, Event::FileReadyType::Write);
  ASSERT_TRUE(schedulable_cb->enabled_);

  // The write event is cleared and the read event is not ready.
  EXPECT_CALL(*schedulable_cb, cancel());
  io_handle_->enableFileEvents(Event::FileReadyType::Read);
  EXPECT_FALSE(schedulable_cb->enabled_);

  io_handle_->resetFileEvents();
}

TEST_F(IoHandleImplTest, DrainToLowWaterMarkTriggersReadEvent) {
  io_handle_->setWatermarks(128);

  EXPECT_FALSE(io_handle_->isReadable());
  EXPECT_TRUE(io_handle_peer_->canReceiveData());

  Buffer::OwnedImpl buf_to_write(std::string(256, 'a'));
  io_handle_peer_->write(buf_to_write);

  EXPECT_TRUE(io_handle_->isReadable());
  EXPECT_FALSE(io_handle_->canReceiveData());

  auto schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  // No event is available.
  EXPECT_CALL(*schedulable_cb, cancel());
  io_handle_peer_->initializeFileEvent(
      dispatcher_,
      [this](uint32_t events) {
        cb_.called(events);
        return absl::OkStatus();
      },
      Event::FileTriggerType::Edge, Event::FileReadyType::Read | Event::FileReadyType::Write);
  // Neither readable nor writable.
  EXPECT_FALSE(schedulable_cb->enabled_);

  {
    SCOPED_TRACE("drain very few data.");
    auto result = io_handle_->recv(buf_.data(), 1, 0);
    EXPECT_FALSE(io_handle_->canReceiveData());
  }
  {
    SCOPED_TRACE("drain to low watermark.");
    auto result = io_handle_->recv(buf_.data(), 232, 0);
    EXPECT_TRUE(schedulable_cb->enabled_);
    EXPECT_TRUE(io_handle_->canReceiveData());
    EXPECT_CALL(cb_, called(Event::FileReadyType::Write));
    schedulable_cb->invokeCallback();
  }
  {
    SCOPED_TRACE("clean up.");
    io_handle_->close();
    EXPECT_TRUE(schedulable_cb->enabled_);
  }
}

TEST_F(IoHandleImplTest, Close) {
  Buffer::OwnedImpl buf_to_write("abcd");
  io_handle_peer_->write(buf_to_write);
  std::string accumulator;
  auto schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  bool should_close = false;
  io_handle_->initializeFileEvent(
      dispatcher_,
      [this, &should_close, handle = io_handle_.get(), &accumulator](uint32_t events) {
        if (events & Event::FileReadyType::Read) {
          while (true) {
            auto result = io_handle_->recv(buf_.data(), buf_.size(), 0);
            if (result.ok()) {
              // Read EOF.
              if (result.return_value_ == 0) {
                should_close = true;
                break;
              } else {
                accumulator += std::string(buf_.data(), result.return_value_);
              }
            } else if (result.err_->getErrorCode() == Api::IoError::IoErrorCode::Again) {
              ENVOY_LOG_MISC(debug, "read returns EAGAIN");
              break;
            } else {
              ENVOY_LOG_MISC(debug, "will close");
              should_close = true;
              break;
            }
          }
        }
        if (events & Event::FileReadyType::Write) {
          Buffer::OwnedImpl buf("");
          auto result = io_handle_->write(buf);
          if (!result.ok() && result.err_->getErrorCode() != Api::IoError::IoErrorCode::Again) {
            should_close = true;
          }
        }
        return absl::OkStatus();
      },
      Event::FileTriggerType::Edge, Event::FileReadyType::Read | Event::FileReadyType::Write);
  schedulable_cb->invokeCallback();

  // Not closed yet.
  ASSERT_FALSE(should_close);
  io_handle_peer_->close();
  EXPECT_TRUE(schedulable_cb->enabled_);
  schedulable_cb->invokeCallback();
  ASSERT_TRUE(should_close);
  ASSERT_FALSE(schedulable_cb->enabled_);

  io_handle_->close();
  EXPECT_EQ(4, accumulator.size());
  io_handle_->resetFileEvents();
}

// Test that a readable event is raised when the peer indicates that it will no longer write. Also
// confirm that subsequent read() calls will return EAGAIN.
TEST_F(IoHandleImplTest, ShutdownRaisesReadEvent) {
  Buffer::OwnedImpl buf_to_write("abcd");
  io_handle_peer_->write(buf_to_write);

  std::string accumulator;
  auto schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  bool should_close = false;
  io_handle_->initializeFileEvent(
      dispatcher_,
      [this, &should_close, handle = io_handle_.get(), &accumulator](uint32_t events) {
        if (events & Event::FileReadyType::Read) {
          auto result = io_handle_->recv(buf_.data(), buf_.size(), 0);
          if (result.ok()) {
            accumulator += std::string(buf_.data(), result.return_value_);
          } else if (result.err_->getErrorCode() == Api::IoError::IoErrorCode::Again) {
            ENVOY_LOG_MISC(debug, "read returns EAGAIN");
          } else {
            ENVOY_LOG_MISC(debug, "will close");
            should_close = true;
          }
        }
        return absl::OkStatus();
      },
      Event::FileTriggerType::Edge, Event::FileReadyType::Read);
  ASSERT_TRUE(schedulable_cb->enabled_);
  schedulable_cb->invokeCallback();

  // Not closed yet.
  ASSERT_FALSE(should_close);
  io_handle_peer_->shutdown(ENVOY_SHUT_WR);
  EXPECT_TRUE(schedulable_cb->enabled_);
  schedulable_cb->invokeCallback();
  ASSERT_FALSE(should_close);
  ASSERT_FALSE(schedulable_cb->enabled_);

  io_handle_->close();
  EXPECT_EQ(4, accumulator.size());
  io_handle_->resetFileEvents();
}

TEST_F(IoHandleImplTest, WriteSchedulesWritableEvent) {
  std::string accumulator;
  auto schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  bool should_close = false;
  io_handle_->initializeFileEvent(
      dispatcher_,
      [&should_close, handle = io_handle_.get(), &accumulator](uint32_t events) {
        if (events & Event::FileReadyType::Read) {
          Buffer::OwnedImpl buf;
          auto reservation = buf.reserveSingleSlice(1024);
          auto slice = reservation.slice();
          auto result = handle->readv(1024, &slice, 1);
          if (result.ok()) {
            accumulator += std::string(static_cast<char*>(slice.mem_), result.return_value_);
          } else if (result.err_->getErrorCode() == Api::IoError::IoErrorCode::Again) {
            ENVOY_LOG_MISC(debug, "read returns EAGAIN");
          } else {
            ENVOY_LOG_MISC(debug, "will close");
            should_close = true;
          }
        }
        return absl::OkStatus();
      },
      Event::FileTriggerType::Edge, Event::FileReadyType::Read | Event::FileReadyType::Write);
  ASSERT_TRUE(schedulable_cb->enabled_);
  schedulable_cb->invokeCallback();
  ASSERT_FALSE(schedulable_cb->enabled_);

  Buffer::OwnedImpl data_to_write("0123456789");
  io_handle_peer_->write(data_to_write);
  EXPECT_EQ(0, data_to_write.length());
  EXPECT_TRUE(schedulable_cb->enabled_);
  schedulable_cb->invokeCallback();
  EXPECT_EQ("0123456789", accumulator);
  EXPECT_FALSE(should_close);

  io_handle_->close();
}

TEST_F(IoHandleImplTest, WritevSchedulesWritableEvent) {
  std::string accumulator;
  auto schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  bool should_close = false;
  io_handle_->initializeFileEvent(
      dispatcher_,
      [&should_close, handle = io_handle_.get(), &accumulator](uint32_t events) {
        if (events & Event::FileReadyType::Read) {
          Buffer::OwnedImpl buf;
          auto reservation = buf.reserveSingleSlice(1024);
          auto slice = reservation.slice();
          auto result = handle->readv(1024, &slice, 1);
          if (result.ok()) {
            accumulator += std::string(static_cast<char*>(slice.mem_), result.return_value_);
          } else if (result.err_->getErrorCode() == Api::IoError::IoErrorCode::Again) {
            ENVOY_LOG_MISC(debug, "read returns EAGAIN");
          } else {
            ENVOY_LOG_MISC(debug, "will close");
            should_close = true;
          }
        }
        return absl::OkStatus();
      },
      Event::FileTriggerType::Edge, Event::FileReadyType::Read | Event::FileReadyType::Write);
  ASSERT_TRUE(schedulable_cb->enabled_);
  schedulable_cb->invokeCallback();
  ASSERT_FALSE(schedulable_cb->enabled_);

  std::string raw_data("0123456789");
  Buffer::RawSlice slice{static_cast<void*>(raw_data.data()), raw_data.size()};
  io_handle_peer_->writev(&slice, 1);
  EXPECT_TRUE(schedulable_cb->enabled_);
  schedulable_cb->invokeCallback();
  EXPECT_EQ("0123456789", accumulator);
  EXPECT_FALSE(should_close);

  io_handle_->close();
}

// Tests read operations after the peer indicates it will no longer write.
TEST_F(IoHandleImplTest, ReadAfterPeerShutdownWrite) {
  io_handle_peer_->shutdown(ENVOY_SHUT_WR);
  ENVOY_LOG_MISC(debug, "after {} shutdown write ", static_cast<void*>(io_handle_peer_.get()));
  std::string accumulator;
  auto schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  bool should_close = false;
  io_handle_peer_->initializeFileEvent(
      dispatcher_,
      [&should_close, handle = io_handle_peer_.get(), &accumulator](uint32_t events) {
        if (events & Event::FileReadyType::Read) {
          Buffer::OwnedImpl buf;
          auto reservation = buf.reserveSingleSlice(1024);
          auto slice = reservation.slice();
          auto result = handle->readv(1024, &slice, 1);
          if (result.ok()) {
            if (result.return_value_ == 0) {
              should_close = true;
            } else {
              accumulator += std::string(static_cast<char*>(slice.mem_), result.return_value_);
            }
          } else if (result.err_->getErrorCode() == Api::IoError::IoErrorCode::Again) {
            ENVOY_LOG_MISC(debug, "read returns EAGAIN");
          } else {
            ENVOY_LOG_MISC(debug, "will close");
            should_close = true;
          }
        }
        return absl::OkStatus();
      },
      Event::FileTriggerType::Edge, Event::FileReadyType::Read);

  EXPECT_FALSE(schedulable_cb->enabled_);
  std::string raw_data("0123456789");
  Buffer::RawSlice slice{static_cast<void*>(raw_data.data()), raw_data.size()};
  io_handle_->writev(&slice, 1);
  EXPECT_TRUE(schedulable_cb->enabled_);

  schedulable_cb->invokeCallback();
  ASSERT_FALSE(schedulable_cb->enabled_);
  EXPECT_EQ(raw_data, accumulator);

  io_handle_->close();
  io_handle_->resetFileEvents();
}

TEST_F(IoHandleImplTest, NotifyWritableAfterShutdownWrite) {
  io_handle_peer_->setWatermarks(128);

  Buffer::OwnedImpl buf(std::string(256, 'a'));
  io_handle_->write(buf);
  EXPECT_FALSE(io_handle_peer_->canReceiveData());

  io_handle_->shutdown(ENVOY_SHUT_WR);
  ENVOY_LOG_MISC(debug, "after {} shutdown write", static_cast<void*>(io_handle_.get()));

  auto schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  io_handle_peer_->initializeFileEvent(
      dispatcher_,
      [this](uint32_t events) {
        cb_.called(events);
        return absl::OkStatus();
      },
      Event::FileTriggerType::Edge, Event::FileReadyType::Read);
  EXPECT_TRUE(schedulable_cb->enabled_);
  EXPECT_CALL(cb_, called(Event::FileReadyType::Read));
  schedulable_cb->invokeCallback();
  EXPECT_FALSE(schedulable_cb->enabled_);

  auto result = io_handle_peer_->recv(buf_.data(), buf_.size(), 0);
  EXPECT_EQ(256, result.return_value_);
  // Readable event is not activated due to edge trigger type.
  EXPECT_FALSE(schedulable_cb->enabled_);

  // The EOF is delivered.
  auto result_at_eof = io_handle_peer_->recv(buf_.data(), buf_.size(), 0);
  EXPECT_EQ(0, result_at_eof.return_value_);

  // Confirm that EOF can trigger the read event.
  io_handle_peer_->enableFileEvents(Event::FileReadyType::Read);
  EXPECT_TRUE(schedulable_cb->enabled_);
  EXPECT_CALL(cb_, called(Event::FileReadyType::Read));
  schedulable_cb->invokeCallback();

  io_handle_peer_->close();
}

TEST_F(IoHandleImplTest, ClosedPeerHandleAllowsWrite) {
  io_handle_peer_->setWatermarks(128);

  Buffer::OwnedImpl buf(std::string(256, 'a'));
  io_handle_->write(buf);
  EXPECT_FALSE(io_handle_peer_->canReceiveData());

  auto schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  io_handle_->initializeFileEvent(
      dispatcher_,
      [this](uint32_t events) {
        cb_.called(events);
        return absl::OkStatus();
      },
      Event::FileTriggerType::Edge, Event::FileReadyType::Write);
  // The peer's receive buffer is full, so no Write event is raised.
  ASSERT_FALSE(schedulable_cb->enabled_);

  // We suddenly close the peer handle, even though there is data left to send to it.
  io_handle_peer_->close();
  EXPECT_TRUE(io_handle_->isWriteUnblocked());
  ASSERT_TRUE(schedulable_cb->enabled_);
  EXPECT_CALL(cb_, called(Event::FileReadyType::Write));
  schedulable_cb->invokeCallback();
}

TEST_F(IoHandleImplTest, PeerCloseDoesNotActivateDisabledWrite) {
  auto schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  io_handle_->initializeFileEvent(
      dispatcher_,
      [this](uint32_t events) {
        cb_.called(events);
        return absl::OkStatus();
      },
      Event::FileTriggerType::Edge, Event::FileReadyType::Read);
  ASSERT_FALSE(schedulable_cb->enabled_);
  ASSERT_TRUE(io_handle_peer_->close().ok());
  ASSERT_TRUE(schedulable_cb->enabled_);
  EXPECT_CALL(cb_, called(Event::FileReadyType::Read));
  schedulable_cb->invokeCallback();
}

TEST_F(IoHandleImplTest, PeerCloseCombinesReadAndBlockedWriteNotifications) {
  io_handle_peer_->setWatermarks(128);
  Buffer::OwnedImpl buf(std::string(256, 'a'));
  ASSERT_TRUE(io_handle_->write(buf).ok());
  ASSERT_FALSE(io_handle_peer_->canReceiveData());

  auto schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  io_handle_->initializeFileEvent(
      dispatcher_,
      [this](uint32_t events) {
        cb_.called(events);
        return absl::OkStatus();
      },
      Event::FileTriggerType::Edge, Event::FileReadyType::Read | Event::FileReadyType::Write);
  ASSERT_FALSE(schedulable_cb->enabled_);
  ASSERT_TRUE(io_handle_peer_->close().ok());
  ASSERT_TRUE(schedulable_cb->enabled_);
  EXPECT_CALL(cb_, called(Event::FileReadyType::Read | Event::FileReadyType::Write));
  schedulable_cb->invokeCallback();
}

TEST_F(IoHandleImplTest, ReturnValidInternalAddress) {
  const auto local_address = *io_handle_->localAddress();
  ASSERT_NE(nullptr, local_address);
  ASSERT_EQ(nullptr, local_address->ip());
  ASSERT_EQ(nullptr, local_address->pipe());
  ASSERT_NE(nullptr, local_address->envoyInternalAddress());
  const auto remote_address = *io_handle_->peerAddress();
  ASSERT_NE(nullptr, remote_address);
  ASSERT_EQ(nullptr, remote_address->ip());
  ASSERT_EQ(nullptr, remote_address->pipe());
  ASSERT_NE(nullptr, remote_address->envoyInternalAddress());
}

TEST_F(IoHandleImplTest, NotSupportingMmsg) { EXPECT_FALSE(io_handle_->supportsMmsg()); }

TEST_F(IoHandleImplTest, NotSupportsUdpGro) { EXPECT_FALSE(io_handle_->supportsUdpGro()); }

TEST_F(IoHandleImplTest, DomainNullOpt) { EXPECT_FALSE(io_handle_->domain().has_value()); }

TEST_F(IoHandleImplTest, Connect) {
  auto address_is_ignored =
      std::make_shared<Network::Address::EnvoyInternalInstance>("listener_id");
  EXPECT_EQ(0, io_handle_->connect(address_is_ignored).return_value_);

  // Below is emulation of the connect().
  int immediate_error_value = -1;
  socklen_t error_value_len = 0;
  EXPECT_EQ(0, io_handle_->getOption(SOL_SOCKET, SO_ERROR, &immediate_error_value, &error_value_len)
                   .return_value_);
  EXPECT_EQ(sizeof(int), error_value_len);
  EXPECT_EQ(CONNECTED, immediate_error_value);

  // If the peer shutdown write but not yet closes, this io_handle should consider it
  // as connected because the socket may be readable.
  immediate_error_value = -1;
  error_value_len = 0;
  EXPECT_EQ(io_handle_peer_->shutdown(ENVOY_SHUT_WR).return_value_, 0);
  EXPECT_EQ(0, io_handle_->getOption(SOL_SOCKET, SO_ERROR, &immediate_error_value, &error_value_len)
                   .return_value_);
  EXPECT_EQ(sizeof(int), error_value_len);
  EXPECT_EQ(CONNECTED, immediate_error_value);
}

TEST_F(IoHandleImplTest, ConnectToClosedIoHandle) {
  auto address_is_ignored =
      std::make_shared<Network::Address::EnvoyInternalInstance>("listener_id");
  io_handle_peer_->close();
  auto result = io_handle_->connect(address_is_ignored);
  EXPECT_EQ(-1, result.return_value_);
  EXPECT_EQ(SOCKET_ERROR_INVAL, result.errno_);

  // Below is emulation of the connect().
  int immediate_error_value = -1;
  socklen_t error_value_len = 0;
  EXPECT_EQ(0, io_handle_->getOption(SOL_SOCKET, SO_ERROR, &immediate_error_value, &error_value_len)
                   .return_value_);
  EXPECT_EQ(sizeof(int), error_value_len);
  EXPECT_NE(CONNECTED, immediate_error_value);
}

TEST_F(IoHandleImplTest, ActivateEvent) {
  auto schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  io_handle_->initializeFileEvent(
      dispatcher_, [&, handle = io_handle_.get()](uint32_t) { return absl::OkStatus(); },
      Event::FileTriggerType::Edge, Event::FileReadyType::Read);
  EXPECT_FALSE(schedulable_cb->enabled_);
  io_handle_->activateFileEvents(Event::FileReadyType::Read);
  EXPECT_TRUE(schedulable_cb->enabled_);
}

// This is a compatibility test for Envoy Connection. When a connection is destroyed, the Envoy
// connection may close the underlying handle but not destroy that io handle. Meanwhile, the
// Connection object does not expect any further event be invoked because the connection in destroy
// pending state can not support read/write.
TEST_F(IoHandleImplTest, EventCallbackIsNotInvokedIfHandleIsClosed) {
  testing::MockFunction<void()> check_event_cb;
  testing::MockFunction<void()> check_schedulable_cb_destroyed;

  auto schedulable_cb =
      new NiceMock<Event::MockSchedulableCallback>(&dispatcher_, &check_schedulable_cb_destroyed);
  io_handle_->initializeFileEvent(
      dispatcher_,
      [&, handle = io_handle_.get()](uint32_t) {
        check_event_cb.Call();
        return absl::OkStatus();
      },
      Event::FileTriggerType::Edge, Event::FileReadyType::Read);
  EXPECT_FALSE(schedulable_cb->enabled_);
  io_handle_->activateFileEvents(Event::FileReadyType::Read);
  EXPECT_TRUE(schedulable_cb->enabled_);

  {
    EXPECT_CALL(check_event_cb, Call()).Times(0);
    EXPECT_CALL(check_schedulable_cb_destroyed, Call());
    io_handle_->close();
    // Verify that the schedulable_cb is destroyed along with close(), not later.
    testing::Mock::VerifyAndClearExpectations(&check_schedulable_cb_destroyed);
  }
}

TEST_F(IoHandleImplTest, DeathOnActivatingDestroyedEvents) {
  io_handle_->resetFileEvents();
  ASSERT_DEBUG_DEATH(io_handle_->activateFileEvents(Event::FileReadyType::Read),
                     "Null user_file_event_");
}

TEST_F(IoHandleImplTest, DeathOnEnablingDestroyedEvents) {
  io_handle_->resetFileEvents();
  ASSERT_DEBUG_DEATH(io_handle_->enableFileEvents(Event::FileReadyType::Read),
                     "Null user_file_event_");
}

TEST_F(IoHandleImplTest, NotImplementDuplicate) { EXPECT_ENVOY_BUG(io_handle_->duplicate(), ""); }

TEST_F(IoHandleImplTest, NotImplementAccept) {
  EXPECT_ENVOY_BUG(io_handle_->accept(nullptr, nullptr), "");
}

TEST_F(IoHandleImplTest, LastRoundtripTimeNullOpt) {
  ASSERT_EQ(std::nullopt, io_handle_->lastRoundTripTime());
}

// IoHandleImpl can support EmulatedEdge trigger type but not level trigger type.
TEST_F(IoHandleImplTest, CreatePlatformDefaultTriggerTypeFailOnWindows) {
  // schedulable_cb will be destroyed by IoHandle.
  auto schedulable_cb = new NiceMock<Event::MockSchedulableCallback>(&dispatcher_);
  EXPECT_CALL(*schedulable_cb, enabled());
  EXPECT_CALL(*schedulable_cb, cancel());
  io_handle_->initializeFileEvent(
      dispatcher_,
      [this](uint32_t events) {
        cb_.called(events);
        return absl::OkStatus();
      },
      Event::PlatformDefaultTriggerType, Event::FileReadyType::Read);
  io_handle_->close();
  io_handle_peer_->close();
}

class TestObject : public StreamInfo::FilterState::Object {
public:
  TestObject(int value) : value_(value) {}
  int value_;
};

TEST_F(IoHandleImplTest, PassthroughState) {
  auto source_metadata = std::make_unique<envoy::config::core::v3::Metadata>();
  Protobuf::Struct& map = (*source_metadata->mutable_filter_metadata())["envoy.test"];
  Protobuf::Value val;
  val.set_string_value("val");
  (*map.mutable_fields())["key"] = val;
  StreamInfo::FilterState::Objects source_filter_state;
  auto object = std::make_shared<TestObject>(1000);
  source_filter_state.push_back(
      {object, StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection,
       "object_key"});
  ASSERT_NE(nullptr, io_handle_->passthroughState());
  io_handle_->passthroughState()->initialize(std::move(source_metadata), source_filter_state);

  StreamInfo::FilterStateImpl dest_filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  envoy::config::core::v3::Metadata dest_metadata;
  ASSERT_NE(nullptr, io_handle_peer_->passthroughState());
  io_handle_peer_->passthroughState()->mergeInto(dest_metadata, dest_filter_state);
  ASSERT_THAT(
      dest_metadata.filter_metadata(),
      Contains(Pair("envoy.test", HasStructFields(Contains(IsStructString("key", "val"))))));
  auto dest_object = dest_filter_state.getDataReadOnly<TestObject>("object_key");
  ASSERT_NE(nullptr, dest_object);
  ASSERT_EQ(object->value_, dest_object->value_);
}

TEST_F(IoHandleImplTest, MergeStateInto) {
  auto source_metadata = std::make_unique<envoy::config::core::v3::Metadata>();
  Protobuf::Struct& map = (*source_metadata->mutable_filter_metadata())["envoy.test"];
  Protobuf::Value val;
  val.set_string_value("val");
  (*map.mutable_fields())["key"] = val;
  StreamInfo::FilterState::Objects source_filter_state;
  auto object = std::make_shared<TestObject>(1000);
  source_filter_state.push_back(
      {object, StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection,
       "object_key"});
  ASSERT_NE(nullptr, io_handle_->passthroughState());
  io_handle_->passthroughState()->initialize(std::move(source_metadata), source_filter_state);

  StreamInfo::FilterStateImpl dest_filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  envoy::config::core::v3::Metadata dest_metadata;
  static_cast<Network::IoHandle&>(*io_handle_peer_)
      .mergeStateInto(dest_metadata, dest_filter_state);
  EXPECT_THAT(
      dest_metadata.filter_metadata(),
      Contains(Pair("envoy.test", HasStructFields(Contains(IsStructString("key", "val"))))));
  auto dest_object = dest_filter_state.getDataReadOnly<TestObject>("object_key");
  ASSERT_NE(nullptr, dest_object);
  EXPECT_EQ(object->value_, dest_object->value_);
}

// A full peer close() drains pending data and returns clean EOF on read/readv/recv while latching
// wasPeerFullyClosed() so half-close connections distinguish close() from shutdown(WR) without
// corrupting end_stream into an I/O error.
TEST_F(IoHandleImplTest, PeerCloseSetsWasPeerFullyClosedAndStaysEof) {
  EXPECT_FALSE(io_handle_->wasPeerFullyClosed());
  Buffer::OwnedImpl buf_to_write("hello");
  io_handle_peer_->write(buf_to_write);
  io_handle_peer_->close();
  EXPECT_TRUE(io_handle_->wasPeerFullyClosed());

  char peek_buf[5] = {};
  auto peek_res = io_handle_->recv(peek_buf, sizeof(peek_buf), MSG_PEEK);
  EXPECT_TRUE(peek_res.ok());
  EXPECT_EQ(5, peek_res.return_value_);

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(read_res.ok());
  EXPECT_EQ(5, read_res.return_value_);
  EXPECT_EQ("hello", read_buf.toString());

  auto eof_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(eof_res.ok());
  EXPECT_EQ(0, eof_res.return_value_);
  EXPECT_EQ(nullptr, eof_res.err_);

  auto peek_eof_res = io_handle_->recv(peek_buf, sizeof(peek_buf), MSG_PEEK);
  EXPECT_TRUE(peek_eof_res.ok());
  EXPECT_EQ(0, peek_eof_res.return_value_);
}

TEST_F(IoHandleImplTest, PeerShutdownWriteStaysEofAndNotFullyClosed) {
  io_handle_peer_->shutdown(ENVOY_SHUT_WR);
  EXPECT_TRUE(io_handle_->hasReceivedEof());
  EXPECT_FALSE(io_handle_->wasPeerFullyClosed());

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(read_res.ok());
  EXPECT_EQ(0, read_res.return_value_);
}

TEST_F(IoHandleImplTest, PeerShutdownWriteThenCloseTransitionsWasPeerFullyClosed) {
  io_handle_peer_->shutdown(ENVOY_SHUT_WR);
  EXPECT_FALSE(io_handle_->wasPeerFullyClosed());

  Buffer::OwnedImpl read_buf;
  auto eof_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(eof_res.ok());
  EXPECT_EQ(0, eof_res.return_value_);

  io_handle_peer_->close();
  EXPECT_TRUE(io_handle_->wasPeerFullyClosed());
  auto after_close_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(after_close_res.ok());
  EXPECT_EQ(0, after_close_res.return_value_);
  EXPECT_EQ(nullptr, after_close_res.err_);
}

TEST_F(IoHandleImplTest, ShutdownWriteFollowedByPeerCloseEmitsEof) {
  // This handle half-closes its write side.
  io_handle_->shutdown(ENVOY_SHUT_WR);
  EXPECT_TRUE(io_handle_peer_->hasReceivedEof());

  // Peer then closes its connection.
  io_handle_peer_->close();

  // Since this handle already sent EOF (shutdown(WR)), peer's close completes an orderly shutdown.
  // The subsequent read on this handle must return clean EOF, not ECONNRESET.
  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(read_res.ok());
  EXPECT_EQ(0, read_res.return_value_);
  EXPECT_EQ(nullptr, read_res.err_);
}

TEST_F(IoHandleImplTest, ShutdownWriteFollowedByPeerWriteAndCloseEmitsDataThenEof) {
  // This handle half-closes its write side.
  io_handle_->shutdown(ENVOY_SHUT_WR);

  // Peer writes response data and then closes.
  Buffer::OwnedImpl buf_to_write("response");
  io_handle_peer_->write(buf_to_write);
  io_handle_peer_->close();

  // This handle should read the pending data first, then clean EOF.
  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(read_res.ok());
  EXPECT_EQ(8, read_res.return_value_);
  EXPECT_EQ("response", read_buf.toString());

  auto eof_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(eof_res.ok());
  EXPECT_EQ(0, eof_res.return_value_);
  EXPECT_EQ(nullptr, eof_res.err_);
}

TEST_F(IoHandleImplTest, PeerCloseEmitsEofGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "false"}});

  io_handle_peer_->close();
  EXPECT_TRUE(io_handle_->hasReceivedEof());
  EXPECT_FALSE(io_handle_->wasPeerFullyClosed());

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(read_res.ok());
  EXPECT_EQ(0, read_res.return_value_);
}

class IoHandleImplNotImplementedTest : public testing::Test {
public:
  IoHandleImplNotImplementedTest() {
    std::tie(io_handle_, io_handle_peer_) = IoHandleFactory::createIoHandlePair();
  }

  ~IoHandleImplNotImplementedTest() override {
    if (io_handle_->isOpen()) {
      io_handle_->close();
    }
    if (io_handle_peer_->isOpen()) {
      io_handle_peer_->close();
    }
  }

  std::unique_ptr<IoHandleImpl> io_handle_;
  std::unique_ptr<IoHandleImpl> io_handle_peer_;
  Buffer::RawSlice slice_;
};

TEST_F(IoHandleImplNotImplementedTest, ErrorOnSetBlocking) {
  EXPECT_THAT(io_handle_->setBlocking(false), IsNotSupportedResult());
  EXPECT_THAT(io_handle_->setBlocking(true), IsNotSupportedResult());
}

TEST_F(IoHandleImplNotImplementedTest, ErrorOnSendmsg) {
  EXPECT_THAT(io_handle_->sendmsg(&slice_, 0, 0, nullptr,
                                  Network::Address::EnvoyInternalInstance("listener_id")),
              IsInvalidAddress());
}

TEST_F(IoHandleImplNotImplementedTest, ErrorOnRecvmsg) {
  Network::IoHandle::RecvMsgOutput output_is_ignored(1, nullptr);
  EXPECT_THAT(io_handle_->recvmsg(&slice_, 0, 0, {}, output_is_ignored), IsInvalidAddress());
}

TEST_F(IoHandleImplNotImplementedTest, ErrorOnRecvmmsg) {
  RawSliceArrays slices_is_ignored(1, absl::FixedArray<Buffer::RawSlice>({slice_}));
  Network::IoHandle::RecvMsgOutput output_is_ignored(1, nullptr);
  EXPECT_THAT(io_handle_->recvmmsg(slices_is_ignored, 0, {}, output_is_ignored),
              IsInvalidAddress());
}

TEST_F(IoHandleImplNotImplementedTest, ErrorOnBind) {
  auto address_is_ignored =
      std::make_shared<Network::Address::EnvoyInternalInstance>("listener_id");
  EXPECT_THAT(io_handle_->bind(address_is_ignored), IsNotSupportedResult());
}

TEST_F(IoHandleImplNotImplementedTest, ErrorOnListen) {
  int back_log_is_ignored = 0;
  EXPECT_THAT(io_handle_->listen(back_log_is_ignored), IsNotSupportedResult());
}

TEST_F(IoHandleImplNotImplementedTest, ErrorOnSetOption) {
  EXPECT_THAT(io_handle_->setOption(0, 0, nullptr, 0), IsNotSupportedResult());
}

TEST_F(IoHandleImplNotImplementedTest, ErrorOnGetOption) {
  EXPECT_THAT(io_handle_->getOption(0, 0, nullptr, nullptr), IsNotSupportedResult());
}

TEST_F(IoHandleImplNotImplementedTest, ErrorOnIoctl) {
  EXPECT_THAT(io_handle_->ioctl(0, nullptr, 0, nullptr, 0, nullptr), IsNotSupportedResult());
}

class TestPassthroughState : public PassthroughStateImpl {};

TEST(IoHandleFactoryTest, UseExistingPassthroughState) {
  {
    auto [io_handle, io_handle_peer] =
        IoHandleFactory::createIoHandlePair(std::make_unique<TestPassthroughState>());
    EXPECT_NE(std::dynamic_pointer_cast<TestPassthroughState>(io_handle->passthroughState()),
              nullptr);
    EXPECT_NE(std::dynamic_pointer_cast<TestPassthroughState>(io_handle_peer->passthroughState()),
              nullptr);
  }
  {
    auto [io_handle, io_handle_peer] = IoHandleFactory::createBufferLimitedIoHandlePair(
        1024, std::make_unique<TestPassthroughState>());
    EXPECT_NE(std::dynamic_pointer_cast<TestPassthroughState>(io_handle->passthroughState()),
              nullptr);
    EXPECT_NE(std::dynamic_pointer_cast<TestPassthroughState>(io_handle_peer->passthroughState()),
              nullptr);
  }
}

// Close details recorded through one handle are visible through its peer, even after the
// recording handle is closed.
TEST(PassthroughStateImplTest, CloseDetails) {
  auto [io_handle, io_handle_peer] = IoHandleFactory::createIoHandlePair();
  EXPECT_EQ("", io_handle->passthroughState()->closeDetails());

  io_handle_peer->passthroughState()->setCloseDetails("close_details");
  io_handle_peer->close();
  EXPECT_EQ("close_details", io_handle->passthroughState()->closeDetails());

  io_handle_peer->passthroughState()->setCloseDetails("");
  EXPECT_EQ("", io_handle->passthroughState()->closeDetails());
  io_handle->close();
}

TEST_F(IoHandleImplTest, ResetCloseEmitsConnectionResetErrorOnReadGuardEnabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"}});

  EXPECT_TRUE(io_handle_->isOpen());
  EXPECT_TRUE(io_handle_peer_->isOpen());
  io_handle_peer_->setAbortiveClose();
  io_handle_peer_->close();
  EXPECT_FALSE(io_handle_peer_->isOpen());
  EXPECT_TRUE(io_handle_->isOpen());

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_FALSE(read_res.ok());
  EXPECT_EQ(0, read_res.return_value_);
  ASSERT_NE(nullptr, read_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, read_res.err_->getErrorCode());

  Buffer::Slice mutable_slice(1024, nullptr);
  auto slice = mutable_slice.reserve(1024);
  Buffer::RawSlice raw_slice{slice.mem_, slice.len_};
  auto readv_res = io_handle_->readv(1024, &raw_slice, 1);
  EXPECT_FALSE(readv_res.ok());
  EXPECT_EQ(0, readv_res.return_value_);
  ASSERT_NE(nullptr, readv_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, readv_res.err_->getErrorCode());
}

TEST_F(IoHandleImplTest, ResetCloseEmitsEofOnReadGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "false"}});

  EXPECT_TRUE(io_handle_->isOpen());
  EXPECT_TRUE(io_handle_peer_->isOpen());
  io_handle_peer_->setAbortiveClose();
  io_handle_peer_->close();
  EXPECT_FALSE(io_handle_peer_->isOpen());
  EXPECT_TRUE(io_handle_->isOpen());

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(read_res.ok());
  EXPECT_EQ(0, read_res.return_value_);
  EXPECT_EQ(nullptr, read_res.err_);
}

TEST_F(IoHandleImplTest, ResetCloseDrainsPendingDataBeforeConnectionResetOnRead) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"}});

  Buffer::OwnedImpl buf_to_write("hello world");
  ASSERT_TRUE(io_handle_peer_->write(buf_to_write).ok());
  io_handle_peer_->setAbortiveClose();
  io_handle_peer_->close();

  Buffer::OwnedImpl read_buf;
  auto first_res = io_handle_->read(read_buf, 5);
  EXPECT_TRUE(first_res.ok());
  EXPECT_EQ(5, first_res.return_value_);
  EXPECT_EQ("hello", read_buf.toString());

  auto second_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(second_res.ok());
  EXPECT_EQ(6, second_res.return_value_);
  EXPECT_EQ("hello world", read_buf.toString());

  auto reset_res = io_handle_->read(read_buf, 1024);
  EXPECT_FALSE(reset_res.ok());
  EXPECT_EQ(0, reset_res.return_value_);
  ASSERT_NE(nullptr, reset_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, reset_res.err_->getErrorCode());
}

TEST_F(IoHandleImplTest, ResetCloseDrainsPendingDataBeforeConnectionResetOnReadv) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"}});

  Buffer::OwnedImpl buf_to_write("hello world");
  ASSERT_TRUE(io_handle_peer_->write(buf_to_write).ok());
  io_handle_peer_->setAbortiveClose();
  io_handle_peer_->close();

  auto [guard1, slice1] = allocateOneSlice(5);
  auto first_res = io_handle_->readv(5, &slice1, 1);
  EXPECT_TRUE(first_res.ok());
  EXPECT_EQ(5, first_res.return_value_);
  EXPECT_EQ("hello", absl::string_view(static_cast<const char*>(slice1.mem_), 5));

  auto [guard2, slice2] = allocateOneSlice(1024);
  auto second_res = io_handle_->readv(1024, &slice2, 1);
  EXPECT_TRUE(second_res.ok());
  EXPECT_EQ(6, second_res.return_value_);
  EXPECT_EQ(" world", absl::string_view(static_cast<const char*>(slice2.mem_), 6));

  auto reset_res = io_handle_->readv(1024, &slice2, 1);
  EXPECT_FALSE(reset_res.ok());
  EXPECT_EQ(0, reset_res.return_value_);
  ASSERT_NE(nullptr, reset_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, reset_res.err_->getErrorCode());
}

TEST_F(IoHandleImplTest, ResetCloseDrainsPendingDataBeforeConnectionResetOnRecv) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"}});

  Buffer::OwnedImpl buf_to_write("hello world");
  ASSERT_TRUE(io_handle_peer_->write(buf_to_write).ok());
  io_handle_peer_->setAbortiveClose();
  io_handle_peer_->close();

  auto peek_res = io_handle_->recv(buf_.data(), 5, MSG_PEEK);
  EXPECT_TRUE(peek_res.ok());
  EXPECT_EQ(5, peek_res.return_value_);
  EXPECT_EQ("hello", absl::string_view(buf_.data(), 5));

  auto first_res = io_handle_->recv(buf_.data(), 5, 0);
  EXPECT_TRUE(first_res.ok());
  EXPECT_EQ(5, first_res.return_value_);
  EXPECT_EQ("hello", absl::string_view(buf_.data(), 5));

  auto second_res = io_handle_->recv(buf_.data(), buf_.size(), 0);
  EXPECT_TRUE(second_res.ok());
  EXPECT_EQ(6, second_res.return_value_);
  EXPECT_EQ(" world", absl::string_view(buf_.data(), 6));

  auto reset_res = io_handle_->recv(buf_.data(), buf_.size(), 0);
  EXPECT_FALSE(reset_res.ok());
  EXPECT_EQ(0, reset_res.return_value_);
  ASSERT_NE(nullptr, reset_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, reset_res.err_->getErrorCode());
}

TEST_F(IoHandleImplTest, ResetCloseAfterShutdownWriteDrainsPendingDataBeforeConnectionReset) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"}});

  io_handle_->shutdown(ENVOY_SHUT_WR);
  Buffer::OwnedImpl buf_to_write("response");
  ASSERT_TRUE(io_handle_peer_->write(buf_to_write).ok());
  io_handle_peer_->setAbortiveClose();
  io_handle_peer_->close();

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(read_res.ok());
  EXPECT_EQ(8, read_res.return_value_);
  EXPECT_EQ("response", read_buf.toString());

  auto reset_res = io_handle_->read(read_buf, 1024);
  EXPECT_FALSE(reset_res.ok());
  EXPECT_EQ(0, reset_res.return_value_);
  ASSERT_NE(nullptr, reset_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, reset_res.err_->getErrorCode());
}

TEST_F(IoHandleImplTest, ResetCloseReturnsConnectionResetImmediatelyWhenDrainGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"},
       {"envoy.reloadable_features.user_space_socket_read_pending_data_before_rst", "false"}});

  Buffer::OwnedImpl buf_to_write("hello world");
  ASSERT_TRUE(io_handle_peer_->write(buf_to_write).ok());
  io_handle_peer_->setAbortiveClose();
  io_handle_peer_->close();

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_FALSE(read_res.ok());
  EXPECT_EQ(0, read_res.return_value_);
  EXPECT_EQ(0, read_buf.length());
  ASSERT_NE(nullptr, read_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, read_res.err_->getErrorCode());

  auto [guard, slice] = allocateOneSlice(1024);
  auto readv_res = io_handle_->readv(1024, &slice, 1);
  EXPECT_FALSE(readv_res.ok());
  EXPECT_EQ(0, readv_res.return_value_);
  ASSERT_NE(nullptr, readv_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, readv_res.err_->getErrorCode());

  auto peek_res = io_handle_->recv(buf_.data(), buf_.size(), MSG_PEEK);
  EXPECT_FALSE(peek_res.ok());
  EXPECT_EQ(0, peek_res.return_value_);
  ASSERT_NE(nullptr, peek_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, peek_res.err_->getErrorCode());

  auto recv_res = io_handle_->recv(buf_.data(), buf_.size(), 0);
  EXPECT_FALSE(recv_res.ok());
  EXPECT_EQ(0, recv_res.return_value_);
  ASSERT_NE(nullptr, recv_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, recv_res.err_->getErrorCode());
}

// A (io_handle_) calls write(), then B (io_handle_peer_) calls close() without reading the data.
// B sends an RST to A; because B never sent FIN, A's subsequent read()/readv()/recv() and
// write()/writev() calls all return ECONNRESET.
TEST_F(IoHandleImplTest, CloseWithUnreadDataEmitsConnectionResetGuardEnabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "true"}});

  Buffer::OwnedImpl buf_to_write("hello");
  auto write_res = io_handle_->write(buf_to_write);
  EXPECT_TRUE(write_res.ok());
  EXPECT_EQ(5, write_res.return_value_);

  // Peer closes without reading the buffered data.
  io_handle_peer_->close();
  EXPECT_FALSE(io_handle_peer_->isOpen());
  EXPECT_TRUE(io_handle_->isOpen());

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_FALSE(read_res.ok());
  EXPECT_EQ(0, read_res.return_value_);
  ASSERT_NE(nullptr, read_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, read_res.err_->getErrorCode());

  auto [guard, slice] = allocateOneSlice(1024);
  auto readv_res = io_handle_->readv(1024, &slice, 1);
  EXPECT_FALSE(readv_res.ok());
  EXPECT_EQ(0, readv_res.return_value_);
  ASSERT_NE(nullptr, readv_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, readv_res.err_->getErrorCode());

  auto recv_res = io_handle_->recv(buf_.data(), buf_.size(), 0);
  EXPECT_FALSE(recv_res.ok());
  EXPECT_EQ(0, recv_res.return_value_);
  ASSERT_NE(nullptr, recv_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, recv_res.err_->getErrorCode());

  Buffer::OwnedImpl more_data("world");
  auto write_after_reset = io_handle_->write(more_data);
  EXPECT_FALSE(write_after_reset.ok());
  ASSERT_NE(nullptr, write_after_reset.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset,
            write_after_reset.err_->getErrorCode());

  auto writev_after_reset = io_handle_->writev(&slice, 1);
  EXPECT_FALSE(writev_after_reset.ok());
  ASSERT_NE(nullptr, writev_after_reset.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset,
            writev_after_reset.err_->getErrorCode());
}

// A calls write(), then B calls close() without reading while
// user_space_socket_rst_on_unread_data is disabled. B sends a normal EOF instead of RST, so A's
// read() returns EOF (0) and write() returns InvalidArgument.
TEST_F(IoHandleImplTest, CloseWithUnreadDataEmitsEofGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"},
       {"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "false"}});

  Buffer::OwnedImpl buf_to_write("hello");
  auto write_res = io_handle_->write(buf_to_write);
  EXPECT_TRUE(write_res.ok());
  EXPECT_EQ(5, write_res.return_value_);

  // Peer closes without reading the buffered data.
  io_handle_peer_->close();
  EXPECT_FALSE(io_handle_peer_->isOpen());
  EXPECT_TRUE(io_handle_->isOpen());

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(read_res.ok());
  EXPECT_EQ(0, read_res.return_value_);
  EXPECT_EQ(nullptr, read_res.err_);

  Buffer::OwnedImpl more_data("world");
  auto write_after_close = io_handle_->write(more_data);
  EXPECT_FALSE(write_after_close.ok());
  ASSERT_NE(nullptr, write_after_close.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::InvalidArgument,
            write_after_close.err_->getErrorCode());
}

// A calls write(), then B calls close() without reading while
// enable_send_rst_on_user_space_socket is disabled (even with user_space_socket_rst_on_unread_data
// enabled). B sends a normal EOF instead of RST, so A's read() returns EOF (0) and write() returns
// InvalidArgument.
TEST_F(IoHandleImplTest, CloseWithUnreadDataEmitsEofWhenSendRstGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "false"},
       {"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "true"}});

  Buffer::OwnedImpl buf_to_write("hello");
  ASSERT_TRUE(io_handle_->write(buf_to_write).ok());
  io_handle_peer_->close();

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(read_res.ok());
  EXPECT_EQ(0, read_res.return_value_);
  EXPECT_EQ(nullptr, read_res.err_);

  Buffer::OwnedImpl more_data("world");
  auto write_res = io_handle_->write(more_data);
  EXPECT_FALSE(write_res.ok());
  ASSERT_NE(nullptr, write_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::InvalidArgument, write_res.err_->getErrorCode());
}

// A calls write("hello world"), B reads only 5 bytes and calls close() with unread bytes
// remaining. B sends an RST to A, so A's read() returns ECONNRESET.
TEST_F(IoHandleImplTest, CloseWithPartiallyReadDataEmitsConnectionReset) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "true"}});

  Buffer::OwnedImpl buf_to_write("hello world");
  ASSERT_TRUE(io_handle_->write(buf_to_write).ok());

  // Peer reads only part of the data, leaving unread bytes in its receive buffer.
  Buffer::OwnedImpl partial_read_buf;
  auto partial_read_res = io_handle_peer_->read(partial_read_buf, 5);
  EXPECT_TRUE(partial_read_res.ok());
  EXPECT_EQ(5, partial_read_res.return_value_);
  EXPECT_EQ("hello", partial_read_buf.toString());

  io_handle_peer_->close();

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_FALSE(read_res.ok());
  ASSERT_NE(nullptr, read_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, read_res.err_->getErrorCode());
}

// A calls write(), B calls recv(MSG_PEEK) (which does not drain its receive buffer) and calls
// close(). Because unread bytes remain, B sends an RST to A and A's read() returns ECONNRESET.
TEST_F(IoHandleImplTest, CloseAfterPeekOnlyEmitsConnectionReset) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "true"}});

  Buffer::OwnedImpl buf_to_write("hello");
  ASSERT_TRUE(io_handle_->write(buf_to_write).ok());

  // Peeking does not drain the receive buffer, so close() still has unread data.
  auto peek_res = io_handle_peer_->recv(buf_.data(), buf_.size(), MSG_PEEK);
  EXPECT_TRUE(peek_res.ok());
  EXPECT_EQ(5, peek_res.return_value_);

  io_handle_peer_->close();

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_FALSE(read_res.ok());
  ASSERT_NE(nullptr, read_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, read_res.err_->getErrorCode());
}

// A calls write(), B drains all buffered bytes with read(), and then B calls close(). Because no
// unread bytes remain, B sends a normal EOF and A's read() returns 0.
TEST_F(IoHandleImplTest, CloseAfterDrainingReadBufferEmitsEof) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "true"}});

  Buffer::OwnedImpl buf_to_write("hello");
  ASSERT_TRUE(io_handle_->write(buf_to_write).ok());

  // Peer drains all data from its receive buffer before closing.
  Buffer::OwnedImpl peer_read_buf;
  auto peer_read_res = io_handle_peer_->read(peer_read_buf, 1024);
  EXPECT_TRUE(peer_read_res.ok());
  EXPECT_EQ(5, peer_read_res.return_value_);
  EXPECT_EQ("hello", peer_read_buf.toString());

  io_handle_peer_->close();

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(read_res.ok());
  EXPECT_EQ(0, read_res.return_value_);
  EXPECT_EQ(nullptr, read_res.err_);
}

// A calls write() (leaving unread data at B), B calls write("early response") and close(). B
// sends an RST to A; A drains the queued response first, and the subsequent read() returns
// ECONNRESET.
TEST_F(IoHandleImplTest, CloseWithUnreadDataDrainsPendingPeerResponseBeforeConnectionReset) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "true"}});

  // Client writes unread request data while peer writes an early response and closes.
  Buffer::OwnedImpl req("unread request");
  ASSERT_TRUE(io_handle_->write(req).ok());
  Buffer::OwnedImpl resp("early response");
  ASSERT_TRUE(io_handle_peer_->write(resp).ok());
  io_handle_peer_->close();

  // Already-queued peer response bytes are drained before surfacing ECONNRESET.
  Buffer::OwnedImpl read_buf;
  auto data_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(data_res.ok());
  EXPECT_EQ(14, data_res.return_value_);
  EXPECT_EQ("early response", read_buf.toString());

  auto reset_res = io_handle_->read(read_buf, 1024);
  EXPECT_FALSE(reset_res.ok());
  ASSERT_NE(nullptr, reset_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, reset_res.err_->getErrorCode());
}

// A calls write(), B calls write("early response") and close() while
// user_space_socket_read_pending_data_before_rst is disabled. Rather than discarding B's queued
// response, B falls back to a normal EOF, so A reads the response and then receives EOF (0).
TEST_F(IoHandleImplTest, CloseWithUnreadDataFallsBackToEofWhenDrainBeforeRstGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.user_space_socket_read_pending_data_before_rst", "false"},
       {"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "true"}});

  // Client writes unread request data while peer writes an early response and closes.
  Buffer::OwnedImpl req("unread request");
  ASSERT_TRUE(io_handle_->write(req).ok());
  Buffer::OwnedImpl resp("early response");
  ASSERT_TRUE(io_handle_peer_->write(resp).ok());
  io_handle_peer_->close();

  // With drain-before-RST disabled, unread-rx close falls back to EOF rather than discarding the
  // queued peer response.
  Buffer::OwnedImpl read_buf;
  auto data_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(data_res.ok());
  EXPECT_EQ(14, data_res.return_value_);
  EXPECT_EQ("early response", read_buf.toString());

  auto eof_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(eof_res.ok());
  EXPECT_EQ(0, eof_res.return_value_);
  EXPECT_EQ(nullptr, eof_res.err_);
}

// B calls write("response") and shutdown(WR), A calls write(), then B calls close() without
// reading A's data. B sends an RST, but because B already sent FIN (A is in CLOSE_WAIT), A drains
// the pre-FIN response and receives EOF on read()/readv()/recv(), while write()/writev() return
// EPIPE.
TEST_F(IoHandleImplTest, CloseWithUnreadDataAfterShutdownWriteEmitsEofOnReadAndBrokenPipeOnWrite) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "true"}});

  // Peer writes response and half-closes its write side (moving io_handle_ into CLOSE_WAIT /
  // SOCK_DONE), then receives data it does not read before closing.
  Buffer::OwnedImpl resp("response");
  ASSERT_TRUE(io_handle_peer_->write(resp).ok());
  EXPECT_EQ(0, io_handle_peer_->shutdown(ENVOY_SHUT_WR).return_value_);
  Buffer::OwnedImpl buf_to_write("hello");
  ASSERT_TRUE(io_handle_->write(buf_to_write).ok());

  io_handle_peer_->close();

  // In CLOSE_WAIT, read() drains pre-FIN bytes and returns clean EOF (never ECONNRESET).
  Buffer::OwnedImpl read_buf;
  auto data_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(data_res.ok());
  EXPECT_EQ(8, data_res.return_value_);
  EXPECT_EQ("response", read_buf.toString());

  auto eof_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(eof_res.ok());
  EXPECT_EQ(0, eof_res.return_value_);
  EXPECT_EQ(nullptr, eof_res.err_);

  auto [guard, slice] = allocateOneSlice(1024);
  auto readv_eof = io_handle_->readv(1024, &slice, 1);
  EXPECT_TRUE(readv_eof.ok());
  EXPECT_EQ(0, readv_eof.return_value_);
  EXPECT_EQ(nullptr, readv_eof.err_);

  auto recv_eof = io_handle_->recv(buf_.data(), buf_.size(), 0);
  EXPECT_TRUE(recv_eof.ok());
  EXPECT_EQ(0, recv_eof.return_value_);
  EXPECT_EQ(nullptr, recv_eof.err_);

  // Writing to the closed peer in CLOSE_WAIT returns EPIPE (BrokenPipe), not ECONNRESET.
  Buffer::OwnedImpl more_data("world");
  auto write_res = io_handle_->write(more_data);
  EXPECT_FALSE(write_res.ok());
  ASSERT_NE(nullptr, write_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::BrokenPipe, write_res.err_->getErrorCode());

  auto writev_res = io_handle_->writev(&slice, 1);
  EXPECT_FALSE(writev_res.ok());
  ASSERT_NE(nullptr, writev_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::BrokenPipe, writev_res.err_->getErrorCode());
}

// B calls setAbortiveClose() and close() without having sent FIN. A receives an RST, so A's
// subsequent write()/writev() calls return ECONNRESET.
TEST_F(IoHandleImplTest, ResetCloseWriteReturnsConnectionReset) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"}});

  io_handle_peer_->setAbortiveClose();
  io_handle_peer_->close();

  Buffer::OwnedImpl buf_to_write("hello");
  auto write_res = io_handle_->write(buf_to_write);
  EXPECT_FALSE(write_res.ok());
  ASSERT_NE(nullptr, write_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, write_res.err_->getErrorCode());

  auto [guard, slice] = allocateOneSlice(1024);
  auto writev_res = io_handle_->writev(&slice, 1);
  EXPECT_FALSE(writev_res.ok());
  ASSERT_NE(nullptr, writev_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, writev_res.err_->getErrorCode());
}

// B calls shutdown(WR), then calls setAbortiveClose() and close(). B sends an RST after FIN (A is
// in CLOSE_WAIT), so A's read() returns EOF (0) while A's write() returns EPIPE.
TEST_F(IoHandleImplTest, ResetCloseAfterPeerShutdownWriteEmitsEofOnReadAndBrokenPipeOnWrite) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"}});

  EXPECT_EQ(0, io_handle_peer_->shutdown(ENVOY_SHUT_WR).return_value_);
  io_handle_peer_->setAbortiveClose();
  io_handle_peer_->close();

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_TRUE(read_res.ok());
  EXPECT_EQ(0, read_res.return_value_);
  EXPECT_EQ(nullptr, read_res.err_);

  Buffer::OwnedImpl buf_to_write("hello");
  auto write_res = io_handle_->write(buf_to_write);
  EXPECT_FALSE(write_res.ok());
  ASSERT_NE(nullptr, write_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::BrokenPipe, write_res.err_->getErrorCode());
}

// B calls setAbortiveClose() and close() while user_space_socket_rst_on_unread_data is disabled.
// A's read() still returns ECONNRESET, while write()/writev() retain the prior InvalidArgument
// behavior for full rollback.
TEST_F(IoHandleImplTest, ResetCloseWriteReturnsInvalidArgumentGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"},
       {"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "false"}});

  io_handle_peer_->setAbortiveClose();
  io_handle_peer_->close();

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_FALSE(read_res.ok());
  ASSERT_NE(nullptr, read_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, read_res.err_->getErrorCode());

  Buffer::OwnedImpl buf_to_write("hello");
  auto write_res = io_handle_->write(buf_to_write);
  EXPECT_FALSE(write_res.ok());
  ASSERT_NE(nullptr, write_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::InvalidArgument, write_res.err_->getErrorCode());

  auto [guard, slice] = allocateOneSlice(1024);
  auto writev_res = io_handle_->writev(&slice, 1);
  EXPECT_FALSE(writev_res.ok());
  ASSERT_NE(nullptr, writev_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::InvalidArgument, writev_res.err_->getErrorCode());
}

// B calls shutdown(WR), setAbortiveClose(), and close() while user_space_socket_rst_on_unread_data
// is disabled. A's read() returns ECONNRESET and write() returns InvalidArgument (prior behavior).
TEST_F(IoHandleImplTest, ResetCloseAfterPeerShutdownWriteEmitsResetGuardDisabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.enable_send_rst_on_user_space_socket", "true"},
       {"envoy.reloadable_features.user_space_socket_rst_on_unread_data", "false"}});

  EXPECT_EQ(0, io_handle_peer_->shutdown(ENVOY_SHUT_WR).return_value_);
  io_handle_peer_->setAbortiveClose();
  io_handle_peer_->close();

  Buffer::OwnedImpl read_buf;
  auto read_res = io_handle_->read(read_buf, 1024);
  EXPECT_FALSE(read_res.ok());
  ASSERT_NE(nullptr, read_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::ConnectionReset, read_res.err_->getErrorCode());

  Buffer::OwnedImpl buf_to_write("hello");
  auto write_res = io_handle_->write(buf_to_write);
  EXPECT_FALSE(write_res.ok());
  ASSERT_NE(nullptr, write_res.err_);
  EXPECT_EQ(Network::IoSocketError::IoErrorCode::InvalidArgument, write_res.err_->getErrorCode());
}
} // namespace
} // namespace UserSpace
} // namespace IoSocket
} // namespace Extensions
} // namespace Envoy
