#include <chrono>
#include <memory>

#include "source/common/buffer/buffer_impl.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/tcp/mocks.h"

#include "contrib/golang/upstreams/http/tcp/source/upstream_connection_drainer.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::Invoke;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;

namespace Envoy {
namespace Extensions {
namespace Upstreams {
namespace Http {
namespace Tcp {
namespace Golang {
namespace {

class UpstreamConnectionDrainerTest : public testing::Test {
public:
  UpstreamConnectionDrainerTest() {
    auto connection_data =
        std::make_unique<NiceMock<Envoy::Tcp::ConnectionPool::MockConnectionData>>();
    connection_data_ = connection_data.get();
    ON_CALL(*connection_data_, connection()).WillByDefault(ReturnRef(connection_));
    connection_data->release_callback_ = [this]() { released_ = true; };
    connection_data_ptr_ = std::move(connection_data);
  }

  // Expects the drain to register the drainer, which it records, to start its bound and to close
  // the connection once the socket has written what is queued. With close_at_once, the close
  // reports itself before it returns.
  void expectDrain(bool close_at_once = false) {
    EXPECT_CALL(*connection_data_, addUpstreamCallbacks(_))
        .WillOnce(Invoke([this](Envoy::Tcp::ConnectionPool::UpstreamCallbacks& callbacks) {
          drainer_ = &callbacks;
        }));
    drain_timer_ = new NiceMock<Event::MockTimer>(&connection_.dispatcher_);
    EXPECT_CALL(*drain_timer_, enableTimer(UpstreamConnectionDrainer::DrainTimeout, _));
    if (close_at_once) {
      EXPECT_CALL(*drain_timer_, disableTimer());
    }
    EXPECT_CALL(connection_,
                close(Network::ConnectionCloseType::FlushWrite, "golang_bridge_drained"))
        .WillOnce(Invoke([this, close_at_once](Network::ConnectionCloseType, absl::string_view) {
          if (close_at_once) {
            drainer_->onEvent(Network::ConnectionEvent::LocalClose);
          }
        }));
  }

  // Reports the drained connection's close and runs the deletion it schedules.
  void closeDrainedConnection(Network::ConnectionEvent event) {
    EXPECT_CALL(*drain_timer_, disableTimer());
    drainer_->onEvent(event);
    connection_.dispatcher_.clearDeferredDeleteList();
    EXPECT_TRUE(released_);
  }

  NiceMock<Network::MockClientConnection> connection_;
  NiceMock<Envoy::Tcp::ConnectionPool::MockConnectionData>* connection_data_{};
  Envoy::Tcp::ConnectionPool::ConnectionDataPtr connection_data_ptr_;
  Envoy::Tcp::ConnectionPool::UpstreamCallbacks* drainer_{};
  Event::MockTimer* drain_timer_{};
  bool released_{false};
};

// The drainer keeps the connection data, so the pool cannot hand the connection to another request,
// until the connection reports its close.
TEST_F(UpstreamConnectionDrainerTest, HoldsTheConnectionUntilItCloses) {
  expectDrain();
  UpstreamConnectionDrainer::drain(std::move(connection_data_ptr_));
  ASSERT_NE(nullptr, drainer_);
  EXPECT_FALSE(released_);

  // A closing connection reads nothing more, but the pool's interface still needs these.
  Buffer::OwnedImpl reply("reply");
  drainer_->onUpstreamData(reply, false);
  EXPECT_EQ(0U, reply.length());
  drainer_->onAboveWriteBufferHighWatermark();
  drainer_->onBelowWriteBufferLowWatermark();
  drainer_->onEvent(Network::ConnectionEvent::Connected);
  EXPECT_FALSE(released_);

  closeDrainedConnection(Network::ConnectionEvent::RemoteClose);
}

TEST_F(UpstreamConnectionDrainerTest, LocalCloseReleasesTheConnection) {
  expectDrain();
  UpstreamConnectionDrainer::drain(std::move(connection_data_ptr_));
  ASSERT_NE(nullptr, drainer_);
  closeDrainedConnection(Network::ConnectionEvent::LocalClose);
}

// Each write the socket takes during the drain restarts its bound, and the drainer's bytes sent
// callback stays registered while the drainer lives and unregisters once it is gone.
TEST_F(UpstreamConnectionDrainerTest, ProgressRestartsTheBound) {
  expectDrain();
  UpstreamConnectionDrainer::drain(std::move(connection_data_ptr_));
  ASSERT_NE(nullptr, drainer_);
  ASSERT_EQ(1U, connection_.bytes_sent_callbacks_.size());
  Network::Connection::BytesSentCb& progress = connection_.bytes_sent_callbacks_.back();
  EXPECT_CALL(*drain_timer_, enableTimer(UpstreamConnectionDrainer::DrainTimeout, _)).Times(2);
  EXPECT_TRUE(progress(3));
  EXPECT_TRUE(progress(4));
  closeDrainedConnection(Network::ConnectionEvent::LocalClose);
  EXPECT_FALSE(progress(1));
}

// An upstream that takes none of the queued data in time gets a reset, so it never reads the part
// it has as a whole request.
TEST_F(UpstreamConnectionDrainerTest, TimeoutResetsTheConnection) {
  expectDrain();
  UpstreamConnectionDrainer::drain(std::move(connection_data_ptr_));
  ASSERT_NE(nullptr, drainer_);
  EXPECT_CALL(connection_,
              close(Network::ConnectionCloseType::AbortReset, "golang_bridge_drain_timeout"))
      .WillOnce(Return());
  drain_timer_->invokeCallback();
  closeDrainedConnection(Network::ConnectionEvent::LocalClose);
}

// A drain whose close completes before it returns still deletes the drainer once.
TEST_F(UpstreamConnectionDrainerTest, CloseThatCompletesAtOnceDeletesTheDrainer) {
  expectDrain(true);
  UpstreamConnectionDrainer::drain(std::move(connection_data_ptr_));
  ASSERT_NE(nullptr, drainer_);
  connection_.dispatcher_.clearDeferredDeleteList();
  EXPECT_TRUE(released_);
}

} // namespace
} // namespace Golang
} // namespace Tcp
} // namespace Http
} // namespace Upstreams
} // namespace Extensions
} // namespace Envoy
