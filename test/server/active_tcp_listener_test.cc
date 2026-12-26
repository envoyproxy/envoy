#include <memory>

#include "envoy/network/filter.h"
#include "envoy/network/listener.h"
#include "envoy/stats/scope.h"

#include "source/common/listener_manager/active_tcp_listener.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/connection_balancer_impl.h"
#include "source/common/network/listen_socket_impl.h"
#include "source/common/network/raw_buffer_socket.h"
#include "source/common/network/utility.h"
#include "source/common/runtime/extensible_runtime.h"
#include "source/common/singleton/threadsafe_singleton.h"

#include "test/mocks/common.h"
#include "test/mocks/network/io_handle.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/runtime/mocks.h"
#include "test/mocks/server/overload_manager.h"
#include "test/test_common/logging.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/status_utility.h"

#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::_;
using testing::ByMove;
using testing::NiceMock;
using testing::Return;
using testing::ReturnRef;
using testing::SaveArg;

namespace Envoy {
namespace Server {
namespace {

class MockTcpConnectionHandler : public Network::TcpConnectionHandler,
                                 public Network::MockConnectionHandler {
public:
  MOCK_METHOD(Event::Dispatcher&, dispatcher, ());
  MOCK_METHOD(Network::BalancedConnectionHandlerOptRef, getBalancedHandlerByTag,
              (uint64_t listener_tag, const Network::Address::Instance&));
  MOCK_METHOD(Network::BalancedConnectionHandlerOptRef, getBalancedHandlerByAddress,
              (const Network::Address::Instance& address));
  MOCK_METHOD(Network::Listener*, createListener_,
              (Network::SocketSharedPtr && socket, Network::TcpListenerCallbacks& cb,
               Runtime::Loader& runtime, Random::RandomGenerator& random,
               const Network::ListenerConfig& listener_config,
               Server::ThreadLocalOverloadStateOptRef overload_state));
  MOCK_METHOD(Network::ListenerPtr, createListener,
              (Network::SocketSharedPtr && socket, Network::TcpListenerCallbacks& cb,
               Runtime::Loader& runtime, Random::RandomGenerator& random,
               const Network::ListenerConfig& listener_config,
               Server::ThreadLocalOverloadStateOptRef overload_state));
};

class StateCarryingIoHandle : public NiceMock<Network::MockIoHandle> {
public:
  void mergeStateInto(envoy::config::core::v3::Metadata& metadata,
                      StreamInfo::FilterState& filter_state) override {
    merged_metadata_ = &metadata;
    merged_filter_state_ = &filter_state;
    ++merge_calls_;
  }

  const envoy::config::core::v3::Metadata* merged_metadata_{nullptr};
  const StreamInfo::FilterState* merged_filter_state_{nullptr};
  int merge_calls_{0};
};

class ActiveTcpListenerTest : public testing::Test, protected Logger::Loggable<Logger::Id::main> {
public:
  ActiveTcpListenerTest() {
    EXPECT_CALL(conn_handler_, dispatcher()).WillRepeatedly(ReturnRef(dispatcher_));
    EXPECT_CALL(conn_handler_, numConnections()).Times(testing::AnyNumber());
    EXPECT_CALL(conn_handler_, statPrefix()).WillRepeatedly(ReturnRef(listener_stat_prefix_));
    listener_filter_matcher_ = std::make_shared<NiceMock<Network::MockListenerFilterMatcher>>();
  }

  void initialize() {
    EXPECT_CALL(listener_config_, listenerScope).Times(testing::AnyNumber());
    EXPECT_CALL(listener_config_, listenerFiltersTimeout());
    EXPECT_CALL(listener_config_, continueOnListenerFiltersTimeout());
    EXPECT_CALL(listener_config_, filterChainManager()).WillRepeatedly(ReturnRef(manager_));
    EXPECT_CALL(listener_config_, openConnections()).WillRepeatedly(ReturnRef(resource_limit_));
    EXPECT_CALL(listener_config_, filterChainFactory())
        .WillRepeatedly(ReturnRef(filter_chain_factory_));
  }

  void initializeWithInspectFilter() {
    initialize();
    filter_ = new NiceMock<Network::MockListenerFilter>(inspect_size_);
    EXPECT_CALL(*filter_, destroy_());
    EXPECT_CALL(filter_chain_factory_, createListenerFilterChain(_))
        .WillRepeatedly([&](Network::ListenerFilterManager& manager) -> bool {
          manager.addAcceptFilter(nullptr, Network::ListenerFilterPtr{filter_});
          return true;
        });
    generic_listener_ = std::make_unique<NiceMock<Network::MockListener>>();
    EXPECT_CALL(*generic_listener_, onDestroy());
    Network::Address::InstanceConstSharedPtr address(
        new Network::Address::Ipv4Instance("127.0.0.1", 10001));
    generic_active_listener_ =
        std::make_unique<ActiveTcpListener>(conn_handler_, std::move(generic_listener_), address,
                                            listener_config_, balancer_, runtime_);
    generic_active_listener_->incNumConnections();
    generic_accepted_socket_ = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    EXPECT_CALL(*generic_accepted_socket_, ioHandle()).WillRepeatedly(ReturnRef(io_handle_));
  }

  void initializeWithFilter() {
    initialize();
    filter_ = new NiceMock<Network::MockListenerFilter>();
    EXPECT_CALL(*filter_, destroy_());
    EXPECT_CALL(filter_chain_factory_, createListenerFilterChain(_))
        .WillRepeatedly([&](Network::ListenerFilterManager& manager) -> bool {
          manager.addAcceptFilter(nullptr, Network::ListenerFilterPtr{filter_});
          return true;
        });
    generic_listener_ = std::make_unique<NiceMock<Network::MockListener>>();
    EXPECT_CALL(*generic_listener_, onDestroy());
    Network::Address::InstanceConstSharedPtr address(
        new Network::Address::Ipv4Instance("127.0.0.1", 10001));
    generic_active_listener_ =
        std::make_unique<ActiveTcpListener>(conn_handler_, std::move(generic_listener_), address,
                                            listener_config_, balancer_, runtime_);
    generic_active_listener_->incNumConnections();
    generic_accepted_socket_ = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
    EXPECT_CALL(*generic_accepted_socket_, ioHandle()).WillRepeatedly(ReturnRef(io_handle_));
  }

  std::string listener_stat_prefix_{"listener_stat_prefix"};
  std::shared_ptr<Network::MockListenSocketFactory> socket_factory_{
      std::make_shared<Network::MockListenSocketFactory>()};
  NiceMock<Event::MockDispatcher> dispatcher_{"test"};
  BasicResourceLimitImpl resource_limit_;
  NiceMock<MockTcpConnectionHandler> conn_handler_;
  std::unique_ptr<NiceMock<Network::MockListener>> generic_listener_;
  Network::MockListenerConfig listener_config_;
  NiceMock<Network::MockFilterChainManager> manager_;
  NiceMock<Network::MockFilterChainFactory> filter_chain_factory_;
  std::shared_ptr<Network::MockFilterChain> filter_chain_;
  std::shared_ptr<NiceMock<Network::MockListenerFilterMatcher>> listener_filter_matcher_;
  NiceMock<Network::MockConnectionBalancer> balancer_;
  NiceMock<Network::MockListenerFilter>* filter_;
  size_t inspect_size_{128};
  std::unique_ptr<ActiveTcpListener> generic_active_listener_;
  NiceMock<Network::MockIoHandle> io_handle_;
  std::unique_ptr<NiceMock<Network::MockConnectionSocket>> generic_accepted_socket_;
  NiceMock<Runtime::MockLoader> runtime_;
};

/**
 * Filter with on_data_cb disabled buffer returns `Network::FilterStatus::StopIteration`
 * from `onAccept`, then is recovered and returns success.
 */
TEST_F(ActiveTcpListenerTest, ListenerFilterWithoutInspectData) {
  initializeWithFilter();

  // The filter stops iteration and waits for recovering execution.
  EXPECT_CALL(*filter_, onAccept(_)).WillOnce(Return(Network::FilterStatus::StopIteration));
  EXPECT_CALL(io_handle_, isOpen()).WillRepeatedly(Return(true));

  generic_active_listener_->onAcceptWorker(std::move(generic_accepted_socket_), false, true, {});

  // get the ActiveTcpSocket pointer before unlink() removed from the link-list.
  ActiveTcpSocket* tcp_socket = generic_active_listener_->sockets().front().get();

  EXPECT_CALL(manager_, findFilterChain(_, _)).WillOnce(Return(nullptr));

  tcp_socket->continueFilterChain(true);
}

// A listener filter that calls continueFilterChain synchronously from inside its own onAccept hook
// must not re-enter and destroy itself. The re-entrant continue is deferred and applied after the
// hook returns, so the chain completes once and the filter is destroyed only afterwards.
TEST_F(ActiveTcpListenerTest, ListenerFilterReentrantContinueSuccessFromOnAccept) {
  initializeWithFilter();

  EXPECT_CALL(*filter_, onAccept(_))
      .WillOnce([](Network::ListenerFilterCallbacks& cb) -> Network::FilterStatus {
        cb.continueFilterChain(true);
        return Network::FilterStatus::StopIteration;
      });
  EXPECT_CALL(io_handle_, isOpen()).WillRepeatedly(Return(true));
  EXPECT_CALL(manager_, findFilterChain(_, _)).WillOnce(Return(nullptr));

  EXPECT_LOG_CONTAINS("debug", "deferring re-entrant listener filter continueFilterChain call", {
    generic_active_listener_->onAcceptWorker(std::move(generic_accepted_socket_), false, true, {});
  });
}

// A re-entrant continueFilterChain with success false from onAccept stops the chain without
// creating a connection, and still tears down safely after the hook returns.
TEST_F(ActiveTcpListenerTest, ListenerFilterReentrantContinueFailureFromOnAccept) {
  initializeWithFilter();

  EXPECT_CALL(*filter_, onAccept(_))
      .WillOnce([](Network::ListenerFilterCallbacks& cb) -> Network::FilterStatus {
        cb.continueFilterChain(false);
        return Network::FilterStatus::StopIteration;
      });
  EXPECT_CALL(io_handle_, isOpen()).WillRepeatedly(Return(true));
  EXPECT_CALL(manager_, findFilterChain(_, _)).Times(0);

  generic_active_listener_->onAcceptWorker(std::move(generic_accepted_socket_), false, true, {});
}

// A listener filter that calls continueFilterChain synchronously from inside its own onData hook is
// deferred the same way, so it is not re-entered while the data callback is on the stack.
TEST_F(ActiveTcpListenerTest, ListenerFilterReentrantContinueFromOnData) {
  initializeWithInspectFilter();

  Network::ListenerFilterCallbacks* captured_cb = nullptr;
  EXPECT_CALL(*filter_, onAccept(_))
      .WillOnce([&captured_cb](Network::ListenerFilterCallbacks& cb) -> Network::FilterStatus {
        captured_cb = &cb;
        return Network::FilterStatus::StopIteration;
      });
  EXPECT_CALL(io_handle_, isOpen()).WillRepeatedly(Return(true));
  Event::FileReadyCb file_event_callback;
  EXPECT_CALL(io_handle_,
              createFileEvent_(_, _, Event::PlatformDefaultTriggerType,
                               Event::FileReadyType::Read | Event::FileReadyType::Closed))
      .WillOnce(SaveArg<1>(&file_event_callback));
  EXPECT_CALL(io_handle_, activateFileEvents(Event::FileReadyType::Read));
  generic_active_listener_->onAcceptWorker(std::move(generic_accepted_socket_), false, true, {});

  EXPECT_CALL(io_handle_, recv)
      .WillOnce(Return(ByMove(Api::IoCallUint64Result(inspect_size_, Api::IoError::none()))));
  EXPECT_CALL(*filter_, onData(_))
      .WillOnce([&captured_cb](Network::ListenerFilterBuffer&) -> Network::FilterStatus {
        captured_cb->continueFilterChain(true);
        return Network::FilterStatus::StopIteration;
      });
  EXPECT_CALL(manager_, findFilterChain(_, _)).WillOnce(Return(nullptr));
  EXPECT_CALL(io_handle_, resetFileEvents());
  EXPECT_LOG_CONTAINS("debug", "deferring re-entrant listener filter continueFilterChain call",
                      { EXPECT_OK(file_event_callback(Event::FileReadyType::Read)); });
}

// A re-entrant continue from onClose is deferred and then dropped, because the socket is already
// closing when the close hook runs.
TEST_F(ActiveTcpListenerTest, ListenerFilterReentrantContinueFromOnClose) {
  initializeWithInspectFilter();

  Network::ListenerFilterCallbacks* captured_cb = nullptr;
  EXPECT_CALL(*filter_, onAccept(_))
      .WillOnce([&captured_cb](Network::ListenerFilterCallbacks& cb) -> Network::FilterStatus {
        captured_cb = &cb;
        return Network::FilterStatus::StopIteration;
      });
  EXPECT_CALL(io_handle_, isOpen()).WillRepeatedly(Return(true));
  Event::FileReadyCb file_event_callback;
  EXPECT_CALL(io_handle_,
              createFileEvent_(_, _, Event::PlatformDefaultTriggerType,
                               Event::FileReadyType::Read | Event::FileReadyType::Closed))
      .WillOnce(SaveArg<1>(&file_event_callback));
  EXPECT_CALL(io_handle_, activateFileEvents(Event::FileReadyType::Read));
  generic_active_listener_->onAcceptWorker(std::move(generic_accepted_socket_), false, true, {});

  EXPECT_CALL(io_handle_, recv)
      .WillOnce(Return(ByMove(Api::IoCallUint64Result(0, Api::IoError::none()))));
  EXPECT_CALL(io_handle_, close)
      .WillOnce(Return(ByMove(Api::IoCallUint64Result(0, Api::IoError::none()))));
  EXPECT_CALL(*filter_, onClose()).WillOnce([&captured_cb]() {
    captured_cb->continueFilterChain(true);
  });
  EXPECT_LOG_CONTAINS("debug", "deferring re-entrant listener filter continueFilterChain call",
                      { EXPECT_OK(file_event_callback(Event::FileReadyType::Read)); });
  EXPECT_EQ(generic_active_listener_->stats_.downstream_listener_filter_remote_close_.value(), 1);
}

/**
 * Execute peek data two times, then filter return successful.
 */
TEST_F(ActiveTcpListenerTest, ListenerFilterWithInspectData) {
  initializeWithInspectFilter();

  // The filter stop the filter iteration and waiting for the data.
  EXPECT_CALL(*filter_, onAccept(_)).WillOnce(Return(Network::FilterStatus::StopIteration));
  EXPECT_CALL(io_handle_, isOpen()).WillRepeatedly(Return(true));

  Event::FileReadyCb file_event_callback;
  // ensure the listener filter buffer will register the file event.
  EXPECT_CALL(io_handle_,
              createFileEvent_(_, _, Event::PlatformDefaultTriggerType,
                               Event::FileReadyType::Read | Event::FileReadyType::Closed))
      .WillOnce(SaveArg<1>(&file_event_callback));
  EXPECT_CALL(io_handle_, activateFileEvents(Event::FileReadyType::Read));
  generic_active_listener_->onAcceptWorker(std::move(generic_accepted_socket_), false, true, {});

  EXPECT_CALL(io_handle_, recv)
      .WillOnce(Return(ByMove(Api::IoCallUint64Result(inspect_size_ / 2, Api::IoError::none()))));
  // the filter is looking for more data.
  EXPECT_CALL(*filter_, onData(_)).WillOnce(Return(Network::FilterStatus::StopIteration));
  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));
  EXPECT_CALL(io_handle_, recv)
      .WillOnce(Return(ByMove(Api::IoCallUint64Result(inspect_size_, Api::IoError::none()))));
  // the filter get enough data, then return Network::FilterStatus::Continue
  EXPECT_CALL(*filter_, onData(_)).WillOnce(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(manager_, findFilterChain(_, _)).WillOnce(Return(nullptr));
  EXPECT_CALL(io_handle_, resetFileEvents());
  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));
}

/**
 * The event triggered data peek failed.
 */
TEST_F(ActiveTcpListenerTest, ListenerFilterWithInspectDataFailedWithPeek) {
  initializeWithInspectFilter();

  // The filter stop the filter iteration and waiting for the data.
  EXPECT_CALL(*filter_, onAccept(_)).WillOnce(Return(Network::FilterStatus::StopIteration));

  EXPECT_CALL(io_handle_, isOpen()).WillRepeatedly(Return(true));
  Event::FileReadyCb file_event_callback;
  // ensure the listener filter buffer will register the file event.
  EXPECT_CALL(io_handle_,
              createFileEvent_(_, _, Event::PlatformDefaultTriggerType,
                               Event::FileReadyType::Read | Event::FileReadyType::Closed))
      .WillOnce(SaveArg<1>(&file_event_callback));
  EXPECT_CALL(io_handle_, activateFileEvents(Event::FileReadyType::Read));
  // calling the onAcceptWorker() to create the ActiveTcpSocket.
  generic_active_listener_->onAcceptWorker(std::move(generic_accepted_socket_), false, true, {});

  EXPECT_CALL(io_handle_, close)
      .WillOnce(Return(ByMove(Api::IoCallUint64Result(0, Api::IoError::none()))));

  // peek data failed.
  EXPECT_CALL(io_handle_, recv)
      .WillOnce(Return(
          ByMove(Api::IoCallUint64Result(0, Network::IoSocketError::create(SOCKET_ERROR_INTR)))));

  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));
  EXPECT_EQ(generic_active_listener_->stats_.downstream_listener_filter_error_.value(), 1);
}

/**
 * Multiple filters with different `MaxReadBytes()` value.
 */
TEST_F(ActiveTcpListenerTest, ListenerFilterWithInspectDataMultipleFilters) {
  initialize();

  auto inspect_size1 = 128;
  auto* inspect_data_filter1 = new NiceMock<Network::MockListenerFilter>(inspect_size1);
  EXPECT_CALL(*inspect_data_filter1, destroy_());

  auto inspect_size2 = 512;
  auto* inspect_data_filter2 = new NiceMock<Network::MockListenerFilter>(inspect_size2);
  EXPECT_CALL(*inspect_data_filter2, destroy_());

  auto inspect_size3 = 256;
  auto* inspect_data_filter3 = new NiceMock<Network::MockListenerFilter>(inspect_size3);
  EXPECT_CALL(*inspect_data_filter3, destroy_());

  auto* no_inspect_data_filter = new NiceMock<Network::MockListenerFilter>();
  EXPECT_CALL(*no_inspect_data_filter, destroy_());

  EXPECT_CALL(filter_chain_factory_, createListenerFilterChain(_))
      .WillRepeatedly([&](Network::ListenerFilterManager& manager) -> bool {
        manager.addAcceptFilter(nullptr, Network::ListenerFilterPtr{inspect_data_filter1});
        // Expect the `onData()` callback won't be called for this filter.
        manager.addAcceptFilter(nullptr, Network::ListenerFilterPtr{no_inspect_data_filter});
        // Expect the ListenerFilterBuffer's capacity will be increased for this filter.
        manager.addAcceptFilter(nullptr, Network::ListenerFilterPtr{inspect_data_filter2});
        // Expect the ListenerFilterBuffer's capacity won't be decreased.
        manager.addAcceptFilter(nullptr, Network::ListenerFilterPtr{inspect_data_filter3});
        return true;
      });

  auto listener = std::make_unique<NiceMock<Network::MockListener>>();
  EXPECT_CALL(*listener, onDestroy());
  Network::NopConnectionBalancerImpl balancer;
  Network::Address::InstanceConstSharedPtr address(
      new Network::Address::Ipv4Instance("127.0.0.1", 10001));
  auto active_listener = std::make_unique<ActiveTcpListener>(
      conn_handler_, std::move(listener), address, listener_config_, balancer, runtime_);
  auto accepted_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();

  EXPECT_CALL(*accepted_socket, ioHandle()).WillRepeatedly(ReturnRef(io_handle_));
  EXPECT_CALL(io_handle_, isOpen()).WillRepeatedly(Return(true));

  EXPECT_CALL(*inspect_data_filter1, onAccept(_))
      .WillOnce(Return(Network::FilterStatus::StopIteration));

  Event::FileReadyCb file_event_callback;
  EXPECT_CALL(io_handle_,
              createFileEvent_(_, _, Event::PlatformDefaultTriggerType,
                               Event::FileReadyType::Read | Event::FileReadyType::Closed))
      .WillOnce(SaveArg<1>(&file_event_callback));
  EXPECT_CALL(io_handle_, activateFileEvents(Event::FileReadyType::Read));

  active_listener->incNumConnections();
  // Calling the onAcceptWorker() to create the ActiveTcpSocket.
  active_listener->onAcceptWorker(std::move(accepted_socket), false, true, {});

  EXPECT_CALL(io_handle_, recv)
      .WillOnce([&](void*, size_t size, int) {
        EXPECT_EQ(128, size);
        return Api::IoCallUint64Result(128, Api::IoError::none());
      })
      .WillOnce([&](void*, size_t size, int) {
        EXPECT_EQ(512, size);
        return Api::IoCallUint64Result(512, Api::IoError::none());
      })
      .WillOnce([&](void*, size_t size, int) {
        EXPECT_EQ(512, size);
        return Api::IoCallUint64Result(512, Api::IoError::none());
      });

  EXPECT_CALL(*inspect_data_filter1, onData(_)).WillOnce(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(io_handle_, activateFileEvents(Event::FileReadyType::Read));
  EXPECT_CALL(*no_inspect_data_filter, onAccept(_))
      .WillOnce(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(*inspect_data_filter2, onAccept(_))
      .WillOnce(Return(Network::FilterStatus::StopIteration));

  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));

  EXPECT_CALL(*inspect_data_filter2, onData(_)).WillOnce(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(io_handle_, activateFileEvents(Event::FileReadyType::Read));
  EXPECT_CALL(*inspect_data_filter3, onAccept(_))
      .WillOnce(Return(Network::FilterStatus::StopIteration));

  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));

  EXPECT_CALL(*inspect_data_filter3, onData(_)).WillOnce(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(manager_, findFilterChain(_, _)).WillOnce(Return(nullptr));

  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));
}

/**
 * Similar with above test, but with different filters order.
 */
TEST_F(ActiveTcpListenerTest, ListenerFilterWithInspectDataMultipleFilters2) {
  initialize();

  auto inspect_size1 = 128;
  auto* inspect_data_filter1 = new NiceMock<Network::MockListenerFilter>(inspect_size1);
  EXPECT_CALL(*inspect_data_filter1, destroy_());

  auto inspect_size2 = 512;
  auto* inspect_data_filter2 = new NiceMock<Network::MockListenerFilter>(inspect_size2);
  EXPECT_CALL(*inspect_data_filter2, destroy_());

  auto inspect_size3 = 256;
  auto* inspect_data_filter3 = new NiceMock<Network::MockListenerFilter>(inspect_size3);
  EXPECT_CALL(*inspect_data_filter3, destroy_());

  auto* no_inspect_data_filter = new NiceMock<Network::MockListenerFilter>();
  EXPECT_CALL(*no_inspect_data_filter, destroy_());

  EXPECT_CALL(filter_chain_factory_, createListenerFilterChain(_))
      .WillRepeatedly([&](Network::ListenerFilterManager& manager) -> bool {
        // There will be no ListenerFilterBuffer created for first filter.
        manager.addAcceptFilter(nullptr, Network::ListenerFilterPtr{no_inspect_data_filter});
        manager.addAcceptFilter(nullptr, Network::ListenerFilterPtr{inspect_data_filter1});
        manager.addAcceptFilter(nullptr, Network::ListenerFilterPtr{inspect_data_filter2});
        manager.addAcceptFilter(nullptr, Network::ListenerFilterPtr{inspect_data_filter3});
        return true;
      });

  auto listener = std::make_unique<NiceMock<Network::MockListener>>();
  EXPECT_CALL(*listener, onDestroy());
  Network::NopConnectionBalancerImpl balancer;
  Network::Address::InstanceConstSharedPtr address(
      new Network::Address::Ipv4Instance("127.0.0.1", 10001));
  auto active_listener = std::make_unique<ActiveTcpListener>(
      conn_handler_, std::move(listener), address, listener_config_, balancer, runtime_);
  auto accepted_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();

  EXPECT_CALL(*accepted_socket, ioHandle()).WillRepeatedly(ReturnRef(io_handle_));
  EXPECT_CALL(io_handle_, isOpen()).WillRepeatedly(Return(true));
  Event::FileReadyCb file_event_callback;

  EXPECT_CALL(io_handle_,
              createFileEvent_(_, _, Event::PlatformDefaultTriggerType,
                               Event::FileReadyType::Read | Event::FileReadyType::Closed))
      .WillOnce(SaveArg<1>(&file_event_callback));
  EXPECT_CALL(io_handle_, recv)
      .WillOnce([&](void*, size_t size, int) {
        EXPECT_EQ(128, size);
        return Api::IoCallUint64Result(128, Api::IoError::none());
      })
      .WillOnce([&](void*, size_t size, int) {
        EXPECT_EQ(512, size);
        return Api::IoCallUint64Result(512, Api::IoError::none());
      })
      .WillOnce([&](void*, size_t size, int) {
        EXPECT_EQ(512, size);
        return Api::IoCallUint64Result(512, Api::IoError::none());
      });

  EXPECT_CALL(*no_inspect_data_filter, onAccept(_))
      .WillOnce(Return(Network::FilterStatus::Continue));

  EXPECT_CALL(*inspect_data_filter1, onAccept(_))
      .WillOnce(Return(Network::FilterStatus::StopIteration));
  EXPECT_CALL(io_handle_, activateFileEvents(Event::FileReadyType::Read));

  active_listener->incNumConnections();
  // Calling the onAcceptWorker() to create the ActiveTcpSocket.
  active_listener->onAcceptWorker(std::move(accepted_socket), false, true, {});

  EXPECT_CALL(*inspect_data_filter1, onData(_)).WillOnce(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(*inspect_data_filter2, onAccept(_))
      .WillOnce(Return(Network::FilterStatus::StopIteration));
  EXPECT_CALL(io_handle_, activateFileEvents(Event::FileReadyType::Read));

  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));

  EXPECT_CALL(*inspect_data_filter2, onData(_)).WillOnce(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(*inspect_data_filter3, onAccept(_))
      .WillOnce(Return(Network::FilterStatus::StopIteration));
  EXPECT_CALL(io_handle_, activateFileEvents(Event::FileReadyType::Read));

  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));

  EXPECT_CALL(*inspect_data_filter3, onData(_)).WillOnce(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(manager_, findFilterChain(_, _)).WillOnce(Return(nullptr));

  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));
}

/**
 * Similar to above test, but with no inspect data filter recovered by actively calling
 * continueFilterChain().
 */
TEST_F(ActiveTcpListenerTest, ListenerFilterWithInspectDataMultipleFilters3) {
  initialize();

  auto inspect_size1 = 128;
  auto* inspect_data_filter1 = new NiceMock<Network::MockListenerFilter>(inspect_size1);
  EXPECT_CALL(*inspect_data_filter1, destroy_());

  auto inspect_size2 = 512;
  auto* inspect_data_filter2 = new NiceMock<Network::MockListenerFilter>(inspect_size2);
  EXPECT_CALL(*inspect_data_filter2, destroy_());

  auto inspect_size3 = 256;
  auto* inspect_data_filter3 = new NiceMock<Network::MockListenerFilter>(inspect_size3);
  EXPECT_CALL(*inspect_data_filter3, destroy_());

  auto* no_inspect_data_filter1 = new NiceMock<Network::MockListenerFilter>();
  EXPECT_CALL(*no_inspect_data_filter1, destroy_());

  auto* no_inspect_data_filter2 = new NiceMock<Network::MockListenerFilter>();
  EXPECT_CALL(*no_inspect_data_filter2, destroy_());

  EXPECT_CALL(filter_chain_factory_, createListenerFilterChain(_))
      .WillRepeatedly([&](Network::ListenerFilterManager& manager) -> bool {
        manager.addAcceptFilter(nullptr, Network::ListenerFilterPtr{no_inspect_data_filter1});
        manager.addAcceptFilter(nullptr, Network::ListenerFilterPtr{inspect_data_filter1});
        manager.addAcceptFilter(nullptr, Network::ListenerFilterPtr{inspect_data_filter2});
        manager.addAcceptFilter(nullptr, Network::ListenerFilterPtr{no_inspect_data_filter2});
        manager.addAcceptFilter(nullptr, Network::ListenerFilterPtr{inspect_data_filter3});
        return true;
      });

  auto listener = std::make_unique<NiceMock<Network::MockListener>>();
  EXPECT_CALL(*listener, onDestroy());
  Network::NopConnectionBalancerImpl balancer;
  Network::Address::InstanceConstSharedPtr address(
      new Network::Address::Ipv4Instance("127.0.0.1", 10001));
  auto active_listener = std::make_unique<ActiveTcpListener>(
      conn_handler_, std::move(listener), address, listener_config_, balancer, runtime_);
  auto accepted_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();

  EXPECT_CALL(*accepted_socket, ioHandle()).WillRepeatedly(ReturnRef(io_handle_));
  EXPECT_CALL(io_handle_, isOpen()).WillRepeatedly(Return(true));
  Event::FileReadyCb file_event_callback;

  EXPECT_CALL(io_handle_,
              createFileEvent_(_, _, Event::PlatformDefaultTriggerType,
                               Event::FileReadyType::Read | Event::FileReadyType::Closed))
      .WillOnce(SaveArg<1>(&file_event_callback));
  EXPECT_CALL(io_handle_, recv)
      .WillOnce([&](void*, size_t size, int) {
        EXPECT_EQ(128, size);
        return Api::IoCallUint64Result(128, Api::IoError::none());
      })
      .WillOnce([&](void*, size_t size, int) {
        EXPECT_EQ(512, size);
        return Api::IoCallUint64Result(512, Api::IoError::none());
      })
      .WillOnce([&](void*, size_t size, int) {
        EXPECT_EQ(512, size);
        return Api::IoCallUint64Result(512, Api::IoError::none());
      });

  EXPECT_CALL(*no_inspect_data_filter1, onAccept(_))
      .WillOnce(Return(Network::FilterStatus::StopIteration));

  active_listener->incNumConnections();
  // Calling the onAcceptWorker() to create the ActiveTcpSocket.
  active_listener->onAcceptWorker(std::move(accepted_socket), false, true, {});

  EXPECT_CALL(*inspect_data_filter1, onAccept(_))
      .WillOnce(Return(Network::FilterStatus::StopIteration));
  EXPECT_CALL(io_handle_, activateFileEvents(Event::FileReadyType::Read));

  ActiveTcpSocket* tcp_socket1 = active_listener->sockets().front().get();
  tcp_socket1->continueFilterChain(true);

  EXPECT_CALL(*inspect_data_filter1, onData(_)).WillOnce(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(*inspect_data_filter2, onAccept(_))
      .WillOnce(Return(Network::FilterStatus::StopIteration));
  EXPECT_CALL(io_handle_, activateFileEvents(Event::FileReadyType::Read));

  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));

  EXPECT_CALL(*inspect_data_filter2, onData(_)).WillOnce(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(*no_inspect_data_filter2, onAccept(_))
      .WillOnce(Return(Network::FilterStatus::StopIteration));

  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));

  EXPECT_CALL(*inspect_data_filter3, onAccept(_))
      .WillOnce(Return(Network::FilterStatus::StopIteration));
  EXPECT_CALL(io_handle_, activateFileEvents(Event::FileReadyType::Read));

  tcp_socket1->continueFilterChain(true);

  EXPECT_CALL(*inspect_data_filter3, onData(_)).WillOnce(Return(Network::FilterStatus::Continue));
  EXPECT_CALL(manager_, findFilterChain(_, _)).WillOnce(Return(nullptr));

  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));
}

/**
 * Trigger the file closed event.
 */
TEST_F(ActiveTcpListenerTest, ListenerFilterWithClose1) {
  initializeWithInspectFilter();

  // The filter stop the filter iteration and waiting for the data.
  EXPECT_CALL(*filter_, onAccept(_)).WillOnce(Return(Network::FilterStatus::StopIteration));

  EXPECT_CALL(io_handle_, isOpen()).WillRepeatedly(Return(true));
  Event::FileReadyCb file_event_callback;
  // ensure the listener filter buffer will register the file event.
  EXPECT_CALL(io_handle_,
              createFileEvent_(_, _, Event::PlatformDefaultTriggerType,
                               Event::FileReadyType::Read | Event::FileReadyType::Closed))
      .WillOnce(SaveArg<1>(&file_event_callback));
  EXPECT_CALL(io_handle_, activateFileEvents(Event::FileReadyType::Read));
  generic_active_listener_->onAcceptWorker(std::move(generic_accepted_socket_), false, true, {});

  EXPECT_CALL(io_handle_, recv)
      .WillOnce(Return(ByMove(Api::IoCallUint64Result(inspect_size_ / 2, Api::IoError::none()))));
  // the filter is looking for more data
  EXPECT_CALL(*filter_, onData(_)).WillOnce(Return(Network::FilterStatus::StopIteration));

  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));

  EXPECT_CALL(io_handle_, recv)
      .WillOnce(Return(ByMove(Api::IoCallUint64Result(0, Api::IoError::none()))));
  EXPECT_CALL(io_handle_, close)
      .WillOnce(Return(ByMove(Api::IoCallUint64Result(0, Api::IoError::none()))));
  // emit the read event
  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));
  EXPECT_EQ(generic_active_listener_->stats_.downstream_listener_filter_remote_close_.value(), 1);
}

/**
 * Trigger the file closed event for listener filter with on_data_cb disabled.
 */
TEST_F(ActiveTcpListenerTest, ListenerFilterWithClose2) {
  initializeWithFilter();

  // The filter stop the filter iteration and waiting for the data.
  EXPECT_CALL(*filter_, onAccept(_)).WillOnce(Return(Network::FilterStatus::StopIteration));
  EXPECT_CALL(io_handle_, isOpen()).WillRepeatedly(Return(true));
  Event::FileReadyCb file_event_callback;
  // ensure the listener filter buffer will register the file event.
  EXPECT_CALL(io_handle_,
              createFileEvent_(_, _, Event::PlatformDefaultTriggerType,
                               Event::FileReadyType::Read | Event::FileReadyType::Closed))
      .WillOnce(SaveArg<1>(&file_event_callback));
  generic_active_listener_->onAcceptWorker(std::move(generic_accepted_socket_), false, true, {});

  // buffer is set to 1 for filter with on_data_cb disabled
  EXPECT_CALL(io_handle_, recv)
      .WillOnce(Return(ByMove(Api::IoCallUint64Result(1, Api::IoError::none()))));

  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));

  EXPECT_CALL(io_handle_, recv)
      .WillOnce(Return(ByMove(Api::IoCallUint64Result(0, Api::IoError::none()))));
  EXPECT_CALL(io_handle_, close)
      .WillOnce(Return(ByMove(Api::IoCallUint64Result(0, Api::IoError::none()))));
  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));
}

TEST_F(ActiveTcpListenerTest, ListenerFilterCloseSockets) {
  initializeWithInspectFilter();

  // The filter stop the filter iteration and waiting for the data.
  EXPECT_CALL(*filter_, onAccept(_)).WillOnce(Return(Network::FilterStatus::StopIteration));
  bool is_open = true;

  EXPECT_CALL(io_handle_, isOpen()).WillRepeatedly([&is_open]() { return is_open; });
  Event::FileReadyCb file_event_callback;
  // ensure the listener filter buffer will register the file event.
  EXPECT_CALL(io_handle_,
              createFileEvent_(_, _, Event::PlatformDefaultTriggerType,
                               Event::FileReadyType::Read | Event::FileReadyType::Closed))
      .WillOnce(SaveArg<1>(&file_event_callback));
  EXPECT_CALL(io_handle_, activateFileEvents(Event::FileReadyType::Read));
  EXPECT_CALL(io_handle_, recv)
      .WillOnce(Return(ByMove(Api::IoCallUint64Result(inspect_size_ / 2, Api::IoError::none()))));
  // the filter is looking for more data
  EXPECT_CALL(*filter_, onData(_)).WillOnce([&is_open]() {
    is_open = false;
    return Network::FilterStatus::StopIteration;
  });

  generic_active_listener_->onAcceptWorker(std::move(generic_accepted_socket_), false, true, {});
  // emit the read event
  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));
  EXPECT_EQ(0, generic_active_listener_->sockets().size());
}

TEST_F(ActiveTcpListenerTest, PopulateSNIWhenActiveTcpSocketTimeout) {
  initializeWithInspectFilter();

  // The filter stop the filter iteration and waiting for the data.
  EXPECT_CALL(*filter_, onAccept(_)).WillOnce(Return(Network::FilterStatus::StopIteration));
  EXPECT_CALL(io_handle_, isOpen()).WillRepeatedly(Return(true));

  Event::FileReadyCb file_event_callback;
  // ensure the listener filter buffer will register the file event.
  EXPECT_CALL(io_handle_,
              createFileEvent_(_, _, Event::PlatformDefaultTriggerType,
                               Event::FileReadyType::Read | Event::FileReadyType::Closed))
      .WillOnce(SaveArg<1>(&file_event_callback));
  EXPECT_CALL(io_handle_, activateFileEvents(Event::FileReadyType::Read));

  absl::string_view server_name = "envoy.io";
  generic_accepted_socket_->connection_info_provider_->setRequestedServerName(server_name);

  generic_active_listener_->onAcceptWorker(std::move(generic_accepted_socket_), false, true, {});

  EXPECT_CALL(io_handle_, recv)
      .WillOnce(Return(ByMove(Api::IoCallUint64Result(inspect_size_ / 2, Api::IoError::none()))));
  // the filter is looking for more data.
  EXPECT_CALL(*filter_, onData(_)).WillOnce(Return(Network::FilterStatus::StopIteration));

  EXPECT_OK(file_event_callback(Event::FileReadyType::Read));

  // get the ActiveTcpSocket pointer before unlink() removed from the link-list.
  ActiveTcpSocket* tcp_socket = generic_active_listener_->sockets().front().get();

  // Senseless calls to make the coverage CI happy.
  const_cast<const ActiveTcpSocket*>(tcp_socket)->dynamicMetadata();

  // trigger the onTimeout event manually, since the timer is fake.
  generic_active_listener_->sockets().front()->onTimeout();
  EXPECT_EQ(server_name,
            tcp_socket->streamInfoPtr()->downstreamAddressProvider().requestedServerName());
}

// Verify that the server connection with recovered address is rebalanced at redirected listener.
TEST_F(ActiveTcpListenerTest, RedirectedRebalancer) {
  StateCarryingIoHandle state_io_handle;
  // Prepare Listener1.
  NiceMock<Network::MockListenerConfig> listener_config1;
  NiceMock<Network::MockConnectionBalancer> balancer1;
  EXPECT_CALL(balancer1, registerHandler(_));
  EXPECT_CALL(balancer1, unregisterHandler(_));

  const std::optional<std::string> netns = "/var/run/netns";
  Network::Address::InstanceConstSharedPtr normal_address(
      new Network::Address::Ipv4Instance("127.0.0.1", 10001, nullptr, netns));
  EXPECT_CALL(*socket_factory_, localAddress()).WillRepeatedly(ReturnRef(normal_address));
  EXPECT_CALL(listener_config1, listenerScope).Times(testing::AnyNumber());
  EXPECT_CALL(listener_config1, listenerFiltersTimeout());
  EXPECT_CALL(listener_config1, continueOnListenerFiltersTimeout());
  EXPECT_CALL(listener_config1, filterChainManager()).WillRepeatedly(ReturnRef(manager_));
  EXPECT_CALL(listener_config1, openConnections()).WillRepeatedly(ReturnRef(resource_limit_));
  EXPECT_CALL(listener_config1, handOffRestoredDestinationConnections())
      .WillRepeatedly(Return(true));

  auto mock_listener_will_be_moved1 = std::make_unique<Network::MockListener>();
  auto& listener1 = *mock_listener_will_be_moved1;
  auto active_listener1 =
      std::make_unique<ActiveTcpListener>(conn_handler_, std::move(mock_listener_will_be_moved1),
                                          normal_address, listener_config1, balancer1, runtime_);

  // Prepare Listener2.
  NiceMock<Network::MockListenerConfig> listener_config2;
  Network::MockConnectionBalancer balancer2;
  EXPECT_CALL(balancer2, registerHandler(_));
  EXPECT_CALL(balancer2, unregisterHandler(_));

  Network::Address::InstanceConstSharedPtr alt_address(
      new Network::Address::Ipv4Instance("127.0.0.2", 20002));
  EXPECT_CALL(*socket_factory_, localAddress()).WillRepeatedly(ReturnRef(alt_address));
  EXPECT_CALL(listener_config2, listenerFiltersTimeout());
  EXPECT_CALL(listener_config2, listenerScope).Times(testing::AnyNumber());
  EXPECT_CALL(listener_config2, handOffRestoredDestinationConnections())
      .WillRepeatedly(Return(false));
  EXPECT_CALL(listener_config2, continueOnListenerFiltersTimeout());
  EXPECT_CALL(listener_config2, filterChainManager()).WillRepeatedly(ReturnRef(manager_));
  EXPECT_CALL(listener_config2, openConnections()).WillRepeatedly(ReturnRef(resource_limit_));
  auto mock_listener_will_be_moved2 = std::make_unique<Network::MockListener>();
  auto& listener2 = *mock_listener_will_be_moved2;
  auto active_listener2 =
      std::make_shared<ActiveTcpListener>(conn_handler_, std::move(mock_listener_will_be_moved2),
                                          alt_address, listener_config2, balancer2, runtime_);

  // Prepare listener filter for Listener1.
  auto* test_filter = new NiceMock<Network::MockListenerFilter>();
  EXPECT_CALL(*test_filter, destroy_());
  Network::MockConnectionSocket* accepted_socket = new NiceMock<Network::MockConnectionSocket>();
  EXPECT_CALL(*accepted_socket, ioHandle()).WillRepeatedly(ReturnRef(state_io_handle));
  bool redirected = false;

  // 1. Listener1 re-balance. Set the balance target to the the active listener itself.
  EXPECT_CALL(balancer1, pickTargetHandler(_))
      .WillOnce(testing::DoAll(testing::WithArg<0>([](auto& target) {
                                 target.preIncNumConnections();
                                 target.postIncNumConnections();
                               }),
                               ReturnRef(*active_listener1)));

  EXPECT_CALL(listener_config1, filterChainFactory())
      .WillRepeatedly(ReturnRef(filter_chain_factory_));

  // Both Listener1 and Listener2 will create listener filter chain. But only Listener1 has a
  // listener filter in the listener filter chain.
  EXPECT_CALL(filter_chain_factory_, createListenerFilterChain(_))
      .Times(2)
      .WillRepeatedly([&](Network::ListenerFilterManager& manager) -> bool {
        // Insert the Mock filter.
        if (!redirected) {
          manager.addAcceptFilter(nullptr, Network::ListenerFilterPtr{test_filter});
          redirected = true;
        }
        return true;
      });
  EXPECT_CALL(*test_filter, onAccept(_))
      .WillOnce([&](Network::ListenerFilterCallbacks& cb) -> Network::FilterStatus {
        EXPECT_EQ(state_io_handle.merge_calls_, 1);
        EXPECT_EQ(state_io_handle.merged_metadata_, &cb.dynamicMetadata());
        EXPECT_EQ(state_io_handle.merged_filter_state_, &cb.filterState());
        cb.socket().connectionInfoProvider().restoreLocalAddress(alt_address);
        return Network::FilterStatus::Continue;
      });

  // 2. Redirect to Listener2.
  EXPECT_CALL(conn_handler_, getBalancedHandlerByAddress(_))
      .WillOnce(Return(Network::BalancedConnectionHandlerOptRef(*active_listener2)));

  // 3. Listener2 re-balance. Set the balance target to the the active listener itself.
  EXPECT_CALL(balancer2, pickTargetHandler(_))
      .WillOnce(testing::DoAll(testing::WithArg<0>([](auto& target) {
                                 target.preIncNumConnections();
                                 target.postIncNumConnections();
                               }),
                               ReturnRef(*active_listener2)));

  EXPECT_CALL(listener_config2, filterChainFactory())
      .WillRepeatedly(ReturnRef(filter_chain_factory_));

  // Prepare the network filter chain for Listener2.
  auto filter_factory_callback = std::make_shared<Filter::NetworkFilterFactoriesList>();
  auto transport_socket_factory = Network::Test::createRawBufferDownstreamSocketFactory();
  filter_chain_ = std::make_shared<NiceMock<Network::MockFilterChain>>();

  // 4. Listener2 creates the active TCP connection and network filter chain.
  EXPECT_CALL(manager_, findFilterChain(_, _)).WillOnce(Return(filter_chain_.get()));
  EXPECT_CALL(*filter_chain_, transportSocketFactory)
      .WillOnce(testing::ReturnRef(*transport_socket_factory));
  auto* connection = new NiceMock<Network::MockServerConnection>();
  EXPECT_CALL(dispatcher_, createServerConnection_(_))
      .WillOnce([&](StreamInfo::StreamInfo& info) -> Network::ServerConnection* {
        EXPECT_EQ(state_io_handle.merge_calls_, 2);
        EXPECT_EQ(state_io_handle.merged_metadata_, &info.dynamicMetadata());
        EXPECT_EQ(state_io_handle.merged_filter_state_, info.filterState().get());
        EXPECT_TRUE(
            info.filterState()->hasIndexedData(StreamInfo::FilterStateIndex::NetworkNamespace));
        const auto* obj = info.filterState()->getIndexedDataReadOnlyGeneric(
            StreamInfo::FilterStateIndex::NetworkNamespace);
        EXPECT_NE(nullptr, obj);
        EXPECT_EQ(netns, obj->serializeAsString());
        // Verify backward compatibility: string-based lookup also resolves the indexed data.
        EXPECT_EQ(obj,
                  info.filterState()->getDataReadOnlyGeneric("envoy.network.network_namespace"));
        return connection;
      });
  EXPECT_CALL(*filter_chain_, networkFilterFactories).WillOnce(ReturnRef(*filter_factory_callback));
  EXPECT_CALL(filter_chain_factory_, createNetworkFilterChain(_, _)).WillOnce(Return(true));
  EXPECT_CALL(conn_handler_, incNumConnections());

  active_listener1->onAccept(Network::ConnectionSocketPtr{accepted_socket});

  // Verify per-listener connection stats.
  EXPECT_EQ(1UL, conn_handler_.numConnections());

  EXPECT_CALL(conn_handler_, decNumConnections());
  connection->close(Network::ConnectionCloseType::NoFlush);

  EXPECT_CALL(listener1, onDestroy());
  active_listener1.reset();
  EXPECT_CALL(listener2, onDestroy());
  active_listener2.reset();
}

// Verify that the redirect decision could be overridden by the listener filter.
TEST_F(ActiveTcpListenerTest, SkipRedirection) {
  // Prepare Listener1.
  NiceMock<Network::MockListenerConfig> listener_config1;
  NiceMock<Network::MockConnectionBalancer> balancer1;
  EXPECT_CALL(balancer1, registerHandler(_));
  EXPECT_CALL(balancer1, unregisterHandler(_));

  Network::Address::InstanceConstSharedPtr normal_address(
      new Network::Address::Ipv4Instance("127.0.0.1", 10001));
  EXPECT_CALL(*socket_factory_, localAddress()).WillRepeatedly(ReturnRef(normal_address));
  EXPECT_CALL(listener_config1, listenerScope).Times(testing::AnyNumber());
  EXPECT_CALL(listener_config1, listenerFiltersTimeout());
  EXPECT_CALL(listener_config1, continueOnListenerFiltersTimeout());
  EXPECT_CALL(listener_config1, filterChainManager()).WillRepeatedly(ReturnRef(manager_));
  EXPECT_CALL(listener_config1, openConnections()).WillRepeatedly(ReturnRef(resource_limit_));
  EXPECT_CALL(listener_config1, handOffRestoredDestinationConnections())
      .WillRepeatedly(Return(true));

  auto mock_listener_will_be_moved1 = std::make_unique<Network::MockListener>();
  auto& listener1 = *mock_listener_will_be_moved1;
  auto active_listener1 =
      std::make_unique<ActiveTcpListener>(conn_handler_, std::move(mock_listener_will_be_moved1),
                                          normal_address, listener_config1, balancer1, runtime_);

  Network::Address::InstanceConstSharedPtr alt_address(
      new Network::Address::Ipv4Instance("127.0.0.2", 20002));

  // Prepare listener filter for Listener1.
  auto* test_filter = new NiceMock<Network::MockListenerFilter>();
  EXPECT_CALL(*test_filter, destroy_());
  Network::MockConnectionSocket* accepted_socket = new NiceMock<Network::MockConnectionSocket>();

  // 1. Listener1 re-balance. Set the balance target to the the active listener itself.
  EXPECT_CALL(balancer1, pickTargetHandler(_))
      .WillOnce(testing::DoAll(testing::WithArg<0>([](auto& target) {
                                 target.preIncNumConnections();
                                 target.postIncNumConnections();
                               }),
                               ReturnRef(*active_listener1)));

  EXPECT_CALL(listener_config1, filterChainFactory())
      .WillRepeatedly(ReturnRef(filter_chain_factory_));

  // Listener1 has a listener filter in the listener filter chain.
  EXPECT_CALL(filter_chain_factory_, createListenerFilterChain(_))
      .WillRepeatedly([&](Network::ListenerFilterManager& manager) -> bool {
        // Insert the Mock filter.
        manager.addAcceptFilter(nullptr, Network::ListenerFilterPtr{test_filter});
        return true;
      });
  EXPECT_CALL(*test_filter, onAccept(_))
      .WillOnce([&](Network::ListenerFilterCallbacks& cb) -> Network::FilterStatus {
        cb.socket().connectionInfoProvider().restoreLocalAddress(alt_address);
        cb.useOriginalDst(false); // Skip the redirection.
        return Network::FilterStatus::Continue;
      });

  // Prepare the network filter chain for Listener1.
  auto filter_factory_callback = std::make_shared<Filter::NetworkFilterFactoriesList>();
  auto transport_socket_factory = Network::Test::createRawBufferDownstreamSocketFactory();
  filter_chain_ = std::make_shared<NiceMock<Network::MockFilterChain>>();

  // 2. Listener1 creates the active TCP connection and network filter chain.
  EXPECT_CALL(manager_, findFilterChain(_, _)).WillOnce(Return(filter_chain_.get()));
  EXPECT_CALL(*filter_chain_, transportSocketFactory)
      .WillOnce(testing::ReturnRef(*transport_socket_factory));
  auto* connection = new NiceMock<Network::MockServerConnection>();
  EXPECT_CALL(dispatcher_, createServerConnection_(_)).WillOnce(Return(connection));
  EXPECT_CALL(*filter_chain_, networkFilterFactories).WillOnce(ReturnRef(*filter_factory_callback));
  EXPECT_CALL(filter_chain_factory_, createNetworkFilterChain(_, _)).WillOnce(Return(true));
  EXPECT_CALL(conn_handler_, incNumConnections());

  active_listener1->onAccept(Network::ConnectionSocketPtr{accepted_socket});

  // Verify per-listener connection stats.
  EXPECT_EQ(1UL, conn_handler_.numConnections());

  EXPECT_CALL(conn_handler_, decNumConnections());
  connection->close(Network::ConnectionCloseType::NoFlush);

  EXPECT_CALL(listener1, onDestroy());
  active_listener1.reset();
}

TEST_F(ActiveTcpListenerTest, Rebalance) {
  NiceMock<Network::MockListenerConfig> listener_config1;
  NiceMock<Network::MockConnectionBalancer> balancer1;
  EXPECT_CALL(balancer1, registerHandler(_)).Times(2);
  EXPECT_CALL(balancer1, unregisterHandler(_)).Times(2);

  Network::Address::InstanceConstSharedPtr normal_address(
      new Network::Address::Ipv4Instance("127.0.0.1", 10001));
  EXPECT_CALL(*socket_factory_, localAddress()).WillRepeatedly(ReturnRef(normal_address));
  EXPECT_CALL(listener_config1, listenerScope).Times(testing::AnyNumber());
  EXPECT_CALL(listener_config1, listenerFiltersTimeout());
  EXPECT_CALL(listener_config1, continueOnListenerFiltersTimeout());
  EXPECT_CALL(listener_config1, filterChainManager()).WillRepeatedly(ReturnRef(manager_));
  EXPECT_CALL(listener_config1, openConnections()).WillRepeatedly(ReturnRef(resource_limit_));
  EXPECT_CALL(listener_config1, handOffRestoredDestinationConnections())
      .WillRepeatedly(Return(true));

  auto mock_listener_will_be_moved1 = std::make_unique<Network::MockListener>();
  auto& listener1 = *mock_listener_will_be_moved1;
  auto active_listener1 =
      std::make_unique<ActiveTcpListener>(conn_handler_, std::move(mock_listener_will_be_moved1),
                                          normal_address, listener_config1, balancer1, runtime_);

  NiceMock<Network::MockListenerConfig> listener_config2;

  EXPECT_CALL(*socket_factory_, localAddress()).WillRepeatedly(ReturnRef(normal_address));
  EXPECT_CALL(listener_config2, listenerFiltersTimeout());
  EXPECT_CALL(listener_config2, listenerScope).Times(testing::AnyNumber());
  EXPECT_CALL(listener_config2, handOffRestoredDestinationConnections())
      .WillRepeatedly(Return(false));
  EXPECT_CALL(listener_config2, continueOnListenerFiltersTimeout());
  EXPECT_CALL(listener_config2, filterChainManager()).WillRepeatedly(ReturnRef(manager_));
  EXPECT_CALL(listener_config2, openConnections()).WillRepeatedly(ReturnRef(resource_limit_));
  auto mock_listener_will_be_moved2 = std::make_unique<Network::MockListener>();
  auto& listener2 = *mock_listener_will_be_moved2;
  auto active_listener2 =
      std::make_shared<ActiveTcpListener>(conn_handler_, std::move(mock_listener_will_be_moved2),
                                          normal_address, listener_config2, balancer1, runtime_);
  Network::MockConnectionSocket* accepted_socket = new NiceMock<Network::MockConnectionSocket>();

  // active_listener1 re-balance. Set the balance target to the the active_listener2.
  EXPECT_CALL(balancer1, pickTargetHandler(_))
      .WillOnce(testing::DoAll(testing::WithArg<0>([&active_listener2](auto&) {
                                 active_listener2->preIncNumConnections();
                                 active_listener2->postIncNumConnections();
                               }),
                               ReturnRef(*active_listener2)));

  EXPECT_CALL(conn_handler_, getBalancedHandlerByTag)
      .WillOnce([&normal_address, &active_listener2](uint64_t,
                                                     const Network::Address::Instance& address) {
        EXPECT_EQ(address, *normal_address);
        return Network::BalancedConnectionHandlerOptRef(*active_listener2);
      });
  auto filter_factory_callback = std::make_shared<Filter::NetworkFilterFactoriesList>();
  auto transport_socket_factory = Network::Test::createRawBufferDownstreamSocketFactory();
  filter_chain_ = std::make_shared<NiceMock<Network::MockFilterChain>>();

  EXPECT_CALL(conn_handler_, incNumConnections());
  EXPECT_CALL(manager_, findFilterChain(_, _)).WillOnce(Return(filter_chain_.get()));
  EXPECT_CALL(*filter_chain_, transportSocketFactory)
      .WillOnce(testing::ReturnRef(*transport_socket_factory));
  EXPECT_CALL(*filter_chain_, networkFilterFactories).WillOnce(ReturnRef(*filter_factory_callback));
  EXPECT_CALL(listener_config2, filterChainFactory())
      .WillRepeatedly(ReturnRef(filter_chain_factory_));

  auto* connection = new NiceMock<Network::MockServerConnection>();
  EXPECT_CALL(dispatcher_, createServerConnection_(_)).WillOnce(Return(connection));
  EXPECT_CALL(filter_chain_factory_, createNetworkFilterChain(_, _)).WillOnce(Return(true));
  active_listener1->onAccept(Network::ConnectionSocketPtr{accepted_socket});

  // Verify per-listener connection stats.
  EXPECT_EQ(1UL, conn_handler_.numConnections());

  EXPECT_CALL(conn_handler_, decNumConnections());
  connection->close(Network::ConnectionCloseType::NoFlush);

  EXPECT_CALL(listener1, onDestroy());
  active_listener1.reset();
  EXPECT_CALL(listener2, onDestroy());
  active_listener2.reset();
}

// Regression test, modeled on the Rebalance test above: a socket accepted on active_listener1
// and rebalanced to active_listener2 (MockDispatcher::post() runs synchronously by default) must
// have its resource accounting follow active_listener2's overload state handle, never
// active_listener1's, even though it was originally constructed with active_listener1's handle.
TEST_F(ActiveTcpListenerTest, RebalancedSocketRebindsOverloadStateToDestinationWorker) {
  NiceMock<Network::MockListenerConfig> listener_config1;
  NiceMock<Network::MockConnectionBalancer> balancer1;
  EXPECT_CALL(balancer1, registerHandler(_)).Times(2);
  EXPECT_CALL(balancer1, unregisterHandler(_)).Times(2);

  Network::Address::InstanceConstSharedPtr normal_address(
      new Network::Address::Ipv4Instance("127.0.0.1", 10001));
  EXPECT_CALL(*socket_factory_, localAddress()).WillRepeatedly(ReturnRef(normal_address));
  EXPECT_CALL(listener_config1, listenerScope).Times(testing::AnyNumber());
  EXPECT_CALL(listener_config1, listenerFiltersTimeout());
  EXPECT_CALL(listener_config1, continueOnListenerFiltersTimeout());
  EXPECT_CALL(listener_config1, filterChainManager()).WillRepeatedly(ReturnRef(manager_));
  EXPECT_CALL(listener_config1, openConnections()).WillRepeatedly(ReturnRef(resource_limit_));
  EXPECT_CALL(listener_config1, handOffRestoredDestinationConnections())
      .WillRepeatedly(Return(true));

  auto mock_listener_will_be_moved1 = std::make_unique<Network::MockListener>();
  auto& listener1 = *mock_listener_will_be_moved1;
  auto active_listener1 =
      std::make_unique<ActiveTcpListener>(conn_handler_, std::move(mock_listener_will_be_moved1),
                                          normal_address, listener_config1, balancer1, runtime_);

  NiceMock<Network::MockListenerConfig> listener_config2;

  EXPECT_CALL(*socket_factory_, localAddress()).WillRepeatedly(ReturnRef(normal_address));
  EXPECT_CALL(listener_config2, listenerFiltersTimeout());
  EXPECT_CALL(listener_config2, listenerScope).Times(testing::AnyNumber());
  EXPECT_CALL(listener_config2, handOffRestoredDestinationConnections())
      .WillRepeatedly(Return(false));
  EXPECT_CALL(listener_config2, continueOnListenerFiltersTimeout());
  EXPECT_CALL(listener_config2, filterChainManager()).WillRepeatedly(ReturnRef(manager_));
  EXPECT_CALL(listener_config2, openConnections()).WillRepeatedly(ReturnRef(resource_limit_));
  auto mock_listener_will_be_moved2 = std::make_unique<Network::MockListener>();
  auto& listener2 = *mock_listener_will_be_moved2;
  auto active_listener2 =
      std::make_shared<ActiveTcpListener>(conn_handler_, std::move(mock_listener_will_be_moved2),
                                          normal_address, listener_config2, balancer1, runtime_);

  // Give each listener its own overload state handle, as it would have in production.
  NiceMock<Server::MockThreadLocalOverloadState> listener1_overload_state;
  NiceMock<Server::MockThreadLocalOverloadState> listener2_overload_state;
  active_listener1->overload_state_ =
      Server::ThreadLocalOverloadStateOptRef(listener1_overload_state);
  active_listener2->overload_state_ =
      Server::ThreadLocalOverloadStateOptRef(listener2_overload_state);

  EXPECT_CALL(listener1_overload_state, tryDeallocateResource(_, _)).Times(0);
  EXPECT_CALL(listener2_overload_state,
              tryDeallocateResource(
                  Server::OverloadProactiveResourceName::GlobalDownstreamMaxConnections, 1))
      .WillOnce(Return(true));

  // A real AcceptedSocketImpl, constructed with active_listener1's handle baked in.
  auto accepted_socket = new Network::AcceptedSocketImpl(
      std::make_unique<NiceMock<Network::MockIoHandle>>(), normal_address, normal_address,
      Server::ThreadLocalOverloadStateOptRef(listener1_overload_state),
      /*track_global_cx_limit_in_overload_manager=*/true);

  // Re-balance from active_listener1 to active_listener2.
  EXPECT_CALL(balancer1, pickTargetHandler(_))
      .WillOnce(testing::DoAll(testing::WithArg<0>([&active_listener2](auto&) {
                                 active_listener2->preIncNumConnections();
                                 active_listener2->postIncNumConnections();
                               }),
                               ReturnRef(*active_listener2)));

  EXPECT_CALL(conn_handler_, getBalancedHandlerByTag)
      .WillOnce([&normal_address, &active_listener2](uint64_t,
                                                     const Network::Address::Instance& address) {
        EXPECT_EQ(address, *normal_address);
        return Network::BalancedConnectionHandlerOptRef(*active_listener2);
      });
  auto filter_factory_callback = std::make_shared<Filter::NetworkFilterFactoriesList>();
  auto transport_socket_factory = Network::Test::createRawBufferDownstreamSocketFactory();
  filter_chain_ = std::make_shared<NiceMock<Network::MockFilterChain>>();

  EXPECT_CALL(conn_handler_, incNumConnections());
  EXPECT_CALL(manager_, findFilterChain(_, _)).WillOnce(Return(filter_chain_.get()));
  EXPECT_CALL(*filter_chain_, transportSocketFactory)
      .WillOnce(testing::ReturnRef(*transport_socket_factory));
  EXPECT_CALL(*filter_chain_, networkFilterFactories).WillOnce(ReturnRef(*filter_factory_callback));
  EXPECT_CALL(listener_config2, filterChainFactory())
      .WillRepeatedly(ReturnRef(filter_chain_factory_));

  auto* connection = new NiceMock<Network::MockServerConnection>();
  // MockDispatcher::createServerConnection() resets the passed-in socket, which is where the
  // tryDeallocateResource expectations above actually fire.
  EXPECT_CALL(dispatcher_, createServerConnection_(_)).WillOnce(Return(connection));
  EXPECT_CALL(filter_chain_factory_, createNetworkFilterChain(_, _)).WillOnce(Return(true));
  active_listener1->onAccept(Network::ConnectionSocketPtr{accepted_socket});

  EXPECT_CALL(conn_handler_, decNumConnections());
  connection->close(Network::ConnectionCloseType::NoFlush);

  EXPECT_CALL(listener1, onDestroy());
  active_listener1.reset();
  EXPECT_CALL(listener2, onDestroy());
  active_listener2.reset();
}

TEST_F(ActiveTcpListenerTest, IoHandleMergeStateIntoPopulatesStreamInfoBeforeListenerFilters) {
  initializeWithFilter();

  StateCarryingIoHandle state_io_handle;
  auto accepted_socket = std::make_unique<NiceMock<Network::MockConnectionSocket>>();
  EXPECT_CALL(*accepted_socket, ioHandle()).WillRepeatedly(ReturnRef(state_io_handle));

  // Verify mergeStateInto is invoked on the stream's metadata/filter state before listener filters.
  EXPECT_CALL(*filter_, onAccept(_))
      .WillOnce([&state_io_handle](Network::ListenerFilterCallbacks& cb) -> Network::FilterStatus {
        EXPECT_EQ(state_io_handle.merge_calls_, 1);
        EXPECT_EQ(state_io_handle.merged_metadata_, &cb.dynamicMetadata());
        EXPECT_EQ(state_io_handle.merged_filter_state_, &cb.filterState());
        return Network::FilterStatus::Continue;
      });

  // Verify the same metadata/filter state reaches filter-chain matching.
  EXPECT_CALL(manager_, findFilterChain(_, _))
      .WillOnce(
          [&state_io_handle](const Network::ConnectionSocket&,
                             const StreamInfo::StreamInfo& info) -> const Network::FilterChain* {
            EXPECT_EQ(state_io_handle.merged_metadata_, &info.dynamicMetadata());
            EXPECT_EQ(state_io_handle.merged_filter_state_, &info.filterState());
            return nullptr;
          });

  generic_active_listener_->onAcceptWorker(std::move(accepted_socket), false, true, {});
}

TEST_F(ActiveTcpListenerTest, ExtensibleRuntimeProviderNotifiedBeforeListenerFilters) {
  initializeWithFilter();

  auto provider = std::make_unique<NiceMock<ExtensibleRuntime::MockProvider>>();
  ExtensibleRuntime::MockProvider* provider_ptr = provider.get();
  ScopedInjectableLoader<ExtensibleRuntime::Provider> scoped_provider(std::move(provider));

  // Verify the provider is notified with the accepted socket.
  const StreamInfo::FilterState* provider_filter_state = nullptr;
  EXPECT_CALL(*provider_ptr, onConnectionAccepted(testing::Ref(*generic_accepted_socket_), _))
      .WillOnce([&provider_filter_state](const Network::ConnectionSocket&,
                                         StreamInfo::StreamInfo& stream_info) {
        provider_filter_state = stream_info.filterState().get();
      });

  // Verify the provider is notified before listener filters, with the filter state they see.
  EXPECT_CALL(*filter_, onAccept(_))
      .WillOnce(
          [&provider_filter_state](Network::ListenerFilterCallbacks& cb) -> Network::FilterStatus {
            EXPECT_EQ(provider_filter_state, &cb.filterState());
            return Network::FilterStatus::Continue;
          });
  EXPECT_CALL(manager_, findFilterChain(_, _)).WillOnce(Return(nullptr));

  generic_active_listener_->onAcceptWorker(std::move(generic_accepted_socket_), false, true, {});
}

} // namespace
} // namespace Server
} // namespace Envoy
