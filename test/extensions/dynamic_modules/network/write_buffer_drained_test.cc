#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "source/common/buffer/buffer_impl.h"
#include "source/common/buffer/watermark_buffer.h"
#include "source/common/network/connection_impl.h"
#include "source/common/network/listen_socket_impl.h"
#include "source/common/stats/isolated_store_impl.h"
#include "source/common/stream_info/stream_info_impl.h"
#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/filters/network/dynamic_modules/filter.h"

#include "test/extensions/dynamic_modules/util.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/upstream/cluster_manager.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace Extensions {
namespace DynamicModules {
namespace NetworkFilters {
namespace {

using testing::_;
using testing::AnyNumber;
using testing::DoAll;
using testing::Invoke;
using testing::NiceMock;
using testing::Return;
using testing::SaveArg;

size_t g_drained_events = 0;
// The drained events the module had seen when its read hook returned.
size_t g_drained_events_seen_in_read = 0;

void onDrained(envoy_dynamic_module_type_network_filter_envoy_ptr,
               envoy_dynamic_module_type_network_filter_module_ptr) {
  ++g_drained_events;
}

// Writes a reply from inside the read hook, as a module answering a request does.
envoy_dynamic_module_type_on_network_filter_data_status
onReadThatWrites(envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
                 envoy_dynamic_module_type_network_filter_module_ptr, size_t, bool) {
  Buffer::OwnedImpl reply("reply");
  static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr)->write(reply, false);
  g_drained_events_seen_in_read = g_drained_events;
  return envoy_dynamic_module_type_on_network_filter_data_status_Continue;
}

// Writes from inside its first drained event, as a module sending its next message does.
void onDrainedThatWrites(envoy_dynamic_module_type_network_filter_envoy_ptr filter_envoy_ptr,
                         envoy_dynamic_module_type_network_filter_module_ptr) {
  if (++g_drained_events == 1) {
    Buffer::OwnedImpl next("next");
    static_cast<DynamicModuleNetworkFilter*>(filter_envoy_ptr)->write(next, false);
  }
}

// A dynamic module network filter on a real ConnectionImpl. The transport socket and the
// dispatcher are mocks, as in MockTransportConnectionImplTest, so each test drives the writes,
// reads and closes itself, and the dispatcher queues the posted deliveries until the test runs
// them.
class WriteBufferDrainedConnectionTest : public Event::TestUsingSimulatedTime,
                                         public testing::Test {
public:
  WriteBufferDrainedConnectionTest()
      : stream_info_(dispatcher_.timeSource(), nullptr,
                     StreamInfo::FilterState::LifeSpan::Connection) {}

  ~WriteBufferDrainedConnectionTest() override {
    if (connection_ != nullptr) {
      connection_->close(Network::ConnectionCloseType::NoFlush);
    }
  }

  void SetUp() override {
    auto dynamic_module = newDynamicModule(testSharedObjectPath("network_no_op", "c"), false);
    ASSERT_TRUE(dynamic_module.ok());
    auto config = newDynamicModuleNetworkFilterConfig(
        "test_filter", "", DefaultMetricsNamespace, std::move(dynamic_module.value()),
        cluster_manager_, *stats_.rootScope(), main_thread_dispatcher_);
    ASSERT_TRUE(config.ok());
    config_ = config.value();
    config_->on_network_filter_write_buffer_drained_ = onDrained;
    g_drained_events = 0;
    g_drained_events_seen_in_read = 0;

    EXPECT_CALL(dispatcher_, isThreadSafe()).WillRepeatedly(Return(true));
    EXPECT_CALL(dispatcher_.buffer_factory_, createBuffer_(_, _, _))
        .WillRepeatedly(
            Invoke([](absl::AnyInvocable<void()> below_low, absl::AnyInvocable<void()> above_high,
                      absl::AnyInvocable<void()> above_overflow) -> Buffer::Instance* {
              return new Buffer::WatermarkBuffer(std::move(below_low), std::move(above_high),
                                                 std::move(above_overflow));
            }));
    file_event_ = new NiceMock<Event::MockFileEvent>;
    EXPECT_CALL(dispatcher_, createFileEvent_(0, _, _, _))
        .WillOnce(DoAll(SaveArg<1>(&file_ready_cb_), Return(file_event_)));
    transport_socket_ = new NiceMock<Network::MockTransportSocket>;
    ON_CALL(*transport_socket_, canFlushClose()).WillByDefault(Return(true));
    Network::IoHandlePtr io_handle = std::make_unique<Network::Test::IoSocketHandlePlatformImpl>(0);
    connection_ = std::make_unique<Network::ConnectionImpl>(
        dispatcher_,
        std::make_unique<Network::ConnectionSocketImpl>(std::move(io_handle), nullptr, nullptr),
        Network::TransportSocketPtr(transport_socket_), stream_info_, true);
    EXPECT_CALL(dispatcher_, pushTrackedObject(_)).Times(AnyNumber());
    EXPECT_CALL(dispatcher_, popTrackedObject(_)).Times(AnyNumber());
    EXPECT_CALL(dispatcher_, post(_)).WillRepeatedly([this](Event::PostCb cb) {
      posted_.push_back(std::move(cb));
    });

    filter_ = std::make_shared<DynamicModuleNetworkFilter>(config_);
    connection_->addFilter(filter_);
    connection_->initializeReadFilters();
    ASSERT_TRUE(envoy_dynamic_module_callback_network_filter_enable_write_buffer_drained_events(
        filter_.get()));
  }

  // Runs the posted deliveries, as the dispatcher does once the current call stack has returned.
  void runPosted() {
    std::vector<Event::PostCb> posted = std::move(posted_);
    posted_.clear();
    for (Event::PostCb& callback : posted) {
      callback();
    }
  }

  // Writes data that the transport socket takes in full on the next write event, and runs it.
  void writeAndFlush(absl::string_view data) {
    Buffer::OwnedImpl buffer(data);
    connection_->write(buffer, false);
    EXPECT_CALL(*transport_socket_, doWrite(_, _)).WillOnce(Invoke(simulateSuccessfulWrite));
    EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  }

  // Writes data that stays in the connection's write buffer until the next write event.
  void writeWithoutFlush(absl::string_view data) {
    Buffer::OwnedImpl buffer(data);
    connection_->write(buffer, false);
  }

  static Network::IoResult simulateSuccessfulWrite(Buffer::Instance& buffer, bool) {
    const uint64_t size = buffer.length();
    buffer.drain(size);
    return {Network::PostIoAction::KeepOpen, size, false};
  }

  Stats::IsolatedStoreImpl stats_;
  NiceMock<Upstream::MockClusterManager> cluster_manager_;
  NiceMock<Event::MockDispatcher> main_thread_dispatcher_;
  Event::MockDispatcher dispatcher_{"worker_0"};
  StreamInfo::StreamInfoImpl stream_info_;
  DynamicModuleNetworkFilterConfigSharedPtr config_;
  std::shared_ptr<DynamicModuleNetworkFilter> filter_;
  std::unique_ptr<Network::ConnectionImpl> connection_;
  Network::MockTransportSocket* transport_socket_{};
  Event::MockFileEvent* file_event_{};
  Event::FileReadyCb file_ready_cb_;
  std::vector<Event::PostCb> posted_;
};

TEST_F(WriteBufferDrainedConnectionTest, DeliveredAfterTheWriteThatEmptiesTheBuffer) {
  writeAndFlush("abc");
  EXPECT_EQ(0u, g_drained_events);
  ASSERT_EQ(1u, posted_.size());
  runPosted();
  EXPECT_EQ(1u, g_drained_events);
}

// The reply written from the read hook is flushed at once, inside the hook, so its event arrives
// only after the hook returns.
TEST_F(WriteBufferDrainedConnectionTest, AFlushInsideTheReadHookIsDeliveredAfterItReturns) {
  config_->on_network_filter_read_ = onReadThatWrites;
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Write))
      .WillOnce(Invoke(file_ready_cb_))
      .WillRepeatedly(Return());
  EXPECT_CALL(*transport_socket_, doWrite(_, _)).WillOnce(Invoke(simulateSuccessfulWrite));
  EXPECT_CALL(*transport_socket_, doRead(_)).WillOnce(Invoke([](Buffer::Instance& buffer) {
    buffer.add("query");
    return Network::IoResult{Network::PostIoAction::KeepOpen, 5, false};
  }));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));

  EXPECT_EQ(0u, g_drained_events_seen_in_read);
  EXPECT_EQ(0u, g_drained_events);
  ASSERT_EQ(1u, posted_.size());
  runPosted();
  EXPECT_EQ(1u, g_drained_events);
}

// The event's own write is flushed at once, inside the event. The delivery that is running no
// longer counts as pending, so that drain posts the next event.
TEST_F(WriteBufferDrainedConnectionTest, ADrainInsideTheEventPostsTheNextOne) {
  config_->on_network_filter_write_buffer_drained_ = onDrainedThatWrites;
  writeAndFlush("abc");
  ASSERT_EQ(1u, posted_.size());
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Write))
      .WillOnce(Invoke(file_ready_cb_))
      .WillRepeatedly(Return());
  EXPECT_CALL(*transport_socket_, doWrite(_, _)).WillOnce(Invoke(simulateSuccessfulWrite));
  runPosted();
  EXPECT_EQ(1u, g_drained_events);
  ASSERT_EQ(1u, posted_.size());
  runPosted();
  EXPECT_EQ(2u, g_drained_events);
}

TEST_F(WriteBufferDrainedConnectionTest, WritesBeforeTheDeliveryShareOneEvent) {
  writeAndFlush("abc");
  writeAndFlush("def");
  ASSERT_EQ(1u, posted_.size());
  runPosted();
  EXPECT_EQ(1u, g_drained_events);
}

TEST_F(WriteBufferDrainedConnectionTest, BytesWrittenBeforeTheDeliveryHoldItBack) {
  writeAndFlush("abc");
  writeWithoutFlush("def");
  runPosted();
  EXPECT_EQ(0u, g_drained_events);

  // The write that empties the buffer again posts a new delivery.
  EXPECT_CALL(*transport_socket_, doWrite(_, _)).WillOnce(Invoke(simulateSuccessfulWrite));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  ASSERT_EQ(1u, posted_.size());
  runPosted();
  EXPECT_EQ(1u, g_drained_events);
}

TEST_F(WriteBufferDrainedConnectionTest, NotDeliveredDuringOrAfterAFlushWriteClose) {
  writeAndFlush("abc");
  writeWithoutFlush("def");
  connection_->close(Network::ConnectionCloseType::FlushWrite);
  EXPECT_EQ(Network::Connection::State::Closing, connection_->state());
  runPosted();
  EXPECT_EQ(0u, g_drained_events);

  // The flush that empties the buffer closes the connection and posts nothing.
  EXPECT_CALL(*transport_socket_, doWrite(_, _)).WillOnce(Invoke(simulateSuccessfulWrite));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(Network::Connection::State::Closed, connection_->state());
  EXPECT_TRUE(posted_.empty());
  EXPECT_EQ(0u, g_drained_events);
}

TEST_F(WriteBufferDrainedConnectionTest, NotDeliveredWhileAFlushWriteAndDelayCloseWaits) {
  connection_->setDelayedCloseTimeout(std::chrono::milliseconds(100));
  writeAndFlush("abc");
  connection_->close(Network::ConnectionCloseType::FlushWriteAndDelay);
  // Nothing was left to write, so the connection waits out the delay with an empty buffer.
  EXPECT_EQ(Network::Connection::State::Closing, connection_->state());
  EXPECT_EQ(std::optional<uint64_t>(0), connection_->writeBufferLength());
  ASSERT_EQ(1u, posted_.size());
  runPosted();
  EXPECT_EQ(0u, g_drained_events);
}

TEST_F(WriteBufferDrainedConnectionTest, NotDeliveredAfterANoFlushClose) {
  writeAndFlush("abc");
  writeWithoutFlush("def");
  // A NoFlush close writes what it can straight to the transport socket, then closes.
  EXPECT_CALL(*transport_socket_, doWrite(_, true)).WillOnce(Invoke(simulateSuccessfulWrite));
  connection_->close(Network::ConnectionCloseType::NoFlush);
  EXPECT_EQ(Network::Connection::State::Closed, connection_->state());
  ASSERT_EQ(1u, posted_.size());
  runPosted();
  EXPECT_EQ(0u, g_drained_events);
}

TEST_F(WriteBufferDrainedConnectionTest, NotDeliveredAfterThePeerResets) {
  writeAndFlush("abc");
  writeWithoutFlush("def");
  EXPECT_CALL(*transport_socket_, doWrite(_, _))
      .WillOnce([](Buffer::Instance& buffer, bool end_stream) {
        Network::IoResult result = simulateSuccessfulWrite(buffer, end_stream);
        result.err_code_ = Api::IoError::IoErrorCode::ConnectionReset;
        return result;
      });
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(Network::Connection::State::Closed, connection_->state());
  ASSERT_EQ(1u, posted_.size());
  runPosted();
  EXPECT_EQ(0u, g_drained_events);
}

TEST_F(WriteBufferDrainedConnectionTest, NotDeliveredAfterTheTransportSocketCloses) {
  writeAndFlush("abc");
  writeWithoutFlush("def");
  EXPECT_CALL(*transport_socket_, doWrite(_, _)).WillOnce([](Buffer::Instance& buffer, bool) {
    const uint64_t size = buffer.length();
    buffer.drain(size);
    return Network::IoResult{Network::PostIoAction::Close, size, false};
  });
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(Network::Connection::State::Closed, connection_->state());
  ASSERT_EQ(1u, posted_.size());
  runPosted();
  EXPECT_EQ(0u, g_drained_events);
}

// Both sides have half-closed, but the end of stream is still waiting for a write event, so the
// connection is open with an empty buffer when the delivery runs.
TEST_F(WriteBufferDrainedConnectionTest, NotDeliveredOnceBothSidesHalfClose) {
  connection_->enableHalfClose(true);
  writeAndFlush("abc");
  EXPECT_CALL(*transport_socket_, doRead(_))
      .WillOnce(Return(Network::IoResult{Network::PostIoAction::KeepOpen, 0, true}));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  Buffer::OwnedImpl end_of_stream;
  connection_->write(end_of_stream, true);
  EXPECT_EQ(Network::Connection::State::Open, connection_->state());
  EXPECT_EQ(std::optional<uint64_t>(0), connection_->writeBufferLength());
  ASSERT_EQ(1u, posted_.size());
  runPosted();
  EXPECT_EQ(0u, g_drained_events);
}

} // namespace
} // namespace NetworkFilters
} // namespace DynamicModules
} // namespace Extensions
} // namespace Envoy
