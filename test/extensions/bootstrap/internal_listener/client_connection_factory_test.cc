#include "envoy/buffer/buffer.h"
#include "envoy/event/file_event.h"
#include "envoy/network/listen_socket.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/fine_grain_logger.h"
#include "source/common/http/header_map_impl.h"
#include "source/common/network/address_impl.h"
#include "source/common/network/transport_socket_options_impl.h"
#include "source/common/stream_info/filter_state_impl.h"
#include "source/common/stream_info/internal_connection_tunnel_state.h"
#include "source/extensions/bootstrap/internal_listener/client_connection_factory.h"
#include "source/extensions/io_socket/user_space/io_handle_impl.h"

#include "test/mocks/event/mocks.h"
#include "test/mocks/network/mocks.h"
#include "test/mocks/thread_local/mocks.h"
#include "test/test_common/network_utility.h"
#include "test/test_common/utility.h"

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
class TestTunnelHeaders : public Http::TunnelResponseHeadersOrTrailersImpl {
public:
  explicit TestTunnelHeaders(absl::string_view destination)
      : headers_{{":status", "200"}, {"x-destination-ip", std::string(destination)}} {}
  const Http::HeaderMap& value() const override { return headers_; }

private:
  const Http::TestResponseHeaderMapImpl headers_;
};

std::optional<absl::string_view> destination(const StreamInfo::FilterState::Object& object) {
  const auto value = object.getField("X-Destination-IP");
  const auto* string_value = absl::get_if<absl::string_view>(&value);
  return string_value != nullptr ? std::make_optional(*string_value) : std::nullopt;
}

TEST_F(ClientConnectionFactoryTest, SharesTunnelStateWithTheActualConnection) {
  setupTlsSlot();
  registry_->setInternalListenerManager(internal_listener_manager_);
  testing::StrictMock<MockInternalListener> internal_listener;
  EXPECT_CALL(internal_listener_manager_, findByAddress(_))
      .Times(2)
      .WillRepeatedly(testing::Return(Network::InternalListenerOptRef{internal_listener}));

  const auto key = StreamInfo::InternalConnectionTunnelState::key();
  const auto server_key = StreamInfo::InternalConnectionTunnelState::serverKey();
  // Objects a request could share with the upstream connection under the same keys.
  auto request_object = std::make_shared<StreamInfo::InternalConnectionTunnelState>();
  request_object->setResponseHeaders(std::make_shared<TestTunnelHeaders>("203.0.113.1"));
  const auto shared = StreamInfo::StreamSharingMayImpactPooling::SharedWithUpstreamConnection;

  std::vector<Network::ConnectionSocketPtr> server_sockets;
  std::vector<StreamInfo::FilterStateSharedPtr> server_states;
  EXPECT_CALL(internal_listener, onAccept(_)).Times(2).WillRepeatedly([&](auto&& socket) {
    auto& handle = dynamic_cast<IoSocket::UserSpace::IoHandle&>(socket->ioHandle());
    auto state = std::make_shared<StreamInfo::FilterStateImpl>(StreamInfo::FilterState::Connection);
    envoy::config::core::v3::Metadata metadata;
    // Simulate tunnel state forwarded from a different hop. The newly created connection must
    // replace it, and must not forward its own tunnel state transitively.
    StreamInfo::FilterState::Objects forwarded{{request_object, shared, std::string(server_key)}};
    handle.passthroughState()->initialize(nullptr, forwarded);
    handle.passthroughState()->mergeInto(metadata, *state);
    server_states.push_back(std::move(state));
    server_sockets.push_back(std::move(socket));
  });
  std::vector<Network::ClientConnectionPtr> clients;
  for (int i = 0; i < 2; ++i) {
    // ClientConnectionImpl copies these into the client filter state before the factory installs
    // the tunnel state, which must replace the copy.
    auto objects = std::make_unique<StreamInfo::FilterState::Objects>();
    objects->push_back({request_object, shared, std::string(key)});
    auto transport_options = std::make_shared<Network::TransportSocketOptionsImpl>(
        "", std::vector<std::string>{}, std::vector<std::string>{}, std::vector<std::string>{},
        std::nullopt, std::move(objects));
    clients.push_back(dispatcher_->createClientConnection(
        std::make_shared<Network::Address::EnvoyInternalInstance>(listener_addr), nullptr,
        Network::Test::createRawBufferSocket(), nullptr, transport_options));
    const auto client_state = clients[i]->streamInfo().filterState();
    auto* tunnel_state =
        server_states[i]->getDataMutable<StreamInfo::InternalConnectionTunnelState>(server_key);
    ASSERT_NE(nullptr, tunnel_state);
    // Both sides hold the same object, which is neither request-supplied object.
    EXPECT_EQ(tunnel_state, client_state->getDataReadOnlyGeneric(key));
    EXPECT_NE(tunnel_state, request_object.get());
    EXPECT_FALSE(server_states[i]->hasDataWithName(key));
    EXPECT_FALSE(client_state->hasDataWithName(server_key));
    EXPECT_TRUE(server_states[i]->objectsSharedWithUpstreamConnection()->empty());
    EXPECT_TRUE(client_state->objectsSharedWithUpstreamConnection()->empty());
    // Readers see no field and no serialization until the server side sets the response.
    EXPECT_TRUE(tunnel_state->hasFieldSupport());
    EXPECT_EQ(std::nullopt, destination(*tunnel_state));
    EXPECT_EQ(nullptr, tunnel_state->serializeAsProto());
    tunnel_state->setResponseHeaders(
        std::make_shared<TestTunnelHeaders>(absl::StrCat("192.0.2.", i)));
  }
  EXPECT_NE(server_states[0]->getDataReadOnlyGeneric(server_key),
            server_states[1]->getDataReadOnlyGeneric(server_key));
  EXPECT_EQ("203.0.113.1", destination(*request_object));
  for (int i = 0; i < 2; ++i) {
    // Access logs may retain connection state after the connection itself is destroyed.
    auto retained_state = clients[i]->streamInfo().filterState();
    clients[i]->close(Network::ConnectionCloseType::NoFlush);
    clients[i].reset();
    const auto* client_tunnel_state = retained_state->getDataReadOnlyGeneric(key);
    ASSERT_NE(nullptr, client_tunnel_state);
    EXPECT_EQ(absl::StrCat("192.0.2.", i), destination(*client_tunnel_state));
    EXPECT_NE(nullptr, client_tunnel_state->serializeAsProto());
    // The shared object does not keep the client connection state alive.
    std::weak_ptr<StreamInfo::FilterState> weak_state = retained_state;
    retained_state.reset();
    EXPECT_TRUE(weak_state.expired());
    // The server can finish after the client; the value lives as long as either side holds it.
    auto* server_tunnel_state =
        server_states[i]->getDataMutable<StreamInfo::InternalConnectionTunnelState>(server_key);
    server_tunnel_state->setResponseHeaders(std::make_shared<TestTunnelHeaders>("198.51.100.1"));
    EXPECT_EQ("198.51.100.1", destination(*server_tunnel_state));
    server_sockets[i]->close();
  }
}

// Verify that the client connection reports the close details that the internal listener side
// recorded in the shared passthrough state as its transport failure reason.
TEST_F(ClientConnectionFactoryTest, ReportsListenerCloseDetailsAsTransportFailureReason) {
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
  ASSERT_NE(nullptr, server_socket);
  NiceMock<Network::MockConnectionCallbacks> callbacks;
  client_conn->addConnectionCallbacks(callbacks);
  client_conn->connect();
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_FALSE(client_conn->connecting());
  // Nothing has been recorded yet.
  EXPECT_EQ("", client_conn->transportFailureReason());

  auto* server_io_handle = dynamic_cast<IoSocket::UserSpace::IoHandle*>(&server_socket->ioHandle());
  ASSERT_NE(nullptr, server_io_handle);
  ASSERT_NE(nullptr, server_io_handle->passthroughState());
  server_io_handle->passthroughState()->setCloseDetails(
      "internal_listener_close:local_close_reason|"
      "internal_listener_upstream_failure:upstream_failure_reason");
  server_socket->close();

  EXPECT_CALL(callbacks, onEvent(Network::ConnectionEvent::RemoteClose));
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ("internal_listener_close:local_close_reason|"
            "internal_listener_upstream_failure:upstream_failure_reason",
            client_conn->transportFailureReason());
  EXPECT_EQ(client_conn->transportFailureReason(),
            client_conn->streamInfo().downstreamTransportFailureReason());
}

// Verify that the client connection's own transport failure reason (e.g. from its transport
// socket) takes precedence over the close details recorded by the internal listener side.
TEST_F(ClientConnectionFactoryTest, OwnFailureReasonTakesPrecedenceOverListenerCloseDetails) {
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

  auto transport_socket = std::make_unique<NiceMock<Network::MockTransportSocket>>();
  ON_CALL(*transport_socket, failureReason()).WillByDefault(testing::Return("socket failure"));
  ON_CALL(*transport_socket, doRead(_))
      .WillByDefault(testing::Return(Network::IoResult{Network::PostIoAction::Close, 0, false}));

  auto client_conn = dispatcher_->createClientConnection(
      std::make_shared<Network::Address::EnvoyInternalInstance>(listener_addr),
      Network::Address::InstanceConstSharedPtr(), std::move(transport_socket), nullptr, nullptr);
  ASSERT_NE(nullptr, server_socket);
  NiceMock<Network::MockConnectionCallbacks> callbacks;
  client_conn->addConnectionCallbacks(callbacks);
  client_conn->connect();
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);

  auto* server_io_handle = dynamic_cast<IoSocket::UserSpace::IoHandle*>(&server_socket->ioHandle());
  ASSERT_NE(nullptr, server_io_handle);
  server_io_handle->passthroughState()->setCloseDetails(
      "internal_listener_close:local_close_reason");
  server_socket->close();

  EXPECT_CALL(callbacks, onEvent(Network::ConnectionEvent::RemoteClose));
  dispatcher_->run(Event::Dispatcher::RunType::NonBlock);
  EXPECT_EQ("socket failure", client_conn->transportFailureReason());
  EXPECT_EQ("socket failure", client_conn->streamInfo().downstreamTransportFailureReason());
}
} // namespace
} // namespace InternalListener
} // namespace Bootstrap
} // namespace Extensions
} // namespace Envoy
