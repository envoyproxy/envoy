#include <cerrno>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include "envoy/common/platform.h"
#include "envoy/config/core/v3/base.pb.h"
#include "envoy/event/scaled_range_timer_manager.h"
#include "envoy/network/address.h"
#include "envoy/network/listener.h"

#include "source/common/api/os_sys_calls_impl.h"
#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/empty_string.h"
#include "source/common/common/fmt.h"
#include "source/common/common/utility.h"
#include "source/common/event/dispatcher_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/connection_impl.h"
#include "source/common/network/io_socket_handle_impl.h"
#include "source/common/network/listen_socket_impl.h"
#include "source/common/network/raw_buffer_socket.h"
#include "source/common/network/socket_option_impl.h"
#include "source/common/network/tcp_listener_impl.h"
#include "source/common/network/utility.h"
#include "source/common/runtime/runtime_impl.h"
#include "source/common/ssl/ssl.h"

#include "test/common/memory/memory_test_utility.h"
#include "test/mocks/api/mocks.h"
#include "test/mocks/buffer/mocks.h"
#include "test/mocks/event/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/ssl/mocks.h"
#include "test/mocks/stats/mocks.h"
#include "test/test_common/environment.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/printers.h"
#include "test/test_common/simulated_time_system.h"
#include "test/test_common/status_utility.h"
#include "test/test_common/test_runtime.h"
#include "test/test_common/threadsafe_singleton_injector.h"
#include "test/test_common/utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using Envoy::StreamInfo::DetectedCloseType;
using testing::_;
using testing::AnyNumber;
using testing::DoAll;
using testing::ElementsAre;
using testing::EndsWith;
using testing::Eq;
using testing::HasSubstr;
using testing::InSequence;
using testing::Invoke;
using testing::Optional;
using testing::Return;
using testing::SaveArg;
using testing::Sequence;
using testing::StartsWith;
using testing::StrictMock;

namespace Envoy {
namespace Network {
namespace {

class MockInternalListenerManager : public InternalListenerManager {
public:
  MOCK_METHOD(InternalListenerOptRef, findByAddress, (const Address::InstanceConstSharedPtr&), ());
};

TEST(RawBufferSocket, TestBasics) {
  TransportSocketPtr raw_buffer_socket(Network::Test::createRawBufferSocket());
  EXPECT_FALSE(raw_buffer_socket->ssl());
  EXPECT_TRUE(raw_buffer_socket->canFlushClose());
  EXPECT_EQ("", raw_buffer_socket->protocol());
}

TEST(ConnectionImplUtility, updateBufferStats) {
  StrictMock<Stats::MockCounter> counter;
  StrictMock<Stats::MockGauge> gauge;
  uint64_t previous_total = 0;

  InSequence s;
  EXPECT_CALL(counter, add(5));
  EXPECT_CALL(gauge, add(5));
  ConnectionImplUtility::updateBufferStats(5, 5, previous_total, counter, gauge);
  EXPECT_EQ(5UL, previous_total);

  EXPECT_CALL(counter, add(1));
  EXPECT_CALL(gauge, sub(1));
  ConnectionImplUtility::updateBufferStats(1, 4, previous_total, counter, gauge);

  EXPECT_CALL(gauge, sub(4));
  ConnectionImplUtility::updateBufferStats(0, 0, previous_total, counter, gauge);

  EXPECT_CALL(counter, add(3));
  EXPECT_CALL(gauge, add(3));
  ConnectionImplUtility::updateBufferStats(3, 3, previous_total, counter, gauge);
}

TEST(ConnectionImplBaseUtility, addIdToHashKey) {
  uint64_t connection_id = 0x0123456789abcdef;
  std::vector<uint8_t> hash{{0xff, 0xfe, 0xfd, 0xfc}};
  ConnectionImplBase::addIdToHashKey(hash, connection_id);
  ASSERT_EQ(12, hash.size());
  EXPECT_EQ(0xff, hash[0]);
  EXPECT_EQ(0xfe, hash[1]);
  EXPECT_EQ(0xfd, hash[2]);
  EXPECT_EQ(0xfc, hash[3]);
  EXPECT_EQ(0xef, hash[4]);
  EXPECT_EQ(0xcd, hash[5]);
  EXPECT_EQ(0xab, hash[6]);
  EXPECT_EQ(0x89, hash[7]);
  EXPECT_EQ(0x67, hash[8]);
  EXPECT_EQ(0x45, hash[9]);
  EXPECT_EQ(0x23, hash[10]);
  EXPECT_EQ(0x01, hash[11]);
}

class ConnectionImplDeathTest : public testing::TestWithParam<Address::IpVersion> {};
INSTANTIATE_TEST_SUITE_P(IpVersions, ConnectionImplDeathTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(ConnectionImplDeathTest, BadFd) {
  Api::ApiPtr api = Api::createApiForTest();
  Event::DispatcherPtr dispatcher(api->allocateDispatcher("test_thread"));
  IoHandlePtr io_handle = std::make_unique<Network::Test::IoSocketHandlePlatformImpl>();
  StreamInfo::StreamInfoImpl stream_info(dispatcher->timeSource(), nullptr,
                                         StreamInfo::FilterState::LifeSpan::Connection);
  EXPECT_ENVOY_BUG(
      ConnectionImpl(*dispatcher,
                     std::make_unique<ConnectionSocketImpl>(std::move(io_handle), nullptr, nullptr),
                     Network::Test::createRawBufferSocket(), stream_info, false),
      "Client socket failure");
}

class TestClientConnectionImpl : public Network::ClientConnectionImpl {
public:
  using ClientConnectionImpl::ClientConnectionImpl;
  Buffer::Instance& readBuffer() { return *read_buffer_; }
};

class ConnectionImplTestBase {
protected:
  ConnectionImplTestBase()
      : api_(Api::createApiForTest(time_system_)),
        stream_info_(time_system_, nullptr, StreamInfo::FilterState::LifeSpan::Connection) {}

  virtual ~ConnectionImplTestBase() {
    EXPECT_TRUE(timer_destroyed_ || timer_ == nullptr);
    if (!timer_destroyed_) {
      delete timer_;
    }
  }

  virtual TransportSocketPtr createTransportSocket() {
    return Network::Test::createRawBufferSocket();
  }

  void setUpBasicConnectionWithAddress(const Address::InstanceConstSharedPtr& address) {
    if (dispatcher_ == nullptr) {
      dispatcher_ = api_->allocateDispatcher("test_thread");
    }
    socket_ = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(address);
    NiceMock<Network::MockListenerConfig> listener_config;
    Server::ThreadLocalOverloadStateOptRef overload_state;
    listener_ = std::make_unique<Network::TcpListenerImpl>(
        *dispatcher_, api_->randomGenerator(), runtime_, socket_, listener_callbacks_,
        listener_config.bindToPort(), listener_config.ignoreGlobalConnLimit(),
        listener_config.shouldBypassOverloadManager(),
        listener_config.maxConnectionsToAcceptPerSocketEvent(), overload_state);
    client_connection_ = std::make_unique<Network::TestClientConnectionImpl>(
        *dispatcher_, socket_->connectionInfoProvider().localAddress(), source_address_,
        createTransportSocket(), socket_options_, transport_socket_options_);
    client_connection_->addConnectionCallbacks(client_callbacks_);
    EXPECT_EQ(nullptr, client_connection_->ssl());
    const Network::ClientConnection& const_connection = *client_connection_;
    EXPECT_EQ(nullptr, const_connection.ssl());
    EXPECT_FALSE(client_connection_->connectionInfoProvider().localAddressRestored());
  }

  void connect() {
    int expected_callbacks = 2;
    client_connection_->connect();
    read_filter_ = std::make_shared<NiceMock<MockReadFilter>>();
    write_filter_ = std::make_shared<NiceMock<MockWriteFilter>>();
    EXPECT_CALL(listener_callbacks_, onAccept_(_))
        .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
          server_connection_ = dispatcher_->createServerConnection(
              std::move(socket), Network::Test::createRawBufferSocket(), stream_info_);
          server_connection_->addConnectionCallbacks(server_callbacks_);
          server_connection_->addReadFilter(read_filter_);
          server_connection_->addWriteFilter(write_filter_);

          expected_callbacks--;
          if (expected_callbacks == 0) {
            dispatcher_->exit();
          }
        });
    EXPECT_CALL(listener_callbacks_, recordConnectionsAcceptedOnSocketEvent(_));
    EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::Connected)).WillOnce([&]() -> void {
      expected_callbacks--;
      if (expected_callbacks == 0) {
        dispatcher_->exit();
      }
    });
    dispatcher_->run(Event::Dispatcher::RunType::Block);
  }

  void disconnect(bool wait_for_remote_close) {
    if (client_write_buffer_) {
      EXPECT_CALL(*client_write_buffer_, drain(_))
          .Times(AnyNumber())
          .WillRepeatedly([&](uint64_t size) -> void { client_write_buffer_->baseDrain(size); });
    }
    EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::LocalClose));
    client_connection_->close(ConnectionCloseType::NoFlush);
    if (wait_for_remote_close) {
      EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
        dispatcher_->exit();
      });
      dispatcher_->run(Event::Dispatcher::RunType::Block);
    } else {
      dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
    }
  }

  void useMockBuffer() {
    // This needs to be called before the dispatcher is created.
    ASSERT(dispatcher_.get() == nullptr);

    MockBufferFactory* factory = new StrictMock<MockBufferFactory>;
    dispatcher_ = api_->allocateDispatcher("test_thread", Buffer::WatermarkFactoryPtr{factory});
    // The first call to create a client session will get a MockBuffer.
    // Other calls for server sessions will by default get a normal OwnedImpl.
    EXPECT_CALL(*factory, createBuffer_(_, _, _))
        .Times(AnyNumber())
        .WillOnce([&](absl::AnyInvocable<void()> below_low, absl::AnyInvocable<void()> above_high,
                      absl::AnyInvocable<void()> above_overflow) -> Buffer::Instance* {
          client_write_buffer_ = new MockWatermarkBuffer(
              std::move(below_low), std::move(above_high), std::move(above_overflow));
          return client_write_buffer_;
        })
        .WillRepeatedly([](absl::AnyInvocable<void()> below_low,
                           absl::AnyInvocable<void()> above_high,
                           absl::AnyInvocable<void()> above_overflow) -> Buffer::Instance* {
          return new Buffer::WatermarkBuffer(std::move(below_low), std::move(above_high),
                                             std::move(above_overflow));
        });
  }

protected:
  struct ConnectionMocks {
    std::unique_ptr<NiceMock<Event::MockDispatcher>> dispatcher_;
    Event::MockTimer* timer_;
    std::unique_ptr<NiceMock<MockTransportSocket>> transport_socket_;
    NiceMock<Event::MockFileEvent>* file_event_;
    Event::FileReadyCb* file_ready_cb_;
  };

  ConnectionMocks createConnectionMocks(bool create_timer = true) {
    auto dispatcher = std::make_unique<NiceMock<Event::MockDispatcher>>();
    EXPECT_CALL(dispatcher->buffer_factory_, createBuffer_(_, _, _))
        .WillRepeatedly([](absl::AnyInvocable<void()> below_low,
                           absl::AnyInvocable<void()> above_high,
                           absl::AnyInvocable<void()> above_overflow) -> Buffer::Instance* {
          // ConnectionImpl calls Envoy::MockBufferFactory::create(), which calls
          // createBuffer_() and wraps the returned raw pointer below with a unique_ptr.
          return new Buffer::WatermarkBuffer(std::move(below_low), std::move(above_high),
                                             std::move(above_overflow));
        });

    if (create_timer) {
      // This timer will be returned (transferring ownership) to the ConnectionImpl when
      // createTimer() is called to allocate the delayed close timer.
      timer_ = new Event::MockTimer(dispatcher.get());
      timer_->timer_destroyed_ = &timer_destroyed_;
    }

    NiceMock<Event::MockFileEvent>* file_event = new NiceMock<Event::MockFileEvent>;
    EXPECT_CALL(*dispatcher, createFileEvent_(0, _, _, _))
        .WillOnce(DoAll(SaveArg<1>(&file_ready_cb_), Return(file_event)));

    auto transport_socket = std::make_unique<NiceMock<MockTransportSocket>>();
    EXPECT_CALL(*transport_socket, canFlushClose()).WillRepeatedly(Return(true));

    return ConnectionMocks{std::move(dispatcher), timer_, std::move(transport_socket), file_event,
                           &file_ready_cb_};
  }
  Network::TestClientConnectionImpl* testClientConnection() const {
    return dynamic_cast<Network::TestClientConnectionImpl*>(client_connection_.get());
  }

  Event::MockTimer* timer_{nullptr};
  bool timer_destroyed_{false};
  Event::FileReadyCb file_ready_cb_;
  Event::SimulatedTimeSystem time_system_;
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  std::shared_ptr<Network::TcpListenSocket> socket_{nullptr};
  Network::MockTcpListenerCallbacks listener_callbacks_;
  NiceMock<Runtime::MockLoader> runtime_;
  Network::ListenerPtr listener_;
  Network::ClientConnectionPtr client_connection_;
  StrictMock<MockConnectionCallbacks> client_callbacks_;
  Network::ServerConnectionPtr server_connection_;
  StrictMock<Network::MockConnectionCallbacks> server_callbacks_;
  std::shared_ptr<MockReadFilter> read_filter_;
  std::shared_ptr<MockWriteFilter> write_filter_;
  MockWatermarkBuffer* client_write_buffer_ = nullptr;
  Address::InstanceConstSharedPtr source_address_;
  Socket::OptionsSharedPtr socket_options_;
  StreamInfo::StreamInfoImpl stream_info_;
  Network::TransportSocketOptionsConstSharedPtr transport_socket_options_ = nullptr;
};

class ConnectionImplTest : public ConnectionImplTestBase,
                           public testing::TestWithParam<Address::IpVersion> {
protected:
  void setUpBasicConnection() {
    setUpBasicConnectionWithAddress(Network::Test::getCanonicalLoopbackAddress(GetParam()));
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, ConnectionImplTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(ConnectionImplTest, UniqueId) {
  setUpBasicConnection();
  disconnect(false);
  uint64_t first_id = client_connection_->id();
  setUpBasicConnection();
  EXPECT_NE(first_id, client_connection_->id());
  disconnect(false);
}

TEST_P(ConnectionImplTest, SetSslConnection) {
  setUpBasicConnection();
  const Ssl::ConnectionInfoConstSharedPtr ssl_info = std::make_shared<Ssl::MockConnectionInfo>();
  client_connection_->connectionInfoSetter().setSslConnection(ssl_info);
  EXPECT_EQ(ssl_info, client_connection_->ssl());
  EXPECT_EQ(ssl_info, client_connection_->connectionInfoProvider().sslConnection());
  disconnect(false);
}

TEST_P(ConnectionImplTest, GetCongestionWindow) {
  setUpBasicConnection();
  connect();

// Congestion window is available on Posix(guarded by TCP_INFO) and Windows(guarded by
// SIO_TCP_INFO).
#if defined(TCP_INFO) || defined(SIO_TCP_INFO)
  EXPECT_GT(client_connection_->congestionWindowInBytes().value(), 500);
  EXPECT_GT(server_connection_->congestionWindowInBytes().value(), 500);
#else
  EXPECT_FALSE(client_connection_->congestionWindowInBytes().has_value());
  EXPECT_FALSE(server_connection_->congestionWindowInBytes().has_value());
#endif

  disconnect(true);
}

TEST_P(ConnectionImplTest, DrainFiresOnDrainOnAllCallbacks) {
  setUpBasicConnection();
  connect();

  StrictMock<MockConnectionCallbacks> cb_a;
  StrictMock<MockConnectionCallbacks> cb_b;
  client_connection_->addConnectionCallbacks(cb_a);
  client_connection_->addConnectionCallbacks(cb_b);

  // client_callbacks_ was registered by setUpBasicConnection(); it also receives onDrain().
  EXPECT_CALL(client_callbacks_, onDrain(_));
  EXPECT_CALL(cb_a, onDrain(_));
  EXPECT_CALL(cb_b, onDrain(_));
  client_connection_->onDrain(Network::ConnectionDrainEvent{});

  client_connection_->removeConnectionCallbacks(cb_a);
  client_connection_->removeConnectionCallbacks(cb_b);
  disconnect(true);
}

TEST_P(ConnectionImplTest, DrainSkipsRemovedCallbacks) {
  setUpBasicConnection();
  connect();

  StrictMock<MockConnectionCallbacks> removed_cb;
  StrictMock<MockConnectionCallbacks> kept_cb;
  client_connection_->addConnectionCallbacks(removed_cb);
  client_connection_->addConnectionCallbacks(kept_cb);
  // removeConnectionCallbacks nulls out the slot without resizing; onDrain() must skip it.
  client_connection_->removeConnectionCallbacks(removed_cb);

  EXPECT_CALL(client_callbacks_, onDrain(_));
  EXPECT_CALL(kept_cb, onDrain(_));
  // removed_cb.onDrain must NOT be invoked (StrictMock catches it).
  client_connection_->onDrain(Network::ConnectionDrainEvent{});

  client_connection_->removeConnectionCallbacks(kept_cb);
  disconnect(true);
}

// A callback registered after the connection has been notified of a drain must be replayed the
// event. The HTTP codec (and wrappers around it) are created lazily on the first byte of data, so
// an idle connection whose listener starts draining registers its drain-aware callbacks after the
// notification and would otherwise never learn of the drain.
TEST_P(ConnectionImplTest, DrainIsReplayedToLateRegisteredCallbacks) {
  setUpBasicConnection();
  connect();

  const MonotonicTime start_time = dispatcher_->timeSource().monotonicTime();
  EXPECT_CALL(client_callbacks_, onDrain(_));
  client_connection_->onDrain(
      Network::ConnectionDrainEvent{start_time, Server::DrainStrategy::Immediate});

  StrictMock<MockConnectionCallbacks> late_cb;
  Network::ConnectionDrainEvent replayed;
  EXPECT_CALL(late_cb, onDrain(_)).WillOnce([&replayed](Network::ConnectionDrainEvent event) {
    replayed = event;
  });
  client_connection_->addConnectionCallbacks(late_cb);
  EXPECT_EQ(start_time, replayed.start_time);
  EXPECT_EQ(Server::DrainStrategy::Immediate, replayed.strategy);

  client_connection_->removeConnectionCallbacks(late_cb);
  disconnect(true);
}

// A callback registered before any drain notification is not replayed anything.
TEST_P(ConnectionImplTest, NoDrainReplayWithoutNotification) {
  setUpBasicConnection();
  connect();

  StrictMock<MockConnectionCallbacks> cb;
  // cb.onDrain must NOT be invoked (StrictMock catches it).
  client_connection_->addConnectionCallbacks(cb);

  client_connection_->removeConnectionCallbacks(cb);
  disconnect(true);
}

// The first drain event wins: a connection that is already draining stays on its original
// timeline, and a later notification is ignored rather than re-notifying callbacks or pushing the
// drain back.
TEST_P(ConnectionImplTest, DrainKeepsFirstEvent) {
  setUpBasicConnection();
  connect();

  const MonotonicTime start_time = dispatcher_->timeSource().monotonicTime();
  EXPECT_CALL(client_callbacks_, onDrain(_));
  client_connection_->onDrain(
      Network::ConnectionDrainEvent{start_time, Server::DrainStrategy::Gradual});
  // A second notification (an InboundOnly -> All drain escalation, or a filter chain drain
  // following a server drain) is dropped, even though it is more aggressive.
  client_connection_->onDrain(Network::ConnectionDrainEvent{start_time + std::chrono::seconds(30),
                                                            Server::DrainStrategy::Immediate});

  StrictMock<MockConnectionCallbacks> late_cb;
  Network::ConnectionDrainEvent replayed;
  EXPECT_CALL(late_cb, onDrain(_)).WillOnce([&replayed](Network::ConnectionDrainEvent event) {
    replayed = event;
  });
  client_connection_->addConnectionCallbacks(late_cb);
  EXPECT_EQ(start_time, replayed.start_time);
  EXPECT_EQ(Server::DrainStrategy::Gradual, replayed.strategy);

  client_connection_->removeConnectionCallbacks(late_cb);
  disconnect(true);
}

TEST_P(ConnectionImplTest, CloseDuringConnectCallback) {
  setUpBasicConnection();

  Buffer::OwnedImpl buffer("hello world");
  client_connection_->write(buffer, false);
  client_connection_->connect();
  EXPECT_TRUE(client_connection_->connecting());

  StrictMock<MockConnectionCallbacks> added_and_removed_callbacks;
  // Make sure removed callbacks don't get events.
  client_connection_->addConnectionCallbacks(added_and_removed_callbacks);
  client_connection_->removeConnectionCallbacks(added_and_removed_callbacks);

  // Make sure later callbacks don't receive a connected event if an earlier callback closed
  // the connection during its callback.
  StrictMock<MockConnectionCallbacks> later_callbacks;
  client_connection_->addConnectionCallbacks(later_callbacks);

  std::shared_ptr<MockReadFilter> add_and_remove_filter =
      std::make_shared<StrictMock<MockReadFilter>>();

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::Connected)).WillOnce([&]() -> void {
    client_connection_->close(ConnectionCloseType::NoFlush);
  });
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::LocalClose));
  EXPECT_CALL(later_callbacks, onEvent(ConnectionEvent::LocalClose));

  read_filter_ = std::make_shared<NiceMock<MockReadFilter>>();

  EXPECT_CALL(listener_callbacks_, onAccept_(_))
      .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
        server_connection_ = dispatcher_->createServerConnection(
            std::move(socket), Network::Test::createRawBufferSocket(), stream_info_);
        server_connection_->addConnectionCallbacks(server_callbacks_);
        server_connection_->addReadFilter(read_filter_);
        server_connection_->addReadFilter(add_and_remove_filter);
        server_connection_->removeReadFilter(add_and_remove_filter);
      });
  EXPECT_CALL(listener_callbacks_, recordConnectionsAcceptedOnSocketEvent(_));

  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });

  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

TEST_P(ConnectionImplTest, UnregisterRegisterDuringConnectCallback) {
  setUpBasicConnection();

  NiceMock<Network::MockConnectionCallbacks> upstream_callbacks_;
  // Verify the code path in the mixed connection pool, where the original
  // network callback is unregistered when Connected is raised, and a new
  // callback is registered.
  // event.
  int expected_callbacks = 2;
  client_connection_->connect();
  read_filter_ = std::make_shared<NiceMock<MockReadFilter>>();
  EXPECT_CALL(listener_callbacks_, onAccept_(_))
      .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
        server_connection_ = dispatcher_->createServerConnection(
            std::move(socket), Network::Test::createRawBufferSocket(), stream_info_);
        server_connection_->addConnectionCallbacks(server_callbacks_);
        server_connection_->addReadFilter(read_filter_);

        expected_callbacks--;
        if (expected_callbacks == 0) {
          dispatcher_->exit();
        }
      });
  EXPECT_CALL(listener_callbacks_, recordConnectionsAcceptedOnSocketEvent(_));
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::Connected)).WillOnce([&]() -> void {
    expected_callbacks--;
    // Register the new callback. It should immediately get the Connected
    // event without an extra dispatch loop.
    EXPECT_CALL(upstream_callbacks_, onEvent(ConnectionEvent::Connected));
    client_connection_->addConnectionCallbacks(upstream_callbacks_);
    // Remove the old connection callbacks, to regression test removal
    // under the stack of onEvent.
    client_connection_->removeConnectionCallbacks(client_callbacks_);
    if (expected_callbacks == 0) {
      dispatcher_->exit();
    }
  });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Swap the callbacks back as disconnect() expects client_callbacks_ to be
  // registered.
  client_connection_->removeConnectionCallbacks(upstream_callbacks_);
  client_connection_->addConnectionCallbacks(client_callbacks_);
  disconnect(true);
}

TEST_P(ConnectionImplTest, ImmediateConnectError) {
  dispatcher_ = api_->allocateDispatcher("test_thread");

  // Using a broadcast/multicast address as the connection destinations address causes an
  // immediate error return from connect().
  Address::InstanceConstSharedPtr broadcast_address;
  socket_ = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(GetParam()));
  if (socket_->connectionInfoProvider().localAddress()->ip()->version() == Address::IpVersion::v4) {
    broadcast_address = std::make_shared<Address::Ipv4Instance>("224.0.0.1", 0);
  } else {
    broadcast_address = std::make_shared<Address::Ipv6Instance>("ff02::1", 0);
  }

  client_connection_ = dispatcher_->createClientConnection(
      broadcast_address, source_address_, Network::Test::createRawBufferSocket(), nullptr, nullptr);
  client_connection_->addConnectionCallbacks(client_callbacks_);
  client_connection_->connect();

  // Verify that also the immediate connect errors generate a remote close event.
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_THAT(client_connection_->transportFailureReason(), StartsWith("immediate connect error"));
  EXPECT_THAT(client_connection_->transportFailureReason(),
              Not(HasSubstr("remote address family")));
  EXPECT_THAT(client_connection_->transportFailureReason(), Not(HasSubstr("local address family")));
}

TEST_P(ConnectionImplTest, SetServerTransportSocketTimeout) {
  ConnectionMocks mocks = createConnectionMocks(false);
  MockTransportSocket* transport_socket = mocks.transport_socket_.get();
  IoHandlePtr io_handle = std::make_unique<Network::Test::IoSocketHandlePlatformImpl>(0);

  auto* mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(*mocks.dispatcher_,
              createScaledTypedTimer_(Event::ScaledTimerType::TransportSocketConnectTimeout, _))
      .WillOnce(DoAll(SaveArg<1>(&mock_timer->callback_), Return(mock_timer)));
  auto server_connection = std::make_unique<Network::ServerConnectionImpl>(
      *mocks.dispatcher_,
      std::make_unique<ConnectionSocketImpl>(std::move(io_handle), nullptr, nullptr),
      std::move(mocks.transport_socket_), stream_info_);

  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(3 * 1000), _));
  Stats::MockCounter timeout_counter;
  EXPECT_CALL(timeout_counter, inc());
  server_connection->setTransportSocketConnectTimeout(std::chrono::seconds(3), timeout_counter);
  EXPECT_CALL(*transport_socket, closeSocket(ConnectionEvent::LocalClose, false));
  mock_timer->invokeCallback();
  EXPECT_THAT(stream_info_.connectionTerminationDetails(),
              Optional(HasSubstr("transport socket timeout")));
  EXPECT_EQ(server_connection->transportFailureReason(), "connect timeout");
}

TEST_P(ConnectionImplTest, SetServerTransportSocketTimeoutAfterConnect) {
  ConnectionMocks mocks = createConnectionMocks(false);
  MockTransportSocket* transport_socket = mocks.transport_socket_.get();
  IoHandlePtr io_handle = std::make_unique<Network::Test::IoSocketHandlePlatformImpl>(0);

  auto server_connection = std::make_unique<Network::ServerConnectionImpl>(
      *mocks.dispatcher_,
      std::make_unique<ConnectionSocketImpl>(std::move(io_handle), nullptr, nullptr),
      std::move(mocks.transport_socket_), stream_info_);

  transport_socket->callbacks_->raiseEvent(ConnectionEvent::Connected);
  // This should be a no-op. No timer should be created.
  EXPECT_CALL(*mocks.dispatcher_, createTimer_(_)).Times(0);
  Stats::MockCounter timeout_counter;
  EXPECT_CALL(timeout_counter, inc()).Times(0);
  server_connection->setTransportSocketConnectTimeout(std::chrono::seconds(3), timeout_counter);

  server_connection->close(ConnectionCloseType::NoFlush);
}

TEST_P(ConnectionImplTest, ServerTransportSocketTimeoutDisabledOnConnect) {
  ConnectionMocks mocks = createConnectionMocks(false);
  MockTransportSocket* transport_socket = mocks.transport_socket_.get();
  IoHandlePtr io_handle = std::make_unique<Network::Test::IoSocketHandlePlatformImpl>(0);

  auto* mock_timer = new NiceMock<Event::MockTimer>();
  EXPECT_CALL(*mocks.dispatcher_,
              createScaledTypedTimer_(Event::ScaledTimerType::TransportSocketConnectTimeout, _))
      .WillOnce(DoAll(SaveArg<1>(&mock_timer->callback_), Return(mock_timer)));
  auto server_connection = std::make_unique<Network::ServerConnectionImpl>(
      *mocks.dispatcher_,
      std::make_unique<ConnectionSocketImpl>(std::move(io_handle), nullptr, nullptr),
      std::move(mocks.transport_socket_), stream_info_);

  bool timer_destroyed = false;
  mock_timer->timer_destroyed_ = &timer_destroyed;
  EXPECT_CALL(*mock_timer, enableTimer(std::chrono::milliseconds(3 * 1000), _));

  Stats::MockCounter timeout_counter;
  EXPECT_CALL(timeout_counter, inc()).Times(0);
  server_connection->setTransportSocketConnectTimeout(std::chrono::seconds(3), timeout_counter);

  transport_socket->callbacks_->raiseEvent(ConnectionEvent::Connected);
  EXPECT_TRUE(timer_destroyed);
  if (!timer_destroyed) {
    delete mock_timer;
  }
  server_connection->close(ConnectionCloseType::NoFlush);
}

TEST_P(ConnectionImplTest, SocketOptions) {
  Network::ClientConnectionPtr upstream_connection_;

  setUpBasicConnection();

  Buffer::OwnedImpl buffer("hello world");
  client_connection_->write(buffer, false);
  client_connection_->connect();

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::Connected)).WillOnce([&]() -> void {
    client_connection_->close(ConnectionCloseType::NoFlush);
  });
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::LocalClose));

  read_filter_ = std::make_shared<NiceMock<MockReadFilter>>();

  auto option = std::make_shared<MockSocketOption>();

  EXPECT_CALL(*option, setOption(_, envoy::config::core::v3::SocketOption::STATE_PREBIND))
      .WillOnce(Return(true));
  EXPECT_CALL(listener_callbacks_, onAccept_(_))
      .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
        socket->addOption(option);
        server_connection_ = dispatcher_->createServerConnection(
            std::move(socket), Network::Test::createRawBufferSocket(), stream_info_);
        server_connection_->addConnectionCallbacks(server_callbacks_);
        server_connection_->addReadFilter(read_filter_);

        upstream_connection_ = dispatcher_->createClientConnection(
            socket_->connectionInfoProvider().localAddress(), source_address_,
            Network::Test::createRawBufferSocket(), server_connection_->socketOptions(), nullptr);
      });
  EXPECT_CALL(listener_callbacks_, recordConnectionsAcceptedOnSocketEvent(_));

  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    upstream_connection_->close(ConnectionCloseType::NoFlush);
    dispatcher_->exit();
  });

  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Assert that upstream connection gets the socket options
  ASSERT(upstream_connection_ != nullptr);
  ASSERT(upstream_connection_->socketOptions() != nullptr);
  ASSERT(upstream_connection_->socketOptions()->front() == option);
}

TEST_P(ConnectionImplTest, SocketOptionsFailureTest) {
  Network::ClientConnectionPtr upstream_connection_;
  StrictMock<Network::MockConnectionCallbacks> upstream_callbacks_;

  setUpBasicConnection();

  Buffer::OwnedImpl buffer("hello world");
  client_connection_->write(buffer, false);
  client_connection_->connect();

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::Connected)).WillOnce([&]() -> void {
    client_connection_->close(ConnectionCloseType::NoFlush);
  });
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::LocalClose));

  read_filter_ = std::make_shared<NiceMock<MockReadFilter>>();

  auto option = std::make_shared<MockSocketOption>();

  EXPECT_CALL(*option, setOption(_, envoy::config::core::v3::SocketOption::STATE_PREBIND))
      .WillOnce(Return(false));
  EXPECT_CALL(listener_callbacks_, onAccept_(_))
      .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
        socket->addOption(option);
        server_connection_ = dispatcher_->createServerConnection(
            std::move(socket), Network::Test::createRawBufferSocket(), stream_info_);
        server_connection_->addConnectionCallbacks(server_callbacks_);
        server_connection_->addReadFilter(read_filter_);

        upstream_connection_ = dispatcher_->createClientConnection(
            socket_->connectionInfoProvider().localAddress(), source_address_,
            Network::Test::createRawBufferSocket(), server_connection_->socketOptions(), nullptr);
        upstream_connection_->addConnectionCallbacks(upstream_callbacks_);
      });
  EXPECT_CALL(listener_callbacks_, recordConnectionsAcceptedOnSocketEvent(_));

  EXPECT_CALL(upstream_callbacks_, onEvent(ConnectionEvent::LocalClose));

  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    upstream_connection_->close(ConnectionCloseType::NoFlush);
    dispatcher_->exit();
  });

  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

#if ENVOY_PLATFORM_ENABLE_SEND_RST
// Test that connection is AbortReset closed during callback.
TEST_P(ConnectionImplTest, ClientAbortResetDuringCallback) {
  Network::ClientConnectionPtr upstream_connection_;
  StrictMock<Network::MockConnectionCallbacks> upstream_callbacks_;
  setUpBasicConnection();

  Buffer::OwnedImpl buffer("hello world");
  client_connection_->write(buffer, false);
  client_connection_->connect();

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::Connected)).WillOnce([&]() -> void {
    client_connection_->close(ConnectionCloseType::AbortReset);
  });
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::LocalClose)).WillOnce([&]() -> void {
    EXPECT_EQ(client_connection_->detectedCloseType(), DetectedCloseType::LocalReset);
  });

  read_filter_ = std::make_shared<NiceMock<MockReadFilter>>();

  EXPECT_CALL(listener_callbacks_, onAccept_(_))
      .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
        server_connection_ = dispatcher_->createServerConnection(
            std::move(socket), Network::Test::createRawBufferSocket(), stream_info_);
        server_connection_->addConnectionCallbacks(server_callbacks_);
        server_connection_->addReadFilter(read_filter_);

        upstream_connection_ = dispatcher_->createClientConnection(
            socket_->connectionInfoProvider().localAddress(), source_address_,
            Network::Test::createRawBufferSocket(), server_connection_->socketOptions(), nullptr);
        upstream_connection_->addConnectionCallbacks(upstream_callbacks_);
      });
  EXPECT_CALL(listener_callbacks_, recordConnectionsAcceptedOnSocketEvent(_));

  EXPECT_CALL(upstream_callbacks_, onEvent(ConnectionEvent::LocalClose)).WillOnce([&]() -> void {
    EXPECT_EQ(upstream_connection_->detectedCloseType(), DetectedCloseType::LocalReset);
  });

  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    EXPECT_EQ(server_connection_->detectedCloseType(), DetectedCloseType::RemoteReset);
    upstream_connection_->close(ConnectionCloseType::AbortReset);
    dispatcher_->exit();
  });

  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test the connection is AbortReset closed and RST is detected for
// normal close event chain.
TEST_P(ConnectionImplTest, ClientAbortResetAfterCallback) {
  Network::ClientConnectionPtr upstream_connection_;
  StrictMock<Network::MockConnectionCallbacks> upstream_callbacks_;

  setUpBasicConnection();

  Buffer::OwnedImpl buffer("hello world");
  client_connection_->write(buffer, false);
  client_connection_->connect();

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::Connected)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  ;

  read_filter_ = std::make_shared<NiceMock<MockReadFilter>>();

  EXPECT_CALL(listener_callbacks_, onAccept_(_))
      .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
        server_connection_ = dispatcher_->createServerConnection(
            std::move(socket), Network::Test::createRawBufferSocket(), stream_info_);
        server_connection_->addConnectionCallbacks(server_callbacks_);
        server_connection_->addReadFilter(read_filter_);

        upstream_connection_ = dispatcher_->createClientConnection(
            socket_->connectionInfoProvider().localAddress(), source_address_,
            Network::Test::createRawBufferSocket(), server_connection_->socketOptions(), nullptr);
        upstream_connection_->addConnectionCallbacks(upstream_callbacks_);
      });

  EXPECT_CALL(listener_callbacks_, recordConnectionsAcceptedOnSocketEvent(_));
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::LocalClose)).WillOnce([&]() -> void {
    EXPECT_EQ(client_connection_->detectedCloseType(), DetectedCloseType::LocalReset);
  });
  client_connection_->close(ConnectionCloseType::AbortReset);

  EXPECT_CALL(upstream_callbacks_, onEvent(ConnectionEvent::LocalClose)).WillOnce([&]() -> void {
    EXPECT_EQ(upstream_connection_->detectedCloseType(), DetectedCloseType::LocalReset);
  });

  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    EXPECT_EQ(server_connection_->detectedCloseType(), DetectedCloseType::RemoteReset);
    upstream_connection_->close(ConnectionCloseType::AbortReset);
    dispatcher_->exit();
  });

  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test the server connection is AbortReset closed and RST is detected
// from the client.
TEST_P(ConnectionImplTest, ServerResetClose) {
  setUpBasicConnection();
  connect();

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    EXPECT_EQ(client_connection_->detectedCloseType(), DetectedCloseType::RemoteReset);
    dispatcher_->exit();
  });
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose)).WillOnce([&]() -> void {
    EXPECT_EQ(server_connection_->detectedCloseType(), DetectedCloseType::LocalReset);
  });

  server_connection_->close(ConnectionCloseType::AbortReset);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}
#endif

struct MockConnectionStats {
  Connection::ConnectionStats toBufferStats() {
    return {rx_total_,   rx_current_,   tx_total_,
            tx_current_, &bind_errors_, &delayed_close_timeouts_};
  }

  StrictMock<Stats::MockCounter> rx_total_;
  StrictMock<Stats::MockGauge> rx_current_;
  StrictMock<Stats::MockCounter> tx_total_;
  StrictMock<Stats::MockGauge> tx_current_;
  StrictMock<Stats::MockCounter> bind_errors_;
  StrictMock<Stats::MockCounter> delayed_close_timeouts_;
};

struct NiceMockConnectionStats {
  Connection::ConnectionStats toBufferStats() {
    return {rx_total_,   rx_current_,   tx_total_,
            tx_current_, &bind_errors_, &delayed_close_timeouts_};
  }

  NiceMock<Stats::MockCounter> rx_total_;
  NiceMock<Stats::MockGauge> rx_current_;
  NiceMock<Stats::MockCounter> tx_total_;
  NiceMock<Stats::MockGauge> tx_current_;
  NiceMock<Stats::MockCounter> bind_errors_;
  NiceMock<Stats::MockCounter> delayed_close_timeouts_;
};

TEST_P(ConnectionImplTest, ConnectionHash) {
  setUpBasicConnection();

  MockConnectionStats client_connection_stats;
  client_connection_->setConnectionStats(client_connection_stats.toBufferStats());

  std::vector<uint8_t> hash1;
  std::vector<uint8_t> hash2;
  ConnectionImplBase::addIdToHashKey(hash1, client_connection_->id());
  client_connection_->hashKey(hash2);
  ASSERT_EQ(hash1, hash2);
  disconnect(false);
}

TEST_P(ConnectionImplTest, ConnectionStats) {
  setUpBasicConnection();

  MockConnectionStats client_connection_stats;
  client_connection_->setConnectionStats(client_connection_stats.toBufferStats());
  EXPECT_TRUE(client_connection_->connecting());
  client_connection_->connect();
  // The Network::Connection class oddly uses onWrite as its indicator of if
  // it's done connection, rather than the Connected event.
  EXPECT_TRUE(client_connection_->connecting());

  std::shared_ptr<MockWriteFilter> write_filter(new MockWriteFilter());
  std::shared_ptr<MockFilter> filter(new MockFilter());
  client_connection_->addFilter(filter);
  client_connection_->addWriteFilter(write_filter);

  // Make sure removed filters don't get callbacks.
  std::shared_ptr<MockReadFilter> read_filter(new StrictMock<MockReadFilter>());
  client_connection_->addReadFilter(read_filter);
  client_connection_->removeReadFilter(read_filter);

  Sequence s1;
  EXPECT_CALL(*write_filter, onWrite(_, _))
      .InSequence(s1)
      .WillOnce(Return(FilterStatus::StopIteration));
  EXPECT_CALL(*write_filter, onWrite(_, _)).InSequence(s1).WillOnce(Return(FilterStatus::Continue));
  EXPECT_CALL(*filter, onWrite(_, _)).InSequence(s1).WillOnce(Return(FilterStatus::Continue));
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::Connected)).InSequence(s1);
  EXPECT_CALL(client_connection_stats.tx_total_, add(4)).InSequence(s1);

  read_filter_ = std::make_shared<NiceMock<MockReadFilter>>();
  MockConnectionStats server_connection_stats;
  EXPECT_CALL(listener_callbacks_, onAccept_(_))
      .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
        server_connection_ = dispatcher_->createServerConnection(
            std::move(socket), Network::Test::createRawBufferSocket(), stream_info_);
        server_connection_->addConnectionCallbacks(server_callbacks_);
        server_connection_->setConnectionStats(server_connection_stats.toBufferStats());
        server_connection_->addReadFilter(read_filter_);
        EXPECT_EQ("", server_connection_->nextProtocol());
      });
  EXPECT_CALL(listener_callbacks_, recordConnectionsAcceptedOnSocketEvent(_));

  Sequence s2;
  EXPECT_CALL(server_connection_stats.rx_total_, add(4)).InSequence(s2);
  EXPECT_CALL(server_connection_stats.rx_current_, add(4)).InSequence(s2);
  EXPECT_CALL(server_connection_stats.rx_current_, sub(4)).InSequence(s2);
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose)).InSequence(s2);

  EXPECT_CALL(*read_filter_, onNewConnection());
  EXPECT_CALL(*read_filter_, onData(_, _))
      .WillOnce([&](Buffer::Instance& data, bool) -> FilterStatus {
        data.drain(data.length());
        server_connection_->close(ConnectionCloseType::FlushWrite);
        return FilterStatus::StopIteration;
      });

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });

  Buffer::OwnedImpl data("1234");
  client_connection_->write(data, false);
  client_connection_->write(data, false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Ensure the new counter logic in ReadDisable avoids tripping asserts in ReadDisable guarding
// against actual enabling twice in a row.
TEST_P(ConnectionImplTest, ReadDisable) {
  ConnectionMocks mocks = createConnectionMocks(false);
  IoHandlePtr io_handle = std::make_unique<Network::Test::IoSocketHandlePlatformImpl>(0);
  auto connection = std::make_unique<Network::ConnectionImpl>(
      *mocks.dispatcher_,
      std::make_unique<ConnectionSocketImpl>(std::move(io_handle), nullptr, nullptr),
      std::move(mocks.transport_socket_), stream_info_, true);

  EXPECT_CALL(*mocks.file_event_, setEnabled(_));
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
            connection->readDisable(true));
  EXPECT_CALL(*mocks.file_event_, setEnabled(_));
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadEnabled,
            connection->readDisable(false));

  EXPECT_CALL(*mocks.file_event_, setEnabled(_));
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
            connection->readDisable(true));
  EXPECT_CALL(*mocks.file_event_, setEnabled(_)).Times(0);
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection->readDisable(true));
  EXPECT_CALL(*mocks.file_event_, setEnabled(_)).Times(0);
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection->readDisable(false));
  EXPECT_CALL(*mocks.file_event_, setEnabled(_));
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadEnabled,
            connection->readDisable(false));

  EXPECT_CALL(*mocks.file_event_, setEnabled(_));
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
            connection->readDisable(true));
  EXPECT_CALL(*mocks.file_event_, setEnabled(_)).Times(0);
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection->readDisable(true));
  EXPECT_CALL(*mocks.file_event_, setEnabled(_)).Times(0);
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection->readDisable(false));
  EXPECT_CALL(*mocks.file_event_, setEnabled(_)).Times(0);
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection->readDisable(true));
  EXPECT_CALL(*mocks.file_event_, setEnabled(_)).Times(0);
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection->readDisable(false));
  EXPECT_CALL(*mocks.file_event_, setEnabled(_));
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadEnabled,
            connection->readDisable(false));

  connection->close(ConnectionCloseType::NoFlush);
}

// The HTTP/1 codec handles pipelined connections by relying on readDisable(false) resulting in the
// subsequent request being dispatched. Regression test this behavior.
TEST_P(ConnectionImplTest, ReadEnableDispatches) {
  setUpBasicConnection();
  connect();

  std::shared_ptr<MockReadFilter> client_read_filter(new NiceMock<MockReadFilter>());
  client_connection_->addReadFilter(client_read_filter);

  {
    Buffer::OwnedImpl buffer("data");
    server_connection_->write(buffer, false);
    EXPECT_CALL(*client_read_filter, onData(BufferString("data"), false))
        .WillOnce([&](Buffer::Instance&, bool) -> FilterStatus {
          dispatcher_->exit();
          return FilterStatus::StopIteration;
        });
    dispatcher_->run(Event::Dispatcher::RunType::Block);
  }

  {
    EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
              client_connection_->readDisable(true));
    EXPECT_CALL(*client_read_filter, onData(BufferString("data"), false))
        .WillOnce([&](Buffer::Instance& buffer, bool) -> FilterStatus {
          buffer.drain(buffer.length());
          dispatcher_->exit();
          return FilterStatus::StopIteration;
        });
    EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadEnabled,
              client_connection_->readDisable(false));
    dispatcher_->run(Event::Dispatcher::RunType::Block);
  }

  disconnect(true);
}

// Make sure if we readDisable(true) and schedule a 'kick' and then
// readDisable(false) the kick doesn't happen.
TEST_P(ConnectionImplTest, KickUndone) {
  setUpBasicConnection();
  connect();

  std::shared_ptr<MockReadFilter> client_read_filter(new NiceMock<MockReadFilter>());
  client_connection_->addReadFilter(client_read_filter);
  Buffer::Instance* connection_buffer = nullptr;

  {
    Buffer::OwnedImpl buffer("data");
    server_connection_->write(buffer, false);
    EXPECT_CALL(*client_read_filter, onData(BufferString("data"), false))
        .WillOnce([&](Buffer::Instance& buffer, bool) -> FilterStatus {
          dispatcher_->exit();
          connection_buffer = &buffer;
          return FilterStatus::StopIteration;
        });
    dispatcher_->run(Event::Dispatcher::RunType::Block);
  }

  {
    // Like ReadEnableDispatches above, read disable and read enable to kick off
    // an extra read. But then readDisable again and make sure the kick doesn't
    // happen.
    EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
              client_connection_->readDisable(true));
    EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadEnabled,
              client_connection_->readDisable(false)); // Sets dispatch_buffered_data_
    EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
              client_connection_->readDisable(true));
    EXPECT_CALL(*client_read_filter, onData(_, _)).Times(0);
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

  // Now drain the connection's buffer and try to do a read which should _not_
  // pass up the stack (no data is read)
  {
    connection_buffer->drain(connection_buffer->length());
    EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadEnabled,
              client_connection_->readDisable(false));
    EXPECT_CALL(*client_read_filter, onData(_, _)).Times(0);
    // Data no longer buffered - even if dispatch_buffered_data_ lingered it should have no effect.
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

  disconnect(true);
}

// Ensure that calls to readDisable on a closed connection are handled gracefully. Known past issues
// include a crash on https://github.com/envoyproxy/envoy/issues/3639, and ASSERT failure followed
// by infinite loop in https://github.com/envoyproxy/envoy/issues/9508
TEST_P(ConnectionImplTest, ReadDisableAfterCloseHandledGracefully) {
  setUpBasicConnection();

  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
            client_connection_->readDisable(true));
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadEnabled,
            client_connection_->readDisable(false));

  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
            client_connection_->readDisable(true));
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled,
            client_connection_->readDisable(true));
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled,
            client_connection_->readDisable(false));
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadEnabled,
            client_connection_->readDisable(false));

  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
            client_connection_->readDisable(true));
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled,
            client_connection_->readDisable(true));
  disconnect(false);
#ifndef NDEBUG
  // When running in debug mode, verify that calls to readDisable and readEnabled on a closed socket
  // trigger ASSERT failures.
  EXPECT_DEBUG_DEATH(client_connection_->readEnabled(), "");
  EXPECT_DEBUG_DEATH(client_connection_->readDisable(true), "");
  EXPECT_DEBUG_DEATH(client_connection_->readDisable(false), "");
#else
  // When running in release mode, verify that calls to readDisable change the readEnabled state.
  EXPECT_EQ(Connection::ReadDisableStatus::NoTransition, client_connection_->readDisable(false));
  EXPECT_EQ(Connection::ReadDisableStatus::NoTransition, client_connection_->readDisable(true));
  EXPECT_EQ(Connection::ReadDisableStatus::NoTransition, client_connection_->readDisable(false));
  EXPECT_FALSE(client_connection_->readEnabled());
  EXPECT_EQ(Connection::ReadDisableStatus::NoTransition, client_connection_->readDisable(false));
  EXPECT_TRUE(client_connection_->readEnabled());
#endif
}

// On our current macOS build, the client connection does not get the early
// close notification and instead gets the close after reading the FIN.
// The Windows backend in libevent does not support the EV_CLOSED flag
// so it won't detect the early close
#if !defined(__APPLE__) && !defined(WIN32)
TEST_P(ConnectionImplTest, EarlyCloseOnReadDisabledConnection) {
  setUpBasicConnection();
  connect();

  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
            client_connection_->readDisable(true));

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  server_connection_->close(ConnectionCloseType::FlushWrite);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}
#endif

TEST_P(ConnectionImplTest, CloseOnReadDisableWithoutCloseDetection) {
  setUpBasicConnection();
  connect();

  client_connection_->detectEarlyCloseWhenReadDisabled(false);
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
            client_connection_->readDisable(true));

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).Times(0);
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  server_connection_->close(ConnectionCloseType::FlushWrite);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadEnabled,
            client_connection_->readDisable(false));
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

#if ENVOY_PLATFORM_ENABLE_SEND_RST
// Test normal RST close without readDisable.
TEST_P(ConnectionImplTest, RstCloseOnNotReadDisabledConnection) {
  setUpBasicConnection();
  connect();

  // Connection is not readDisabled, and detect_early_close_ is true.
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    EXPECT_EQ(client_connection_->detectedCloseType(), DetectedCloseType::RemoteReset);
    dispatcher_->exit();
  });

  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose)).WillOnce([&]() -> void {
    EXPECT_EQ(server_connection_->detectedCloseType(), DetectedCloseType::LocalReset);
  });
  server_connection_->close(ConnectionCloseType::AbortReset);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test normal RST close with readDisable=true.
TEST_P(ConnectionImplTest, RstCloseOnReadDisabledConnectionThenWrite) {
  setUpBasicConnection();
  connect();

  // Connection is readDisabled, and detect_early_close_ is true.
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
            client_connection_->readDisable(true));

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).Times(0);
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose)).WillOnce([&]() -> void {
    EXPECT_EQ(server_connection_->detectedCloseType(), DetectedCloseType::LocalReset);
  });
  server_connection_->close(ConnectionCloseType::AbortReset);

  // The reset error is triggered by write event.
  // write error: Connection reset by peer, code: 9
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    EXPECT_EQ(client_connection_->detectedCloseType(), DetectedCloseType::RemoteReset);
    dispatcher_->exit();
  });
  Buffer::OwnedImpl buffer("data");
  client_connection_->write(buffer, false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test reset close with readDisable=true. detect_early_close_ will not
// impact the read and write behaviour for RST.
TEST_P(ConnectionImplTest, RstCloseOnReadEarlyCloseDisabledThenWrite) {
  setUpBasicConnection();
  connect();

  // Connection is readDisabled, and detect_early_close_ is false.
  client_connection_->detectEarlyCloseWhenReadDisabled(false);
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
            client_connection_->readDisable(true));

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).Times(0);
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose)).WillOnce([&]() -> void {
    EXPECT_EQ(server_connection_->detectedCloseType(), DetectedCloseType::LocalReset);
  });
  server_connection_->close(ConnectionCloseType::AbortReset);

  // The reset error is triggered by write event.
  // write error: Connection reset by peer, code: 9
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    EXPECT_EQ(client_connection_->detectedCloseType(), DetectedCloseType::RemoteReset);
    dispatcher_->exit();
  });
  Buffer::OwnedImpl buffer("data");
  client_connection_->write(buffer, false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}
#endif

// Test that connection half-close is sent and received properly.
TEST_P(ConnectionImplTest, HalfClose) {
  setUpBasicConnection();
  connect();

  std::shared_ptr<MockReadFilter> client_read_filter(new NiceMock<MockReadFilter>());
  server_connection_->enableHalfClose(true);
  client_connection_->enableHalfClose(true);
  client_connection_->addReadFilter(client_read_filter);

  EXPECT_CALL(*read_filter_, onData(_, true)).WillOnce([&]() -> FilterStatus {
    dispatcher_->exit();
    return FilterStatus::StopIteration;
  });

  Buffer::OwnedImpl empty_buffer;
  client_connection_->write(empty_buffer, true);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  Buffer::OwnedImpl buffer("data");
  server_connection_->write(buffer, false);
  EXPECT_CALL(*client_read_filter, onData(BufferString("data"), false))
      .WillOnce([&](Buffer::Instance& buffer, bool) -> FilterStatus {
        buffer.drain(buffer.length());
        dispatcher_->exit();
        return FilterStatus::StopIteration;
      });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose));
  server_connection_->write(empty_buffer, true);
  EXPECT_CALL(*client_read_filter, onData(BufferString(""), true)).WillOnce([&]() -> FilterStatus {
    dispatcher_->exit();
    return FilterStatus::StopIteration;
  });
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

#if ENVOY_PLATFORM_ENABLE_SEND_RST
// Test that connection is immediately closed when RST is detected even
// half-close is enabled
TEST_P(ConnectionImplTest, HalfCloseResetClose) {
  setUpBasicConnection();
  connect();

  server_connection_->enableHalfClose(true);
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    EXPECT_EQ(server_connection_->detectedCloseType(), DetectedCloseType::RemoteReset);
    dispatcher_->exit();
  });
  EXPECT_CALL(*read_filter_, onData(_, _)).Times(0);
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::LocalClose)).WillOnce([&]() -> void {
    EXPECT_EQ(client_connection_->detectedCloseType(), DetectedCloseType::LocalReset);
    dispatcher_->exit();
  });
  client_connection_->close(ConnectionCloseType::AbortReset);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test that no remote close event will be propagated back to peer, when a connection is
// half-closed and then the connection is normally closed. This is the current behavior.
TEST_P(ConnectionImplTest, HalfCloseThenNormallClose) {
  setUpBasicConnection();
  connect();

  std::shared_ptr<MockReadFilter> client_read_filter(new NiceMock<MockReadFilter>());
  server_connection_->enableHalfClose(true);
  client_connection_->enableHalfClose(true);
  client_connection_->addReadFilter(client_read_filter);

  EXPECT_CALL(*read_filter_, onData(_, true)).WillOnce([&]() -> FilterStatus {
    dispatcher_->exit();
    return FilterStatus::StopIteration;
  });

  Buffer::OwnedImpl empty_buffer;
  // Client is half closed at first.
  client_connection_->write(empty_buffer, true);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  Buffer::OwnedImpl buffer("data");
  server_connection_->write(buffer, false);
  EXPECT_CALL(*client_read_filter, onData(BufferString("data"), false))
      .WillOnce([&](Buffer::Instance& buffer, bool) -> FilterStatus {
        buffer.drain(buffer.length());
        dispatcher_->exit();
        return FilterStatus::StopIteration;
      });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::LocalClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });

  // After the half closed from one way, no event will be propagate back to server connection.
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose)).Times(0);
  // Then client is going to normally close the connection.
  client_connection_->close(ConnectionCloseType::NoFlush);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  server_connection_->write(empty_buffer, true);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test that no remote close event will be propagated back to peer, when a connection is
// half-closed and then the connection is RST closed. This is same as other close type.
TEST_P(ConnectionImplTest, HalfCloseThenResetClose) {
  setUpBasicConnection();
  connect();

  std::shared_ptr<MockReadFilter> client_read_filter(new NiceMock<MockReadFilter>());
  server_connection_->enableHalfClose(true);
  client_connection_->enableHalfClose(true);
  client_connection_->addReadFilter(client_read_filter);

  EXPECT_CALL(*read_filter_, onData(_, true)).WillOnce([&]() -> FilterStatus {
    dispatcher_->exit();
    return FilterStatus::StopIteration;
  });

  Buffer::OwnedImpl empty_buffer;
  // Client is half closed at first.
  client_connection_->write(empty_buffer, true);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  Buffer::OwnedImpl buffer("data");
  server_connection_->write(buffer, false);
  EXPECT_CALL(*client_read_filter, onData(BufferString("data"), false))
      .WillOnce([&](Buffer::Instance& buffer, bool) -> FilterStatus {
        buffer.drain(buffer.length());
        dispatcher_->exit();
        return FilterStatus::StopIteration;
      });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::LocalClose)).WillOnce([&]() -> void {
    EXPECT_EQ(client_connection_->detectedCloseType(), DetectedCloseType::LocalReset);
    dispatcher_->exit();
  });

  // After the half closed from one way, no event will be propagate back to server connection.
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose)).Times(0);
  // Then client is going to reset the connection.
  client_connection_->close(ConnectionCloseType::AbortReset);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  server_connection_->write(empty_buffer, true);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test that no remote close event will be propagated back to peer, when a connection is
// half-closed and then the connection is RST closed. Writing data to the half closed and then
// reset connection will lead to broken pipe error rather than reset error.
// This behavior is different for windows.
TEST_P(ConnectionImplTest, HalfCloseThenResetCloseThenWriteData) {
  setUpBasicConnection();
  connect();

  std::shared_ptr<MockReadFilter> client_read_filter(new NiceMock<MockReadFilter>());
  server_connection_->enableHalfClose(true);
  client_connection_->enableHalfClose(true);
  client_connection_->addReadFilter(client_read_filter);

  EXPECT_CALL(*read_filter_, onData(_, true)).WillOnce([&]() -> FilterStatus {
    dispatcher_->exit();
    return FilterStatus::StopIteration;
  });

  Buffer::OwnedImpl empty_buffer;
  // Client is half closed at first.
  client_connection_->write(empty_buffer, true);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  Buffer::OwnedImpl buffer("data");
  server_connection_->write(buffer, false);
  EXPECT_CALL(*client_read_filter, onData(BufferString("data"), false))
      .WillOnce([&](Buffer::Instance& buffer, bool) -> FilterStatus {
        buffer.drain(buffer.length());
        dispatcher_->exit();
        return FilterStatus::StopIteration;
      });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::LocalClose)).WillOnce([&]() -> void {
    EXPECT_EQ(client_connection_->detectedCloseType(), DetectedCloseType::LocalReset);
    dispatcher_->exit();
  });

  // After the half closed from one way, no event will be propagate back to server connection.
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose)).Times(0);
  // Then client is going to reset the connection.
  client_connection_->close(ConnectionCloseType::AbortReset);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Write error: Broken pipe, code: 12 rather than the reset error.
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    EXPECT_EQ(server_connection_->detectedCloseType(), DetectedCloseType::Normal);
    dispatcher_->exit();
  });
  // Tring to write data to the closed connection.
  Buffer::OwnedImpl server_buffer("data");
  server_connection_->write(server_buffer, false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}
#endif

// Test that connections do not detect early close when half-close is enabled
TEST_P(ConnectionImplTest, HalfCloseNoEarlyCloseDetection) {
  setUpBasicConnection();
  connect();

  server_connection_->enableHalfClose(true);
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
            server_connection_->readDisable(true));

  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose)).Times(0);
  EXPECT_CALL(*read_filter_, onData(_, _)).Times(0);
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::LocalClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  client_connection_->close(ConnectionCloseType::FlushWrite);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadEnabled,
            server_connection_->readDisable(false));
  EXPECT_CALL(*read_filter_, onData(_, _)).WillOnce([&]() -> FilterStatus {
    dispatcher_->exit();
    return FilterStatus::StopIteration;
  });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  server_connection_->close(ConnectionCloseType::NoFlush);
}

// Test that as watermark levels are changed, the appropriate callbacks are triggered.
TEST_P(ConnectionImplTest, WriteWatermarks) {
  useMockBuffer();

  setUpBasicConnection();
  EXPECT_FALSE(client_connection_->aboveHighWatermark());

  StrictMock<MockConnectionCallbacks> added_and_removed_callbacks;
  // Make sure removed connections don't get events.
  client_connection_->addConnectionCallbacks(added_and_removed_callbacks);
  client_connection_->removeConnectionCallbacks(added_and_removed_callbacks);

  // Stick 5 bytes in the connection buffer.
  std::unique_ptr<Buffer::OwnedImpl> buffer(new Buffer::OwnedImpl("hello"));
  int buffer_len = buffer->length();
  EXPECT_CALL(*client_write_buffer_, move(_));
  client_write_buffer_->move(*buffer);

  {
    // Go from watermarks being off to being above the high watermark.
    EXPECT_CALL(client_callbacks_, onAboveWriteBufferHighWatermark());
    EXPECT_CALL(client_callbacks_, onBelowWriteBufferLowWatermark()).Times(0);
    client_connection_->setBufferLimits(buffer_len - 3);
    EXPECT_TRUE(client_connection_->aboveHighWatermark());
  }

  {
    // Go from above the high watermark to in between both.
    EXPECT_CALL(client_callbacks_, onAboveWriteBufferHighWatermark()).Times(0);
    EXPECT_CALL(client_callbacks_, onBelowWriteBufferLowWatermark()).Times(0);
    client_connection_->setBufferLimits(buffer_len + 1);
    EXPECT_TRUE(client_connection_->aboveHighWatermark());
  }

  {
    // Go from above the high watermark to below the low watermark.
    EXPECT_CALL(client_callbacks_, onAboveWriteBufferHighWatermark()).Times(0);
    EXPECT_CALL(client_callbacks_, onBelowWriteBufferLowWatermark());
    client_connection_->setBufferLimits(buffer_len * 3);
    EXPECT_FALSE(client_connection_->aboveHighWatermark());
  }

  {
    // Go back in between and verify neither callback is called.
    EXPECT_CALL(client_callbacks_, onAboveWriteBufferHighWatermark()).Times(0);
    EXPECT_CALL(client_callbacks_, onBelowWriteBufferLowWatermark()).Times(0);
    client_connection_->setBufferLimits(buffer_len * 2);
    EXPECT_FALSE(client_connection_->aboveHighWatermark());
  }

  disconnect(false);
}

// Test that as watermark levels are changed, the appropriate callbacks are triggered.
TEST_P(ConnectionImplTest, ReadWatermarks) {

  setUpBasicConnection();
  client_connection_->setBufferLimits(2);
  std::shared_ptr<MockReadFilter> client_read_filter(new NiceMock<MockReadFilter>());
  client_connection_->addReadFilter(client_read_filter);
  connect();

  auto on_filter_data_exit = [&](Buffer::Instance&, bool) -> FilterStatus {
    dispatcher_->exit();
    return FilterStatus::StopIteration;
  };

  EXPECT_FALSE(testClientConnection()->readBuffer().highWatermarkTriggered());
  EXPECT_FALSE(testClientConnection()->shouldDrainReadBuffer());
  EXPECT_TRUE(client_connection_->readEnabled());
  // Add 2 bytes to the buffer so that it sits at exactly the read limit. Verify that
  // shouldDrainReadBuffer is true, but the connection remains read enabled.
  {
    Buffer::OwnedImpl buffer("12");
    server_connection_->write(buffer, false);
    EXPECT_CALL(*client_read_filter, onData(_, false)).WillOnce(on_filter_data_exit);
    dispatcher_->run(Event::Dispatcher::RunType::Block);

    EXPECT_TRUE(testClientConnection()->shouldDrainReadBuffer());
    EXPECT_FALSE(testClientConnection()->readBuffer().highWatermarkTriggered());
    EXPECT_TRUE(client_connection_->readEnabled());
  }
  // Add 1 bytes to the buffer to go over the high watermark. Verify the connection becomes read
  // disabled.
  {
    Buffer::OwnedImpl buffer("3");
    server_connection_->write(buffer, false);
    EXPECT_CALL(*client_read_filter, onData(_, false)).WillOnce(on_filter_data_exit);
    dispatcher_->run(Event::Dispatcher::RunType::Block);

    EXPECT_TRUE(testClientConnection()->readBuffer().highWatermarkTriggered());
    EXPECT_TRUE(testClientConnection()->shouldDrainReadBuffer());
    EXPECT_FALSE(client_connection_->readEnabled());
  }

  // Drain 2 bytes from the buffer. This bring sit below the low watermark, and
  // read enables, as well as triggering a kick for the remaining byte.
  {
    testClientConnection()->readBuffer().drain(2);
    EXPECT_FALSE(testClientConnection()->readBuffer().highWatermarkTriggered());
    EXPECT_FALSE(testClientConnection()->shouldDrainReadBuffer());
    EXPECT_TRUE(client_connection_->readEnabled());

    EXPECT_CALL(*client_read_filter, onData(_, false));
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

  // Add 2 bytes to the buffer and verify the connection becomes read disabled
  // again.
  {
    Buffer::OwnedImpl buffer("45");
    server_connection_->write(buffer, false);
    EXPECT_CALL(*client_read_filter, onData(_, false)).WillOnce(on_filter_data_exit);
    dispatcher_->run(Event::Dispatcher::RunType::Block);

    EXPECT_TRUE(testClientConnection()->readBuffer().highWatermarkTriggered());
    EXPECT_TRUE(testClientConnection()->shouldDrainReadBuffer());
    EXPECT_FALSE(client_connection_->readEnabled());
  }

  // Now have the consumer read disable.
  // This time when the buffer is drained, there will be no kick as the consumer
  // does not want to read.
  {
    EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled,
              client_connection_->readDisable(true));
    testClientConnection()->readBuffer().drain(2);
    EXPECT_FALSE(testClientConnection()->readBuffer().highWatermarkTriggered());
    EXPECT_FALSE(testClientConnection()->shouldDrainReadBuffer());
    EXPECT_FALSE(client_connection_->readEnabled());

    EXPECT_CALL(*client_read_filter, onData(_, false)).Times(0);
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }

  // Now read enable again.
  // Inside the onData call, readDisable and readEnable. This should trigger
  // another kick on the next dispatcher loop, so onData gets called twice.
  {
    EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadEnabled,
              client_connection_->readDisable(false));
    EXPECT_CALL(*client_read_filter, onData(_, false))
        .Times(2)
        .WillOnce([&](Buffer::Instance&, bool) -> FilterStatus {
          EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
                    client_connection_->readDisable(true));
          EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadEnabled,
                    client_connection_->readDisable(false));
          return FilterStatus::StopIteration;
        })
        .WillRepeatedly(on_filter_data_exit);
    dispatcher_->run(Event::Dispatcher::RunType::Block);
  }

  // Test the same logic for dispatched_buffered_data from the
  // onReadReady() (read_disable_count_ != 0) path.
  {
    // Fill the buffer and verify the socket is read disabled.
    Buffer::OwnedImpl buffer("bye");
    server_connection_->write(buffer, false);
    EXPECT_CALL(*client_read_filter, onData(_, false))
        .WillOnce([&](Buffer::Instance&, bool) -> FilterStatus {
          dispatcher_->exit();
          return FilterStatus::StopIteration;
        });
    dispatcher_->run(Event::Dispatcher::RunType::Block);
    EXPECT_TRUE(testClientConnection()->readBuffer().highWatermarkTriggered());
    EXPECT_TRUE(testClientConnection()->shouldDrainReadBuffer());
    EXPECT_FALSE(client_connection_->readEnabled());

    // Read disable and read enable, to set dispatch_buffered_data_ true.
    EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled,
              client_connection_->readDisable(true));
    EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled,
              client_connection_->readDisable(false));
    // Now event loop. This hits the early on-Read path. As above, read
    // disable and read enable from inside the stack of onData, to ensure that
    // dispatch_buffered_data_ works correctly.
    EXPECT_CALL(*client_read_filter, onData(_, false))
        .Times(2)
        .WillOnce([&](Buffer::Instance&, bool) -> FilterStatus {
          EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled,
                    client_connection_->readDisable(true));
          EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled,
                    client_connection_->readDisable(false));
          return FilterStatus::StopIteration;
        })
        .WillRepeatedly(on_filter_data_exit);
    dispatcher_->run(Event::Dispatcher::RunType::Block);
  }

  disconnect(true);
}

// Write some data to the connection. It will automatically attempt to flush
// it to the upstream file descriptor via a write() call to buffer_, which is
// configured to succeed and accept all bytes read.
TEST_P(ConnectionImplTest, BasicWrite) {
  useMockBuffer();

  setUpBasicConnection();

  connect();

  // Send the data to the connection and verify it is sent upstream.
  std::string data_to_write = "hello world";
  Buffer::OwnedImpl buffer_to_write(data_to_write);
  std::string data_written;
  EXPECT_CALL(*client_write_buffer_, move(_))
      .WillRepeatedly(DoAll(AddBufferToStringWithoutDraining(&data_written),
                            Invoke(client_write_buffer_, &MockWatermarkBuffer::baseMove)));
  EXPECT_CALL(*client_write_buffer_, drain(_))
      .WillOnce(Invoke(client_write_buffer_, &MockWatermarkBuffer::trackDrains));
  client_connection_->write(buffer_to_write, false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(data_to_write, data_written);

  disconnect(true);
}

// Similar to BasicWrite, only with watermarks set.
TEST_P(ConnectionImplTest, WriteWithWatermarks) {
  useMockBuffer();

  setUpBasicConnection();

  connect();

  client_connection_->setBufferLimits(2);

  std::string data_to_write = "hello world";
  Buffer::OwnedImpl first_buffer_to_write(data_to_write);
  std::string data_written;
  EXPECT_CALL(*client_write_buffer_, move(_))
      .WillRepeatedly(DoAll(AddBufferToStringWithoutDraining(&data_written),
                            Invoke(client_write_buffer_, &MockWatermarkBuffer::baseMove)));
  EXPECT_CALL(*client_write_buffer_, drain(_))
      .WillOnce(Invoke(client_write_buffer_, &MockWatermarkBuffer::trackDrains));
  // The write() call on the connection will buffer enough data to bring the connection above the
  // high watermark but the subsequent drain immediately brings it back below.
  // A nice future performance optimization would be to latch if the socket is writable in the
  // connection_impl, and try an immediate drain inside of write() to avoid thrashing here.
  EXPECT_CALL(client_callbacks_, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(client_callbacks_, onBelowWriteBufferLowWatermark());

  client_connection_->write(first_buffer_to_write, false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ(data_to_write, data_written);

  // Now do the write again, but this time configure os_sys_calls to reject the write
  // with errno set to EAGAIN. This should result in going above the high
  // watermark and not returning.
  Buffer::OwnedImpl second_buffer_to_write(data_to_write);
  EXPECT_CALL(*client_write_buffer_, move(_))
      .WillRepeatedly(DoAll(AddBufferToStringWithoutDraining(&data_written),
                            Invoke(client_write_buffer_, &MockWatermarkBuffer::baseMove)));
  NiceMock<Api::MockOsSysCalls> os_sys_calls;
  auto os_calls =
      std::make_unique<TestThreadsafeSingletonInjector<Api::OsSysCallsImpl>>(&os_sys_calls);

  EXPECT_CALL(os_sys_calls, readv(_, _, _))
      .WillRepeatedly([&](os_fd_t, const iovec*, int) -> Api::SysCallSizeResult {
        return {-1, SOCKET_ERROR_AGAIN};
      });

  EXPECT_CALL(os_sys_calls, recv(_, _, _, _))
      .WillRepeatedly([&](os_fd_t, void*, size_t, int) -> Api::SysCallSizeResult {
        return {-1, SOCKET_ERROR_AGAIN};
      });

  EXPECT_CALL(os_sys_calls, send(_, _, _, _))
      .WillOnce([&](os_fd_t, void*, size_t, int) -> Api::SysCallSizeResult {
        dispatcher_->exit();
        // Return to default os_sys_calls implementation
        os_calls.reset();
        return {-1, SOCKET_ERROR_AGAIN};
      });

  // The write() call on the connection will buffer enough data to bring the connection above the
  // high watermark and as the data will not flush it should not return below the watermark.
  EXPECT_CALL(client_callbacks_, onAboveWriteBufferHighWatermark());
  EXPECT_CALL(client_callbacks_, onBelowWriteBufferLowWatermark()).Times(0);
  client_connection_->write(second_buffer_to_write, false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Clean up the connection. The close() (called via disconnect) will attempt to flush. The
  // call to write() will succeed, bringing the connection back under the low watermark.
  EXPECT_CALL(client_callbacks_, onBelowWriteBufferLowWatermark());

  disconnect(true);
}

// Read and write random bytes and ensure we don't encounter issues.
TEST_P(ConnectionImplTest, WatermarkFuzzing) {
  useMockBuffer();
  setUpBasicConnection();

  connect();
  client_connection_->setBufferLimits(10);

  TestRandomGenerator rand;
  int bytes_buffered = 0;
  int new_bytes_buffered = 0;

  bool is_below = true;
  bool is_above = false;

  NiceMock<Api::MockOsSysCalls> os_sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&os_sys_calls);
  ON_CALL(os_sys_calls, writev(_, _, _))
      .WillByDefault([&](os_fd_t, const iovec*, int) -> Api::SysCallSizeResult {
        return {-1, SOCKET_ERROR_AGAIN};
      });
  ON_CALL(*client_write_buffer_, drain(_))
      .WillByDefault(testing::Invoke(client_write_buffer_, &MockWatermarkBuffer::baseDrain));
  EXPECT_CALL(*client_write_buffer_, drain(_)).Times(AnyNumber());

  // Randomly write 1-20 bytes and read 1-30 bytes per loop.
  for (int i = 0; i < 50; ++i) {
    // The bytes to read this loop.
    int bytes_to_write = rand.random() % 20 + 1;
    // The bytes buffered at the beginning of this loop.
    bytes_buffered = new_bytes_buffered;
    // Bytes to flush upstream.
    int bytes_to_flush = std::min<int>(rand.random() % 30 + 1, bytes_to_write + bytes_buffered);
    // The number of bytes buffered at the end of this loop.
    new_bytes_buffered = bytes_buffered + bytes_to_write - bytes_to_flush;
    ENVOY_LOG_MISC(trace,
                   "Loop iteration {} bytes_to_write {} bytes_to_flush {} bytes_buffered is {} and "
                   "will be be {}",
                   i, bytes_to_write, bytes_to_flush, bytes_buffered, new_bytes_buffered);

    std::string data(bytes_to_write, 'a');
    Buffer::OwnedImpl buffer_to_write(data);

    // If the current bytes buffered plus the bytes we write this loop go over
    // the watermark and we're not currently above, we will get a callback for
    // going above.
    if (bytes_to_write + bytes_buffered > 10 && is_below) {
      ENVOY_LOG_MISC(trace, "Expect onAboveWriteBufferHighWatermark");
      EXPECT_CALL(client_callbacks_, onAboveWriteBufferHighWatermark());
      is_below = false;
      is_above = true;
    }
    // If after the bytes are flushed upstream the number of bytes remaining is
    // below the low watermark and the bytes were not previously below the low
    // watermark, expect the callback for going below.
    if (new_bytes_buffered <= 5 && is_above) {
      ENVOY_LOG_MISC(trace, "Expect onBelowWriteBufferLowWatermark");
      EXPECT_CALL(client_callbacks_, onBelowWriteBufferLowWatermark());
      is_below = true;
      is_above = false;
    }

    // Do the actual work. Write |buffer_to_write| bytes to the connection and
    // drain |bytes_to_flush| before having writev syscall fail with EAGAIN
    EXPECT_CALL(*client_write_buffer_, move(_))
        .WillOnce(Invoke(client_write_buffer_, &MockWatermarkBuffer::baseMove));
    EXPECT_CALL(os_sys_calls, send(_, _, _, _))
        .WillOnce([&](os_fd_t, void*, size_t, int) -> Api::SysCallSizeResult {
          client_write_buffer_->drain(bytes_to_flush);
          dispatcher_->exit();
          return {-1, SOCKET_ERROR_AGAIN};
        })
        .WillRepeatedly([&](os_fd_t, void*, size_t, int) -> Api::SysCallSizeResult {
          return {-1, SOCKET_ERROR_AGAIN};
        });

    client_connection_->write(buffer_to_write, false);
    dispatcher_->run(Event::Dispatcher::RunType::Block);
  }

  EXPECT_CALL(client_callbacks_, onBelowWriteBufferLowWatermark()).Times(AnyNumber());
  disconnect(true);
}

TEST_P(ConnectionImplTest, BindTest) {
  std::string address_string = TestUtility::getIpv4Loopback();
  if (GetParam() == Network::Address::IpVersion::v4) {
    source_address_ = Network::Address::InstanceConstSharedPtr{
        new Network::Address::Ipv4Instance(address_string, 0, nullptr)};
  } else {
    address_string = "::1";
    source_address_ = Network::Address::InstanceConstSharedPtr{
        new Network::Address::Ipv6Instance(address_string, 0, nullptr)};
  }
  setUpBasicConnection();
  connect();
  EXPECT_EQ(address_string,
            server_connection_->connectionInfoProvider().remoteAddress()->ip()->addressAsString());

  disconnect(true);
}

TEST_P(ConnectionImplTest, BindFromSocketTest) {
  std::string address_string = TestUtility::getIpv4Loopback();
  Address::InstanceConstSharedPtr new_source_address;
  if (GetParam() == Network::Address::IpVersion::v4) {
    new_source_address = Network::Address::InstanceConstSharedPtr{
        new Network::Address::Ipv4Instance(address_string, 0, nullptr)};
  } else {
    address_string = "::1";
    new_source_address = Network::Address::InstanceConstSharedPtr{
        new Network::Address::Ipv6Instance(address_string, 0, nullptr)};
  }
  auto option = std::make_shared<NiceMock<MockSocketOption>>();
  EXPECT_CALL(*option, setOption(_, Eq(envoy::config::core::v3::SocketOption::STATE_PREBIND)))
      .WillOnce([&](Socket& socket, envoy::config::core::v3::SocketOption::SocketState) {
        socket.connectionInfoProvider().setLocalAddress(new_source_address);
        return true;
      });

  socket_options_ = std::make_shared<Socket::Options>();
  socket_options_->emplace_back(std::move(option));
  setUpBasicConnection();
  connect();
  EXPECT_EQ(address_string,
            server_connection_->connectionInfoProvider().remoteAddress()->ip()->addressAsString());

  disconnect(true);
}

TEST_P(ConnectionImplTest, BindFailureTest) {
  // Swap the constraints from BindTest to create an address family mismatch.
  if (GetParam() == Network::Address::IpVersion::v6) {
    const std::string address_string = TestUtility::getIpv4Loopback();
    source_address_ = Network::Address::InstanceConstSharedPtr{
        new Network::Address::Ipv4Instance(address_string, 0, nullptr)};
  } else {
    const std::string address_string = "::1";
    source_address_ = Network::Address::InstanceConstSharedPtr{
        new Network::Address::Ipv6Instance(address_string, 0, nullptr)};
  }
  dispatcher_ = api_->allocateDispatcher("test_thread");
  socket_ = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
      Network::Test::getCanonicalLoopbackAddress(GetParam()));
  NiceMock<Network::MockListenerConfig> listener_config;
  Server::ThreadLocalOverloadStateOptRef overload_state;
  listener_ = std::make_unique<Network::TcpListenerImpl>(
      *dispatcher_, api_->randomGenerator(), runtime_, socket_, listener_callbacks_,
      listener_config.bindToPort(), listener_config.ignoreGlobalConnLimit(),
      listener_config.shouldBypassOverloadManager(),
      listener_config.maxConnectionsToAcceptPerSocketEvent(), overload_state);

  client_connection_ = dispatcher_->createClientConnection(
      socket_->connectionInfoProvider().localAddress(), source_address_,
      Network::Test::createRawBufferSocket(), nullptr, nullptr);

  MockConnectionStats connection_stats;
  client_connection_->setConnectionStats(connection_stats.toBufferStats());
  client_connection_->addConnectionCallbacks(client_callbacks_);
  EXPECT_CALL(connection_stats.bind_errors_, inc());
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::LocalClose));
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_THAT(client_connection_->transportFailureReason(), StartsWith("failed to bind to"));
}

// A client connection whose pre-bind socket option failed closes without connecting.
TEST_P(ConnectionImplTest, PreBindFailureSkipsConnect) {
  for (const bool skip_connect : {true, false}) {
    SCOPED_TRACE(skip_connect);
    TestScopedRuntime scoped_runtime;
    scoped_runtime.mergeValues(
        {{"envoy.reloadable_features.client_connection_skip_connect_after_local_error",
          skip_connect ? "true" : "false"}});
    dispatcher_ = api_->allocateDispatcher("test_thread");

    auto option = std::make_shared<NiceMock<MockSocketOption>>();
    EXPECT_CALL(*option, setOption(_, envoy::config::core::v3::SocketOption::STATE_PREBIND))
        .WillOnce(Return(false));
    auto options = std::make_shared<Socket::Options>();
    options->push_back(option);
    auto transport_socket = std::make_unique<NiceMock<MockTransportSocket>>();
    if (skip_connect) {
      EXPECT_CALL(*transport_socket, connect(_)).Times(0);
    } else {
      EXPECT_CALL(*transport_socket, connect(_)).WillOnce(Return(Api::SysCallIntResult{0, 0}));
    }

    ClientConnectionPtr client_connection =
        dispatcher_->createClientConnection(Network::Test::getCanonicalLoopbackAddress(GetParam()),
                                            nullptr, std::move(transport_socket), options, nullptr);
    StrictMock<MockConnectionCallbacks> callbacks;
    client_connection->addConnectionCallbacks(callbacks);
    client_connection->connect();
    if (skip_connect) {
      // Callers such as the TCP health checker read the local address before the close.
      const auto& local_address = client_connection->connectionInfoProvider().localAddress();
      ASSERT_NE(nullptr, local_address);
      ASSERT_NE(nullptr, local_address->ip());
      EXPECT_EQ(GetParam(), local_address->ip()->version());
      EXPECT_EQ(0, local_address->ip()->port());
      EXPECT_EQ("failed to apply pre-bind socket options",
                client_connection->transportFailureReason());
    }
    EXPECT_CALL(callbacks, onEvent(ConnectionEvent::LocalClose));
    dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  }
}

// A client connection whose bind failed closes without connecting, and still has a local address.
TEST_P(ConnectionImplTest, BindFailureSkipsConnect) {
  // Bind to an address of the other family, which fails.
  const Address::InstanceConstSharedPtr source_address =
      GetParam() == Network::Address::IpVersion::v6
          ? Address::InstanceConstSharedPtr{new Address::Ipv4Instance(
                TestUtility::getIpv4Loopback(), 0, nullptr)}
          : Address::InstanceConstSharedPtr{new Address::Ipv6Instance("::1", 0, nullptr)};
  dispatcher_ = api_->allocateDispatcher("test_thread");
  auto transport_socket = std::make_unique<NiceMock<MockTransportSocket>>();
  EXPECT_CALL(*transport_socket, connect(_)).Times(0);

  ClientConnectionPtr client_connection = dispatcher_->createClientConnection(
      Network::Test::getCanonicalLoopbackAddress(GetParam()), source_address,
      std::move(transport_socket), nullptr, nullptr);
  StrictMock<MockConnectionCallbacks> callbacks;
  client_connection->addConnectionCallbacks(callbacks);
  client_connection->connect();
  const auto& local_address = client_connection->connectionInfoProvider().localAddress();
  ASSERT_NE(nullptr, local_address);
  ASSERT_NE(nullptr, local_address->ip());
  EXPECT_EQ(GetParam(), local_address->ip()->version());
  EXPECT_THAT(client_connection->transportFailureReason(), StartsWith("failed to bind to"));
  EXPECT_CALL(callbacks, onEvent(ConnectionEvent::LocalClose));
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
}

// ReadOnCloseTest verifies that the read filter's onData function is invoked with available data
// when the connection is closed.
TEST_P(ConnectionImplTest, ReadOnCloseTest) {
  setUpBasicConnection();
  connect();

  // Close without flush immediately invokes this callback.
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::LocalClose));

  const int buffer_size = 32;
  Buffer::OwnedImpl data(std::string(buffer_size, 'a'));
  client_connection_->write(data, false);
  client_connection_->close(ConnectionCloseType::NoFlush);

  EXPECT_CALL(*read_filter_, onNewConnection());
  EXPECT_CALL(*read_filter_, onData(_, _))
      .Times(1)
      .WillOnce([&](Buffer::Instance& data, bool) -> FilterStatus {
        EXPECT_EQ(buffer_size, data.length());
        return FilterStatus::StopIteration;
      });

  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });

  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// EmptyReadOnCloseTest verifies that the read filter's onData function is not invoked on empty
// read events due to connection closure.
TEST_P(ConnectionImplTest, EmptyReadOnCloseTest) {
  setUpBasicConnection();
  connect();

  // Write some data and verify that the read filter's onData callback is invoked exactly once.
  const int buffer_size = 32;
  Buffer::OwnedImpl data(std::string(buffer_size, 'a'));
  EXPECT_CALL(*read_filter_, onNewConnection());
  EXPECT_CALL(*read_filter_, onData(_, _))
      .Times(1)
      .WillOnce([&](Buffer::Instance& data, bool) -> FilterStatus {
        EXPECT_EQ(buffer_size, data.length());
        dispatcher_->exit();
        return FilterStatus::StopIteration;
      });
  client_connection_->write(data, false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  disconnect(true);
}

// Test that a FlushWrite close immediately triggers a close after the write buffer is flushed.
TEST_P(ConnectionImplTest, FlushWriteCloseTest) {
  setUpBasicConnection();
  connect();

  InSequence s1;

  server_connection_->setDelayedCloseTimeout(std::chrono::milliseconds(100));

  std::shared_ptr<MockReadFilter> client_read_filter(new NiceMock<MockReadFilter>());
  client_connection_->addReadFilter(client_read_filter);

  NiceMockConnectionStats stats;
  server_connection_->setConnectionStats(stats.toBufferStats());

  Buffer::OwnedImpl data("data");
  server_connection_->write(data, false);

  // Server connection flushes the write and immediately closes the socket.
  // There shouldn't be a read/close race here (see issue #2929), since the client is blocked on
  // reading and the connection should close gracefully via FIN.

  EXPECT_CALL(stats.delayed_close_timeouts_, inc()).Times(0);
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  EXPECT_CALL(*client_read_filter, onData(BufferString("data"), false))
      .Times(1)
      .WillOnce([&]() -> FilterStatus {
        time_system_.advanceTimeAsyncImpl(std::chrono::milliseconds(50));
        dispatcher_->exit();
        return FilterStatus::StopIteration;
      });
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose));
  server_connection_->close(ConnectionCloseType::FlushWrite);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test that a FlushWriteAndDelay close causes Envoy to flush the write and wait for the
// client/peer to close (until a configured timeout which is not expected to trigger in this
// test).
//
// libevent does not provide early close notifications on the currently supported non-Linux
// builds, so the server connection is never notified of the close. For now, we have chosen to
// disable tests that rely on this behavior on macOS and Windows (see
// https://github.com/envoyproxy/envoy/pull/4299).
#if !defined(__APPLE__) && !defined(WIN32)
TEST_P(ConnectionImplTest, FlushWriteAndDelayCloseTest) {
  setUpBasicConnection();
  connect();

  InSequence s1;

  server_connection_->setDelayedCloseTimeout(std::chrono::milliseconds(100));

  std::shared_ptr<MockReadFilter> client_read_filter(new NiceMock<MockReadFilter>());
  client_connection_->addReadFilter(client_read_filter);

  NiceMockConnectionStats stats;
  server_connection_->setConnectionStats(stats.toBufferStats());

  Buffer::OwnedImpl data("Connection: Close");
  server_connection_->write(data, false);

  EXPECT_CALL(*client_read_filter, onData(BufferString("Connection: Close"), false))
      .Times(1)
      .WillOnce([&]() -> FilterStatus {
        // Advance time by 50ms; delayed close timer should _not_ trigger.
        time_system_.advanceTimeAsyncImpl(std::chrono::milliseconds(50));
        client_connection_->close(ConnectionCloseType::NoFlush);
        return FilterStatus::StopIteration;
      });

  // Client closes the connection so delayed close timer on the server conn should not fire.
  EXPECT_CALL(stats.delayed_close_timeouts_, inc()).Times(0);
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::LocalClose));
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose))
      .Times(1)
      .WillOnce([&]() -> void { dispatcher_->exit(); });
  server_connection_->close(ConnectionCloseType::FlushWriteAndDelay);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test that remote early close is not managed by the filter manager.
TEST_P(ConnectionImplTest, FlushWriteAndDelayRemoteCloseNotWithFilterManager) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connection_close_through_filter_manager", "true"}});
  setUpBasicConnection();
  connect();

  InSequence s1;

  server_connection_->setDelayedCloseTimeout(std::chrono::milliseconds(100));

  // We expect onData to be called when we send data.
  // We'll disable close and return StopIteration.
  EXPECT_CALL(*read_filter_, onData(_, _)).WillOnce([&](Buffer::Instance&, bool) -> FilterStatus {
    dispatcher_->exit();
    read_filter_->callbacks_->disableClose(true);
    return FilterStatus::StopIteration;
  });

  // Write some data from client to server to make sure read filter is active
  Buffer::OwnedImpl client_data("test data");
  client_connection_->write(client_data, false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  std::shared_ptr<MockReadFilter> client_read_filter(new NiceMock<MockReadFilter>());
  client_connection_->addReadFilter(client_read_filter);

  NiceMockConnectionStats stats;
  server_connection_->setConnectionStats(stats.toBufferStats());

  Buffer::OwnedImpl data("Connection: Close");
  server_connection_->write(data, false);

  EXPECT_CALL(*client_read_filter, onData(BufferString("Connection: Close"), false))
      .Times(1)
      .WillOnce([&]() -> FilterStatus {
        // Advance time by 1000ms; delayed close timer should _not_ trigger
        // since the close() is gated by the filter manager.
        time_system_.advanceTimeAsyncImpl(std::chrono::milliseconds(1000));
        client_connection_->close(ConnectionCloseType::NoFlush);
        return FilterStatus::StopIteration;
      });

  // Nothing should happen since the filter hasn't finished the close.
  server_connection_->close(ConnectionCloseType::FlushWriteAndDelay);

  // Client closes the connection so delayed close timer on the server conn should not fire.
  EXPECT_CALL(stats.delayed_close_timeouts_, inc()).Times(0);
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::LocalClose));

  // Early remote close.
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose))
      .Times(1)
      .WillOnce([&]() -> void { dispatcher_->exit(); });
  // File close event is not monitored until now.
  read_filter_->callbacks_->disableClose(false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}
#endif

// Test that a FlushWriteAndDelay close triggers a timeout which forces Envoy to close the
// connection when a client has not issued a close within the configured interval.
TEST_P(ConnectionImplTest, FlushWriteAndDelayCloseTimerTriggerTest) {
  setUpBasicConnection();
  connect();

  InSequence s1;

  // This timer will be forced to trigger by ensuring time advances by >50ms during the test.
  server_connection_->setDelayedCloseTimeout(std::chrono::milliseconds(50));

  std::shared_ptr<MockReadFilter> client_read_filter(new NiceMock<MockReadFilter>());
  client_connection_->addReadFilter(client_read_filter);

  NiceMockConnectionStats stats;
  server_connection_->setConnectionStats(stats.toBufferStats());

  Buffer::OwnedImpl data("Connection: Close");
  server_connection_->write(data, false);

  // The client _will not_ close the connection. Instead, expect the delayed close timer to
  // trigger on the server connection.
  EXPECT_CALL(*client_read_filter, onData(BufferString("Connection: Close"), false))
      .Times(1)
      .WillOnce([&]() -> FilterStatus {
        time_system_.advanceTimeAsyncImpl(std::chrono::milliseconds(100));
        return FilterStatus::StopIteration;
      });
  server_connection_->close(ConnectionCloseType::FlushWriteAndDelay);
  EXPECT_CALL(stats.delayed_close_timeouts_, inc());
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose))
      .Times(1)
      .WillOnce([&]() -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test that a close(FlushWrite) after a delayed close timer has been enabled via
// close(FlushWriteAndDelay) will trigger a socket close after the flush is complete.
TEST_P(ConnectionImplTest, FlushWriteAfterFlushWriteAndDelayWithPendingWrite) {
  setUpBasicConnection();
  connect();

  InSequence s1;
  // The actual timeout is insignificant, we just need to enable delayed close processing by
  // setting it to > 0.
  server_connection_->setDelayedCloseTimeout(std::chrono::milliseconds(50));

  std::shared_ptr<MockReadFilter> client_read_filter(new NiceMock<MockReadFilter>());
  client_connection_->addReadFilter(client_read_filter);
  NiceMockConnectionStats stats;
  server_connection_->setConnectionStats(stats.toBufferStats());

  Buffer::OwnedImpl data("Connection: Close");
  server_connection_->write(data, false);

  // The delayed close timer will be enabled by this call. Data in the write buffer hasn't been
  // flushed yet since the dispatcher has not run.
  server_connection_->close(ConnectionCloseType::FlushWriteAndDelay);
  // The timer won't be disabled but this close() overwrites the delayed close state such that a
  // successful flush will immediately close the socket.
  server_connection_->close(ConnectionCloseType::FlushWrite);

  // The socket close will happen as a result of the write flush and not due to the delayed close
  // timer triggering.
  EXPECT_CALL(stats.delayed_close_timeouts_, inc()).Times(0);
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  EXPECT_CALL(*client_read_filter, onData(BufferString("Connection: Close"), false))
      .Times(1)
      .WillOnce([&]() -> FilterStatus {
        time_system_.advanceTimeAsyncImpl(std::chrono::milliseconds(100));
        return FilterStatus::StopIteration;
      });
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose))
      .Times(1)
      .WillOnce([&]() -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test that a close(FlushWrite) triggers an immediate close when a delayed close timer has been
// enabled via a prior close(FlushWriteAndDelay).
TEST_P(ConnectionImplTest, FlushWriteAfterFlushWriteAndDelayWithoutPendingWrite) {
  setUpBasicConnection();
  connect();

  InSequence s1;
  // The actual timeout is insignificant, we just need to enable delayed close processing by
  // setting it to > 0.
  server_connection_->setDelayedCloseTimeout(std::chrono::milliseconds(50));

  std::shared_ptr<MockReadFilter> client_read_filter(new NiceMock<MockReadFilter>());
  client_connection_->addReadFilter(client_read_filter);
  NiceMockConnectionStats stats;
  server_connection_->setConnectionStats(stats.toBufferStats());

  Buffer::OwnedImpl data("Connection: Close");
  server_connection_->write(data, false);

  server_connection_->close(ConnectionCloseType::FlushWriteAndDelay);
  EXPECT_CALL(*client_read_filter, onData(BufferString("Connection: Close"), false))
      .Times(1)
      .WillOnce([&]() -> FilterStatus {
        dispatcher_->exit();
        return FilterStatus::StopIteration;
      });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // The write buffer has been flushed and a delayed close timer has been set. The socket close
  // will happen as part of the close() since the timeout is no longer required.
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  server_connection_->close(ConnectionCloseType::FlushWrite);
  EXPECT_CALL(stats.delayed_close_timeouts_, inc()).Times(0);
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose))
      .Times(1)
      .WillOnce([&]() -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test that delayed close processing can be disabled by setting the delayed close timeout
// interval to 0.
TEST_P(ConnectionImplTest, FlushWriteAndDelayConfigDisabledTest) {
  InSequence s1;

  NiceMock<MockConnectionCallbacks> callbacks;
  NiceMock<Event::MockDispatcher> dispatcher;
  EXPECT_CALL(dispatcher.buffer_factory_, createBuffer_(_, _, _))
      .WillRepeatedly([](absl::AnyInvocable<void()> below_low,
                         absl::AnyInvocable<void()> above_high,
                         absl::AnyInvocable<void()> above_overflow) -> Buffer::Instance* {
        return new Buffer::WatermarkBuffer(std::move(below_low), std::move(above_high),
                                           std::move(above_overflow));
      });
  IoHandlePtr io_handle = std::make_unique<Network::Test::IoSocketHandlePlatformImpl>(0);
  std::unique_ptr<Network::ConnectionImpl> server_connection(new Network::ConnectionImpl(
      dispatcher, std::make_unique<ConnectionSocketImpl>(std::move(io_handle), nullptr, nullptr),
      std::make_unique<NiceMock<MockTransportSocket>>(), stream_info_, true));

  // Ensure the delayed close timer is not created when the delayedCloseTimeout config value is
  // set to 0.
  server_connection->setDelayedCloseTimeout(std::chrono::milliseconds(0));
  EXPECT_CALL(dispatcher, createTimer_(_)).Times(0);

  NiceMockConnectionStats stats;
  server_connection->setConnectionStats(stats.toBufferStats());

  EXPECT_CALL(stats.delayed_close_timeouts_, inc()).Times(0);
  server_connection->close(ConnectionCloseType::FlushWriteAndDelay);
  // Advance time by a value larger than the delayed close timeout default (1000ms). This would
  // trigger the delayed close timer callback if set.
  time_system_.advanceTimeAsyncImpl(std::chrono::milliseconds(10000));

  // Since the delayed close timer never triggers, the connection never closes. Close it here to
  // end the test cleanly due to the (fd == -1) assert in ~ConnectionImpl().
  server_connection->close(ConnectionCloseType::NoFlush);
}

// Test that the delayed close timer is reset while write flushes are happening when a connection
// is in delayed close mode.
TEST_P(ConnectionImplTest, DelayedCloseTimerResetWithPendingWriteBufferFlushes) {
  ConnectionMocks mocks = createConnectionMocks();
  MockTransportSocket* transport_socket = mocks.transport_socket_.get();
  IoHandlePtr io_handle = std::make_unique<Network::Test::IoSocketHandlePlatformImpl>(0);
  auto server_connection = std::make_unique<Network::ConnectionImpl>(
      *mocks.dispatcher_,
      std::make_unique<ConnectionSocketImpl>(std::move(io_handle), nullptr, nullptr),
      std::move(mocks.transport_socket_), stream_info_, true);

#ifndef NDEBUG
  // Ignore timer enabled() calls used to check timer state in ASSERTs.
  EXPECT_CALL(*mocks.timer_, enabled()).Times(AnyNumber());
#endif

  InSequence s1;
  // The actual timeout is insignificant, we just need to enable delayed close processing by
  // setting it to > 0.
  auto timeout = std::chrono::milliseconds(100);
  server_connection->setDelayedCloseTimeout(timeout);

  EXPECT_CALL(*mocks.file_event_, activate(Event::FileReadyType::Write))
      .WillOnce(*mocks.file_ready_cb_);
  EXPECT_CALL(*transport_socket, doWrite(BufferString("data"), _))
      .WillOnce([&](Buffer::Instance&, bool) -> IoResult {
        // Do not drain the buffer and return 0 bytes processed to simulate backpressure.
        return IoResult{PostIoAction::KeepOpen, 0, false};
      });
  Buffer::OwnedImpl data("data");
  server_connection->write(data, false);

  EXPECT_CALL(*mocks.timer_, enableTimer(timeout, _));
  server_connection->close(ConnectionCloseType::FlushWriteAndDelay);

  // The write ready event cb (ConnectionImpl::onWriteReady()) will reset the timer to its
  // original timeout value to avoid triggering while the write buffer is being actively flushed.
  EXPECT_CALL(*transport_socket, doWrite(BufferString("data"), _))
      .WillOnce([&](Buffer::Instance& buffer, bool) -> IoResult {
        // Partial flush.
        uint64_t bytes_drained = 1;
        buffer.drain(bytes_drained);
        return IoResult{PostIoAction::KeepOpen, bytes_drained, false};
      });
  EXPECT_CALL(*mocks.timer_, enableTimer(timeout, _));
  EXPECT_OK((*mocks.file_ready_cb_)(Event::FileReadyType::Write));

  EXPECT_CALL(*transport_socket, doWrite(BufferString("ata"), _))
      .WillOnce([&](Buffer::Instance& buffer, bool) -> IoResult {
        // Flush the entire buffer.
        uint64_t bytes_drained = buffer.length();
        buffer.drain(buffer.length());
        return IoResult{PostIoAction::KeepOpen, bytes_drained, false};
      });
  EXPECT_CALL(*mocks.timer_, enableTimer(timeout, _));
  EXPECT_OK((*mocks.file_ready_cb_)(Event::FileReadyType::Write));

  // Force the delayed close timeout to trigger so the connection is cleaned up.
  mocks.timer_->invokeCallback();
}

// Test that the delayed close timer is not reset by spurious fd Write events that either consume 0
// bytes from the output buffer or are delivered after close(FlushWriteAndDelay).
TEST_P(ConnectionImplTest, IgnoreSpuriousFdWriteEventsDuringFlushWriteAndDelay) {
  ConnectionMocks mocks = createConnectionMocks();
  MockTransportSocket* transport_socket = mocks.transport_socket_.get();
  IoHandlePtr io_handle = std::make_unique<Network::Test::IoSocketHandlePlatformImpl>(0);
  auto server_connection = std::make_unique<Network::ConnectionImpl>(
      *mocks.dispatcher_,
      std::make_unique<ConnectionSocketImpl>(std::move(io_handle), nullptr, nullptr),
      std::move(mocks.transport_socket_), stream_info_, true);

#ifndef NDEBUG
  // Ignore timer enabled() calls used to check timer state in ASSERTs.
  EXPECT_CALL(*mocks.timer_, enabled()).Times(AnyNumber());
#endif

  InSequence s1;
  // The actual timeout is insignificant, we just need to enable delayed close processing by
  // setting it to > 0.
  auto timeout = std::chrono::milliseconds(100);
  server_connection->setDelayedCloseTimeout(timeout);

  EXPECT_CALL(*mocks.file_event_, activate(Event::FileReadyType::Write))
      .WillOnce(*mocks.file_ready_cb_);
  EXPECT_CALL(*transport_socket, doWrite(BufferString("data"), _))
      .WillOnce([&](Buffer::Instance&, bool) -> IoResult {
        // Do not drain the buffer and return 0 bytes processed to simulate backpressure.
        return IoResult{PostIoAction::KeepOpen, 0, false};
      });
  Buffer::OwnedImpl data("data");
  server_connection->write(data, false);

  EXPECT_CALL(*mocks.timer_, enableTimer(timeout, _));
  server_connection->close(ConnectionCloseType::FlushWriteAndDelay);

  // The write ready event cb (ConnectionImpl::onWriteReady()) will reset the timer to its
  // original timeout value to avoid triggering while the write buffer is being actively flushed.
  EXPECT_CALL(*transport_socket, doWrite(BufferString("data"), _))
      .WillOnce([&](Buffer::Instance& buffer, bool) -> IoResult {
        // Partial flush.
        uint64_t bytes_drained = 1;
        buffer.drain(bytes_drained);
        return IoResult{PostIoAction::KeepOpen, bytes_drained, false};
      });
  EXPECT_CALL(*mocks.timer_, enableTimer(timeout, _));
  EXPECT_OK((*mocks.file_ready_cb_)(Event::FileReadyType::Write));

  // Handle a write event and drain 0 bytes from the buffer. Verify that the timer is not reset.
  EXPECT_CALL(*transport_socket, doWrite(BufferString("ata"), _))
      .WillOnce([&](Buffer::Instance&, bool) -> IoResult {
        // Don't consume any bytes.
        return IoResult{PostIoAction::KeepOpen, 0, false};
      });
  EXPECT_CALL(*mocks.timer_, enableTimer(timeout, _)).Times(0);
  EXPECT_OK((*mocks.file_ready_cb_)(Event::FileReadyType::Write));

  // Handle a write event and drain the remainder of the buffer. Verify that the timer is reset.
  EXPECT_CALL(*transport_socket, doWrite(BufferString("ata"), _))
      .WillOnce([&](Buffer::Instance& buffer, bool) -> IoResult {
        // Flush the entire buffer.
        ASSERT(buffer.length() > 0);
        uint64_t bytes_drained = buffer.length();
        buffer.drain(buffer.length());
        EXPECT_EQ(server_connection->state(), Connection::State::Closing);
        return IoResult{PostIoAction::KeepOpen, bytes_drained, false};
      });
  EXPECT_CALL(*mocks.timer_, enableTimer(timeout, _));
  EXPECT_OK((*mocks.file_ready_cb_)(Event::FileReadyType::Write));

  // Handle a write event after entering the half-closed state. Verify that the timer is not reset
  // because write consumed 0 bytes from the empty buffer.
  EXPECT_CALL(*transport_socket, doWrite(BufferString(""), _))
      .WillOnce([&](Buffer::Instance&, bool) -> IoResult {
        EXPECT_EQ(server_connection->state(), Connection::State::Closing);
        return IoResult{PostIoAction::KeepOpen, 0, false};
      });
  EXPECT_CALL(*mocks.timer_, enableTimer(timeout, _)).Times(0);
  EXPECT_OK((*mocks.file_ready_cb_)(Event::FileReadyType::Write));

  // Handle a write event that somehow drains bytes from an empty output buffer. Since
  // some bytes were consumed, the timer is reset.
  EXPECT_CALL(*transport_socket, doWrite(BufferString(""), _))
      .WillOnce([&](Buffer::Instance&, bool) -> IoResult {
        EXPECT_EQ(server_connection->state(), Connection::State::Closing);
        return IoResult{PostIoAction::KeepOpen, 1, false};
      });
  EXPECT_CALL(*mocks.timer_, enableTimer(timeout, _));
  EXPECT_OK((*mocks.file_ready_cb_)(Event::FileReadyType::Write));

  // Force the delayed close timeout to trigger so the connection is cleaned up.
  mocks.timer_->invokeCallback();
}

// Test that tearing down the connection will disable the delayed close timer.
TEST_P(ConnectionImplTest, DelayedCloseTimeoutDisableOnSocketClose) {
  ConnectionMocks mocks = createConnectionMocks();
  MockTransportSocket* transport_socket = mocks.transport_socket_.get();
  IoHandlePtr io_handle = std::make_unique<Network::Test::IoSocketHandlePlatformImpl>(0);
  auto server_connection = std::make_unique<Network::ConnectionImpl>(
      *mocks.dispatcher_,
      std::make_unique<ConnectionSocketImpl>(std::move(io_handle), nullptr, nullptr),
      std::move(mocks.transport_socket_), stream_info_, true);

  InSequence s1;

  // The actual timeout is insignificant, we just need to enable delayed close processing by
  // setting it to > 0.
  server_connection->setDelayedCloseTimeout(std::chrono::milliseconds(100));

  Buffer::OwnedImpl data("data");
  EXPECT_CALL(*mocks.file_event_, activate(Event::FileReadyType::Write))
      .WillOnce(*mocks.file_ready_cb_);
  // The buffer must be drained when write() is called on the connection to allow the close() to
  // enable the timer.
  EXPECT_CALL(*transport_socket, doWrite(BufferString("data"), _))
      .WillOnce([&](Buffer::Instance& buffer, bool) -> IoResult {
        buffer.drain(buffer.length());
        return IoResult{PostIoAction::KeepOpen, buffer.length(), false};
      });
  server_connection->write(data, false);
  EXPECT_CALL(*mocks.timer_, enableTimer(_, _));
  // Enable the delayed close timer.
  server_connection->close(ConnectionCloseType::FlushWriteAndDelay);
  EXPECT_CALL(*mocks.timer_, disableTimer());
  // This close() will call closeSocket(), which should disable the timer to avoid triggering it
  // after the connection's data structures have been reset.
  server_connection->close(ConnectionCloseType::NoFlush);
}

// Test that the delayed close timeout callback is resilient to connection teardown edge cases.
TEST_P(ConnectionImplTest, DelayedCloseTimeoutNullStats) {
  ConnectionMocks mocks = createConnectionMocks();
  MockTransportSocket* transport_socket = mocks.transport_socket_.get();
  IoHandlePtr io_handle = std::make_unique<Network::Test::IoSocketHandlePlatformImpl>(0);
  auto server_connection = std::make_unique<Network::ConnectionImpl>(
      *mocks.dispatcher_,
      std::make_unique<ConnectionSocketImpl>(std::move(io_handle), nullptr, nullptr),
      std::move(mocks.transport_socket_), stream_info_, true);

  InSequence s1;

  // The actual timeout is insignificant, we just need to enable delayed close processing by
  // setting it to > 0.
  server_connection->setDelayedCloseTimeout(std::chrono::milliseconds(100));

  // NOTE: Avoid providing stats storage to the connection via setConnectionStats(). This
  // guarantees that connection_stats_ is a nullptr and that the callback resiliency validation
  // below tests that edge case.

  Buffer::OwnedImpl data("data");
  EXPECT_CALL(*mocks.file_event_, activate(Event::FileReadyType::Write))
      .WillOnce(*mocks.file_ready_cb_);
  // The buffer must be drained when write() is called on the connection to allow the close() to
  // enable the timer.
  EXPECT_CALL(*transport_socket, doWrite(BufferString("data"), _))
      .WillOnce([&](Buffer::Instance& buffer, bool) -> IoResult {
        buffer.drain(buffer.length());
        return IoResult{PostIoAction::KeepOpen, buffer.length(), false};
      });
  server_connection->write(data, false);

  EXPECT_CALL(*mocks.timer_, enableTimer(_, _));
  server_connection->close(ConnectionCloseType::FlushWriteAndDelay);
  EXPECT_CALL(*mocks.timer_, disableTimer());
  // The following close() will call closeSocket() and reset internal data structures such as
  // stats.
  server_connection->close(ConnectionCloseType::NoFlush);
}

// Test DumpState methods.
TEST_P(ConnectionImplTest, NetworkSocketDumpsWithoutAllocatingMemory) {
  std::array<char, 1024> buffer;
  OutputBufferStream ostream{buffer.data(), buffer.size()};
  IoHandlePtr io_handle = std::make_unique<Network::Test::IoSocketHandlePlatformImpl>(0);
  Address::InstanceConstSharedPtr server_addr;
  Address::InstanceConstSharedPtr local_addr;
  if (GetParam() == Network::Address::IpVersion::v4) {
    server_addr = Network::Address::InstanceConstSharedPtr{
        new Network::Address::Ipv4Instance("1.1.1.1", 80, nullptr)};
    local_addr = Network::Address::InstanceConstSharedPtr{
        new Network::Address::Ipv4Instance("1.2.3.4", 56789, nullptr)};
  } else {
    server_addr = Network::Address::InstanceConstSharedPtr{
        new Network::Address::Ipv6Instance("::1", 80, nullptr)};
    local_addr = Network::Address::InstanceConstSharedPtr{
        new Network::Address::Ipv6Instance("::1:2:3:4", 56789, nullptr)};
  }

  auto connection_socket =
      std::make_unique<ConnectionSocketImpl>(std::move(io_handle), local_addr, server_addr);
  connection_socket->setRequestedServerName("envoyproxy.io");

  // Start measuring memory and dump state.
  Memory::TestUtil::MemoryTest memory_test;
  connection_socket->dumpState(ostream, 0);
  EXPECT_EQ(memory_test.consumedBytes(), 0);

  // Check socket dump
  const auto contents = ostream.contents();
  EXPECT_THAT(contents, HasSubstr("ListenSocketImpl"));
  EXPECT_THAT(contents, HasSubstr("transport_protocol_: "));
  EXPECT_THAT(contents, HasSubstr("ConnectionInfoSetterImpl"));
  if (GetParam() == Network::Address::IpVersion::v4) {
    EXPECT_THAT(
        contents,
        HasSubstr(
            "remote_address_: 1.1.1.1:80, direct_remote_address_: 1.1.1.1:80, local_address_: "
            "1.2.3.4:56789, server_name_: envoyproxy.io"));
  } else {
    EXPECT_THAT(
        contents,
        HasSubstr("remote_address_: [::1]:80, direct_remote_address_: [::1]:80, local_address_: "
                  "[::1:2:3:4]:56789, server_name_: envoyproxy.io"));
  }
}

TEST_P(ConnectionImplTest, NetworkConnectionDumpsWithoutAllocatingMemory) {
  std::array<char, 1024> buffer;
  OutputBufferStream ostream{buffer.data(), buffer.size()};
  ConnectionMocks mocks = createConnectionMocks(false);
  IoHandlePtr io_handle = std::make_unique<Network::Test::IoSocketHandlePlatformImpl>(0);

  auto server_connection = std::make_unique<Network::ServerConnectionImpl>(
      *mocks.dispatcher_,
      std::make_unique<ConnectionSocketImpl>(std::move(io_handle), nullptr, nullptr),
      std::move(mocks.transport_socket_), stream_info_);

  // Start measuring memory and dump state.
  Memory::TestUtil::MemoryTest memory_test;
  server_connection->dumpState(ostream, 0);
  EXPECT_EQ(memory_test.consumedBytes(), 0);

  // Check connection data
  EXPECT_THAT(ostream.contents(), HasSubstr("ConnectionImpl"));
  EXPECT_THAT(ostream.contents(),
              HasSubstr("connecting_: 0, bind_error_: 0, state(): Open, read_buffer_limit_: 0, "
                        "in_write_ready_: 0, flushing_before_secure_transport_: 0, "
                        "secure_transport_started_: 0, write_buffer_->length(): 0"));
  // Check socket starts dumping
  EXPECT_THAT(ostream.contents(), HasSubstr("ListenSocketImpl"));

  server_connection->close(ConnectionCloseType::NoFlush);
}

TEST_P(ConnectionImplTest, SetSocketOptionTest) {
  setUpBasicConnection();

  {
    Api::MockOsSysCalls os_sys_calls_;
    EXPECT_CALL(os_sys_calls_, setsockopt_(_, 1, 2, _, sizeof(int))).WillOnce(Return(0));
    TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls{&os_sys_calls_};

    Envoy::Network::SocketOptionName sockopt_name = ENVOY_MAKE_SOCKET_OPTION_NAME(1, 2);

    int val = 1;
    absl::Span<uint8_t> sockopt_val(reinterpret_cast<uint8_t*>(&val), sizeof(val));
    EXPECT_TRUE(client_connection_->setSocketOption(sockopt_name, sockopt_val));

    absl::string_view sockopt_str{reinterpret_cast<char*>(&val), sizeof(val)};
    SocketOptionImpl expected_opt(sockopt_name, sockopt_str);
    std::vector<uint8_t> expected_key;
    expected_opt.hashKey(expected_key);

    auto options = client_connection_->socketOptions();
    bool opt_found = false;
    for (const std::shared_ptr<const Socket::Option>& opt : *options) {
      std::vector<uint8_t> key;
      opt->hashKey(key);
      EXPECT_EQ(key, expected_key);
      if (key == expected_key) {
        opt_found = true;
      }
    }

    EXPECT_TRUE(opt_found);
  }

  disconnect(false);
}

TEST_P(ConnectionImplTest, SetSocketOptionFailedTest) {
  setUpBasicConnection();

  {
    Api::MockOsSysCalls os_sys_calls_;
    EXPECT_CALL(os_sys_calls_, setsockopt_(_, 1, 2, _, sizeof(int))).WillOnce(Return(1));
    TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls{&os_sys_calls_};

    Envoy::Network::SocketOptionName sockopt_name = ENVOY_MAKE_SOCKET_OPTION_NAME(1, 2);

    int val = 1;
    absl::Span<uint8_t> sockopt_val(reinterpret_cast<uint8_t*>(&val), sizeof(val));
    EXPECT_FALSE(client_connection_->setSocketOption(sockopt_name, sockopt_val));
  }

  disconnect(false);
}

class FakeReadFilter : public Network::ReadFilter {
public:
  FakeReadFilter() = default;
  ~FakeReadFilter() override {
    EXPECT_TRUE(callbacks_ != nullptr);
    // The purpose is to verify that when FilterManager is destructed, ConnectionSocketImpl is not
    // destructed, and ConnectionSocketImpl can still be accessed via ReadFilterCallbacks.
    EXPECT_TRUE(callbacks_->connection().state() != Network::Connection::State::Open);
  }

  Network::FilterStatus onData(Buffer::Instance& data, bool) override {
    data.drain(data.length());
    return Network::FilterStatus::Continue;
  }

  Network::FilterStatus onNewConnection() override { return Network::FilterStatus::Continue; }

  void initializeReadFilterCallbacks(ReadFilterCallbacks& callbacks) override {
    callbacks_ = &callbacks;
  }

private:
  ReadFilterCallbacks* callbacks_{nullptr};
};

class ConnectionImplCloseTest : public ConnectionImplTest {
public:
  void setUpBasicFilterChain() {
    setUpBasicConnectionWithAddress(Network::Test::getCanonicalLoopbackAddress(GetParam()));
    client_read_filter_ = std::make_shared<NiceMock<MockReadFilter>>();
    client_connection_->addReadFilter(client_read_filter_);
    connect();
  }

  std::shared_ptr<MockReadFilter> client_read_filter_;
};

INSTANTIATE_TEST_SUITE_P(IpVersions, ConnectionImplCloseTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

// Test that by default close doesn't go through the filter manager
TEST_P(ConnectionImplCloseTest, DefaultCloseSkipsFilterManager) {
  setUpBasicFilterChain();

  // By default, enable_close_through_filter_manager_ is false
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  server_connection_->close(ConnectionCloseType::NoFlush);

  // We should see the local close propagate to the client side
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test that when enabled, close goes through the filter manager
// except for Abort, NoFlush, and AbortReset.
TEST_P(ConnectionImplCloseTest, EnabledCloseGoesViaFilterManager) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connection_close_through_filter_manager", "true"}});
  setUpBasicFilterChain();
  bool filter_invoked = false;

  // We expect onData to be called when we send data.
  // We'll disable close and return StopIteration.
  EXPECT_CALL(*read_filter_, onData(_, _)).WillOnce([&](Buffer::Instance&, bool) -> FilterStatus {
    filter_invoked = true;
    dispatcher_->exit();
    read_filter_->callbacks_->disableClose(true);
    return FilterStatus::StopIteration;
  });

  // Write some data from client to server to make sure read filter is active.
  Buffer::OwnedImpl data("test data");
  client_connection_->write(data, false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Verify the filter was invoked
  EXPECT_TRUE(filter_invoked);

  // Attempt to close the connection - if using filter manager,
  // this will be held by the disableClose(true).
  server_connection_->close(ConnectionCloseType::FlushWrite);

  // Connection should still be open because filter returned StopIteration and
  // disableClose() is called. This is our proof that filter manager was used.
  EXPECT_EQ(server_connection_->state(), Connection::State::Open);

  // Now allow the close to complete by continuing
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  read_filter_->callbacks_->continueReading();
  read_filter_->callbacks_->disableClose(false);

  // Client should see the close.
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test that when disabled by runtime guard, the close will not go through
// the filter manager.
TEST_P(ConnectionImplCloseTest, IgnoreDisableCloseViaFilterManagerRuntime) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connection_close_through_filter_manager", "false"}});
  setUpBasicFilterChain();
  bool filter_invoked = false;

  // We expect onData to be called when we send data.
  // We'll disable close and return StopIteration.
  EXPECT_CALL(*read_filter_, onData(_, _))
      .WillOnce([&](Buffer::Instance& buffer, bool) -> FilterStatus {
        filter_invoked = true;
        buffer.drain(buffer.length());
        dispatcher_->exit();
        read_filter_->callbacks_->disableClose(true);
        return FilterStatus::StopIteration;
      });

  // Write some data from client to server to make sure read filter is active.
  Buffer::OwnedImpl data("test data");
  client_connection_->write(data, false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Verify the filter was invoked
  EXPECT_TRUE(filter_invoked);

  // Attempt to close the connection - if using filter manager,
  // this will be held by the disableClose(true).
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  server_connection_->close(ConnectionCloseType::FlushWrite);

  // Connection should be closing since the runtime guard is false.
  EXPECT_EQ(server_connection_->state(), Connection::State::Closed);

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose))
      .Times(1)
      .WillOnce([&]() -> void { dispatcher_->exit(); });
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test Abort type bypasses filter manager.
TEST_P(ConnectionImplCloseTest, AbortBypassesFilterManager) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connection_close_through_filter_manager", "true"}});

  setUpBasicFilterChain();

  // Verify that Abort type bypasses filter manager and closes immediately.
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  server_connection_->close(ConnectionCloseType::Abort);

  // Client should see the close.
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test NoFlush type bypasses filter manager.
TEST_P(ConnectionImplCloseTest, NoFlushBypassesFilterManager) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connection_close_through_filter_manager", "true"}});

  setUpBasicFilterChain();

  // Verify that NoFlush type bypasses filter manager
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  server_connection_->close(ConnectionCloseType::NoFlush);

  // Client should see the close
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test Abort with pending data - data should be discarded.
TEST_P(ConnectionImplCloseTest, AbortWithPendingData) {
  setUpBasicFilterChain();
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connection_close_through_filter_manager", "true"}});

  // Write data that should be discarded with Abort
  Buffer::OwnedImpl data("data that should be discarded");
  server_connection_->write(data, false);

  // Abort should discard pending data and close immediately
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  server_connection_->close(ConnectionCloseType::Abort);

  // Client should see close without receiving the data
  EXPECT_CALL(*read_filter_, onData(_, _)).Times(0);
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test AbortReset close type
TEST_P(ConnectionImplCloseTest, AbortResetCloseBehavior) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connection_close_through_filter_manager", "true"}});
  setUpBasicFilterChain();

  // Even with filter manager enabled, AbortReset should always bypass it.
  // Verify AbortReset bypasses filter manager
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  server_connection_->close(ConnectionCloseType::AbortReset);

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test that close with FlushWriteAndDelay is gated by the filter manager.
TEST_P(ConnectionImplCloseTest, FlushWriteAndDelayThroughFilterManager) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connection_close_through_filter_manager", "true"}});

  setUpBasicFilterChain();
  bool filter_invoked = false;

  server_connection_->setDelayedCloseTimeout(std::chrono::milliseconds(1000));

  // We expect onData to be called when we send data.
  // We'll disable close and return StopIteration.
  EXPECT_CALL(*read_filter_, onData(_, _)).WillOnce([&](Buffer::Instance&, bool) -> FilterStatus {
    filter_invoked = true;
    dispatcher_->exit();
    read_filter_->callbacks_->disableClose(true);
    return FilterStatus::StopIteration;
  });

  // Write some data from client to server to make sure read filter is active
  Buffer::OwnedImpl data("test data");
  client_connection_->write(data, false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_TRUE(filter_invoked);

  server_connection_->close(ConnectionCloseType::FlushWriteAndDelay);

  // Verify connection is in Open state since it is closing through filter manager.
  EXPECT_EQ(server_connection_->state(), Connection::State::Open);

  // Now allow the filter to continue, which should allow the delayed close to progress
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  read_filter_->callbacks_->disableClose(false);
  time_system_.advanceTimeAsyncImpl(std::chrono::milliseconds(1100));

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });

  // Run the event loop until the close completes
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test no more write() is allowed when the connection is pending remote close.
TEST_P(ConnectionImplCloseTest, RemoteCloseThroughFilterManagerNoMoreWrite) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connection_close_through_filter_manager", "true"}});
  setUpBasicFilterChain();

  // We expect onData to be called when we send data.
  // We'll disable close and return StopIteration.
  EXPECT_CALL(*read_filter_, onData(_, _)).WillOnce([&](Buffer::Instance&, bool) -> FilterStatus {
    dispatcher_->exit();
    read_filter_->callbacks_->disableClose(true);
    return FilterStatus::StopIteration;
  });

  // Write some data from client to server to make sure read filter is active
  Buffer::OwnedImpl data("data");
  client_connection_->write(data, false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Client close the connection.
  disconnect(false);

  // Verify connection is in Open state since it is closing through filter manager.
  EXPECT_EQ(server_connection_->state(), Connection::State::Open);

  // Customized data cannot be written to the socket.
  Buffer::OwnedImpl dead_data("test data");
  server_connection_->write(dead_data, false);
  EXPECT_TRUE(dead_data.length() == 9);

  // Now allow the filter to continue.
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  read_filter_->callbacks_->disableClose(false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test no more injectWriteDataToFilterChain() is allowed when the connection
// is pending remote close.
TEST_P(ConnectionImplCloseTest, RemoteCloseThroughFilterManagerWithRawWrite) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connection_close_through_filter_manager", "true"}});
  setUpBasicFilterChain();

  // We expect onData to be called when we send data.
  // We'll disable close and return StopIteration.
  EXPECT_CALL(*read_filter_, onData(_, _)).WillOnce([&](Buffer::Instance&, bool) -> FilterStatus {
    dispatcher_->exit();
    read_filter_->callbacks_->disableClose(true);
    return FilterStatus::StopIteration;
  });

  // Write some data from client to server to make sure read filter is active
  Buffer::OwnedImpl data("test data");
  client_connection_->write(data, false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Client close the connection.
  disconnect(false);

  // Verify connection is in Open state since it is closing through filter manager.
  EXPECT_EQ(server_connection_->state(), Connection::State::Open);

  Buffer::OwnedImpl dead_data("test data");
  write_filter_->write_callbacks_->injectWriteDataToFilterChain(dead_data, false);
  EXPECT_TRUE(dead_data.length() == 9);

  // Now allow the filter to continue.
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  read_filter_->callbacks_->disableClose(false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test that injectWriteDataToFilterChain is allowed during LocalClose.
TEST_P(ConnectionImplCloseTest, LocalCloseThroughFilterManagerWithRawWrite) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connection_close_through_filter_manager", "true"}});
  setUpBasicFilterChain();

  // We expect onData to be called when we send data.
  // We'll disable close and return StopIteration.
  EXPECT_CALL(*read_filter_, onData(_, _)).WillOnce([&](Buffer::Instance&, bool) -> FilterStatus {
    dispatcher_->exit();
    read_filter_->callbacks_->disableClose(true);
    return FilterStatus::StopIteration;
  });

  // Write some data from client to server to make sure read filter is active
  Buffer::OwnedImpl data("test data");
  client_connection_->write(data, false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  server_connection_->close(ConnectionCloseType::FlushWrite);

  // Verify connection is in Open state since it is closing through filter manager.
  EXPECT_EQ(server_connection_->state(), Connection::State::Open);

  // Write filter can still inject data.
  Buffer::OwnedImpl inject_data("test data");
  write_filter_->write_callbacks_->injectWriteDataToFilterChain(inject_data, false);
  EXPECT_TRUE(inject_data.length() == 0);

  // Verify that client can still get the data.
  EXPECT_CALL(*client_read_filter_, onData(BufferString("test data"), _))
      .WillOnce([&](Buffer::Instance&, bool) -> FilterStatus {
        dispatcher_->exit();
        return FilterStatus::Continue;
      });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Now allow the filter to continue.
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  read_filter_->callbacks_->disableClose(false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test that close goes through the filter manager and no more write()
// is allowed when the close is pending.
TEST_P(ConnectionImplCloseTest, LocalCloseThroughFilterManagerNoMoreWrite) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connection_close_through_filter_manager", "true"}});
  setUpBasicFilterChain();
  bool filter_invoked = false;

  // We expect onData to be called when we send data.
  // We'll disable close and return StopIteration.
  EXPECT_CALL(*read_filter_, onData(_, _)).WillOnce([&](Buffer::Instance&, bool) -> FilterStatus {
    filter_invoked = true;
    dispatcher_->exit();
    read_filter_->callbacks_->disableClose(true);
    return FilterStatus::StopIteration;
  });

  // Write some data from client to server to make sure read filter is active.
  Buffer::OwnedImpl data("test data");
  client_connection_->write(data, false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Verify the filter was invoked
  EXPECT_TRUE(filter_invoked);

  // Attempt to close the connection - if using filter manager,
  // this will be held by the disableClose and StopIteration return.
  server_connection_->close(ConnectionCloseType::FlushWrite);

  // Connection should still be open because filter returned StopIteration and
  // disableClose is called. This is our proof that filter manager was used.
  EXPECT_EQ(server_connection_->state(), Connection::State::Open);

  // dead_data will not be passed to the socket when we are waiting for local close.
  Buffer::OwnedImpl dead_data("test data");
  server_connection_->write(dead_data, false);
  EXPECT_TRUE(dead_data.length() == 9);

  // Now allow the close to complete by continuing
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  read_filter_->callbacks_->continueReading();
  read_filter_->callbacks_->disableClose(false);

  // Client should see the close.
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test that we don't read from socket when connection is closing through filter manager.
TEST_P(ConnectionImplCloseTest, SkipReadWhenClosingThroughFilterManager) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connection_close_through_filter_manager", "true"}});
  setUpBasicFilterChain();
  bool filter_invoked = false;

  EXPECT_CALL(*read_filter_, onData(_, _)).WillOnce([&](Buffer::Instance&, bool) -> FilterStatus {
    filter_invoked = true;
    dispatcher_->exit();
    read_filter_->callbacks_->disableClose(true);
    return FilterStatus::StopIteration;
  });

  // Write some data from client to server to make sure read filter is active.
  Buffer::OwnedImpl data("test data");
  client_connection_->write(data, false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  EXPECT_TRUE(filter_invoked);

  // Initiate connection close - which should be held by the disableClose and StopIteration.
  server_connection_->close(ConnectionCloseType::FlushWrite);

  // Verify connection is in Open state since it is closing through filter manager.
  EXPECT_EQ(server_connection_->state(), Connection::State::Open);

  // The connection is now in the process of closing through filter manager
  // Send more data from client - this should NOT trigger onData again because
  // filter_manager_.closingThroughFilterManager() is true.
  EXPECT_CALL(*read_filter_, onData(_, _))
      .Times(0); // This is the key expectation - onData should NOT be called.

  Buffer::OwnedImpl more_data("more data that should be ignored");
  client_connection_->write(more_data, false);

  // Run event loop to process the data - but the filter's onData should not be called.
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  // Now allow the filter to continue, which should allow the close to progress.
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose));
  read_filter_->callbacks_->disableClose(false);

  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });

  // Run the event loop until the close completes.
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test both half closes with close through filter manager enabled.
// RemoteClose is invoked since write path is half closed at first.
TEST_P(ConnectionImplCloseTest, HalfCloseRemoteWithFilterManager) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connection_close_through_filter_manager", "true"}});
  setUpBasicFilterChain();
  bool filter_invoked = false;

  server_connection_->enableHalfClose(true);
  client_connection_->enableHalfClose(true);

  // We expect onData to be called when we send data.
  // We'll disable close and return StopIteration.
  EXPECT_CALL(*read_filter_, onData(_, _)).WillOnce([&](Buffer::Instance&, bool) -> FilterStatus {
    filter_invoked = true;
    dispatcher_->exit();
    read_filter_->callbacks_->disableClose(true);
    return FilterStatus::StopIteration;
  });

  // Write some data from client to server to make sure read filter is active.
  Buffer::OwnedImpl data("test data");
  client_connection_->write(data, false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Verify the filter was invoked
  EXPECT_TRUE(filter_invoked);

  // Half-close the connection - this will be gated by the filter manager.
  // Client will get the remote close event since server is done the write.
  Buffer::OwnedImpl empty_buffer;
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose));
  server_connection_->write(empty_buffer, true);

  // We expect onData to be called when we send data.
  // We'll disable close and return StopIteration.
  EXPECT_CALL(*read_filter_, onData(_, _)).WillOnce([&](Buffer::Instance&, bool) -> FilterStatus {
    dispatcher_->exit();
    read_filter_->callbacks_->disableClose(true);
    return FilterStatus::StopIteration;
  });

  // Write some data from client to server to make sure read filter is active.
  Buffer::OwnedImpl end_data("ending data");
  client_connection_->write(end_data, true);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Verify connection is in Open state even both ways are half closed.
  EXPECT_EQ(server_connection_->state(), Connection::State::Open);

  // Now allow the socket close.
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  read_filter_->callbacks_->disableClose(false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

// Test both half closes with close through filter manager enabled.
// LocalClose is invoked since read path is half closed at first.
TEST_P(ConnectionImplCloseTest, HalfCloseLocalWithFilterManager) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connection_close_through_filter_manager", "true"}});
  setUpBasicFilterChain();
  bool filter_invoked = false;

  server_connection_->enableHalfClose(true);
  client_connection_->enableHalfClose(true);

  // We expect onData to be called when we send data.
  // We'll disable close and return StopIteration.
  EXPECT_CALL(*read_filter_, onData(_, _)).WillOnce([&](Buffer::Instance&, bool) -> FilterStatus {
    filter_invoked = true;
    dispatcher_->exit();
    read_filter_->callbacks_->disableClose(true);
    return FilterStatus::StopIteration;
  });

  // Write some data from client to server to make sure read filter is active.
  Buffer::OwnedImpl data("test data");
  client_connection_->write(data, false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Verify the filter was invoked.
  EXPECT_TRUE(filter_invoked);

  // First, client sends its half-close (end_stream=true)
  // We expect onData with end_stream=true to be called.
  EXPECT_CALL(*read_filter_, onData(_, true))
      .WillOnce([&](Buffer::Instance&, bool end_stream) -> FilterStatus {
        EXPECT_TRUE(end_stream);
        dispatcher_->exit();
        read_filter_->callbacks_->disableClose(true);
        return FilterStatus::StopIteration;
      });

  Buffer::OwnedImpl empty_buffer;
  client_connection_->write(empty_buffer, true);
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  server_connection_->write(empty_buffer, true);
  EXPECT_EQ(server_connection_->state(), Connection::State::Open);

  // The client should receive the half-close from server.
  EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  dispatcher_->run(Event::Dispatcher::RunType::Block);

  // Verify connection is still in Open state since it's managed by filter manager.
  EXPECT_EQ(server_connection_->state(), Connection::State::Open);

  // The server should now see the complete close after continueClosing.
  EXPECT_CALL(server_callbacks_, onEvent(ConnectionEvent::LocalClose)).WillOnce([&]() -> void {
    dispatcher_->exit();
  });
  read_filter_->callbacks_->disableClose(false);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

class MockTransportConnectionImplTest : public testing::Test {
public:
  MockTransportConnectionImplTest()
      : stream_info_(dispatcher_.timeSource(), nullptr,
                     StreamInfo::FilterState::LifeSpan::Connection) {}

  ~MockTransportConnectionImplTest() override { connection_->close(ConnectionCloseType::NoFlush); }

  void initializeConnection(IoHandlePtr io_handle = nullptr,
                            Address::InstanceConstSharedPtr address = nullptr) {
    EXPECT_CALL(dispatcher_, isThreadSafe()).WillRepeatedly(Return(true));
    EXPECT_CALL(dispatcher_.buffer_factory_, createBuffer_(_, _, _))
        .WillRepeatedly([](absl::AnyInvocable<void()> below_low,
                           absl::AnyInvocable<void()> above_high,
                           absl::AnyInvocable<void()> above_overflow) -> Buffer::Instance* {
          return new Buffer::WatermarkBuffer(std::move(below_low), std::move(above_high),
                                             std::move(above_overflow));
        });

    if (io_handle == nullptr) {
      file_event_ = new NiceMock<Event::MockFileEvent>;
      EXPECT_CALL(dispatcher_, createFileEvent_(0, _, _, _))
          .WillOnce(DoAll(SaveArg<1>(&file_ready_cb_), Return(file_event_)));
      io_handle = std::make_unique<Network::Test::IoSocketHandlePlatformImpl>(0);
    }
    transport_socket_ = new NiceMock<MockTransportSocket>;
    EXPECT_CALL(*transport_socket_, setTransportSocketCallbacks(_))
        .WillOnce([this](TransportSocketCallbacks& callbacks) {
          transport_socket_callbacks_ = &callbacks;
        });
    connection_ = std::make_unique<ConnectionImpl>(
        dispatcher_, std::make_unique<ConnectionSocketImpl>(std::move(io_handle), address, nullptr),
        TransportSocketPtr(transport_socket_), stream_info_, true);
    connection_->addConnectionCallbacks(callbacks_);
    // File events will trigger setTrackedObject on the dispatcher.
    EXPECT_CALL(dispatcher_, pushTrackedObject(_)).Times(AnyNumber());
    EXPECT_CALL(dispatcher_, popTrackedObject(_)).Times(AnyNumber());
  }

  // This may be invoked for doWrite() on the transport to simulate all the data
  // being written.
  static IoResult simulateSuccessfulWrite(Buffer::Instance& buffer, bool) {
    uint64_t size = buffer.length();
    buffer.drain(size);
    return {PostIoAction::KeepOpen, size, false};
  }

  std::unique_ptr<ConnectionImpl> connection_;
  Event::MockDispatcher dispatcher_;
  NiceMock<MockConnectionCallbacks> callbacks_;
  MockTransportSocket* transport_socket_;
  Event::MockFileEvent* file_event_;
  Event::FileReadyCb file_ready_cb_;
  TransportSocketCallbacks* transport_socket_callbacks_;
  StreamInfo::StreamInfoImpl stream_info_;
};

class ConnectionResetDrainTest : public MockTransportConnectionImplTest {
protected:
  void SetUp() override {
    scoped_runtime_.mergeValues(
        {{"envoy.reloadable_features.connection_close_through_filter_manager",
          closeThroughFilterManager() ? "true" : "false"}});
    auto handle = std::make_unique<StrictMock<MockIoHandle>>();
    handle_ = handle.get();
    EXPECT_CALL(*handle_, isOpen()).WillRepeatedly([open = open_] { return *open; });
    EXPECT_CALL(*handle_, createFileEvent_(_, _, _, _)).WillOnce(SaveArg<1>(&file_ready_cb_));
    initializeConnection(std::move(handle),
                         Network::Test::getCanonicalLoopbackAddress(Address::IpVersion::v4));
  }

  virtual bool closeThroughFilterManager() const { return true; }

  void expectSendQueueSize(uint64_t bytes) {
    EXPECT_CALL(*handle_, tcpSendQueueSize()).WillOnce(Return(bytes));
  }

  void expectSocketError(int error) {
    EXPECT_CALL(*handle_, getOption(SOL_SOCKET, SO_ERROR, _, _))
        .WillOnce([error](int, int, void* value, socklen_t*) {
          *static_cast<int*>(value) = error;
          return Api::SysCallIntResult{0, 0};
        });
  }

  void expectReset(ConnectionEvent event = ConnectionEvent::LocalClose) {
    EXPECT_CALL(*transport_socket_, closeSocket(event, true));
    EXPECT_CALL(*handle_, setAbortiveClose());
    EXPECT_CALL(*handle_, close()).WillOnce([open = open_] {
      *open = false;
      return Api::IoCallUint64Result{0, Api::IoError::none()};
    });
    EXPECT_CALL(callbacks_, onEvent(event));
  }

  void queueOutput(bool end_stream = false) {
    Buffer::OwnedImpl data("response");
    EXPECT_CALL(*handle_, activateFileEvents(Event::FileReadyType::Write));
    connection_->write(data, end_stream);
    EXPECT_EQ(data.length(), 0);
  }

  TestScopedRuntime scoped_runtime_;
  const std::chrono::milliseconds timeout_{1000};
  std::shared_ptr<bool> open_{std::make_shared<bool>(true)};
  MockIoHandle* handle_{};
};

TEST(ConnectionCloseTest, DefaultFlushThenResetAbortsImmediately) {
  StrictMock<MockConnection> connection;
  InSequence sequence;
  EXPECT_CALL(connection, state()).WillOnce(Return(Connection::State::Open));
  EXPECT_CALL(connection, close(ConnectionCloseType::AbortReset));
  EXPECT_FALSE(connection.Connection::closeWithFlushThenReset(std::chrono::milliseconds(100)));
  EXPECT_CALL(connection, state()).WillOnce(Return(Connection::State::Closing));
  EXPECT_FALSE(connection.Connection::closeWithFlushThenReset(std::chrono::milliseconds(100)));
}

TEST_F(ConnectionResetDrainTest, FlushesOutputAndWaitsForAcknowledgement) {
  StrictMock<Stats::MockCounter> read_total;
  NiceMock<Stats::MockCounter> write_total;
  StrictMock<Stats::MockGauge> read_current;
  NiceMock<Stats::MockGauge> write_current;
  connection_->setConnectionStats(
      {read_total, read_current, write_total, write_current, nullptr, nullptr});
  InSequence sequence;
  connection_->enableHalfClose(true);
  queueOutput(true);

  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  expectSendQueueSize(0);
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read | Event::FileReadyType::Write));
  auto* deadline = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*deadline, enableTimer(timeout_, _));
  connection_->closeWithFlushThenReset(timeout_);
  EXPECT_EQ(connection_->state(), Connection::State::Closing);

  // Repeated flush requests cannot replace or extend the reset drain.
  connection_->closeWithFlushThenReset(timeout_);
  connection_->close(ConnectionCloseType::FlushWrite);
  Buffer::OwnedImpl extra_output("late data");
  connection_->write(extra_output, false);
  EXPECT_EQ(extra_output.length(), 0);

  EXPECT_CALL(*transport_socket_, doRead(_))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  EXPECT_CALL(*transport_socket_, doRead(_))
      .WillOnce(
          Return(IoResult{PostIoAction::Close, 0, false, Api::IoError::IoErrorCode::Interrupt}));
  EXPECT_CALL(*handle_, activateFileEvents(Event::FileReadyType::Read));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));

  EXPECT_CALL(*transport_socket_, doRead(_)).WillOnce([this](Buffer::Instance& buffer) {
    buffer.add("abc");
    EXPECT_TRUE(transport_socket_callbacks_->shouldDrainReadBuffer());
    transport_socket_callbacks_->setTransportSocketIsReadable();
    return IoResult{PostIoAction::KeepOpen, 3, false};
  });
  EXPECT_CALL(*handle_, activateFileEvents(Event::FileReadyType::Read));
  EXPECT_CALL(read_total, add(3));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  EXPECT_EQ(connection_->getReadBuffer().buffer.length(), 0);
  EXPECT_CALL(*transport_socket_, doRead(_))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, true}));
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Write));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));

  EXPECT_CALL(*transport_socket_, doWrite(BufferString("response"), false))
      .WillOnce(simulateSuccessfulWrite);
  EXPECT_CALL(*handle_, enableFileEvents(0));
  expectSocketError(0);
  expectSendQueueSize(8);
  auto* poll = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*poll, enableTimer(std::chrono::milliseconds(10), _));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(connection_->state(), Connection::State::Closing);

  for (const auto interval : {20, 40, 80, 160, 200, 200}) {
    expectSocketError(0);
    expectSendQueueSize(8);
    EXPECT_CALL(*poll, enableTimer(std::chrono::milliseconds(interval), _));
    poll->invokeCallback();
    EXPECT_EQ(connection_->state(), Connection::State::Closing);
  }

  expectSocketError(0);
  expectSendQueueSize(0);
  EXPECT_CALL(*deadline, disableTimer());
  EXPECT_CALL(*poll, disableTimer());
  expectReset();
  poll->invokeCallback();
  EXPECT_EQ(connection_->detectedCloseType(), DetectedCloseType::LocalReset);
  EXPECT_EQ(connection_->state(), Connection::State::Closed);
}

TEST_F(ConnectionResetDrainTest, WriteProgressDoesNotExtendDeadline) {
  InSequence sequence;
  queueOutput();

  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  expectSendQueueSize(0);
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read | Event::FileReadyType::Write));
  auto* deadline = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*deadline, enableTimer(timeout_, _));
  connection_->closeWithFlushThenReset(timeout_);

  EXPECT_CALL(*transport_socket_, doWrite(BufferString("response"), false))
      .WillOnce([](Buffer::Instance& buffer, bool) {
        buffer.drain(1);
        return IoResult{PostIoAction::KeepOpen, 1, false};
      });
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(connection_->state(), Connection::State::Closing);

  expectReset();
  deadline->invokeCallback();
  EXPECT_EQ(connection_->localCloseReasons().back(),
            StreamInfo::LocalCloseReasons::get().ResetDrainTimeout);
}

TEST_F(ConnectionResetDrainTest, WatermarkTimeoutStillAppliesWhileFlushing) {
  connection_->setBufferLimits(1);
  const std::chrono::milliseconds watermark_timeout(10);
  connection_->setBufferHighWatermarkTimeout(watermark_timeout);
  auto* watermark_timer = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*watermark_timer, enabled()).Times(2);

  InSequence sequence;
  EXPECT_CALL(*watermark_timer, enableTimer(watermark_timeout, _));
  queueOutput();
  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  expectSendQueueSize(0);
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read | Event::FileReadyType::Write));
  auto* deadline = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*deadline, enableTimer(timeout_, _));
  EXPECT_TRUE(connection_->closeWithFlushThenReset(timeout_));

  EXPECT_CALL(*deadline, disableTimer());
  expectReset();
  watermark_timer->invokeCallback();
  EXPECT_EQ(connection_->localCloseReasons().back(),
            StreamInfo::LocalCloseReasons::get().BufferHighWatermarkTimeout);
}

TEST_F(ConnectionResetDrainTest, CancelsWatermarkTimeoutWhenOutputIsFlushed) {
  connection_->setBufferLimits(1);
  const std::chrono::milliseconds watermark_timeout(10);
  connection_->setBufferHighWatermarkTimeout(watermark_timeout);

  InSequence sequence;
  auto* watermark_timer = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*watermark_timer, enabled()).WillOnce(Return(false));
  EXPECT_CALL(*watermark_timer, enableTimer(watermark_timeout, _));
  queueOutput();
  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  expectSendQueueSize(0);
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read | Event::FileReadyType::Write));
  auto* deadline = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*deadline, enableTimer(timeout_, _));
  EXPECT_TRUE(connection_->closeWithFlushThenReset(timeout_));

  EXPECT_CALL(*transport_socket_, doWrite(BufferString("response"), false))
      .WillOnce(simulateSuccessfulWrite);
  EXPECT_CALL(*watermark_timer, enabled()).WillOnce(Return(true));
  EXPECT_CALL(*watermark_timer, disableTimer());
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read));
  expectSendQueueSize(0);
  EXPECT_CALL(*deadline, disableTimer());
  expectReset();
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
}

TEST_F(ConnectionResetDrainTest, DetectsResetWhilePollingAfterDownstreamFin) {
  InSequence sequence;
  connection_->enableHalfClose(true);
  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  expectSendQueueSize(8);
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read));
  auto* poll = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*poll, enableTimer(std::chrono::milliseconds(10), _));
  auto* deadline = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*deadline, enableTimer(timeout_, _));
  EXPECT_TRUE(connection_->closeWithFlushThenReset(timeout_));

  EXPECT_CALL(*transport_socket_, doRead(_))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, true}));
  EXPECT_CALL(*handle_, enableFileEvents(0));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
#ifdef __linux__
  expectSocketError(EPIPE);
#else
  expectSocketError(SOCKET_ERROR_CONNRESET);
#endif
  EXPECT_CALL(*deadline, disableTimer());
  EXPECT_CALL(*poll, disableTimer());
  expectReset(ConnectionEvent::RemoteClose);
  poll->invokeCallback();
  EXPECT_EQ(connection_->detectedCloseType(), DetectedCloseType::RemoteReset);
}

TEST_F(ConnectionResetDrainTest, ResetsOnSocketErrorWhilePollingAfterDownstreamFin) {
  InSequence sequence;
  connection_->enableHalfClose(true);
  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  expectSendQueueSize(8);
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read));
  auto* poll = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*poll, enableTimer(std::chrono::milliseconds(10), _));
  auto* deadline = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*deadline, enableTimer(timeout_, _));
  EXPECT_TRUE(connection_->closeWithFlushThenReset(timeout_));

  EXPECT_CALL(*transport_socket_, doRead(_))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, true}));
  EXPECT_CALL(*handle_, enableFileEvents(0));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  expectSocketError(EHOSTUNREACH);
  EXPECT_CALL(*deadline, disableTimer());
  EXPECT_CALL(*poll, disableTimer());
  expectReset();
  poll->invokeCallback();
  EXPECT_EQ(connection_->detectedCloseType(), DetectedCloseType::LocalReset);
}

TEST_F(ConnectionResetDrainTest, ReadFailureWhileWaitingForKernelQueueClosesConnection) {
  InSequence sequence;
  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  expectSendQueueSize(8);
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read));
  auto* poll = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*poll, enableTimer(std::chrono::milliseconds(10), _));
  auto* deadline = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*deadline, enableTimer(timeout_, _));
  connection_->closeWithFlushThenReset(timeout_);
  EXPECT_EQ(connection_->state(), Connection::State::Closing);

  EXPECT_CALL(*transport_socket_, doRead(_))
      .WillOnce(Return(
          IoResult{PostIoAction::Close, 0, false, Api::IoError::IoErrorCode::ConnectionReset}));
  EXPECT_CALL(*deadline, disableTimer());
  EXPECT_CALL(*poll, disableTimer());
  expectReset(ConnectionEvent::RemoteClose);
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  EXPECT_EQ(connection_->detectedCloseType(), DetectedCloseType::RemoteReset);
}

TEST_F(ConnectionResetDrainTest, TransportReadErrorWhileFlushingResetsConnection) {
  InSequence sequence;
  queueOutput();
  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  expectSendQueueSize(0);
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read | Event::FileReadyType::Write));
  auto* deadline = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*deadline, enableTimer(timeout_, _));
  connection_->closeWithFlushThenReset(timeout_);

  EXPECT_CALL(*transport_socket_, doRead(_))
      .WillOnce(Return(IoResult{PostIoAction::Close, 0, false}));
  EXPECT_CALL(*deadline, disableTimer());
  expectReset();
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  EXPECT_EQ(connection_->detectedCloseType(), DetectedCloseType::LocalReset);
}

TEST_F(ConnectionResetDrainTest, TransportWriteErrorWhileFlushingResetsConnection) {
  InSequence sequence;
  queueOutput();
  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  expectSendQueueSize(0);
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read | Event::FileReadyType::Write));
  auto* deadline = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*deadline, enableTimer(timeout_, _));
  connection_->closeWithFlushThenReset(timeout_);

  EXPECT_CALL(*transport_socket_, doWrite(_, false))
      .WillOnce(Return(IoResult{PostIoAction::Close, 0, false}));
  EXPECT_CALL(*deadline, disableTimer());
  expectReset();
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(connection_->detectedCloseType(), DetectedCloseType::LocalReset);
}

TEST_F(ConnectionResetDrainTest, DeadlineStartsWhileWriteFilterHoldsClose) {
  auto filter = std::make_shared<StrictMock<MockWriteFilter>>();
  connection_->addWriteFilter(filter);
  filter->write_callbacks_->disableClose(true);

  InSequence sequence;
  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  expectSendQueueSize(0);
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read | Event::FileReadyType::Write));
  auto* deadline = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*deadline, enableTimer(timeout_, _));
  connection_->closeWithFlushThenReset(timeout_);
  EXPECT_EQ(connection_->state(), Connection::State::Open);

  Buffer::OwnedImpl output("processed response");
  EXPECT_EQ(connection_->readDisable(true), Connection::ReadDisableStatus::NoTransition);
  EXPECT_CALL(*handle_, activateFileEvents(Event::FileReadyType::Write));
  filter->write_callbacks_->injectWriteDataToFilterChain(output, false);
  EXPECT_EQ(output.length(), 0);
  EXPECT_CALL(*transport_socket_, doWrite(BufferString("processed response"), false))
      .WillOnce(simulateSuccessfulWrite);
  EXPECT_CALL(*deadline, enabled()).Times(testing::AtMost(1)).WillRepeatedly(Return(true));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));

  expectReset();
  deadline->invokeCallback();
  EXPECT_EQ(connection_->detectedCloseType(), DetectedCloseType::LocalReset);
}

TEST_F(ConnectionResetDrainTest, UpgradesGracefulCloseHeldByWriteFilter) {
  auto filter = std::make_shared<StrictMock<MockWriteFilter>>();
  connection_->addWriteFilter(filter);
  filter->write_callbacks_->disableClose(true);
  connection_->close(ConnectionCloseType::FlushWrite);

  InSequence sequence;
  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  expectSendQueueSize(0);
  expectSendQueueSize(0);
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read | Event::FileReadyType::Write));
  auto* deadline = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*deadline, enableTimer(timeout_, _));
  connection_->closeWithFlushThenReset(timeout_);
  EXPECT_EQ(connection_->state(), Connection::State::Open);

  Buffer::OwnedImpl output("processed response");
  EXPECT_CALL(*handle_, activateFileEvents(Event::FileReadyType::Write));
  filter->write_callbacks_->injectWriteDataToFilterChain(output, false);
  expectSendQueueSize(0);
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read | Event::FileReadyType::Write));
  filter->write_callbacks_->disableClose(false);

  EXPECT_EQ(connection_->state(), Connection::State::Closing);
  EXPECT_CALL(*transport_socket_, doWrite(BufferString("processed response"), false))
      .WillOnce(simulateSuccessfulWrite);
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read));
  expectSendQueueSize(0);
  EXPECT_CALL(*deadline, disableTimer());
  expectReset();
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(connection_->detectedCloseType(), DetectedCloseType::LocalReset);
}

TEST_F(ConnectionResetDrainTest, ReplacesGracefulCloseDeadline) {
  InSequence sequence;
  connection_->setDelayedCloseTimeout(std::chrono::milliseconds(500));
  auto* graceful_deadline = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*graceful_deadline, enableTimer(std::chrono::milliseconds(500), _));
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Closed));
  connection_->close(ConnectionCloseType::FlushWriteAndDelay);

  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  expectSendQueueSize(8);
  expectSendQueueSize(8);
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read));
  auto* poll = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*poll, enableTimer(std::chrono::milliseconds(10), _));
  EXPECT_CALL(*graceful_deadline, disableTimer());
  auto* reset_deadline = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*reset_deadline, enableTimer(timeout_, _));
  connection_->closeWithFlushThenReset(timeout_);

  EXPECT_CALL(*poll, disableTimer());
  expectReset();
  reset_deadline->invokeCallback();
  EXPECT_EQ(connection_->localCloseReasons().back(),
            StreamInfo::LocalCloseReasons::get().ResetDrainTimeout);
}

class ConnectionResetDrainWithoutFilterHoldTest : public ConnectionResetDrainTest {
protected:
  bool closeThroughFilterManager() const override { return false; }
};

TEST_F(ConnectionResetDrainWithoutFilterHoldTest, DrainsConnectionBufferWithoutWaitingForFilters) {
  InSequence sequence;
  queueOutput();
  auto filter = std::make_shared<StrictMock<MockWriteFilter>>();
  connection_->addWriteFilter(filter);
  filter->write_callbacks_->disableClose(true);

  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  expectSendQueueSize(0);
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read | Event::FileReadyType::Write));
  auto* deadline = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*deadline, enableTimer(timeout_, _));
  connection_->closeWithFlushThenReset(timeout_);
  EXPECT_EQ(connection_->state(), Connection::State::Closing);

  EXPECT_CALL(*transport_socket_, doWrite(BufferString("response"), false))
      .WillOnce(simulateSuccessfulWrite);
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read));
  expectSendQueueSize(0);
  EXPECT_CALL(*deadline, disableTimer());
  expectReset();
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(connection_->detectedCloseType(), DetectedCloseType::LocalReset);
}

TEST_F(ConnectionResetDrainTest, EmptyQueuesResetImmediately) {
  InSequence sequence;
  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  expectSendQueueSize(0);
  expectReset();
  connection_->closeWithFlushThenReset(timeout_);
}

TEST_F(ConnectionResetDrainTest, UnavailableSendQueueResetsImmediately) {
  InSequence sequence;
  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  EXPECT_CALL(*handle_, tcpSendQueueSize()).WillOnce([this] {
    return handle_->IoHandle::tcpSendQueueSize();
  });
  expectReset();
  connection_->closeWithFlushThenReset(timeout_);
}

TEST_F(ConnectionResetDrainTest, UnavailableSendQueuePreservesGracefulFlushInProgress) {
  InSequence sequence;
  queueOutput();
  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  EXPECT_CALL(*handle_,
              enableFileEvents(Event::FileReadyType::Write | Event::FileReadyType::Closed));
  connection_->close(ConnectionCloseType::FlushWrite);

  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  EXPECT_CALL(*handle_, tcpSendQueueSize()).WillOnce(Return(std::nullopt));
  EXPECT_FALSE(connection_->closeWithFlushThenReset(timeout_));
  EXPECT_EQ(connection_->state(), Connection::State::Closing);

  EXPECT_CALL(*transport_socket_, doWrite(BufferString("response"), false))
      .WillOnce(simulateSuccessfulWrite);
  EXPECT_CALL(*transport_socket_, closeSocket(ConnectionEvent::LocalClose, false));
  EXPECT_CALL(*handle_, close()).WillOnce([this] {
    *open_ = false;
    return Api::IoCallUint64Result{0, Api::IoError::none()};
  });
  EXPECT_CALL(callbacks_, onEvent(ConnectionEvent::LocalClose));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(connection_->detectedCloseType(), DetectedCloseType::Normal);
}

TEST_F(ConnectionResetDrainTest, UnavailableSendQueueResetsDespiteFilterHold) {
  auto filter = std::make_shared<StrictMock<MockWriteFilter>>();
  connection_->addWriteFilter(filter);
  filter->write_callbacks_->disableClose(true);

  InSequence sequence;
  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  EXPECT_CALL(*handle_, tcpSendQueueSize()).WillOnce(Return(std::nullopt));
  expectReset();
  connection_->closeWithFlushThenReset(timeout_);
}

TEST_F(ConnectionResetDrainTest, ZeroTimeoutResetsImmediately) {
  expectReset();
  connection_->closeWithFlushThenReset(std::chrono::milliseconds::zero());
}

TEST_F(ConnectionResetDrainTest, TransportThatCannotFlushResetsImmediately) {
  InSequence sequence;
  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(false));
  expectReset();
  connection_->closeWithFlushThenReset(timeout_);
}

TEST_F(ConnectionResetDrainTest, ForcedCloseCancelsPendingDrain) {
  InSequence sequence;
  queueOutput();
  EXPECT_CALL(*transport_socket_, canFlushClose()).WillOnce(Return(true));
  expectSendQueueSize(0);
  EXPECT_CALL(*handle_, enableFileEvents(Event::FileReadyType::Read | Event::FileReadyType::Write));
  auto* deadline = new StrictMock<Event::MockTimer>(&dispatcher_);
  EXPECT_CALL(*deadline, enableTimer(timeout_, _));
  connection_->closeWithFlushThenReset(timeout_);

  EXPECT_CALL(*deadline, disableTimer());
  expectReset();
  connection_->close(ConnectionCloseType::Abort);
}

// The purpose of this case is to verify the destructor order of the object.
// FilterManager relies on ConnectionSocketImpl, so the FilterManager can be
// destructed after the ConnectionSocketImpl is destructed.
//
// Ref: https://github.com/envoyproxy/envoy/issues/5313
TEST_F(MockTransportConnectionImplTest, ObjectDestructOrder) {
  initializeConnection();
  connection_->addReadFilter(std::make_shared<Network::FakeReadFilter>());
  connection_->enableHalfClose(true);
  EXPECT_CALL(*transport_socket_, doRead(_))
      .Times(2)
      .WillRepeatedly(Return(IoResult{PostIoAction::KeepOpen, 0, true}));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
}

// Verify that read resumptions requested via setTransportSocketIsReadable() are scheduled once read
// is re-enabled.
TEST_F(MockTransportConnectionImplTest, ReadBufferReadyResumeAfterReadDisable) {
  initializeConnection();
  InSequence s;

  std::shared_ptr<MockReadFilter> read_filter(new StrictMock<MockReadFilter>());
  connection_->enableHalfClose(true);
  connection_->addReadFilter(read_filter);

  EXPECT_CALL(*file_event_, setEnabled(Event::FileReadyType::Write));
  connection_->readDisable(true);
  EXPECT_CALL(*file_event_, setEnabled(Event::FileReadyType::Read | Event::FileReadyType::Write));
  // No calls to activate when re-enabling if there are no pending read requests.
  EXPECT_CALL(*file_event_, activate(_)).Times(0);
  connection_->readDisable(false);

  // setTransportSocketIsReadable triggers an immediate call to activate.
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Read));
  connection_->setTransportSocketIsReadable();

  // When processing a sequence of read disable/read enable, changes to the enabled event mask
  // happen only when the disable count transitions to/from 0.
  EXPECT_CALL(*file_event_, setEnabled(Event::FileReadyType::Write));
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
            connection_->readDisable(true));
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection_->readDisable(true));
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection_->readDisable(true));
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection_->readDisable(false));
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection_->readDisable(false));
  EXPECT_CALL(*file_event_, setEnabled(Event::FileReadyType::Read | Event::FileReadyType::Write));
  // Expect a read activation since there have been no transport doRead calls since the call to
  // setTransportSocketIsReadable.
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Read));
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadEnabled,
            connection_->readDisable(false));

  // No calls to doRead when file_ready_cb is invoked while read disabled.
  EXPECT_CALL(*file_event_, setEnabled(_));
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
            connection_->readDisable(true));
  EXPECT_CALL(*transport_socket_, doRead(_)).Times(0);
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));

  // Expect a read activate when re-enabling since the file ready cb has not done a read.
  EXPECT_CALL(*file_event_, setEnabled(_));
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Read));
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadEnabled,
            connection_->readDisable(false));

  // Do a read to clear the transport_wants_read_ flag, verify that no read activation is scheduled.
  EXPECT_CALL(*transport_socket_, doRead(_))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  EXPECT_CALL(*file_event_, setEnabled(_));
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
            connection_->readDisable(true));
  EXPECT_CALL(*file_event_, setEnabled(_));
  // No read activate call.
  EXPECT_CALL(*file_event_, activate(_)).Times(0);
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadEnabled,
            connection_->readDisable(false));
}

// Verify that read resumption is scheduled when read is re-enabled while the read buffer is
// non-empty.
TEST_F(MockTransportConnectionImplTest, ReadBufferResumeAfterReadDisable) {
  initializeConnection();
  InSequence s;

  std::shared_ptr<MockReadFilter> read_filter(new StrictMock<MockReadFilter>());
  connection_->setBufferLimits(5);
  connection_->enableHalfClose(true);
  connection_->addReadFilter(read_filter);

  EXPECT_CALL(*transport_socket_, doRead(_)).WillOnce([](Buffer::Instance& buffer) -> IoResult {
    buffer.add("0123");
    return {PostIoAction::KeepOpen, 4, false};
  });
  // Buffer is under the read limit, expect no changes to the file event registration.
  EXPECT_CALL(*file_event_, setEnabled(_)).Times(0);
  EXPECT_CALL(*read_filter, onNewConnection()).WillOnce(Return(FilterStatus::Continue));
  EXPECT_CALL(*read_filter, onData(_, false)).WillOnce(Return(FilterStatus::Continue));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  EXPECT_FALSE(connection_->shouldDrainReadBuffer());

  // Do a second read to hit the read limit.
  EXPECT_CALL(*transport_socket_, doRead(_)).WillOnce([](Buffer::Instance& buffer) -> IoResult {
    buffer.add("4");
    return {PostIoAction::KeepOpen, 1, false};
  });
  // Buffer is exactly at the read limit, expect no changes to the file event registration.
  EXPECT_CALL(*file_event_, setEnabled(_)).Times(0);
  EXPECT_CALL(*read_filter, onData(_, false)).WillOnce(Return(FilterStatus::Continue));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  EXPECT_TRUE(connection_->shouldDrainReadBuffer());

  // Do a third read to trigger the high watermark.
  EXPECT_CALL(*transport_socket_, doRead(_)).WillOnce([](Buffer::Instance& buffer) -> IoResult {
    buffer.add("5");
    return {PostIoAction::KeepOpen, 1, false};
  });
  // Expect a change to the event mask when going over the read limit.
  EXPECT_CALL(*file_event_, setEnabled(Event::FileReadyType::Write));
  EXPECT_CALL(*read_filter, onData(_, false)).WillOnce(Return(FilterStatus::Continue));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  EXPECT_TRUE(connection_->shouldDrainReadBuffer());

  // Already read disabled, expect no changes to enabled events mask.
  EXPECT_CALL(*file_event_, setEnabled(_)).Times(0);
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection_->readDisable(true));
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection_->readDisable(true));
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection_->readDisable(false));
  // Read buffer is at the high watermark so read_disable_count should be == 1. Expect a read
  // activate but no call to setEnable to change the registration mask.
  EXPECT_CALL(*file_event_, setEnabled(_)).Times(0);
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Read));
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection_->readDisable(false));

  // Invoke the file event cb while read_disable_count_ == 1 to partially drain the read buffer.
  // Expect no transport reads.
  EXPECT_CALL(*transport_socket_, doRead(_)).Times(0);
  EXPECT_CALL(*read_filter, onData(_, _))
      .WillRepeatedly([&](Buffer::Instance& data, bool) -> FilterStatus {
        EXPECT_EQ(6, data.length());
        data.drain(data.length() - 1);
        return FilterStatus::Continue;
      });
  // Partial drain of the read buffer below low watermark triggers an update to the fd enabled mask
  // and a read activate since the read buffer is not empty.
  EXPECT_CALL(*file_event_, setEnabled(Event::FileReadyType::Read | Event::FileReadyType::Write));
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Read));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  EXPECT_FALSE(connection_->shouldDrainReadBuffer());

  // Drain the rest of the buffer and verify there are no spurious read activate calls.
  EXPECT_CALL(*transport_socket_, doRead(_))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  EXPECT_CALL(*read_filter, onData(_, _))
      .WillRepeatedly([&](Buffer::Instance& data, bool) -> FilterStatus {
        EXPECT_EQ(1, data.length());
        data.drain(1);
        return FilterStatus::Continue;
      });
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  EXPECT_FALSE(connection_->shouldDrainReadBuffer());

  EXPECT_CALL(*file_event_, setEnabled(_));
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
            connection_->readDisable(true));
  EXPECT_CALL(*file_event_, setEnabled(_));
  // read buffer is empty, no read activate call.
  EXPECT_CALL(*file_event_, activate(_)).Times(0);
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadEnabled,
            connection_->readDisable(false));
}

// Verify that transport_wants_read_ read resumption is not lost when processing read buffer
// high-watermark resumptions.
TEST_F(MockTransportConnectionImplTest, ResumeWhileAndAfterReadDisable) {
  initializeConnection();
  InSequence s;

  std::shared_ptr<MockReadFilter> read_filter(new StrictMock<MockReadFilter>());
  connection_->setBufferLimits(5);
  connection_->enableHalfClose(true);
  connection_->addReadFilter(read_filter);

  // Add some data to the read buffer and also call setTransportSocketIsReadable to mimic what
  // transport sockets are expected to do when the read buffer high watermark is hit.
  EXPECT_CALL(*transport_socket_, doRead(_)).WillOnce([this](Buffer::Instance& buffer) -> IoResult {
    buffer.add("0123456789");
    connection_->setTransportSocketIsReadable();
    return {PostIoAction::KeepOpen, 10, false};
  });
  // Expect a change to the event mask when hitting the read buffer high-watermark.
  EXPECT_CALL(*file_event_, setEnabled(Event::FileReadyType::Write));
  // The setTransportSocketIsReadable does not call activate because read_disable_count_ > 0 due to
  // high-watermark.
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Read)).Times(0);
  EXPECT_CALL(*read_filter, onNewConnection()).WillOnce(Return(FilterStatus::Continue));
  EXPECT_CALL(*read_filter, onData(_, false)).WillOnce(Return(FilterStatus::Continue));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));

  // Already read disabled, expect no changes to enabled events mask.
  EXPECT_CALL(*file_event_, setEnabled(_)).Times(0);
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection_->readDisable(true));
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection_->readDisable(true));
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection_->readDisable(false));
  // Read buffer is at the high watermark so read_disable_count should be == 1. Expect a read
  // activate but no call to setEnable to change the registration mask.
  EXPECT_CALL(*file_event_, setEnabled(_)).Times(0);
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Read));
  EXPECT_EQ(Connection::ReadDisableStatus::StillReadDisabled, connection_->readDisable(false));

  // Invoke the file event cb while read_disable_count_ == 1 and fully drain the read buffer.
  // Expect no transport reads. Expect a read resumption due to transport_wants_read_ being true
  // when read is re-enabled due to going under the low watermark.
  EXPECT_CALL(*transport_socket_, doRead(_)).Times(0);
  EXPECT_CALL(*read_filter, onData(_, _))
      .WillRepeatedly([&](Buffer::Instance& data, bool) -> FilterStatus {
        EXPECT_EQ(10, data.length());
        data.drain(data.length());
        return FilterStatus::Continue;
      });
  // The buffer is fully drained. Expect a read activation because setTransportSocketIsReadable set
  // transport_wants_read_ and no transport doRead calls have happened.
  EXPECT_CALL(*file_event_, setEnabled(Event::FileReadyType::Read | Event::FileReadyType::Write));
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Read));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));

  EXPECT_CALL(*transport_socket_, doRead(_))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));

  // Verify there are no read activate calls the event callback does a transport read and clears the
  // transport_wants_read_ state.
  EXPECT_CALL(*file_event_, setEnabled(_));
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadDisabled,
            connection_->readDisable(true));
  EXPECT_CALL(*file_event_, setEnabled(_));
  EXPECT_CALL(*file_event_, activate(_)).Times(0);
  EXPECT_EQ(Connection::ReadDisableStatus::TransitionedToReadEnabled,
            connection_->readDisable(false));
}

// Test the connection correctly handle the transport socket read (data + RST) case.
TEST_F(MockTransportConnectionImplTest, ServerLargeReadResetClose) {
  initializeConnection();
  InSequence s;

  std::shared_ptr<MockReadFilter> read_filter(new StrictMock<MockReadFilter>());
  connection_->addReadFilter(read_filter);

  EXPECT_CALL(*transport_socket_, doRead(_)).WillOnce([](Buffer::Instance& buffer) -> IoResult {
    buffer.add("01234");
    return {PostIoAction::KeepOpen, 5, false};
  });

  EXPECT_CALL(*read_filter, onNewConnection()).WillOnce(Return(FilterStatus::Continue));
  EXPECT_CALL(*read_filter, onData(_, _))
      .WillOnce([&](Buffer::Instance& data, bool) -> FilterStatus {
        EXPECT_EQ(5, data.length());
        data.drain(data.length());
        return FilterStatus::Continue;
      });
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));

  // This simulates the socket do {...} while read when there is processed data
  // with the last rest flag.
  EXPECT_CALL(*transport_socket_, doRead(_)).WillOnce([](Buffer::Instance& buffer) -> IoResult {
    buffer.add("5678");
    return {PostIoAction::Close, 4, false, Api::IoError::IoErrorCode::ConnectionReset};
  });

  EXPECT_CALL(*read_filter, onData(_, _))
      .WillOnce([&](Buffer::Instance& data, bool) -> FilterStatus {
        EXPECT_EQ(4, data.length());
        data.drain(data.length());
        return FilterStatus::Continue;
      });
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
}

// Test the connection correctly handle the transport socket read (data + RST) case
// with the disableClose(true), and the read path close is managed by the filter manager.
TEST_F(MockTransportConnectionImplTest, ServerReadResetCloseFinalDisableClose) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connection_close_through_filter_manager", "true"}});
  initializeConnection();
  InSequence s;

  std::shared_ptr<MockReadFilter> read_filter(new StrictMock<MockReadFilter>());
  connection_->addReadFilter(read_filter);

  EXPECT_CALL(*transport_socket_, doRead(_)).WillOnce([](Buffer::Instance& buffer) -> IoResult {
    buffer.add("01234");
    return {PostIoAction::KeepOpen, 5, false};
  });

  EXPECT_CALL(*read_filter, onNewConnection()).WillOnce(Return(FilterStatus::Continue));
  EXPECT_CALL(*read_filter, onData(_, _))
      .WillOnce([&](Buffer::Instance& data, bool) -> FilterStatus {
        EXPECT_EQ(5, data.length());
        data.drain(data.length());
        return FilterStatus::Continue;
      });
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));

  // This simulates the socket do {...} while read when there is processed data
  // with the last rest flag.
  EXPECT_CALL(*transport_socket_, doRead(_)).WillOnce([](Buffer::Instance& buffer) -> IoResult {
    buffer.add("5678");
    return {PostIoAction::Close, 4, false, Api::IoError::IoErrorCode::ConnectionReset};
  });

  EXPECT_CALL(*read_filter, onData(_, _))
      .WillOnce([&](Buffer::Instance& data, bool) -> FilterStatus {
        EXPECT_EQ(4, data.length());
        data.drain(data.length());
        read_filter->callbacks_->disableClose(true);
        return FilterStatus::StopIteration;
      });
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  EXPECT_EQ(connection_->state(), Connection::State::Open);
  read_filter->callbacks_->disableClose(false);
  EXPECT_EQ(connection_->state(), Connection::State::Closed);
}

// Test that BytesSentCb is invoked at the correct times
TEST_F(MockTransportConnectionImplTest, BytesSentCallback) {
  initializeConnection();
  uint64_t bytes_sent = 0;
  uint64_t cb_called = 0;
  connection_->addBytesSentCallback([&](uint64_t arg) {
    cb_called++;
    bytes_sent = arg;
    return true;
  });

  // 100 bytes were sent; expect BytesSent event
  EXPECT_CALL(*transport_socket_, doWrite(_, _))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 100, false}));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(cb_called, 1);
  EXPECT_EQ(bytes_sent, 100);
  cb_called = false;
  bytes_sent = 0;

  // 0 bytes were sent; no event
  EXPECT_CALL(*transport_socket_, doWrite(_, _))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(cb_called, 0);

  // Reading should not cause BytesSent
  EXPECT_CALL(*transport_socket_, doRead(_))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 1, false}));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  EXPECT_EQ(cb_called, 0);

  // Closed event should not raise a BytesSent event (but does raise RemoteClose)
  EXPECT_CALL(callbacks_, onEvent(ConnectionEvent::RemoteClose));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Closed));
  EXPECT_EQ(cb_called, 0);
}

// Make sure that multiple registered callbacks all get called
TEST_F(MockTransportConnectionImplTest, BytesSentMultiple) {
  initializeConnection();
  uint64_t cb_called1 = 0;
  uint64_t cb_called2 = 0;
  uint64_t bytes_sent1 = 0;
  uint64_t bytes_sent2 = 0;
  connection_->addBytesSentCallback([&](uint64_t arg) {
    cb_called1++;
    bytes_sent1 = arg;
    return true;
  });

  connection_->addBytesSentCallback([&](uint64_t arg) {
    cb_called2++;
    bytes_sent2 = arg;
    return true;
  });

  EXPECT_CALL(*transport_socket_, doWrite(_, _))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 100, false}));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(cb_called1, 1);
  EXPECT_EQ(cb_called2, 1);
  EXPECT_EQ(bytes_sent1, 100);
  EXPECT_EQ(bytes_sent2, 100);
}

// Test that if a callback closes the connection, further callbacks are not called.
TEST_F(MockTransportConnectionImplTest, BytesSentCloseInCallback) {
  initializeConnection();
  // Order is not defined, so register two callbacks that both close the connection. Only
  // one of them should be called.
  uint64_t cb_called = 0;
  Connection::BytesSentCb cb = [&](uint64_t) {
    cb_called++;
    connection_->close(ConnectionCloseType::NoFlush);
    return true;
  };
  connection_->addBytesSentCallback(cb);
  connection_->addBytesSentCallback(cb);

  EXPECT_CALL(*transport_socket_, doWrite(_, _))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 100, false}));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));

  EXPECT_EQ(cb_called, 1);
  EXPECT_EQ(connection_->state(), Connection::State::Closed);
}

// Test that a callback may unsubscribe from being called in the future.
// Test defines 3 callbacks. First, the middle one unsubscribes and later
// on the last added callback unsubscribes.
TEST_F(MockTransportConnectionImplTest, BytesSentUnsubscribe) {
  initializeConnection();
  uint32_t cb_called1 = 0;
  uint32_t cb_called2 = 0;
  uint32_t cb_called3 = 0;
  uint32_t bytes_sent2 = 0;
  uint32_t bytes_sent3 = 0;

  // The first callback should never unsubscribe.
  connection_->addBytesSentCallback([&](uint64_t) {
    cb_called1++;
    return true;
  });

  // The second callback should unsubscribe after sending 10 bytes.
  connection_->addBytesSentCallback([&](uint64_t arg) {
    cb_called2++;
    bytes_sent2 += arg;
    return (bytes_sent2 < 10);
  });

  // The third callback should unsubscribe after sending 20 bytes.
  connection_->addBytesSentCallback([&](uint64_t arg) {
    cb_called3++;
    bytes_sent3 += arg;
    return (bytes_sent3 < 20);
  });

  EXPECT_CALL(*transport_socket_, doWrite(_, _))
      .WillRepeatedly(Return(IoResult{PostIoAction::KeepOpen, 5, false}));
  // Send 5 bytes. All callbacks should be called.
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(cb_called1, 1);
  EXPECT_EQ(cb_called2, 1);
  EXPECT_EQ(cb_called3, 1);

  // Send next 5 bytes. All callbacks should be called and the second
  // callback should unsubscribe.
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(cb_called1, 2);
  EXPECT_EQ(cb_called2, 2);
  EXPECT_EQ(cb_called3, 2);

  // Send next 5 bytes. Only the first and third callbacks should be called.
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(cb_called1, 3);
  EXPECT_EQ(cb_called2, 2);
  EXPECT_EQ(cb_called3, 3);

  // Send next 5 bytes. The first and third callbacks should be called and
  // the third one should unsubscribe.
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(cb_called1, 4);
  EXPECT_EQ(cb_called2, 2);
  EXPECT_EQ(cb_called3, 4);

  // Send next 5 bytes. Only the first callback should be called.
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(cb_called1, 5);
  EXPECT_EQ(cb_called2, 2);
  EXPECT_EQ(cb_called3, 4);
}

// Test that onWrite does not have end_stream set, with half-close disabled
TEST_F(MockTransportConnectionImplTest, FullCloseWrite) {
  initializeConnection();
  const std::string val("some data");
  Buffer::OwnedImpl buffer(val);
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Write)).WillOnce(file_ready_cb_);
  EXPECT_CALL(*transport_socket_, doWrite(BufferString(val), false))
      .WillOnce(simulateSuccessfulWrite);
  connection_->write(buffer, false);
}

// Test that onWrite has end_stream set correctly, with half-close enabled
TEST_F(MockTransportConnectionImplTest, HalfCloseWrite) {
  initializeConnection();
  connection_->enableHalfClose(true);
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Write)).WillRepeatedly(file_ready_cb_);

  const std::string val("some data");
  Buffer::OwnedImpl buffer(val);
  EXPECT_CALL(*transport_socket_, doWrite(BufferString(val), false))
      .WillOnce(simulateSuccessfulWrite);
  connection_->write(buffer, false);

  EXPECT_CALL(*transport_socket_, doWrite(_, true)).WillOnce(simulateSuccessfulWrite);
  connection_->write(buffer, true);
}

TEST_F(MockTransportConnectionImplTest, ReadMultipleEndStream) {
  initializeConnection();
  std::shared_ptr<MockReadFilter> read_filter(new NiceMock<MockReadFilter>());
  connection_->enableHalfClose(true);
  connection_->addReadFilter(read_filter);
  EXPECT_CALL(*transport_socket_, doRead(_))
      .Times(2)
      .WillRepeatedly(Return(IoResult{PostIoAction::KeepOpen, 0, true}));
  EXPECT_CALL(*read_filter, onData(_, true));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
}

// Test that if both sides half-close, the connection is closed, with the read half-close coming
// first.
TEST_F(MockTransportConnectionImplTest, BothHalfCloseReadFirst) {
  initializeConnection();
  std::shared_ptr<MockReadFilter> read_filter(new NiceMock<MockReadFilter>());
  connection_->enableHalfClose(true);
  connection_->addReadFilter(read_filter);

  EXPECT_CALL(*transport_socket_, doRead(_))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, true}));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));

  Buffer::OwnedImpl buffer;
  EXPECT_CALL(*transport_socket_, doWrite(_, true))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Write)).WillOnce(file_ready_cb_);
  EXPECT_CALL(callbacks_, onEvent(ConnectionEvent::LocalClose));
  connection_->write(buffer, true);
}

// Test that if both sides half-close, the connection is closed, with the write half-close coming
// first.
TEST_F(MockTransportConnectionImplTest, BothHalfCloseWriteFirst) {
  initializeConnection();
  std::shared_ptr<MockReadFilter> read_filter(new NiceMock<MockReadFilter>());
  connection_->enableHalfClose(true);
  connection_->addReadFilter(read_filter);

  Buffer::OwnedImpl buffer;
  EXPECT_CALL(*transport_socket_, doWrite(_, true))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Write)).WillOnce(file_ready_cb_);
  connection_->write(buffer, true);

  EXPECT_CALL(*transport_socket_, doRead(_))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, true}));
  EXPECT_CALL(callbacks_, onEvent(ConnectionEvent::RemoteClose));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
}

// Test that if both sides half-close, but writes have not yet been written to the Transport, that
// the connection closes only when the writes complete flushing. The write half-close happens
// first.
TEST_F(MockTransportConnectionImplTest, BothHalfCloseWritesNotFlushedWriteFirst) {
  initializeConnection();
  std::shared_ptr<MockReadFilter> read_filter(new NiceMock<MockReadFilter>());
  connection_->enableHalfClose(true);
  connection_->addReadFilter(read_filter);

  Buffer::OwnedImpl buffer("data");
  EXPECT_CALL(*transport_socket_, doWrite(_, true))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Write)).WillOnce(file_ready_cb_);
  connection_->write(buffer, true);

  EXPECT_CALL(*transport_socket_, doRead(_))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, true}));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));

  EXPECT_CALL(callbacks_, onEvent(ConnectionEvent::LocalClose));
  EXPECT_CALL(*transport_socket_, doWrite(_, true)).WillOnce(simulateSuccessfulWrite);
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
}

// Test that if both sides half-close, but writes have not yet been written to the Transport, that
// the connection closes only when the writes complete flushing. The read half-close happens
// first.
TEST_F(MockTransportConnectionImplTest, BothHalfCloseWritesNotFlushedReadFirst) {
  initializeConnection();
  std::shared_ptr<MockReadFilter> read_filter(new NiceMock<MockReadFilter>());
  connection_->enableHalfClose(true);
  connection_->addReadFilter(read_filter);

  EXPECT_CALL(*transport_socket_, doRead(_))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, true}));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));

  Buffer::OwnedImpl buffer("data");
  EXPECT_CALL(*transport_socket_, doWrite(_, true))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Write)).WillOnce(file_ready_cb_);
  connection_->write(buffer, true);

  EXPECT_CALL(*transport_socket_, doWrite(_, true))
      .WillOnce([](Buffer::Instance& data, bool) -> IoResult {
        uint64_t len = data.length();
        data.drain(len);
        return {PostIoAction::KeepOpen, len, false};
      });
  EXPECT_CALL(callbacks_, onEvent(ConnectionEvent::LocalClose));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
}

// Test that if end_stream is raised, but a filter stops iteration, that end_stream
// propagates correctly.
TEST_F(MockTransportConnectionImplTest, ReadEndStreamStopIteration) {
  initializeConnection();
  const std::string val("a");
  std::shared_ptr<MockReadFilter> read_filter1(new StrictMock<MockReadFilter>());
  std::shared_ptr<MockReadFilter> read_filter2(new StrictMock<MockReadFilter>());
  connection_->enableHalfClose(true);
  connection_->addReadFilter(read_filter1);
  connection_->addReadFilter(read_filter2);

  EXPECT_CALL(*read_filter1, onNewConnection()).WillOnce(Return(FilterStatus::Continue));
  EXPECT_CALL(*read_filter2, onNewConnection()).WillOnce(Return(FilterStatus::Continue));
  EXPECT_CALL(*transport_socket_, doRead(_)).WillOnce([val](Buffer::Instance& buffer) -> IoResult {
    buffer.add(val.c_str(), val.size());
    return {PostIoAction::KeepOpen, val.size(), true};
  });

  EXPECT_CALL(*read_filter1, onData(BufferString(val), true))
      .WillOnce(Return(FilterStatus::StopIteration));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));

  EXPECT_CALL(*read_filter2, onData(BufferString(val), true))
      .WillOnce(Return(FilterStatus::StopIteration));
  read_filter1->callbacks_->continueReading();
}

// Test that if end_stream is written, but a filter stops iteration, that end_stream
// propagates correctly.
TEST_F(MockTransportConnectionImplTest, WriteEndStreamStopIteration) {
  initializeConnection();
  const std::string val("a");
  std::shared_ptr<MockWriteFilter> write_filter1(new StrictMock<MockWriteFilter>());
  std::shared_ptr<MockWriteFilter> write_filter2(new StrictMock<MockWriteFilter>());
  connection_->enableHalfClose(true);
  connection_->addWriteFilter(write_filter2);
  connection_->addWriteFilter(write_filter1);

  EXPECT_CALL(*write_filter1, onWrite(BufferString(val), true))
      .WillOnce(Return(FilterStatus::StopIteration));
  Buffer::OwnedImpl buffer(val);
  connection_->write(buffer, true);

  EXPECT_CALL(*write_filter1, onWrite(BufferString(val), true))
      .WillOnce(Return(FilterStatus::Continue));
  EXPECT_CALL(*write_filter2, onWrite(BufferString(val), true))
      .WillOnce(Return(FilterStatus::Continue));
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Write));
  connection_->write(buffer, true);
}

// writeBufferLength() counts the written bytes that the transport socket hasn't taken yet, and
// bytes-sent callbacks see the length the write left.
TEST_F(MockTransportConnectionImplTest, WriteBufferLengthCountsBytesNotYetWritten) {
  initializeConnection();
  EXPECT_EQ(connection_->writeBufferLength(), std::optional<uint64_t>(0));
  std::vector<std::optional<uint64_t>> seen_after_writes;
  connection_->addBytesSentCallback([&](uint64_t) {
    seen_after_writes.push_back(connection_->writeBufferLength());
    return true;
  });

  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Write));
  Buffer::OwnedImpl data("0123456789");
  connection_->write(data, false);
  EXPECT_EQ(connection_->writeBufferLength(), std::optional<uint64_t>(10));

  // The transport socket takes part of the buffer.
  EXPECT_CALL(*transport_socket_, doWrite(_, _))
      .WillOnce(Invoke([](Buffer::Instance& buffer, bool) -> IoResult {
        buffer.drain(4);
        return {PostIoAction::KeepOpen, 4, false};
      }));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(connection_->writeBufferLength(), std::optional<uint64_t>(6));

  EXPECT_CALL(*transport_socket_, doWrite(_, _)).WillOnce(Invoke(simulateSuccessfulWrite));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(connection_->writeBufferLength(), std::optional<uint64_t>(0));
  EXPECT_THAT(seen_after_writes,
              testing::ElementsAre(std::optional<uint64_t>(6), std::optional<uint64_t>(0)));

  // Closing discards anything unwritten, so a closed connection reports nothing.
  connection_->close(ConnectionCloseType::NoFlush);
  EXPECT_FALSE(connection_->writeBufferLength().has_value());
}

// Validate that when the transport signals ConnectionEvent::Connected, that we
// check for pending write buffer content.
TEST_F(MockTransportConnectionImplTest, WriteReadyOnConnected) {
  initializeConnection();
  InSequence s;

  // Queue up some data in write buffer, simulating what happens in SSL handshake.
  const std::string val("some data");
  Buffer::OwnedImpl buffer(val);
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Write)).WillOnce(file_ready_cb_);
  EXPECT_CALL(*transport_socket_, doWrite(BufferString(val), false))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  connection_->write(buffer, false);

  // A read event happens, resulting in handshake completion and
  // raiseEvent(Network::ConnectionEvent::Connected). Since we have data queued
  // in the write buffer, we should see a doWrite with this data.
  EXPECT_CALL(*transport_socket_, doRead(_)).WillOnce([this] {
    transport_socket_callbacks_->raiseEvent(Network::ConnectionEvent::Connected);
    return IoResult{PostIoAction::KeepOpen, 0, false};
  });
  EXPECT_CALL(*transport_socket_, doWrite(BufferString(val), false))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  EXPECT_CALL(*transport_socket_, doWrite(_, true))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, true}));
}

// Test the interface used by external consumers.
TEST_F(MockTransportConnectionImplTest, FlushWriteBufferAndRtt) {
  initializeConnection();
  InSequence s;

  // Queue up some data in write buffer.
  const std::string val("some data");
  Buffer::OwnedImpl buffer(val);
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Write)).WillOnce(file_ready_cb_);
  EXPECT_CALL(*transport_socket_, doWrite(BufferString(val), false))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  connection_->write(buffer, false);

  // Make sure calling the rtt function doesn't cause problems.
  connection_->lastRoundTripTime();

  // A read event triggers underlying socket to ask for more data.
  EXPECT_CALL(*transport_socket_, doRead(_)).WillOnce([this] {
    transport_socket_callbacks_->flushWriteBuffer();
    return IoResult{PostIoAction::KeepOpen, 0, false};
  });
  EXPECT_CALL(*transport_socket_, doWrite(BufferString(val), false))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  EXPECT_CALL(*transport_socket_, doWrite(_, true))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, true}));
}

// Writes the first 4 bytes of the buffer, as a socket does when its send buffer is nearly full.
IoResult simulatePartialWrite(Buffer::Instance& buffer, bool) {
  buffer.drain(4);
  return {PostIoAction::KeepOpen, 4, false};
}

// Clear-text bytes still buffered when the switch is requested are written through the transport
// socket before it is asked to switch. Bytes written after the switch are not written by a later
// call, which still reaches the transport socket.
TEST_F(MockTransportConnectionImplTest, SecureTransportWritesBufferedClearTextFirst) {
  initializeConnection();
  Buffer::OwnedImpl clear_text("clear-text");
  connection_->write(clear_text, false);

  {
    InSequence s;
    EXPECT_CALL(*transport_socket_, doWrite(BufferString("clear-text"), false))
        .WillOnce(Invoke(simulateSuccessfulWrite));
    EXPECT_CALL(*transport_socket_, startSecureTransport()).WillOnce(Return(true));
  }
  EXPECT_TRUE(connection_->startSecureTransport());
  testing::Mock::VerifyAndClearExpectations(transport_socket_);

  Buffer::OwnedImpl secure("secure");
  connection_->write(secure, false);
  EXPECT_CALL(*transport_socket_, doWrite(_, _)).Times(0);
  EXPECT_CALL(*transport_socket_, startSecureTransport()).WillOnce(Return(true));
  EXPECT_TRUE(connection_->startSecureTransport());
  // The close in the fixture's destructor writes what is left.
  testing::Mock::VerifyAndClearExpectations(transport_socket_);
}

// A write filter requests the switch while its bytes are still in the filter chain. They reach
// the write buffer only after the chain returns, so the switch is refused and they stay
// clear-text.
TEST_F(MockTransportConnectionImplTest, SecureTransportRefusedFromWriteFilterWithBytes) {
  initializeConnection();
  auto filter = std::make_shared<StrictMock<MockWriteFilter>>();
  connection_->addWriteFilter(filter);

  EXPECT_CALL(*filter, onWrite(BufferString("clear-text"), false)).WillOnce([this] {
    EXPECT_FALSE(connection_->startSecureTransport());
    return FilterStatus::Continue;
  });
  EXPECT_CALL(*transport_socket_, doWrite(_, _)).Times(0);
  EXPECT_CALL(*transport_socket_, startSecureTransport()).Times(0);
  Buffer::OwnedImpl clear_text("clear-text");
  connection_->write(clear_text, false);
  testing::Mock::VerifyAndClearExpectations(transport_socket_);

  InSequence s;
  EXPECT_CALL(*transport_socket_, doWrite(BufferString("clear-text"), false))
      .WillOnce(Invoke(simulateSuccessfulWrite));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_CALL(*transport_socket_, startSecureTransport()).WillOnce(Return(true));
  EXPECT_TRUE(connection_->startSecureTransport());
}

// The same refusal applies to bytes that a filter injects back into the write filter chain.
TEST_F(MockTransportConnectionImplTest, SecureTransportRefusedFromInjectedWriteWithBytes) {
  initializeConnection();
  auto injecting_filter = std::make_shared<StrictMock<MockWriteFilter>>();
  auto switching_filter = std::make_shared<StrictMock<MockWriteFilter>>();
  connection_->addWriteFilter(switching_filter);
  connection_->addWriteFilter(injecting_filter);

  EXPECT_CALL(*injecting_filter, onWrite(BufferString("clear-text"), false))
      .WillOnce([&](Buffer::Instance& buffer, bool end_stream) {
        Buffer::OwnedImpl injected;
        injected.move(buffer);
        injecting_filter->write_callbacks_->injectWriteDataToFilterChain(injected, end_stream);
        return FilterStatus::StopIteration;
      });
  EXPECT_CALL(*switching_filter, onWrite(BufferString("clear-text"), false)).WillOnce([this] {
    EXPECT_FALSE(connection_->startSecureTransport());
    return FilterStatus::Continue;
  });
  EXPECT_CALL(*transport_socket_, doWrite(_, _)).Times(0);
  EXPECT_CALL(*transport_socket_, startSecureTransport()).Times(0);
  Buffer::OwnedImpl clear_text("clear-text");
  connection_->write(clear_text, false);
  testing::Mock::VerifyAndClearExpectations(transport_socket_);

  InSequence s;
  EXPECT_CALL(*transport_socket_, doWrite(BufferString("clear-text"), false))
      .WillOnce(Invoke(simulateSuccessfulWrite));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_CALL(*transport_socket_, startSecureTransport()).WillOnce(Return(true));
  EXPECT_TRUE(connection_->startSecureTransport());
}

// A nested write with no bytes does not hide the bytes that the outer filter iteration holds.
TEST_F(MockTransportConnectionImplTest, SecureTransportRefusedWhileOuterWriteFilterHoldsBytes) {
  initializeConnection();
  auto filter = std::make_shared<StrictMock<MockWriteFilter>>();
  connection_->addWriteFilter(filter);

  EXPECT_CALL(*filter, onWrite(BufferString("clear-text"), false)).WillOnce([this] {
    Buffer::OwnedImpl empty;
    connection_->write(empty, false);
    // The outer iteration holds its bytes again once the nested write has returned.
    EXPECT_FALSE(connection_->startSecureTransport());
    return FilterStatus::Continue;
  });
  EXPECT_CALL(*filter, onWrite(BufferString(""), false)).WillOnce([this] {
    EXPECT_FALSE(connection_->startSecureTransport());
    return FilterStatus::Continue;
  });
  EXPECT_CALL(*transport_socket_, startSecureTransport()).Times(0);
  Buffer::OwnedImpl clear_text("clear-text");
  connection_->write(clear_text, false);

  EXPECT_CALL(*transport_socket_, doWrite(BufferString("clear-text"), false))
      .WillOnce(Invoke(simulateSuccessfulWrite));
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
}

// After the first switch, bytes in the write filter chain belong to the secure phase, so a request
// from a write filter that holds bytes is not refused.
TEST_F(MockTransportConnectionImplTest, SecureTransportFromWriteFilterWithBytesAfterSwitch) {
  initializeConnection();
  auto filter = std::make_shared<StrictMock<MockWriteFilter>>();
  connection_->addWriteFilter(filter);

  EXPECT_CALL(*transport_socket_, startSecureTransport()).Times(2).WillRepeatedly(Return(true));
  EXPECT_TRUE(connection_->startSecureTransport());

  EXPECT_CALL(*filter, onWrite(BufferString("secure"), false)).WillOnce([this] {
    EXPECT_TRUE(connection_->startSecureTransport());
    return FilterStatus::Continue;
  });
  Buffer::OwnedImpl secure("secure");
  connection_->write(secure, false);
}

// A write filter that consumed its bytes leaves nothing to send in clear-text, so it can switch.
TEST_F(MockTransportConnectionImplTest, SecureTransportAllowedAfterWriteFilterDrainsBytes) {
  initializeConnection();
  auto filter = std::make_shared<StrictMock<MockWriteFilter>>();
  connection_->addWriteFilter(filter);

  EXPECT_CALL(*filter, onWrite(BufferString("clear-text"), false))
      .WillOnce([this](Buffer::Instance& buffer, bool) {
        buffer.drain(buffer.length());
        EXPECT_TRUE(connection_->startSecureTransport());
        return FilterStatus::Continue;
      });
  EXPECT_CALL(*transport_socket_, startSecureTransport()).WillOnce(Return(true));
  Buffer::OwnedImpl clear_text("clear-text");
  connection_->write(clear_text, false);
}

// With the runtime guard off, a request from a write filter goes to the transport socket as before.
TEST_F(MockTransportConnectionImplTest,
       SecureTransportDelegatedFromWriteFilterWithRuntimeGuardOff) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.flush_clear_text_before_secure_transport", "false"}});
  initializeConnection();
  auto filter = std::make_shared<StrictMock<MockWriteFilter>>();
  connection_->addWriteFilter(filter);

  EXPECT_CALL(*filter, onWrite(BufferString("clear-text"), false)).WillOnce([this] {
    EXPECT_TRUE(connection_->startSecureTransport());
    return FilterStatus::Continue;
  });
  EXPECT_CALL(*transport_socket_, startSecureTransport()).WillOnce(Return(true));
  Buffer::OwnedImpl clear_text("clear-text");
  connection_->write(clear_text, false);
}

// When the socket takes only part of the clear-text bytes, the switch is refused so that the rest
// is not encrypted. A later call succeeds once the rest can be written.
TEST_F(MockTransportConnectionImplTest, SecureTransportRefusedAfterPartialWrite) {
  initializeConnection();
  Buffer::OwnedImpl clear_text("clear-text");
  connection_->write(clear_text, false);

  EXPECT_CALL(*transport_socket_, doWrite(BufferString("clear-text"), false))
      .WillOnce(Invoke(simulatePartialWrite));
  EXPECT_CALL(*transport_socket_, startSecureTransport()).Times(0);
  EXPECT_FALSE(connection_->startSecureTransport());
  EXPECT_EQ(Connection::State::Open, connection_->state());
  testing::Mock::VerifyAndClearExpectations(transport_socket_);

  InSequence s;
  EXPECT_CALL(*transport_socket_, doWrite(BufferString("r-text"), false))
      .WillOnce(Invoke(simulateSuccessfulWrite));
  EXPECT_CALL(*transport_socket_, startSecureTransport()).WillOnce(Return(true));
  EXPECT_TRUE(connection_->startSecureTransport());
}

// The write of the clear-text bytes takes every byte and then closes the connection, here from a
// bytes-sent callback. The switch is refused.
TEST_F(MockTransportConnectionImplTest, SecureTransportRefusedWhenWriteClosesConnection) {
  initializeConnection();
  Buffer::OwnedImpl clear_text("clear-text");
  connection_->write(clear_text, false);
  connection_->addBytesSentCallback([this](uint64_t) {
    connection_->close(ConnectionCloseType::NoFlush);
    return true;
  });

  EXPECT_CALL(*transport_socket_, doWrite(BufferString("clear-text"), false))
      .WillOnce(Invoke(simulateSuccessfulWrite));
  EXPECT_CALL(*transport_socket_, startSecureTransport()).Times(0);
  EXPECT_FALSE(connection_->startSecureTransport());
  EXPECT_EQ(Connection::State::Closed, connection_->state());
}

TEST_F(MockTransportConnectionImplTest, SecureTransportRefusedWhenFlushReturnsClose) {
  initializeConnection();
  Buffer::OwnedImpl clear_text("clear-text");
  connection_->write(clear_text, false);

  EXPECT_CALL(*transport_socket_, doWrite(BufferString("clear-text"), false))
      .WillOnce([](Buffer::Instance& buffer, bool end_stream) {
        auto result = simulateSuccessfulWrite(buffer, end_stream);
        result.action_ = PostIoAction::Close;
        return result;
      });
  EXPECT_CALL(*transport_socket_, startSecureTransport()).Times(0);
  EXPECT_FALSE(connection_->startSecureTransport());
  EXPECT_EQ(Connection::State::Closed, connection_->state());
}

TEST_F(MockTransportConnectionImplTest, SecureTransportRefusedWhenFlushGetsReset) {
  initializeConnection();
  Buffer::OwnedImpl clear_text("clear-text");
  connection_->write(clear_text, false);

  EXPECT_CALL(*transport_socket_, doWrite(BufferString("clear-text"), false))
      .WillOnce([](Buffer::Instance& buffer, bool end_stream) {
        auto result = simulateSuccessfulWrite(buffer, end_stream);
        result.err_code_ = Api::IoError::IoErrorCode::ConnectionReset;
        return result;
      });
  EXPECT_CALL(*transport_socket_, startSecureTransport()).Times(0);
  EXPECT_FALSE(connection_->startSecureTransport());
  EXPECT_EQ(Connection::State::Closed, connection_->state());
  EXPECT_EQ(StreamInfo::DetectedCloseType::RemoteReset, connection_->detectedCloseType());
}

TEST_F(MockTransportConnectionImplTest, SecureTransportRefusedByTransportAfterFlush) {
  initializeConnection();
  Buffer::OwnedImpl clear_text("clear-text");
  connection_->write(clear_text, false);

  InSequence s;
  EXPECT_CALL(*transport_socket_, doWrite(BufferString("clear-text"), false))
      .WillOnce(Invoke(simulateSuccessfulWrite));
  EXPECT_CALL(*transport_socket_, startSecureTransport()).WillOnce(Return(false));
  EXPECT_FALSE(connection_->startSecureTransport());
  EXPECT_EQ(Connection::State::Open, connection_->state());

  Buffer::OwnedImpl more_clear_text("more clear-text");
  connection_->write(more_clear_text, false);
  EXPECT_CALL(*transport_socket_, doWrite(BufferString("more clear-text"), false))
      .WillOnce(Invoke(simulateSuccessfulWrite));
  EXPECT_CALL(*transport_socket_, startSecureTransport()).WillOnce(Return(true));
  EXPECT_TRUE(connection_->startSecureTransport());
}

// A bytes-sent callback run by the write of the clear-text bytes requests the switch again. The
// inner request is refused and the transport socket is asked to switch once, by the outer one.
TEST_F(MockTransportConnectionImplTest, SecureTransportRefusedWhenRequestedDuringItsWrite) {
  initializeConnection();
  Buffer::OwnedImpl clear_text("clear-text");
  connection_->write(clear_text, false);
  int inner_calls = 0;
  bool inner_result = true;
  connection_->addBytesSentCallback([&](uint64_t) {
    ++inner_calls;
    inner_result = connection_->startSecureTransport();
    return false;
  });

  InSequence s;
  EXPECT_CALL(*transport_socket_, doWrite(BufferString("clear-text"), false))
      .WillOnce(Invoke(simulateSuccessfulWrite));
  EXPECT_CALL(*transport_socket_, startSecureTransport()).WillOnce(Return(true));
  EXPECT_TRUE(connection_->startSecureTransport());
  EXPECT_EQ(1, inner_calls);
  EXPECT_FALSE(inner_result);
}

// An event loop write takes part of the clear-text bytes and its bytes-sent callback requests the
// switch. The switch is refused without writing from inside the connection's own write.
TEST_F(MockTransportConnectionImplTest, SecureTransportRefusedFromWriteCallbackWithBufferedBytes) {
  initializeConnection();
  Buffer::OwnedImpl clear_text("clear-text");
  connection_->write(clear_text, false);
  int callback_calls = 0;
  bool callback_result = true;
  connection_->addBytesSentCallback([&](uint64_t) {
    ++callback_calls;
    callback_result = connection_->startSecureTransport();
    return false;
  });

  EXPECT_CALL(*transport_socket_, doWrite(BufferString("clear-text"), false))
      .WillOnce(Invoke(simulatePartialWrite));
  EXPECT_CALL(*transport_socket_, startSecureTransport()).Times(0);
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_EQ(1, callback_calls);
  EXPECT_FALSE(callback_result);
  EXPECT_EQ(Connection::State::Open, connection_->state());
  // The close in the fixture's destructor writes what is left.
  testing::Mock::VerifyAndClearExpectations(transport_socket_);
}

// A low watermark callback runs inside the transport socket's write, with bytes still buffered.
// The switch is refused without writing from inside that write.
TEST_F(MockTransportConnectionImplTest, SecureTransportRefusedFromLowWatermarkDuringWrite) {
  initializeConnection();
  connection_->setBufferLimits(8);
  Buffer::OwnedImpl clear_text("clear-text");
  EXPECT_CALL(callbacks_, onAboveWriteBufferHighWatermark());
  connection_->write(clear_text, false);

  EXPECT_CALL(callbacks_, onBelowWriteBufferLowWatermark()).WillOnce([this] {
    EXPECT_FALSE(connection_->startSecureTransport());
  });
  EXPECT_CALL(*transport_socket_, startSecureTransport()).Times(0);
  EXPECT_CALL(*transport_socket_, doWrite(BufferString("clear-text"), false))
      .WillOnce([](Buffer::Instance& buffer, bool) {
        // Fall below the low watermark without emptying the buffer.
        buffer.drain(7);
        return IoResult{PostIoAction::KeepOpen, 7, false};
      });
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  connection_->close(ConnectionCloseType::Abort);
}

TEST_F(MockTransportConnectionImplTest, SecureTransportRefusedAfterNestedWrite) {
  initializeConnection();
  Buffer::OwnedImpl clear_text("clear-text");
  connection_->write(clear_text, false);
  bool callback_called = false;
  connection_->addBytesSentCallback([&](uint64_t bytes_sent) {
    EXPECT_EQ(4, bytes_sent);
    EXPECT_FALSE(connection_->startSecureTransport());
    callback_called = true;
    return false;
  });

  {
    InSequence s;
    EXPECT_CALL(*transport_socket_, doWrite(BufferString("clear-text"), false))
        .WillOnce([this](Buffer::Instance& buffer, bool end_stream) {
          transport_socket_callbacks_->raiseEvent(ConnectionEvent::Connected);
          return simulatePartialWrite(buffer, end_stream);
        });
    EXPECT_CALL(*transport_socket_, doWrite(BufferString("clear-text"), false))
        .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  }
  EXPECT_CALL(*transport_socket_, startSecureTransport()).Times(0);
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));
  EXPECT_TRUE(callback_called);
  connection_->close(ConnectionCloseType::Abort);
}

TEST_F(MockTransportConnectionImplTest, SecureTransportRefusedOnClosingConnection) {
  initializeConnection();
  const std::chrono::milliseconds timeout(5);
  auto* timer = new Event::MockTimer(&dispatcher_);
  EXPECT_CALL(*timer, enableTimer(timeout, _));
  EXPECT_CALL(*timer, disableTimer());
  connection_->setDelayedCloseTimeout(timeout);
  connection_->close(ConnectionCloseType::FlushWriteAndDelay);
  ASSERT_EQ(Connection::State::Closing, connection_->state());

  EXPECT_CALL(*transport_socket_, startSecureTransport()).Times(0);
  EXPECT_FALSE(connection_->startSecureTransport());
}

TEST_F(MockTransportConnectionImplTest, SecureTransportRefusedOnClosedConnection) {
  initializeConnection();
  connection_->close(ConnectionCloseType::NoFlush);

  EXPECT_CALL(*transport_socket_, startSecureTransport()).Times(0);
  EXPECT_FALSE(connection_->startSecureTransport());
}

// With the runtime guard off, the switch is delegated to the transport socket as is.
TEST_F(MockTransportConnectionImplTest, SecureTransportDelegatedWithRuntimeGuardOff) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.flush_clear_text_before_secure_transport", "false"}});
  initializeConnection();
  Buffer::OwnedImpl clear_text("clear-text");
  connection_->write(clear_text, false);

  EXPECT_CALL(*transport_socket_, doWrite(_, _)).Times(0);
  EXPECT_CALL(*transport_socket_, startSecureTransport()).WillOnce(Return(true));
  EXPECT_TRUE(connection_->startSecureTransport());
  testing::Mock::VerifyAndClearExpectations(transport_socket_);

  connection_->close(ConnectionCloseType::NoFlush);
  EXPECT_CALL(*transport_socket_, startSecureTransport()).WillOnce(Return(false));
  EXPECT_FALSE(connection_->startSecureTransport());
}

TEST_F(MockTransportConnectionImplTest, SecureTransportSwitchRememberedWhenRuntimeGuardEnabled) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.flush_clear_text_before_secure_transport", "false"}});
  initializeConnection();
  EXPECT_CALL(*transport_socket_, startSecureTransport()).WillOnce(Return(true));
  EXPECT_TRUE(connection_->startSecureTransport());

  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.flush_clear_text_before_secure_transport", "true"}});
  Buffer::OwnedImpl secure("secure");
  connection_->write(secure, false);
  EXPECT_CALL(*transport_socket_, doWrite(_, _)).Times(0);
  EXPECT_CALL(*transport_socket_, startSecureTransport()).WillOnce(Return(false));
  EXPECT_FALSE(connection_->startSecureTransport());
  connection_->close(ConnectionCloseType::Abort);
}

TEST_F(MockTransportConnectionImplTest, BufferHighWatermarkTimeoutClosesConnection) {
  initializeConnection();
  InSequence s;

  const std::chrono::milliseconds timeout(5);
  auto* buffer_timer = new Event::MockTimer(&dispatcher_);

  connection_->setBufferLimits(1);
  connection_->setBufferHighWatermarkTimeout(timeout);

  Buffer::OwnedImpl data("data");
  EXPECT_CALL(*buffer_timer, enabled()).WillOnce(Return(false));
  EXPECT_CALL(*buffer_timer, enableTimer(timeout, _));
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Write)).WillOnce(file_ready_cb_);
  EXPECT_CALL(*transport_socket_, doWrite(BufferString("data"), _))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  connection_->write(data, false);

  // Timer callback fires - closeSocket is called first, then during buffer drain enabled() is
  // checked
  EXPECT_CALL(*transport_socket_, closeSocket(ConnectionEvent::LocalClose, false));
  EXPECT_CALL(*buffer_timer, enabled()).WillOnce(Return(false));
  buffer_timer->invokeCallback();
  EXPECT_EQ(static_cast<const Network::Connection&>(*connection_).localCloseReason(),
            StreamInfo::LocalCloseReasons::get().BufferHighWatermarkTimeout);
}

TEST_F(MockTransportConnectionImplTest, ZeroBufferHighWatermarkTimeoutDoesNotScheduleTimer) {
  initializeConnection();

  connection_->setBufferLimits(1);
  connection_->setBufferHighWatermarkTimeout(std::chrono::milliseconds(0));

  Buffer::OwnedImpl data("data");
  EXPECT_CALL(dispatcher_, createTimer_(_)).Times(0);
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Write)).WillOnce(file_ready_cb_);
  EXPECT_CALL(*transport_socket_, doWrite(BufferString("data"), _))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  EXPECT_CALL(*transport_socket_, doWrite(_, true))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, true}));
  connection_->write(data, false);
}

TEST_F(MockTransportConnectionImplTest, BufferHighWatermarkTimeoutCancelledOnDrain) {
  initializeConnection();
  InSequence s;

  const std::chrono::milliseconds timeout(10);
  auto* buffer_timer = new Event::MockTimer(&dispatcher_);

  connection_->setBufferLimits(1);
  connection_->setBufferHighWatermarkTimeout(timeout);

  Buffer::OwnedImpl data("bytes");
  EXPECT_CALL(*buffer_timer, enabled()).WillOnce(Return(false));
  EXPECT_CALL(*buffer_timer, enableTimer(timeout, _));
  EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Write)).WillOnce(file_ready_cb_);
  EXPECT_CALL(*transport_socket_, doWrite(BufferString("bytes"), _))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  connection_->write(data, false);

  EXPECT_CALL(*transport_socket_, doWrite(BufferString("bytes"), _))
      .WillOnce(&MockTransportConnectionImplTest::simulateSuccessfulWrite);
  EXPECT_CALL(*buffer_timer, enabled()).WillOnce(Return(true));
  EXPECT_CALL(*buffer_timer, disableTimer());
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Write));

  EXPECT_CALL(*transport_socket_, closeSocket(_, _));
  connection_->close(ConnectionCloseType::NoFlush);
}

TEST_F(MockTransportConnectionImplTest, ReadBufferHighWatermarkSchedulesTimeout) {
  initializeConnection();
  InSequence s;

  const std::chrono::milliseconds timeout(7);
  auto* buffer_timer = new Event::MockTimer(&dispatcher_);

  connection_->setBufferLimits(1);
  connection_->setBufferHighWatermarkTimeout(timeout);

  EXPECT_CALL(*buffer_timer, enabled()).WillOnce(Return(false));
  EXPECT_CALL(*buffer_timer, enableTimer(timeout, _));
  StreamBuffer read_buffer = connection_->getReadBuffer();
  read_buffer.buffer.add("xy");
}

TEST_F(MockTransportConnectionImplTest, ReadBufferHighWatermarkTimeoutCancelledOnDrain) {
  initializeConnection();
  InSequence s;

  const std::chrono::milliseconds timeout(9);
  auto* buffer_timer = new Event::MockTimer(&dispatcher_);

  connection_->setBufferLimits(1);
  connection_->setBufferHighWatermarkTimeout(timeout);

  StreamBuffer read_buffer = connection_->getReadBuffer();
  EXPECT_CALL(*buffer_timer, enabled()).WillOnce(Return(false));
  EXPECT_CALL(*buffer_timer, enableTimer(timeout, _));
  read_buffer.buffer.add("xy");
  EXPECT_CALL(*buffer_timer, enabled()).WillOnce(Return(true));
  EXPECT_CALL(*buffer_timer, disableTimer());
  read_buffer.buffer.drain(read_buffer.buffer.length());
}

TEST_F(MockTransportConnectionImplTest, UpdatingBufferHighWatermarkTimeoutResetsTimer) {
  initializeConnection();
  InSequence s;

  const std::chrono::milliseconds timeout1(7);
  const std::chrono::milliseconds timeout2(11);
  auto* buffer_timer1 = new Event::MockTimer(&dispatcher_);

  connection_->setBufferLimits(1);
  connection_->setBufferHighWatermarkTimeout(timeout1);

  StreamBuffer read_buffer = connection_->getReadBuffer();
  EXPECT_CALL(*buffer_timer1, enabled()).WillOnce(Return(false));
  EXPECT_CALL(*buffer_timer1, enableTimer(timeout1, _));
  read_buffer.buffer.add("xy");

  // setBufferHighWatermarkTimeout checks enabled() then disables, then schedules which checks
  // enabled() again
  EXPECT_CALL(*buffer_timer1, enabled()).WillOnce(Return(true));
  EXPECT_CALL(*buffer_timer1, disableTimer());
  EXPECT_CALL(*buffer_timer1, enabled()).WillOnce(Return(false));
  EXPECT_CALL(*buffer_timer1, enableTimer(timeout2, _));
  connection_->setBufferHighWatermarkTimeout(timeout2);
}

TEST_F(MockTransportConnectionImplTest, UpdatingBufferHighWatermarkTimeoutToZeroCancelsTimer) {
  initializeConnection();
  InSequence s;

  const std::chrono::milliseconds timeout(7);
  auto* buffer_timer = new Event::MockTimer(&dispatcher_);

  connection_->setBufferLimits(1);
  connection_->setBufferHighWatermarkTimeout(timeout);

  StreamBuffer read_buffer = connection_->getReadBuffer();
  EXPECT_CALL(*buffer_timer, enabled()).WillOnce(Return(false));
  EXPECT_CALL(*buffer_timer, enableTimer(timeout, _));
  read_buffer.buffer.add("xy");

  // setBufferHighWatermarkTimeout(0) checks enabled() then disables, but doesn't reschedule
  EXPECT_CALL(*buffer_timer, enabled()).WillOnce(Return(true));
  EXPECT_CALL(*buffer_timer, disableTimer());
  connection_->setBufferHighWatermarkTimeout(std::chrono::milliseconds(0));
}

// Fixture for validating behavior after a connection is closed.
class PostCloseConnectionImplTest : public MockTransportConnectionImplTest {
public:
  PostCloseConnectionImplTest() { MockTransportConnectionImplTest::initializeConnection(); }

protected:
  // Setup connection, single read event.
  void initialize() {
    connection_->addReadFilter(read_filter_);
    connection_->setDelayedCloseTimeout(std::chrono::milliseconds(100));

    EXPECT_CALL(*transport_socket_, doRead(_))
        .WillOnce([this](Buffer::Instance& buffer) -> IoResult {
          buffer.add(val_.c_str(), val_.size());
          return {PostIoAction::KeepOpen, val_.size(), false};
        });
    EXPECT_CALL(*read_filter_, onNewConnection());
    EXPECT_CALL(*read_filter_, onData(_, _));
    EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  }

  void writeSomeData() {
    Buffer::OwnedImpl buffer("data");
    EXPECT_CALL(*file_event_, activate(Event::FileReadyType::Write));
    connection_->write(buffer, false);
  }

  const std::string val_{"a"};
  std::shared_ptr<MockReadFilter> read_filter_{new StrictMock<MockReadFilter>()};
};

// Test that if a read event occurs after
// close(ConnectionCloseType::FlushWriteAndDelay), the read is not propagated to
// a read filter.
TEST_F(PostCloseConnectionImplTest, ReadAfterCloseFlushWriteDelayIgnored) {
  InSequence s;
  initialize();

  // Delayed connection close.
  EXPECT_CALL(dispatcher_, createTimer_(_));
  EXPECT_CALL(*file_event_, setEnabled(Event::FileReadyType::Closed));
  connection_->close(ConnectionCloseType::FlushWriteAndDelay);

  // Read event, doRead() happens on connection but no filter onData().
  EXPECT_CALL(*read_filter_, onData(_, _)).Times(0);
  EXPECT_CALL(*transport_socket_, doRead(_)).WillOnce([this](Buffer::Instance& buffer) -> IoResult {
    buffer.add(val_.c_str(), val_.size());
    return {PostIoAction::KeepOpen, val_.size(), false};
  });
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  // Deferred close.
  EXPECT_CALL(*transport_socket_, closeSocket(_, _));
}

// Test that if a read event occurs after
// close(ConnectionCloseType::FlushWriteAndDelay), the read is not propagated to
// a read filter even it is closing through filter manager.
TEST_F(PostCloseConnectionImplTest, ReadAfterCloseFlushWriteDelayIgnoredWithFilterManager) {
  TestScopedRuntime scoped_runtime;
  scoped_runtime.mergeValues(
      {{"envoy.reloadable_features.connection_close_through_filter_manager", "true"}});
  InSequence s;
  initialize();

  // Delayed connection close.
  EXPECT_CALL(dispatcher_, createTimer_(_));
  EXPECT_CALL(*file_event_, setEnabled(Event::FileReadyType::Closed));
  connection_->close(ConnectionCloseType::FlushWriteAndDelay);

  // Read event, doRead() happens on connection but no filter onData().
  EXPECT_CALL(*read_filter_, onData(_, _)).Times(0);
  EXPECT_CALL(*transport_socket_, doRead(_)).WillOnce([this](Buffer::Instance& buffer) -> IoResult {
    buffer.add(val_.c_str(), val_.size());
    return {PostIoAction::KeepOpen, val_.size(), false};
  });
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  // Deferred close.
  EXPECT_CALL(*transport_socket_, closeSocket(_, _));
}

// Test that if a read event occurs after
// close(ConnectionCloseType::FlushWriteAndDelay) with pending write data, the
// read is not propagated to a read filter.
TEST_F(PostCloseConnectionImplTest, ReadAfterCloseFlushWriteDelayIgnoredWithWriteData) {
  InSequence s;
  initialize();
  writeSomeData();

  // Delayed connection close.
  EXPECT_CALL(dispatcher_, createTimer_(_));
  // With half-close semantics enabled we will not wait for early close notification.
  // See the `Envoy::Network::ConnectionImpl::readDisable()' method for more details.
  EXPECT_CALL(*file_event_, setEnabled(0));
  connection_->enableHalfClose(true);
  connection_->close(ConnectionCloseType::FlushWriteAndDelay);

  // Read event, doRead() happens on connection but no filter onData().
  EXPECT_CALL(*read_filter_, onData(_, _)).Times(0);
  EXPECT_CALL(*transport_socket_, doRead(_)).WillOnce([this](Buffer::Instance& buffer) -> IoResult {
    buffer.add(val_.c_str(), val_.size());
    return {PostIoAction::KeepOpen, val_.size(), false};
  });
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
  // We have data written above in writeSomeData(), it will be flushed here.
  EXPECT_CALL(*transport_socket_, doWrite(_, true))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  // Deferred close.
  EXPECT_CALL(*transport_socket_, closeSocket(_, _));
}

// Test that if a read event occurs after
// close(ConnectionCloseType::FlushWriteAndDelay) with pending write data and a
// transport socket than canFlushClose(), the read is not propagated to a read
// filter.
TEST_F(PostCloseConnectionImplTest, ReadAfterCloseFlushWriteDelayIgnoredCanFlushClose) {
  InSequence s;
  initialize();
  writeSomeData();

  // The path of interest is when the transport socket canFlushClose().
  ON_CALL(*transport_socket_, canFlushClose()).WillByDefault(Return(true));

  // Delayed connection close.
  EXPECT_CALL(dispatcher_, createTimer_(_));
  EXPECT_CALL(*file_event_, setEnabled(Event::FileReadyType::Write | Event::FileReadyType::Closed));
  connection_->close(ConnectionCloseType::FlushWriteAndDelay);

  // Read event, doRead() happens on connection but no filter onData().
  EXPECT_CALL(*read_filter_, onData(_, _)).Times(0);
  EXPECT_CALL(*transport_socket_, doRead(_)).WillOnce([this](Buffer::Instance& buffer) -> IoResult {
    buffer.add(val_.c_str(), val_.size());
    return {PostIoAction::KeepOpen, val_.size(), false};
  });
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));

  // Deferred close.
  EXPECT_CALL(*transport_socket_, closeSocket(_, _));
}

// Test that if a read event occurs after close(ConnectionCloseType::NoFlush),
// then no read is attempted from the transport socket and hence the read is not
// propagated to a read filter.
TEST_F(PostCloseConnectionImplTest, NoReadAfterCloseNoFlush) {
  InSequence s;
  initialize();

  // Immediate connection close.
  EXPECT_CALL(*transport_socket_, closeSocket(_, _));
  connection_->close(ConnectionCloseType::NoFlush);

  // We don't even see a doRead(), let alone an onData() callback.
  EXPECT_CALL(*read_filter_, onData(_, _)).Times(0);
  EXPECT_CALL(*transport_socket_, doRead(_)).Times(0);
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
}

// Test that if a read event occurs after close(ConnectionCloseType::FlushWrite),
// then no read is attempted from the transport socket and hence the read is not
// propagated to a read filter.
TEST_F(PostCloseConnectionImplTest, NoReadAfterCloseFlushWrite) {
  InSequence s;
  initialize();

  // Connection flush and close.
  EXPECT_CALL(*transport_socket_, closeSocket(_, _));
  connection_->close(ConnectionCloseType::FlushWrite);

  // We don't even see a doRead(), let alone an onData() callback.
  EXPECT_CALL(*read_filter_, onData(_, _)).Times(0);
  EXPECT_CALL(*transport_socket_, doRead(_)).Times(0);
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
}

// Test that if a read event occurs after close(ConnectionCloseType::FlushWrite)
// with pending write data, then no read is attempted from the transport socket
// and hence the read is not propagated to a read filter.
TEST_F(PostCloseConnectionImplTest, NoReadAfterCloseFlushWriteWriteData) {
  InSequence s;
  initialize();
  writeSomeData();

  // Connection flush and close. We have data written above in writeSomeData(),
  // it will be flushed here.
  EXPECT_CALL(*transport_socket_, doWrite(_, true))
      .WillOnce(Return(IoResult{PostIoAction::KeepOpen, 0, false}));
  EXPECT_CALL(*transport_socket_, closeSocket(_, _));
  connection_->close(ConnectionCloseType::FlushWrite);

  // We don't even see a doRead(), let alone an onData() callback.
  EXPECT_CALL(*read_filter_, onData(_, _)).Times(0);
  EXPECT_CALL(*transport_socket_, doRead(_)).Times(0);
  EXPECT_OK(file_ready_cb_(Event::FileReadyType::Read));
}

// Test that close(ConnectionCloseType::Abort) won't write and flush pending data.
TEST_F(PostCloseConnectionImplTest, CloseAbort) {
  InSequence s;
  initialize();
  writeSomeData();

  // Connection abort. We have data written above in writeSomeData(),
  // it won't be written and flushed due to ``ConnectionCloseType::Abort``.
  EXPECT_CALL(*transport_socket_, doWrite(_, true)).Times(0);
  EXPECT_CALL(*transport_socket_, closeSocket(_, _));
  connection_->close(ConnectionCloseType::Abort);
}

// Test that close(ConnectionCloseType::AbortReset) won't write and flush pending data.
TEST_F(PostCloseConnectionImplTest, AbortReset) {
  InSequence s;
  initialize();
  writeSomeData();

  // Connection abort. We have data written above in writeSomeData(),
  // it won't be written and flushed due to ``ConnectionCloseType::AbortReset``.
  EXPECT_CALL(*transport_socket_, doWrite(_, true)).Times(0);
  EXPECT_CALL(*transport_socket_, closeSocket(_, _));
  connection_->close(ConnectionCloseType::AbortReset);
}

class ReadBufferLimitTest : public ConnectionImplTest {
public:
  void readBufferLimitTest(uint32_t read_buffer_limit, uint32_t expected_chunk_size,
                           size_t short_readv = 0) {
    const uint32_t buffer_size = 256 * 1024;
    dispatcher_ = api_->allocateDispatcher("test_thread");
    socket_ = std::make_shared<Network::Test::TcpListenSocketImmediateListen>(
        Network::Test::getCanonicalLoopbackAddress(GetParam()));
    NiceMock<Network::MockListenerConfig> listener_config;
    Server::ThreadLocalOverloadStateOptRef overload_state;
    listener_ = std::make_unique<Network::TcpListenerImpl>(
        *dispatcher_, api_->randomGenerator(), runtime_, socket_, listener_callbacks_,
        listener_config.bindToPort(), listener_config.ignoreGlobalConnLimit(),
        listener_config.shouldBypassOverloadManager(),
        listener_config.maxConnectionsToAcceptPerSocketEvent(), overload_state);

    client_connection_ = dispatcher_->createClientConnection(
        socket_->connectionInfoProvider().localAddress(),
        Network::Address::InstanceConstSharedPtr(), Network::Test::createRawBufferSocket(), nullptr,
        nullptr);
    client_connection_->addConnectionCallbacks(client_callbacks_);
    client_connection_->connect();

    read_filter_ = std::make_shared<NiceMock<MockReadFilter>>();
    EXPECT_CALL(listener_callbacks_, onAccept_(_))
        .WillOnce([&](Network::ConnectionSocketPtr& socket) -> void {
          server_connection_ = dispatcher_->createServerConnection(
              std::move(socket), Network::Test::createRawBufferSocket(), stream_info_);
          server_connection_->setBufferLimits(read_buffer_limit);
          server_connection_->addReadFilter(read_filter_);
          EXPECT_EQ("", server_connection_->nextProtocol());
          EXPECT_EQ(read_buffer_limit, server_connection_->bufferLimit());
        });
    EXPECT_CALL(listener_callbacks_, recordConnectionsAcceptedOnSocketEvent(_));

    uint32_t filter_seen = 0;

    EXPECT_CALL(*read_filter_, onNewConnection());
    EXPECT_CALL(*read_filter_, onData(_, _))
        .WillRepeatedly([&](Buffer::Instance& data, bool) -> FilterStatus {
          EXPECT_GE(expected_chunk_size, data.length());
          filter_seen += data.length();
          data.drain(data.length());
          if (filter_seen == buffer_size) {
            server_connection_->close(ConnectionCloseType::FlushWrite);
          }
          return FilterStatus::StopIteration;
        });

    EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::Connected)).WillOnce([&]() -> void {
      dispatcher_->exit();
    });
    dispatcher_->run(Event::Dispatcher::RunType::Block);

    EXPECT_CALL(client_callbacks_, onEvent(ConnectionEvent::RemoteClose)).WillOnce([&]() -> void {
      EXPECT_EQ(buffer_size, filter_seen);
      dispatcher_->exit();
    });

    Buffer::OwnedImpl data(std::string(buffer_size, 'a'));
    client_connection_->write(data, false);

    if (short_readv) {
      // Emulate the scenario, that has been observed on some dev machines, where the readv call
      // returns less than the requested amount of data, which can happen due to various reasons
      // such as network conditions or system load. Without mocking this, it never seems to happen
      // in CI, because for what ever reason, readv() always fills it's buffers, so these tests
      // always pass in CI.
      StrictMock<Api::MockOsSysCalls> mock_os_syscalls;
      TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> injector(&mock_os_syscalls);
      Api::OsSysCallsImpl& real_os_syscalls = injector.latched();

      size_t total_bytes_read = 0;

      EXPECT_CALL(mock_os_syscalls, readv(_, _, _))
          .WillRepeatedly([&](os_fd_t, const iovec* iov, int num_iov) -> Api::SysCallSizeResult {
            size_t bytes_remaining = buffer_size - total_bytes_read;
            size_t provided_buffer = 0;
            for (int i = 0; i < num_iov; ++i) {
              provided_buffer += iov[i].iov_len;
            }
            ssize_t bytes_to_read = std::min(bytes_remaining, provided_buffer) - short_readv;
            short_readv = 0;                   // Only do one short read
            total_bytes_read += bytes_to_read; // Update running total
            return {bytes_to_read ? bytes_to_read : 0, bytes_to_read ? 0 : EAGAIN};
          });

      EXPECT_CALL(mock_os_syscalls, recv(_, _, _, _))
          .WillRepeatedly([&](os_fd_t, void*, size_t length, int) -> Api::SysCallSizeResult {
            size_t bytes_remaining = buffer_size - total_bytes_read;
            ssize_t bytes_to_read = std::min(bytes_remaining, length);
            total_bytes_read += bytes_to_read; // Update running total
            return {bytes_to_read ? bytes_to_read : 0, bytes_to_read ? 0 : EAGAIN};
          });

      EXPECT_CALL(mock_os_syscalls, send(_, _, _, _))
          .WillRepeatedly([&](os_fd_t socket, void* buffer, size_t length,
                              int flags) -> Api::SysCallSizeResult {
            return real_os_syscalls.send(socket, buffer, length, flags);
          });
      EXPECT_CALL(mock_os_syscalls, close(_))
          .WillRepeatedly(
              [&](os_fd_t fd) -> Api::SysCallIntResult { return real_os_syscalls.close(fd); });

      dispatcher_->run(Event::Dispatcher::RunType::Block);
    } else {
      dispatcher_->run(Event::Dispatcher::RunType::Block);
    }
  }
};

INSTANTIATE_TEST_SUITE_P(IpVersions, ReadBufferLimitTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(ReadBufferLimitTest, NoLimit) { readBufferLimitTest(0, 256 * 1024); }

// OpenSSL: This test is disabled because it makes an incorrect assumption about
// what happens when a partial read occurs, followed by additional reads.
//
// The calculation of expected_chunk_size assumes that the empty space in the
// buffer, left over from the first partial read, remains empty after the
// second read (this is what the -1 is meant to account for). However, in
// reality, the second read will fill that unused space in addition to the
// extra slice that is allocated. Therefore, the calculation of
// expected_chunk_size should be the read_buffer_limit + slice size.
//
// This test should be modified so that the partial read _always_ happens
// deterministically, rather than depending on the buffering/scheduling in the
// network stack.
//
// These fixes will be done upstream on main branch, back ported to 1.34, and
// eventually sync'd back here, into envoy-openssl.
//
BORINGSSL_TEST_P(ReadBufferLimitTest, SomeLimit) {
  const uint32_t read_buffer_limit = 32 * 1024;
  // Envoy has soft limits, so as long as the first read is < read_buffer_limit it will do a second
  // read, before presenting the data to the ReadFilter. This additional read may include allocating
  // an additional slice. The total chunk size is then read_buffer_limit +
  // Buffer::Slice::default_slice_size_, which is currently 16384.
  readBufferLimitTest(read_buffer_limit, read_buffer_limit + Buffer::Slice::default_slice_size_);
}

TEST_P(ReadBufferLimitTest, SomeLimit_ShortRead_1) {
  const uint32_t read_buffer_limit = 32 * 1024;
  readBufferLimitTest(read_buffer_limit, read_buffer_limit - 1 + Buffer::Slice::default_slice_size_,
                      1);
}

TEST_P(ReadBufferLimitTest, SomeLimit_ShortRead_2047) {
  const uint32_t read_buffer_limit = 32 * 1024;
  readBufferLimitTest(read_buffer_limit, read_buffer_limit - 1 + Buffer::Slice::default_slice_size_,
                      2047);
}

TEST_P(ReadBufferLimitTest, SomeLimit_ShortRead_2048) {
  const uint32_t read_buffer_limit = 32 * 1024;
  readBufferLimitTest(read_buffer_limit, read_buffer_limit + Buffer::Slice::default_slice_size_,
                      2048);
}

class TcpClientConnectionImplTest : public testing::TestWithParam<Address::IpVersion> {
protected:
  TcpClientConnectionImplTest()
      : api_(Api::createApiForTest()), dispatcher_(api_->allocateDispatcher("test_thread")) {}

  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
};
INSTANTIATE_TEST_SUITE_P(IpVersions, TcpClientConnectionImplTest,
                         testing::ValuesIn(TestEnvironment::getIpVersionsForTest()),
                         TestUtility::ipTestParamsToString);

TEST_P(TcpClientConnectionImplTest, BadConnectNotConnRefused) {
  Address::InstanceConstSharedPtr address;
  if (GetParam() == Network::Address::IpVersion::v4) {
    // Connecting to 255.255.255.255 will cause a perm error and not ECONNREFUSED which is a
    // different path in libevent. Make sure this doesn't crash.
    address = *Utility::resolveUrl("tcp://255.255.255.255:1");
  } else {
    // IPv6 reserved multicast address.
    address = *Utility::resolveUrl("tcp://[ff00::]:1");
  }
  ClientConnectionPtr connection =
      dispatcher_->createClientConnection(address, Network::Address::InstanceConstSharedPtr(),
                                          Network::Test::createRawBufferSocket(), nullptr, nullptr);
  connection->connect();
  connection->noDelay(true);
  connection->close(ConnectionCloseType::NoFlush);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
}

TEST_P(TcpClientConnectionImplTest, BadConnectConnRefused) {
  // Connecting to an invalid port on localhost will cause ECONNREFUSED which is a different code
  // path from other errors. Test this also.
  ClientConnectionPtr connection = dispatcher_->createClientConnection(
      *Utility::resolveUrl(
          fmt::format("tcp://{}:1", Network::Test::getLoopbackAddressUrlString(GetParam()))),
      Network::Address::InstanceConstSharedPtr(), Network::Test::createRawBufferSocket(), nullptr,
      nullptr);
  connection->connect();
  connection->noDelay(true);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  EXPECT_THAT(connection->transportFailureReason(), StartsWith("delayed connect error"));
}

TEST_P(TcpClientConnectionImplTest, BadConnectConnRefusedWithTransportError) {
  // Connecting to an invalid port on localhost will cause ECONNREFUSED which is a different code
  // path from other errors. Test this also.
  auto transport_socket = std::make_unique<NiceMock<MockTransportSocket>>();
  EXPECT_CALL(*transport_socket, failureReason()).WillRepeatedly(Return("custom error"));
  ClientConnectionPtr connection = dispatcher_->createClientConnection(
      *Utility::resolveUrl(
          fmt::format("tcp://{}:1", Network::Test::getLoopbackAddressUrlString(GetParam()))),
      Network::Address::InstanceConstSharedPtr(), std::move(transport_socket), nullptr, nullptr);
  connection->connect();
  connection->noDelay(true);
  dispatcher_->run(Event::Dispatcher::RunType::Block);
  EXPECT_THAT(connection->transportFailureReason(), StartsWith("delayed connect error"));
  EXPECT_THAT(connection->transportFailureReason(), EndsWith("custom error"));
}

// A connection that is still connecting cannot write yet. With clear-text bytes buffered the
// switch is refused, because they would be encrypted after the handshake. With nothing buffered
// the switch is delegated to the transport socket.
TEST_P(TcpClientConnectionImplTest, SecureTransportWhileConnecting) {
  const auto connect_in_progress = [this](MockTransportSocket*& transport_socket) {
    auto socket = std::make_unique<NiceMock<MockTransportSocket>>();
    transport_socket = socket.get();
    // The connect stays in progress, as the dispatcher never runs.
    EXPECT_CALL(*socket, connect(_))
        .WillOnce(Return(Api::SysCallIntResult{-1, SOCKET_ERROR_IN_PROGRESS}));
    ClientConnectionPtr connection = dispatcher_->createClientConnection(
        Network::Test::getCanonicalLoopbackAddress(GetParam()),
        Network::Address::InstanceConstSharedPtr(), std::move(socket), nullptr, nullptr);
    connection->connect();
    EXPECT_TRUE(connection->connecting());
    return connection;
  };

  MockTransportSocket* buffered_transport_socket = nullptr;
  ClientConnectionPtr buffered = connect_in_progress(buffered_transport_socket);
  Buffer::OwnedImpl clear_text("clear-text");
  buffered->write(clear_text, false);
  EXPECT_CALL(*buffered_transport_socket, doWrite(_, _)).Times(0);
  EXPECT_CALL(*buffered_transport_socket, startSecureTransport()).Times(0);
  EXPECT_FALSE(buffered->startSecureTransport());
  EXPECT_EQ(Connection::State::Open, buffered->state());
  // The close below writes what is left.
  testing::Mock::VerifyAndClearExpectations(buffered_transport_socket);

  MockTransportSocket* empty_transport_socket = nullptr;
  ClientConnectionPtr empty = connect_in_progress(empty_transport_socket);
  EXPECT_CALL(*empty_transport_socket, startSecureTransport()).WillOnce(Return(true));
  EXPECT_TRUE(empty->startSecureTransport());

  buffered->close(ConnectionCloseType::NoFlush);
  empty->close(ConnectionCloseType::NoFlush);
}

// A client connection with a pending immediate bind or connect error still reports open until its
// next file event, but it is about to close. The switch is refused without writing to the failed
// socket.
TEST_P(TcpClientConnectionImplTest, SecureTransportRefusedWithPendingImmediateError) {
  // An immediate connect error, with bytes buffered.
  StrictMock<MockConnectionCallbacks> failed_connect_callbacks;
  auto failed_connect_socket = std::make_unique<NiceMock<MockTransportSocket>>();
  MockTransportSocket* failed_connect_transport = failed_connect_socket.get();
  EXPECT_CALL(*failed_connect_transport, connect(_))
      .WillOnce(Return(Api::SysCallIntResult{-1, SOCKET_ERROR_NETUNREACH}));
  ClientConnectionPtr failed_connect =
      dispatcher_->createClientConnection(Network::Test::getCanonicalLoopbackAddress(GetParam()),
                                          Network::Address::InstanceConstSharedPtr(),
                                          std::move(failed_connect_socket), nullptr, nullptr);
  failed_connect->addConnectionCallbacks(failed_connect_callbacks);
  failed_connect->connect();
  EXPECT_FALSE(failed_connect->connecting());
  Buffer::OwnedImpl clear_text("clear-text");
  failed_connect->write(clear_text, false);
  EXPECT_CALL(*failed_connect_transport, doWrite(_, _)).Times(0);
  EXPECT_CALL(*failed_connect_transport, startSecureTransport()).Times(0);
  EXPECT_FALSE(failed_connect->startSecureTransport());
  EXPECT_EQ(Connection::State::Open, failed_connect->state());

  // A failed pre-bind socket option, with nothing buffered.
  StrictMock<MockConnectionCallbacks> failed_bind_callbacks;
  auto option = std::make_shared<NiceMock<MockSocketOption>>();
  EXPECT_CALL(*option, setOption(_, envoy::config::core::v3::SocketOption::STATE_PREBIND))
      .WillOnce(Return(false));
  auto options = std::make_shared<Socket::Options>();
  options->push_back(option);
  auto failed_bind_socket = std::make_unique<NiceMock<MockTransportSocket>>();
  MockTransportSocket* failed_bind_transport = failed_bind_socket.get();
  ClientConnectionPtr failed_bind = dispatcher_->createClientConnection(
      Network::Test::getCanonicalLoopbackAddress(GetParam()),
      Network::Address::InstanceConstSharedPtr(), std::move(failed_bind_socket), options, nullptr);
  failed_bind->addConnectionCallbacks(failed_bind_callbacks);
  failed_bind->connect();
  EXPECT_CALL(*failed_bind_transport, startSecureTransport()).Times(0);
  EXPECT_FALSE(failed_bind->startSecureTransport());
  EXPECT_EQ(Connection::State::Open, failed_bind->state());

  // Both connections close on their next file event.
  EXPECT_CALL(failed_connect_callbacks, onEvent(ConnectionEvent::RemoteClose));
  EXPECT_CALL(failed_bind_callbacks, onEvent(ConnectionEvent::LocalClose));
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
}

class FailSocketOsSysCalls : public Api::OsSysCallsImpl {
public:
  Api::SysCallSocketResult socket(int, int, int) override { return {-1, SOCKET_ERROR_NOT_SUP}; }
};

// Validates that when OS socket creation fails, synchronous connect()/write()/addReadFilter()
// calls before the deferred LocalClose callback runs do not crash and properly report LocalClose.
TEST_P(TcpClientConnectionImplTest, SocketCreationFailureConnectAndDeferredClose) {
  Address::InstanceConstSharedPtr address = *Utility::resolveUrl(
      fmt::format("tcp://{}:1", Network::Test::getLoopbackAddressUrlString(GetParam())));
  FailSocketOsSysCalls fail_os_sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&fail_os_sys_calls);

  EXPECT_ENVOY_BUG(
      {
        ClientConnectionPtr connection = dispatcher_->createClientConnection(
            address, Network::Address::InstanceConstSharedPtr(),
            Network::Test::createRawBufferSocket(), nullptr, nullptr);
        EXPECT_NE(connection->streamInfo().upstreamInfo(), nullptr);
        EXPECT_TRUE(connection->connecting());
        EXPECT_EQ(connection->state(), Connection::State::Closed);
        EXPECT_EQ(connection->transportFailureReason(), "socket creation failure");

        StrictMock<MockConnectionCallbacks> callbacks;
        connection->addConnectionCallbacks(callbacks);
        auto read_filter = std::make_shared<NiceMock<MockReadFilter>>();
        connection->addReadFilter(read_filter);
        connection->noDelay(true);
        connection->connect();

        Buffer::OwnedImpl write_data("ping");
        connection->write(write_data, false);

        EXPECT_CALL(callbacks, onEvent(ConnectionEvent::LocalClose));
        dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
        EXPECT_FALSE(connection->connecting());
      },
      "socket(2) failed");
}

// Validates that closing or destroying a ClientConnectionImpl whose socket creation failed before
// the next dispatcher loop raises LocalClose synchronously on close() and avoids use-after-free.
TEST_P(TcpClientConnectionImplTest, SocketCreationFailureEarlyCloseAndDestroy) {
  Address::InstanceConstSharedPtr address = *Utility::resolveUrl(
      fmt::format("tcp://{}:1", Network::Test::getLoopbackAddressUrlString(GetParam())));
  FailSocketOsSysCalls fail_os_sys_calls;
  TestThreadsafeSingletonInjector<Api::OsSysCallsImpl> os_calls(&fail_os_sys_calls);

  EXPECT_ENVOY_BUG(
      {
        ClientConnectionPtr connection = dispatcher_->createClientConnection(
            address, Network::Address::InstanceConstSharedPtr(),
            Network::Test::createRawBufferSocket(), nullptr, nullptr);
        StrictMock<MockConnectionCallbacks> callbacks;
        connection->addConnectionCallbacks(callbacks);
        connection->connect();

        EXPECT_CALL(callbacks, onEvent(ConnectionEvent::LocalClose));
        connection->close(ConnectionCloseType::NoFlush);
        EXPECT_FALSE(connection->connecting());
        dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

        ClientConnectionPtr destroyed_connection = dispatcher_->createClientConnection(
            address, Network::Address::InstanceConstSharedPtr(),
            Network::Test::createRawBufferSocket(), nullptr, nullptr);
        destroyed_connection->connect();
        destroyed_connection.reset();
        dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
      },
      "socket(2) failed");
}

// Exercises ClientConnectionImpl's !socket_->isOpen() path directly in both debug and release
// builds without triggering the base ConnectionImpl ENVOY_BUG death in debug builds.
TEST_P(TcpClientConnectionImplTest, UnopenConnectionSocketConnectDoesNotCrash) {
  Address::InstanceConstSharedPtr address = *Utility::resolveUrl(
      fmt::format("tcp://{}:1", Network::Test::getLoopbackAddressUrlString(GetParam())));
  auto socket = std::make_unique<NiceMock<MockConnectionSocket>>();
  socket->io_handle_ = std::make_unique<NiceMock<MockIoHandle>>();
  ON_CALL(*socket, ioHandle()).WillByDefault(testing::ReturnRef(*socket->io_handle_));
  ON_CALL(testing::Const(*socket), ioHandle())
      .WillByDefault(testing::ReturnRef(*socket->io_handle_));
  socket->connectionInfoProvider().setRemoteAddress(address);
  EXPECT_CALL(*socket, isOpen()).WillOnce(Return(true)).WillRepeatedly(Return(false));

  auto transport_socket = std::make_unique<NiceMock<MockTransportSocket>>();
  EXPECT_CALL(*transport_socket, connect(_)).Times(0);

  auto connection = std::make_unique<ClientConnectionImpl>(
      *dispatcher_, std::move(socket), Network::Address::InstanceConstSharedPtr(),
      std::move(transport_socket), nullptr, nullptr);
  EXPECT_NE(connection->streamInfo().upstreamInfo(), nullptr);
  EXPECT_TRUE(connection->connecting());
  EXPECT_EQ(connection->transportFailureReason(), "socket creation failure");

  StrictMock<MockConnectionCallbacks> callbacks;
  connection->addConnectionCallbacks(callbacks);
  auto read_filter = std::make_shared<NiceMock<MockReadFilter>>();
  connection->addReadFilter(read_filter);
  connection->connect();

  EXPECT_CALL(callbacks, onEvent(ConnectionEvent::LocalClose));
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_FALSE(connection->connecting());
}

class PipeClientConnectionImplTest : public testing::Test {
protected:
  PipeClientConnectionImplTest()
      : api_(Api::createApiForTest()), dispatcher_(api_->allocateDispatcher("test_thread")) {}

  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  const std::string path_{TestEnvironment::unixDomainSocketPath("foo")};
};

// Validate we skip setting socket options on UDS.
TEST_F(PipeClientConnectionImplTest, SkipSocketOptions) {
  auto option = std::make_shared<MockSocketOption>();
  EXPECT_CALL(*option, setOption(_, _)).Times(0);
  auto options = std::make_shared<Socket::Options>();
  options->emplace_back(option);
  ClientConnectionPtr connection = dispatcher_->createClientConnection(
      *Utility::resolveUrl("unix://" + path_), Network::Address::InstanceConstSharedPtr(),
      Network::Test::createRawBufferSocket(), options, nullptr);
  connection->close(ConnectionCloseType::NoFlush);
}

// Validate we skip setting source address.
TEST_F(PipeClientConnectionImplTest, SkipSourceAddress) {
  ClientConnectionPtr connection = dispatcher_->createClientConnection(
      *Utility::resolveUrl("unix://" + path_), *Utility::resolveUrl("tcp://1.2.3.4:5"),
      Network::Test::createRawBufferSocket(), nullptr, nullptr);
  connection->close(ConnectionCloseType::NoFlush);
}

class InternalClientConnectionImplTest : public testing::Test {
protected:
  InternalClientConnectionImplTest()
      : api_(Api::createApiForTest()), dispatcher_(api_->allocateDispatcher("test_thread")) {}

  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  StrictMock<MockConnectionCallbacks> client_callbacks_;
};

// The internal address is passed to Envoy by EDS. If this Envoy instance is configured as internal
// address disabled, the EDS subscription should reject the config before dispatcher attempt to
// establish connection to such address.
TEST_F(InternalClientConnectionImplTest,
       CannotCreateConnectionToInternalAddressWithInternalAddressEnabled) {

  const Network::SocketInterface* sock_interface = Network::socketInterface(
      "envoy.extensions.network.socket_interface.default_socket_interface");
  Network::Address::InstanceConstSharedPtr address =
      std::make_shared<Network::Address::EnvoyInternalInstance>("listener_0", "endpoint_id_0",
                                                                sock_interface);

  ASSERT_DEATH(
      {
        ClientConnectionPtr connection = dispatcher_->createClientConnection(
            address, Network::Address::InstanceConstSharedPtr(),
            Network::Test::createRawBufferSocket(), nullptr, nullptr);
      },
      "");
}

class ClientConnectionWithCustomRawBufferSocketTest : public ConnectionImplTestBase,
                                                      public testing::TestWithParam<Address::Type> {
protected:
  void setUpBasicConnection() {
    Address::InstanceConstSharedPtr address;
    switch (GetParam()) {
    case Address::Type::Pipe:
      address = *Utility::resolveUrl("unix://" + path_);
      break;
    case Address::Type::Ip:
    default:
      address = Network::Test::getCanonicalLoopbackAddress(Address::IpVersion::v4);
      break;
    }
    setUpBasicConnectionWithAddress(address);
  }

  class TestRawBufferSocket : public RawBufferSocket {
  public:
    bool compareCallbacks(TransportSocketCallbacks* callback) const {
      return this->transportSocketCallbacks() == callback;
    }
  };

  TransportSocketPtr createTransportSocket() override {
    return std::make_unique<TestRawBufferSocket>();
  }

  TestRawBufferSocket* getTransportSocket() const {
    Network::TestClientConnectionImpl* client_conn_impl = testClientConnection();
    return dynamic_cast<TestRawBufferSocket*>(client_conn_impl->transportSocket().get());
  }

private:
  const std::string path_{TestEnvironment::unixDomainSocketPath("foo")};
};

INSTANTIATE_TEST_SUITE_P(IpVersions, ClientConnectionWithCustomRawBufferSocketTest,
                         testing::ValuesIn({Address::Type::Ip, Address::Type::Pipe}));

class TestObject : public StreamInfo::FilterState::Object {};

TEST_P(ClientConnectionWithCustomRawBufferSocketTest, TransportSocketCallbacks) {
  StreamInfo::FilterStateImpl filter_state(StreamInfo::FilterState::LifeSpan::Connection);
  auto filter_state_object = std::make_shared<TestObject>();
  filter_state.setData("test-filter-state", filter_state_object,
                       StreamInfo::FilterState::LifeSpan::Connection,
                       StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection);
  transport_socket_options_ = TransportSocketOptionsUtility::fromFilterState(filter_state);
  setUpBasicConnection();

  EXPECT_TRUE(getTransportSocket()->compareCallbacks(testClientConnection()));
  EXPECT_TRUE(client_connection_->streamInfo().filterState()->hasDataWithName("test-filter-state"));

  disconnect(false);
}

TEST_P(ConnectionImplTest, TestConstSocketAccess) {
  setUpBasicConnection();
  connect();

  // Test const access to socket.
  const Network::Connection& const_connection = *client_connection_;
  const auto& socket_ref = const_connection.getSocket();
  EXPECT_NE(socket_ref, nullptr);

  // Verify that const and non-const getSocket return the same socket.
  EXPECT_EQ(&socket_ref, &client_connection_->getSocket());

  disconnect(true);
}

TEST_P(ConnectionImplTest, LocalCloseReasonsRecordedInOrder) {
  ConnectionMocks mocks = createConnectionMocks(false);
  IoHandlePtr io_handle = std::make_unique<Network::Test::IoSocketHandlePlatformImpl>(0);
  Network::ConnectionPtr connection = std::make_unique<Network::ServerConnectionImpl>(
      *mocks.dispatcher_,
      std::make_unique<ConnectionSocketImpl>(std::move(io_handle), nullptr, nullptr),
      std::move(mocks.transport_socket_), stream_info_);

  EXPECT_TRUE(connection->localCloseReasons().empty());
  EXPECT_TRUE(connection->localCloseReason().empty());

  // Close with an initial reason (e.g. FlushWriteAndDelay with codec error).
  connection->close(ConnectionCloseType::FlushWriteAndDelay, "first_reason");
  EXPECT_THAT(connection->localCloseReasons(), ElementsAre("first_reason"));
  EXPECT_EQ(connection->localCloseReason(), "first_reason");

  // A subsequent close updates localCloseReason() and is appended to
  // localCloseReasons().
  connection->close(ConnectionCloseType::NoFlush, "second_reason");
  EXPECT_THAT(connection->localCloseReasons(), ElementsAre("first_reason", "second_reason"));
  EXPECT_EQ(connection->localCloseReason(), "second_reason");
}

} // namespace
} // namespace Network
} // namespace Envoy
