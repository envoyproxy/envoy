#include "envoy/buffer/buffer.h"
#include "envoy/event/file_event.h"
#include "envoy/network/listen_socket.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/fine_grain_logger.h"
#include "source/common/network/address_impl.h"
#include "source/common/router/string_accessor_impl.h"
#include "source/common/stream_info/filter_state_impl.h"
#include "source/common/stream_info/internal_connection_tunnel_state.h"
#include "source/extensions/bootstrap/internal_listener/client_connection_factory.h"
#include "source/extensions/io_socket/user_space/io_handle_impl.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/test_common/network_utility.h"

#include "absl/container/fixed_array.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using testing::NiceMock;

namespace Envoy {
namespace Extensions {
namespace Bootstrap {
namespace InternalListener {

namespace {

class MockInternalListenerManager : public Network::InternalListenerManager {
public:
  MOCK_METHOD(Network::InternalListenerOptRef, findByAddress,
              (const Network::Address::InstanceConstSharedPtr&));
};

// The internal connection factory is linked in this test suite. This test suite verifies the
// connection can be created.
class ClientConnectionFactoryTest : public testing::Test {
public:
  ClientConnectionFactoryTest()
      : api_(Api::createApiForTest()), dispatcher_(api_->allocateDispatcher("test_thread")),
        buf_(1024) {
    std::tie(io_handle_, io_handle_peer_) =
        IoSocket::UserSpace::IoHandleFactory::createIoHandlePair();
    EXPECT_CALL(tls_allocator_, allocateSlot());
  }
  ~ClientConnectionFactoryTest() override { restoreRegistryTlsSlot(); }

  void setupTlsSlot() {
    tls_slot_ =
        ThreadLocal::TypedSlot<Bootstrap::InternalListener::ThreadLocalRegistryImpl>::makeUnique(
            tls_allocator_);
    tls_slot_->set([r = registry_](Event::Dispatcher&) { return r; });
    publishTlsSlot();
  }

  void publishTlsSlot() {
    Bootstrap::InternalListener::InternalClientConnectionFactory::registry_tls_slot_ =
        tls_slot_.get();
  }

  void restoreRegistryTlsSlot() {
    Bootstrap::InternalListener::InternalClientConnectionFactory::registry_tls_slot_ =
        original_registry_tls_slot_;
  }
  Api::ApiPtr api_;
  Event::DispatcherPtr dispatcher_;
  MockInternalListenerManager internal_listener_manager_;
  std::shared_ptr<ThreadLocalRegistryImpl> registry_{std::make_shared<ThreadLocalRegistryImpl>()};
  ThreadLocal::MockInstance tls_allocator_;
  std::unique_ptr<ThreadLocal::TypedSlot<ThreadLocalRegistryImpl>> tls_slot_;
  ThreadLocal::TypedSlot<ThreadLocalRegistryImpl>* const original_registry_tls_slot_{
      Bootstrap::InternalListener::InternalClientConnectionFactory::registry_tls_slot_};

  // Owned by IoHandleImpl.
  NiceMock<Event::MockSchedulableCallback>* schedulable_cb_;
  std::unique_ptr<IoSocket::UserSpace::IoHandleImpl> io_handle_;
  std::unique_ptr<IoSocket::UserSpace::IoHandleImpl> io_handle_peer_;
  absl::FixedArray<char> buf_;
  Network::Address::EnvoyInternalInstance listener_addr{"listener_internal_address"};
};

class MockInternalListener : public Network::InternalListener {
public:
  MOCK_METHOD(uint64_t, listenerTag, ());
  MOCK_METHOD(Network::Listener*, listener, ());
  MOCK_METHOD(void, pauseListening, ());
  MOCK_METHOD(void, resumeListening, ());
  MOCK_METHOD(void, shutdownListener, (const Network::ExtraShutdownListenerOptions&));
  MOCK_METHOD(void, updateListenerConfig, (Network::ListenerConfig&));
  MOCK_METHOD(void, onFilterChainDraining, (const std::list<const Network::FilterChain*>&));
  MOCK_METHOD(void, onFilterChainDrainStart,
              (const std::list<const Network::FilterChain*>&, Network::ConnectionDrainEvent));
  MOCK_METHOD(void, onListenerDrainStart, (Network::ConnectionDrainEvent));
  MOCK_METHOD(void, onAccept, (Network::ConnectionSocketPtr&&));
  MOCK_METHOD(Event::Dispatcher&, dispatcher, ());
};

TEST_F(ClientConnectionFactoryTest,
       ConnectFailsIfInternalConnectionThreadLocalRegistryIsNotPublished) {
  tls_slot_ =
      ThreadLocal::TypedSlot<Bootstrap::InternalListener::ThreadLocalRegistryImpl>::makeUnique(
          tls_allocator_);
  // This slot set publish a nullptr.
  tls_slot_->set([](Event::Dispatcher&) { return nullptr; });
  publishTlsSlot();
  auto client_conn = dispatcher_->createClientConnection(
      std::make_shared<Network::Address::EnvoyInternalInstance>(listener_addr),
      Network::Address::InstanceConstSharedPtr(), Network::Test::createRawBufferSocket(), nullptr,
      nullptr);
  EXPECT_NE(nullptr, client_conn);
  EXPECT_TRUE(client_conn->connecting());
  client_conn->connect();
  // Connect returns error immediately because TLS internal listener registry is not ready.
  EXPECT_FALSE(client_conn->connecting());
  client_conn->close(Network::ConnectionCloseType::NoFlush);
}

TEST_F(ClientConnectionFactoryTest, ConnectFailsIfInternalConnectionManagerNotExist) {
  setupTlsSlot();
  auto client_conn = dispatcher_->createClientConnection(
      std::make_shared<Network::Address::EnvoyInternalInstance>(listener_addr),
      Network::Address::InstanceConstSharedPtr(), Network::Test::createRawBufferSocket(), nullptr,
      nullptr);
  EXPECT_NE(nullptr, client_conn);
  EXPECT_TRUE(client_conn->connecting());
  client_conn->connect();
  // Connect returns error immediately because no internal listener manager is registered.
  EXPECT_FALSE(client_conn->connecting());
  client_conn->close(Network::ConnectionCloseType::NoFlush);
}

TEST_F(ClientConnectionFactoryTest, ConnectFailsIfInternalListenerNotExist) {
  setupTlsSlot();
  registry_->setInternalListenerManager(internal_listener_manager_);

  EXPECT_CALL(internal_listener_manager_, findByAddress(_))
      .WillOnce(testing::Return(Network::InternalListenerOptRef()));

  auto client_conn = dispatcher_->createClientConnection(
      std::make_shared<Network::Address::EnvoyInternalInstance>(listener_addr),
      Network::Address::InstanceConstSharedPtr(), Network::Test::createRawBufferSocket(), nullptr,
      nullptr);

  EXPECT_NE(nullptr, client_conn);
  EXPECT_TRUE(client_conn->connecting());
  client_conn->connect();
  // Connect returns error immediately because no internal listener is ready.
  EXPECT_FALSE(client_conn->connecting());
  client_conn->close(Network::ConnectionCloseType::NoFlush);
}

// Verify that the client connection to envoy internal address can be established. This test case
// does not instantiate a server connection. The server connection is tested in internal listener.
TEST_F(ClientConnectionFactoryTest, ConnectSucceeds) {
  setupTlsSlot();
  registry_->setInternalListenerManager(internal_listener_manager_);
  MockInternalListener internal_listener;
  Network::InternalListenerOptRef internal_listener_opt{internal_listener};

  EXPECT_CALL(internal_listener_manager_, findByAddress(_))
      .WillOnce(testing::Return(internal_listener_opt));
  Network::ConnectionSocketPtr server_socket;
  EXPECT_CALL(internal_listener, onAccept(_)).WillOnce([&](auto&& socket) {
    server_socket = std::move(socket);
  });

  auto client_conn = dispatcher_->createClientConnection(
      std::make_shared<Network::Address::EnvoyInternalInstance>(listener_addr),
      Network::Address::InstanceConstSharedPtr(), Network::Test::createRawBufferSocket(), nullptr,
      nullptr);

  EXPECT_NE(nullptr, server_socket);

  EXPECT_NE(nullptr, client_conn);
  EXPECT_TRUE(client_conn->connecting());
  client_conn->connect();

  // Connect is successful but the connecting  state takes another poll cycle to clear.
  EXPECT_TRUE(client_conn->connecting());

  Buffer::OwnedImpl buf_to_write("0123456789");

  client_conn->write(buf_to_write, false);
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  // The write callback detects that connecting is completed.
  EXPECT_FALSE(client_conn->connecting());

  auto result = server_socket->ioHandle().recv(buf_.data(), buf_.size(), 0);
  ASSERT_EQ(10, result.return_value_);
  ASSERT_EQ("0123456789", absl::string_view(buf_.data(), result.return_value_));

  client_conn->close(Network::ConnectionCloseType::NoFlush);
  server_socket->close();
}
TEST_F(ClientConnectionFactoryTest, SharesTunnelStateWithTheActualConnection) {
  setupTlsSlot();
  registry_->setInternalListenerManager(internal_listener_manager_);
  testing::StrictMock<MockInternalListener> internal_listener;
  EXPECT_CALL(internal_listener_manager_, findByAddress(_))
      .Times(2)
      .WillRepeatedly(testing::Return(Network::InternalListenerOptRef{internal_listener}));

  const auto key = StreamInfo::InternalConnectionTunnelState::key();
  auto unrelated_tunnel_state = std::make_shared<StreamInfo::InternalConnectionTunnelState>();
  std::vector<Network::ConnectionSocketPtr> server_sockets;
  std::vector<StreamInfo::FilterStateSharedPtr> server_states;
  EXPECT_CALL(internal_listener, onAccept(_)).Times(2).WillRepeatedly([&](auto&& socket) {
    auto& handle = dynamic_cast<IoSocket::UserSpace::IoHandle&>(socket->ioHandle());
    auto state = std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::Connection);
    envoy::config::core::v3::Metadata metadata;
    // Simulate forwarded tunnel state from a different hop. The newly created connection must
    // replace it, and must not forward its own tunnel state transitively.
    StreamInfo::FilterState::Objects forwarded{
        {unrelated_tunnel_state,
         StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection,
         std::string(key)}};
    handle.passthroughState()->initialize(nullptr, forwarded);
    handle.passthroughState()->mergeInto(metadata, *state);
    server_states.push_back(std::move(state));
    server_sockets.push_back(std::move(socket));
  });
  std::vector<Network::ClientConnectionPtr> clients;
  for (int i = 0; i < 2; ++i) {
    clients.push_back(dispatcher_->createClientConnection(
        std::make_shared<Network::Address::EnvoyInternalInstance>(listener_addr), nullptr,
        Network::Test::createRawBufferSocket(), nullptr, nullptr));
    auto* server_tunnel_state =
        server_states[i]->getDataMutable<StreamInfo::InternalConnectionTunnelState>(key);
    ASSERT_NE(nullptr, server_tunnel_state);
    // Both sides hold the same object, and each connection has its own.
    EXPECT_EQ(server_tunnel_state,
              clients[i]->streamInfo().filterState()->getDataReadOnlyGeneric(key));
    EXPECT_NE(server_tunnel_state, unrelated_tunnel_state.get());
    EXPECT_TRUE(server_states[i]->objectsSharedWithUpstreamConnection()->empty());
    // Readers see an empty field until the server side sets the response.
    EXPECT_TRUE(server_tunnel_state->hasFieldSupport());
    EXPECT_TRUE(absl::holds_alternative<absl::monostate>(server_tunnel_state->getField("any")));
    server_tunnel_state->setResponseHeaders(
        std::make_shared<Router::StringAccessorImpl>(std::to_string(i)));
  }
  EXPECT_NE(server_states[0]->getDataReadOnlyGeneric(key),
            server_states[1]->getDataReadOnlyGeneric(key));
  EXPECT_EQ(nullptr, unrelated_tunnel_state->responseHeaders());
  for (int i = 0; i < 2; ++i) {
    // Access logs may retain connection state after the connection itself is destroyed.
    auto retained_state = clients[i]->streamInfo().filterState();
    clients[i]->close(Network::ConnectionCloseType::NoFlush);
    clients[i].reset();
    const auto* client_tunnel_state =
        retained_state->getDataReadOnly<StreamInfo::InternalConnectionTunnelState>(key);
    ASSERT_NE(nullptr, client_tunnel_state);
    EXPECT_EQ(std::to_string(i), client_tunnel_state->serializeAsString());
    // The shared object does not keep the client connection state alive.
    std::weak_ptr<StreamInfo::FilterState> weak_state = retained_state;
    retained_state.reset();
    EXPECT_TRUE(weak_state.expired());
    // The server can finish after the client; the value lives as long as either side holds it.
    auto* server_tunnel_state =
        server_states[i]->getDataMutable<StreamInfo::InternalConnectionTunnelState>(key);
    server_tunnel_state->setResponseHeaders(std::make_shared<Router::StringAccessorImpl>("late"));
    EXPECT_EQ("late", server_tunnel_state->serializeAsString());
    server_sockets[i]->close();
  }
}

} // namespace
} // namespace InternalListener
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
